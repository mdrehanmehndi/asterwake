#!/usr/bin/env python3
"""Self-contained Kaggle build script for Adreno 750 Turnip v6.

Base: Mesa da3f9ea9b1 (exact same base commit as hang-free Turnip_Gen8_V41).
Patches:
  - Swap2-Turnip A750-safe set (EXCLUDES 0002, 0004, AND raw 0010/TU_OQ_WFI_EVERY):
      0001-ir3-spill-sparse-next-use.patch
      0005c-ir3-shuffle-by-lane-for-few-valued-indices.patch
      0007-vk-pipeline-cache-borrowed-initial-data.patch
      0012-ir3-spill-slot-reuse.patch
      0013-tu-pvtmem-grow-to-size-needed.patch
      0014-tu-pvtmem-backed-at-first-bind.patch
      0019-nir-range-phi-search-stops-at-known-ranges.patch
  - Asterwake in-tree query-waits.patch ([tu-oq-wfi], TU_OQ_WFI=2, safe predicate ordering)
  - Thermal-gated KGSL_PROP_PWR_CONSTRAINT (headroom < 0.75 MAX, >= 0.80 release; TU_PWR_CONSTRAINT=0 disables)
  - 0020-kgsl-bo-recycle-cache.patch (128 MiB cap, 3 s idle trim; TU_KGSL_BO_CACHE=0 disables)
  - Upstream Mesa cherry-picks post-da3f9ea9b1:
      a1715ff7 (skip dynamic descriptor copies on purely static binds)
      7f2a03c1 (A750+ indirect driver_params UBO VS state invalidation fix)
      cc358607 (disable LRZ write when FS reads input attachments)
  - keks2293/turnip-patches:
      0090-turnip-pipeline-suballoc-wider-recycle.patch
      0093-turnip-suballoc-recycle-idle-rollover.patch
  - Opt-in Vauzi-17 63-ir3-sched-prefer-lower-live (default FALSE; TU_IR3_SCHED_LOWER_LIVE=1 enables)

Outputs in /kaggle/working/:
  - libvulkan_freedreno.so (arm64-v8a, KGSL, 16 KB ELF aligned)
  - meta.json (with sha256)
  - Turnip_A750_LazyPvtmem.zip
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

MESA_COMMIT = "da3f9ea9b1"
RAW_BASE = "https://raw.githubusercontent.com/mamcjr/Swap2-Turnip/main/patches"
KEKS_BASE = "https://raw.githubusercontent.com/keks2293/turnip-patches/master/patches"
PATCHES = [
    "0001-ir3-spill-sparse-next-use.patch",
    "0005c-ir3-shuffle-by-lane-for-few-valued-indices.patch",
    "0007-vk-pipeline-cache-borrowed-initial-data.patch",
    "0012-ir3-spill-slot-reuse.patch",
    "0013-tu-pvtmem-grow-to-size-needed.patch",
    "0014-tu-pvtmem-backed-at-first-bind.patch",
    "0019-nir-range-phi-search-stops-at-known-ranges.patch",
]
KEKS_PATCHES = [
    "0090-turnip-pipeline-suballoc-wider-recycle.patch",
    "0093-turnip-suballoc-recycle-idle-rollover.patch",
]

BO_CACHE_PATCH = r'''diff --git a/src/freedreno/vulkan/tu_knl.h b/src/freedreno/vulkan/tu_knl.h
--- a/src/freedreno/vulkan/tu_knl.h
+++ b/src/freedreno/vulkan/tu_knl.h
@@ -57,6 +57,9 @@
     * export file descriptor.
     */
    int shared_fd;
+   /* Allocation flags & eligibility for bounded KGSL BO recycle cache. */
+   uint64_t kgsl_flags;
+   bool kgsl_cacheable : 1;
 #endif
 
    bool implicit_sync : 1;
diff --git a/src/freedreno/vulkan/tu_knl_kgsl.cc b/src/freedreno/vulkan/tu_knl_kgsl.cc
--- a/src/freedreno/vulkan/tu_knl_kgsl.cc
+++ b/src/freedreno/vulkan/tu_knl_kgsl.cc
@@ -7,7 +7,9 @@
 #include <fcntl.h>
 #include <linux/dma-heap.h>
 #include <poll.h>
+#include <pthread.h>
 #include <stdint.h>
+#include <stdlib.h>
 #include <sys/ioctl.h>
 #include <sys/mman.h>
 
@@ -17,8 +19,11 @@
 #include "msm_kgsl.h"
 
 #include "util/libsync.h"
+#include "util/list.h"
 #include "util/os_file.h"
+#include "util/os_time.h"
 #include "util/timespec.h"
+#include "util/u_atomic.h"
 #include "util/u_debug.h"
 #include "util/u_vector.h"
 #include "vk_util.h"
@@ -47,6 +52,137 @@
    return ret;
 }
 
+#define KGSL_BO_CACHE_MIN_SIZE   (64ULL * 1024)
+#define KGSL_BO_CACHE_MAX_SIZE   (32ULL * 1024 * 1024)
+#define KGSL_BO_CACHE_TOTAL_CAP  (128ULL * 1024 * 1024)
+#define KGSL_BO_CACHE_IDLE_NS    (3000000000ULL) /* 3 s */
+
+struct kgsl_bo_cache_entry {
+   struct list_head link;
+   struct tu_device *dev;
+   struct tu_bo *bo;
+   uint64_t size;
+   uint64_t kgsl_flags;
+   int64_t last_used_ns;
+};
+
+static pthread_mutex_t g_kgsl_bo_cache_mtx = PTHREAD_MUTEX_INITIALIZER;
+static struct list_head g_kgsl_bo_cache = { &g_kgsl_bo_cache, &g_kgsl_bo_cache };
+static uint64_t g_kgsl_bo_cache_bytes = 0;
+
+static bool
+kgsl_bo_cache_enabled(void)
+{
+   static int enabled = -1;
+   int val = p_atomic_read(&enabled);
+   if (unlikely(val < 0)) {
+      val = debug_get_bool_option("TU_KGSL_BO_CACHE", true) ? 1 : 0;
+      p_atomic_set(&enabled, val);
+   }
+   return val != 0;
+}
+
+static void
+kgsl_bo_real_free(struct tu_device *dev, struct tu_bo *bo)
+{
+   if (bo->map) {
+      TU_RMV(bo_unmap, dev, bo);
+      munmap(bo->map, bo->size);
+   }
+
+   if (bo->shared_fd != -1)
+      close(bo->shared_fd);
+
+   struct kgsl_gpumem_free_id req = {
+      .id = bo->gem_handle,
+   };
+
+   /* Tell sparse array that entry is free */
+   memset(bo, 0, sizeof(*bo));
+
+   safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req);
+}
+
+/* Caller must hold g_kgsl_bo_cache_mtx. */
+static void
+kgsl_bo_cache_trim_locked(int64_t now_ns, struct tu_device *drain_dev)
+{
+   list_for_each_entry_safe(struct kgsl_bo_cache_entry, e, &g_kgsl_bo_cache, link) {
+      bool expired = (now_ns - e->last_used_ns) >= (int64_t)KGSL_BO_CACHE_IDLE_NS;
+      bool over_cap = g_kgsl_bo_cache_bytes > KGSL_BO_CACHE_TOTAL_CAP;
+      if ((drain_dev && e->dev == drain_dev) ||
+          (!drain_dev && (expired || over_cap))) {
+         list_del(&e->link);
+         g_kgsl_bo_cache_bytes -= e->size;
+         kgsl_bo_real_free(e->dev, e->bo);
+         free(e);
+      }
+   }
+}
+
+static struct tu_bo *
+kgsl_bo_cache_pop(struct tu_device *dev, uint64_t size, uint64_t kgsl_flags)
+{
+   if (!kgsl_bo_cache_enabled() ||
+       size < KGSL_BO_CACHE_MIN_SIZE || size > KGSL_BO_CACHE_MAX_SIZE)
+      return NULL;
+
+   const int64_t now_ns = os_time_get_nano();
+   struct tu_bo *found = NULL;
+
+   pthread_mutex_lock(&g_kgsl_bo_cache_mtx);
+   list_for_each_entry_safe(struct kgsl_bo_cache_entry, e, &g_kgsl_bo_cache, link) {
+      if (e->dev == dev && e->size == size && e->kgsl_flags == kgsl_flags) {
+         list_del(&e->link);
+         g_kgsl_bo_cache_bytes -= e->size;
+         found = e->bo;
+         free(e);
+         break;
+      }
+   }
+   kgsl_bo_cache_trim_locked(now_ns, NULL);
+   pthread_mutex_unlock(&g_kgsl_bo_cache_mtx);
+
+   return found;
+}
+
+static bool
+kgsl_bo_cache_push(struct tu_device *dev, struct tu_bo *bo)
+{
+   if (!kgsl_bo_cache_enabled() || !bo->kgsl_cacheable ||
+       bo->shared_fd != -1 || bo->never_unmap || bo->lazy ||
+       bo->size < KGSL_BO_CACHE_MIN_SIZE || bo->size > KGSL_BO_CACHE_MAX_SIZE)
+      return false;
+
+   struct kgsl_bo_cache_entry *e =
+      (struct kgsl_bo_cache_entry *)calloc(1, sizeof(*e));
+   if (!e)
+      return false;
+
+   const int64_t now_ns = os_time_get_nano();
+   e->dev = dev;
+   e->bo = bo;
+   e->size = bo->size;
+   e->kgsl_flags = bo->kgsl_flags;
+   e->last_used_ns = now_ns;
+
+   pthread_mutex_lock(&g_kgsl_bo_cache_mtx);
+   list_addtail(&e->link, &g_kgsl_bo_cache);
+   g_kgsl_bo_cache_bytes += e->size;
+   kgsl_bo_cache_trim_locked(now_ns, NULL);
+   pthread_mutex_unlock(&g_kgsl_bo_cache_mtx);
+
+   return true;
+}
+
+static void
+kgsl_bo_cache_drain_device(struct tu_device *dev)
+{
+   pthread_mutex_lock(&g_kgsl_bo_cache_mtx);
+   kgsl_bo_cache_trim_locked(os_time_get_nano(), dev);
+   pthread_mutex_unlock(&g_kgsl_bo_cache_mtx);
+}
+
 static int
 kgsl_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
 {
@@ -341,6 +477,30 @@
    if (flags & TU_BO_ALLOC_NO_32B_ROLLOVER)
       kgsl_flags |= KGSL_MEMFLAGS_FORCE_32BIT;
 
+   const bool cacheable = !lazy_vma && client_iova == 0 &&
+                          !(flags & (TU_BO_ALLOC_SHAREABLE | TU_BO_ALLOC_REPLAYABLE));
+   const uint64_t aligned_size = (size + 4095ULL) & ~4095ULL;
+   if (cacheable) {
+      struct tu_bo *cached = kgsl_bo_cache_pop(dev, aligned_size, kgsl_flags);
+      if (cached) {
+         cached->name = tu_debug_bos_add(dev, cached->size, name);
+         cached->refcnt = 1;
+         cached->base = base;
+         cached->dump = false;
+         cached->submit_bo_list_idx = 0;
+         cached->dump_bo_list_idx = 0;
+         cached->unique_id = 0;
+         tu_dump_bo_init(dev, cached);
+         *out_bo = cached;
+         TU_RMV(bo_allocate, dev, cached);
+         if (flags & TU_BO_ALLOC_INTERNAL_RESOURCE) {
+            TU_RMV(internal_resource_create, dev, cached);
+            TU_RMV(resource_name, dev, cached, name);
+         }
+         return VK_SUCCESS;
+      }
+   }
+
    uint32_t id;
    uint64_t mmapsize, gpuaddr;
    int ret;
@@ -404,6 +564,8 @@
       .refcnt = 1,
       .shared_fd = -1,
       .base = base,
+      .kgsl_flags = kgsl_flags,
+      .kgsl_cacheable = cacheable,
    };
 
    tu_dump_bo_init(dev, bo);
@@ -510,6 +672,14 @@
 static VkResult
 kgsl_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
 {
+   if (bo->map) {
+      if (placed_addr == NULL)
+         return VK_SUCCESS;
+      TU_RMV(bo_unmap, dev, bo);
+      munmap(bo->map, bo->size);
+      bo->map = NULL;
+   }
+
    void *map = MAP_FAILED;
    if (bo->shared_fd == -1) {
       uint64_t offset = bo->gem_handle << 12;
@@ -547,24 +717,12 @@
    tu_debug_bos_del(dev, bo);
    tu_dump_bo_del(dev, bo);
 
-   if (bo->map) {
-      TU_RMV(bo_unmap, dev, bo);
-      munmap(bo->map, bo->size);
-   }
-
-   if (bo->shared_fd != -1)
-      close(bo->shared_fd);
-
    TU_RMV(bo_destroy, dev, bo);
 
-   struct kgsl_gpumem_free_id req = {
-      .id = bo->gem_handle
-   };
-
-   /* Tell sparse array that entry is free */
-   memset(bo, 0, sizeof(*bo));
+   if (kgsl_bo_cache_push(dev, bo))
+      return;
 
-   safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req);
+   kgsl_bo_real_free(dev, bo);
 }
 
 static VkResult
@@ -1933,7 +2091,7 @@
 static void
 kgsl_device_finish(struct tu_device *dev)
 {
-   /* No-op */
+   kgsl_bo_cache_drain_device(dev);
 }
 
 static int
'''


def replace_exact(path: Path, old: str, new: str, label: str) -> None:
    src = path.read_text()
    c = src.count(old)
    if c != 1:
        raise RuntimeError(f"{label}: expected 1 match in {path.name}, found {c}")
    path.write_text(src.replace(old, new, 1))


def patch_query_waits(mesa_dir: Path) -> None:
    """Apply Asterwake's in-tree query-waits.patch semantics cleanly to Mesa da3f9ea9b1."""
    tu = mesa_dir / "src/freedreno/vulkan"

    replace_exact(
        tu / "tu_cmd_buffer.h",
        "   bool has_zpass_done_sample_count_write_in_rp;\n",
        "   bool has_zpass_done_sample_count_write_in_rp;\n"
        "   /* A wait for idle is in draw_epilogue_cs for the pass's occlusion query\n"
        "    * ends (emit_end_occlusion_query): their available writes follow it.\n"
        "    */\n"
        "   bool occlusion_epilogue_wfi;\n"
        "   bool occlusion_wait_pending; /* accumulated since the last in-pass wait */\n",
        "query-waits:tu_cmd_buffer.h",
    )

    replace_exact(
        tu / "tu_device.h",
        "   const struct fd_dev_info *info;\n",
        "   const struct fd_dev_info *info;\n"
        "   uint8_t oq_wfi; /* 0 per query, 1 per primary sysmem pass, 2 per primary pass with predicate ordering */\n",
        "query-waits:tu_device.h",
    )

    replace_exact(
        tu / "tu_device.cc",
        "static const VkSampleCountFlags sample_location_counts =\n"
        "   VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT; /* Note: update nir_shader_compiler_options.max_samples when changing this. */\n",
        "static const VkSampleCountFlags sample_location_counts =\n"
        "   VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT; /* Note: update nir_shader_compiler_options.max_samples when changing this. */\n\n"
        "/* Only chips with event-written sample counts can batch these waits.\n"
        " * Only advertise the switch where the query path below can honor it.\n"
        " */\n"
        "static bool\n"
        "tu_supports_oq_wfi(const struct fd_dev_info *info)\n"
        "{\n"
        "   return (info->chip == 7 || info->chip == 8) &&\n"
        "          info->props.has_event_write_sample_count;\n"
        "}\n\n"
        "static uint8_t\n"
        "tu_oq_wfi_mode(const struct fd_dev_info *info)\n"
        "{\n"
        "   if (!tu_supports_oq_wfi(info))\n"
        "      return 0;\n\n"
        "   const char *mode = getenv(\"TU_OQ_WFI\");\n"
        "   if (!mode)\n"
        "      return debug_get_bool_option(\"TU_OQ_NO_WFI\", false) ? 2 : 0;\n"
        "   return !strcmp(mode, \"2\") ? 2 : !strcmp(mode, \"1\") ? 1 : 0;\n"
        "}\n",
        "query-waits:tu_device.cc:helpers",
    )

    replace_exact(
        tu / "tu_device.cc",
        '   snprintf(p->driverInfo, VK_MAX_DRIVER_INFO_SIZE,\n'
        '            "Mesa " PACKAGE_VERSION MESA_GIT_SHA1);\n',
        '   snprintf(p->driverInfo, VK_MAX_DRIVER_INFO_SIZE,\n'
        '            "Mesa " PACKAGE_VERSION MESA_GIT_SHA1 "%s",\n'
        '            tu_supports_oq_wfi(pdevice->info) ? " [tu-oq-wfi]" : "");\n',
        "query-waits:tu_device.cc:driverInfo",
    )

    replace_exact(
        tu / "tu_device.cc",
        "      device->dev_info = info;\n"
        "      device->info = &device->dev_info;\n",
        "      device->dev_info = info;\n"
        "      device->info = &device->dev_info;\n"
        "      device->oq_wfi = tu_oq_wfi_mode(&info);\n",
        "query-waits:tu_device.cc:oq_wfi",
    )

    replace_exact(
        tu / "tu_cs.h",
        "tu_cs_emit_wfi(struct tu_cs *cs)\n"
        "{\n"
        "   tu_cs_emit_pkt7(cs, CP_WAIT_FOR_IDLE, 0);\n"
        "}\n",
        "tu_cs_emit_wfi(struct tu_cs *cs)\n"
        "{\n"
        "   tu_cs_emit_pkt7(cs, CP_WAIT_FOR_IDLE, 0);\n"
        "}\n\n"
        "template <chip CHIP>\n"
        "static inline void\n"
        "emit_counter_barrier(struct tu_cs *cs)\n"
        "{\n"
        "   tu_cs_emit_wfi(cs);\n\n"
        "   if (CHIP >= A8XX) {\n"
        "      tu_cs_emit_pkt7(cs, CP_BARRIER, 1);\n"
        "      tu_cs_emit(cs, 1);\n"
        "   }\n"
        "}\n",
        "query-waits:tu_cs.h",
    )

    replace_exact(
        tu / "tu_query_pool.cc",
        "template <chip CHIP>\n"
        "static inline void\n"
        "emit_counter_barrier(struct tu_cs *cs)\n"
        "{\n"
        "   tu_cs_emit_wfi(cs);\n\n"
        "   if (CHIP >= A8XX) {\n"
        "      tu_cs_emit_pkt7(cs, CP_BARRIER, 1);\n"
        "      tu_cs_emit(cs, 1);\n"
        "   }\n"
        "}\n\n",
        "",
        "query-waits:tu_query_pool.cc:rm_dup",
    )

    replace_exact(
        tu / "tu_query_pool.cc",
        "      tu_cs_emit_qw(cs, begin_iova);\n\n"
        "      emit_counter_barrier<CHIP>(cs);\n",
        "      tu_cs_emit_qw(cs, begin_iova);\n\n"
        "      /* Only a primary pass provides a common point before the first\n"
        "       * availability write. Keep the normal barrier on predicated draws.\n"
        "       */\n"
        "      const unsigned mode = cmdbuf->device->physical_device->oq_wfi;\n"
        "      const bool in_draw_pass = (cmdbuf->state.pass != NULL && cs == &cmdbuf->draw_cs);\n"
        "      if (in_draw_pass && cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&\n"
        "          (mode == 2 || (mode == 1 && TU_DEBUG(SYSMEM))) &&\n"
        "          !cmdbuf->state.predication_active) {\n"
        "         if (!cmdbuf->state.rp.occlusion_epilogue_wfi) {\n"
        "            emit_counter_barrier<CHIP>(&cmdbuf->draw_epilogue_cs);\n"
        "            cmdbuf->state.rp.occlusion_epilogue_wfi = true;\n"
        "         }\n"
        "         cmdbuf->state.rp.occlusion_wait_pending = true;\n"
        "      } else {\n"
        "         emit_counter_barrier<CHIP>(cs);\n"
        "      }\n",
        "query-waits:tu_query_pool.cc:defer",
    )

    replace_exact(
        tu / "tu_cmd_buffer.cc",
        "   tu_lrz_merge_stencil_tag_state_at_rp_boundary(cmd, *src, cs);\n\n"
        "   struct tu_render_pass_state *dst = &cmd->state.rp;\n",
        "   tu_lrz_merge_stencil_tag_state_at_rp_boundary(cmd, *src, cs);\n\n"
        "   struct tu_render_pass_state *dst = &cmd->state.rp;\n"
        "   /* An appended stream may begin with its own conditional draws. It\n"
        "    * could not see our pending events while recording. Its own final\n"
        "    * batch, if any, becomes the pending batch of the combined stream.\n"
        "    */\n"
        "   if (dst->occlusion_wait_pending) {\n"
        "      if (cmd->device->physical_device->info->chip == A8XX)\n"
        "         emit_counter_barrier<A8XX>(cs);\n"
        "      else\n"
        "         emit_counter_barrier<A7XX>(cs);\n"
        "   }\n"
        "   dst->occlusion_wait_pending = src->occlusion_wait_pending;\n"
        "   dst->occlusion_epilogue_wfi |= src->occlusion_epilogue_wfi;\n\n",
        "query-waits:tu_cmd_buffer.cc:merge",
    )

    replace_exact(
        tu / "tu_cmd_buffer.cc",
        "   /* Wait for any writes to the predicate to land */\n"
        "   if (cmd->state.pass)\n",
        "   /* A pass-end wait orders availability, but comes too late for\n"
        "    * CP_DRAW_PRED_ENABLE_GLOBAL within the draw stream. Drain deferred\n"
        "    * sample events before setting up the next global predicate.\n"
        "    */\n"
        "   if (cmd->state.pass && cmd->state.rp.occlusion_wait_pending) {\n"
        "      emit_counter_barrier<CHIP>(cs);\n"
        "      cmd->state.rp.occlusion_wait_pending = false;\n"
        "   }\n\n"
        "   /* Wait for any writes to the predicate to land */\n"
        "   if (cmd->state.pass)\n",
        "query-waits:tu_cmd_buffer.cc:cond_render",
    )
    print("Applied in-tree query-waits.patch ([tu-oq-wfi]) cleanly", flush=True)


