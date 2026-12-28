// On-demand .cap capture overlay button (Option B: zero-APK-rebuild Tier-3 hotfix inside libnxhost).
// Shared geometry, state, and callbacks between vka_capture.c, vka_present.c, and input_android.c.
// Env-gated by DM_CAP_OVERLAY_BTN=1 and DM_CAP_OUT_DIR=<dir> (default /storage/emulated/0/Download/cap).
#pragma once
#include <stdint.h>

enum {
    CAP_BTN_IDLE    = 0,
    CAP_BTN_WRITING = 1,
    CAP_BTN_DONE    = 2,
    CAP_BTN_ERR     = 3,
};

// Normalized screen coordinates (0..1, origin top-left) in the display orientation (matches TouchControls).
// Bottom-center inside the letterbox bar on tablets (e.g. OPD2403 3000x2120) and well clear of sticks,
// face buttons, D-pad, top overlays, and the top-center show/hide toggle on phones.
#define CAP_BTN_NX0 0.455f
#define CAP_BTN_NX1 0.545f
#define CAP_BTN_NY0 0.922f
#define CAP_BTN_NY1 0.978f

// Slightly forgiving touch hitbox padding (normalized) without invading adjacent controls or touchcam area.
#define CAP_BTN_PAD_X 0.008f
#define CAP_BTN_PAD_Y 0.010f

static inline int cap_btn_hit(float nx, float ny) {
    return nx >= (CAP_BTN_NX0 - CAP_BTN_PAD_X) && nx <= (CAP_BTN_NX1 + CAP_BTN_PAD_X) &&
           ny >= (CAP_BTN_NY0 - CAP_BTN_PAD_Y) && ny <= (CAP_BTN_NY1 + CAP_BTN_PAD_Y);
}

// Minimum free disk space required before arming a capture (10 GiB).
#define CAP_BTN_MIN_FREE_BYTES (10ull * 1024ull * 1024ull * 1024ull)

// Implemented in vka_capture.c
int vka_cap_btn_enabled(void);
int vka_cap_btn_state(void);        // CAP_BTN_* (auto-expires DONE/ERR flash back to IDLE)
int vka_cap_btn_trigger(void);      // 1 = armed next frame, 0 = ignored or failed
void vka_cap_btn_note_cam_feed(uint64_t now_ns_val);
int vka_cap_btn_touch(int action, int id, float nx, float ny);   // 1 = consumed by CAP button
