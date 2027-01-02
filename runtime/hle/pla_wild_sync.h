// Per-view wild field snapshots. Uses the PLA world wire's little-endian
// scalar convention. No actor addresses or local indices cross the wire.
#pragma once
#include "pla_world_sync.h"

#define WILD_MAX 24
#define FIELD_ROOTS 128
#define WILD_BOOT_RANGE 110
#define WILD_BOOT_REFRESH 3000
#define WILD_BOOT_TTL 6500
#define WILD_VIEW_BYTES 58
#define WILD_HEADER 15
#define WILD_MOTION 22
#define WILD_FULL (WILD_MOTION + 20)
#define WILD_MAX_BYTES (WILD_HEADER + WILD_FULL * WILD_MAX)
#define WILD_STEP 300

// The placement slot survives model recreation. PLA consumes the seed
// while creating the native individual. Only the host assigns generations.
typedef struct {
    uint32_t id;
    WorldPartner mon;
    uint64_t slot, seed;
    uint8_t level;
    uint8_t move;   // native move parameter in 1/32 units
    uint8_t action; // six-bit event sequence, two-bit stop/turn code
} WildEntry;
enum { WILD_STOP = 1, WILD_LEFT, WILD_RIGHT };

static inline uint8_t wild_next_action(uint8_t last, unsigned code) {
    return (uint8_t)(((last + 4) & 0xfc) | code);
}

typedef struct { int count; WildEntry entries[WILD_MAX]; } WildSet;
typedef struct {
    uint32_t area, stamp;
    float rows[12]; // clip X, Y, W
    uint64_t received;
} WildView;
typedef struct {
    WildSet last;
    uint64_t sent, refreshed;
    // Host generation IDs, independent of the current camera membership.
    struct { uint32_t id; uint64_t at; } announced[FIELD_ROOTS];
    uint32_t area;
} WildSender;
typedef struct {
    WildSet current, start;
    uint32_t stamp;
    uint64_t received;
} WildReceiver;

static inline bool wild_newer(uint32_t stamp, uint32_t last, uint64_t elapsed) {
    return elapsed > 2000 || (int32_t)(stamp - last) > 0;
}

static inline void wild_view_write(uint8_t *b, uint32_t area, uint32_t ms, const float vp[16]) {
    memcpy(b, "V2", 2);
    memcpy(b+2, &area, 4);
    memcpy(b+6, &ms, 4);
    memcpy(b+10, vp, 32);
    memcpy(b+42, vp+12, 16);
}

static inline bool wild_view_read(WildView *v, const uint8_t *b, int n, uint32_t area, uint64_t ms) {
    if (!area || n != WILD_VIEW_BYTES || memcmp(b, "V2", 2) || memcmp(b+2, &area, 4)) return false;
    WildView next = {.area = area, .received = ms};
    memcpy(&next.stamp, b+6, 4);
    if (v->received && v->area == area && !wild_newer(next.stamp, v->stamp, ms-v->received)) return false;
    memcpy(next.rows, b+10, 48);
    for (int i = 0; i < 12; i += 4) {
        const float *r = next.rows+i;
        float len = r[0]*r[0] + r[1]*r[1] + r[2]*r[2];
        if (!(fabsf(r[3]) < 200000 && len > .001f && len < 400)) return false;
        if (i == 8 && !(len > .99f && len < 1.01f)) return false;
    }
    *v = next;
    return true;
}

static inline float wild_distance(const float *a, const float *b) {
    float x = a[0]-b[0], y = a[1]-b[1], z = a[2]-b[2];
    return x*x + y*y + z*z;
}

// Test the same world-to-clip rows as the trainer tag pass. Account for
// the lock-on reticle tracking the centre of the body above its origin.
static inline bool wild_under_reticle(const float vp[16], const float at[3]) {
    float clip[4];
    for (int j=0; j<4; ++j) {
        const float *r=vp+4*j;
        clip[j]=r[0]*at[0]+r[1]*(at[1]+.65f)+r[2]*at[2]+r[3];
    }
    float z=clip[3];
    return z>.05f && z<45 && fabsf(clip[0])<.42f+.045f*z && fabsf(clip[1])<1.15f+.065f*z;
}