def patch_upstream_cherrypicks(mesa_dir: Path) -> None:
    """Apply a1715ff7, 7f2a03c1, and cc358607 cleanly to Mesa da3f9ea9b1."""
    tu = mesa_dir / "src/freedreno/vulkan"

    # 1. a1715ff7 (MR 47374): skip dynamic descriptor copies on purely static binds
    replace_exact(
        tu / "tu_cmd_buffer.cc",
        "   if (dynamic_offset_offset) {\n"
        "      descriptors_state->max_dynamic_offset_size =\n",
        "   /* dynamic_offset_offset also counts sets below firstSet, so only\n"
        "    * refresh the reserved set when dyn_idx wrote new dynamic descriptors.\n"
        "    */\n"
        "   if (dyn_idx) {\n"
        "      descriptors_state->max_dynamic_offset_size =\n",
        "a1715ff7",
    )

    # 2. 7f2a03c1: preserve VS state invalidation when uploading indirect driver_params UBO
    cb_path = tu / "tu_cmd_buffer.cc"
    replace_exact(
        cb_path,
        "static void\ntu6_emit_vs_params(struct tu_cmd_buffer *cmd,\n",
        "template <chip CHIP>\nstatic void\ntu6_emit_vs_params(struct tu_cmd_buffer *cmd,\n",
        "7f2a03c1:sig",
    )
    replace_exact(
        cb_path,
        "   uint32_t vs_params_size = 0;\n"
        "   if (!indirect)\n"
        "      vs_params_size += 3; /* VFD regs (3) */\n",
        "   const bool emit_indirect_ubo_state = need_ubo && indirect_draw_cs;\n\n"
        "   uint32_t vs_params_size = 0;\n"
        "   if (!indirect)\n"
        "      vs_params_size += 3; /* VFD regs (3) */\n"
        "   if (emit_indirect_ubo_state)\n"
        "      vs_params_size += 2; /* SP_UPDATE_CNTL (2) */\n",
        "7f2a03c1:size",
    )
    replace_exact(
        cb_path,
        "   if (!indirect) {\n"
        "      tu_cs_emit_regs(&cs,\n"
        "                      A6XX_VFD_INDEX_OFFSET(vertex_offset),\n"
        "                      A6XX_VFD_INSTANCE_START_OFFSET(first_instance));\n"
        "   }\n",
        "   if (!indirect) {\n"
        "      tu_cs_emit_regs(&cs,\n"
        "                      A6XX_VFD_INDEX_OFFSET(vertex_offset),\n"
        "                      A6XX_VFD_INSTANCE_START_OFFSET(first_instance));\n"
        "   }\n\n"
        "   if (emit_indirect_ubo_state) {\n"
        "      /* Preserve VS state invalidation from tu6_emit_empty_vs_params() so\n"
        "       * prior CP_LOAD_STATE6_GEOM constant loads cannot override DST_OFF.\n"
        "       */\n"
        "      tu_cs_emit_regs(&cs, SP_UPDATE_CNTL(CHIP, .vs_state = true));\n"
        "   }\n",
        "7f2a03c1:emit",
    )
    replace_exact(
        cb_path,
        "   if (need_ubo && indirect_draw_cs) {\n"
        "      tu_cs_emit_pkt7(indirect_draw_cs, CP_SET_DRAW_STATE, 3);\n",
        "   if (emit_indirect_ubo_state) {\n"
        "      tu_cs_emit_pkt7(indirect_draw_cs, CP_SET_DRAW_STATE, 3);\n",
        "7f2a03c1:set_state",
    )
    cb_src = cb_path.read_text()
    cb_new, n_calls = re.subn(r"\btu6_emit_vs_params\(", "tu6_emit_vs_params<CHIP>(", cb_src)
    # Restore the definition signature itself (matched once above)
    cb_new = cb_new.replace(
        "template <chip CHIP>\nstatic void\ntu6_emit_vs_params<CHIP>(",
        "template <chip CHIP>\nstatic void\ntu6_emit_vs_params(",
        1,
    )
    if n_calls != 12:
        raise RuntimeError(f"7f2a03c1: expected 12 matches (1 def + 11 calls), got {n_calls}")
    cb_path.write_text(cb_new)

    # 3. cc358607 (MR 47429): disable LRZ write when FS reads input attachments
    replace_exact(
        cb_path,
        "   /* If custom resolve writes depth LRZ shouldn't be used for it. */\n"
        "   if (new_subpass->custom_resolve) {\n"
        "      if (new_subpass->depth_stencil_attachment.attachment != VK_ATTACHMENT_UNUSED) {\n"
        '         tu_lrz_disable_during_renderpass<CHIP>(cmd, "Custom resolve writes depth");\n'
        "      } else {\n"
        "         cmd->state.dirty |= TU_CMD_DIRTY_LRZ;\n"
        "      }\n"
        "      return;\n"
        "   }\n",
        "   /* LRZ state depends on tu_subpass::input_attachments_written */\n"
        "   cmd->state.dirty |= TU_CMD_DIRTY_LRZ;\n\n"
        "   /* If custom resolve writes depth LRZ shouldn't be used for it. */\n"
        "   if (new_subpass->custom_resolve) {\n"
        "      if (new_subpass->depth_stencil_attachment.attachment != VK_ATTACHMENT_UNUSED)\n"
        '         tu_lrz_disable_during_renderpass<CHIP>(cmd, "Custom resolve writes depth");\n'
        "      return;\n"
        "   }\n",
        "cc358607:tu_cmd_buffer.cc",
    )
    replace_exact(
        tu / "tu_lrz.cc",
        '      tu_lrz_disable_write_for_rp(cmd, "Depth write + blending");\n   }\n',
        '      tu_lrz_disable_write_for_rp(cmd, "Depth write + blending");\n   }\n\n'
        "   /* Reading input attachments is the same case as blending: the draw reads\n"
        "    * results of earlier draws, which may be culled by LRZ writes of later\n"
        "    * draws. Only a problem if written in this or an earlier subpass.\n"
        "    */\n"
        "   if (fs->fs.reads_input_attachments && cmd->state.subpass->input_attachments_written &&\n"
        "       z_write_enable && !cmd->device->instance->drirc.misc.disable_conservative_lrz) {\n"
        '      tu_lrz_disable_write_for_rp(cmd, "Depth write + input attachment read");\n'
        "   }\n",
        "cc358607:tu_lrz.cc",
    )
    replace_exact(
        tu / "tu_pass.h",
        "   bool feedback_invalidate;\n",
        "   bool feedback_invalidate;\n\n"
        "   /* True if some input attachment may have been written as a color or\n"
        "    * depth/stencil attachment in this or an earlier subpass.\n"
        "    */\n"
        "   bool input_attachments_written;\n",
        "cc358607:tu_pass.h",
    )
    replace_exact(
        tu / "tu_pass.cc",
        "   STACK_ARRAY_FINISH(written);\n}\n\nstatic void\ntu_render_pass_check_feedback_loop",
        "   STACK_ARRAY_FINISH(written);\n}\n\n"
        "static void\n"
        "tu_render_pass_mark_input_attachments_written(struct tu_render_pass *pass)\n"
        "{\n"
        "   if (pass->attachment_count == 0)\n"
        "      return;\n\n"
        "   STACK_ARRAY(bool, written, pass->attachment_count);\n"
        "   memset(written, 0, pass->attachment_count);\n\n"
        "   for (unsigned i = 0; i < pass->subpass_count; i++) {\n"
        "      struct tu_subpass *subpass = &pass->subpasses[i];\n"
        "      for (unsigned j = 0; j < subpass->color_count; j++) {\n"
        "         uint32_t a = subpass->color_attachments[j].attachment;\n"
        "         if (a != VK_ATTACHMENT_UNUSED)\n"
        "            written[a] = true;\n"
        "      }\n"
        "      if (subpass->depth_stencil_attachment.attachment != VK_ATTACHMENT_UNUSED)\n"
        "         written[subpass->depth_stencil_attachment.attachment] = true;\n"
        "      for (unsigned j = 0; j < subpass->input_count; j++) {\n"
        "         uint32_t a = subpass->input_attachments[j].attachment;\n"
        "         if (a != VK_ATTACHMENT_UNUSED && written[a])\n"
        "            subpass->input_attachments_written = true;\n"
        "      }\n"
        "   }\n"
        "   STACK_ARRAY_FINISH(written);\n"
        "}\n\nstatic void\ntu_render_pass_check_feedback_loop",
        "cc358607:tu_pass.cc:fn",
    )
    replace_exact(
        tu / "tu_pass.cc",
        "   tu_render_pass_patch_input_gmem(pass);\n\n   tu_render_pass_check_feedback_loop(pass);",
        "   tu_render_pass_patch_input_gmem(pass);\n"
        "   tu_render_pass_mark_input_attachments_written(pass);\n\n"
        "   tu_render_pass_check_feedback_loop(pass);",
        "cc358607:tu_pass.cc:call",
    )
    replace_exact(
        tu / "tu_pass.cc",
        "      resolve_subpass->input_attachments = cmd_buffer->dynamic_input_attachments;\n"
        "      resolve_subpass->multiview_mask = info->viewMask;",
        "      resolve_subpass->input_attachments = cmd_buffer->dynamic_input_attachments;\n"
        "      resolve_subpass->input_attachments_written = true;\n"
        "      resolve_subpass->multiview_mask = info->viewMask;",
        "cc358607:tu_pass.cc:dyn_resolve",
    )
    replace_exact(
        tu / "tu_pass.cc",
        "   subpass->input_attachments = cmd_buffer->dynamic_input_attachments;\n"
        "   subpass->unresolve_attachments = cmd_buffer->dynamic_unresolve_attachments;",
        "   subpass->input_attachments = cmd_buffer->dynamic_input_attachments;\n"
        "   subpass->input_attachments_written = true;\n"
        "   subpass->unresolve_attachments = cmd_buffer->dynamic_unresolve_attachments;",
        "cc358607:tu_pass.cc:dyn_subpass",
    )
    replace_exact(
        tu / "tu_pass.cc",
        "   subpass->input_count = 0;\n"
        "   subpass->samples = static_cast<VkSampleCountFlagBits>(0);",
        "   subpass->input_count = 0;\n"
        "   subpass->input_attachments_written = true;\n"
        "   subpass->samples = static_cast<VkSampleCountFlagBits>(0);",
        "cc358607:tu_pass.cc:dyn_inherit",
    )
    replace_exact(
        tu / "tu_shader.h",
        "         uint16_t dynamic_input_attachments_used;\n",
        "         uint16_t dynamic_input_attachments_used;\n"
        "         bool reads_input_attachments;\n",
        "cc358607:tu_shader.h",
    )
    replace_exact(
        tu / "tu_shader.cc",
        "      shader->fs.dynamic_input_attachments_used |= (1u << (idx / 2));\n",
        "      shader->fs.dynamic_input_attachments_used |= (1u << (idx / 2));\n"
        "   shader->fs.reads_input_attachments = true;\n",
        "cc358607:tu_shader.cc",
    )
    print("Applied upstream cherry-picks a1715ff7, 7f2a03c1, cc358607 cleanly", flush=True)


