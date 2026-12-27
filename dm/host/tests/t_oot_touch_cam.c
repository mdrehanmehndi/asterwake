#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "../android/oot_touch_cam.h"

static int approx(float a, float b, float eps) { return fabsf(a - b) <= eps; }

int main(void) {
    // 1. Test sensitivity math (default 1:1 linear, no smoothing, no accel)
    oot_tc_cfg cfg = { .enabled = 1, .invert_x = 0, .invert_y = 0,
                       .sens_x = 3.2f, .sens_y = 2.2f, .aim_scale = 0.65f,
                       .accel = 0.0f, .smooth = 0.0f };
    float vx = 0, vy = 0, dyaw = 0, dpitch = 0;
    oot_tc_compute_delta(&cfg, &vx, &vy, 10.0f, 5.0f, 8.0f, &dyaw, &dpitch);
    assert(approx(dyaw, -32.0f, 1e-4f));   // right swipe -> turn right (-yaw)
    assert(approx(dpitch, 11.0f, 1e-4f));  // down swipe -> look down (+pitch)

    // Invert X/Y
    cfg.invert_x = 1; cfg.invert_y = 1;
    oot_tc_compute_delta(&cfg, &vx, &vy, 10.0f, 5.0f, 8.0f, &dyaw, &dpitch);
    assert(approx(dyaw, 32.0f, 1e-4f));
    assert(approx(dpitch, -11.0f, 1e-4f));

    // Flick accel above 120 mm/s
    cfg.invert_x = 0; cfg.invert_y = 0; cfg.accel = 1.0f;
    oot_tc_compute_delta(&cfg, &vx, &vy, 10.0f, 0.0f, 10.0f, &dyaw, &dpitch); // 1000 mm/s
    assert(dyaw < -32.0f * 2.9f); // boosted ~3x

    // Disabled -> zero
    cfg.enabled = 0;
    oot_tc_compute_delta(&cfg, &vx, &vy, 10.0f, 5.0f, 8.0f, &dyaw, &dpitch);
    assert(dyaw == 0.0f && dpitch == 0.0f);

    // 2. Test trampoline installer on synthetic main image (with matching instruction words)
    assert(oot_touch_cam_want("main", "e0f3ccfaf50065ae4ea01eb5aeb13b1a", 0x4ea4000, 0) == 1);
    assert(oot_touch_cam_want("sdk",  "e0f3ccfaf50065ae4ea01eb5aeb13b1a", 0x4ea4000, 0) == 0);
    assert(oot_touch_cam_want("main", "deadbeefdeadbeefdeadbeefdeadbeef", 0x4ea4000, 0) == 0);

    size_t img_sz = 0x5138000;
    uint8_t *base = mmap(NULL, img_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(base != MAP_FAILED);

    uint32_t w;
    w = 0x1e290921u; memcpy(base + 0x0062536cULL, &w, 4);
    w = 0xbd000fe0u; memcpy(base + 0x00625370ULL, &w, 4);
    uint64_t rets[] = { 0x00623b2cULL, 0x00623edcULL, 0x027a2dbcULL, 0x027a2e5cULL };
    for (size_t i = 0; i < 4; i++) {
        w = 0xfc4307eau; memcpy(base + rets[i], &w, 4);
        w = 0xd65f0fffu; memcpy(base + rets[i] + 4, &w, 4);
    }
    uint64_t locks[] = { 0x00623b4cULL, 0x00623efcULL, 0x027a2ddcULL, 0x027a2e7cULL };
    uint64_t zva = (uint64_t)(uintptr_t)(base + 0x03eee464ULL);
    for (size_t i = 0; i < 4; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)(base + locks[i]);
        int64_t pg = ((int64_t)(zva & ~0xfffULL) - (int64_t)(pc & ~0xfffULL)) >> 12;
        uint32_t adrp = 0x90000000u | (((uint32_t)pg & 3u) << 29) | ((((uint32_t)pg >> 2) & 0x7ffffu) << 5) | 8u;
        uint32_t add = 0x91000000u | ((uint32_t)(zva & 0xfffu) << 10) | (8u << 5) | 8u;
        memcpy(base + locks[i], &adrp, 4);
        memcpy(base + locks[i] + 4, &add, 4);
    }
    uint64_t acs[2][2] = { {0x027a0620ULL, 0x00623ac0ULL}, {0x027a0820ULL, 0x00623e70ULL} };
    for (int i = 0; i < 2; i++) {
        int64_t d = (int64_t)((acs[i][1] - acs[i][0]) >> 2);
        uint32_t bl = 0x94000000u | ((uint32_t)d & 0x03ffffffu);
        memcpy(base + acs[i][0], &bl, 4);
    }

    int ok = oot_touch_cam_install(base, 0x03c461d0ULL, 0x04ea4000ULL, base + 0x05134000ULL, 0x4000);
    assert(ok == 1);
    assert(oot_touch_cam_active() == 1);

    // Check every patched site is now B or BL into code page [0x5134000, 0x5138000)
    uint32_t pw;
    memcpy(&pw, base + 0x0062536cULL, 4); assert((pw & 0xfc000000u) == 0x14000000u);
    memcpy(&pw, base + 0x00623b2cULL, 4); assert((pw & 0xfc000000u) == 0x14000000u);
    memcpy(&pw, base + 0x027a0620ULL, 4); assert((pw & 0xfc000000u) == 0x94000000u);
    memcpy(&pw, base + 0x027a0820ULL, 4); assert((pw & 0xfc000000u) == 0x94000000u);

    // 3. Test stale-heartbeat flush (discarded_locked increments when camera ticks aren't advancing)
    uint32_t hits = 0, disc = 0, ticks = 0; float ly = 0, lp = 0;
    oot_touch_cam_feed(5.0f, 3.0f, 8.0f);
    oot_touch_cam_stats(&hits, &ly, &lp, &disc, &ticks);
    assert(hits == 0);

    // Bump tick_seq to simulate active camera, then feed
    *(volatile uint32_t *)(base + 0x04ea4000ULL + OOT_TC_TICK_SEQ_OFF) = 1;
    oot_touch_cam_feed(5.0f, 2.0f, 8.0f);
    uint32_t raw_y = *(volatile uint32_t *)(base + 0x04ea4000ULL + OOT_TC_YAW_BITS_OFF);
    uint32_t raw_p = *(volatile uint32_t *)(base + 0x04ea4000ULL + OOT_TC_PITCH_BITS_OFF);
    float fy, fp; memcpy(&fy, &raw_y, 4); memcpy(&fp, &raw_p, 4);
    assert(approx(fy, -16.0f, 1e-4f));
    assert(approx(fp, 2.4f, 1e-4f));

    // Flush as locked increments discarded_locked and zeroes slots
    oot_touch_cam_flush(1);
    oot_touch_cam_stats(&hits, &ly, &lp, &disc, &ticks);
    assert(disc == 1);
    assert(*(volatile uint32_t *)(base + 0x04ea4000ULL + OOT_TC_YAW_BITS_OFF) == 0);
    assert(*(volatile uint32_t *)(base + 0x04ea4000ULL + OOT_TC_PITCH_BITS_OFF) == 0);

    // 4. Test 3rd-person pitch delta clamping (both ends + no snap when already outside + NaN safety)
    float cdp = 0.0f;
    assert(oot_tc_clamp_pitch_delta(15.0f, 50.0f, -25.0f, 32.0f, &cdp) == 1 && approx(cdp, 17.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(15.0f, -60.0f, -25.0f, 32.0f, &cdp) == 1 && approx(cdp, -40.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(40.0f, 10.0f, -25.0f, 32.0f, &cdp) == 1 && approx(cdp, 0.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(40.0f, -5.0f, -25.0f, 32.0f, &cdp) == 0 && approx(cdp, -5.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(-30.0f, -10.0f, -25.0f, 32.0f, &cdp) == 1 && approx(cdp, 0.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(15.0f, 5.0f, -25.0f, 32.0f, &cdp) == 0 && approx(cdp, 5.0f, 1e-4f));
    assert(oot_tc_clamp_pitch_delta(15.0f, NAN, -25.0f, 32.0f, &cdp) == 1 && approx(cdp, 0.0f, 1e-4f));

    munmap(base, img_sz);
    printf("t_oot_touch_cam: ALL CHECKS PASSED\n");
    return 0;
}
