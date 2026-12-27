// Native mobile-game direct touch camera for Ocarina of Time Switch 2 (main e0f3ccfaf50065ae4ea01eb5aeb13b1a).
// Installs load-time AArch64 trampolines at the verified angular-delta sites (NO right-stick spoofing,
// NO .nup repack, NO PAC/retab breakage, ARMv8.0-safe ldaxr/stlxr atomic consumption).
//
// Verified sites (build e0f3ccfaf50065ae4ea01eb5aeb13b1a):
//   1. main+0x062536c  ExecutePlayerCameraBase: s9 = delta_yaw_deg, s0 = delta_pitch_deg
//                      checks [x19+0x20] -> [cam_mgr+0x7db] bit 4 & [cam_mgr+0x7d5] & 0x48
//   2. main+0x0623b2c  stick_delta_pitch return (Aiming + 7 manual cameras): s0 = delta_pitch_deg
//   3. main+0x0623edc  stick_delta_yaw return   (Aiming + 7 manual cameras): s0 = delta_yaw_deg
//   4. main+0x027a2dbc bit-0x2c alt orbit yaw return:   s0 = delta_yaw_deg
//   5. main+0x027a2e5c bit-0x2c alt orbit pitch return: s0 = delta_pitch_deg
//   Locked branches (set TC_LOCKED_FLAG=1 before returning &zero_float at main+0x3eee464):
//      0x0623b4c, 0x0623efc, 0x027a2ddc, 0x027a2e7c
//   Aiming call markers (set TC_IN_AIM=1 while keeping x30 untouched via tail-branch `b`):
//      0x027a0620 (pitch), 0x027a0820 (yaw)
#include "oot_touch_cam.h"
#include "../dm.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define OOT_MAIN_BUILD_ID "e0f3ccfaf50065ae4ea01eb5aeb13b1a"
#define OOT_ZERO_FLOAT_OFF 0x03eee464ULL

// Expected original instruction words checked before patching any site.
#define INSN_FMUL_S1_S9_S9 0x1e290921u
#define INSN_STR_S0_SP_0C  0xbd000fe0u
#define INSN_LDR_D10_POP30 0xfc4307eau
#define INSN_RETAB         0xd65f0fffu
#define INSN_RET           0xd65f03c0u

#define SITE_ORBIT         0x0062536cULL
#define SITE_HELPER_PITCH  0x00623b2cULL
#define SITE_HELPER_YAW    0x00623edcULL
#define SITE_ALT_YAW       0x027a2dbcULL
#define SITE_ALT_PITCH     0x027a2e5cULL

#define LOCK_HELPER_PITCH  0x00623b4cULL
#define LOCK_HELPER_YAW    0x00623efcULL
#define LOCK_ALT_YAW       0x027a2ddcULL
#define LOCK_ALT_PITCH     0x027a2e7cULL

#define AIM_CALL_PITCH     0x027a0620ULL
#define AIM_CALL_YAW       0x027a0820ULL
#define FN_HELPER_PITCH    0x00623ac0ULL
#define FN_HELPER_YAW      0x00623e70ULL

#define INSN_ADRP_X8_3EEE  0x90019668u   // adrp x8, 0x3eee000 from 0x623b4c (verified per site)
#define STALE_TICK_NS      120000000ULL  // 120 ms without camera tick => menu / pause / title / lock-on

// ---- State ----
static uint8_t *volatile g_state;
static _Atomic int g_installed;
static _Atomic int g_cfg_inited;
static oot_tc_cfg g_cfg = {
    .enabled = 1, .invert_x = 0, .invert_y = 0,
    .sens_x = 3.2f, .sens_y = 1.2f, .aim_scale = 0.65f,
    .accel = 0.0f, .smooth = 0.0f,
    .pitch_min = -25.0f, .pitch_max = 32.0f,
};
static float g_smooth_vx, g_smooth_vy;
static uint32_t g_last_seq;
static uint64_t g_last_seq_change_ns;
static uint64_t g_last_log_ns;
static uint32_t g_last_log_hits;
static uint32_t g_last_log_disc;
static double g_total_yaw_deg;
static double g_total_pitch_deg;

static uint64_t tc_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static void atomic_add_f32(uint32_t *slot, float delta) {
    if (delta == 0.0f || !isfinite(delta)) return;
    _Atomic uint32_t *p = (_Atomic uint32_t *)slot;
    uint32_t old = atomic_load_explicit(p, memory_order_relaxed);
    for (;;) {
        float next = u2f(old) + delta;
        if (!isfinite(next)) return;
        uint32_t neu = f2u(next);
        if (atomic_compare_exchange_weak_explicit(p, &old, neu,
                memory_order_release, memory_order_relaxed)) return;
    }
}

static void atomic_store_u32(uint32_t *slot, uint32_t val) {
    atomic_store_explicit((_Atomic uint32_t *)slot, val, memory_order_release);
}

static uint32_t atomic_load_u32(const uint32_t *slot) {
    return atomic_load_explicit((const _Atomic uint32_t *)slot, memory_order_acquire);
}

static void atomic_inc_u32(uint32_t *slot) {
    atomic_fetch_add_explicit((_Atomic uint32_t *)slot, 1u, memory_order_relaxed);
}

static float env_f(const char *name, float def, float lo, float hi) {
    const char *s = getenv(name);
    if (!s || !*s) return def;
    char *end = NULL;
    float v = strtof(s, &end);
    if (end == s || !isfinite(v)) return def;
    return clampf(v, lo, hi);
}

static int env_i(const char *name, int def) {
    const char *s = getenv(name);
    if (!s || !*s) return def;
    return atoi(s) != 0;
}

