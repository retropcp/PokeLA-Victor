// cc -std=c11 -Wall -Wextra tools/test_pla_world.c -lm -o build/test_pla_world
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle/pla_world_wire.h"

#include "../runtime/hle/pla_wild_sync.h"

static void test_wild(void) {
    uint8_t b[WILD_MAX_BYTES];
    const float vp[16] = {[0]=1, [5]=1, [14]=1};
    const float eye[3] = {0};
    WildView view = {0};
    wild_view_write(b, 123, 1, vp);
    assert(!wild_view_read(&view, b, sizeof b, 123, 1000));
    assert(!wild_view_read(&view, b, WILD_VIEW_BYTES, 124, 1000));
    assert(wild_view_read(&view, b, WILD_VIEW_BYTES, 123, 1000));
    assert(!wild_view_read(&view, b, WILD_VIEW_BYTES, 123, 1100));
    wild_view_write(b, 123, 2, vp);
    memset(b+42, 0xff, 4);
    assert(!wild_view_read(&view, b, WILD_VIEW_BYTES, 123, 1200));
    WildEntry pool[40];
    for (int i = 0; i < 40; ++i)
        pool[i] = (WildEntry){i+1, {.species=396, .at={0,0,40-i,3.1f}, .scale=1}, 1000+i, UINT64_MAX-i, 8, 0, 0};
    pool[0].mon.at[0] = 44; // off the side
    pool[1].mon.at[1] = 45; // above
    pool[2].mon.at[2] = -1; // behind
    pool[3].mon.at[2] = 61; // outside interest range
    assert(!wild_select(&view, eye, pool, 4).count);
    // The first job can be behind the camera. Motion membership must
    // never erase its host seed, even after an empty view or reordering.
    WildQueue queue = {0};
    wild_request(&queue, pool+2, false, 1000);
    assert(wild_request_next(&queue, b, 123, 1000) == WILD_REQUEST_BYTES);
    assert(!wild_request_next(&queue, b, 123, 1050));
    wild_request(&queue, pool+2, false, 2200);
    assert(wild_request_next(&queue, b, 123, 2200) == WILD_REQUEST_BYTES);
    WildEntry hint;
    assert(!wild_request_read(&hint,b,WILD_REQUEST_BYTES-1,123,eye));
    assert(!wild_request_read(&hint,b,WILD_REQUEST_BYTES,124,eye));
    assert(!wild_request_read(&hint,b,WILD_REQUEST_BYTES,123,(float[]){200,0,0}));
    assert(wild_request_read(&hint,b,WILD_REQUEST_BYTES,123,eye) && !hint.seed);
    static WildRegistry registry;
    WildSlot *remote = wild_reserve(&registry, hint, 2200, false);
    assert(remote && remote->entry.seed && remote->entry.seed != pool[2].seed);
    uint64_t seed = remote->entry.seed;
    assert(wild_reserve(&registry,pool[2],2400,true) == remote && seed == remote->entry.seed);
    WildReceiver answer = {0};
    int reply = wild_reply(b,&remote->entry,123,2400);
    assert(wild_decode_packet(&answer,b,reply,123,2410,true));
    assert(answer.current.entries[0].seed == seed);
    wild_request(&queue, pool+2, true, 2420);
    assert(!wild_request_next(&queue,b,123,2600));
    WildEvent observation = {.slot=hint.slot,.seed=seed,.stamp=42,.phase=WILD_NOTICE,.meter=40,.ui=1,.state=1};
    memcpy(observation.at,hint.mon.at,16);
    int size=wild_event_write(b,&observation,123,true);
    WildEvent event;
    assert(!wild_event_read(&event,b,size,123,false));
    assert(!wild_event_read(&event,b,size-1,123,true));
    assert(!wild_event_read(&event,b,size,124,true));
    assert(wild_event_read(&event,b,size,123,true));
    assert(event.ui==1 && event.meter==40 && !event.flags);
    b[51]=101;
    assert(!wild_event_read(&event,b,size,123,true));
    assert(wild_observe(remote,&event,11,eye,2700));
    assert(!wild_observe(remote,&event,11,eye,2701));
    event.phase=WILD_BATTLE;
    event.move_id=416;
    event.ui=2; event.meter=100; event.flags=WILD_NO_CATCH;
    event.event=0x0114;
    event.stage=5;
    ++event.stamp;
    assert(!wild_observe(remote,&event,22,(float[]){100,0,0},2705));
    assert(wild_observe(remote,&event,22,eye,2710));
    assert(!wild_observe(remote,&event,11,eye,2720));
    assert(!wild_observe(remote,&event,0,eye,2730));
    assert(remote->owner==22 && remote->phase==WILD_BATTLE && remote->expires==3910);
    WildEvent update=event;
    update.stamp=2730;
    size=wild_event_write(b,&update,123,true);
    assert(wild_event_read(&event,b,size,123,true));
    assert(event.ui==2 && event.meter==100 && event.flags==WILD_NO_CATCH);
    assert(event.move_id==416 && event.event==0x0114);
    RigState battle = {.count=7}, received = {0};
    RigCursor cursor={0};
    for (int i=0;i<7;++i) battle.q[i][3]=1;
    battle.xyz[0][1]=1.5f;
    int bones=rig_encode(b+size,WILD_POSE_BYTES,0,&battle,&cursor,true,false);
    assert(bones>0 && bones<=WILD_POSE_BYTES);
    assert(wild_observation_read(&event,&received,b,size+bones,123,true));
    assert(received.count==7 && received.xyz[0][1]==1.5f);
    assert(!wild_observation_read(&event,&received,b,size+bones-1,123,true));
    WildEvent attack = {.slot=hint.slot,.seed=seed,.stamp=44,.phase=WILD_AGGRO,
                        .meter=100,.ui=2,.flags=WILD_NO_CATCH|WILD_ATTACK,.state=5};
    wild_event_write(b,&attack,123,true);
    assert(wild_observation_read(&event,&received,b,size+bones,123,true));
    assert(event.phase==WILD_AGGRO && event.flags==3);
    assert(!wild_observe(remote,&event,11,eye,2780));
    wild_event_write(b,&update,123,true);
    b[size]=1;
    assert(!wild_observation_read(&event,&received,b,size+bones,123,true));
    b[46]=WILD_ROAM;
    assert(!wild_event_read(&event,b,size,123,true));
    b[46]=WILD_BATTLE;
    memset(b+26,0xff,4);
    assert(!wild_event_read(&event,b,size,123,true));
    assert(wild_observe(remote,&observation,11,eye,4000));
    observation.seed++;
    assert(!wild_observe(remote,&observation,11,eye,5200));
    WildFx fx={.key=0xaa132e173d49d11cull,.id=6,.pos={4,1,0},.q={0,0,0,32767},.scale=1}, copy;
    wild_fx_write(b,&fx);
    assert(wild_fx_read(&copy,b,eye) && copy.id==6 && copy.key==fx.key && copy.pos[0]==4);
    assert(!wild_fx_read(&copy,b,(float[]){100,0,0}));
    memset(b+28,0,8);
    assert(!wild_fx_read(&copy,b,eye));
    wild_fx_write(b,&fx);
    memset(b+12,255,4);
    assert(!wild_fx_read(&copy,b,eye));
    WildSender boot = {0};
    WildReceiver page = {0};
    WildCatalog approved = {0};
    int bytes = wild_bootstrap(b, &boot, pool, 40, eye, 123, 1000);
    assert(bytes == WILD_MAX_BYTES && !wild_decode(&page, b, bytes, 123, 1000));
    assert(!wild_decode_packet(&page, b, bytes, 124, 1000, true));
    assert(!wild_decode_packet(&page, b, bytes-1, 123, 1000, true));
    assert(wild_decode_packet(&page, b, bytes, 123, 1000, true));
    wild_remember(&approved, &page.current, page.stamp, 1000);
    assert(wild_placement(&approved, 1002, 1001)->id == 3);
    bytes = wild_bootstrap(b, &boot, pool, 40, eye, 123, 1300);
    assert(bytes == WILD_HEADER + 16*WILD_FULL);
    assert(wild_decode_packet(&page, b, bytes, 123, 1300, true));
    wild_remember(&approved, &page.current, page.stamp, 1300);
    assert(!wild_bootstrap(b, &boot, pool, 40, eye, 123, 1600));
    wild_remember(&approved, &(WildSet){0}, 1600, 1600);
    for (int i = 0; i < 40; ++i) {
        const WildEntry *e = wild_placement(&approved, pool[i].slot, 2000);
        assert(e && e->seed == pool[i].seed);
    }
    WildSet change = {.count = 1, .entries = {pool[2]}};
    change.entries[0].seed = 123456;
    wild_remember(&approved, &change, 2000, 2000);
    change.entries[0].seed = 1;
    wild_remember(&approved, &change, 1700, 2100);
    assert(wild_placement(&approved, 1002, 2300)->seed == 123456);
    assert(!wild_placement(&approved, 1002, 2001+WILD_BOOT_TTL));
    assert(wild_bootstrap(b, &boot, pool, 40, eye, 123, 4000) == WILD_MAX_BYTES);
    assert(!wild_bootstrap(b, &boot, pool, 40, (float[]){500,0,0}, 123, 8000));
    WildSet set = wild_select(&view, eye, pool, 40);
    assert(set.count == WILD_MAX && set.entries[0].id == 40 && set.entries[23].id == 17);
    WildSender tx = {0};
    WildReceiver rx = {0}, late = {0};
    int n = wild_encode(b, &tx, &set, 123, 1000);
    assert(n == WILD_MAX_BYTES && n <= 1144);
    assert(!wild_decode(&rx, b, n, 124, 1000));
    for (int i = 0; i < n; ++i) assert(!wild_decode(&rx, b, i, 123, 1000));
    assert(!rx.received && wild_decode(&rx, b, n, 123, 1000));
    const WildEntry *first = wild_slot(&rx.current, 1039);
    assert(first && first->seed == UINT64_MAX-39 && first->mon.species == 396 && first->level == 8);
    assert(rx.current.count == WILD_MAX && !wild_decode(&rx, b, n, 123, 1010));
    assert(!wild_encode(b, &tx, &set, 123, 1300)); // idle
    set.entries[0].mon.at[0] = 1;
    set.entries[0].mon.at[3] = -3.1f;
    n = wild_encode(b, &tx, &set, 123, 1600);
    assert(n == WILD_HEADER + WILD_MOTION*WILD_MAX && wild_decode(&rx, b, n, 123, 1600));
    assert(wild_decode(&late, b, n, 123, 1600) && !late.current.count);
    WorldPartner p = wild_sample(&rx, 0, 1750);
    assert(fabsf(p.at[0]-.5f) < .001f && fabsf(fabsf(p.at[3])-3.141593f) < .001f);
    // A graph change with unchanged coordinates still needs a sample.
    set.entries[0].move = 48;
    set.entries[0].action = wild_next_action(252, WILD_RIGHT);
    n = wild_encode(b, &tx, &set, 123, 1900);
    assert(n == WILD_HEADER + WILD_MOTION*WILD_MAX && wild_decode(&rx, b, n, 123, 1900));
    assert(rx.current.entries[0].move == 48 && rx.current.entries[0].action == WILD_RIGHT);
    assert(!wild_encode(b, &tx, &set, 123, 2200));
    set.count = 2;
    n = wild_encode(b, &tx, &set, 123, 2800);
    assert(wild_decode(&late, b, n, 123, 2800) && late.current.count == 2);
    memcpy(b+WILD_HEADER+WILD_FULL, b+WILD_HEADER, 4);
    assert(!wild_decode(&rx, b, n, 123, 2800) && rx.current.count == WILD_MAX);
    memset(b+WILD_HEADER+20, 0xff, 2); // invalid species
    memcpy(b+WILD_HEADER+WILD_FULL, &set.entries[1].id, 4);
    assert(!wild_decode(&rx, b, n, 123, 2800) && rx.current.count == WILD_MAX);
    // A malformed native spawn must not change the previously accepted set.
    assert(!wild_spawn_valid(&(WildEntry){.mon=first->mon, .slot=1, .level=0}));
    assert(!wild_spawn_valid(&(WildEntry){.mon=first->mon, .slot=1, .level=101}));
    assert(!wild_spawn_valid(&(WildEntry){.mon=first->mon, .slot=0, .level=1}));
    set.count = 0;
    n = wild_encode(b, &tx, &set, 123, 3100);
    assert(n == WILD_HEADER && wild_decode(&rx, b, n, 123, 3100) && !rx.current.count);
    assert(wild_newer(1, UINT32_MAX, 100));
}