static inline WildSet wild_select(const WildView *v, const float *player, const WildEntry *pool, int count) {
    WildSet out = {0};
    float ranks[WILD_MAX];
    for (int i = 0; i < count; ++i) {
        const float *p = pool[i].mon.at;
        float d = wild_distance(p, player);
        if (!(d <= 60*60)) continue;
        float clip[3];
        for (int j = 0; j < 3; ++j) {
            const float *r = v->rows + 4*j;
            clip[j] = r[0]*p[0] + r[1]*(p[1]+.6f) + r[2]*p[2] + r[3];
        }
        // Include a small edge margin for bodies straddling the frustum.
        if (clip[2] <= .05f || fabsf(clip[0]) > clip[2]+1 || fabsf(clip[1]) > clip[2]+1) continue;
        int j = out.count;
        while (j && d < ranks[j-1]) --j;
        if (j == WILD_MAX) continue;
        if (out.count < WILD_MAX) ++out.count;
        for (int k = out.count-1; k > j; --k) {
            ranks[k] = ranks[k-1];
            out.entries[k] = out.entries[k-1];
        }
        ranks[j] = d;
        out.entries[j] = pool[i];
    }
    return out;
}

static inline const WildEntry *wild_slot(const WildSet *set, uint64_t slot) {
    for (int i = 0; i < set->count; ++i)
        if (set->entries[i].slot == slot) return &set->entries[i];
    return NULL;
}

static inline bool wild_spawn_valid(const WildEntry *e) {
    return e->slot && e->level && e->level <= 100 && world_partner_valid(&e->mon);
}

// Every packet has the entire membership list. Motion is absolute, so
// missing an update cannot corrupt later coordinates. New or changed
// identities and periodic refreshes carry the full appearance instead.
static inline int wild_encode(uint8_t *b, WildSender *tx, const WildSet *set, uint32_t area, uint64_t ms) {
    if (tx->sent && tx->area == area && ms-tx->sent < WILD_STEP) return 0;
    bool full = !tx->sent || tx->area != area || ms-tx->refreshed >= 1800;
    bool changed = tx->last.count != set->count;
    uint32_t mask = 0, stamp = (uint32_t)ms;
    int n = WILD_HEADER;
    for (int i = 0; i < set->count; ++i) {
        const WildEntry *e = &set->entries[i];
        const WildEntry *prev = wild_slot(&tx->last, e->slot);
        memcpy(b+n, &e->id, 4);
        n += 4;
        if (full || !prev || prev->id != e->id || prev->seed != e->seed || prev->level != e->level ||
            prev->mon.species != e->mon.species || prev->mon.form != e->mon.form) {
            mask |= 1u << i;
            memcpy(b+n, &e->slot, 8);
            memcpy(b+n+8, &e->seed, 8);
            memcpy(b+n+16, &e->mon.species, 2);
            b[n+18] = e->mon.form;
            b[n+19] = e->level;
            n += 20;
        } else if (prev->move != e->move || prev->action != e->action ||
                   wild_distance(prev->mon.at, e->mon.at) > .0004f ||
                   fabsf(prev->mon.at[3]-e->mon.at[3]) > .02f) changed = true;
        memcpy(b+n, e->mon.at, 16);
        b[n+16] = e->move;
        b[n+17] = e->action;
        n += 18;
    }
    if (!mask && !full && !changed && ms-tx->sent < 900) return 0;
    memcpy(b, "W2", 2);
    memcpy(b+2, &area, 4);
    memcpy(b+6, &stamp, 4);
    b[10] = (uint8_t)set->count;
    memcpy(b+11, &mask, 4);
    tx->area = area;
    tx->last = *set;
    tx->sent = ms;
    if (full) tx->refreshed = ms;
    return n;
}

static inline WorldPartner wild_sample(const WildReceiver *rx, int i, uint64_t ms) {
    WorldPartner p = rx->current.entries[i].mon;
    const WorldPartner *a = &rx->start.entries[i].mon;
    float t = fminf(1, (float)(ms-rx->received)/WILD_STEP);
    for (int j = 0; j < 3; ++j) p.at[j] = a->at[j] + (p.at[j]-a->at[j])*t;
    p.at[3] = a->at[3] + remainderf(p.at[3]-a->at[3], 6.2831853f)*t;
    return p;
}

