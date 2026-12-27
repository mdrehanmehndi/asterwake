#include "vka.h"
#include "vka_hotfix.h"
#include "vka_memu.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Atomic int g_lock_cleared;
static _Atomic int g_caps_ready;
static char g_caps_line[256];
static _Atomic uint64_t g_arena_bytes_peak;
static _Atomic uint64_t g_occl_queries;
static _Atomic uint64_t g_ndsr_hits;
static _Atomic uint64_t g_gmem_vs_hits;
static _Atomic uint64_t g_gmem_vs_sites;
static _Atomic uint64_t g_fp16_mods;
static _Atomic uint64_t g_fp16_ops;
static _Atomic uint64_t g_fp16_errs;
static _Atomic uint64_t g_fp16_skipped_nan;
static _Atomic uint64_t g_vs_sink_mods;
static _Atomic uint64_t g_vs_sink_ops;
static _Atomic uint64_t g_sgsr2_evals;
static _Atomic uint64_t g_sgsr2_depth_hits;
static _Atomic uint64_t g_sgsr2_cam_resets;

/* Exported ABI guard checked by HotfixLoader / nxlaunch before executing the runtime. */
__attribute__((visibility("default")))
int nativeVerifyHotfixAbi(uint32_t *out_magic, uint32_t *out_major, uint32_t *out_minor) {
    if (out_magic) *out_magic = ASTERWAKE_HOTFIX_MAGIC;
    if (out_major) *out_major = ASTERWAKE_HOTFIX_ABI_MAJOR;
    if (out_minor) *out_minor = ASTERWAKE_HOTFIX_ABI_MINOR;
    return 1;
}

void vka_hotfix_frame_presented(uint64_t frame) {
    if (frame < 30) return;
    if (atomic_load_explicit(&g_lock_cleared, memory_order_relaxed)) return;
    if (atomic_exchange(&g_lock_cleared, 1)) return;
#if defined(__ANDROID__)
    /* Re-emit startup caps once Frame 30 is live so latest.log always captures them. */
    if (atomic_load_explicit(&g_caps_ready, memory_order_acquire) && g_caps_line[0]) {
        VLOG("%s", g_caps_line);
    }
#endif
    const char *lock = getenv("DM_HOTFIX_LOCK");
    if (!lock || !*lock) return;
    if (unlink(lock) == 0) {
        VLOGQ(perf, "[hotfix] frame %llu presented cleanly: cleared boot lock %s",
              (unsigned long long)frame, lock);
    }
}

void vka_hotfix_note_arena_bytes(uint64_t bytes) {
    uint64_t cur = atomic_load_explicit(&g_arena_bytes_peak, memory_order_relaxed);
    while (bytes > cur && !atomic_compare_exchange_weak_explicit(
            &g_arena_bytes_peak, &cur, bytes, memory_order_relaxed, memory_order_relaxed)) {}
}

void vka_hotfix_note_occl_query(void) {
    atomic_fetch_add_explicit(&g_occl_queries, 1, memory_order_relaxed);
}

void vka_hotfix_note_ndsr_hit(void) {
    atomic_fetch_add_explicit(&g_ndsr_hits, 1, memory_order_relaxed);
}

void vka_hotfix_note_gmem_vs(int sites) {
    if (sites <= 0) return;
    atomic_fetch_add_explicit(&g_gmem_vs_hits, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_gmem_vs_sites, (uint64_t)sites, memory_order_relaxed);
}

void vka_hotfix_note_fp16(int ops) {
    if (ops <= 0) return;
    atomic_fetch_add_explicit(&g_fp16_mods, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fp16_ops, (uint64_t)ops, memory_order_relaxed);
}

void vka_hotfix_note_fp16_skip_nan(void) {
    atomic_fetch_add_explicit(&g_fp16_skipped_nan, 1, memory_order_relaxed);
}

void vka_hotfix_note_fp16_err(void) {
    atomic_fetch_add_explicit(&g_fp16_errs, 1, memory_order_relaxed);
}

void vka_hotfix_note_vs_sink(int ops) {
    if (ops <= 0) return;
    atomic_fetch_add_explicit(&g_vs_sink_mods, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_vs_sink_ops, (uint64_t)ops, memory_order_relaxed);
}

void vka_hotfix_note_sgsr2(int used_depth, int cam_reset) {
    atomic_fetch_add_explicit(&g_sgsr2_evals, 1, memory_order_relaxed);
    if (used_depth) atomic_fetch_add_explicit(&g_sgsr2_depth_hits, 1, memory_order_relaxed);
    if (cam_reset) atomic_fetch_add_explicit(&g_sgsr2_cam_resets, 1, memory_order_relaxed);
}

/* Phase 0 startup capability probe: Fragment Shading Rate + Qualcomm Tile Shading.
   Safe on all drivers: checks advertised device extension list before chaining pNext. */