static void test_rides(void) {
    Playback swap = {.n_snap=2, .draw_t=100};
    swap.snap[0].ride.type = 1;
    swap.snap[1].ride.type = 4;
    swap.snap[1].ms = 181;
    assert(!world_ride_pending(&swap));
    swap.draw_t++;
    assert(world_ride_pending(&swap));
    swap.ride_a = 1;
    assert(!world_ride_pending(&swap));
    assert(world_rider_glow(1750, true) == 1);
    assert(world_rider_glow(3300, true) == 0);
    assert(world_rider_glow(210, false) == 1);
    assert(world_rider_glow(410, false) == .5f);
    assert(world_rider_glow(560, false) == 0);
    uint8_t base_pose[1144] = {'P','2'}, b[1144], expanded[1144];
    base_pose[37] = 1;
    int16_t one = 32767;
    for (int j = 0; j < BODY_JOINTS; ++j) memcpy(base_pose+38+8*j+6, &one, 2);
    memcpy(base_pose+WORLD_POSE_BYTES, "H2", 2);
    int state = WORLD_POSE_BYTES + WORLD_HAND_BYTES;
    memcpy(base_pose+state, "S1", 2);
    base_pose[state+6] = NMIRROR;
    int size = state + WORLD_STATE_BYTES;
    int base = world_transcode_pose(b, sizeof b, base_pose, size, true);
    assert(base == WORLD_POSE3_BYTES + WORLD_HAND_BYTES + WORLD_STATE_BYTES);
    float saddle[16] = {0,1,0,0, -1,0,0,0, 0,0,1,0, 0,0,0,1};
    float half_turn[16] = {-1,0,0,0, 0,1,0,0, 0,0,-1,0, 0,0,0,1};
    RidePose src = {.count = RIDE_JOINTS, .offset = {42,-6210,17}}, dst = {0};
    assert(!ride_orientation(src.q[0], (float[16]){0}));
    assert(ride_orientation(src.q[0], saddle));
    assert(ride_orientation(src.q[1], half_turn));
    for (int j = 0; j < RIDE_JOINTS; ++j) src.q[2+j][3] = 32767;
    for (int type = 1; type <= RIDE_TYPES; ++type) {
        b[1] = '3';
        src.type = type;
        int n = world_append_ride(b, sizeof b, base, &src);
        assert(n <= 1144 && n > base && b[1] == '4');
        assert(!world_append_ride(b, n-1, base, &src));
        assert(world_read_ride(&dst, b, n) == base);
        assert(world_transcode_pose(expanded, sizeof expanded, b, base, false) == size);
        assert(!memcmp(expanded, base_pose, size) && world_pose_state(expanded, size) == WORLD_STATE_BYTES);
        assert(dst.type == type && dst.count == RIDE_JOINTS && dst.offset[1] == -6210);
        assert(dst.q[1][1] == 32767 && dst.q[0][2] > 23165);
        assert(!world_read_ride(&dst, b, n-1));
        b[n-1] = RIDE_JOINTS+1;
        assert(!world_read_ride(&dst, b, n));
        b[n-1] = RIDE_JOINTS;
        b[n-2] = 6;
        assert(!world_read_ride(&dst, b, n));
    }
    Playback p = {0};
    float pos[5] = {0,70,0,0,0};
    assert(playback_push(&p, 1000, 1000, pos) == SNAP_OK);
    p.snap[0].ride = src;
    assert(playback_push(&p, 1032, 1032, pos) == SNAP_OK);
    p.snap[1].ride = src;
    for (int j = 0; j < 4; ++j) p.snap[1].ride.q[0][j] *= -1;
    playback_draw(&p, 1086);
    float q[4];
    ride_rotation(q, &p, 0);
    assert(p.ride_b == 1 && fabsf(q[2]-.707107f) < .0001f && q[3] > .7f);
    p.snap[1].ride.type = 3;
    playback_draw(&p, 1087);
    assert(p.ride_a == p.ride_b); // never blend two different skeletons
    for (int i = 2; i <= NSNAP; ++i)
        assert(playback_push(&p, 1000+32*i, 1000+32*i, pos) == SNAP_OK);
    assert(!p.snap[NSNAP-1].ride.type);
}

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