def patch_ir3_sched_lower_live(mesa_dir: Path) -> None:
    """Opt-in Vauzi-17 63-ir3-sched-prefer-lower-live (default FALSE)."""
    sched = mesa_dir / "src/freedreno/ir3/ir3_sched.c"
    replace_exact(
        sched,
        "   unsigned chosen_distance = 0;\n\n"
        "   /* Pick the max delay of the remaining ready set. */\n",
        "   unsigned chosen_distance = 0;\n"
        "   int chosen_live = 0;\n\n"
        "   /* Pick the max delay of the remaining ready set. */\n",
        "63-ir3-sched:decl",
    )
    replace_exact(
        sched,
        "      unsigned distance = nearest_use(n->instr);\n\n"
        "      if (!chosen || rank > chosen_rank ||\n"
        "          (rank == chosen_rank && distance < chosen_distance)) {\n"
        "         chosen = n;\n"
        "         chosen_distance = distance;\n"
        "         chosen_rank = rank;\n"
        "      }\n",
        "      unsigned distance = nearest_use(n->instr);\n"
        "      int live = live_effect(n->instr);\n\n"
        "      static int prefer_lower_live = -1;\n"
        "      if (prefer_lower_live < 0)\n"
        '         prefer_lower_live = debug_get_bool_option("TU_IR3_SCHED_LOWER_LIVE", false);\n\n'
        "      bool better = !chosen || rank > chosen_rank;\n"
        "      if (!better && rank == chosen_rank) {\n"
        "         if (prefer_lower_live) {\n"
        "            if (live < chosen_live)\n"
        "               better = true;\n"
        "            else if (live == chosen_live && distance < chosen_distance)\n"
        "               better = true;\n"
        "         } else {\n"
        "            if (distance < chosen_distance)\n"
        "               better = true;\n"
        "         }\n"
        "      }\n\n"
        "      if (better) {\n"
        "         chosen = n;\n"
        "         chosen_distance = distance;\n"
        "         chosen_rank = rank;\n"
        "         chosen_live = live;\n"
        "      }\n",
        "63-ir3-sched:loop",
    )
    print("Applied opt-in 63-ir3-sched-prefer-lower-live (default FALSE)", flush=True)


