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
#define WORLD_FADE_MS 450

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
    else if (a->has_pose)
        pose_blend(&p->body, &a->pose, b->has_pose ? &b->pose : &a->pose, k);
}
