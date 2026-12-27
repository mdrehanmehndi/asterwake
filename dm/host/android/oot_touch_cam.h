// Native mobile-game direct touch camera for OoT Switch 2 (main e0f3ccfaf50065ae4ea01eb5aeb13b1a).
// Direct angular displacement (deg/mm) injected at verified camera delta sites via load-time
// AArch64 trampolines on dm_fps_state — NOT right-stick spoofing.
#pragma once
#include <stdint.h>
#include <stddef.h>

// Free region inside the 16 KiB dm_fps_state RW page (0x00..0x47 used by FRAME_STEP / OOT_PATCHES).
#define OOT_TC_STATE_OFF          0x48u
#define OOT_TC_STATE_END          0x88u
#define OOT_TC_ENABLED_OFF        0x48u   // uint32_t: 1 = active, 0 = off
#define OOT_TC_AIM_SCALE_OFF      0x4cu   // float: Aiming multiplier (default 0.65f)
#define OOT_TC_YAW_BITS_OFF       0x50u   // atomic float: pending delta_yaw_deg
#define OOT_TC_PITCH_BITS_OFF     0x54u   // atomic float: pending delta_pitch_deg
#define OOT_TC_INJECT_HITS_OFF    0x58u   // atomic uint32_t: non-zero injections applied
#define OOT_TC_DISCARD_LOCK_OFF   0x5cu   // atomic uint32_t: deltas discarded while locked/menu
#define OOT_TC_TICK_SEQ_OFF       0x60u   // atomic uint32_t: monotonic camera-site heartbeat
#define OOT_TC_LOCKED_FLAG_OFF    0x64u   // uint32_t: per-call locked marker from locked branches
#define OOT_TC_LAST_YAW_OFF       0x68u   // float: last injected delta_yaw_deg
#define OOT_TC_LAST_PITCH_OFF     0x6cu   // float: last injected delta_pitch_deg (post-clamp)
#define OOT_TC_ACTIVE_FLAG_OFF    0x70u   // uint32_t: 1 once trampolines installed
#define OOT_TC_IN_AIM_OFF         0x74u   // uint32_t: per-call Aiming marker
#define OOT_TC_PITCH_MIN_OFF      0x78u   // float: 3rd-person min pitch clamp deg (default -25.0f)
#define OOT_TC_PITCH_MAX_OFF      0x7cu   // float: 3rd-person max pitch clamp deg (default +32.0f)
#define OOT_TC_CUR_PITCH_OFF      0x80u   // float: live [x19+0x18c] pitch deg from orbit hook
#define OOT_TC_PITCH_CLAMPED_OFF  0x84u   // atomic uint32_t: count of pitch-clamped injections

typedef struct {
    int enabled;       // master enable (default 1)
    int invert_x;      // default 0
    int invert_y;      // default 0
    float sens_x;      // yaw deg/mm (default 3.2, range 0.5..12.0)
    float sens_y;      // pitch deg/mm (default 1.2, range 0.5..12.0)
    float aim_scale;   // first-person aim multiplier (default 0.65, range 0.1..2.0)
    float accel;       // flick accel above 120 mm/s (default 0.0, range 0.0..2.0)
    float smooth;      // optional EMA smoothing (default 0.0, range 0.0..0.3)
    float pitch_min;   // 3rd-person min pitch deg (default -25.0)
    float pitch_max;   // 3rd-person max pitch deg (default +32.0)
} oot_tc_cfg;

// Pure math helper (unit-tested): converts physical (dx_mm, dy_mm, dt_ms) into (delta_yaw_deg, delta_pitch_deg).
// Uses verified OoT camera sign convention:
//   right stick +X -> delta_yaw < 0 (turn right), so right swipe (dx_mm > 0) -> delta_yaw < 0
//   right stick +Y -> delta_pitch < 0 (look up), Android dy_mm > 0 is down -> delta_pitch > 0
void oot_tc_compute_delta(const oot_tc_cfg *cfg, float *smooth_vx, float *smooth_vy,
                          float dx_mm, float dy_mm, float dt_ms,
                          float *out_yaw_deg, float *out_pitch_deg);

// Pure clamp helper (unit-tested): delta-limits dpitch so cur_pitch + dpitch stays within [pitch_min, pitch_max]
// without snapping if cur_pitch is already outside bounds. Returns 1 if clamped, 0 otherwise.
int oot_tc_clamp_pitch_delta(float cur_pitch, float dpitch, float pitch_min, float pitch_max, float *out_dpitch);

// Called by loader.c for main (e0f3ccfaf50065ae4ea01eb5aeb13b1a) before sealing RX permissions.
// Returns 1 if trampolines were installed into code_page (16 KiB, within +-128 MiB of main), 0 if skipped.
int oot_touch_cam_want(const char *mod_name, const char *build_id, uint64_t fps_state_off, int nro);
int oot_touch_cam_install(uint8_t *base, uint64_t text_end, uint64_t fps_state_off, uint8_t *code_page, size_t code_cap);

// Native bridge called from input_android.c / nxlaunch.c
void oot_touch_cam_feed(float dx_mm, float dy_mm, float dt_ms);
void oot_touch_cam_flush(int count_as_locked);
void oot_touch_cam_config(int enabled, float sens_x, float sens_y, float aim_scale,
                          float accel, float smooth, int invert_x, int invert_y);
void oot_touch_cam_log_stats(int force);
int oot_touch_cam_active(void);
void oot_touch_cam_stats(uint32_t *inject_hits, float *last_yaw_deg, float *last_pitch_deg,
                         uint32_t *discarded_locked, uint32_t *tick_seq);
