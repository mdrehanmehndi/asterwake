// Qualcomm Snapdragon GSR v2 TwoPassFS (BSD-3-Clause, gsr2/sgsr2_twopassfs_spv.h).
// Included by vka_dlss.c. Runs two dynamic-rendering fullscreen-triangle passes:
//   Pass 1 (convert):  InputDepth + zero-MV -> MotionDepthClipAlphaBuffer (RGBA16F, iw x ih)
//   Pass 2 (upscale):  PrevOutput + MDA + InputColor -> Output (RGBA16F, ow x oh)
// Enabled via DM_VK_NDSR=3 DM_VK_SGSR2_2PASS=1 (live). Falls back to 3-pass CS if unavailable.
#include "gsr2/sgsr2_twopassfs_spv.h"

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h;
} s2_img;

static struct {
    int state;
    VkDescriptorSetLayout dsl_conv, dsl_up;
    VkPipelineLayout lay_conv, lay_up;
    VkPipeline p_conv, p_up;
    VkBuffer ubo;
    VkDeviceMemory ubo_mem;
    s2_img mda, h[2];
    int hc, logged;
    uint32_t lw, lh, lo;
} S2;

typedef struct {
    float clipToPrevClip[16];
    float renderSize[2];
    float outputSize[2];
    float renderSizeRcp[2];
    float outputSizeRcp[2];
    float jitterOffset[2];
    float scaleRatio[2];
    float cameraFovAngleHor;
    float minLerpContribution;
    float reset;
    uint32_t bSameCamera;
} s2_params;
_Static_assert(sizeof(s2_params) == 128, "SGSR2 TwoPassFS Params std140 must be 128 bytes");

static void s2_img_free(void *p) {
    s2_img *w = p;
    vk.vkDestroyImageView(V.dev, w->view, NULL);
    vk.vkDestroyImage(V.dev, w->img, NULL);
    vk.vkFreeMemory(V.dev, w->mem, NULL);
    free(p);
}

static int s2_img_get(VkCommandBuffer cb, s2_img *w, uint32_t width, uint32_t height) {
    if (w->img && w->w == width && w->h == height) return 1;
    if (w->img) {
        s2_img *o = malloc(sizeof *o);
        if (o) { *o = *w; vka_after(vka_fence_last(), s2_img_free, o); }
    }
    memset(w, 0, sizeof *w);
    VkImageCreateInfo ci = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &w->img);
    VkMemoryRequirements mr = {0};
    if (!r) vk.vkGetImageMemoryRequirements(V.dev, w->img, &mr);
    VkMemoryAllocateInfo ai = {
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0),
    };
    if (!r && ai.memoryTypeIndex == UINT32_MAX) r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!r) r = vk.vkAllocateMemory(V.dev, &ai, NULL, &w->mem);
    if (!r) r = vk.vkBindImageMemory(V.dev, w->img, w->mem, 0);
    VkImageViewCreateInfo vi = {
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = w->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (!r) r = vk.vkCreateImageView(V.dev, &vi, NULL, &w->view);
    if (r) {
        VRED_ONCE("SGSR2 TwoPassFS: image %ux%u failed: %d", width, height, r);
        if (w->view) vk.vkDestroyImageView(V.dev, w->view, NULL);
        if (w->img) vk.vkDestroyImage(V.dev, w->img, NULL);
        if (w->mem) vk.vkFreeMemory(V.dev, w->mem, NULL);
        memset(w, 0, sizeof *w);
        return 0;
    }
    vka_img_barrier(cb, w->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkClearColorValue z = {{0, 0, 0, 0}};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.vkCmdClearColorImage(cb, w->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    w->w = width;
    w->h = height;
    return 2;
}

static VkPipeline s2_make_pipe(VkShaderModule vs, const uint32_t *fs_code, size_t fs_bytes, VkPipelineLayout lay) {
    VkShaderModuleCreateInfo fmi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = fs_bytes,
        .pCode = fs_code,
    };
    VkShaderModule fs = VK_NULL_HANDLE;
    if (vk.vkCreateShaderModule(V.dev, &fmi, NULL, &fs) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkFormat cfmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkPipelineRenderingCreateInfo rci = {
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &cfmt,
    };
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = NULL};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState ba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &ba,
    };
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dyn,
    };
    VkGraphicsPipelineCreateInfo pci = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rci,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &ds,
        .layout = lay,
    };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &pci, NULL, &p);
    vk.vkDestroyShaderModule(V.dev, fs, NULL);
    if (r != VK_SUCCESS) {
        VRED("SGSR2 TwoPassFS: graphics pipeline failed: %d", r);
        return VK_NULL_HANDLE;
    }
    return p;
}

