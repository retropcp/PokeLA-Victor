// Shared-world playback. No guest addresses or wall-clock calls here so packet traces
// can be replayed in a small standalone test.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NSNAP 48 // 400 ms of interpolation at 16 ms/packet, plus jitter headroom
#define NMIRROR 19
#define WORLD_OUTFIT_BYTES (5 + 12 * 8)
#define WORLD_STATE_BYTES (7 + NMIRROR * 6)
#define WORLD_THROW_TRAJ_BYTES 0x50
#define WORLD_THROW_BYTES (10 + WORLD_THROW_TRAJ_BYTES)
#define WORLD_HELD_BYTES 10
#define WORLD_THROW_MAX_ITEM 0x723
#define WORLD_FADE_MS 450
#define HAND_SLOT 54 // PLA 1.1.1 right-hand throw attachment bone (0.000 m match)

// PLA 1.1.1 skin palette slots are stable across outfits. The skeleton array
// indices are not. Only the body (through the second foot) is shared.
#define BODY_JOINTS 74
#define HIP_SLOT 1
typedef struct {
    int16_t q[BODY_JOINTS][4], hip[3];
} PackedPose;
#define WORLD_POSE_BYTES (38 + BODY_JOINTS * 8 + 6)
_Static_assert(sizeof(PackedPose) == WORLD_POSE_BYTES - 38, "pose layout");
typedef struct {
    bool valid;
    float q[BODY_JOINTS][4], hip[3];
} BodyPose;

static bool pose_pack(PackedPose *out, const float (*locals)[12], const int16_t *slots, int count) {
    bool seen[BODY_JOINTS] = {0};
    int found = 0;
    for (int i = 0; i < count; ++i) {
        int s = slots[i];
        if (s < 0 || s >= BODY_JOINTS || seen[s]) continue;
        seen[s] = true;
        found++;
        const float *q = locals[i] + 4;
        float norm = 0;
        for (int j = 0; j < 4; ++j) norm += q[j]*q[j];
        if (!(norm > 0.9f && norm < 1.1f)) return false;
        float scale = 32767.0f / sqrtf(norm);
        for (int j = 0; j < 4; ++j) out->q[s][j] = (int16_t)lroundf(q[j] * scale);
        if (s == HIP_SLOT) for (int j = 0; j < 3; ++j) {
            float v = locals[i][8+j];
            if (!(fabsf(v) <= 2)) return false;
            out->hip[j] = (int16_t)lroundf(v * 10000);
        }
    }
    return found == BODY_JOINTS;
}

static bool pose_decode(PackedPose *out, const uint8_t *buf, int len) {
    if (len != WORLD_POSE_BYTES || buf[37] != 1) return false;
    memcpy(out, buf + 38, sizeof *out);
    for (int j = 0; j < 3; ++j) if (abs(out->hip[j]) > 20000) return false;
    for (int i = 0; i < BODY_JOINTS; ++i) {
        float norm = 0;
        for (int j = 0; j < 4; ++j) {
            float v = out->q[i][j] / 32767.0f;
            norm += v*v;
        }
        if (fabsf(1 - norm) > 0.001f) return false;
    }
    return true;
}

static void pose_blend(BodyPose *out, const PackedPose *a, const PackedPose *b, float k) {
    for (int j = 0; j < 3; ++j)
        out->hip[j] = (a->hip[j] + k * (b->hip[j] - a->hip[j])) / 10000;
    for (int i = 0; i < BODY_JOINTS; ++i) {
        float dot = 0, norm = 0;
        for (int j = 0; j < 4; ++j) dot += (float)a->q[i][j] * b->q[i][j];
        // q and -q describe the same rotation. Always take the shorter arc.
        float weight = dot < 0 ? -k : k;
        float *q = out->q[i];
        for (int j = 0; j < 4; ++j) {
            q[j] = (1-k)*a->q[i][j] + weight*b->q[i][j];
            norm += q[j]*q[j];
        }
        float inv = 1 / sqrtf(norm);
        for (int j = 0; j < 4; ++j) q[j] *= inv;
    }
    out->valid = true;
}

typedef struct {
    int64_t ms;
    PackedPose pose;
    bool has_pose;
    float p[3], yaw, gait;
} Snap;

typedef struct {
    int n_snap, nlat;
    Snap snap[NSNAP];
    int64_t off_min, draw_t, last_draw_ms;
    int lat[16];
    float tgt[4], tgt_gait;
    bool started;
    BodyPose body;
} Playback;