static void cfg_init_once(void) {
    if (atomic_exchange(&g_cfg_inited, 1)) return;
    g_cfg.enabled   = env_i("DM_TOUCH_CAM", g_cfg.enabled);
    g_cfg.sens_x    = env_f("DM_TOUCH_CAM_SENS_X", g_cfg.sens_x, 0.5f, 12.0f);
    g_cfg.sens_y    = env_f("DM_TOUCH_CAM_SENS_Y", g_cfg.sens_y, 0.5f, 12.0f);
    g_cfg.aim_scale = env_f("DM_TOUCH_CAM_AIM_SCALE", g_cfg.aim_scale, 0.1f, 2.0f);
    g_cfg.accel     = env_f("DM_TOUCH_CAM_ACCEL", g_cfg.accel, 0.0f, 2.0f);
    g_cfg.smooth    = env_f("DM_TOUCH_CAM_SMOOTH", g_cfg.smooth, 0.0f, 0.3f);
    g_cfg.invert_x  = env_i("DM_TOUCH_CAM_INVERT_X", g_cfg.invert_x);
    g_cfg.invert_y  = env_i("DM_TOUCH_CAM_INVERT_Y", g_cfg.invert_y);
    g_cfg.pitch_min = env_f("DM_TOUCH_CAM_PITCH_MIN", g_cfg.pitch_min, -85.0f, 0.0f);
    g_cfg.pitch_max = env_f("DM_TOUCH_CAM_PITCH_MAX", g_cfg.pitch_max, 0.0f, 85.0f);
    if (g_cfg.pitch_min > g_cfg.pitch_max) { float t = g_cfg.pitch_min; g_cfg.pitch_min = g_cfg.pitch_max; g_cfg.pitch_max = t; }
}

static void push_cfg_to_state(void) {
    uint8_t *st = g_state;
    if (!st) return;
    atomic_store_u32((uint32_t *)(st + OOT_TC_ENABLED_OFF), g_cfg.enabled ? 1u : 0u);
    atomic_store_u32((uint32_t *)(st + OOT_TC_AIM_SCALE_OFF), f2u(g_cfg.aim_scale));
    atomic_store_u32((uint32_t *)(st + OOT_TC_PITCH_MIN_OFF), f2u(g_cfg.pitch_min));
    atomic_store_u32((uint32_t *)(st + OOT_TC_PITCH_MAX_OFF), f2u(g_cfg.pitch_max));
}

int oot_tc_clamp_pitch_delta(float cur_pitch, float dpitch, float pitch_min, float pitch_max, float *out_dpitch) {
    if (!isfinite(cur_pitch) || !isfinite(dpitch)) {
        if (out_dpitch) *out_dpitch = 0.0f;
        return 1;
    }
    if (dpitch > 0.0f) {
        float allowed = pitch_max - cur_pitch;
        if (allowed < 0.0f) allowed = 0.0f;
        if (dpitch > allowed) {
            if (out_dpitch) *out_dpitch = allowed;
            return 1;
        }
    } else if (dpitch < 0.0f) {
        float allowed = pitch_min - cur_pitch;
        if (allowed > 0.0f) allowed = 0.0f;
        if (dpitch < allowed) {
            if (out_dpitch) *out_dpitch = allowed;
            return 1;
        }
    }
    if (out_dpitch) *out_dpitch = dpitch;
    return 0;
}

void oot_tc_compute_delta(const oot_tc_cfg *cfg, float *smooth_vx, float *smooth_vy,
                          float dx_mm, float dy_mm, float dt_ms,
                          float *out_yaw_deg, float *out_pitch_deg) {
    *out_yaw_deg = 0.0f;
    *out_pitch_deg = 0.0f;
    if (!cfg || !cfg->enabled) return;
    if (!isfinite(dx_mm) || !isfinite(dy_mm)) return;

    float fx = dx_mm, fy = dy_mm;
    float sm = clampf(cfg->smooth, 0.0f, 0.3f);
    if (sm > 0.0f && smooth_vx && smooth_vy) {
        float a = 1.0f - sm;
        fx = *smooth_vx * sm + dx_mm * a;
        fy = *smooth_vy * sm + dy_mm * a;
        *smooth_vx = fx;
        *smooth_vy = fy;
    } else if (smooth_vx && smooth_vy) {
        *smooth_vx = 0.0f;
        *smooth_vy = 0.0f;
    }

    float gain = 1.0f;
    if (cfg->accel > 0.0f && dt_ms > 0.25f) {
        float speed_mms = sqrtf(fx * fx + fy * fy) / (dt_ms * 0.001f);
        if (speed_mms > 120.0f) {
            gain = 1.0f + clampf(cfg->accel, 0.0f, 2.0f) * ((speed_mms - 120.0f) / 400.0f);
            if (gain > 3.0f) gain = 3.0f;
        }
    }

    float sx = cfg->invert_x ? 1.0f : -1.0f;   // right swipe (+dx) -> turn right (-delta_yaw)
    float sy = cfg->invert_y ? -1.0f : 1.0f;   // down swipe (+dy) -> look down (+delta_pitch)
    *out_yaw_deg = fx * clampf(cfg->sens_x, 0.5f, 12.0f) * gain * sx;
    *out_pitch_deg = fy * clampf(cfg->sens_y, 0.5f, 12.0f) * gain * sy;
}

void oot_touch_cam_config(int enabled, float sens_x, float sens_y, float aim_scale,
                          float accel, float smooth, int invert_x, int invert_y) {
    cfg_init_once();
    g_cfg.enabled   = enabled ? 1 : 0;
    g_cfg.sens_x    = clampf(sens_x, 0.5f, 12.0f);
    g_cfg.sens_y    = clampf(sens_y, 0.5f, 12.0f);
    g_cfg.aim_scale = clampf(aim_scale, 0.1f, 2.0f);
    g_cfg.accel     = clampf(accel, 0.0f, 2.0f);
    g_cfg.smooth    = clampf(smooth, 0.0f, 0.3f);
    g_cfg.invert_x  = invert_x ? 1 : 0;
    g_cfg.invert_y  = invert_y ? 1 : 0;
    if (!g_cfg.enabled) oot_touch_cam_flush(0);
    push_cfg_to_state();
    LOGQ(input, "[touchcam] cfg: en=%d sens=%.2f/%.2f aim=%.2f accel=%.2f smooth=%.2f inv=%d/%d",
         g_cfg.enabled, g_cfg.sens_x, g_cfg.sens_y, g_cfg.aim_scale,
         g_cfg.accel, g_cfg.smooth, g_cfg.invert_x, g_cfg.invert_y);
}

