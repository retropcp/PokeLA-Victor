// Stateless world packet codecs. Expand before playback so the jitter
// buffer and native action/rig paths are shared with P2 and B3.
#pragma once
#include "pla_world_sync.h"

// Smallest-three quaternion. Flip q as a whole so the largest component
// is positive, then store its index and three signed components in 40 bits.
// Other components have magnitude <= 32767/sqrt(2). Steps 6,6,12 retain
// exact zero and fit in 13,13,12 bits, respectively.
static void world_pack_rotation(uint8_t out[5], const uint8_t in[8]) {
    int16_t q[4];
    memcpy(q, in, sizeof q);
    int largest = 0;
    for (int i = 1; i < 4; ++i)
        if (abs(q[i]) > abs(q[largest])) largest = i;
    uint64_t bits = largest;
    for (int j = 0; j < 3; ++j) {
        int x = q[(largest + j + 1) % 4];
        if (q[largest] < 0) x = -x;
        int step = j == 2 ? 12 : 6;
        int bias = j == 2 ? 2048 : 4096;
        int v = (x + (x < 0 ? -step/2 : step/2)) / step;
        bits |= (uint64_t)(v + bias) << (2 + 13*j);
    }
    for (int j = 0; j < 5; ++j) out[j] = (uint8_t)(bits >> (8*j));
}

static bool world_unpack_rotation(uint8_t out[8], const uint8_t in[5]) {
    uint64_t bits = 0;
    for (int j = 0; j < 5; ++j) bits |= (uint64_t)in[j] << (8*j);
    int largest = bits & 3;
    int16_t q[4];
    int remaining = 32767 * 32767;
    for (int j = 0; j < 3; ++j) {
        int bias = j == 2 ? 2048 : 4096;
        int v = (int)((bits >> (2 + 13*j)) & (2*bias - 1)) - bias;
        int x = v * (j == 2 ? 12 : 6);
        remaining -= x*x;
        q[(largest + j + 1) % 4] = (int16_t)x;
    }
    // A unit quaternion has at least one component of magnitude 0.5.
    if (remaining < 16360 * 16360) return false;
    q[largest] = (int16_t)lroundf(sqrtf((float)remaining));
    memcpy(out, q, sizeof q);
    return true;
}

#define WORLD_POSE3_BYTES (WORLD_POSE_BYTES - 3 * BODY_JOINTS)

// Compare against the last *sent* sample so tiny changes cannot accumulate.
// A turn, step, aim, hand transition or S1 record always bypasses idle pacing.
static bool world_defer_pose(const uint8_t *prev, int prev_n, const uint8_t *b, int n, uint64_t elapsed) {
    if (n != WORLD_POSE_BYTES + WORLD_HAND_BYTES || prev_n != n || elapsed >= 45 ||
        b[n-2] || b[n-1] || prev[n-2] || prev[n-1] ||
        memcmp(prev+8, b+8, 16) || memcmp(prev+28, b+28, 10)) return false;
    PackedPose a, c;
    memcpy(&a, prev+38, sizeof a);
    memcpy(&c, b+38, sizeof c);
    for (int j = 0; j < 3; ++j) if (abs(a.hip[j]-c.hip[j]) > 20) return false;
    for (int i = 0; i < BODY_JOINTS; ++i) {
        int sum = 0;
        for (int j = 0; j < 4; ++j) {
            int d = abs(a.q[i][j]-c.q[i][j]);
            if (d > 220) return false;
            sum += d*d;
        }
        if (sum > 220*220) return false; // about 0.77 degrees
    }
    return true;
}

// Change only the rotation block. Hip, ordered hand and state suffixes
// retain their exact bytes and sender timestamp. Physics-only P2 stays P2.
static int world_transcode_pose(uint8_t *out, int cap, const uint8_t *in, int n, bool pack) {
    int base = pack ? WORLD_POSE_BYTES : WORLD_POSE3_BYTES;
    int size = pack ? WORLD_POSE3_BYTES : WORLD_POSE_BYTES;
    if (n < base || n > base + WORLD_HAND_BYTES + WORLD_STATE_BYTES ||
        size + (n-base) > cap || in[37] != 1) return 0;
    memcpy(out, in, 38);
    out[1] = pack ? '3' : '2';
    for (int i = 0; i < BODY_JOINTS; ++i) {
        if (pack) world_pack_rotation(out+38+5*i, in+38+8*i);
        else if (!world_unpack_rotation(out+38+8*i, in+38+5*i)) return 0;
    }
    memcpy(out+size-6, in+base-6, n-base+6);
    return size + (n-base);
}