static inline bool wild_decode_packet(WildReceiver *rx, const uint8_t *b, int n, uint32_t area, uint64_t ms, bool seeds) {
    if (!area || n < WILD_HEADER || memcmp(b, seeds ? "W3" : "W2", 2) || memcmp(b+2, &area, 4)) return false;
    uint32_t stamp, mask;
    memcpy(&stamp, b+6, 4);
    memcpy(&mask, b+11, 4);
    int count = b[10], pos = WILD_HEADER;
    if (count > WILD_MAX || (mask >> count) ||
        (rx->received && !wild_newer(stamp, rx->stamp, ms-rx->received))) return false;
    if (seeds && (!count || mask != (1u << count)-1)) return false;
    WildReceiver next = {.received = ms, .stamp = stamp};
    uint32_t ids[WILD_MAX];
    for (int i = 0; i < count; ++i) {
        bool full = (mask & (1u << i)) != 0;
        if (n-pos < (full ? WILD_FULL : WILD_MOTION)) return false;
        memcpy(&ids[i], b+pos, 4);
        pos += 4;
        if (!ids[i]) return false;
        for (int k = 0; k < i; ++k) if (ids[k] == ids[i]) return false;
        int old = 0;
        while (old < rx->current.count && rx->current.entries[old].id != ids[i]) ++old;
        bool known = old < rx->current.count;
        WildEntry e = {.id = ids[i]};
        if (full) {
            memcpy(&e.slot, b+pos, 8);
            memcpy(&e.seed, b+pos+8, 8);
            memcpy(&e.mon.species, b+pos+16, 2);
            e.mon.form = b[pos+18];
            e.level = b[pos+19];
            e.mon.scale = 1;
            pos += 20;
        } else if (!known) {
            pos += WILD_MOTION-4;
            continue; // lost spawn, wait for the next full refresh
        } else e = rx->current.entries[old];
        memcpy(e.mon.at, b+pos, 16);
        e.move = b[pos+16];
        e.action = b[pos+17];
        pos += 18;
        if (!wild_spawn_valid(&e) || wild_slot(&next.current, e.slot)) return false;
        int slot = next.current.count++;
        next.start.entries[slot] = next.current.entries[slot] = e;
        if (known && rx->current.entries[old].slot == e.slot && ms-rx->received <= 1200 &&
            !memcmp(&rx->current.entries[old].mon, &e.mon, 12) &&
            wild_distance(rx->current.entries[old].mon.at, e.mon.at) < 64)
            next.start.entries[slot].mon = wild_sample(rx, old, ms);
    }
    if (pos != n) return false;
    *rx = next;
    return true;
}

static inline bool wild_decode(WildReceiver *rx, const uint8_t *b, int n, uint32_t area, uint64_t ms) {
    return wild_decode_packet(rx, b, n, area, ms, false);
}

// PLA schedules roaming jobs in order, including slots behind the camera.
// A camera exit only ends motion updates. Keep recent placement records so
// the scheduler can start the next native job without waiting for a turn.
typedef struct {
    WildEntry entries[FIELD_ROOTS];
    uint64_t seen[FIELD_ROOTS];
    uint32_t stamps[FIELD_ROOTS];
} WildCatalog;

static inline void wild_remember(WildCatalog *cache, const WildSet *set, uint32_t stamp, uint64_t ms) {
    for (int i = 0; i < set->count; ++i) {
        const WildEntry *e = &set->entries[i];
        int j = 0;
        for (int k = 0; k < FIELD_ROOTS; ++k) {
            if (cache->entries[k].slot == e->slot) { j = k; break; }
            if (cache->seen[k] < cache->seen[j]) j = k;
        }
        if (cache->entries[j].slot == e->slot && (int32_t)(stamp-cache->stamps[j]) < 0) continue;
        cache->entries[j] = *e;
        cache->stamps[j] = stamp;
        cache->seen[j] = ms;
    }
}

