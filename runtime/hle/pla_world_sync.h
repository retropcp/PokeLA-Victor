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
#define WORLD_HAND_BYTES 4

// S1 can follow H2 in the same P2 datagram. Its timestamp must match
// the pose, so a lost or late packet can't fire an unrelated action.
static int world_pose_state(const uint8_t *b, int n) {
    int start = (n > WORLD_POSE_BYTES ? WORLD_POSE_BYTES : 37) + WORLD_HAND_BYTES;
    if (n < start + 13 || n > start + WORLD_STATE_BYTES) return 0;
    const uint8_t *s = b + start;
    if (s[-4] != 'H' || s[-3] != '2' || s[0] != 'S' || s[1] != '1' ||
        memcmp(s+2, b+4, 4) || 7 + 6*s[6] != n-start) return 0;
    return n-start;
}

// Optional P2 suffix on near-field samples. Zero means an empty hand.
// A delayed standalone H1 must never override this ordered state.
static bool world_pose_hand(uint16_t *item, const uint8_t *b, int n) {
    if (n != WORLD_POSE_BYTES + WORLD_HAND_BYTES && n != 37 + WORLD_HAND_BYTES) return false;
    const uint8_t *p = b + n - WORLD_HAND_BYTES;
    if (p[0] != 'H' || p[1] != '2') return false;
    memcpy(item, p + 2, 2);
    return *item <= WORLD_THROW_MAX_ITEM;
}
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

// Convert an evaluated wrist from trainer space to the current P2
// transform. Translation is applied once, only to the final row.
static void world_hand_matrix(float hand[16], const float at[4], const float scale[3]) {
    float sn = sinf(at[3]), cs = cosf(at[3]);
    for (int i = 0; i < 16; i += 4) {
        float x = hand[i] * scale[0], z = hand[i+2] * scale[2];
        hand[i] = x*cs + z*sn;
        hand[i+1] *= scale[1];
        hand[i+2] = z*cs - x*sn;
        hand[i+3] = 0;
    }
    for (int i = 0; i < 3; ++i) hand[12+i] += at[i];
    hand[15] = 1;
}

// P4 carries the saddle, rider and mount as one timed sample. A regular
// P2/P3 sample clears it, including when a ring-buffer slot is reused.
enum { RIDE_TYPES = 5, RIDE_JOINTS = 96, RIDE_ROOTS = 4 };
typedef struct {
    uint8_t type, count;
    int16_t offset[3], roots[RIDE_ROOTS][3];
    int16_t q[2 + RIDE_JOINTS][4]; // rider, mount, then local joint rotations
} RidePose;

static bool ride_pack_q(int16_t out[4], const float q[4]) {
    float norm = 0;
    for (int j = 0; j < 4; ++j) norm += q[j]*q[j];
    if (!(norm > .9f && norm < 1.1f)) return false;
    float k = 32767 / sqrtf(norm);
    for (int j = 0; j < 4; ++j) out[j] = (int16_t)lroundf(q[j]*k);
    return true;
}

// The trainer's saddle socket can tip by 90 degrees. Choose the largest
// quaternion component to avoid a singularity at half turns and verticals.
static bool ride_orientation(int16_t out[4], const float m[16]) {
    float a[3][3];
    for (int i = 0; i < 3; ++i) {
        const float *v = m + 4*i;
        float len = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
        if (!(len > .001f && len < 10)) return false;
        for (int j = 0; j < 3; ++j) a[i][j] = v[j]/len;
    }
    float q[4], trace = a[0][0] + a[1][1] + a[2][2];
    if (trace > 0) {
        float s = 2*sqrtf(trace+1);
        q[3] = s/4;
        for (int i = 0; i < 3; ++i) {
            int j = (i+1)%3, k = (i+2)%3;
            q[i] = (a[j][k]-a[k][j])/s;
        }
    } else {
        int i = a[1][1] > a[0][0];
        if (a[2][2] > a[i][i]) i = 2;
        int j = (i+1)%3, k = (i+2)%3;
        float s = 2*sqrtf(1+a[i][i]-a[j][j]-a[k][k]);
        q[i] = s/4;
        q[j] = (a[i][j]+a[j][i])/s;
        q[k] = (a[i][k]+a[k][i])/s;
        q[3] = (a[j][k]-a[k][j])/s;
    }
    return ride_pack_q(out, q);
}

