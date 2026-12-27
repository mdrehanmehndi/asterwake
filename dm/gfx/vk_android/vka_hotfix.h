#pragma once
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#define ASTERWAKE_HOTFIX_MAGIC 0x41574846u /* "AWHF" */
#define ASTERWAKE_HOTFIX_ABI_MAJOR 1u
#define ASTERWAKE_HOTFIX_ABI_MINOR 0u

int nativeVerifyHotfixAbi(uint32_t *out_magic, uint32_t *out_major, uint32_t *out_minor);

void vka_hotfix_frame_presented(uint64_t frame);
void vka_hotfix_probe_caps(VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceFeatures2 get_f2,
                           PFN_vkEnumerateDeviceExtensionProperties enum_ext);
void vka_hotfix_note_arena_bytes(uint64_t bytes);
void vka_hotfix_note_occl_query(void);
void vka_hotfix_note_ndsr_hit(void);
void vka_hotfix_note_gmem_vs(int sites);
void vka_hotfix_note_fp16(int ops);
void vka_hotfix_note_fp16_skip_nan(void);
void vka_hotfix_note_fp16_err(void);
void vka_hotfix_note_vs_sink(int ops);
void vka_hotfix_note_sgsr2(int used_depth, int cam_reset);
void vka_hotfix_stats_line(uint64_t frame);