void oot_touch_cam_flush(int count_as_locked) {
    g_smooth_vx = 0.0f;
    g_smooth_vy = 0.0f;
    uint8_t *st = g_state;
    if (!st) return;
    uint32_t old_y = atomic_exchange_explicit((_Atomic uint32_t *)(st + OOT_TC_YAW_BITS_OFF), 0u, memory_order_acq_rel);
    uint32_t old_p = atomic_exchange_explicit((_Atomic uint32_t *)(st + OOT_TC_PITCH_BITS_OFF), 0u, memory_order_acq_rel);
    if (count_as_locked && (old_y != 0u || old_p != 0u)) {
        atomic_inc_u32((uint32_t *)(st + OOT_TC_DISCARD_LOCK_OFF));
    }
}

void oot_touch_cam_feed(float dx_mm, float dy_mm, float dt_ms) {
    cfg_init_once();
    uint8_t *st = g_state;
    if (!st || !atomic_load(&g_installed) || !g_cfg.enabled) return;

    float dyaw = 0.0f, dpitch = 0.0f;
    oot_tc_compute_delta(&g_cfg, &g_smooth_vx, &g_smooth_vy, dx_mm, dy_mm, dt_ms, &dyaw, &dpitch);
    if (dyaw == 0.0f && dpitch == 0.0f) return;

    // Heartbeat check: if no camera update site has ticked recently, we're in a menu, pause, title,
    // cutscene, or lock-on camera. Discard immediately so exiting never causes a camera snap.
    uint64_t now = tc_now_ns();
    uint32_t seq = atomic_load_u32((uint32_t *)(st + OOT_TC_TICK_SEQ_OFF));
    if (seq != g_last_seq) {
        g_last_seq = seq;
        g_last_seq_change_ns = now;
    } else if (g_last_seq_change_ns == 0 || (now - g_last_seq_change_ns) > STALE_TICK_NS) {
        oot_touch_cam_flush(1);
        oot_touch_cam_log_stats(0);
        return;
    }

    atomic_add_f32((uint32_t *)(st + OOT_TC_YAW_BITS_OFF), dyaw);
    atomic_add_f32((uint32_t *)(st + OOT_TC_PITCH_BITS_OFF), dpitch);
    g_total_yaw_deg += dyaw;
    g_total_pitch_deg += dpitch;
    oot_touch_cam_log_stats(0);
}

int oot_touch_cam_active(void) { return atomic_load(&g_installed); }

void oot_touch_cam_stats(uint32_t *inject_hits, float *last_yaw_deg, float *last_pitch_deg,
                         uint32_t *discarded_locked, uint32_t *tick_seq) {
    uint8_t *st = g_state;
    if (!st) {
        if (inject_hits) *inject_hits = 0;
        if (last_yaw_deg) *last_yaw_deg = 0.0f;
        if (last_pitch_deg) *last_pitch_deg = 0.0f;
        if (discarded_locked) *discarded_locked = 0;
        if (tick_seq) *tick_seq = 0;
        return;
    }
    if (inject_hits) *inject_hits = atomic_load_u32((uint32_t *)(st + OOT_TC_INJECT_HITS_OFF));
    if (last_yaw_deg) *last_yaw_deg = u2f(atomic_load_u32((uint32_t *)(st + OOT_TC_LAST_YAW_OFF)));
    if (last_pitch_deg) *last_pitch_deg = u2f(atomic_load_u32((uint32_t *)(st + OOT_TC_LAST_PITCH_OFF)));
    if (discarded_locked) *discarded_locked = atomic_load_u32((uint32_t *)(st + OOT_TC_DISCARD_LOCK_OFF));
    if (tick_seq) *tick_seq = atomic_load_u32((uint32_t *)(st + OOT_TC_TICK_SEQ_OFF));
}

void oot_touch_cam_log_stats(int force) {
    uint8_t *st = g_state;
    if (!st || !atomic_load(&g_installed)) return;
    uint64_t now = tc_now_ns();
    if (!force && (now - g_last_log_ns) < 1000000000ULL) return;
    uint32_t hits = 0, disc = 0, ticks = 0;
    float ly = 0.0f, lp = 0.0f;
    oot_touch_cam_stats(&hits, &ly, &lp, &disc, &ticks);
    float cur_p = u2f(atomic_load_u32((uint32_t *)(st + OOT_TC_CUR_PITCH_OFF)));
    uint32_t clamped = atomic_load_u32((uint32_t *)(st + OOT_TC_PITCH_CLAMPED_OFF));
    if (!force && hits == g_last_log_hits && disc == g_last_log_disc) return;
    g_last_log_ns = now;
    g_last_log_hits = hits;
    g_last_log_disc = disc;
    LOG("[touchcam] inject_hits=%u yaw_deg=%.2f pitch_deg=%.2f cur_pitch=%.2f clamp_hits=%u last_dyaw=%.2f last_dpitch=%.2f discarded_locked=%u ticks=%u",
        hits, g_total_yaw_deg, g_total_pitch_deg, cur_p, clamped, ly, lp, disc, ticks);
}

// ---- AArch64 trampoline encoder (ARMv8.0+ compatible, PAC-safe) ----
typedef struct {
    uint32_t *buf;
    size_t pos;
    size_t cap;
    uint64_t base_va;
} asm_t;