static inline const WildEntry *wild_placement(const WildCatalog *cache, uint64_t slot, uint64_t ms) {
    for (int i = 0; i < FIELD_ROOTS; ++i)
        if (cache->entries[i].slot == slot && cache->seen[i]+WILD_BOOT_TTL >= ms)
            return &cache->entries[i];
    return NULL;
}

// The guest knows which native placement job is loading. Only the host
// assigns its generation and individual seed. A lost request is retried.
#define WILD_REQUEST_BYTES 34
typedef struct { WildEntry hint; uint64_t seen, next; } WildWait;
typedef struct { WildWait pending[32]; } WildQueue;

static inline void wild_request(WildQueue *q, const WildEntry *hint, bool ready, uint64_t ms) {
    WildWait *w = q->pending;
    for (unsigned i = 0; i < sizeof q->pending / sizeof q->pending[0]; ++i) {
        WildWait *p = &q->pending[i];
        if (p->hint.slot == hint->slot) { w = p; break; }
        if (p->seen < w->seen) w = p;
    }
    if (ready) {
        if (w->hint.slot == hint->slot) *w = (WildWait){0};
        return;
    }
    if (w->hint.slot != hint->slot) *w = (WildWait){.hint=*hint};
    w->seen = ms;
}

static inline int wild_request_next(WildQueue *q, uint8_t *b, uint32_t area, uint64_t ms) {
    for (unsigned i = 0; i < sizeof q->pending / sizeof q->pending[0]; ++i) {
        WildWait *w = &q->pending[i];
        const WildEntry *e = &w->hint;
        if (!e->slot || ms < w->next || ms > w->seen+1500) continue;
        memcpy(b, "V4", 2);
        memcpy(b+2, &area, 4);
        memcpy(b+6, &e->slot, 8);
        memcpy(b+14, &e->mon.species, 2);
        b[16] = e->mon.form;
        b[17] = e->level;
        memcpy(b+18, e->mon.at, 16);
        w->next = ms+250;
        return WILD_REQUEST_BYTES;
    }
    return 0;
}

static inline bool wild_request_read(WildEntry *e, const uint8_t *b, int n, uint32_t area, const float eye[3]) {
    if (!area || n != WILD_REQUEST_BYTES || memcmp(b, "V4", 2) || memcmp(b+2, &area, 4)) return false;
    WildEntry candidate = {.mon={.scale=1}};
    memcpy(&candidate.slot, b+6, 8);
    memcpy(&candidate.mon.species, b+14, 2);
    candidate.mon.form = b[16];
    candidate.level = b[17];
    memcpy(candidate.mon.at, b+18, 16);
    if (!wild_spawn_valid(&candidate) || !(wild_distance(candidate.mon.at, eye) <= 160*160)) return false;
    *e = candidate;
    return true;
}

// Session-local table. Slots can be resident without a renderer or
// physics controller on the host. IDs survive unload and re-entry.
#define WILD_REGISTRY 1024
typedef struct {
    WildEntry entry;
    uint64_t touched, native_ms, owner, expires, particle;
    uint32_t report_stamp;
    uint16_t move_id, event;
    uint8_t phase, stage;
    float home[3];
} WildSlot;
typedef struct {
    WildSlot slots[WILD_REGISTRY];
    uint32_t generation;
    uint64_t rng;
} WildRegistry;

static inline WildSlot *wild_lookup(WildRegistry *r, uint64_t slot) {
    if (!slot) return NULL;
    for (int i = 0; i < WILD_REGISTRY; ++i)
        if (r->slots[i].entry.slot == slot) return &r->slots[i];
    return NULL;
}