static int s2_ready(void) {
    if (S2.state) return S2.state > 0;
    S2.state = -1;
    if (!V.push_desc) return 0;

    VkFormatProperties fp;
    vk.vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_R16G16B16A16_SFLOAT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        VRED("SGSR2 TwoPassFS: RGBA16F missing color-attachment/sampled/blit-src");
        return 0;
    }

    // Pass 1 layout: b0 UBO, b1 depth sampler, b2 velocity sampler
    VkDescriptorSetLayoutBinding bc[3] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dl1 = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 3,
        .pBindings = bc,
    };
    VkResult r = vk.vkCreateDescriptorSetLayout(V.dev, &dl1, NULL, &S2.dsl_conv);
    VkPipelineLayoutCreateInfo li1 = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &S2.dsl_conv,
    };
    if (!r) r = vk.vkCreatePipelineLayout(V.dev, &li1, NULL, &S2.lay_conv);

    // Pass 2 layout: b0 UBO, b1 PrevOutput, b2 MDA, b3 InputColor
    VkDescriptorSetLayoutBinding bu[4] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dl2 = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 4,
        .pBindings = bu,
    };
    if (!r) r = vk.vkCreateDescriptorSetLayout(V.dev, &dl2, NULL, &S2.dsl_up);
    VkPipelineLayoutCreateInfo li2 = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &S2.dsl_up,
    };
    if (!r) r = vk.vkCreatePipelineLayout(V.dev, &li2, NULL, &S2.lay_up);

    // 256-byte GPU-local UBO updated via vkCmdUpdateBuffer
    VkBufferCreateInfo bci = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    if (!r) r = vk.vkCreateBuffer(V.dev, &bci, NULL, &S2.ubo);
    VkMemoryRequirements mr = {0};
    if (!r) vk.vkGetBufferMemoryRequirements(V.dev, S2.ubo, &mr);
    VkMemoryAllocateInfo mai = {
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0),
    };
    if (!r && mai.memoryTypeIndex == UINT32_MAX) r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!r) r = vk.vkAllocateMemory(V.dev, &mai, NULL, &S2.ubo_mem);
    if (!r) r = vk.vkBindBufferMemory(V.dev, S2.ubo, S2.ubo_mem, 0);

    VkShaderModule vs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vmi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof sgsr2_vert_spv,
        .pCode = sgsr2_vert_spv,
    };
    if (!r) r = vk.vkCreateShaderModule(V.dev, &vmi, NULL, &vs);
    if (!r) S2.p_conv = s2_make_pipe(vs, sgsr2_convert_spv, sizeof sgsr2_convert_spv, S2.lay_conv);
    if (!r && S2.p_conv) S2.p_up = s2_make_pipe(vs, sgsr2_upscale_spv, sizeof sgsr2_upscale_spv, S2.lay_up);
    if (vs) vk.vkDestroyShaderModule(V.dev, vs, NULL);
    if (r || !S2.p_conv || !S2.p_up) {
        VRED("SGSR2 TwoPassFS: init failed (%d): falling back to GSR2 3-pass CS", r);
        return 0;
    }
    VLOGQ(present, "NDSR SGSR 2 TwoPassFS ready (BSD-3-Clause, dynamic rendering)");
    S2.state = 1;
    return 1;
}