static int emit(asm_t *a, uint32_t insn) {
    if (a->pos >= a->cap) return 0;
    a->buf[a->pos++] = insn;
    return 1;
}
static uint64_t cur_va(const asm_t *a) { return a->base_va + a->pos * 4ULL; }

static int b_ok(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)(to - from);
    return (d & 3) == 0 && d >= -(1LL << 27) && d < (1LL << 27);
}
static uint32_t enc_b(uint64_t from, uint64_t to) {
    return 0x14000000u | (((uint32_t)((int64_t)(to - from) >> 2)) & 0x03ffffffu);
}
static uint32_t enc_bl(uint64_t from, uint64_t to) {
    return 0x94000000u | (((uint32_t)((int64_t)(to - from) >> 2)) & 0x03ffffffu);
}
static uint32_t enc_adrp(int rd, uint64_t pc, uint64_t target) {
    int64_t pages = ((int64_t)(target & ~0xfffULL) - (int64_t)(pc & ~0xfffULL)) >> 12;
    uint32_t immlo = (uint32_t)pages & 3u;
    uint32_t immhi = ((uint32_t)pages >> 2) & 0x7ffffu;
    return 0x90000000u | (immlo << 29) | (immhi << 5) | (uint32_t)(rd & 31);
}
static uint32_t enc_add_imm(int rd, int rn, uint32_t imm12) {
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31);
}
static uint32_t enc_ldaxr_w(int rt, int rn) { return 0x885ffc00u | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_stlxr_w(int rs, int rt, int rn) {
    return 0x8800fc00u | ((uint32_t)(rs & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31);
}
static uint32_t enc_cbnz_w(int rt, int32_t rel_insns) {
    return 0x35000000u | (((uint32_t)rel_insns & 0x7ffffu) << 5) | (uint32_t)(rt & 31);
}
static uint32_t enc_cbz_w(int rt, int32_t rel_insns) {
    return 0x34000000u | (((uint32_t)rel_insns & 0x7ffffu) << 5) | (uint32_t)(rt & 31);
}
static uint32_t enc_cbz_x(int rt, int32_t rel_insns) {
    return 0xb4000000u | (((uint32_t)rel_insns & 0x7ffffu) << 5) | (uint32_t)(rt & 31);
}
static uint32_t enc_b_cond(int cond, int32_t rel_insns) {
    return 0x54000000u | (((uint32_t)rel_insns & 0x7ffffu) << 5) | (uint32_t)(cond & 15);
}
static uint32_t enc_ldr_w(int rt, int rn, uint32_t off) { return 0xb9400000u | (((off >> 2) & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_str_w(int rt, int rn, uint32_t off) { return 0xb9000000u | (((off >> 2) & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_ldr_s(int rt, int rn, uint32_t off) { return 0xbd400000u | (((off >> 2) & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_ldrb(int rt, int rn, uint32_t off)  { return 0x39400000u | ((off & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_ldr_x(int rt, int rn, uint32_t off) { return 0xf9400000u | (((off >> 3) & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
static uint32_t enc_add_w_imm(int rd, int rn, uint32_t imm12) { return 0x11000000u | ((imm12 & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
static uint32_t enc_fmov_s_w(int sd, int wn) { return 0x1e270000u | ((uint32_t)(wn & 31) << 5) | (uint32_t)(sd & 31); }
static uint32_t enc_fadd_s(int sd, int sn, int sm) { return 0x1e202800u | ((uint32_t)(sm & 31) << 16) | ((uint32_t)(sn & 31) << 5) | (uint32_t)(sd & 31); }
static uint32_t enc_fmul_s(int sd, int sn, int sm) { return 0x1e200800u | ((uint32_t)(sm & 31) << 16) | ((uint32_t)(sn & 31) << 5) | (uint32_t)(sd & 31); }
static uint32_t enc_movz_w(int rd, uint16_t imm) { return 0x52800000u | ((uint32_t)imm << 5) | (uint32_t)(rd & 31); }
static uint32_t enc_tbz(int rt, int bit, int32_t rel_insns) {
    return 0x36000000u | (((uint32_t)(bit & 31)) << 19) | (((uint32_t)rel_insns & 0x3fffu) << 5) | (uint32_t)(rt & 31);
}
static uint32_t enc_tst_w_imm(int rn, uint32_t immr, uint32_t imms) {
    // Generic tst helper not needed; use movz w17, #0x48 + tst w14, w17 (0x6a1101df)
    (void)rn; (void)immr; (void)imms; return 0;
}

// Emit atomic increment of uint32_t at [x13 + off], clobbers w15, x16, w17.
static void emit_atomic_inc(asm_t *a, uint32_t off) {
    emit(a, enc_add_imm(16, 13, off));
    emit(a, enc_ldaxr_w(15, 16));
    emit(a, enc_add_w_imm(15, 15, 1));
    emit(a, enc_stlxr_w(17, 15, 16));
    emit(a, enc_cbnz_w(17, -3));
}
// Emit atomic exchange slot [x13 + off] -> wt (zeroed), clobbers x16, w17.
static void emit_atomic_take(asm_t *a, int wt, uint32_t off) {
    emit(a, enc_add_imm(16, 13, off));
    emit(a, enc_ldaxr_w(wt, 16));
    emit(a, enc_stlxr_w(17, 31, 16));
    emit(a, enc_cbnz_w(17, -2));
}
// Save/restore x13-x17, s16-s18, nzcv on [sp, #-64]..[sp]
static void emit_save(asm_t *a) {
    emit(a, 0xd10103ffu);   // sub sp, sp, #64
    emit(a, 0xa9003feeu);   // stp x14, x15, [sp, #0]
    emit(a, 0xa90147f0u);   // stp x16, x17, [sp, #16]
    emit(a, 0xf90013edu);   // str x13, [sp, #32]
    emit(a, 0xd53b420eu);   // mrs x14, nzcv
    emit(a, 0xf90017eeu);   // str x14, [sp, #40]
    emit(a, 0xbd0033f0u);   // str s16, [sp, #48]
    emit(a, 0xbd0037f1u);   // str s17, [sp, #52]
    emit(a, 0xbd003bf2u);   // str s18, [sp, #56]
}
static void emit_restore(asm_t *a) {
    emit(a, 0xbd403bf2u);   // ldr s18, [sp, #56]
    emit(a, 0xbd4037f1u);   // ldr s17, [sp, #52]
    emit(a, 0xbd4033f0u);   // ldr s16, [sp, #48]
    emit(a, 0xf94017eeu);   // ldr x14, [sp, #40]
    emit(a, 0xd51b420eu);   // msr nzcv, x14
    emit(a, 0xf94013edu);   // ldr x13, [sp, #32]
    emit(a, 0xa94147f0u);   // ldp x16, x17, [sp, #16]
    emit(a, 0xa9403feeu);   // ldp x14, x15, [sp, #0]
    emit(a, 0x910103ffu);   // add sp, sp, #64
}

static void emit_load_state(asm_t *a, uint64_t state_va) {
    emit(a, enc_adrp(13, cur_va(a), state_va));
    emit(a, enc_add_imm(13, 13, (uint32_t)(state_va & 0xfffu)));
}

static void patch_rel(asm_t *a, size_t idx, uint32_t (*fn)(int, int32_t), int rt, size_t target_idx) {
    int32_t rel = (int32_t)(target_idx - idx);
    a->buf[idx] = fn(rt, rel);
}

static uint64_t build_stub_orbit(asm_t *a, uint64_t state_va, uint64_t resume_va) {
    uint64_t entry = cur_va(a);
    emit_save(a);
    emit_load_state(a, state_va);
    emit_atomic_inc(a, OOT_TC_TICK_SEQ_OFF);

    emit(a, enc_ldr_w(14, 13, OOT_TC_ENABLED_OFF));
    size_t br_dis = a->pos; emit(a, 0);

    // Check [x19+0x20] -> cam_mgr flags: [cam_mgr+0x7db] bit 4 && [cam_mgr+0x7d5] & 0x48 => locked
    size_t br_x19 = a->pos; emit(a, 0);
    emit(a, enc_ldr_x(14, 19, 0x20));
    size_t br_cm = a->pos; emit(a, 0);
    emit(a, enc_ldrb(15, 14, 0x7db));
    size_t br_free1 = a->pos; emit(a, 0);
    emit(a, enc_ldrb(15, 14, 0x7d5));
    emit(a, enc_movz_w(17, 0x48));
    emit(a, 0x6a1101ffu);   // tst w15, w17
    size_t br_free2 = a->pos; emit(a, 0);

    // Locked: discard both yaw and pitch slots and increment discarded_locked if either was non-zero
    emit_atomic_take(a, 14, OOT_TC_YAW_BITS_OFF);
    emit_atomic_take(a, 15, OOT_TC_PITCH_BITS_OFF);
    emit(a, 0x2a0f01ceu);   // orr w14, w14, w15
    size_t br_lk_zero = a->pos; emit(a, 0);
    emit_atomic_inc(a, OOT_TC_DISCARD_LOCK_OFF);
    size_t br_lk_done = a->pos; emit(a, 0);

    // Free: atomically consume yaw & pitch
    size_t lbl_free = a->pos;
    // Record live 3rd-person camera pitch [x19+0x18c] for telemetry & clamping
    emit(a, enc_ldr_s(18, 19, 0x18c));
    emit(a, 0xbd0081b2u);   // str s18, [x13, #0x80] (OOT_TC_CUR_PITCH_OFF)

    emit_atomic_take(a, 14, OOT_TC_YAW_BITS_OFF);
    emit_atomic_take(a, 15, OOT_TC_PITCH_BITS_OFF);
    emit(a, 0x2a0f01d0u);   // orr w16, w14, w15
    size_t br_none = a->pos; emit(a, 0);

    // Clamp dpitch (s17) against [pitch_min, pitch_max] relative to live cur_pitch (s18)
    // Delta-limiting: never snaps if cur_pitch is already outside bounds (e.g. post-cutscene).
    emit(a, enc_fmov_s_w(17, 15));
    size_t br_pzero = a->pos; emit(a, 0);             // cbz w15, lbl_apply
    emit(a, 0x1e202228u);                              // fcmp s17, #0.0
    size_t br_pneg = a->pos; emit(a, 0);               // b.lt lbl_pneg
    // dpitch > 0: allowed = max(0, pitch_max - cur_pitch)
    emit(a, enc_ldr_s(16, 13, OOT_TC_PITCH_MAX_OFF));
    emit(a, 0x1e323a10u);                              // fsub s16, s16, s18
    emit(a, enc_fmov_s_w(18, 31));                     // fmov s18, wzr (0.0)
    emit(a, 0x1e322200u);                              // fcmp s16, s18
    emit(a, 0x1e32ce10u);                              // fcsel s16, s16, s18, gt
    emit(a, 0x1e302220u);                              // fcmp s17, s16
    size_t br_pok1 = a->pos; emit(a, 0);               // b.le lbl_apply
    emit(a, 0x1e204211u);                              // fmov s17, s16
    emit_atomic_inc(a, OOT_TC_PITCH_CLAMPED_OFF);
    size_t br_pok2 = a->pos; emit(a, 0);               // b lbl_apply

    // dpitch < 0: allowed = min(0, pitch_min - cur_pitch)
    size_t lbl_pneg = a->pos;
    emit(a, enc_ldr_s(16, 13, OOT_TC_PITCH_MIN_OFF));
    emit(a, 0x1e323a10u);                              // fsub s16, s16, s18
    emit(a, enc_fmov_s_w(18, 31));                     // fmov s18, wzr (0.0)
    emit(a, 0x1e322200u);                              // fcmp s16, s18
    emit(a, 0x1e32be10u);                              // fcsel s16, s16, s18, lt
    emit(a, 0x1e302220u);                              // fcmp s17, s16
    size_t br_pok3 = a->pos; emit(a, 0);               // b.ge lbl_apply
    emit(a, 0x1e204211u);                              // fmov s17, s16
    emit_atomic_inc(a, OOT_TC_PITCH_CLAMPED_OFF);

    size_t lbl_apply = a->pos;
    emit(a, enc_fmov_s_w(16, 14));
    emit(a, 0x1e26022fu);                              // fmov w15, s17
    emit(a, enc_fadd_s(9, 9, 16));                     // s9 += delta_yaw_deg
    emit(a, enc_fadd_s(0, 0, 17));                     // s0 += clamped_dpitch_deg
    emit(a, enc_str_w(14, 13, OOT_TC_LAST_YAW_OFF));
    emit(a, enc_str_w(15, 13, OOT_TC_LAST_PITCH_OFF));
    emit_atomic_inc(a, OOT_TC_INJECT_HITS_OFF);

    size_t lbl_done = a->pos;
    emit_restore(a);
    emit(a, INSN_FMUL_S1_S9_S9);
    emit(a, enc_b(cur_va(a), resume_va));

    patch_rel(a, br_dis, enc_cbz_w, 14, lbl_done);
    patch_rel(a, br_x19, enc_cbz_x, 19, lbl_free);
    patch_rel(a, br_cm, enc_cbz_x, 14, lbl_free);
    a->buf[br_free1] = enc_tbz(15, 4, (int32_t)(lbl_free - br_free1));
    a->buf[br_free2] = enc_b_cond(0 /*EQ*/, (int32_t)(lbl_free - br_free2));
    patch_rel(a, br_lk_zero, enc_cbz_w, 14, lbl_done);
    a->buf[br_lk_done] = enc_b(a->base_va + br_lk_done * 4ULL, a->base_va + lbl_done * 4ULL);
    patch_rel(a, br_none, enc_cbz_w, 16, lbl_done);
    patch_rel(a, br_pzero, enc_cbz_w, 15, lbl_apply);
    a->buf[br_pneg] = enc_b_cond(11 /*LT*/, (int32_t)(lbl_pneg - br_pneg));
    a->buf[br_pok1] = enc_b_cond(13 /*LE*/, (int32_t)(lbl_apply - br_pok1));
    a->buf[br_pok2] = enc_b(a->base_va + br_pok2 * 4ULL, a->base_va + lbl_apply * 4ULL);
    a->buf[br_pok3] = enc_b_cond(10 /*GE*/, (int32_t)(lbl_apply - br_pok3));
    return entry;
}

static uint64_t build_stub_helper(asm_t *a, uint64_t state_va, uint32_t axis_off,
                                  uint32_t last_off, int check_aim, uint32_t ret_insn) {
    uint64_t entry = cur_va(a);
    emit_save(a);
    emit_load_state(a, state_va);
    emit_atomic_inc(a, OOT_TC_TICK_SEQ_OFF);

    // Read & clear per-call flags (TC_LOCKED_FLAG, TC_IN_AIM)
    emit_atomic_take(a, 14, OOT_TC_LOCKED_FLAG_OFF);
    emit(a, enc_ldr_w(15, 13, OOT_TC_IN_AIM_OFF));
    emit(a, enc_str_w(31, 13, OOT_TC_IN_AIM_OFF));

    // Enabled check
    emit(a, enc_ldr_w(16, 13, OOT_TC_ENABLED_OFF));
    size_t br_dis = a->pos; emit(a, 0);

    // If locked -> discard both axes & bump discarded_locked if non-zero
    size_t br_free = a->pos; emit(a, 0);
    emit_atomic_take(a, 14, OOT_TC_YAW_BITS_OFF);
    emit_atomic_take(a, 15, OOT_TC_PITCH_BITS_OFF);
    emit(a, 0x2a0f01ceu);   // orr w14, w14, w15
    size_t br_lk_zero = a->pos; emit(a, 0);
    emit_atomic_inc(a, OOT_TC_DISCARD_LOCK_OFF);
    size_t br_lk_done = a->pos; emit(a, 0);

    // Free: consume this axis only (so yaw+pitch both apply in Aiming)
    size_t lbl_free = a->pos;
    emit_atomic_take(a, 14, axis_off);
    size_t br_none = a->pos; emit(a, 0);
    emit(a, enc_fmov_s_w(16, 14));
    size_t br_no_aim = (size_t)-1;
    if (check_aim) {
        br_no_aim = a->pos; emit(a, 0);
        emit(a, enc_ldr_s(17, 13, OOT_TC_AIM_SCALE_OFF));
        emit(a, enc_fmul_s(16, 16, 17));
        emit(a, 0x1e26020eu);   // fmov w14, s16
    }
    size_t lbl_apply = a->pos;
    emit(a, enc_fadd_s(0, 0, 16));
    emit(a, enc_str_w(14, 13, last_off));
    emit_atomic_inc(a, OOT_TC_INJECT_HITS_OFF);

    size_t lbl_done = a->pos;
    emit_restore(a);
    emit(a, INSN_LDR_D10_POP30);
    emit(a, ret_insn);   // retab (or ret on non-PAC CPUs), copied verbatim from original site+4

    patch_rel(a, br_dis, enc_cbz_w, 16, lbl_done);
    patch_rel(a, br_free, enc_cbz_w, 14, lbl_free);
    patch_rel(a, br_lk_zero, enc_cbz_w, 14, lbl_done);
    a->buf[br_lk_done] = enc_b(a->base_va + br_lk_done * 4ULL, a->base_va + lbl_done * 4ULL);
    patch_rel(a, br_none, enc_cbz_w, 14, lbl_done);
    if (check_aim) patch_rel(a, br_no_aim, enc_cbz_w, 15, lbl_apply);
    return entry;
}

static uint64_t build_stub_locked_branch(asm_t *a, uint64_t state_va, uint64_t zero_va, uint64_t resume_va) {
    uint64_t entry = cur_va(a);
    emit(a, 0xa9bf47f0u);   // stp x16, x17, [sp, #-16]!
    emit(a, enc_adrp(16, cur_va(a), state_va));
    emit(a, enc_add_imm(16, 16, (uint32_t)(state_va & 0xfffu)));
    emit(a, enc_movz_w(17, 1));
    emit(a, enc_str_w(17, 16, OOT_TC_LOCKED_FLAG_OFF));
    emit(a, 0xa8c147f0u);   // ldp x16, x17, [sp], #16
    emit(a, enc_adrp(8, cur_va(a), zero_va));
    emit(a, enc_add_imm(8, 8, (uint32_t)(zero_va & 0xfffu)));
    emit(a, enc_b(cur_va(a), resume_va));
    return entry;
}

static uint64_t build_stub_aim_marker(asm_t *a, uint64_t state_va, uint64_t target_fn_va) {
    uint64_t entry = cur_va(a);
    emit(a, 0xa9bf47f0u);   // stp x16, x17, [sp, #-16]!
    emit(a, enc_adrp(16, cur_va(a), state_va));
    emit(a, enc_add_imm(16, 16, (uint32_t)(state_va & 0xfffu)));
    emit(a, enc_movz_w(17, 1));
    emit(a, enc_str_w(17, 16, OOT_TC_IN_AIM_OFF));
    emit(a, 0xa8c147f0u);   // ldp x16, x17, [sp], #16
    emit(a, enc_b(cur_va(a), target_fn_va));   // tail-branch: x30 untouched for PAC pacibsp/retab!
    return entry;
}

int oot_touch_cam_want(const char *mod_name, const char *build_id, uint64_t fps_state_off, int nro) {
    if (nro || !mod_name || strcmp(mod_name, "main") != 0) return 0;
    if (!build_id || strncmp(build_id, OOT_MAIN_BUILD_ID, 32) != 0) return 0;
    if (!fps_state_off) return 0;
    return 1;
}

static int check_word(const uint8_t *base, uint64_t off, uint64_t text_end, uint32_t expect, uint32_t alt) {
    if (off + 4 > text_end) return 0;
    uint32_t w; memcpy(&w, base + off, 4);
    return w == expect || (alt && w == alt);
}

static int is_adrp_x8(const uint8_t *base, uint64_t off, uint64_t text_end, uint64_t target_va) {
    if (off + 8 > text_end) return 0;
    uint32_t w0, w1; memcpy(&w0, base + off, 4); memcpy(&w1, base + off + 4, 4);
    return w0 == enc_adrp(8, (uint64_t)(uintptr_t)(base + off), target_va) &&
           w1 == enc_add_imm(8, 8, (uint32_t)(target_va & 0xfffu));
}

static int is_bl_to(const uint8_t *base, uint64_t off, uint64_t text_end, uint64_t fn_off) {
    if (off + 4 > text_end) return 0;
    uint32_t w; memcpy(&w, base + off, 4);
    return w == enc_bl((uint64_t)(uintptr_t)(base + off), (uint64_t)(uintptr_t)(base + fn_off));
}

int oot_touch_cam_install(uint8_t *base, uint64_t text_end, uint64_t fps_state_off, uint8_t *code_page, size_t code_cap) {
    if (!base || !code_page || code_cap < 1024 || !fps_state_off) return 0;
    uint64_t bva = (uint64_t)(uintptr_t)base;
    uint64_t state_va = bva + fps_state_off;
    uint64_t zero_va = bva + OOT_ZERO_FLOAT_OFF;
    uint64_t code_va = (uint64_t)(uintptr_t)code_page;

    // 1. Verify EVERY original instruction word before modifying a single byte.
    if (!check_word(base, SITE_ORBIT, text_end, INSN_FMUL_S1_S9_S9, 0) ||
        !check_word(base, SITE_ORBIT + 4, text_end, INSN_STR_S0_SP_0C, 0) ||
        !check_word(base, SITE_HELPER_PITCH, text_end, INSN_LDR_D10_POP30, 0) ||
        !check_word(base, SITE_HELPER_PITCH + 4, text_end, INSN_RETAB, INSN_RET) ||
        !check_word(base, SITE_HELPER_YAW, text_end, INSN_LDR_D10_POP30, 0) ||
        !check_word(base, SITE_HELPER_YAW + 4, text_end, INSN_RETAB, INSN_RET) ||
        !check_word(base, SITE_ALT_YAW, text_end, INSN_LDR_D10_POP30, 0) ||
        !check_word(base, SITE_ALT_YAW + 4, text_end, INSN_RETAB, INSN_RET) ||
        !check_word(base, SITE_ALT_PITCH, text_end, INSN_LDR_D10_POP30, 0) ||
        !check_word(base, SITE_ALT_PITCH + 4, text_end, INSN_RETAB, INSN_RET) ||
        !is_adrp_x8(base, LOCK_HELPER_PITCH, text_end, zero_va) ||
        !is_adrp_x8(base, LOCK_HELPER_YAW, text_end, zero_va) ||
        !is_adrp_x8(base, LOCK_ALT_YAW, text_end, zero_va) ||
        !is_adrp_x8(base, LOCK_ALT_PITCH, text_end, zero_va) ||
        !is_bl_to(base, AIM_CALL_PITCH, text_end, FN_HELPER_PITCH) ||
        !is_bl_to(base, AIM_CALL_YAW, text_end, FN_HELPER_YAW)) {
        LOG("[RED] [touchcam] instruction word mismatch in main; trampolines skipped");
        return 0;
    }

    if (!b_ok(bva + SITE_ORBIT, code_va) ||
        !b_ok(bva + SITE_HELPER_PITCH, code_va) ||
        !b_ok(bva + SITE_HELPER_YAW, code_va) ||
        !b_ok(bva + SITE_ALT_YAW, code_va) ||
        !b_ok(bva + SITE_ALT_PITCH, code_va) ||
        !b_ok(bva + AIM_CALL_PITCH, code_va) ||
        !b_ok(bva + AIM_CALL_YAW, code_va)) {
        LOG("[RED] [touchcam] code page out of +-128 MiB branch range; trampolines skipped");
        return 0;
    }

    uint32_t ret_hp, ret_hy, ret_ay, ret_ap;
    memcpy(&ret_hp, base + SITE_HELPER_PITCH + 4, 4);
    memcpy(&ret_hy, base + SITE_HELPER_YAW + 4, 4);
    memcpy(&ret_ay, base + SITE_ALT_YAW + 4, 4);
    memcpy(&ret_ap, base + SITE_ALT_PITCH + 4, 4);

    asm_t a = { .buf = (uint32_t *)code_page, .pos = 0, .cap = code_cap / 4, .base_va = code_va };
    uint64_t s_orbit = build_stub_orbit(&a, state_va, bva + SITE_ORBIT + 4);
    uint64_t s_hp    = build_stub_helper(&a, state_va, OOT_TC_PITCH_BITS_OFF, OOT_TC_LAST_PITCH_OFF, 1, ret_hp);
    uint64_t s_hy    = build_stub_helper(&a, state_va, OOT_TC_YAW_BITS_OFF,   OOT_TC_LAST_YAW_OFF,   1, ret_hy);
    uint64_t s_ay    = build_stub_helper(&a, state_va, OOT_TC_YAW_BITS_OFF,   OOT_TC_LAST_YAW_OFF,   0, ret_ay);
    uint64_t s_ap    = build_stub_helper(&a, state_va, OOT_TC_PITCH_BITS_OFF, OOT_TC_LAST_PITCH_OFF, 0, ret_ap);

    uint64_t l_hp = build_stub_locked_branch(&a, state_va, zero_va, bva + LOCK_HELPER_PITCH + 8);
    uint64_t l_hy = build_stub_locked_branch(&a, state_va, zero_va, bva + LOCK_HELPER_YAW + 8);
    uint64_t l_ay = build_stub_locked_branch(&a, state_va, zero_va, bva + LOCK_ALT_YAW + 8);
    uint64_t l_ap = build_stub_locked_branch(&a, state_va, zero_va, bva + LOCK_ALT_PITCH + 8);

    uint64_t m_ap = build_stub_aim_marker(&a, state_va, bva + FN_HELPER_PITCH);
    uint64_t m_ay = build_stub_aim_marker(&a, state_va, bva + FN_HELPER_YAW);

    if (a.pos >= a.cap) {
        LOG("[RED] [touchcam] trampoline page overflow (%zu/%zu)", a.pos, a.cap);
        return 0;
    }

    // 2. Patch branch instructions in main (still RW before loader.c seals RX).
    uint32_t w;
    w = enc_b(bva + SITE_ORBIT, s_orbit);            memcpy(base + SITE_ORBIT, &w, 4);
    w = enc_b(bva + SITE_HELPER_PITCH, s_hp);        memcpy(base + SITE_HELPER_PITCH, &w, 4);
    w = enc_b(bva + SITE_HELPER_YAW, s_hy);          memcpy(base + SITE_HELPER_YAW, &w, 4);
    w = enc_b(bva + SITE_ALT_YAW, s_ay);             memcpy(base + SITE_ALT_YAW, &w, 4);
    w = enc_b(bva + SITE_ALT_PITCH, s_ap);           memcpy(base + SITE_ALT_PITCH, &w, 4);
    w = enc_b(bva + LOCK_HELPER_PITCH, l_hp);        memcpy(base + LOCK_HELPER_PITCH, &w, 4);
    w = enc_b(bva + LOCK_HELPER_YAW, l_hy);          memcpy(base + LOCK_HELPER_YAW, &w, 4);
    w = enc_b(bva + LOCK_ALT_YAW, l_ay);             memcpy(base + LOCK_ALT_YAW, &w, 4);
    w = enc_b(bva + LOCK_ALT_PITCH, l_ap);           memcpy(base + LOCK_ALT_PITCH, &w, 4);
    w = enc_bl(bva + AIM_CALL_PITCH, m_ap);          memcpy(base + AIM_CALL_PITCH, &w, 4);
    w = enc_bl(bva + AIM_CALL_YAW, m_ay);            memcpy(base + AIM_CALL_YAW, &w, 4);

    // 3. Zero and initialize state slots on dm_fps_state.
    uint8_t *st = base + fps_state_off;
    memset(st + OOT_TC_STATE_OFF, 0, OOT_TC_STATE_END - OOT_TC_STATE_OFF);
    g_state = st;
    cfg_init_once();
    push_cfg_to_state();
    atomic_store_u32((uint32_t *)(st + OOT_TC_ACTIVE_FLAG_OFF), 1u);
    atomic_store(&g_installed, 1);

    LOG("[touchcam] installed 5 hooks + 4 lock stubs + 2 aim markers on main %s (%zu insns, state +0x%llx, code +%#llx)",
        OOT_MAIN_BUILD_ID, a.pos, (unsigned long long)(fps_state_off + OOT_TC_STATE_OFF),
        (unsigned long long)(code_va - bva));
    return 1;
}