static float world_fade(uint64_t elapsed_ms) {
    float t = fminf(1, (float)elapsed_ms / WORLD_FADE_MS);
    return t * t * (3 - 2 * t);
}

static bool world_outfit_decode(uint64_t fit[12], const uint8_t *b, int len, uint64_t empty) {
    if (len < 5 || b[2] > 1 || b[4] > 15) return false;
    int pos = 5;
    for (int i = 0; i < 12; i++) {
        fit[i] = empty;
        if (!(b[3 + i / 8] & (1 << (i % 8)))) continue;
        if (pos + 8 > len) return false;
        memcpy(&fit[i], b + pos, 8);
        pos += 8;
    }
    return pos == len;
}

// Mode 2 translates only XYZ. Both the player and its launch share this offset.
static void world_offset_replay(uint8_t *xyz) {
    float pos[3];
    memcpy(pos, xyz, sizeof pos);
    pos[0] -= 3;
    pos[2] += 1.6f;
    memcpy(xyz, pos, sizeof pos);
}

// 'T1': [0..1]='T','1', [2..3]=item u16, [4]=flags, [5]=reserved, [6..9]=area u32,
// [10..89]=native 0x50-byte trajectory (+0x48 is a u32 flag, remaining 19 slots are finite floats).
static bool world_throw_decode(uint8_t traj[WORLD_THROW_TRAJ_BYTES], uint16_t *item,
                               uint32_t *area, const uint8_t *b, int len) {
    if (!b || len != WORLD_THROW_BYTES || b[0] != 'T' || b[1] != '1') return false;
    if (b[4] > 1 || b[5] != 0) return false;
    uint16_t it;
    uint32_t tag;
    memcpy(&it, b + 2, 2);
    memcpy(&tag, b + 6, 4);
    if (it < 1 || it > WORLD_THROW_MAX_ITEM || !tag) return false;
    for (int i = 0; i < 20; i++) {
        if (i == 18) continue;  // +0x48 is a u32 flag word copied to ThrowableObj+0x5a8
        float f;
        memcpy(&f, b + 10 + 4 * i, 4);
        if (!isfinite(f) || fabsf(f) > 1e5f) return false;
    }
    if (item) *item = it;
    if (area) *area = tag;
    if (traj) memcpy(traj, b + 10, WORLD_THROW_TRAJ_BYTES);
    return true;
}

// 'H1': [0..1]='H','1', [2..3]=item u16 (0=none), [4]=visible (0/1), [5]=0, [6..9]=area u32.
static bool world_held_decode(uint16_t *item, bool *visible, uint32_t *area,
                              const uint8_t *b, int len) {
    if (!b || len != WORLD_HELD_BYTES || b[0] != 'H' || b[1] != '1') return false;
    if (b[4] > 1 || b[5] != 0) return false;
    uint16_t it;
    uint32_t tag;
    memcpy(&it, b + 2, 2);
    memcpy(&tag, b + 6, 4);
    if (!tag || it > WORLD_THROW_MAX_ITEM) return false;
    if (it == 0 && b[4] != 0) return false;
    if (item) *item = it;
    if (visible) *visible = b[4] != 0;
    if (area) *area = tag;
    return true;
}

// B1 is a complete field party snapshot. Only model inputs and transforms
// go on the wire. Slot numbers are transient visual IDs, never save indices.
#define WORLD_PARTNERS 6
typedef struct {
    uint16_t species;
    uint8_t form, gender, shiny, variant, alpha, special;
    float height; // native normalized height parameter
    float at[4];  // field position and yaw
    float scale;  // root scale, including emergence and recall
} WorldPartner;
_Static_assert(sizeof(WorldPartner) == 32, "B1 record");
#define WORLD_PARTNER_BYTES (10 + WORLD_PARTNERS * sizeof(WorldPartner))