static inline WildSlot *wild_reserve(WildRegistry *r, WildEntry hint, uint64_t ms, bool native) {
    WildSlot *s = wild_lookup(r, hint.slot);
    if (s) {
        if (!(wild_distance(s->home, hint.mon.at) <= 60*60)) return NULL;
        s->touched = ms;
        return s;
    }
    if (!wild_spawn_valid(&hint)) return NULL;
    s = r->slots;
    for (int i = 1; i < WILD_REGISTRY && s->touched; ++i)
        if (r->slots[i].touched < s->touched) s = &r->slots[i];
    if (s->touched && ms < s->touched+60000) return NULL;
    if (!native) {
        // SplitMix64 is used only for native gameplay generation seeds.
        uint64_t z = (r->rng += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30))*0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27))*0x94d049bb133111ebull;
        hint.seed = z ^ (z >> 31);
    }
    if (!++r->generation) ++r->generation;
    hint.id = r->generation;
    *s = (WildSlot){.entry=hint,.touched=ms,.native_ms=native ? ms : 0};
    memcpy(s->home, hint.mon.at, sizeof s->home);
    return s;
}

// Field observations carry no actor pointers, asset paths or arbitrary
// audio names. The host decides which observation can change a given slot.
enum { WILD_ROAM, WILD_NOTICE, WILD_BATTLE };
enum { WILD_HIT = 100, WILD_DOWN };
#define WILD_EVENT_BYTES 58
typedef struct {
    uint64_t slot, seed, particle;
    float at[4];
    uint32_t stamp;
    uint16_t move_id, event;
    uint8_t phase, stage, gait, action;
} WildEvent;

// Audio posts and particle starts are independent native callbacks. Preserve
// both sequence numbers in the same 16 bits and reserve zero for no cue.
static inline uint8_t wild_next_cue(uint8_t id) {
    return id == 255 ? 1 : id + 1;
}

enum { WILD_SOUND_START = 1, WILD_EFFECT_START = 2 };
static inline unsigned wild_new_cues(uint16_t previous, const WildEvent *e) {
    if (e->phase != WILD_BATTLE) return 0;
    unsigned changed = previous ^ e->event;
    return ((changed & 255) && e->stage ? WILD_SOUND_START : 0) |
           ((changed >> 8) && e->particle ? WILD_EFFECT_START : 0);
}

static inline int wild_event_write(uint8_t *b, const WildEvent *e, uint32_t area, bool host) {
    memcpy(b, host ? "W5" : "V5", 2);
    memcpy(b+2,&area,4);
    memcpy(b+6,&e->stamp,4);
    memcpy(b+10,&e->slot,8);
    memcpy(b+18,&e->seed,8);
    memcpy(b+26,e->at,16);
    memcpy(b+42,&e->move_id,2);
    memcpy(b+44,&e->event,2);
    b[46]=e->phase;
    b[47]=e->stage;
    b[48]=e->gait;
    b[49]=e->action;
    memcpy(b+50,&e->particle,8);
    return WILD_EVENT_BYTES;
}

static inline bool wild_event_read(WildEvent *out, const uint8_t *b, int n, uint32_t area, bool host) {
    if (n != WILD_EVENT_BYTES || !area || memcmp(b, host ? "W5" : "V5", 2) || memcmp(b+2,&area,4))
        return false;
    WildEvent e = {0};
    memcpy(&e.stamp,b+6,4);
    memcpy(&e.slot,b+10,8);
    memcpy(&e.seed,b+18,8);
    memcpy(e.at,b+26,16);
    memcpy(&e.move_id,b+42,2);
    memcpy(&e.event,b+44,2);
    e.phase=b[46];
    e.stage=b[47];
    e.gait=b[48];
    e.action=b[49];
    memcpy(&e.particle,b+50,8);
    if (!e.slot || e.phase > WILD_BATTLE || e.move_id > 850 || e.stage > WILD_DOWN ||
        (e.phase != WILD_BATTLE && (e.move_id || e.stage || e.event || e.particle))) return false;
    for (int i = 0; i < 4; ++i) if (!(fabsf(e.at[i]) <= (i==3 ? 3.142f : 10000))) return false;
    *out = e;
    return true;
}