static int s2_run_twopassfs(VkCommandBuffer cb, VkImageView cv, uint32_t iw, uint32_t ih,
                            vka_img *di, vka_img *dst, uint32_t ow, uint32_t oh,
                            int sq, int cam_reset, int jitter_n) {
    if (!s2_ready()) return 0;
    int f = 0, g;
    if (!(g = wimg_get(cb, &D.zmv, iw, ih))) return 0;
    if (!(g = s2_img_get(cb, &S2.mda, iw, ih))) return 0;
    f |= g == 2;
    for (int k = 0; k < 2; k++) {
        if (!(g = s2_img_get(cb, &S2.h[k], ow, oh))) return 0;
        f |= g == 2;
    }
    if (D.lmode != 14) f = 1;

    uint32_t dlv = 0;
    VkImageView dv = (di && (di->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && di->w == iw && di->h == ih && vka_img_lv(di, &dlv))
                         ? src_view(di, dlv, VK_IMAGE_ASPECT_DEPTH_BIT, 0) : VK_NULL_HANDLE;
    int used_depth = (dv != VK_NULL_HANDLE);
    if (!dv) {
        if (!wimg_get(cb, &D.zdep, iw, ih)) return 0;
        dv = D.zdep.view;
    }

    float jx = 0.0f, jy = 0.0f;
    if (jitter_n > 0) {
        uint32_t ph = (uint32_t)(D.n % (uint64_t)jitter_n) + 1u;
        jx = gsr2_halton(ph, 2u) - 0.5f;
        jy = gsr2_halton(ph, 3u) - 0.5f;
    }
    float area = ((float)ow * (float)oh) / ((float)iw * (float)ih);
    float sr = area * area * area;
    if (sr > 20.0f) sr = 20.0f;
    float rst = (cam_reset || f) ? 1.0f : 0.0f;
    s2_params p = {
        .clipToPrevClip = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 0, 1,
        },
        .renderSize = {(float)iw, (float)ih},
        .outputSize = {(float)ow, (float)oh},
        .renderSizeRcp = {1.0f / (float)iw, 1.0f / (float)ih},
        .outputSizeRcp = {1.0f / (float)ow, 1.0f / (float)oh},
        .jitterOffset = {jx, jy},
        .scaleRatio = {(float)ow / (float)iw, sr},
        .cameraFovAngleHor = VKA_ENVF("DM_VK_GSR2_KFOV", 1.0f),
        .minLerpContribution = VKA_ENVF("DM_VK_GSR2_MINLERP", 0.3f),
        .reset = rst,
        .bSameCamera = (rst > 0.0f) ? 0u : 1u,
    };

    vka_barrier(cb);
    vk.vkCmdUpdateBuffer(cb, S2.ubo, 0, sizeof p, &p);
    vka_barrier(cb);

    VkDescriptorBufferInfo bi = {S2.ubo, 0, sizeof p};

    // Pass 1: convert (iw x ih -> S2.mda)
    {
        VkRenderingAttachmentInfo att = {
            VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = S2.mda.view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        };
        VkRenderingInfo ri = {
            VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, {iw, ih}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &att,
        };
        VkViewport vp = {0, 0, (float)iw, (float)ih, 0, 1};
        VkRect2D sc = {{0, 0}, {iw, ih}};
        VkDescriptorImageInfo ii[2] = {
            {D.ns, dv, VK_IMAGE_LAYOUT_GENERAL},
            {D.ns, D.zmv.view, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet wr[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]},
        };
        vk.vkCmdBeginRendering(cb, &ri);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S2.p_conv);
        vk.vkCmdSetViewport(cb, 0, 1, &vp);
        vk.vkCmdSetScissor(cb, 0, 1, &sc);
        vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S2.lay_conv, 0, 3, wr);
        vk.vkCmdDraw(cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(cb);
    }

    vka_barrier(cb);

    // Pass 2: upscale (ow x oh -> S2.h[cur])
    int prev = S2.hc, cur = S2.hc ^ 1;
    {
        VkRenderingAttachmentInfo att = {
            VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = S2.h[cur].view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        };
        VkRenderingInfo ri = {
            VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, {ow, oh}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &att,
        };
        VkViewport vp = {0, 0, (float)ow, (float)oh, 0, 1};
        VkRect2D sc = {{0, 0}, {ow, oh}};
        VkDescriptorImageInfo ii[3] = {
            {D.ls, S2.h[prev].view, VK_IMAGE_LAYOUT_GENERAL},
            {D.ns, S2.mda.view, VK_IMAGE_LAYOUT_GENERAL},
            {D.ns, cv, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet wr[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[2]},
        };
        vk.vkCmdBeginRendering(cb, &ri);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S2.p_up);
        vk.vkCmdSetViewport(cb, 0, 1, &vp);
        vk.vkCmdSetScissor(cb, 0, 1, &sc);
        vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S2.lay_up, 0, 4, wr);
        vk.vkCmdDraw(cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(cb);
    }
    S2.hc = cur;

    vka_barrier(cb);
    VkImageBlit bl = {
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
    };
    vk.vkCmdBlitImage(cb, S2.h[cur].img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    vka_barrier(cb);
    vka_dyn_invalidate();

    if (D.lmode != 14 || iw != S2.lw || ih != S2.lh || ow != S2.lo) {
        S2.lw = iw; S2.lh = ih; S2.lo = ow;
        VLOG("NDSR SGSR 2 (TwoPassFS): %ux%u -> %ux%u, depth=%s, jitter=%d, sq=%d",
             iw, ih, ow, oh, used_depth ? "live" : "fallback-zero", jitter_n, sq);
    }
    D.lmode = 14;
    D.n++;
    return used_depth ? 2 : 1;
}