void vka_hotfix_probe_caps(VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceFeatures2 get_f2,
                           PFN_vkEnumerateDeviceExtensionProperties enum_ext) {
#if defined(__ANDROID__)
    if (!pd || !get_f2 || !enum_ext) return;
    uint32_t n = 0;
    if (enum_ext(pd, NULL, &n, NULL) || !n) return;
    VkExtensionProperties *exts = (VkExtensionProperties *)calloc(n, sizeof(*exts));
    if (!exts) return;
    int has_fsr = 0, has_ts = 0;
    if (!enum_ext(pd, NULL, &n, exts)) {
        for (uint32_t i = 0; i < n; i++) {
            if (!strcmp(exts[i].extensionName, "VK_KHR_fragment_shading_rate")) has_fsr = 1;
            else if (!strcmp(exts[i].extensionName, "VK_QCOM_tile_shading")) has_ts = 1;
        }
    }
    free(exts);

    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
    };
    struct {
        VkStructureType sType;
        void *pNext;
        VkBool32 tileShading;
        VkBool32 tileShadingFragmentStage;
        VkBool32 tileShadingColorAttachments;
        VkBool32 tileShadingDepthAttachments;
        VkBool32 tileShadingStencilAttachments;
        VkBool32 tileShadingInputAttachments;
        VkBool32 tileShadingSampledAttachments;
        VkBool32 tileShadingPerTileDraw;
        VkBool32 tileShadingPerTileDispatch;
        VkBool32 tileShadingDispatchTile;
        VkBool32 tileShadingApron;
        VkBool32 tileShadingAnisotropicApron;
        VkBool32 tileShadingAtomicOps;
        VkBool32 tileShadingImageProcessing;
    } ts = {
        .sType = (VkStructureType)1000309000, /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM */
    };
    void *tail = NULL;
    if (has_ts) { ts.pNext = tail; tail = &ts; }
    if (has_fsr) { fsr.pNext = tail; tail = &fsr; }
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = tail,
    };
    if (tail) get_f2(pd, &f2);
    snprintf(g_caps_line, sizeof g_caps_line,
             "[probe0] caps: FSR_KHR=%d (pipeline=%d attachment=%d primitive=%d) TILE_SHADING_QCOM=%d (enabled=%d per_tile_draw=%d per_tile_dispatch=%d apron=%d)",
             has_fsr,
             has_fsr ? (int)fsr.pipelineFragmentShadingRate : 0,
             has_fsr ? (int)fsr.attachmentFragmentShadingRate : 0,
             has_fsr ? (int)fsr.primitiveFragmentShadingRate : 0,
             has_ts,
             has_ts ? (int)ts.tileShading : 0,
             has_ts ? (int)ts.tileShadingPerTileDraw : 0,
             has_ts ? (int)ts.tileShadingPerTileDispatch : 0,
             has_ts ? (int)ts.tileShadingApron : 0);
    atomic_store_explicit(&g_caps_ready, 1, memory_order_release);
    VLOG("%s", g_caps_line);
#else
    (void)pd; (void)get_f2; (void)enum_ext;
#endif
}

void vka_hotfix_stats_line(uint64_t frame) {
#if defined(__ANDROID__)
    uint64_t arena_peak = atomic_load_explicit(&g_arena_bytes_peak, memory_order_relaxed);
    uint64_t occl = atomic_load_explicit(&g_occl_queries, memory_order_relaxed);
    uint64_t ndsr = atomic_load_explicit(&g_ndsr_hits, memory_order_relaxed);
    uint64_t gvs = atomic_load_explicit(&g_gmem_vs_hits, memory_order_relaxed);
    uint64_t gsites = atomic_load_explicit(&g_gmem_vs_sites, memory_order_relaxed);
    uint64_t fp16m = atomic_load_explicit(&g_fp16_mods, memory_order_relaxed);
    uint64_t fp16o = atomic_load_explicit(&g_fp16_ops, memory_order_relaxed);
    uint64_t fp16e = atomic_load_explicit(&g_fp16_errs, memory_order_relaxed);
    uint64_t fp16n = atomic_load_explicit(&g_fp16_skipped_nan, memory_order_relaxed);
    uint64_t vsm = atomic_load_explicit(&g_vs_sink_mods, memory_order_relaxed);
    uint64_t vso = atomic_load_explicit(&g_vs_sink_ops, memory_order_relaxed);
    uint64_t sg2 = atomic_load_explicit(&g_sgsr2_evals, memory_order_relaxed);
    uint64_t sg2d = atomic_load_explicit(&g_sgsr2_depth_hits, memory_order_relaxed);
    uint64_t sg2r = atomic_load_explicit(&g_sgsr2_cam_resets, memory_order_relaxed);
    VLOGQ(perf, "[probe0] frame=%llu mesh_draws=%llu mesh_batches=%llu render_pass_splits=%llu arena_bytes_peak=%llu occl_queries=%llu ndsr_intercept_hits=%llu gmem_vs=%llu gmem_sites=%llu fp16_mods=%llu fp16_ops=%llu fp16_errs=%llu fp16_skipped_nan=%llu vs_sink_mods=%llu vs_sink_ops=%llu sgsr2_evals=%llu sgsr2_depth=%llu sgsr2_resets=%llu",
          (unsigned long long)frame,
          (unsigned long long)vka_memu_n_draws,
          (unsigned long long)vka_memu_n_batches,
          (unsigned long long)vka_memu_n_splits,
          (unsigned long long)arena_peak,
          (unsigned long long)occl,
          (unsigned long long)ndsr,
          (unsigned long long)gvs,
          (unsigned long long)gsites,
          (unsigned long long)fp16m,
          (unsigned long long)fp16o,
          (unsigned long long)fp16e,
          (unsigned long long)fp16n,
          (unsigned long long)vsm,
          (unsigned long long)vso,
          (unsigned long long)sg2,
          (unsigned long long)sg2d,
          (unsigned long long)sg2r);
#else
    (void)frame;
#endif
}