PWR_CONSTRAINT_HELPER = r'''
static void
tu_kgsl_update_pwr_constraint(int fd, uint32_t ctx_id, bool is_new)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *env = os_get_option("TU_PWR_CONSTRAINT");
      enabled = (!env || atoi(env) != 0) ? 1 : 0;
   }
   if (!enabled)
      return;

   typedef void *(*fn_acquire_t)(void);
   typedef float (*fn_headroom_t)(void *, int32_t);
   static int sym_init = 0;
   static void *mgr = NULL;
   static fn_headroom_t get_hr = NULL;
   if (!sym_init) {
      sym_init = 1;
      void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
      if (lib) {
         fn_acquire_t acq = (fn_acquire_t)dlsym(lib, "AThermal_acquireManager");
         get_hr = (fn_headroom_t)dlsym(lib, "AThermal_getThermalHeadroom");
         if (acq && get_hr)
            mgr = acq();
      }
   }

   float hr = (mgr && get_hr) ? get_hr(mgr, 0) : NAN;
   static std::atomic<int> cur_state{-1}; /* -1=unset, 0=none, 1=max */
   int prev = cur_state.load(std::memory_order_relaxed);
   int want = prev;
   if (isnan(hr)) {
      if (is_new)
         want = 1;
      else
         return;
   } else if (hr < 0.75f) {
      want = 1;
   } else if (hr >= 0.80f) {
      want = 0;
   } else if (is_new) {
      want = 0;
   }

   if (!is_new && want == prev)
      return;

   struct kgsl_device_constraint_pwrlevel pwr = {
      .level = KGSL_CONSTRAINT_PWR_MAX,
   };
   struct kgsl_device_constraint constraint = {
      .type = want ? KGSL_CONSTRAINT_PWRLEVEL : KGSL_CONSTRAINT_NONE,
      .context_id = ctx_id,
      .data = want ? &pwr : NULL,
      .size = want ? sizeof(pwr) : 0,
   };
   struct kgsl_device_getproperty prop = {
      .type = KGSL_PROP_PWR_CONSTRAINT,
      .value = &constraint,
      .sizebytes = sizeof(constraint),
   };
   int ret = safe_ioctl(fd, IOCTL_KGSL_SETPROPERTY, &prop);
   if (ret == 0)
      cur_state.store(want, std::memory_order_relaxed);
   if (is_new || want != prev)
      fprintf(stderr, "tu_kgsl: pwr_constraint ctx=%u want=%s hr=%.2f ret=%d errno=%d\n",
              ctx_id, want ? "MAX" : "NONE", isnan(hr) ? -1.0f : hr, ret, ret ? errno : 0);
}
'''