static bool world_partner_valid(const WorldPartner *p) {
    // Supported PLA 1.1.1 species/form ranges from the field dex.
    // Bits 7..5 are the first form, bits 4..0 are the exclusive upper bound.
    static const uint8_t forms[906] = {
        [25] = 0x01, [26] = 0x01, [35] = 0x01, [36] = 0x01, [37] = 0x02, [38] = 0x02, [41] = 0x01,
        [42] = 0x01, [46] = 0x01, [47] = 0x01, [54] = 0x01, [55] = 0x01, [58] = 0x22, [59] = 0x23,
        [63] = 0x01, [64] = 0x01, [65] = 0x01, [66] = 0x01, [67] = 0x01, [68] = 0x01, [72] = 0x01,
        [73] = 0x01, [74] = 0x01, [75] = 0x01, [76] = 0x01, [77] = 0x01, [78] = 0x01, [81] = 0x01,
        [82] = 0x01, [92] = 0x01, [93] = 0x01, [94] = 0x01, [95] = 0x01, [100] = 0x22, [101] = 0x23,
        [108] = 0x01, [111] = 0x01, [112] = 0x01, [113] = 0x01, [114] = 0x01, [122] = 0x01, [123] = 0x01,
        [125] = 0x01, [126] = 0x01, [129] = 0x01, [130] = 0x01, [133] = 0x01, [134] = 0x01, [135] = 0x01,
        [136] = 0x01, [137] = 0x01, [143] = 0x01, [155] = 0x01, [156] = 0x01, [157] = 0x22, [169] = 0x01,
        [172] = 0x01, [173] = 0x01, [175] = 0x01, [176] = 0x01, [185] = 0x01, [190] = 0x01, [193] = 0x01,
        [196] = 0x01, [197] = 0x01, [198] = 0x01, [200] = 0x01, [201] = 0x1c, [207] = 0x01, [208] = 0x01,
        [211] = 0x22, [212] = 0x01, [214] = 0x01, [215] = 0x02, [216] = 0x01, [217] = 0x01, [220] = 0x01,
        [221] = 0x01, [223] = 0x01, [224] = 0x01, [226] = 0x01, [233] = 0x01, [234] = 0x01, [239] = 0x01,
        [240] = 0x01, [242] = 0x01, [265] = 0x01, [266] = 0x01, [267] = 0x01, [268] = 0x01, [269] = 0x01,
        [280] = 0x01, [281] = 0x01, [282] = 0x01, [299] = 0x01, [315] = 0x01, [339] = 0x01, [340] = 0x01,
        [355] = 0x01, [356] = 0x01, [358] = 0x01, [361] = 0x01, [362] = 0x01, [363] = 0x01, [364] = 0x01,
        [365] = 0x01, [387] = 0x01, [388] = 0x01, [389] = 0x01, [390] = 0x01, [391] = 0x01, [392] = 0x01,
        [393] = 0x01, [394] = 0x01, [395] = 0x01, [396] = 0x01, [397] = 0x01, [398] = 0x01, [399] = 0x01,
        [400] = 0x01, [401] = 0x01, [402] = 0x01, [403] = 0x01, [404] = 0x01, [405] = 0x01, [406] = 0x01,
        [407] = 0x01, [408] = 0x01, [409] = 0x01, [410] = 0x01, [411] = 0x01, [412] = 0x03, [413] = 0x03,
        [414] = 0x03, [415] = 0x01, [416] = 0x01, [417] = 0x01, [418] = 0x01, [419] = 0x01, [420] = 0x01,
        [421] = 0x02, [422] = 0x02, [423] = 0x02, [424] = 0x01, [425] = 0x01, [426] = 0x01, [427] = 0x01,
        [428] = 0x01, [429] = 0x01, [430] = 0x01, [431] = 0x01, [432] = 0x01, [433] = 0x01, [434] = 0x01,
        [435] = 0x01, [436] = 0x01, [437] = 0x01, [438] = 0x01, [439] = 0x01, [440] = 0x01, [441] = 0x01,
        [442] = 0x01, [443] = 0x01, [444] = 0x01, [445] = 0x01, [446] = 0x01, [447] = 0x01, [448] = 0x01,
        [449] = 0x01, [450] = 0x01, [451] = 0x01, [452] = 0x01, [453] = 0x01, [454] = 0x01, [455] = 0x01,
        [456] = 0x01, [457] = 0x01, [458] = 0x01, [459] = 0x01, [460] = 0x01, [461] = 0x01, [462] = 0x01,
        [463] = 0x01, [464] = 0x01, [465] = 0x01, [466] = 0x01, [467] = 0x01, [468] = 0x01, [469] = 0x01,
        [470] = 0x01, [471] = 0x01, [472] = 0x01, [473] = 0x01, [474] = 0x01, [475] = 0x01, [476] = 0x01,
        [477] = 0x01, [478] = 0x01, [479] = 0x06, [480] = 0x01, [481] = 0x01, [482] = 0x01, [483] = 0x02,
        [484] = 0x02, [485] = 0x01, [486] = 0x01, [487] = 0x02, [488] = 0x01, [489] = 0x01, [490] = 0x01,
        [491] = 0x01, [492] = 0x02, [493] = 0x12, [501] = 0x01, [502] = 0x01, [503] = 0x22, [548] = 0x01,
        [549] = 0x23, [550] = 0x43, [570] = 0x22, [571] = 0x22, [627] = 0x01, [628] = 0x22, [641] = 0x02,
        [642] = 0x02, [645] = 0x02, [700] = 0x01, [704] = 0x01, [705] = 0x22, [706] = 0x22, [712] = 0x01,
        [713] = 0x23, [722] = 0x01, [723] = 0x01, [724] = 0x22, [899] = 0x01, [900] = 0x02, [901] = 0x01,
        [902] = 0x02, [903] = 0x01, [904] = 0x01, [905] = 0x02,
    };
    if (p->species >= sizeof forms) return false;
    unsigned range = forms[p->species];
    if (p->form < (range >> 5) || p->form >= (range & 31)) return false;
    if (p->gender > 2 || p->shiny > 1 || p->variant > 1 ||
        p->alpha > 1 || p->special > 1) return false;
    if (!(fabsf(p->height) <= 1 && p->scale > 0 && p->scale <= 8)) return false;
    for (int j = 0; j < 4; ++j)
        if (!(fabsf(p->at[j]) <= (j == 3 ? 3.142f : 10000.f))) return false;
    return true;
}