typedef struct {
    int64_t ms;
    RidePose ride;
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
    int ride_a, ride_b;
    float ride_blend;
} Playback;

static void ride_rotation(float q[4], const Playback *p, int index) {
    const int16_t *a = p->snap[p->ride_a].ride.q[index], *b = p->snap[p->ride_b].ride.q[index];
    float dot = 0, norm = 0, t = p->ride_blend;
    for (int j = 0; j < 4; ++j) dot += (float)a[j]*b[j];
    for (int j = 0; j < 4; ++j) {
        q[j] = (1-t)*a[j] + (dot < 0 ? -t : t)*b[j];
        norm += q[j]*q[j];
    }
    float inv = 1/sqrtf(norm);
    for (int j = 0; j < 4; ++j) q[j] *= inv;
}

static bool world_pose_near_body(const float body[3], const float pose[3]) {
    float dx = body[0]-pose[0], dy = body[1]-pose[1], dz = body[2]-pose[2];
    return dx*dx + dy*dy + dz*dz <= 4.f;
}

static unsigned world_update_interval(const float a[3], const float b[3]) {
    float x = a[0]-b[0], y = a[1]-b[1], z = a[2]-b[2];
    float d2 = x*x + y*y + z*z;
    if (d2 <= 28*28) return 16;
    return d2 <= 60*60 ? 80 : 200;
}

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

// A visitor's party ball and the nine throwable PLA capture balls
// must never enter the spectator's native capture/inventory path.
static inline bool world_visual_ball(uint16_t item, bool partner) {
    return partner || (item >= 1710 && item <= 1713) || (item >= 1746 && item <= 1750);
}

#define WORLD_BALL_SAMPLE 24
typedef struct {
    uint16_t item;
    int64_t start, previous, at;
    float last[3], pos[3];
} BallTrack;

static inline bool world_ball_sample(BallTrack *s, const uint8_t *b, int n, uint32_t area, int64_t now) {
    if (!s->item || n != WORLD_BALL_SAMPLE || memcmp(b,"T2",2) || memcmp(b+2,&area,4) ||
        memcmp(b+6,&s->item,2)) return false;
    uint32_t stamp;
    memcpy(&stamp,b+8,4);
    int64_t at = now + (int32_t)(stamp-(uint32_t)now);
    if (at <= s->at || at > now+500 || at > s->start+2500) return false;
    float pos[3], dist=0;
    memcpy(pos,b+12,12);
    for (int i=0; i<3; ++i) {
        float d = pos[i]-s->pos[i];
        dist += d*d;
    }
    if (!(dist < 35*35)) return false;
    s->previous=s->at;
    s->at=at;
    memcpy(s->last,s->pos,12);
    memcpy(s->pos,pos,12);
    return true;
}

static inline bool world_ball_position(const BallTrack *s, int64_t t, float pos[3]) {
    if (s->at <= s->previous || t > s->at+240) return false;
    float f = fmaxf(0, fminf(1.25f,(float)(t-s->previous)/(s->at-s->previous)));
    for (int i=0; i<3; ++i) pos[i] = s->last[i]+(s->pos[i]-s->last[i])*f;
    return true;
}

// Launch uses translation at +00 and world velocity at +20. Predict
// only until the first native partner or empty-ball sample arrives.
static inline bool world_ball_predict(float out[3], const uint8_t *traj, int64_t age) {
    float start[3], velocity[3], gravity;
    memcpy(start, traj, 12);
    memcpy(velocity, traj+0x20, 12);
    memcpy(&gravity, traj+0x34, 4);
    if (age < 0 || age > 950 || !(fabsf(gravity) < 200)) return false;
    float t = age*.001f;
    for (int i = 0; i < 3; ++i) {
        if (!(fabsf(start[i]) < 10000 && fabsf(velocity[i]) < 200)) return false;
        out[i] = start[i] + velocity[i]*t;
    }
    out[1] += .5f*gravity*t*t;
    return true;
}