def patch_kgsl_pwr_constraint(mesa_dir: Path) -> None:
    kgsl_cc = mesa_dir / "src/freedreno/vulkan/tu_knl_kgsl.cc"
    src = kgsl_cc.read_text()

    anchor_hdr = '#include "tu_rmv.h"\n'
    if anchor_hdr not in src:
        raise RuntimeError("tu_knl_kgsl.cc header anchor not found")
    src = src.replace(anchor_hdr, '#include <atomic>\n#include <dlfcn.h>\n#include <math.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include "util/os_misc.h"\n' + anchor_hdr, 1)

    anchor_helper = 'static int\nkgsl_submitqueue_new('
    if anchor_helper not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_submitqueue_new signature not found")
    src = src.replace(anchor_helper, PWR_CONSTRAINT_HELPER + '\n' + anchor_helper, 1)

    anchor_new = '   queue->msm_queue_id = req.drawctxt_id;\n\n   return 0;\n}'
    repl_new = (
        '   queue->msm_queue_id = req.drawctxt_id;\n'
        '   tu_kgsl_update_pwr_constraint(dev->physical_device->local_fd, queue->msm_queue_id, true);\n\n'
        '   return 0;\n}'
    )
    if anchor_new not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_submitqueue_new anchor not found")
    src = src.replace(anchor_new, repl_new, 1)

    anchor_sub = '#if HAVE_PERFETTO\n   if (profiling_buffer) {\n      struct tu_perfetto_clocks clocks = { 0 };\n      tu_perfetto_end_submit(queue, queue->device->submit_count,'
    repl_sub = (
        '   {\n'
        '      static std::atomic<uint64_t> pwr_submit_ctr{0};\n'
        '      if ((pwr_submit_ctr.fetch_add(1, std::memory_order_relaxed) + 1) % 1000 == 0)\n'
        '         tu_kgsl_update_pwr_constraint(queue->device->physical_device->local_fd,\n'
        '                                       queue->msm_queue_id, false);\n'
        '   }\n\n' + anchor_sub
    )
    if anchor_sub not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_queue_submit anchor not found")
    src = src.replace(anchor_sub, repl_sub, 1)

    kgsl_cc.write_text(src)
    print("Patched tu_knl_kgsl.cc with thermal-gated KGSL_PROP_PWR_CONSTRAINT", flush=True)