// One optional rig per snapshot, rotating through the active partners.
// The model provides the bind lengths. Bound the rotation prefix to keep
// even large rigs within one lobby datagram.
#define PARTNER_JOINTS 108
typedef struct {
    uint8_t slot, count;
    int8_t q[PARTNER_JOINTS][4];
} PartnerPose;

static bool partner_pose_decode(PartnerPose *out, const uint8_t *b, int n) {
    if (!b || n < 6 || n > (int)sizeof *out || b[0] >= WORLD_PARTNERS ||
        b[1] == 0 || n != 2 + b[1]*4) return false;
    PartnerPose pose = {0};
    memcpy(&pose, b, n);
    for (int i = 0; i < pose.count; ++i) {
        int norm = 0;
        for (int j = 0; j < 4; ++j) norm += pose.q[i][j]*pose.q[i][j];
        if (norm < 15800 || norm > 16450) return false;
    }
    *out = pose;
    return true;
}

// Interpolate on the sender clock. Opposite signs can encode exactly
// the same rotation. The palette normalizes the result before use.
static void partner_pose_blend(PartnerPose *out, const PartnerPose *a, const PartnerPose *b, float t) {
    *out = *a;
    if (!a->count || a->slot != b->slot || a->count != b->count || t <= 0) return;
    if (t >= 1) { *out = *b; return; }
    for (int i = 0; i < a->count; ++i) {
        int dot = 0;
        for (int j = 0; j < 4; ++j) dot += a->q[i][j] * b->q[i][j];
        float weight = dot < 0 ? -t : t;
        for (int j = 0; j < 4; ++j)
            out->q[i][j] = (int8_t)lroundf((1-t) * a->q[i][j] + weight * b->q[i][j]);
    }
}

static bool world_partners_decode(WorldPartner out[WORLD_PARTNERS], uint32_t *stamp,
                                  const uint8_t *b, int n, uint32_t area) {
    if (!b || n != (int)WORLD_PARTNER_BYTES || b[0] != 'B' || b[1] != '1' || !area) return false;
    uint32_t tag;
    memcpy(&tag, b + 6, 4);
    if (tag != area) return false;
    WorldPartner temp[WORLD_PARTNERS];
    memcpy(temp, b + 10, sizeof temp);
    for (int i = 0; i < WORLD_PARTNERS; ++i)
        if (temp[i].species && !world_partner_valid(&temp[i])) return false;
    memcpy(out, temp, sizeof temp);
    memcpy(stamp, b + 2, 4);
    return true;
}

static int64_t world_time_near(int64_t ref, uint32_t ms) {
    return ref + (int32_t)(ms - (uint32_t)ref);
}