// P4 is P3 with a bounded ride suffix. Put its size discriminator at
// the end so the optional H2/S1 data can stay byte-for-byte unchanged.
#define RIDE_FIXED (2 + 6 + 6 * RIDE_ROOTS + 2 * 5)
static int world_append_ride(uint8_t *buf, int cap, int n, const RidePose *ride) {
    if (n < WORLD_POSE3_BYTES || !ride->type || ride->type > RIDE_TYPES ||
        ride->count < RIDE_ROOTS || ride->count > RIDE_JOINTS ||
        cap - n < RIDE_FIXED + 5 * ride->count) return 0;
    buf[1] = '4';
    memcpy(buf+n, ride->offset, 6);
    n += 6;
    memcpy(buf+n, ride->roots, sizeof ride->roots);
    n += sizeof ride->roots;
    for (int j = 0; j < 2 + ride->count; ++j, n += 5)
        world_pack_rotation(buf+n, (const uint8_t *)ride->q[j]);
    buf[n++] = ride->type;
    buf[n++] = ride->count;
    return n;
}

static int world_read_ride(RidePose *ride, const uint8_t *buf, int n) {
    if (n < WORLD_POSE3_BYTES + RIDE_FIXED) return 0;
    int count = buf[n-1], type = buf[n-2];
    int base = n - RIDE_FIXED - 5 * count;
    if (!type || type > RIDE_TYPES || count < RIDE_ROOTS || count > RIDE_JOINTS ||
        base < WORLD_POSE3_BYTES || base > WORLD_POSE3_BYTES + WORLD_HAND_BYTES + WORLD_STATE_BYTES) return 0;
    memcpy(ride->offset, buf+base, 6);
    memcpy(ride->roots, buf+base+6, sizeof ride->roots);
    const uint8_t *q = buf+base+6+sizeof ride->roots;
    for (int j = 0; j < 2 + count; ++j, q += 5)
        if (!world_unpack_rotation((uint8_t *)ride->q[j], q)) return 0;
    ride->type = type;
    ride->count = count;
    return base;
}

// B4 has a six-bit presence mask followed by complete occupied slots,
// each with its collision size. Empty slots still explicitly mean recall.
// C2 peers can budget joints at packed cost and expand into larger scratch storage.
static int world_transcode_party(uint8_t *out, int cap, const uint8_t *in, int n, bool pack) {
    const int base = WORLD_PARTY3_BYTES;
    if (n < (pack ? base : 11) || cap < (pack ? 11 : base)) return 0;
    memcpy(out, in, 10);
    out[1] = pack ? '4' : '3';
    uint8_t mask = pack ? 0 : in[10];
    if (mask >> WORLD_PARTNERS) return 0;
    if (!pack) memset(out+10, 0, base-10);
    int src = pack ? base : 11, dst = pack ? 11 : base;
    for (int i = 0; i < WORLD_PARTNERS; ++i) {
        int mon = 10 + i * sizeof(WorldPartner);
        int size = WORLD_PARTNER_BYTES + i * sizeof(PartnerSize);
        const int bytes = sizeof(WorldPartner) + sizeof(PartnerSize);
        if (pack) {
            if (!(in[mon] | in[mon+1])) continue;
            if (cap-dst < bytes) return 0;
            mask |= 1u << i;
            memcpy(out+dst, in+mon, sizeof(WorldPartner));
            memcpy(out+dst+sizeof(WorldPartner), in+size, sizeof(PartnerSize));
            dst += bytes;
        } else if (mask & (1u << i)) {
            if (n-src < bytes || !(in[src] | in[src+1])) return 0;
            memcpy(out+mon, in+src, sizeof(WorldPartner));
            memcpy(out+size, in+src+sizeof(WorldPartner), sizeof(PartnerSize));
            src += bytes;
        }
    }
    if (pack) out[10] = mask;
    while (src < n) {
        if (n-src < 4 || cap-dst < 4) return 0;
        int rotations = in[src+2], positions = in[src+3];
        if (n-src < 4 + rotations*(pack ? 9 : 6) + positions*7 ||
            cap-dst < 4 + rotations*(pack ? 6 : 9) + positions*7) return 0;
        memcpy(out+dst, in+src, 4);
        src += 4;
        dst += 4;
        for (int i = 0; i < rotations; ++i) {
            out[dst++] = in[src++];
            if (pack) world_pack_rotation(out+dst, in+src);
            else if (!world_unpack_rotation(out+dst, in+src)) return 0;
            src += pack ? 8 : 5;
            dst += pack ? 5 : 8;
        }
        memcpy(out+dst, in+src, positions*7);
        src += positions*7;
        dst += positions*7;
    }
    return dst;
}
