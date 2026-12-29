// cc -std=c11 -Wall -Wextra tools/test_pla_world.c -lm -o build/test_pla_world
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle/pla_world_sync.h"

static void test_wrap_and_turn(void) {
    Playback p = {0};
    float a[5] = {0, 1, 2, 3.10f, 0}, b[5] = {1, 2, 3, -3.10f, 1};
    assert(playback_push(&p, 1000, UINT32_MAX - 15, a) == SNAP_OK);
    assert(playback_push(&p, 1032, 16, b) == SNAP_OK);
    assert(playback_push(&p, 1033, 16, b) == SNAP_OLD);
    assert(playback_push(&p, 1034, 15, b) == SNAP_OLD);
    playback_draw(&p, 1086);
    assert(p.started && p.draw_t == 4294967296LL);
    for (int i = 0; i < 3; i++) assert(fabsf(p.tgt[i] - (i + 0.5f)) < 0.0001f);
    assert(fabsf(p.tgt[3] - 3.14159265f) < 0.0001f);
    assert(p.tgt_gait == 0.5f);
    assert(world_time_near(p.draw_t, UINT32_MAX) == p.draw_t - 1);
}

static void test_jitter(void) {
    Playback p = {0};
    int64_t last = 0;
    float pos = -1;
    for (int i = 0; i < 200; i++) {
        float v[] = {i * 0.08f, 0, 0, 0, 1};
        int now = 2000 + i * 16;
        int delay = i % 45 == 20 ? 140 : 0;
        assert(playback_push(&p, now + delay, i * 16, v) == SNAP_OK);
        playback_draw(&p, now);
        assert(p.tgt[0] >= pos && p.tgt[0] <= v[0]);
        if (p.started) {
            assert(p.draw_t >= last && p.draw_t - last <= 18);
            last = p.draw_t;
        }
        pos = p.tgt[0];
    }
    assert(p.n_snap == NSNAP);
    playback_draw(&p, 6000);
    assert(p.tgt_gait == 0);
    assert(fabsf(p.tgt[0] - 199 * 0.08f) < 0.0001f);
    float v[] = {500, 25, -7, 2, 0};
    assert(playback_push(&p, 6016, 3200, v) == SNAP_CUT);
    assert(!p.started && p.n_snap == 1);
    playback_draw(&p, 6100);
    assert(p.started && p.tgt[0] == 500);
    v[0] += 2;
    assert(playback_push(&p, 7016, 4200, v) == SNAP_OK);
    assert(!p.started && p.nlat == 1);
    playback_draw(&p, 7196);
    assert(p.started && p.tgt[0] == 501);
    playback_draw(&p, 7316);
    assert(p.tgt[0] == 502);
    v[0] += 9;
    assert(playback_push(&p, 8016, 5200, v) == SNAP_CUT);
}

static void test_outfit(void) {
    uint64_t fit[12];
    uint8_t buf[WORLD_OUTFIT_BYTES] = {'O', '1', 0, 255, 15};
    for (int i = 0; i < 12; i++) buf[5 + 8*i] = i + 1;
    assert(world_outfit_decode(fit, buf, sizeof buf, 0));
    for (int i = 0; i < 12; i++) assert(fit[i] == (uint64_t)i + 1);
    assert(!world_outfit_decode(fit, buf, sizeof buf - 1, 0));
    buf[4] = 16;
    assert(!world_outfit_decode(fit, buf, sizeof buf, 0));
    buf[3] = 0;
    buf[4] = 8;
    assert(world_outfit_decode(fit, buf, 13, 99));
    assert(fit[10] == 99 && fit[11] == 1);
    assert(!world_outfit_decode(fit, buf, 14, 99));
}

static void test_pose(void) {
    float local[BODY_JOINTS][12] = {0};
    int16_t slot[BODY_JOINTS];
    for (int i = 0; i < BODY_JOINTS; ++i) {
        slot[i] = BODY_JOINTS - 1 - i;
        local[i][7] = 1;
    }
    int hip = BODY_JOINTS - 1 - HIP_SLOT;
    local[hip][8] = 0.6f;
    PackedPose pose;
    assert(!pose_pack(&pose, local, slot, BODY_JOINTS - 1));
    assert(pose_pack(&pose, local, slot, BODY_JOINTS));
    uint8_t buf[WORLD_POSE_BYTES] = {0};
    buf[37] = 1;
    memcpy(buf+38, &pose, sizeof pose);
    Playback p = {0};
    float v[5] = {0};
    playback_push(&p, 1000, 1000, v);
    assert(!pose_decode(&pose, buf, sizeof buf - 1));
    assert(pose_decode(&p.snap[0].pose, buf, sizeof buf));
    p.snap[0].has_pose = true;
    memset(buf+38, 0, 8);
    assert(!pose_decode(&pose, buf, sizeof buf));
    local[hip][8] = 0.1f;
    local[hip][7] = -1;
    local[0][7] = 0;
    local[0][4] = 1;
    playback_push(&p, 1032, 1032, v);
    assert(pose_pack(&p.snap[1].pose, local, slot, BODY_JOINTS));
    p.snap[1].has_pose = true;
    playback_draw(&p, 1086);
    assert(p.body.valid && fabsf(p.body.hip[0] - 0.35f) < 0.0001f);
    assert(p.body.q[HIP_SLOT][3] == 1);
    assert(fabsf(p.body.q[slot[0]][0] - 0.707107f) < 0.0001f);
    playback_draw(&p, 1300);
    assert(!p.body.valid);
}

int main(void) {
    test_pose();
    assert(world_fade(0) == 0 && world_fade(WORLD_FADE_MS / 2) == 0.5f);
    for (int i = 0; i <= WORLD_FADE_MS; i++) assert(world_fade(i+1) >= world_fade(i));
    assert(world_fade(WORLD_FADE_MS + 50) == 1);
    test_wrap_and_turn();
    test_jitter();
    test_outfit();
    puts("PLA world playback tests passed");
}