NDK_VER = "r27c"
NDK_URL = f"https://dl.google.com/android/repository/android-ndk-{NDK_VER}-linux.zip"
API = 29
SDK = 36


def run(cmd: list[str], cwd: Path | None = None, env: dict | None = None) -> None:
    print(f"+ {' '.join(cmd)}", flush=True)
    subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=env, check=True)


def fetch(url: str, dst: Path) -> None:
    print(f"Downloading {url} -> {dst}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "asterwake-turnip-a750"})
    with urllib.request.urlopen(req, timeout=180) as r, open(dst, "wb") as f:
        shutil.copyfileobj(r, f)


def check_16kb_elf(so_path: Path) -> None:
    data = so_path.read_bytes()
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    loads = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        t, _f, o, v, _p, _fs, _ms, a = struct.unpack_from("<IIQQQQQQ", data, off)
        if t == 1:
            loads.append((a, o % a == v % a))
    ok = len(loads) > 0 and all(a >= 0x4000 and cong for a, cong in loads)
    print(f"PT_LOAD check: n={len(loads)} aligns={[hex(a) for a, _ in loads]} all_ok={ok}", flush=True)
    if not ok:
        raise RuntimeError("ELF is not 16 KB PT_LOAD aligned/congruent")


def main() -> int:
    work = Path("/tmp/turnip_a750_work")
    out_dir = Path("/kaggle/working") if Path("/kaggle/working").is_dir() else Path("./out")
    work.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Build deps
    run(["apt-get", "update", "-qq"])
    run(["apt-get", "install", "-y", "-qq", "glslang-tools", "bison", "flex"])
    run([sys.executable, "-m", "pip", "install", "-q", "meson>=1.4", "ninja", "mako", "pyyaml", "packaging"])

    # 2. Fetch Android NDK if absent
    ndk_dir = work / f"android-ndk-{NDK_VER}"
    if not ndk_dir.is_dir():
        for cand in [Path("/opt/android-ndk"), Path(os.environ.get("ANDROID_NDK_HOME", "/nonexistent"))]:
            if (cand / "toolchains/llvm/prebuilt/linux-x86_64/bin").is_dir():
                ndk_dir = cand
                break
    if not (ndk_dir / "toolchains/llvm/prebuilt/linux-x86_64/bin").is_dir():
        ndk_zip = work / f"ndk-{NDK_VER}.zip"
        if not ndk_zip.is_file():
            run(["curl", "-fsSL", "-o", str(ndk_zip), NDK_URL])
        run(["unzip", "-q", str(ndk_zip), "-d", str(work)])
        ndk_zip.unlink(missing_ok=True)
    tc = ndk_dir / "toolchains/llvm/prebuilt/linux-x86_64/bin"
    print(f"Using NDK toolchain: {tc}", flush=True)

    # 3. Fetch Mesa at exact da3f9ea9b1 tarball
    mesa_dir = work / f"mesa-{MESA_COMMIT}"
    if not mesa_dir.is_dir():
        tar_p = work / "mesa.tar.gz"
        run(["curl", "-fsSL", "-o", str(tar_p),
             f"https://gitlab.freedesktop.org/mesa/mesa/-/archive/{MESA_COMMIT}/mesa-{MESA_COMMIT}.tar.gz"])
        run(["tar", "-xzf", str(tar_p), "-C", str(work)])
        tar_p.unlink(missing_ok=True)
        cands = [p for p in work.glob("mesa-*") if p.is_dir()]
        if not cands:
            raise RuntimeError("Mesa archive did not extract")
        if cands[0] != mesa_dir:
            cands[0].rename(mesa_dir)

    # 4. Fetch & apply clean A750-safe Swap2-Turnip patches (NO 0010!)
    pdir = work / "patches"
    pdir.mkdir(exist_ok=True)
    applied = []
    for name in PATCHES:
        p = pdir / name
        fetch(f"{RAW_BASE}/{name}", p)
        res = subprocess.run(["patch", "-p1", "--dry-run", "--batch", "-i", str(p)], cwd=str(mesa_dir), capture_output=True, text=True)
        if res.returncode != 0:
            print(f"WARNING: patch {name} dry-run failed:\n{res.stdout}\n{res.stderr}", flush=True)
            raise RuntimeError(f"Patch {name} did not apply cleanly to Mesa {MESA_COMMIT}")
        run(["patch", "-p1", "--batch", "-i", str(p)], cwd=mesa_dir)
        applied.append(name)

    # 4b. Apply in-tree query-waits.patch ([tu-oq-wfi]) + upstream cherry-picks + opt-in ir3 sched
    patch_query_waits(mesa_dir)
    applied.append("query-waits.patch")
    patch_upstream_cherrypicks(mesa_dir)
    applied.extend(["upstream-a1715ff7", "upstream-7f2a03c1", "upstream-cc358607"])
    patch_ir3_sched_lower_live(mesa_dir)
    applied.append("63-ir3-sched-prefer-lower-live-optin")

    # 4c. Apply keks2293 0090 + 0093 (suballocator wider recycle + idle rollover)
    for name in KEKS_PATCHES:
        p = pdir / name
        fetch(f"{KEKS_BASE}/{name}", p)
        res = subprocess.run(["patch", "-p1", "--dry-run", "--batch", "-i", str(p)], cwd=str(mesa_dir), capture_output=True, text=True)
        if res.returncode != 0:
            print(f"WARNING: keks patch {name} dry-run failed:\n{res.stdout}\n{res.stderr}", flush=True)
            raise RuntimeError(f"Patch {name} did not apply cleanly to Mesa {MESA_COMMIT}")
        run(["patch", "-p1", "--batch", "-i", str(p)], cwd=mesa_dir)
        applied.append(name)

    # 4d. Apply 0020-kgsl-bo-recycle-cache.patch + thermal-gated KGSL_PROP_PWR_CONSTRAINT
    bo_p = pdir / "0020-kgsl-bo-recycle-cache.patch"
    bo_p.write_text(BO_CACHE_PATCH)
    res = subprocess.run(["patch", "-p1", "--dry-run", "--batch", "-i", str(bo_p)], cwd=str(mesa_dir), capture_output=True, text=True)
    if res.returncode != 0:
        print(f"WARNING: 0020-kgsl-bo-recycle-cache.patch dry-run failed:\n{res.stdout}\n{res.stderr}", flush=True)
        raise RuntimeError("0020-kgsl-bo-recycle-cache.patch did not apply cleanly")
    run(["patch", "-p1", "--batch", "-i", str(bo_p)], cwd=mesa_dir)
    applied.append("0020-kgsl-bo-recycle-cache.patch")

    patch_kgsl_pwr_constraint(mesa_dir)
    applied.append("kgsl-thermal-pwr-constraint")

    # 5. Cross-file with 16 KB page alignment
    empty_pc = work / "pkgconfig-empty"
    empty_pc.mkdir(exist_ok=True)
    cross = work / "android-aarch64.cross"
    cross.write_text(f"""[binaries]
ar = '{tc}/llvm-ar'
c = ['{tc}/aarch64-linux-android{API}-clang']
cpp = ['{tc}/aarch64-linux-android{API}-clang++']
c_ld = 'lld'
cpp_ld = 'lld'
strip = '{tc}/llvm-strip'
pkg-config = ['env', 'PKG_CONFIG_LIBDIR={empty_pc}', '/usr/bin/pkg-config']

[built-in options]
cpp_args = ['-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-Wno-c++11-narrowing']
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_link_args = ['-static-libstdc++', '-Wl,-z,max-page-size=16384']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
""")

    build_dir = work / "build-android"
    if not (build_dir / "build.ninja").is_file():
        res = subprocess.run([
            "meson", "setup", str(build_dir), str(mesa_dir),
            "--cross-file", str(cross),
            "-Dbuildtype=release", "-Db_ndebug=true", "-Dstrip=true",
            "-Dplatforms=android", f"-Dplatform-sdk-version={SDK}", "-Dandroid-stub=true",
            "-Dandroid-libbacktrace=disabled",
            "-Dgallium-drivers=", "-Dvulkan-drivers=freedreno", "-Dfreedreno-kmds=kgsl",
            "-Dvulkan-beta=true", "-Degl=disabled", "-Dgles1=disabled", "-Dgles2=disabled",
            "-Dopengl=false", "-Dglx=disabled",
            "-Dllvm=disabled", "-Dzstd=disabled", "-Dexpat=disabled", "-Dvalgrind=disabled",
            "-Dlibunwind=disabled", "-Dcpp_rtti=false", "-Db_lto=false",
        ], capture_output=True, text=True)
        print(res.stdout, flush=True)
        if res.returncode != 0:
            print(res.stderr, flush=True)
            ml = build_dir / "meson-logs/meson-log.txt"
            if ml.is_file():
                print("=== meson-log.txt tail ===\n" + ml.read_text()[-3000:], flush=True)
            raise RuntimeError("meson setup failed")

    ncpu = str(os.cpu_count() or 4)
    run(["ninja", f"-j{ncpu}", "-C", str(build_dir), "src/freedreno/vulkan/libvulkan_freedreno.so"])

    raw_so = build_dir / "src/freedreno/vulkan/libvulkan_freedreno.so"
    out_so = out_dir / "libvulkan_freedreno.so"
    run([f"{tc}/llvm-strip", "--strip-unneeded", "-o", str(out_so), str(raw_so)])
    check_16kb_elf(out_so)

    sha256 = hashlib.sha256(out_so.read_bytes()).hexdigest()
    meta = {
        "schemaVersion": 1,
        "name": "Turnip_A750_LazyPvtmem",
        "description": (
            f"Adreno 750 Turnip v6 (Mesa {MESA_COMMIT} + 0001 0005c 0007 0012 0013 0014 0019 "
            "+ query-waits.patch [tu-oq-wfi] + 0020 BO cache + a1715ff7 7f2a03c1 cc358607 "
            "+ keks 0090/0093 + opt-in ir3-sched-lower-live + thermal-gated KGSL_PROP_PWR_CONSTRAINT)"
        ),
        "author": "asterwake-a750",
        "packageVersion": "6",
        "vendor": "Mesa",
        "driverVersion": "Vulkan 1.4",
        "minApi": API,
        "libraryName": "libvulkan_freedreno.so",
        "sha256": sha256,
        "patches": applied,
    }
    meta_p = out_dir / "meta.json"
    meta_p.write_text(json.dumps(meta, indent=2) + "\n")

    zip_p = out_dir / "Turnip_A750_LazyPvtmem.zip"
    with zipfile.ZipFile(zip_p, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(meta_p, "meta.json")
        z.write(out_so, "libvulkan_freedreno.so")

    print(f"SUCCESS: {out_so} ({out_so.stat().st_size} bytes) sha256={sha256}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