static void test_remote_flight(void) {
    // A party launch can never run through the local capture code, even
    // if it uses an unknown ball ID. Empty balls share that restriction.
    uint16_t balls[] = {1710,1711,1712,1713,1746,1747,1748,1749,1750};
    for (unsigned i = 0; i < sizeof balls / sizeof *balls; ++i) {
        assert(world_visual_ball(balls[i],true));
        assert(world_visual_ball(balls[i],false));
    }
    assert(world_visual_ball(1,true));
    assert(!world_visual_ball(155,false) && !world_visual_ball(1716,false));
    float traj[20] = {1,2,3,[8]=3,[9]=4,[10]=-10,[13]=-10}, p[3];
    assert(world_ball_predict(p,(const uint8_t *)traj,100));
    assert(fabsf(p[0]-1.3f)<.001f && fabsf(p[1]-2.35f)<.001f && p[2]==2);
    assert(!world_ball_predict(p,(const uint8_t *)traj,1000));
    traj[8]=NAN;
    assert(!world_ball_predict(p,(const uint8_t *)traj,10));
    uint8_t b[WORLD_BALL_SAMPLE] = {'T','2'};
    BallTrack track = {.item=1710,.start=1000,.at=1000};
    uint32_t area=10, at=1100;
    memcpy(b+2,&area,4);
    memcpy(b+6,&track.item,2);
    memcpy(b+8,&at,4);
    memcpy(b+12,(float[]){1,2,3},12);
    assert(!world_ball_sample(&track,b,sizeof b-1,area,1100));
    assert(!world_ball_sample(&track,b,sizeof b,11,1100));
    assert(world_ball_sample(&track,b,sizeof b,area,1100));
    assert(!world_ball_sample(&track,b,sizeof b,area,1100));
    assert(world_ball_position(&track,1050,p) && p[2]==1.5f);
    assert(!world_ball_position(&track,1500,p));
    bool air=false;
    assert(!world_ride_air(1,0,&air));
    assert(!strcmp(world_ride_air(1,1,&air),"PLAY_PM_RIDE_RUNNING_THROUGH_JUMP"));
    assert(!world_ride_air(1,1,&air));
    assert(!world_ride_air(1,-1,&air));
    assert(!strcmp(world_ride_air(1,0,&air),"PLAY_PM_RIDE_RUNNING_THROUGH_LAND_SW"));
    assert(!world_ride_air(1,0,&air));
    assert(!world_ride_air(2,1,&air));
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

    uint8_t ordered[WORLD_POSE_BYTES + WORLD_HAND_BYTES] = {0};
    uint8_t *hand = ordered + WORLD_POSE_BYTES;
    hand[0] = 'H';
    hand[1] = '2';
    assert(world_pose_hand(&got, ordered, sizeof ordered) && !got);
    item = 1632; // Dazzling Honey
    memcpy(hand+2, &item, 2);
    assert(world_pose_hand(&got, ordered, sizeof ordered) && got == item);
    assert(world_pose_hand(&got, hand-37, 41) && got == item);
    assert(!world_pose_hand(&got, ordered, sizeof ordered-1));
    for (int i = 0; i < 2; ++i) {
        uint8_t data[WORLD_POSE_BYTES + WORLD_HAND_BYTES + WORLD_STATE_BYTES] = {'P','2'};
        int base = (i ? WORLD_POSE_BYTES : 37) + WORLD_HAND_BYTES;
        memcpy(data + base - WORLD_HAND_BYTES, hand, WORLD_HAND_BYTES);
        uint8_t *state = data + base;
        state[0] = 'S'; state[1] = '1'; state[6] = NMIRROR;
        int bytes = base + WORLD_STATE_BYTES;
        assert(world_pose_state(data, bytes) == WORLD_STATE_BYTES);
        assert(world_pose_hand(&got, data, bytes-world_pose_state(data, bytes)) && got == item);
        assert(!world_pose_state(data, bytes - 1));
        assert(!world_pose_state(data, base));
        state[2]++;
        assert(!world_pose_state(data, bytes));
        state[2]--;
        state[6] = 0;
        assert(!world_pose_state(data, bytes));
    }
    hand[3] = 255;
    assert(!world_pose_hand(&got, ordered, sizeof ordered));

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

static void test_round_trip(void) {
    Playback p = {0};
    float me[3] = {0};
    int next = 0, far_packets = 0, near_packets = 0;
    bool left = false, returned = false;
    for (int ms = 0; ms < 16000; ms += 8) {
        float distance = 3 + 0.01f * fminf(ms, fmaxf(0, 15000 - ms));
        float sample[5] = {distance, 0, 0, 0, 0};
        if (ms >= next) {
            unsigned interval = world_update_interval(me, sample);
            far_packets += interval == 200;
            near_packets += interval == 16;
            next = ms + interval;
            assert(playback_push(&p, ms, ms, sample) == SNAP_OK);
        }
        playback_draw(&p, ms);
        if (!p.started) continue;
        if (p.tgt[0] > 75) left = true;
        if (left && p.tgt[0] < 17) returned = true;
    }
    assert(left && returned && far_packets > 10 && near_packets > 150);
    assert(fabsf(p.tgt[0] - 3) < 0.01f);
}

static void test_partner_root(void) {
    WorldPartner party[WORLD_PARTNERS] = {{.species=453, .scale=0.1f}};
    assert(world_partner_flying(party));
    party[0].at[3] = 1.37f;
    assert(!world_partner_flying(party));
    party[0].at[3] = 0;
    party[0].scale = 1;
    assert(!world_partner_flying(party));
    // Even a long sit, the first sample, and the densest pose must
    // override the detached skin's terrain-adjusted body joint.
    RigState last = {0}, pose = {.count=PARTNER_JOINTS};
    RigActivity motion = {0};
    for (int i = 0; i < pose.count; ++i) pose.q[i][3] = 1;
    pose.xyz[3][1] = 0.3375f;
    for (int i = 0; i < 60; ++i) {
        memset(pose.animated, 0, sizeof pose.animated);
        rig_sample(&pose, &last, &motion);
        assert(pose.animated[3] == (RIG_POSITION | RIG_ROTATION));
        last = pose;
    }
    memset(pose.animated, RIG_POSITION | RIG_ROTATION, sizeof pose.animated);
    uint8_t buf[640 - WORLD_PARTY3_BYTES];
    RigCursor cursor = {0};
    assert(!rig_encode(buf, sizeof buf, 0, &pose, &cursor, false, false));
    assert(!rig_encode(buf, 67, 0, &pose, &cursor, true, false));
    memset(&last, 0, sizeof last);
    for (int round = 0; round < 32; ++round) {
        int size = rig_encode(buf, sizeof buf, 0, &pose, &cursor, true, false);
        assert(size >= 68 && size <= (int)sizeof buf);
        if (round % 5 == 2) continue; // lost datagram
        RigState decoded[WORLD_PARTNERS] = {0};
        assert(rig_decode(decoded, party, buf, size, true));
        assert(decoded[0].animated[3] == (RIG_POSITION | RIG_ROTATION));
        assert(fabsf(decoded[0].xyz[3][1] - pose.xyz[3][1]) < 0.00013f);
        rig_continue(decoded, &last);
        last = decoded[0];
    }
    assert(last.count == PARTNER_JOINTS);
    for (int i = 0; i < last.count; ++i)
        assert(last.animated[i] == (RIG_POSITION | RIG_ROTATION));

    float bones[5][12] = {0};
    for (int i = 0; i < 5; ++i) bones[i][7] = 1;
    bones[1][9] = -57.9f;
    bones[2][7] = NAN;
    bones[3][9] = 0.338f;
    rig_capture(&pose, bones, 5);
    int bytes = rig_encode(buf, sizeof buf, 0, &pose, &cursor, false, false);
    RigState decoded[WORLD_PARTNERS] = {0};
    assert(rig_decode(decoded, party, buf, bytes, true));
    assert(decoded[0].count == 5);
    assert(decoded[0].animated[1] == RIG_ROTATION);
    assert(decoded[0].animated[2] == RIG_POSITION);
    assert(fabsf(decoded[0].xyz[3][1] - 0.338f) < 0.00013f);
}

static void test_held_turn(void) {
    // Reuse the same wrist while the skin is out of view. The trainer
    // turns a half rotation and changes position before rendering again.
    const float scale[3] = {1, 1, 1};
    const float wrist[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0.2f,1.4f,0.3f,1};
    float hand[16];
    memcpy(hand, wrist, sizeof hand);
    world_hand_matrix(hand, (float[]){3,2,5,0}, scale);
    assert(fabsf(hand[12]-3.2f) < 1e-5f && fabsf(hand[14]-5.3f) < 1e-5f);
    memcpy(hand, wrist, sizeof hand);
    world_hand_matrix(hand, (float[]){8,2,7,3.14159265f}, scale);
    assert(fabsf(hand[12]-7.8f) < 1e-5f && fabsf(hand[14]-6.7f) < 1e-5f);
    assert(fabsf(hand[13]-3.4f) < 1e-5f && hand[10] < -0.99f && hand[15] == 1);
}

static void test_partner_contact(void) {
    float origin[3] = {10, 5, 7};
    WaterRide water = {0};
    assert(!water_motion(&water, (float[]){0, 25, 0}, 1000));
    assert(water_motion(&water, (float[]){1, 25, 0}, 1100) == WAKE_ON);
    assert(water_motion(&water, (float[]){2, 25.4f, 0}, 1200) == (WAKE_OFF | WATER_JUMP));
    assert(!water_motion(&water, (float[]){3, 26, 0}, 1300));
    assert(!water_motion(&water, (float[]){8, 30.5f, 0}, 1750));
    assert(!water_motion(&water, (float[]){9, 29, 0}, 1850));
    assert(water.airborne && water.surface == 25);
    assert(water_motion(&water, (float[]){10, 25, 0}, 2050) == WAKE_ON);
    assert(!water_motion(&water, (float[]){10, 25, 0}, 2200));
    assert(water_motion(&water, (float[]){10, 25, 0}, 2300) == WAKE_OFF);
    assert(world_mount_rise(1, 3, 0) == 1);
    assert(world_mount_rise(1, 3, 105) == 2);
    assert(world_mount_rise(1, 3, 210) == 3);
    assert(world_mount_rise(1, 30, 5) == 30);
    assert(world_action_live('T', 1000, 1060));
    assert(!world_action_live('T', 1000, 1150));
    assert(!world_action_live('T', 1000, 4500));
    assert(!world_action_live('T', 0, 25));
    assert(world_action_live('B', 0, 4500));
    assert(world_native_gait(.7f, false, origin, origin) == .7f);
    assert(!world_native_gait(1, true, origin, origin));
    assert(!world_native_gait(1, false, origin, (float[]){10,22,7}));
    assert(world_audio_gain(origin, origin) == 1);
    assert(world_audio_gain(origin, (float[]){10,6,7}) == 1);
    assert(world_audio_gain(origin, (float[]){10,11,7}) == .5f);
    assert(world_audio_gain(origin, (float[]){10,38,7}) == 0);
    float prev = 1;
    for (int d = 2; d <= 32; ++d) {
        float gain = world_audio_gain(origin, (float[]){10,5,7+d});
        assert(gain >= 0 && gain < prev);
        prev = gain;
    }
    assert(world_audible(origin, (float[]){42,5,7}, 32));
    assert(!world_audible(origin, (float[]){42,6,7}, 32));
    WorldPartner local = {.species=453, .scale=1, .at={4,0,3,0}};
    PartnerSize size = {50,140};
    PartnerContact owner, visitor;
    assert(partner_contact(&owner, &local, size));
    assert(partner_contact(&visitor, &local, size));
    for (int i = 0; i < 2; ++i) {
        float at[3] = {3.2f,0,3}, step[3] = {5,0,0};
        partner_slide(i ? &owner : &visitor, at, step, 0.02f);
        assert(fabsf(step[0]-1) < 0.001f);
    }
    local.scale = 0.1f;
    assert(!partner_contact(&owner, &local, size));
    local.scale = 1; local.species = 0;
    assert(!partner_contact(&owner, &local, size));
    PartnerContact trainer = trainer_contact((float[]){0,0,0});
    for (int side = -1; side <= 1; side += 2) {
        float at[3] = {side*0.85f,0,0}, step[3] = {-side*10,1,0};
        partner_slide(&trainer, at, step, 0.1f);
        assert(fabsf(at[0]+0.1f*step[0]-side*(trainer.radius+TRAINER_RADIUS)) < 0.0001f);
        assert(step[1] == 1);
    }
    PartnerContact rhyhorn = {.radius=0.96f, .height=1.44f};
    float pos[3] = {-1.3f, 0, 0}, v[3] = {5, 1, 0};
    partner_slide(&rhyhorn, pos, v, 0.02f);
    assert(fabsf(v[0]-3) < 0.001f && v[1] == 1);
    pos[0] = -1.23f;
    v[2] = 2;
    partner_slide(&rhyhorn, pos, v, 0.02f);
    assert(fabsf(v[0]) < 0.001f && v[2] == 2);
    v[0] = -5;
    partner_slide(&rhyhorn, pos, v, 0.02f);
    assert(v[0] == -5);
    pos[1] = 2;
    v[0] = 5;
    partner_slide(&rhyhorn, pos, v, 0.02f);
    assert(v[0] == 5);
}

static void test_partners(void) {
    // A sparse party member should not pause a fast idle or reverse
    // its own playback when its sample interval suddenly increases.
    int64_t fast = 1000, slow = 1000;
    for (int t = 1016; t <= 1600; t += 16) {
        fast = rig_draw_time(t, t-16, fast, 40);
        int64_t next = rig_draw_time(t, t-16, slow, t < 1300 ? 200 : 65);
        assert(fast == t && next >= slow + 12 && next <= slow + 20);
        slow = next;
    }
    PartnerPose pose;
    uint8_t arm[] = {0, 1, 0, 0, 0, 127};
    assert(partner_pose_decode(&pose, arm, sizeof arm));
    RigState a = {.count=1, .q={{0, 0, 0, 1}}};
    RigState bpose = {.count=1, .q={{0, 0, -0.70710678f, -0.70710678f}}, .xyz={{0.1f}}};
    RigActivity motion = {0};
    rig_sample(&bpose, &a, &motion);
    assert(bpose.animated[0] == (RIG_ROTATION | RIG_POSITION));
    a.animated[0] = bpose.animated[0];
    uint8_t packet[40];
    RigCursor cursor = {0};
    assert(!rig_encode(packet, 19, 0, &a, &cursor, false, false));
    assert(rig_encode(packet, 20, 0, &a, &cursor, false, false) == 20);
    assert(rig_encode(packet+20, 20, 2, &bpose, &cursor, false, false) == 20);
    WorldPartner field[WORLD_PARTNERS] = {{.species=501}, {0}, {.species=403}};
    RigState rigs[WORLD_PARTNERS] = {0}, mix;
    assert(rig_decode(rigs, field, packet, sizeof packet, true));
    rig_blend(&mix, rigs, rigs+2, 0.5f);
    assert(fabsf(mix.q[0][2] - 0.35355f) < 0.0001f);
    assert(fabsf(mix.xyz[0][0] - 0.05f) < 0.0001f);
    memset(rigs, 0, sizeof rigs);
    assert(!rig_decode(rigs, field, packet, sizeof packet-1, true));
    memset(rigs, 0, sizeof rigs);
    packet[20] = 0; // duplicate slot
    assert(!rig_decode(rigs, field, packet, sizeof packet, true));
    memset(rigs, 0, sizeof rigs);
    packet[4] = 1; // out-of-range bone
    assert(!rig_decode(rigs, field, packet, 20, true));
    packet[4] = 0;
    memset(rigs, 0, sizeof rigs);
    memset(packet+5, 0, 8);
    assert(!rig_decode(rigs, field, packet, 20, true)); // zero quaternion
    uint8_t legacy[12] = {0, 1, 1, 0, 0,0, 0,0, 0,0, 255,127};
    memset(rigs, 0, sizeof rigs);
    assert(rig_decode(rigs, field, legacy, sizeof legacy, false));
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

static void test_compact(void) {
    // All largest-component choices, signs and close ties. Compare the
    // shorter arc so rotations q and -q remain equivalent.
    uint32_t seed = 45;
    double worst = 0;
    for (int sample = 0; sample < 50000; ++sample) {
        double d[4], norm = 0;
        for (int j = 0; j < 4; ++j) {
            seed = seed * 1664525u + 1013904223u;
            d[j] = sample ? (int32_t)seed : 1;
            norm += d[j]*d[j];
        }
        int16_t q[4], restored[4];
        for (int j = 0; j < 4; ++j) q[j] = (int16_t)lround(d[j]*32767 / sqrt(norm));
        uint8_t wire[5];
        world_pack_rotation(wire, (const uint8_t *)q);
        assert(world_unpack_rotation((uint8_t *)restored, wire));
        double dot = 0, a = 0, b = 0;
        for (int j = 0; j < 4; ++j) {
            dot += q[j]*restored[j];
            a += q[j]*q[j];
            b += restored[j]*restored[j];
        }
        double angle = 2 * acos(fmin(1, fabs(dot)/sqrt(a*b))) * 57.295779513;
        if (angle > worst) worst = angle;
    }
    printf("Rotation round-trip: maximum %.4f degrees over 50000 samples\n", worst);
    assert(worst < 0.060);
    uint8_t b[1144] = {'P','2'}, wire[1144], out[1144];
    b[37] = 1;
    int16_t one = 32767;
    for (int i = 0; i < BODY_JOINTS; ++i) memcpy(b+38+8*i+6, &one, 2);
    b[WORLD_POSE_BYTES-2] = 15;
    memcpy(b+WORLD_POSE_BYTES, "H2", 2);
    int n = WORLD_POSE_BYTES + WORLD_HAND_BYTES;
    memcpy(out, b, n);
    assert(world_defer_pose(out, n, b, n, 32));
    assert(!world_defer_pose(out, n, b, n, 45));
    b[38] = 240;
    assert(!world_defer_pose(out, n, b, n, 16));
    b[38] = 0;
    b[20] = 1;
    assert(!world_defer_pose(out, n, b, n, 16));
    b[n-2] = 155;
    assert(!world_defer_pose(b, n, b, n, 16));
    memcpy(b+n, "S1", 2);
    b[n+6] = NMIRROR;
    n += WORLD_STATE_BYTES;
    assert(!world_defer_pose(b, n, b, n, 16));
    int m = world_transcode_pose(wire, sizeof wire, b, n, true);
    assert(m == n - 222);
    assert(world_transcode_pose(out, sizeof out, wire, m, false) == n);
    assert(!memcmp(b, out, n) && world_pose_state(out, n) == WORLD_STATE_BYTES);
    assert(!world_transcode_pose(out, n-1, wire, m, false));
    assert(!world_transcode_pose(out, sizeof out, wire, WORLD_POSE3_BYTES-1, false));
    memset(wire+38, 0xff, 5);
    assert(!world_transcode_pose(out, sizeof out, wire, m, false));

    memset(b, 0, sizeof b);
    memcpy(b, "B3", 2);
    n = WORLD_PARTY3_BYTES;
    assert(world_transcode_party(wire, sizeof wire, b, n, true) == 11);
    assert(world_transcode_party(out, sizeof out, wire, 11, false) == n && !memcmp(b, out, n));
    b[10+5*sizeof(WorldPartner)] = 55;
    b[WORLD_PARTNER_BYTES+5*sizeof(PartnerSize)] = 88;
    b[n] = 5;
    b[n+1] = 255;
    b[n+2] = b[n+3] = 1;
    b[n+4] = b[n+13] = 255;
    memcpy(b+n+11, &one, 2);
    b[n+17] = 42;
    n += 20;
    m = world_transcode_party(wire, sizeof wire, b, n, true);
    assert(m == 11 + 36 + 17);
    assert(world_transcode_party(out, sizeof out, wire, m, false) == n && !memcmp(b, out, n));
    assert(!world_transcode_party(out, n-1, wire, m, false));
    assert(!world_transcode_party(out, sizeof out, wire, m-1, false));
    wire[10] |= 128;
    assert(!world_transcode_party(out, sizeof out, wire, m, false));
}

static void test_party_playback(void) {
    for (int limit = 6; limit <= 12; limit += 2) {
        PartnerView v = {0};
        for (int i = 0; i < 24; ++i)
            world_offer_partner(&v, limit, i/6, i%6, 24-i, false);
        assert(v.n == limit && v.best[0].peer == 3 && v.best[0].slot == 5);
        for (int j = 0; j < limit; ++j) assert(v.best[j].rank == j+1);
        world_offer_partner(&v, limit, 4, 0, limit+.5f, true);
        assert(v.best[limit-1].peer == 4);
    }

    WorldPartner prev = {.species=453,.scale=1}, empty = {0};
    int64_t missing = 0;
    assert(world_hold_partner(&prev,&empty,1000,&missing));
    assert(world_hold_partner(&prev,&empty,1099,&missing));
    assert(!world_hold_partner(&prev,&prev,1100,&missing) && !missing);
    assert(world_hold_partner(&prev,&empty,1200,&missing));
    assert(!world_hold_partner(&prev,&empty,1320,&missing));
    prev.scale = .1f;
    assert(!world_hold_partner(&prev,&empty,1333,&missing) && !missing);

    PartyTiming timing = {0};
    for (int i = 0; i < 12; ++i) party_note_arrival(&timing, 33, 4);
    assert(timing.delay == 95);
    party_note_arrival(&timing, 99, 4);
    assert(timing.delay == 95);
    party_note_arrival(&timing, 33, 75);
    assert(timing.delay == 144);
    for (int i = 0; i < 12; ++i) party_note_arrival(&timing, 200, 4);
    assert(timing.delay == 324);
    party_note_arrival(&timing, 200, 999);
    assert(timing.delay == 400);
    for (int i = 0; i < 12; ++i) party_note_arrival(&timing, 33, 0);
    assert(timing.delay == 95);

    // Irregular arrival, one lost packet and a pause. No backward steps
    // or extrapolation past the latest party timestamp.
    int64_t t = 0;
    for (int ms = 1100; ms < 2100; ms += 16) {
        int64_t latest = ms/40*40;
        if (latest == 1200) latest -= 40;
        if (latest >= 1480 && latest < 1640) latest = 1440;
        int64_t next = party_draw_time(ms-95, latest, t, 16);
        assert(next >= t && next <= latest && (!t || next-t <= 18));
        if (ms < 1500) assert(next == ms-95);
        t = next;
    }

    // A single large rig can exceed the old expansion buffer while still
    // fitting the existing wire MTU. Check the high-index channels too.
    uint8_t staging[2000] = {'B','3'}, wire[1144], expanded[2000];
    WorldPartner mons[WORLD_PARTNERS] = {{.species=453,.scale=1}};
    memcpy(staging+10, mons, sizeof mons);
    RigState r = {.count=256}, poses[WORLD_PARTNERS] = {0};
    for (int j = 0; j < 256; ++j) {
        r.animated[j] = RIG_ROTATION;
        r.q[j][3] = 1;
    }
    RigCursor cursor = {0};
    for (int i = 0; i < 2; ++i) {
        int n = WORLD_PARTY3_BYTES;
        n += rig_encode(staging+n, sizeof wire-47, 0, &r, &cursor, true, true);
        assert(n > (int)sizeof wire);
        int bytes = world_transcode_party(wire, sizeof wire, staging, n, true);
        assert(bytes > 1100 && bytes <= (int)sizeof wire);
        assert(world_transcode_party(expanded, sizeof expanded, wire, bytes, false) == n);
        assert(!memcmp(staging, expanded, n));
        memset(poses, 0, sizeof poses);
        assert(rig_decode(poses, mons, expanded+WORLD_PARTY3_BYTES, n-WORLD_PARTY3_BYTES, true));
    }
    assert(poses[0].animated[255] & RIG_ROTATION);
}

int main(void) {
    test_wild();
    test_party_playback();
    test_rides();
    test_compact();
    test_pose();
    test_partner_root();
    test_held_turn();
    test_partner_contact();
    test_partners();
    assert(world_fade(0) == 0 && world_fade(WORLD_FADE_MS / 2) == 0.5f);
    for (int i = 0; i <= WORLD_FADE_MS; i++) assert(world_fade(i+1) >= world_fade(i));
    assert(world_fade(WORLD_FADE_MS + 50) == 1);
    test_wrap_and_turn();
    test_jitter();
    test_delayed_link();
    test_round_trip();
    float origin[3] = {0};
    float village[] = {511.08f, 60.43f, 455.75f};
    assert(!world_pose_near_body(village, origin));
    assert(!world_pose_near_body(village, (float[]){511.08f, 57.43f, 455.75f}));
    assert(world_pose_near_body(village, (float[]){511.09f, 60.43f, 455.76f}));
    assert(world_pose_near_body(origin, origin));
    assert(world_update_interval(origin, (float[]){0,0,28}) == 16);
    assert(world_update_interval(origin, (float[]){50,0,0}) == 80);
    assert(world_update_interval(origin, (float[]){0,0,78}) == 200);
    test_outfit();
    test_remote_flight();
    test_throw_and_held();
    puts("PLA world playback tests passed");
}
