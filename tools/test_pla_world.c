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
    playback_push(&p, 1064, 1064, v); // Missing skin sample while aiming.
    playback_draw(&p, 1160);
    assert(p.body.valid && fabsf(p.body.hip[0] - 0.1f) < 0.0001f);
    playback_draw(&p, 1300);
    assert(p.body.valid && p.tgt_gait == 0);
    playback_draw(&p, 1510);
    assert(!p.body.valid);
    // A delayed present between two good skeletons must never select idle.
    playback_push(&p, 1584, 1584, v);
    p.snap[3].pose = p.snap[1].pose;
    p.snap[3].has_pose = true;
    playback_draw(&p, 1584);
    assert(p.body.valid);
}

static void test_throw_and_held(void) {
    uint8_t buf[WORLD_THROW_BYTES] = {'T', '1'};
    uint16_t item = 0x9b;
    uint32_t area = 0x5a0e19c4u;
    memcpy(buf + 2, &item, 2);
    memcpy(buf + 6, &area, 4);
    float vals[20];
    for (int i = 0; i < 20; i++) vals[i] = (i - 10) * 0.5f;
    uint32_t flags_word = 0x7bu;
    memcpy(buf + 10, vals, sizeof vals);
    memcpy(buf + 10 + 0x48, &flags_word, 4);
    uint8_t traj[WORLD_THROW_TRAJ_BYTES];
    uint16_t got = 0;
    uint32_t got_area = 0;
    assert(world_throw_decode(traj, &got, &got_area, buf, sizeof buf));
    assert(got == item && got_area == area && !memcmp(traj, buf + 10, sizeof traj));
    assert(world_throw_decode(NULL, &got, &got_area, buf, sizeof buf));
    assert(!world_throw_decode(traj, &got, &got_area, buf, sizeof buf - 1));
    uint8_t bad[WORLD_THROW_BYTES];
    memcpy(bad, buf, sizeof bad);
    bad[0] = 'X';
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    memcpy(bad, buf, sizeof bad);
    bad[1] = '2';
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    memcpy(bad, buf, sizeof bad);
    bad[4] = 2;
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    bad[4] = 1;
    assert(world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    bad[5] = 1;
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    memcpy(bad, buf, sizeof bad);
    memset(bad + 6, 0, 4);
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    uint16_t edge[4] = {0, 1, WORLD_THROW_MAX_ITEM, WORLD_THROW_MAX_ITEM + 1};
    bool ok[4] = {false, true, true, false};
    for (int i = 0; i < 4; i++) {
        memcpy(bad, buf, sizeof bad);
        memcpy(bad + 2, &edge[i], 2);
        assert(world_throw_decode(traj, &got, &got_area, bad, sizeof bad) == ok[i]);
    }
    uint32_t nan_bits = 0x7fc00000u, inf_bits = 0x7f800000u;
    memcpy(bad, buf, sizeof bad);
    memcpy(bad + 10 + 4 * 5, &nan_bits, 4);
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    memcpy(bad, buf, sizeof bad);
    memcpy(bad + 10 + 4 * 5, &inf_bits, 4);
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    float huge = 1.0e6f, lim = 1.0e5f;
    memcpy(bad, buf, sizeof bad);
    memcpy(bad + 10 + 4 * 19, &huge, 4);
    assert(!world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    memcpy(bad, buf, sizeof bad);
    memcpy(bad + 10 + 4 * 19, &lim, 4);
    assert(world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    // Non-float u32 flags at +0x48 (including NaN-like bits) must be accepted.
    memcpy(bad, buf, sizeof bad);
    memcpy(bad + 10 + 0x48, &nan_bits, 4);
    assert(world_throw_decode(traj, &got, &got_area, bad, sizeof bad));

    // Offline avatars stand beside the sender. Leave the original packet,
    // orientation, velocity, flags and every non-position field unchanged.
    memcpy(bad, buf, sizeof bad);
    world_offset_replay(bad + 10);
    assert(world_throw_decode(traj, &got, &got_area, bad, sizeof bad));
    float xyz[3];
    memcpy(xyz, traj, sizeof xyz);
    assert(xyz[0] == vals[0] - 3 && xyz[1] == vals[1] && xyz[2] == vals[2] + 1.6f);
    assert(!memcmp(buf, bad, 10) && !memcmp(buf+22, bad+22, sizeof buf - 22));

    uint8_t hb[WORLD_HELD_BYTES] = {'H', '1', 0xae, 0x06, 1, 0};
    memcpy(hb + 6, &area, 4);
    bool vis = false;
    assert(world_held_decode(&got, &vis, &got_area, hb, sizeof hb));
    assert(got == 0x6ae && vis && got_area == area);
    assert(!world_held_decode(&got, &vis, &got_area, hb, sizeof hb - 1));
    hb[4] = 2;
    assert(!world_held_decode(&got, &vis, &got_area, hb, sizeof hb));
    hb[4] = 0; hb[2] = 0; hb[3] = 0;
    assert(world_held_decode(&got, &vis, &got_area, hb, sizeof hb) && got == 0 && !vis);
    hb[4] = 1;
    assert(!world_held_decode(&got, &vis, &got_area, hb, sizeof hb));
}

// Synthetic one-way latency, jitter, reordering and one lost packet in 20.
static void test_delayed_link(void) {
    Playback p = {0};
    int old = 0, frames = 0, holds = 0;
    float last = 0;
    for (int now = 0; now < 8000; ++now) {
        for (int i = 0; i <= now/16; ++i) {
            int tx = 16*i;
            if (i%20 == 9 || tx + 40 + (i*37)%61 != now) continue;
            float v[5] = {tx * 0.005f, 0, 0, 0, 1};
            int rc = playback_push(&p, now, tx, v);
            assert(rc != SNAP_CUT);
            old += rc == SNAP_OLD;
        }
        if (now % 16) continue;
        playback_draw(&p, now);
        if (!p.started) continue;
        float step = p.tgt[0] - last;
        assert(isfinite(step) && step >= 0 && step < 0.10f);
        if (frames && step == 0) ++holds;
        last = p.tgt[0];
        ++frames;
    }
    assert(old && frames > 450 && holds < frames/20 && last > 38);
    printf("Delayed link: %d frames, %d holds, %d stale packets ignored\n", frames, holds, old);
}

static void test_partners(void) {
    PartnerPose pose;
    uint8_t arm[] = {0, 1, 0, 0, 0, 127};
    assert(partner_pose_decode(&pose, arm, sizeof arm));
    PartnerPose bpose = {.count=1, .q={{0, 0, -90, -90}}}, mix;
    partner_pose_blend(&mix, &pose, &bpose, 0.5f);
    assert(mix.q[0][2] == 45 && mix.q[0][3] == 109);
    partner_pose_blend(&mix, &pose, &bpose, 1);
    assert(mix.q[0][2] == -90);
    bpose.slot = 1;
    partner_pose_blend(&mix, &pose, &bpose, 0.5f);
    assert(!memcmp(&mix, &pose, sizeof pose));
    assert(!partner_pose_decode(&pose, arm, sizeof arm-1));
    arm[0] = WORLD_PARTNERS;
    assert(!partner_pose_decode(&pose, arm, sizeof arm));
    arm[0] = arm[5] = 0;
    assert(!partner_pose_decode(&pose, arm, sizeof arm));
    uint8_t b[WORLD_PARTNER_BYTES] = {'B','1',99,0,0,0,42};
    WorldPartner got[WORLD_PARTNERS], mon = {.species=501, .scale=1, .alpha=1, .shiny=1};
    uint32_t stamp;
    memcpy(b+10, &mon, sizeof mon);
    assert(world_partners_decode(got, &stamp, b, sizeof b, 42));
    assert(stamp == 99 && got[0].species == 501 && got[0].alpha && got[0].shiny && !got[1].species);
    assert(!world_partners_decode(got, &stamp, b, sizeof b, 43));
    assert(!world_partners_decode(got, &stamp, b, sizeof b-1, 42));
    mon.species = 58;
    assert(!world_partner_valid(&mon));
    mon.form = 1;
    assert(world_partner_valid(&mon));
    mon.scale = NAN;
    memcpy(b+10, &mon, sizeof mon);
    assert(!world_partners_decode(got, &stamp, b, sizeof b, 42));
    memset(b+10, 0, sizeof b-10);
    assert(world_partners_decode(got, &stamp, b, sizeof b, 42) && !got[0].species);
}

int main(void) {
    test_pose();
    test_partners();
    assert(world_fade(0) == 0 && world_fade(WORLD_FADE_MS / 2) == 0.5f);
    for (int i = 0; i <= WORLD_FADE_MS; i++) assert(world_fade(i+1) >= world_fade(i));
    assert(world_fade(WORLD_FADE_MS + 50) == 1);
    test_wrap_and_turn();
    test_jitter();
    test_delayed_link();
    test_outfit();
    test_throw_and_held();
    puts("PLA world playback tests passed");
}