// An airborne edge is already present in S1. Consume even inaudible
// edges once so a late bind or return to range cannot replay a landing.
static inline const char *world_ride_air(unsigned ride, int32_t state, bool *airborne) {
    bool was = *airborne;
    *airborne = state != 0;
    if (ride != 1) return NULL;
    if (state == 1 && !was) return "PLAY_PM_RIDE_RUNNING_THROUGH_JUMP";
    if (!state && was) return "PLAY_PM_RIDE_RUNNING_THROUGH_LAND_SW";
    return NULL;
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

typedef struct {
    uint16_t radius, height; // centimetres
} PartnerSize;
#define WORLD_PARTY3_BYTES (WORLD_PARTNER_BYTES + WORLD_PARTNERS * sizeof(PartnerSize))

typedef struct {
    float at[3], radius, height;
} PartnerContact;

#define TRAINER_RADIUS 0.28f
// Distances are world metres. A parked controller is always close to the
// listener, so measure the displayed source, including altitude, instead.
static bool world_audible(const float local[3], const float source[3], float radius) {
    float d2 = 0;
    for (int j = 0; j < 3; ++j) {
        float d = local[j]-source[j];
        d2 += d*d;
    }
    return d2 <= radius*radius;
}

// Linear Wwise output gain. Full volume inside arm's reach, half at
// six metres and silent at 32 m. Use the same curve for every peer bus.
static float world_audio_gain(const float listener[3], const float source[3]) {
    float x = listener[0]-source[0], y = listener[1]-source[1], z = listener[2]-source[2];
    float d = sqrtf(x*x + y*y + z*z);
    if (!(d < 32)) return 0;
    if (d <= 1) return 1;
    return (32-d) / (31 + 4.2f*(d-1));
}

typedef struct {
    float last[3], surface;
    uint64_t sampled, moved;
    bool swimming, airborne;
} WaterRide;

enum { WAKE_ON = 1, WAKE_OFF = 2, WATER_JUMP = 4 };

static int water_motion(WaterRide *s, const float at[3], uint64_t ms) {
    bool before = s->swimming;
    int changes = 0;
    float dx = at[0]-s->last[0], dz = at[2]-s->last[2];
    float d2 = dx*dx+dz*dz;
    // A shader stall during a leap must not promote the apex to a new
    // waterline. Keep the takeoff surface until landing or a real cut.
    uint64_t gap = ms-s->sampled;
    bool cut = s->airborne ? (gap > 1500 || d2 > 144 || fabsf(at[1]-s->last[1]) > 8)
                           : (gap > 400 || d2 > 16 || fabsf(at[1]-s->last[1]) > 5);
    if (!s->sampled || cut) {
        *s = (WaterRide){.surface = at[1]};
    } else {
        if (d2 > .000025f) s->moved = ms;
        if (!s->airborne && at[1] > s->surface+.12f) {
            changes |= WATER_JUMP;
            s->airborne = true;
        } else if (at[1] < s->surface+.06f) {
            s->airborne = false;
            if (at[1] < s->surface) s->surface = at[1];
        }
        s->swimming = !s->airborne && s->moved && ms-s->moved < 200;
    }
    memcpy(s->last, at, sizeof s->last);
    s->sampled = ms;
    return changes | (s->swimming == before ? 0 : s->swimming ? WAKE_ON : WAKE_OFF);
}

// Playback can blend the rider toward the next seat before its mount
// type becomes current. Cover that interval without firing audio early.
static bool world_ride_pending(const Playback *p) {
    for (int i = p->ride_a+1; i < p->n_snap; ++i) {
        if (p->snap[i].ms-p->draw_t > 80) break;
        if (p->snap[i].ride.type != p->snap[p->ride_a].ride.type) return true;
    }
    return false;
}

static float world_rider_glow(unsigned elapsed, bool loading) {
    // Keep the silhouette solid through the entire 210 ms seat change.
    // A failed load must eventually release the material override.
    unsigned hold = loading ? 3000 : 260;
    if (elapsed <= hold) return 1;
    float t = fminf(1, (elapsed-hold)/300.0f);
    return 1-t*t*(3-2*t);
}

static float world_mount_rise(float origin, float target, int64_t age) {
    if (age < 0 || age >= 210 || fabsf(target-origin) > 3.5f) return target;
    float t = (float)age/210;
    return origin + (target-origin)*t*t*(3-2*t);
}

// Only repeat a trigger within its original short send window.
static bool world_action_live(char type, uint64_t fired, uint64_t now) {
    return type != 'T' || (fired && now >= fired && now-fired < 150);
}

static float world_native_gait(float gait, bool mounted, const float local[3], const float source[3]) {
    return mounted || !world_audible(local, source, 16) ? 0 : gait;
}

static PartnerContact trainer_contact(const float at[3]) {
    return (PartnerContact){.at={at[0],at[1],at[2]}, .radius=0.42f, .height=1.45f};
}

static bool partner_contact(PartnerContact *out, const WorldPartner *mon, PartnerSize size) {
    if (!mon->species || mon->scale < 0.9f || !size.radius || !size.height) return false;
    memcpy(out->at, mon->at, sizeof out->at);
    out->radius = size.radius * 0.01f;
    out->height = size.height * 0.01f;
    return true;
}

// Limit the incoming part of a player step at the first point of
// contact. The native movement solver still handles terrain and walls.
static void partner_slide(const PartnerContact *m, const float p[3], float v[3], float dt) {
    if (!(dt > 0 && dt <= 0.2f) || p[1] >= m->at[1] + m->height ||
        p[1] + 1.45f <= m->at[1]) return;
    float x = p[0] - m->at[0], z = p[2] - m->at[2], radius = TRAINER_RADIUS + m->radius;
    float dx = v[0]*dt, dz = v[2]*dt;
    float a = dx*dx + dz*dz, b = x*dx + z*dz, c = x*x + z*z - radius*radius;
    float disc = b*b - a*c;
    if (!(a > 1e-12f && b < 0 && disc > 0)) return;
    float t = c > 0 ? c / (sqrtf(disc) - b) : 0;
    if (t >= 1) return;
    x += dx*t;
    z += dz*t;
    float remove = (1-t) * (v[0]*x + v[2]*z) / fmaxf(1e-8f, x*x + z*z);
    v[0] -= remove*x;
    v[2] -= remove*z;
}

// On release the field root rides the ball at one tenth scale with
// identity rotation. At impact it turns to face the trainer, then grows.
// Only use this test on a new slot, since recall also shrinks the root.
static bool world_partner_flying(const WorldPartner *p) {
    return p->species && fabsf(p->scale - 0.1f) < 0.001f && fabsf(p->at[3]) < 0.0001f;
}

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
#define LEGACY_JOINTS 108
#define PARTNER_JOINTS 256
typedef struct {
    uint8_t slot, count;
    int8_t q[LEGACY_JOINTS][4];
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

// B2 carries sparse absolute samples for animated channels only. The
// receiver's native animation still runs on the rest of the rig. Retain
// motion across brief holds, then retire initialization-only differences.
enum { RIG_ROTATION = 1, RIG_POSITION = 2 };
typedef struct {
    uint16_t count;
    uint8_t animated[PARTNER_JOINTS];
    float q[PARTNER_JOINTS][4], xyz[PARTNER_JOINTS][3];
} RigState;

// Reject an unrepresentable channel locally, without dropping the whole
// snapshot (or preventing the model from ever appearing). Zero quaternion
// and NaN translation are local-only markers, never encoded.
static void rig_capture(RigState *pose, const float (*locals)[12], int count) {
    pose->count = count;
    for (int i = 0; i < count; ++i) {
        const float *q = locals[i] + 4, *xyz = locals[i] + 8;
        float norm = 0;
        for (int j = 0; j < 4; ++j) norm += q[j]*q[j];
        if (norm > 0.9f && norm < 1.1f) {
            float inv = 1.f / sqrtf(norm);
            for (int j = 0; j < 4; ++j) pose->q[i][j] = inv*q[j];
        } else memset(pose->q[i], 0, sizeof pose->q[i]);
        if (fabsf(xyz[0]) < 7.999f && fabsf(xyz[1]) < 7.999f && fabsf(xyz[2]) < 7.999f)
            memcpy(pose->xyz[i], xyz, sizeof pose->xyz[i]);
        else pose->xyz[i][0] = NAN;
    }
}

typedef struct {
    uint8_t rotation[PARTNER_JOINTS], position[PARTNER_JOINTS];
} RigActivity;

static void rig_sample(RigState *r, const RigState *last, RigActivity *activity) {
    // Even a motionless root can differ from the detached model's
    // terrain correction. Include the root chain on the first sample
    // and throughout held poses (pelvis is joint 3 on Croagunk).
    for (int i = 0; i < r->count && i < 4; ++i)
        r->animated[i] |= RIG_POSITION | RIG_ROTATION;
    if (last->count != r->count) {
        memset(activity, 0, sizeof *activity);
        return;
    }
    for (int i = 0; i < r->count; ++i) {
        float dot = 0, dq = 0, dx = 0;
        for (int j = 0; j < 4; ++j) dot += r->q[i][j] * last->q[i][j];
        for (int j = 0; j < 4; ++j)
            dq += fabsf(r->q[i][j] - (dot < 0 ? -1 : 1) * last->q[i][j]);
        for (int j = 0; j < 3; ++j) dx += fabsf(r->xyz[i][j] - last->xyz[i][j]);
        if (dq > 0.00002f) activity->rotation[i] = 24;
        if (dx > 0.00001f || !isfinite(dx)) activity->position[i] = 24;
        if (activity->rotation[i]) {
            --activity->rotation[i];
            r->animated[i] |= RIG_ROTATION;
        }
        if (activity->position[i]) {
            --activity->position[i];
            r->animated[i] |= RIG_POSITION;
        }
    }
}

// B3 uses a full byte for each joint index. Rotations precede
// translations. The first four joints are present in every sample.
// Refresh static channels too, so a late joiner can see a held pose.
typedef struct { unsigned moving, refresh; } RigCursor;

static int rig_encode(uint8_t *b, int cap, unsigned slot, const RigState *r,
                      RigCursor *cursor, bool allow_partial, bool compact) {
    // Budget in wire bytes. Compact staging must allow 9/6 times cap
    // because rotations are still full width until the final transcode.
    int rotation = compact ? 6 : 9, pair = rotation + 7;
    if (cap < 4 || !r->count || r->count > PARTNER_JOINTS || slot >= WORLD_PARTNERS) return 0;
    uint8_t mask[PARTNER_JOINTS] = {0};
    int left = cap - 4;
    int roots = r->count < 4 ? r->count : 4;
    if (left < roots * pair) return 0;
    left -= roots * pair;
    memset(mask, RIG_ROTATION | RIG_POSITION, roots);
    RigCursor next = *cursor;
    unsigned count = r->count - roots;
    if (count) {
        // A bounded refresh also advances on rigs with continuous motion.
        for (int j = 0; j < 2 && left >= pair; ++j) {
            unsigned i = roots + next.refresh++ % count;
            if (mask[i]) break;
            mask[i] = RIG_ROTATION | RIG_POSITION;
            left -= pair;
        }
        for (unsigned j = 0; j < count; ++j) {
            unsigned i = roots + next.moving % count;
            int flags = r->animated[i] & ~mask[i];
            int cost = (flags & RIG_POSITION ? 7 : 0) + (flags & RIG_ROTATION ? rotation : 0);
            if (cost > left) {
                if (!allow_partial) return 0;
                break; // resume here next time, including high-index feet
            }
            mask[i] |= flags;
            left -= cost;
            ++next.moving;
        }
    }
    *cursor = next;
    b[0] = slot;
    b[1] = r->count - 1;
    b[2] = b[3] = 0;
    int n = 4;
    for (int pos = 0; pos <= 1; ++pos) {
        for (int i = 0; i < r->count; ++i) {
            if (!(mask[i] & (pos ? RIG_POSITION : RIG_ROTATION))) continue;
            const float *v = pos ? r->xyz[i] : r->q[i];
            if (pos ? !isfinite(v[0]) : !(v[0] || v[1] || v[2] || v[3])) continue;
            ++b[2+pos];
            b[n++] = i;
            for (int j = 0; j < (pos ? 3 : 4); ++j) {
                int16_t x = (int16_t)lroundf(v[j] * (pos ? 4096.f : 32767.f));
                memcpy(b+n, &x, 2);
                n += 2;
            }
        }
    }
    return n;
}

static bool rig_decode(RigState out[WORLD_PARTNERS], const WorldPartner *mon,
                       const uint8_t *b, int n, bool wide) {
    if (n <= 0) return false;
    int header = wide ? 4 : 3;
    while (n > 0) {
        if (n < header || b[0] >= WORLD_PARTNERS || !mon[b[0]].species || out[b[0]].count ||
            (!wide && (!b[1] || b[1] > LEGACY_JOINTS))) return false;
        RigState *r = &out[b[0]];
        r->count = b[1] + (wide ? 1 : 0);
        int positions = wide ? b[3] : 0;
        int channels = b[2] + positions;
        n -= header;
        b += header;
        while (channels--) {
            if (n < 7) return false;
            unsigned i = wide ? *b : *b & 127;
            bool pos = wide ? channels < positions : (*b & 128) != 0;
            int flag = pos ? RIG_POSITION : RIG_ROTATION;
            if (i >= r->count || (r->animated[i] & flag) || (!pos && n < 9)) return false;
            r->animated[i] |= flag;
            ++b;
            --n;
            float *v = pos ? r->xyz[i] : r->q[i];
            float norm = 0;
            for (int j = 0; j < (pos ? 3 : 4); ++j) {
                int16_t x;
                memcpy(&x, b, 2);
                v[j] = x / (pos ? 4096.f : 32767.f);
                norm += v[j]*v[j];
                b += 2;
                n -= 2;
            }
            if (!pos && fabsf(norm-1) > 0.001f) return false;
        }
    }
    return true;
}

// Slots are reset on recall and identity changes. Never fall back to
// the receiver's idle or ground IK between updates of a held joint.
static void rig_continue(RigState *sample, const RigState *last) {
    if (last->count != sample->count) return;
    for (int i = 0; i < sample->count; ++i) {
        int keep = last->animated[i] & ~sample->animated[i];
        if (keep & RIG_POSITION) memcpy(sample->xyz[i], last->xyz[i], sizeof sample->xyz[i]);
        if (keep & RIG_ROTATION) memcpy(sample->q[i], last->q[i], sizeof sample->q[i]);
        sample->animated[i] |= keep;
    }
}

// Keep a small sorted selection across trainers. Give a visible model
// a one-metre margin so near ties do not churn the native model jobs.
#define WORLD_VIEW_MAX 12
typedef struct {
    int n;
    struct { float rank; int peer, slot; } best[WORLD_VIEW_MAX];
} PartnerView;

static void world_offer_partner(PartnerView *view, int limit, int peer, int slot, float distance, bool drawn) {
    if (limit < 1 || limit > WORLD_VIEW_MAX) return;
    float rank = distance - (drawn ? 1.f : 0.f);
    int j = view->n;
    while (j && view->best[j-1].rank > rank) --j;
    if (j >= limit) return;
    if (view->n < limit) ++view->n;
    for (int l = view->n-1; l > j; --l) view->best[l] = view->best[l-1];
    view->best[j].rank = rank;
    view->best[j].peer = peer;
    view->best[j].slot = slot;
}

// A field model can briefly have no usable transform mid-turn. Hold the
// previous fully grown slot through a short omission, never through shrink.
static bool world_hold_partner(const WorldPartner *prev, const WorldPartner *next,
                               int64_t at, int64_t *missing) {
    if (next->species || !prev->species || prev->scale < .99f) {
        *missing = 0;
        return false;
    }
    if (!*missing) *missing = at;
    return at - *missing < 120;
}

// Measure party arrival separately from idle trainer pacing. One lost
// packet should not turn a nearby stream into a distant one, so use
// the median of three send intervals and a short arrival-jitter window.
typedef struct {
    int gap[3], late[12], delay;
    unsigned index;
} PartyTiming;

static void party_note_arrival(PartyTiming *timing, int64_t gap, int64_t late) {
    unsigned i = timing->index++;
    timing->gap[i%3] = gap > 0 && gap <= 300 ? (int)gap : 0;
    timing->late[i%12] = late < 0 ? 0 : late > 300 ? 300 : (int)late;
    int a = timing->gap[0], b = timing->gap[1], c = timing->gap[2];
    int median = a + b + c - (int)fminf(a,fminf(b,c)) - (int)fmaxf(a,fmaxf(b,c));
    int jitter = 0;
    for (int j = 0; j < 12; ++j)
        if (timing->late[j] > jitter) jitter = timing->late[j];
    int delay = median + median/2 + 20 + jitter;
    timing->delay = delay < 95 ? 95 : delay > 400 ? 400 : delay;
}

// Advance the party on the sender timeline even if idle trainer packets
// pause. Leave room for one future sample and slew changes in buffer depth.
static int64_t party_draw_time(int64_t target, int64_t latest, int64_t last, int64_t dt) {
    if (target > latest) target = latest;
    if (!last || dt >= 500 || target - last > 500) return target;
    if (dt <= 0 || latest <= last) return last;
    int64_t slack = (dt + 7)/8;
    if (target > last + dt + slack) target = last + dt + slack;
    if (target < last + dt - slack) target = last + dt - slack;
    return target > latest ? latest : target;
}

// Each rig has its own sample cadence. A late sample for one member
// must not stall the rest of the party or jump their clocks forward.
static int64_t rig_draw_time(int64_t t, int64_t last, int64_t previous, int64_t gap) {
    int64_t target = t;
    if (gap > 65 && gap < 350) target -= gap - 65;
    if (!last || !previous || t < last || t-last >= 650) return target;
    int64_t dt = t-last, slack = dt/4;
    int64_t next = previous + dt;
    if (target < next-slack) return next-slack;
    if (target > next+slack) return next+slack;
    return target;
}

// Keep sub-byte motion at render time, including on legacy B1 packets.
static void rig_blend(RigState *out, const RigState *a, const RigState *b, float t) {
    *out = *a;
    if (a->count != b->count || t <= 0) return;
    if (t >= 1) { *out = *b; return; }
    for (int i = 0; i < a->count; ++i) {
        int both = a->animated[i] & b->animated[i];
        if (both & RIG_POSITION)
            for (int j = 0; j < 3; ++j)
                out->xyz[i][j] += t * (b->xyz[i][j] - a->xyz[i][j]);
        if (!(both & RIG_ROTATION)) continue;
        float dot = 0;
        for (int j = 0; j < 4; ++j) dot += a->q[i][j] * b->q[i][j];
        float weight = dot < 0 ? -t : t;
        for (int j = 0; j < 4; ++j)
            out->q[i][j] = (1-t) * a->q[i][j] + weight * b->q[i][j];
    }
}

static bool world_partners_decode(WorldPartner out[WORLD_PARTNERS], uint32_t *stamp,
                                  const uint8_t *b, int n, uint32_t area) {
    if (!b || n != (int)WORLD_PARTNER_BYTES || b[0] != 'B' || b[1] < '1' || b[1] > '3' || !area) return false;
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
    s->ride.type = s->ride.count = 0;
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
    p->ride_a = i;
    p->ride_b = b != a && a->ride.type == b->ride.type && a->ride.count == b->ride.count ? i+1 : i;
    p->ride_blend = k;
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
    // A ride switch changes the trainer's reference frame. Interpolating
    // a foot-space pose on the previous saddle would tip the body sideways.
    if (b->has_pose && b != pose && b->ride.type == pose->ride.type) {
        float t_pose = t <= pose->ms ? 0 : (float)(t - pose->ms) / (float)(b->ms - pose->ms);
        pose_blend(&p->body, &pose->pose, &b->pose, t_pose);
    } else {
        pose_blend(&p->body, &pose->pose, &pose->pose, 0);
    }
}