// An optional bounded B3 slot-zero rig follows only a battle observation.
// The receiving slot and species always come from the registered actor.
#define WILD_POSE_BYTES 384
static inline bool wild_observation_read(WildEvent *e, RigState *pose, const uint8_t *b,
                                         int n, uint32_t area, bool host) {
    if (n < WILD_EVENT_BYTES || n > WILD_EVENT_BYTES+WILD_POSE_BYTES ||
        !wild_event_read(e,b,WILD_EVENT_BYTES,area,host)) return false;
    pose->count=0;
    if (n == WILD_EVENT_BYTES) return true;
    if (e->phase!=WILD_BATTLE) return false;
    WorldPartner slot[WORLD_PARTNERS]={{.species=1}};
    RigState tmp[WORLD_PARTNERS]={0};
    if (!rig_decode(tmp,slot,b+WILD_EVENT_BYTES,n-WILD_EVENT_BYTES,true)) return false;
    *pose=tmp[0];
    return pose->count!=0;
}

// Native host AI takes precedence over roaming observations. A guest
// encounter takes precedence over roaming, including the host's own AI.
// A busy slot cannot be taken over by a second observer or a delayed packet.
static inline bool wild_observe(WildSlot *s, const WildEvent *e, uint64_t from,
                                const float eye[3], uint64_t ms) {
    float limit = e->phase == WILD_ROAM ? 100 : e->phase == WILD_NOTICE ? 24 : 55;
    if (!s || s->entry.slot != e->slot || s->entry.seed != e->seed ||
        !(wild_distance(eye,e->at) <= limit*limit) || !(wild_distance(s->home,e->at) <= 60*60)) return false;
    bool active = ms < s->expires;
    if (active && s->owner == from && !wild_newer(e->stamp,s->report_stamp,0)) return false;
    if (active && s->owner != from && e->phase <= s->phase && (from || s->phase)) return false;
    if (e->phase == WILD_ROAM && from && s->native_ms && ms < s->native_ms+800) return false;
    s->touched = ms;
    s->owner = from;
    s->expires = ms + (e->phase == WILD_BATTLE ? 1200 : 800);
    s->report_stamp = e->stamp;
    s->phase = e->phase;
    s->stage = e->stage;
    s->particle = e->particle;
    s->event = e->event;
    s->move_id = e->move_id;
    s->entry.move = e->gait;
    s->entry.action = e->action;
    memcpy(s->entry.mon.at,e->at,sizeof e->at);
    return true;
}

static inline WildEvent wild_snapshot(const WildSlot *s, uint32_t stamp) {
    WildEvent e = {.slot=s->entry.slot,.seed=s->entry.seed,.stamp=stamp,.phase=s->phase,
        .stage=s->stage,.event=s->event,.particle=s->particle,.move_id=s->move_id,.gait=s->entry.move,.action=s->entry.action};
    memcpy(e.at,s->entry.mon.at,sizeof e.at);
    return e;
}

static inline int wild_reply(uint8_t *b, const WildEntry *entry, uint32_t area, uint64_t ms) {
    WildSender tx = {0};
    WildSet set = {.count=1,.entries={*entry}};
    int n = wild_encode(b, &tx, &set, area, ms);
    b[1] = '3';
    return n;
}

// W3 batches complete records for nearby jobs. W2 still carries the
// frequent motion samples exclusively inside the guest's view.
static inline int wild_bootstrap(uint8_t *b, WildSender *tx, const WildEntry *pool, int count,
                                 const float eye[3], uint32_t area, uint64_t ms) {
    WildSet batch = {0};
    for (int i = 0; i < count && batch.count < WILD_MAX; ++i) {
        const WildEntry *e = &pool[i];
        if (!(wild_distance(e->mon.at, eye) <= WILD_BOOT_RANGE*WILD_BOOT_RANGE)) continue;
        int j = 0;
        for (int k = 0; k < FIELD_ROOTS; ++k) {
            if (tx->announced[k].id == e->id) { j = k; break; }
            if (tx->announced[k].at < tx->announced[j].at) j = k;
        }
        if (tx->announced[j].id == e->id && ms-tx->announced[j].at < WILD_BOOT_REFRESH) continue;
        tx->announced[j].id = e->id;
        tx->announced[j].at = ms;
        batch.entries[batch.count++] = *e;
    }
    if (!batch.count) return 0;
    WildSender fresh = {0};
    int n = wild_encode(b, &fresh, &batch, area, ms);
    b[1] = '3';
    return n;
}