enum { SNAP_OLD, SNAP_OK, SNAP_CUT };
static int playback_push(Playback *p, int64_t now, uint32_t ms, const float v[5]) {
    int64_t stamp = ms;
    int status = SNAP_OK;
    if (p->n_snap) {
        Snap *prev = &p->snap[p->n_snap - 1];
        stamp = world_time_near(prev->ms, ms);
        int64_t dt = stamp - prev->ms;
        if (dt <= 0) return SNAP_OLD;
        float x = v[0] - prev->p[0], y = v[1] - prev->p[1], z = v[2] - prev->p[2];
        float limit = dt > 650 ? 3.0f : 3.0f + 0.04f * fminf(dt, 125);
        if (x*x + y*y + z*z > limit*limit) {
            // A load or a teleport must never be interpolated through the map.
            memset(p, 0, sizeof *p);
            status = SNAP_CUT;
        } else if (dt > 650) {
            // A stalled sender near the last position only needs a fresh
            // clock. Ease from the held transform instead of spawning again.
            Snap held = *prev;
            if (p->started) {
                memcpy(held.p, p->tgt, sizeof held.p);
                held.yaw = p->tgt[3];
                held.gait = p->tgt_gait;
            }
            memset(p, 0, sizeof *p);
            held.ms = stamp - 160;
            p->snap[p->n_snap++] = held;
            p->off_min = now - stamp;
        }
    }
    int64_t off = now - stamp;
    if (!p->n_snap || off < p->off_min) p->off_min = off;
    p->lat[p->nlat++ % 16] = (int)fmin(400, off - p->off_min);
    if (p->n_snap == NSNAP) {
        memmove(p->snap, p->snap + 1, (NSNAP - 1) * sizeof(Snap));
        p->n_snap--;
    }
    Snap *s = &p->snap[p->n_snap++];
    s->ms = stamp;
    s->has_pose = false;
    memcpy(s->p, v, sizeof s->p);
    s->yaw = v[3];
    s->gait = v[4];
    return status;
}

static void playback_draw(Playback *p, int64_t now) {
    if (!p->n_snap) return;
    Snap *first = p->snap, *last = &p->snap[p->n_snap - 1];
    int jitter = 0;
    for (int i = 0; i < p->nlat && i < 16; i++)
        if (p->lat[i] > jitter) jitter = p->lat[i];
    int gap = p->n_snap > 1 ? (int)((last->ms - first->ms) / (p->n_snap - 1)) : 33;
    int delay = (int)fminf(400, fmaxf(70, jitter + gap * 1.5f + 20));
    int64_t t = now - p->off_min - delay;
    if (!p->started && t >= first->ms) p->started = true;
    if (p->started && p->last_draw_ms && p->draw_t >= first->ms) {
        // Slew the playback clock instead of reversing a turn or jumping forward
        // when the slowest packet leaves the jitter window.
        int64_t dt = now - p->last_draw_ms;
        int64_t slack = (dt + 7) / 8;
        int64_t next = p->draw_t + dt;
        if (t < next - slack) t = next - slack;
        if (t > next + slack) t = next + slack;
    }
    p->last_draw_ms = now;
    if (t > last->ms) t = last->ms;
    p->draw_t = t;
    int i = 0;
    while (i + 1 < p->n_snap && p->snap[i + 1].ms <= t) i++;
    const Snap *a = &p->snap[i], *b = a < last ? a + 1 : a;
    float k = a != b && t > a->ms ? (float)(t - a->ms) / (float)(b->ms - a->ms) : 0;
    for (int j = 0; j < 3; j++) p->tgt[j] = a->p[j] + (b->p[j] - a->p[j]) * k;
    p->tgt[3] = a->yaw + remainderf(b->yaw - a->yaw, 6.2831853f) * k;
    p->tgt_gait = a->gait + (b->gait - a->gait) * k;
    p->body.valid = false;
    if (now - p->off_min - last->ms > delay + 100) p->tgt_gait = 0;
    // A culled player can still send physics-only snapshots during aim.
    // Keep the last displayed skeleton (and hand) through short gaps.
    const Snap *pose = a;
    while (pose > first && !pose->has_pose) --pose;
    // A slow present may leave adjacent good samples hundreds of ms
    // apart. Interpolate that pair. Only expire genuinely missing poses.
    if (!pose->has_pose || now - p->off_min - last->ms > delay + 350 ||
        (!b->has_pose && t - pose->ms > 350)) return;
    if (b->has_pose && b != pose) {
        float t_pose = t <= pose->ms ? 0 : (float)(t - pose->ms) / (float)(b->ms - pose->ms);
        pose_blend(&p->body, &pose->pose, &b->pose, t_pose);
    } else {
        pose_blend(&p->body, &pose->pose, &pose->pose, 0);
    }
}
