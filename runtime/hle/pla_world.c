// Shared world (Legends: Arceus 1.1.1): other players shown in the field as people the game
// itself makes (adapted from LZ&A Recomp by MrWifi1143, MIT: runtime/hle/pla_npc.c +
// hle/pla_world.c â€” same mechanisms, our P2P lobby transport instead of their server relay).
//
// Remote avatars use a dressed NPC for the game resources. A model transform hook
// supplies the timestamped player pose independently of NPC pathfinding.
//
// How Arceus tracks the player: its drawn model is posed from a body object (vtable
// 0x7004187048: +0x60 axes matrix, +0x80 its z axis, +0x90 position). The body is the object
// a function at 0x7002fee4e0 is entered with whose +0x90 equals the camera target
// (camera subsystem at the update 0x7002994b70, x0 = camera, target +0x320).
//
// Area: the "areaNN" most of the level's placement entries are named after (FNV-1a 32 of the
// 6-char prefix); players in another area are not shown.
// Outfit: the save's dress-up data (+0x68: 12 u64 item-name hashes, FNV-1a variant below);
// the player's dress-up component is built by 0x7001253354 from caller 0x7001c5a284, and
// MODEL_BUILD 0x7001a2b778 reads gender from comp+0x248 (!=0: the p2/female body).
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../net_lobby.h"
#include "../settings.h"
#include "pla_world_tags.h"
#include "../rt.h"
#include "pla_world_wire.h"
#include "pla_wild_sync.h"
_Static_assert(WILD_MAX_BYTES <= NET_WORLD_MAX, "one datagram per view");

void rt_register_fnhook_at(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));
void rt_call_original(Cpu *c, uint64_t addr);

#define BODY_VTABLE 0x7004187048ull
#define CAM_FN 0x7002994b70ull        // (camera update: x0 = camera; also our per-frame guest-thread tick)
#define BODY_FN 0x7002fee4e0ull       // (entered with candidate body objects in x0)
#define PLACE_NPC 0x7001e6d130ull
#define PLACE_LOAD_LR 0x7001e678a8ull  // (the level load's call to PLACE_NPC)
#define FACTORY_CREATE 0x70008ad7f0ull
#define MODEL_BUILD 0x7001a2b778ull
#define DRESS_MAKE 0x7001253354ull
#define DRESS_MAKE_PLAYER_LR 0x7001c5a284ull
#define SAVE_DRESS_SLOT 0x700101b7c0ull  // (x0 the save's dress-up data, w1 a slot)
#define SAVE_DRESS_SLOT_LR 0x7001c5a268ull

// (Not the kernel-heap window: PLA guest allocations live across 0x72..0x77, far outside
// HEAP_BASE..+HEAP_MAX; the vtable/type checks below are the real filters.)
static bool in_heap(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI; }
static bool guest_ptr(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI; }

// FNV-1a64 with the game's offset basis (placement name hashes / dress-up item hashes).
static uint64_t fnv64(const char *s) {
    uint64_t h = 0xcbf29ce484222645ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

// FlatBuffer table helpers (guest memory; placement entries are FlatBuffers)
static uint32_t fb_field(uint64_t t, int f) {
    int32_t so;
    memcpy(&so, (const void *)(uintptr_t)t, 4);
    uint64_t vt = t - (int64_t)so;
    if (!guest_ptr(vt)) return 0;
    uint16_t vlen = *(const uint16_t *)(uintptr_t)vt;
    if (4 + 2 * f >= vlen) return 0;
    return *(const uint16_t *)(uintptr_t)(vt + 4 + 2 * f);
}
static uint64_t fb_ref(uint64_t t, int f) {
    uint32_t o = fb_field(t, f);
    if (!o) return 0;
    uint64_t p = t + o;
    return p + *(const uint32_t *)(uintptr_t)p;
}
static const char *fb_str(uint64_t t, int f, uint32_t *len) {
    uint64_t p = fb_ref(t, f);
    if (!p || !guest_ptr(p)) return NULL;
    if (len) *len = *(const uint32_t *)(uintptr_t)p;
    return (const char *)(uintptr_t)(p + 4);
}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint64_t g_cam, g_seen_body, g_mgr;
static volatile uint64_t g_level;
static _Atomic float g_player_gait = -1;
static volatile int g_gender = -1;  // (0: p1 body, 1: p2 body; -1 not seen yet)
static volatile uint64_t g_player_comp, g_save_dress;
static __thread int t_load_ent = -1;  // (the entry the load is making on this thread)

#define MAXENT 512
static struct { uint64_t e, chr; char name[48]; int made; } g_ent[MAXENT];
static int g_nent;

#define NOWN 8
#define MAXPEER PLA_WORLD_TAGS
typedef struct {
    int state;  // 0 free, 1 asked for, 2 made (navigator not seen yet), 3 up (orders taken), 4 up, nobody's
    int gender, k;
    float at[3], dest[3];
    uint64_t nav, ctrl, cc, actl, chr, made_frame, up_frame;
    int order, run, run_set, nav_stopped;
    // dressed (made with the player's body + their outfit: create/entity hooks below)
    uint64_t outfit[12], worn[12];
    int has_outfit, dressed, modeled, redress, lod_set, voice_set;
    uint64_t comp, owner, alloc, model;
    bool remote, released, draw_valid, stopped;
    uint64_t fade_tick, fade_elapsed;
    bool anchored, detached;
    float parked[3];
    float opacity;
    char active_type[NMIRROR];
} Own;
static Own g_own[NOWN];
static _Atomic bool g_connected;
#define MAX_BONES 256
typedef struct {
    uint64_t frame, owner;
    float at[4];
    bool valid;
    PackedPose pose;
    int16_t orientation[4];
} LocalSample;
static _Atomic unsigned active_ride;
static struct {
    RidePose pose;
    float at[4];
    uint64_t frame;
} local_ride;
static LocalSample local_sample;
// Render workers can run concurrently with camera and model jobs. Publish a
// complete pose, and use atomics only as a fast filter for unrelated models.
typedef struct {
    _Atomic uint64_t owner, actl, held_owner;
    float draw[4], listener[3], move_front;
    BodyPose body;
    bool mounted;
    unsigned ride_type;
    int64_t mount_at;
    float mount_y;
    float saddle[4];
    float (*matrices)[16];
    float hand_mat[16], hand_scale[3], tag_height;
    bool hand_valid, flying;
    float flight[3];
} RenderBinding;
static RenderBinding g_render[NOWN];
static pthread_mutex_t render_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_me[4];
static void publish_pose(Own *o, const Playback *play) {
    RenderBinding *r = &g_render[o - g_own];
    pthread_mutex_lock(&render_lock);
    if (play) {
        unsigned ride = play->snap[play->ride_a].ride.type;
        if (ride != r->ride_type || r->owner != o->owner) {
            r->mount_at = ride && r->owner == o->owner ? play->draw_t : 0;
            r->mount_y = r->draw[1];
            r->ride_type = ride;
        }
        memcpy(r->draw, play->tgt, sizeof r->draw);
        // Smooth only the rider's vertical handoff. Keep horizontal
        // travel, the saddle itself and the physics target authoritative.
        if (ride && r->mount_at)
            r->draw[1] = world_mount_rise(r->mount_y, play->tgt[1], play->draw_t-r->mount_at);
        memcpy(r->listener, g_me, sizeof r->listener);
        // Physics-only samples must not toggle between the native NPC
        // idle and an established peer rig. Releases clear the binding,
        // so a new occupant can still use the legacy gait-only fallback.
        // The first mount palette can still contain a sideways bind pose.
        // Keep the previous skeleton and its basis paired for the first
        // few frames of the lift. Movement and the gold effect continue.
        bool lifting = ride && r->mount_at && play->draw_t-r->mount_at < 75 &&
                       r->body.valid && r->owner == o->owner;
        if (!lifting) {
            if (play->body.valid || r->owner != o->owner) r->body = play->body;
            r->mounted = ride != 0;
            if (r->mounted) ride_rotation(r->saddle, play, 0);
        }
        if (r->body.valid && !r->matrices) r->matrices = hle_alloc(MAX_BONES * sizeof *r->matrices);
        r->move_front = world_native_gait(play->tgt_gait, ride != 0, g_me, play->tgt);
    }
    if (!play || r->owner != o->owner || !r->body.valid) {
        r->hand_valid = false;
        r->tag_height = 0;
    }
    r->owner = play ? o->owner : 0;
    r->actl = play ? o->actl : 0;
    pthread_mutex_unlock(&render_lock);
    o->draw_valid = play != NULL;
}
static uint8_t *windows[NOWN], *vec[NOWN];
static uint64_t *redress_item;
static float *warp_vec;
static int g_count;
static _Atomic uint64_t g_frame;

// On = PLA, and either research env or an active non-Trade lobby (Stage 3+ spawn also gates on this).
static bool world_enabled(void) {
    if (g_game_is_la) return false;
    const char *e = ENV("LARECOMP_WORLD");
    if (e && atoi(e)) return true;
    int st = net_lobby_state();
    if (st != NET_STATE_HOSTING && st != NET_STATE_JOINED) return false;
    const NetLobbyInfo *li = net_lobby_active_info();
    return li && li->type != 2;  // (Trade lobbies excluded)
}

static pthread_mutex_t contact_lock = PTHREAD_MUTEX_INITIALIZER;
// One local party, plus one trainer and one party per remote player.
#define MAX_CONTACTS (WORLD_PARTNERS + MAXPEER * (1 + WORLD_PARTNERS))
static PartnerContact contacts[MAX_CONTACTS];
static int contact_count;

static void publish_contacts(const PartnerContact *list, int count) {
    pthread_mutex_lock(&contact_lock);
    if (count) memcpy(contacts, list, count * sizeof *list);
    contact_count = count;
    pthread_mutex_unlock(&contact_lock);
}

static int body_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_game_is_la) return 0;
    // Keep the same body through overlaps. Sampling a second camera-target match
    // here fed a remote player's own coordinates back to them at shared spawns.
    uint64_t seen = g_seen_body;
    if (seen && *(const uint64_t *)(uintptr_t)seen == BODY_VTABLE) {
        // Integrator entry, before the game resolves the requested velocity.
        // Only constrain this client's walking body. Keep vertical velocity.
        if (seen == c->x[0] && c->x[30] == 0x7002ff4518ull && in_heap(c->x[1])) {
            float dt = *(const float *)(c->x[1] + 8);
            const float *pos = (const float *)(seen + 0x90);
            float *velocity = (float *)(seen + 0xc0);
            pthread_mutex_lock(&contact_lock);
            for (int i = 0; i < contact_count; ++i) partner_slide(&contacts[i], pos, velocity, dt);
            pthread_mutex_unlock(&contact_lock);
        }
        return 0;
    }
    uint64_t o = c->x[0], cam = g_cam;
    if (!cam || !in_heap(o) || *(const uint64_t *)(uintptr_t)o != BODY_VTABLE) return 0;
    const float *p = (const float *)(uintptr_t)(o + 0x90), *t = (const float *)(uintptr_t)(cam + 0x320);
    if (fabsf(p[0] - t[0]) + fabsf(p[1] - t[1]) + fabsf(p[2] - t[2]) < 1e-3f) {
        if (g_seen_body != o) LOG("[world] player body %llx (pos %.2f %.2f %.2f)\n",
                                  (unsigned long long)o, p[0], p[1], p[2]);
        g_seen_body = o;
    }
    return 0;
}

static void reset_level_bindings(void);
static int place_hook(Cpu *c, uint64_t addr) {
    if (g_game_is_la || c->x[30] != PLACE_LOAD_LR) return 0;
    uint64_t e = c->x[2];
    pthread_mutex_lock(&g_lock);
    if (g_mgr != c->x[0]) {
        g_nent = 0, g_level++;
        g_seen_body = 0;
        g_player_gait = -1;
        reset_level_bindings();
        for (int i = 0; i < NOWN; i++)
            if (g_own[i].state) LOG("[world] mpplayer_%d went with the level\n", g_own[i].k), memset(&g_own[i], 0, sizeof g_own[i]);
        LOG("[world] level NPC manager %llx (level %llu)\n",
            (unsigned long long)c->x[0], (unsigned long long)g_level);
    }
    g_mgr = c->x[0];
    int i = -1;
    if (g_nent < MAXENT && in_heap(e)) {
        uint32_t n = 0;
        const char *s = fb_str(e, 0, &n);
        i = g_nent++;
        g_ent[i].e = e, g_ent[i].made = 0;
        snprintf(g_ent[i].name, sizeof g_ent[i].name, "%.*s", s && n < 48 ? (int)n : 1, s && n < 48 ? s : "?");
        uint32_t o = fb_field(e, 2);
        g_ent[i].chr = o ? *(const uint64_t *)(uintptr_t)(e + o) : 0;
    }
    pthread_mutex_unlock(&g_lock);
    t_load_ent = i;
    rt_call_original(c, addr);
    t_load_ent = -1;
    return 1;
}

static int fcreate_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if ((unsigned)c->x[1] == 1 && t_load_ent >= 0 && t_load_ent < g_nent) g_ent[t_load_ent].made = 1;
    return 0;
}

static int model_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (in_heap(c->x[0]) && c->x[0] == g_player_comp) {
        int g = *(const uint8_t *)(uintptr_t)(c->x[0] + 0x248) != 0;
        if (g != g_gender) LOG("[world] our player's body: %s\n", g ? "p2" : "p1");
        g_gender = g;
    }
    return 0;
}

static _Atomic uint64_t g_player_owner;  // (the field player's model owner, set at its dress-up make)
static int dressmake_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_game_is_la) return 0;
    if (c->x[30] == DRESS_MAKE_PLAYER_LR) {  // (x0 = owner in, component out)
        if (g_player_owner != c->x[0]) g_seen_body = 0;
        g_player_owner = c->x[0];
        rt_call_original(c, addr);
        if (in_heap(c->x[0]) && g_player_comp != c->x[0]) LOG("[world] player's dress-up component %llx\n", (unsigned long long)c->x[0]);
        g_player_comp = c->x[0];
        return 1;
    }
    if (c->x[30] == SAVE_DRESS_SLOT_LR && in_heap(c->x[0]) && g_save_dress != c->x[0]) {
        g_save_dress = c->x[0];
        LOG("[world] save's dress-up data %llx\n", (unsigned long long)c->x[0]);
    }
    return 0;
}

// The "areaNN" most of the level's placements are named after (FNV-1a 32); 0 = not known.
uint32_t pla_world_area_tag(void) {
    static uint64_t at_level = ~0ull;
    static uint32_t tag;
    static int at_n;
    pthread_mutex_lock(&g_lock);
    if (at_level != g_level || at_n != g_nent) {
        at_level = g_level, at_n = g_nent, tag = 0;
        int best = 0;
        for (int i = 0; i < g_nent && i < 64; i++) {
            const char *a = strstr(g_ent[i].name, "area");
            if (!a || a[4] < '0' || a[4] > '9' || a[5] < '0' || a[5] > '9') continue;
            int cnt = 0;
            for (int j = 0; j < g_nent && j < 64; j++) { const char *b = strstr(g_ent[j].name, "area"); cnt += b && !strncmp(a, b, 6); }
            if (cnt > best) {
                best = cnt, tag = 2166136261u;
                for (int q = 0; q < 6; q++) tag = (tag ^ (uint8_t)a[q]) * 16777619u;
            }
        }
        if (tag) LOG("[world] area tag %08x (%d placements, level %llu)\n", tag, g_nent, (unsigned long long)g_level);
    }
    uint32_t r = tag;
    pthread_mutex_unlock(&g_lock);
    return r;
}

bool pla_world_player_pos(float pos[3], float *yaw_rad) {
    uint64_t b = g_seen_body;
    if (!b || *(const uint64_t *)(uintptr_t)b != BODY_VTABLE) return false;
    memcpy(pos, (const float *)(uintptr_t)(b + 0x90), 12);
    if (yaw_rad) {
        const float *z = (const float *)(uintptr_t)(b + 0x80);
        *yaw_rad = atan2f(z[0], z[2]);
    }
    return true;
}

int pla_world_gender(void) { return g_gender >= 0 ? g_gender : net_lobby_self_gender(); }

int pla_world_my_outfit(uint64_t out[12]) {  // (the 12 items we wear: 0 when not known yet)
    uint64_t s = g_save_dress;
    if (!s) return 0;
    memcpy(out, (const void *)(uintptr_t)(s + 0x68), 96);
    return 1;
}

// Per-frame (camera update, game's thread): log body/outfit changes for verification.
static void cam_tick(void) {
    static uint64_t last_level = ~0ull;
    static uint64_t last_outfit[12];
    static int outfit_known;
    if (g_level != last_level && g_nent > 0) {
        last_level = g_level;
        (void)pla_world_area_tag();
        LOG("[world] level %llu: %d placements kept\n", (unsigned long long)g_level, g_nent);
    }
    uint64_t out[12];
    if (pla_world_my_outfit(out)) {
        if (!outfit_known || memcmp(last_outfit, out, sizeof out)) {
            memcpy(last_outfit, out, sizeof out);
            outfit_known = 1;
            LOG("[world] outfit: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n",
                (unsigned long long)out[0], (unsigned long long)out[1], (unsigned long long)out[2], (unsigned long long)out[3],
                (unsigned long long)out[4], (unsigned long long)out[5], (unsigned long long)out[6], (unsigned long long)out[7],
                (unsigned long long)out[8], (unsigned long long)out[9], (unsigned long long)out[10], (unsigned long long)out[11]);
        }
    }
}

static void nav_match(Cpu *c);
static void npc_cam(Cpu *c);
static void world_test_tick(void);
static void world_net_tick(Cpu *c);
static void throw_reset(void);
static void throw_incoming_pkt(uint64_t from, const uint8_t *b, int n, uint32_t area);
static void throw_tick(Cpu *c, int mode, uint32_t area, uint64_t ms);
static void throw_peer_release(Cpu *c, int peer_idx);
static void world_disconnect(Cpu *c);
static int pla_world_outfit(int i, const uint64_t *outfit);
static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t x8);
static void set_opacity(Cpu *c, Own *o, float alpha);
static void set_voice_gender(Cpu *c, Own *o);
static void cc_warp(Cpu *c, uint64_t cc, const float at[3], float yaw);
static void lod_show(Own *o);
static void unfreeze(uint64_t owner);

#define MODEL_OBJ_VTABLE 0x700417dc80ull
#define EMPTY_HASH 0xcbf29ce484222645ull

static int cam_hook_full(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_game_is_la) return 0;
    if (in_heap(c->x[0])) g_cam = c->x[0];
    if (!world_enabled()) {
        world_disconnect(c);
        if (g_count) nav_match(c); // drain outstanding makes after leaving a lobby
        return 0;
    }
    g_frame++;
    cam_tick();
    npc_cam(c);
    world_net_tick(c);
    { const char *t = getenv("LARECOMP_WORLD_TEST"); if (t && atoi(t) == 1) world_test_tick(); }
    return 0;
}

// ---- our own people: made by the game from a copy of a level placement, walked by its navigator
// (adapted from LZ&A Recomp hle/pla_npc.c, MIT; world-players subset only: no scripts/mounts)
#define NAV_VTABLE 0x7004127458ull
#define NAV_POS_FN 0x70017199f4ull
#define NAV_POS_LR 0x7001718908ull
#define NAV_SET_DEST 0x700171bb88ull
#define NAV_STOP 0x700171b198ull
#define NAV_SET_MOVESTATE 0x700171d458ull
#define NAV_SET_STEERING 0x700171e30cull
#define NAV_OUT_OF_TOL 0x700171b79cull
#define SET_NAVIGATOR 0x700197344cull
#define CHAR_BUILD 0x7001c271f4ull
#define ANIM_CTOR 0x7001ade124ull
#define ANIM_VTABLE 0x7004146210ull
#define NPC_MODEL_CTOR 0x7001ae21a8ull
#define CTRL_VTABLE 0x700413c888ull
#define CC_VTABLE 0x700413cad8ull
#define CTRL_FIXED 0x240
#define SINGLETON_VAR 0x70042a6f80ull
#define REQ_VTABLE 0x7004128f60ull
#define REQ_CONST 0x7003984030ull
#define CHR_SENPAI_M 0x2d992cf818c93910ull  // (tr0036_00_senpai_m: the default male player look)
#define CHR_SENPAI_F 0xfca68432c5c9b79eull  // (tr0037_00_senpai_f)

static uint64_t g_navq[32], g_navactl[32], g_navchr[32];
static int g_navn;
static __thread uint64_t t_actl, t_chr;
#define NCTL 64
static struct { uint64_t nav, ctrl; } g_ctl[NCTL];
static unsigned g_nctl;

static void reset_level_bindings(void) {
    for (int i = 0; i < NOWN; i++) publish_pose(&g_own[i], NULL);
    pthread_mutex_lock(&render_lock);
    local_sample.frame = local_ride.frame = 0;
    active_ride = 0;
    pthread_mutex_unlock(&render_lock);
    g_navn = g_nctl = 0;
    memset(g_navchr, 0, sizeof g_navchr);
    memset(g_ctl, 0, sizeof g_ctl);
}
static int build_hook(Cpu *c, uint64_t addr) { (void)c, (void)addr; t_actl = 0; return 0; }
static int actor_hook(Cpu *c, uint64_t addr) { (void)addr; t_actl = c->x[0]; return 0; }
static int chr_ctor_hook(Cpu *c, uint64_t addr) { (void)addr; t_chr = c->x[0]; return 0; }
static int nav_pos_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if ((!world_enabled() && !g_count) || c->x[30] != NAV_POS_LR || !in_heap(c->x[0])) return 0;
    pthread_mutex_lock(&g_lock);
    if (g_navn < 32) g_navactl[g_navn] = t_actl, g_navchr[g_navn] = t_chr, g_navq[g_navn++] = c->x[0];
    t_actl = t_chr = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}
static int setnav_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!world_enabled()) return 0;
    uint64_t ctrl = c->x[0], w = c->x[1];
    if (!in_heap(ctrl) || !guest_ptr(w)) return 0;  // (the weak reference is on the stack)
    uint64_t entry = *(const uint64_t *)(uintptr_t)w;
    if (!in_heap(entry)) return 0;
    uint64_t p = *(const uint64_t *)(uintptr_t)(entry + 0x18), nav = p - 0x50;
    if (!in_heap(nav) || *(const uint64_t *)(uintptr_t)nav != NAV_VTABLE) return 0;
    pthread_mutex_lock(&g_lock);
    g_ctl[g_nctl++ % NCTL].nav = nav, g_ctl[(g_nctl - 1) % NCTL].ctrl = ctrl;
    pthread_mutex_unlock(&g_lock);
    return 0;
}
static uint64_t ctrl_of(uint64_t nav) {  // (g_lock held)
    for (unsigned i = 0; i < NCTL; i++)
        if (g_ctl[i].nav == nav && in_heap(g_ctl[i].ctrl) && *(const uint64_t *)(uintptr_t)g_ctl[i].ctrl == CTRL_VTABLE) return g_ctl[i].ctrl;
    return 0;
}
// (its controller's "stands at its spot" byte cleared: the navigator's root motion then steps it)
static void unfix(Own *o) {
    if (!o->ctrl || *(const uint64_t *)(uintptr_t)o->ctrl != CTRL_VTABLE) return;
    uint8_t *f = (uint8_t *)(uintptr_t)(o->ctrl + CTRL_FIXED);
    if (*f) {
        LOG("[world] mpplayer_%d: controller %llx stood at its spot - let go so its navigator walks it\n",
            o->k, (unsigned long long)o->ctrl);
        *f = 0;
    }
}

// IsOutOfGoalTolerance: ours answer with 0.35 m (1 m up/down) so short orders are taken.
static int tol_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!world_enabled()) return 0;
    uint64_t nav = c->x[0];
    bool ours = false;
    for (int i = 0; i < NOWN && !ours; i++) ours = g_own[i].nav == nav && g_own[i].state >= 3;
    if (!ours || !guest_ptr(c->x[1])) return 0;
    const float *g = (const float *)(uintptr_t)c->x[1], *p = (const float *)(uintptr_t)(nav + 0x3e0);
    float dx = g[0] - p[0], dz = g[2] - p[2];
    c->x[0] = dx * dx + dz * dz > 0.35f * 0.35f || fabsf(g[1] - p[1]) > 1.0f;
    return 1;
}

// The copy of an entry: a window of the loaded file around it (all its offsets are relative);
// name, its hash, every variant's position and the character changed. 0 when no position to change.
#define WIN 0x30000ull
static uint64_t copy_entry(int slot, uint64_t e, const char *name, const float at[3], uint64_t chr) {
    uint64_t lo = e - WIN < GUEST_LO ? GUEST_LO : e - WIN, hi = e + WIN > GUEST_HI ? GUEST_HI : e + WIN;
    lo &= ~15ull;
    // hle_alloc is a bump allocator. Reuse the window across failed template
    // attempts and on the next level instead of leaking 384 KiB per attempt.
    if (!windows[slot]) windows[slot] = hle_alloc(2 * WIN + 16);
    uint8_t *w = windows[slot];
    memcpy(w, (const void *)(uintptr_t)lo, hi - lo);
    uint64_t base = (uint64_t)(uintptr_t)w, end = base + (hi - lo), ce = base + (e - lo);
    uint64_t sp = fb_ref(ce, 0);
    if (!sp || sp < base || sp + 4 >= end) return 0;
    uint32_t n = *(uint32_t *)(uintptr_t)sp, k = (uint32_t)strlen(name);
    if (k > n || sp + 5 + k > end) return 0;
    memcpy((void *)(uintptr_t)(sp + 4), name, k + 1), *(uint32_t *)(uintptr_t)sp = k;
    uint32_t ho = fb_field(ce, 1), co = fb_field(ce, 2);
    uint64_t h = fnv64(name);
    if (!ho || !co) return 0;
    memcpy((void *)(uintptr_t)(ce + ho), &h, 8);
    if (co && chr) memcpy((void *)(uintptr_t)(ce + co), &chr, 8);
    uint64_t vv = fb_ref(ce, 4);
    if (!vv || vv < base || vv + 4 >= end) return 0;
    uint32_t nv = *(const uint32_t *)(uintptr_t)vv, set = 0;
    if (nv > 64 || vv + 4 + 4 * nv > end) return 0;
    for (uint32_t i = 0; i < nv && i < 64; i++) {
        uint64_t vp = vv + 4 + 4 * i, v = vp + *(const uint32_t *)(uintptr_t)vp;
        if (v < base || v + 8 >= end) continue;
        uint64_t pt = fb_ref(v, 7);
        if (!pt || pt < base || pt + 8 >= end) continue;
        uint32_t fx = fb_field(pt, 0), fy = fb_field(pt, 1), fz = fb_field(pt, 2);
        if (!fx || !fy || !fz) continue;
        memcpy((void *)(uintptr_t)(pt + fx), &at[0], 4), memcpy((void *)(uintptr_t)(pt + fy), &at[1], 4), memcpy((void *)(uintptr_t)(pt + fz), &at[2], 4);
        set++;
    }
    return set && set == nv ? ce : 0;
}

static void guest_call_saved(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    uint64_t sx[32], snzcv = c->nzcv;
    __uint128_t sv[32];
    memcpy(sx, c->x, sizeof sx), memcpy(sv, c->v, sizeof sv);
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4;
    guest_call(c, fn);
    memcpy(c->x, sx, sizeof sx), memcpy(c->v, sv, sizeof sv), c->nzcv = snzcv;
}

static void make_one(Cpu *c, Own *o) {
    char name[32];
    snprintf(name, sizeof name, "mpplayer_%d", o->k);
    uint64_t chr = o->gender ? CHR_SENPAI_F : CHR_SENPAI_M, ce = 0;
    const char *like = "?";
    pthread_mutex_lock(&g_lock);
    // (a townsperson the level made itself first - "_npc_g" names are the plain ones - then any it made;
    // never a senior's entry: theirs belongs to the story)
    for (int pass = 0; pass < 3 && !ce; pass++)
        for (int i = 0; i < g_nent && !ce; i++) {
            if (strstr(g_ent[i].name, "senior") || g_ent[i].chr == CHR_SENPAI_M || g_ent[i].chr == CHR_SENPAI_F) continue;
            if (pass == 0 && (!g_ent[i].made || !strstr(g_ent[i].name, "_npc_g"))) continue;
            if (pass == 1 && !g_ent[i].made) continue;
            ce = copy_entry((int)(o - g_own), g_ent[i].e, name, o->at, chr), like = g_ent[i].name;
        }
    pthread_mutex_unlock(&g_lock);
    if (!ce) {
        LOG("[world] %s: no placement of this level to copy (%d kept)\n", name, g_nent);
        o->state = 0;
        return;
    }
    uint64_t single = *(const uint64_t *)(uintptr_t)SINGLETON_VAR, x1 = single ? *(const uint64_t *)(uintptr_t)(single + 0x100) : 0;
    uint8_t *req = hle_alloc(0x60), *out = hle_alloc(16);
    uint64_t empty = 0xcbf29ce484222645ull, vt = REQ_VTABLE;
    uint32_t k26 = 0x26;
    memcpy(req + 4, &k26, 4), memcpy(req + 8, &empty, 8), memcpy(req + 0x10, &vt, 8);
    memcpy(req + 0x40, (const void *)(uintptr_t)REQ_CONST, 16);
    guest_call_saved(c, PLACE_NPC, g_mgr, x1, ce, (uint64_t)(uintptr_t)out, (uint64_t)(uintptr_t)req);
    uint32_t st;
    memcpy(&st, req, 4);
    o->state = st == 0 ? 2 : 0, o->made_frame = g_frame;
    LOG("[world] %s asked for at %.2f %.2f %.2f (a copy of %s, the %s senior): %s\n", name, o->at[0], o->at[1], o->at[2], like,
        o->gender ? "female" : "male", st == 0 ? "made" : "refused");
}

// Hiding the mesh leaves a solid NPC. Move its controller out of the
// field until it is rebound. At -20 m the field stopped evaluating
// the controller and subsequent warps could not bring it back. Keep it
// below contact height but within the native update range.
static void park_controller(Cpu *c, Own *o) {
    if (o->cc && *(const uint64_t *)(uintptr_t)o->cc == CC_VTABLE) {
        float pos[3] = {g_me[0], g_me[1] - 3.0f, g_me[2]};
        memcpy(o->parked, g_me, sizeof o->parked);
        cc_warp(c, o->cc, pos, 0);
        o->anchored = false;
    }
}

static void nav_match(Cpu *c) {
    bool park[NOWN] = {0};
    pthread_mutex_lock(&g_lock);
    for (int q = 0; q < g_navn; q++) {
        uint64_t nav = g_navq[q];
        if (!in_heap(nav) || *(const uint64_t *)(uintptr_t)nav != NAV_VTABLE) continue;
        const float *p = (const float *)(uintptr_t)(nav + 0x3e0);
        if (!g_navchr[q]) continue;
        int match = -1;
        float nearest = 1.0f;
        for (int i = 0; i < NOWN; i++) {
            Own *o = &g_own[i];
            if (o->state != 2 || (o->chr && o->chr != g_navchr[q])) continue;
            float dx = p[0] - o->at[0], dz = p[2] - o->at[2];
            float dist = dx*dx + dz*dz;
            if (dist < nearest && fabsf(p[1] - o->at[1]) < 2) nearest = dist, match = i;
        }
        if (match >= 0) {
            Own *o = &g_own[match];
            o->nav = nav, o->state = 3, o->order = 0, o->up_frame = g_frame;
            o->ctrl = ctrl_of(nav);
            { uint64_t e = *(const uint64_t *)(uintptr_t)(nav + 0x1f0), q2 = in_heap(e) ? *(const uint64_t *)(uintptr_t)(e + 0x18) : 0;
              o->cc = in_heap(q2 - 0x50) && *(const uint64_t *)(uintptr_t)(q2 - 0x50) == CC_VTABLE ? q2 - 0x50 : 0; }
            o->actl = in_heap(g_navactl[q]) && *(const uint64_t *)(uintptr_t)g_navactl[q] == ANIM_VTABLE ? g_navactl[q] : 0;
            o->chr = in_heap(g_navchr[q]) ? g_navchr[q] : 0;
            LOG("[world] mpplayer_%d is up: navigator %llx at %.2f %.2f %.2f (%llu frames after asking), controller %llx, animation %llx\n", o->k,
                (unsigned long long)nav, p[0], p[1], p[2], (unsigned long long)(g_frame - o->made_frame),
                (unsigned long long)o->ctrl, (unsigned long long)o->actl);
            if (o->released) o->state = 4, park[match] = true;
            if (!o->remote) unfix(o);
        }
    }
    g_navn = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < NOWN; ++i) if (park[i]) park_controller(c, &g_own[i]);
}

static bool outfit_any(const uint64_t *h);

static int pla_world_new(const float at[3], int gender, const uint64_t *outfit, bool remote) {
    pthread_mutex_lock(&g_lock);
    int r = -1;
    for (int i = 0; i < NOWN; i++)
        if (!g_own[i].state) {
            Own *o = &g_own[i];
            memset(o, 0, sizeof *o);
            o->remote = remote;
            o->state = 1, o->gender = gender, o->k = ++g_count;
            if (outfit && outfit_any(outfit)) memcpy(o->outfit, outfit, sizeof o->outfit), o->has_outfit = 1;
            memcpy(o->at, at, 12), memcpy(o->dest, at, 12);
            r = i;
            break;
        }
    pthread_mutex_unlock(&g_lock);
    return r;
}

static void pla_world_order(int i, const float to[3], int run) {
    if (i < 0 || i >= NOWN || (g_own[i].state != 3 && g_own[i].state != 4)) return;
    memcpy(g_own[i].dest, to, 12), g_own[i].run = run;
    g_own[i].order = 1;
}

// Camera-thread tick for our people: match navigators, ask for one person a frame, give orders.
static void npc_cam(Cpu *c) {
    if (!g_mgr) return;
    nav_match(c);
    int made = 0;
    for (int i = 0; i < NOWN; i++) {
        Own *o = &g_own[i];
        if (o->state == 1 && !made) { make_one(c, o), made = 1; continue; }
        if (o->state == 2 && g_frame - o->made_frame > 900) {
            LOG("[world] mpplayer_%d: no navigator 30 s after making it - given up\n", o->k);
            o->state = 0;
            continue;
        }
        if (o->state >= 3 && (!in_heap(o->nav) || *(const uint64_t *)(uintptr_t)o->nav != NAV_VTABLE ||
                              (o->owner && *(const uint64_t *)(uintptr_t)o->owner != MODEL_OBJ_VTABLE))) {
            publish_pose(o, NULL);
            memset(o, 0, sizeof *o);
            continue;
        }
        if (o->state == 4) {
            if (o->owner) unfreeze(o->owner);
            // Keep the parking point in the active simulation when the
            // local player is the one travelling away.
            float x = g_me[0] - o->parked[0], z = g_me[2] - o->parked[2];
            if (x*x + z*z > 4 || fabsf(g_me[1] - o->parked[1]) > 1.5f)
                park_controller(c, o);
            // Late-loaded clothing and LOD changes can restore native opacity.
            if (o->owner && g_frame % 30 == 0) set_opacity(c, o, 0);
            continue;
        }
        if (o->comp && in_heap(o->owner) && *(const uint64_t *)(uintptr_t)o->owner == MODEL_OBJ_VTABLE &&
            (o->draw_valid || g_frame % 10 == 0)) lod_show(o);
        if (o->owner && o->state == 3) unfreeze(o->owner);
        if (o->owner && o->state == 3 && !o->voice_set) set_voice_gender(c, o);
        if ((o->state == 3 || o->state == 4) && o->redress && in_heap(o->comp)) {  // (their changed items put on)
            o->redress = 0;
            int n = 0;
            if (!redress_item) redress_item = hle_alloc(0x20);
            uint64_t *it = redress_item;
            for (int j = 0; j < 11; j++) {
                if (!o->outfit[j] || o->outfit[j] == EMPTY_HASH || o->outfit[j] == o->worn[j]) continue;
                it[0] = o->outfit[j], o->worn[j] = o->outfit[j], n++;
                gcall(c, MODEL_BUILD, o->comp, (uint64_t)(uintptr_t)it, 0, 0);
            }
            LOG("[world] mpplayer_%d re-dressed: %d items changed\n", o->k, n);
        }
        if (o->state != 3 || o->remote) continue;
        if (!o->order) continue;
        if (!o->ctrl) {
            pthread_mutex_lock(&g_lock);
            o->ctrl = ctrl_of(o->nav);
            pthread_mutex_unlock(&g_lock);
        }
        unfix(o);
        if (!vec[i]) vec[i] = hle_alloc(16);
        float *v = (float *)vec[i];
        v[0] = o->dest[0], v[1] = o->dest[1], v[2] = o->dest[2], v[3] = 0;
        o->order = 0;
        int want = o->run ? 1 : 2;  // (SetPreferredMoveState: 1 run, 2 walk)
        if (o->run_set != want) o->run_set = want, guest_call_saved(c, NAV_SET_MOVESTATE, o->nav, want, 0, 0, 0);
        uint64_t sx[32], snzcv = c->nzcv;
        __uint128_t sv[32];
        memcpy(sx, c->x, sizeof sx), memcpy(sv, c->v, sizeof sv);
        c->x[0] = o->nav, c->x[1] = (uint64_t)(uintptr_t)v;
        guest_call(c, NAV_SET_DEST);
        uint32_t ok = (uint32_t)c->x[0] & 1;
        memcpy(c->x, sx, sizeof sx), memcpy(c->v, sv, sizeof sv), c->nzcv = snzcv;
        guest_call_saved(c, NAV_SET_STEERING, o->nav, 0, 0, 0, 0);
        const float *np = (const float *)(uintptr_t)(o->nav + 0x3e0);
        float dx = v[0] - np[0], dz = v[2] - np[2];
        LOG("[world] mpplayer_%d sent to %.2f %.2f %.2f (%s, %.1f m from it): %s\n", o->k, v[0], v[1], v[2],
            o->run ? "run" : "walk", sqrtf(dx * dx + dz * dz), ok ? "on its way" : "not taken (there already, or no navmesh)");
    }
}

// Self-test (LARECOMP_WORLD_TEST=1): one person spawned ahead of the player, ordered to walk
// to a point beside them, then back. Verifies spawn+navigator without any networking.
static void world_test_tick(void) {
    static int slot = -1;
    static uint64_t stage_at, level;
    static int stage2_done;
    if (level != g_level) level = g_level, slot = -1, stage_at = 0, stage2_done = 0;
    float me[3];
    if (!pla_world_player_pos(me, NULL)) return;
    if (slot < 0) {
        uint64_t b = g_seen_body;
        if (!b || *(const uint64_t *)(uintptr_t)b != BODY_VTABLE) return;
        const float *z = (const float *)(uintptr_t)(b + 0x80);
        float at[3] = {me[0] + z[0] * 6.0f, me[1], me[2] + z[2] * 6.0f};
        const char *g = getenv("LARECOMP_WORLD_TEST_GENDER");
        uint64_t mine[12];
        slot = pla_world_new(at, g ? atoi(g) : (g_gender > 0 ? g_gender : 0),
                             pla_world_my_outfit(mine) ? mine : NULL, false);
        if (slot >= 0) LOG("[world] test person %d asked for at %.2f %.2f %.2f\n", slot, at[0], at[1], at[2]);
        return;
    }
    Own *o = &g_own[slot];
    if (o->state == 3 && !stage_at) {
        stage_at = g_frame;
        float to[3] = {me[0] + 8.0f, me[1], me[2] + 8.0f};
        pla_world_order(slot, to, 0);
        LOG("[world] test person sent beside the player\n");
    } else if (stage_at && g_frame - stage_at > 600) {
        if (!stage2_done) {
            stage2_done = 1;
            float back[3] = {me[0], me[1], me[2]};
            pla_world_order(slot, back, 1);
            LOG("[world] test person sent running back to the player\n");
        }
    }
}

// ---- shared-world peers over net_lobby (packet formats adapted from LZ&A pla_world.c, MIT):
// 'P2' carries the position clock. Clothing and animations can arrive before it.
#define TEST_PEERS 4
typedef struct {
    uint64_t root, serial, level;
    WorldPartner mon;
    uint64_t fx[5];
    unsigned phase, pending_audio;
} PartnerModel;
typedef struct {
    int64_t at;
    WorldPartner mons[WORLD_PARTNERS];
    PartnerSize sizes[WORLD_PARTNERS];
    RigState poses[WORLD_PARTNERS];
} PartnerUpdate;
// The controller sleeps at ~25 m. This is a physics boundary only.
// Keep the render binding alive throughout the area.
#define CONTACT_IN  5.0f
#define CONTACT_OUT 7.0f

// The mixer belongs to a peer. Keep separate Wwise objects for panning
// and separate stop events, including overlapping flights and cries.
typedef struct {
    uint64_t emitter, serial, object;
    float gain;
} PeerSource;
typedef struct {
    PeerSource trainer, mount, party[WORLD_PARTNERS];
    struct {
        PeerSource source;
        uint64_t owner, serial;
        bool released;
    } projectiles[8];
    unsigned next;
    float gain;
} PeerAudio;
typedef struct {
    uint64_t id, heard_ns, retry_ns, compact_ns, wide_ns, ride_ns;
    PeerAudio audio;
    unsigned displayed_ride, flash_elapsed;
    uint64_t rider_flash;
    int gender, own;
    bool have, has_seq, has_outfit;
    bool area_ok;
    uint32_t area;
    uint16_t seq;
    Playback play;
    uint64_t outfit[12];
    struct { uint32_t ms; uint8_t k; char type; uint32_t val; } sq[128];
    int nsq;
    uint32_t heard_val[NMIRROR], heard_at[NMIRROR], due_val[NMIRROR];
    char heard_type[NMIRROR], due_type[NMIRROR];
    bool bound;
    // One native object per peer, from aim through release. A quick throw
    // can arrive before setup, or even without an H1.
    uint16_t held_item, spawn_item;
    bool held_vis, shown, ordered_hand;
    uint64_t spawn_wrapper, spawn_frame, spawn_serial, spawn_obj, spawn_owner, spawn_vt;
    int64_t held_at;
    uint64_t held_seen_ms;
    struct {
        int64_t at;
        uint16_t item;
        bool partner;
        uint8_t traj[WORLD_THROW_TRAJ_BYTES];
    } launches[4];
    int n_launch;
    int64_t flight_at, appeared[WORLD_PARTNERS];
    bool flight_partner;
    uint8_t flight_traj[WORLD_THROW_TRAJ_BYTES];
    BallTrack ball;
    PartnerModel models[WORLD_PARTNERS];
    PartnerUpdate updates[16];
    unsigned party_head;
    PartyTiming timing;
    int64_t missing[WORLD_PARTNERS], party_clock_ms;
    RigState poses[WORLD_PARTNERS];
    int64_t pose_at[WORLD_PARTNERS], prev_at[WORLD_PARTNERS];
    RigState prev_pose[WORLD_PARTNERS];
    int64_t rig_time[WORLD_PARTNERS], last_rig_tick;
    int n_party;
    int64_t party_at, next_model;
    WildView view;
    WildSender wild;
    WorldPartner party[WORLD_PARTNERS];
    PartnerSize sizes[WORLD_PARTNERS];
} Peer;
static Peer g_peers[MAXPEER];

// The renderer owns the scene camera. Publish just one complete frame
// independently of the name tag UI (including when tags are disabled).
static pthread_mutex_t wild_camera_lock = PTHREAD_MUTEX_INITIALIZER;
static float wild_camera_vp[16];
static uint64_t wild_camera_ms;
static _Atomic bool want_wild_camera, record_wild_actions;
void pla_world_camera(const float vp[16]) {
    if (!want_wild_camera) return;
    pthread_mutex_lock(&wild_camera_lock);
    memcpy(wild_camera_vp, vp, sizeof wild_camera_vp);
    wild_camera_ms = plat_now_ns()/1000000ull;
    pthread_mutex_unlock(&wild_camera_lock);
}

static struct {
    uint64_t host, advertised, next_view, next_scan;
    uint32_t area;
    bool authority, guest, managed;
    WildReceiver rx;
} field;

// Native spawn jobs can run on worker threads. Never hand those jobs a
// pointer to Peer or to a receive buffer which the camera thread recycles.
static pthread_mutex_t spawn_lock = PTHREAD_MUTEX_INITIALIZER;
static WildCatalog approved;
static WildQueue spawn_queue;
static uint64_t approved_level;
static bool host_spawns, registry_host;
static WildRegistry registry;
static int field_pool(WildEntry pool[FIELD_ROOTS], uint64_t ms);
static void field_publish(const WildReceiver *rx) {
    pthread_mutex_lock(&spawn_lock);
    host_spawns = rx != NULL;
    approved_level = g_level;
    if (rx) wild_remember(&approved, &rx->current, rx->stamp, rx->received);
    else {
        memset(&approved, 0, sizeof approved);
        spawn_queue = (WildQueue){0};
        registry_host = false;
        memset(&registry, 0, sizeof registry);
    }
    pthread_mutex_unlock(&spawn_lock);
}
static void field_reset(Cpu *c);
static void field_tick(Cpu *c, uint64_t ms, int mode, bool me_ok);


// Camera thread aggregates the native battle mixer and particle callbacks.
// They can be issued by different game workers. Never post network data here.
static pthread_mutex_t encounter_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool battle;
    uint16_t move_id;
    uint8_t stage;
    uint16_t sound_id;
    uint64_t sound_at;
} encounter;
static __thread bool spectator_fx;

static int field_sound_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!record_wild_actions || spectator_fx || !guest_ptr(c->x[1]) ||
        !guest_ptr(c->x[1]+32)) return 0;
    const char *s = (const char *)c->x[1];
    if (s[0]!='S' && s[0]!='P') return 0;
    pthread_mutex_lock(&encounter_lock);
    if (!strcmp(s,"SET_STATE_MIXER_BATTLE")) encounter.battle = true;
    else if (!strcmp(s,"SET_STATE_MIXER_AMBIENT") || !strcmp(s,"SET_STATE_VS_END")) {
        encounter.battle = false;
        encounter.sound_at = 0;
        encounter.move_id = encounter.stage = 0;
    } else if (encounter.battle) {
        unsigned id=0, stage=0;
        if (!strncmp(s,"PLAY_EW",7) && sscanf(s+7,"%4u_%2u",&id,&stage)==2 && id && id<=850 && stage && stage<100)
            encounter.move_id = id;
        else if (!strncmp(s,"PLAY_BA_SYS_HIT_",16)) stage = WILD_HIT;
        else if (!strcmp(s,"Play_Ba_sys_poke_down")) stage = WILD_DOWN;
        else stage = 0;
        if (stage) {
            encounter.stage = stage;
            encounter.sound_at = plat_now_ns()/1000000ull;
            if (!++encounter.sound_id) ++encounter.sound_id;
        }
    }
    pthread_mutex_unlock(&encounter_lock);
    return 0;
}


// The HUD and ball impact both consult the vigilance component, but at
// different times. Keep remote values off the live AI blackboard so the
// observer never becomes the target and cannot echo the sender's state.
#define WILD_AI 0x7004142ba8ull
typedef struct {
    uint64_t ai, serial, until;
    uint8_t ui, meter;
    bool reject;
} FieldReaction;
static FieldReaction reactions[WILD_MAX];
static pthread_mutex_t reaction_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t reaction_until;
static __thread FieldReaction plate;

static void field_reactions(const FieldReaction *list, int count, uint64_t ms) {
    pthread_mutex_lock(&reaction_lock);
    if (count) memcpy(reactions, list, count*sizeof *list);
    memset(reactions+count, 0, (WILD_MAX-count)*sizeof *reactions);
    reaction_until = count ? ms+1200 : 0;
    pthread_mutex_unlock(&reaction_lock);
}

static FieldReaction field_reaction(uint64_t ai) {
    FieldReaction r = {0};
    if (!reaction_until || !in_heap(ai) || *(uint64_t *)ai != WILD_AI) return r;
    uint64_t ms = plat_now_ns()/1000000ull;
    if (ms >= reaction_until) return r;
    pthread_mutex_lock(&reaction_lock);
    for (int i=0; i<WILD_MAX && reactions[i].ai; ++i) {
        if (reactions[i].ai == ai && reactions[i].serial == *(uint64_t *)(ai+0x60) &&
            ms < reactions[i].until) {
            r = reactions[i];
            break;
        }
    }
    pthread_mutex_unlock(&reaction_lock);
    return r;
}

static uint64_t field_weak_owner(uint64_t weak) {
    return in_heap(weak) ? *(uint64_t *)(weak+0x18)-0x50 : 0;
}

// +4d8 is the plate's own AI weak reference. The two paths below feed
// the same native bubble animation and its progress update.
static int field_plate_hook(Cpu *c, uint64_t addr) {
    if (!reaction_until || !in_heap(c->x[0])) return 0;
    FieldReaction current = field_reaction(field_weak_owner(*(uint64_t *)(c->x[0]+0x4d8)));
    if (!current.ui) return 0;
    FieldReaction prev = plate;
    plate = current;
    rt_call_original(c,addr);
    plate = prev;
    return 1;
}

static int field_meter_hook(Cpu *c, uint64_t addr) {
    if (!plate.ui) return 0;
    float meter = plate.meter;
    if (addr == 0x7001341aa8ull) {
        // Native animation enters state 1 before filling to exclamation.
        // A late observer may first hear about the completed alert.
        bool idle = in_heap(c->x[0]) && !*(uint32_t *)(c->x[0]+0x188);
        c->x[1] = idle ? 1 : plate.ui;
    }
    memcpy(c->v,&meter,sizeof meter);
    return 0;
}

static int field_focus_hook(Cpu *c, uint64_t addr) {
    if (!reaction_until || !guest_ptr(c->x[1]) || !guest_ptr(c->x[0])) return 0;
    uint64_t ai = field_weak_owner(*(uint64_t *)c->x[1]);
    if (!field_reaction(ai).reject) return 0;
    // The native builder derives byte 6 from AI+8d9. Preserve all other
    // capture modifiers and let the native focus HUD choose the icon.
    uint8_t *out = (uint8_t *)c->x[0];
    rt_call_original(c,addr);
    out[6] = 0;
    return 1;
}

static int field_ball_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    // Run the normal deflection branch at contact, including balls that
    // were already airborne when the encounter started.
    if (c->x[30] != 0x7001911c44ull || !field_reaction(c->x[0]).reject) return 0;
    c->x[0] = 1;
    return 1;
}

static bool field_fx_path(const char *s) {
    static const char attack[]="bin/effect/battle/particle/cmn_bougaiwaza/";
    return !strncmp(s,"bin/effect/battle/particle/ew",29) ||
           !strncmp(s,attack,sizeof attack-1) ||
           !strcmp(s,"bin/effect/field/particle/pokemon/status/ef_poke_status_exiciting.ptcl");
}

typedef struct {
    uint64_t fx, serial, root, generation, began, sent;
    WildFx sample;
    bool stop;
} FieldEmitter;
static FieldEmitter emitted[WILD_FX_COUNT];
static uint32_t next_emitter;
static uint64_t effect_alloc;
static uint64_t next_emission;
static void field_fx_receive(uint64_t from, const float *eye, const uint8_t *b, int n, uint64_t ms);
static void field_fx_reset(Cpu *c);

// The native start callback runs on multiple workers. Copy the actual
// emitter's weak owner and immutable asset ID, never its address on wire.
static int field_effect_hook(Cpu *c, uint64_t addr) {
    if (!record_wild_actions || spectator_fx || !in_heap(c->x[0])) return 0;
    uint64_t fx=c->x[0];
    if (addr==0x7002b91f14ull) {
        pthread_mutex_lock(&encounter_lock);
        for (int i=0; i<WILD_FX_COUNT; ++i)
            if (emitted[i].fx==fx) emitted[i].stop=true;
        pthread_mutex_unlock(&encounter_lock);
        return 0;
    }
    uint64_t asset=*(uint64_t *)(fx+0x278);
    if (!in_heap(asset) || *(uint64_t *)asset!=0x7004195300ull) return 0;
    const char *path=*(const char **)(asset+0x78);
    if (!guest_ptr((uintptr_t)path) || !guest_ptr((uintptr_t)path+75) || !field_fx_path(path)) return 0;
    uint64_t root=field_weak_owner(*(uint64_t *)(fx+0x1a8));
    if (!in_heap(root) || *(uint64_t *)root!=MODEL_OBJ_VTABLE) return 0;
    uint64_t ms=plat_now_ns()/1000000ull;
    pthread_mutex_lock(&encounter_lock);
    FieldEmitter *s=emitted;
    for (int i=0; i<WILD_FX_COUNT; ++i) {
        if (emitted[i].fx==fx) { s=emitted+i; break; }
        if (emitted[i].began<s->began) s=emitted+i;
    }
    if (!++next_emitter) ++next_emitter;
    *s=(FieldEmitter){.fx=fx,.serial=*(uint64_t *)(fx+0x60),.root=root,
        .generation=*(uint64_t *)(root+0x60),.began=ms,
        .sample={.id=next_emitter,.key=*(uint64_t *)(asset+0x70)}};
    pthread_mutex_unlock(&encounter_lock);
    return 0;
}

#define FIELD_POSE_OWNER 1024
typedef struct {
    uint64_t parent, serial, last;
    bool sender;
    RigActivity activity;
    RigCursor cursor;
    RigState pose;
} FieldPose;

static FieldPose field_poses[WILD_MAX];
static _Atomic uint64_t field_pose_until;

// Only the engaged native generation is eligible. No matching by species
// or proximity. A renderer may run on a different thread from the lobby.
static int field_pose_owner(uint64_t owner) {
    if (!field_pose_until || !in_heap(owner) || *(uint64_t *)owner!=MODEL_OBJ_VTABLE) return 0;
    uint64_t parent=*(uint64_t *)(owner+0x270);
    if (!in_heap(parent)) return 0;
    uint64_t ms=plat_now_ns()/1000000ull;
    if (ms>field_pose_until) return 0;
    int result=0;
    pthread_mutex_lock(&render_lock);
    for (int i=0;i<WILD_MAX;++i) {
        const FieldPose *p=field_poses+i;
        if (p->parent==parent && ms<=p->last+350) {
            uint64_t root=*(uint64_t *)(parent+0x18)-0x50;
            if (in_heap(root) && *(uint64_t *)(root+0x60)==p->serial)
                result=FIELD_POSE_OWNER+i;
            break;
        }
    }
    pthread_mutex_unlock(&render_lock);
    return result;
}

static int field_pose(uint64_t root, uint64_t serial, uint64_t ms, uint8_t *packet, const RigState *display) {
    uint64_t parent=*(uint64_t *)(root+0x58);
    if (!in_heap(parent)) return 0;
    int n=0;
    pthread_mutex_lock(&render_lock);
    FieldPose *s=field_poses;
    for (int i=0;i<WILD_MAX;++i) {
        FieldPose *candidate=field_poses+i;
        if (candidate->parent==parent) { s=candidate; break; }
        if (candidate->last<s->last) s=candidate;
    }
    if (s->parent!=parent || s->serial!=serial || s->sender!=(packet!=NULL) || ms>s->last+350)
        *s=(FieldPose){.parent=parent,.serial=serial,.sender=packet!=NULL};
    s->last=ms;
    field_pose_until=ms+350;
    if (packet) n=rig_encode(packet,WILD_POSE_BYTES,0,&s->pose,&s->cursor,true,false);
    else s->pose=*display;
    pthread_mutex_unlock(&render_lock);
    return n;
}

// Cache spectator state separately from camera membership. A stationary
// observer can lose sight of a battle without releasing that encounter.
typedef struct {
    WildEvent e;
    uint64_t received, sender;
    float start[4];
    uint16_t played;
    RigState previous, target;
    uint64_t sample;
} WildSpectator;
static WildSpectator observers[WILD_MAX];

static void field_motion(const WildSpectator *s, uint64_t ms, float at[4]) {
    float t = fminf(1, (float)(ms-s->received)/(s->e.phase>=WILD_AGGRO ? 90.f : 150.f));
    for (int j=0; j<3; ++j) at[j] = s->start[j]+t*(s->e.at[j]-s->start[j]);
    at[3] = s->start[3]+t*remainderf(s->e.at[3]-s->start[3],6.2831853f);
}

static void field_watch(uint64_t from, const WildEvent *e, uint64_t ms, const RigState *pose) {
    WildSpectator *s = observers;
    for (int i=0; i<WILD_MAX; ++i) {
        if (observers[i].e.slot == e->slot) { s=observers+i; break; }
        if (observers[i].received < s->received) s=observers+i;
    }
    bool same = s->e.slot == e->slot && s->e.seed == e->seed;
    if (same && s->received && s->sender == from &&
        !wild_newer(e->stamp,s->e.stamp,ms-s->received)) return;
    if (same && s->sender != from && ms < s->received+wild_expiry(s->e.phase) &&
        e->phase <= s->e.phase) return;
    if (!same || s->sender != from || ms >= s->received+wild_expiry(s->e.phase))
        *s = (WildSpectator){.sender=from};
    if (s->received && ms<s->received+350 && wild_distance(s->e.at,e->at)<8*8)
        field_motion(s,ms,s->start);
    else memcpy(s->start,e->at,sizeof s->start);
    if (pose && pose->count) {
        RigState next=*pose;
        if (s->sample && ms<s->sample+350 && s->target.count==pose->count) {
            rig_continue(&next,&s->target);
            RigState prev;
            rig_blend(&prev,&s->previous,&s->target,(ms-s->sample)/90.f);
            s->previous=prev;
        } else s->previous=next;
        s->target=next;
        s->sample=ms;
    }
    s->e=*e;
    s->received=ms;
}

static bool field_accept(uint64_t from, const float eye[3], const WildEvent *e, uint64_t ms) {
    pthread_mutex_lock(&spawn_lock);
    WildSlot *s = wild_lookup(&registry, e->slot);
    bool accepted = wild_observe(s, e, from, eye, ms);
    pthread_mutex_unlock(&spawn_lock);
    return accepted;
}

// Actions use the same direct paths and redundant-route suppression as P2.
// Only the host can allocate a slot. A6 can only animate a matching live
// generation, including when the sender is another guest.
static void field_receive(uint64_t from, const uint8_t *b, int n, uint64_t ms) {
    if (!field.area) return;
    if (n >= 2 && !memcmp(b, "M6", 2)) {
        if (!field.authority && (!field.managed || ms-field.advertised>=6000)) return;
        for (int i=0; i<MAXPEER; ++i) {
            Peer *p=g_peers+i;
            if (p->have && p->id==from && p->area_ok && p->area==field.area && p->play.n_snap) {
                field_fx_receive(from,p->play.snap[p->play.n_snap-1].p,b,n,ms);
                break;
            }
        }
        return;
    }
    if (n >= 2 && !memcmp(b, "A6", 2)) {
        WildEvent e;
        RigState pose;
        if ((!field.authority && (!field.managed || ms-field.advertised >= 6000)) ||
            !wild_observation_read(&e, &pose, b, n, field.area, true) ||
            !e.phase || wild_distance(g_me,e.at) > 100*100) return;
        for (int i = 0; i < MAXPEER; ++i) {
            Peer *p = g_peers+i;
            if (!p->have || p->id != from || !p->area_ok || p->area != field.area || !p->play.n_snap) continue;
            const float *eye = p->play.snap[p->play.n_snap-1].p;
            if (!(wild_distance(eye,e.at) <= 55*55)) return;
            if (!field.authority || field_accept(from,eye,&e,ms))
                field_watch(from,&e,ms,&pose);
            return;
        }
        return;
    }
    if (field.authority) {
        if (b[0] != 'V') return;
        for (int i = 0; i < MAXPEER; ++i) {
            Peer *p = &g_peers[i];
            if (p->have && p->id == from && p->area_ok && p->area == field.area) {
                if (n >= 2 && b[1] == '6' && p->play.n_snap) {
                    WildEvent e;
                    if (wild_event_read(&e,b,n,field.area,false) && !e.phase)
                        field_accept(from,p->play.snap[p->play.n_snap-1].p,&e,ms);
                    return;
                }
                if (n >= 2 && b[1] == '4' && p->play.n_snap) {
                    WildEntry hint;
                    const float *eye = p->play.snap[p->play.n_snap-1].p;
                    if (!wild_request_read(&hint, b, n, field.area, eye)) return;
                    uint8_t reply[WILD_HEADER+WILD_FULL];
                    pthread_mutex_lock(&spawn_lock);
                    WildSlot *s = wild_reserve(&registry, hint, ms, false);
                    int size = s ? wild_reply(reply, &s->entry, field.area, ms) : 0;
                    pthread_mutex_unlock(&spawn_lock);
                    if (size) net_lobby_send_field(from, reply, size);
                    return;
                }
                bool resumed = ms-p->view.received > 1100;
                if (wild_view_read(&p->view, b, n, field.area, ms) && resumed)
                    p->wild = (WildSender){0};
            }
        }
    } else if (field.guest && b[0] == 'W') {
        // The lobby verifies both the host endpoint and roster entry.
        if (n == 3 && !memcmp(b, "W06", 3)) {
            if (field.host && field.host != from) {
                field_publish(NULL);
                field.rx = (WildReceiver){0};
                field.next_view = 0;
                field.managed = false;
            }
            field.host = from;
            field.advertised = ms;
        } else if (from == field.host) {
            if (n >= WILD_HEADER && b[1] == '3') {
                WildReceiver batch = {0};
                if (wild_decode_packet(&batch, b, n, field.area, ms, true)) {
                    field.managed = true;
                    field_publish(&batch);
                }
            } else if (wild_decode(&field.rx, b, n, field.area, ms)) {
                field.managed = true;
                field_publish(&field.rx);
            }
        }
    }
}


// Only the camera thread touches Peer and Own. UI joins this small snapshot
// to the existing roster by UID, including after a map change or rebind.
static WorldTag tags[MAXPEER];
static int tag_count;
static pthread_mutex_t tag_lock = PTHREAD_MUTEX_INITIALIZER;
int pla_world_tags(WorldTag out[PLA_WORLD_TAGS]) {
    pthread_mutex_lock(&tag_lock);
    int count = tag_count;
    memcpy(out, tags, count * sizeof *out);
    pthread_mutex_unlock(&tag_lock);
    return count;
}

static void publish_tags(void) {
    pthread_mutex_lock(&tag_lock);
    tag_count = 0;
    for (int i = 0; i < MAXPEER; ++i) {
        Peer *p = &g_peers[i];
        if (!p->have || p->own < 0) continue;
        Own *o = &g_own[p->own];
        unsigned ride = p->play.snap[p->play.ride_a].ride.type;
        if (o->state != 3 || !o->draw_valid || (!ride && o->opacity <= 0)) continue;
        WorldTag *tag = &tags[tag_count++];
        tag->uid = p->id;
        tag->opacity = ride == 5 ? world_fade(o->fade_elapsed) : o->opacity;
        pthread_mutex_lock(&render_lock);
        memcpy(tag->head, g_render[p->own].draw, sizeof tag->head);
        float height = g_render[p->own].tag_height;
        pthread_mutex_unlock(&render_lock);
        // Keep the tag above Braviary's harness and Sneasler's basket.
        if (ride == 4 || ride == 5) height = 2.1f;
        tag->head[1] += height > .35f && height < 2.2f ? height + .29f : 1.58f;
    }
    pthread_mutex_unlock(&tag_lock);
}

static float distance_squared(const float *a, const float *b) {
    float x = a[0]-b[0], y = a[1]-b[1], z = a[2]-b[2];
    return x*x + y*y + z*z;
}


static bool sending_partners, send_details, send_compact, wide_party, send_rides;
static unsigned party_interval;

static void peer_let_go(Cpu *c, Peer *p, const char *why) {
    throw_peer_release(c, (int)(p - g_peers));
    if (p->own < 0) return;
    Own *o = &g_own[p->own];
    o->released = true;
    publish_pose(o, NULL);
    pthread_mutex_lock(&render_lock);
    g_render[p->own].held_owner = 0;
    g_render[p->own].hand_valid = false;
    pthread_mutex_unlock(&render_lock);
    if (o->state == 1) o->state = 0;
    // A request already in the game's queue still needs to be matched and hidden.
    if (o->state == 3) {
        o->state = 4;
        park_controller(c, o);
    }
    if (o->owner) set_opacity(c, o, 0);
    o->opacity = 0;
    p->own = -1;
    p->bound = false;
    LOG("[world] player %016llx hidden (%s)\n", (unsigned long long)p->id, why);
}


static void world_disconnect(Cpu *c) {
    if (!g_connected) return;
    field_reset(c);
    throw_reset();
    publish_contacts(NULL, 0);
    for (int i = 0; i < MAXPEER; i++)
        if (g_peers[i].have) peer_let_go(c, &g_peers[i], "left lobby");
    memset(g_peers, 0, sizeof g_peers);
    publish_tags();
    g_connected = false;
    send_details = false;
}

static Peer *peer_for(uint64_t id, uint64_t now) {
    Peer *free_peer = NULL;
    for (int i = 0; i < MAXPEER; i++) {
        Peer *p = &g_peers[i];
        if (p->have && p->id == id) return p;
        if (!p->have && !free_peer) free_peer = p;
    }
    if (!free_peer) return NULL;
    *free_peer = (Peer){.id = id, .have = true, .own = -1, .heard_ns = now};
    return free_peer;
}

static bool needs_remake(const uint64_t *worn, const uint64_t *outfit);
static int take_person(Peer *p) {
    for (int i = 0; i < NOWN; i++) {
        Own *o = &g_own[i];
        if (o->state != 4 || !o->remote || !o->comp || o->gender != p->gender ||
            needs_remake(o->worn, p->outfit) || pla_world_outfit(i, p->outfit)) continue;
        o->state = 3;
        o->released = false;
        o->fade_tick = o->fade_elapsed = 0;
        o->anchored = false;
        return i;
    }
    return -1;
}

int pla_world_my_state(uint8_t *idx, char *type, uint32_t *val, int max, uint32_t *seq);
static void state_heard(Peer *p, uint32_t ms, int n, const uint8_t *k, const char *type, const uint32_t *val);
static void state_apply(Cpu *c, Peer *p);
static void person_draw_update(Cpu *c, Peer *p);

static float mf_for(float speed);
static uint16_t local_held_item(void);

static void receive_state(uint64_t from, const uint8_t *b, int n, uint64_t now) {
    int ns = b[6];
    if (!ns || ns > NMIRROR || 7 + ns * 6 != n) return;
    uint32_t sm, kv[NMIRROR];
    uint8_t ki[NMIRROR];
    char kt[NMIRROR];
    memcpy(&sm, b + 2, 4);
    for (int i = 0; i < ns; i++) {
        ki[i] = b[7 + i * 6], kt[i] = (char)b[8 + i * 6];
        memcpy(&kv[i], b + 9 + i * 6, 4);
    }
    Peer *p = peer_for(from, now);
    if (p) state_heard(p, sm, ns, ki, kt, kv);
}

static void receive_world(Cpu *c, uint64_t from, const uint8_t *b, int n, uint64_t now, uint32_t area) {
    uint64_t ms = now / 1000000ull;
    if (n && (b[0] == 'V' || b[0] == 'W' || b[0] == 'A' || b[0] == 'M')) {
        field_receive(from, b, n, ms);
        return;
    }
    if (n == 2 && b[0] == 'C' && b[1] >= '1' && b[1] <= '3') {
        Peer *p = peer_for(from, now);
        if (p) p->compact_ns = now;
        if (p && b[1] >= '2') p->wide_ns = now;
        if (p && b[1] == '3') p->ride_ns = now;
        return;
    }
    uint8_t expanded[NET_WORLD_MAX];
    RidePose ride = {0};
    if (n >= 2 && b[0] == 'P' && (b[1] == '3' || b[1] == '4')) {
        if (b[1] == '4') {
            n = world_read_ride(&ride, b, n);
            if (!n) return;
        }
        n = world_transcode_pose(expanded, sizeof expanded, b, n, false);
        if (!n) return;
        b = expanded;
    }
    if (n >= 2 && ((b[0] == 'T' && b[1] == '2') ||
                   (b[1] == '1' && (b[0] == 'T' || b[0] == 'H' || b[0] == 'B')) ||
                   (b[0] == 'B' && (b[1] == '2' || b[1] == '3' || b[1] == '4')))) {
        throw_incoming_pkt(from, b, n, area);
        return;
    }
    if (n >= 5 && b[0] == 'O' && b[1] == '1') {
        uint64_t fit[12];
        if (!world_outfit_decode(fit, b, n, EMPTY_HASH) || !outfit_any(fit)) return;
        Peer *p = peer_for(from, now);
        if (!p || (p->has_outfit && !memcmp(p->outfit, fit, sizeof fit))) return;
        memcpy(p->outfit, fit, sizeof fit);
        p->has_outfit = true;
        if (p->own >= 0 && pla_world_outfit(p->own, fit)) peer_let_go(c, p, "outfit changed");
        return;
    }
    if (n >= 7 && b[0] == 'S' && b[1] == '1') {
        receive_state(from, b, n, now);
        return;
    }
    if (n < 33 || b[0] != 'P' || b[1] != '2' || b[28] > 1) return;
    float v[5];
    uint16_t s;
    uint32_t sm, tag;
    memcpy(&s, b + 2, 2);
    memcpy(&sm, b + 4, 4);
    memcpy(v, b + 8, 20);
    memcpy(&tag, b + 29, 4);
    bool bad = false;
    for (int j = 0; j < 5; j++) bad |= !isfinite(v[j]) || fabsf(v[j]) > 1e5f;
    if (bad || v[4] < 0 || v[4] > 100) return;
    Peer *p = peer_for(from, now);
    if (!p || (p->has_seq && (int16_t)(s - p->seq) <= 0)) return;
    p->has_seq = true;
    p->seq = s;
    p->heard_ns = now;
    if (!area || tag != area) {
        p->area_ok = false;
        p->area = tag;
        if (p->view.received) {
            p->view = (WildView){0};
            p->wild = (WildSender){0};
        }
        peer_let_go(c, p, "different map");
        memset(&p->play, 0, sizeof p->play);
        p->nsq = 0;
        memset(p->heard_type, 0, sizeof p->heard_type);
        memset(p->due_type, 0, sizeof p->due_type);
        return;
    }
    p->area_ok = true;
    p->area = tag;
    // P2 can append move_front and a versioned body sample. A 33-byte
    // sender only knows speed. Keep that fallback out of interpolation.
    float gait = -1;
    if (n >= 37) memcpy(&gait, b + 33, 4);
    v[4] = gait >= 0 && gait <= 1 ? gait : mf_for(v[4] < 0.08f ? 0 : v[4]);
    int status = playback_push(&p->play, ms, sm, v);
    if (status == SNAP_OLD) return;
    Snap *snap = &p->play.snap[p->play.n_snap - 1];
    if (p->gender != b[28]) peer_let_go(c, p, "new body");
    else if (status == SNAP_CUT) {
        // Keep the skin and outfit across a same-map teleport. Discard
        // only actions tied to the old position.
        throw_peer_release(c, (int)(p - g_peers));
        p->nsq = 0;
        memset(p->heard_type, 0, sizeof p->heard_type);
        memset(p->due_type, 0, sizeof p->due_type);
    }
    int state_size = world_pose_state(b, n);
    if (state_size) {
        n -= state_size;
        receive_state(from, b+n, state_size, now);
    }
    uint16_t held;
    if (world_pose_hand(&held, b, n)) {
        n -= WORLD_HAND_BYTES;
        p->ordered_hand = true;
        if (p->held_item != held || p->held_vis != (held != 0)) p->held_at = snap->ms;
        p->held_item = held;
        p->held_vis = held != 0;
        p->held_seen_ms = ms;
    }
    snap->has_pose = pose_decode(&snap->pose, b, n);
    if (snap->has_pose && ride.type) snap->ride = ride;
    p->gender = b[28];
}

static int encode_outfit(uint8_t *buf, const uint64_t fit[12], int gender) {
    uint16_t mask = 0;
    int n = 5;
    buf[0] = 'O', buf[1] = '1', buf[2] = gender > 0;
    for (int i = 0; i < 12; i++) {
        if (!fit[i] || fit[i] == EMPTY_HASH) continue;
        mask |= 1 << i;
        memcpy(buf + n, &fit[i], 8);
        n += 8;
    }
    memcpy(buf + 3, &mask, 2);
    return n;
}

// These p1 item names come from bin/chara/table/dressup_table_p1.bin.
// Exercise full outfits and hair through O1 without touching the save.
static int test_outfit(uint8_t *buf, int n, int i) {
    static const char *const hair[] = {
        "p1_hrs0015_00_braids_red", "p1_hrs0010_00_perm_white",
        "p1_hrs0003_00_bundle_black", "p1_hrs0002_00_ponytail_orange"
    };
    static const char *const dress[] = {
        "p1_drs0002_00_shinobi_black", "p1_drs0006_00_karate_blue",
        "p1_drs0003_00_western_red", "p1_drs0010_00_bandit_white"
    };
    uint64_t fit[12];
    if (buf[2] || !world_outfit_decode(fit, buf, n, EMPTY_HASH)) return n;
    fit[0] = fnv64(hair[i]);
    fit[4] = fit[5] = fit[6] = EMPTY_HASH;
    fit[7] = fnv64(dress[i]);
    return encode_outfit(buf, fit, 0);
}

// Broadcast one format the whole room can read, including guests whose
// traffic needs relay. New members start with legacy snapshots.
static bool room_supports_compact(uint64_t now) {
    send_rides = wide_party = true;
    uint64_t ids[MAXPEER];
    int count = net_lobby_world_uids(ids, MAXPEER);
    if (!count || count > MAXPEER) return false;
    for (int i = 0; i < count; ++i) {
        int k = 0;
        while (k < MAXPEER && (!g_peers[k].have || g_peers[k].id != ids[i])) ++k;
        if (k == MAXPEER || !g_peers[k].compact_ns || now - g_peers[k].compact_ns > 6000000000ull)
            return false;
        if (!g_peers[k].ride_ns || now - g_peers[k].ride_ns > 6000000000ull) send_rides = false;
        if (!g_peers[k].wide_ns || now - g_peers[k].wide_ns > 6000000000ull) wide_party = false;
    }
    return true;
}

// Offline loopback: 2 follows beside us, 3 exercises four different rigs,
// 4 moves a peer across the player's path and stops it for collision tests.
static void send_world(Cpu *c, int mode, int kind, const uint8_t *data, int n, uint64_t now, uint32_t area, const RidePose *ride) {
    uint8_t compact[NET_WORLD_MAX];
    if (!kind && send_compact && n >= WORLD_POSE_BYTES) {
        int bytes = world_transcode_pose(compact, sizeof compact, data, n, true);
        if (bytes && ride && send_rides) {
            _Static_assert(WORLD_POSE3_BYTES + WORLD_HAND_BYTES + WORLD_STATE_BYTES +
                           RIDE_FIXED + 5*RIDE_JOINTS <= NET_WORLD_MAX, "mounted movement exceeds lobby MTU");
            int full = world_append_ride(compact, sizeof compact, bytes, ride);
            if (full) bytes = full;
        }
        if (bytes) data = compact, n = bytes;
    }
    if (!mode) {
        net_lobby_send_world(kind, data, n);
        return;
    }
    if (mode == 4 && kind == 2) return;
    for (int i = 0; i < (mode == 3 ? TEST_PEERS : 1); i++) {
        uint8_t buf[NET_WORLD_MAX];
        memcpy(buf, data, n);
        if (!kind && mode == 2) world_offset_replay(buf + 8);
        else if (!kind) {
            float pos[3];
            memcpy(pos, buf + 8, 12);
            pos[0] -= 3;
            pos[2] += (i - 1.5f) * 1.5f;
            if (mode == 4) {
                static float obstacle[4];
                static uint64_t map;
                if (map != g_level) {
                    map = g_level;
                    memcpy(obstacle, data + 8, sizeof obstacle);
                    obstacle[0] += sinf(obstacle[3]) * 3;
                    obstacle[2] += cosf(obstacle[3]) * 3;
                }
                memcpy(pos, obstacle, 12);
                extern uint64_t renderer_present_count(void);
                float shift = fminf(3, fmaxf(0, (790.0f - renderer_present_count()) * 0.05f));
                pos[0] += cosf(obstacle[3]) * shift;
                pos[2] -= sinf(obstacle[3]) * shift;
                memcpy(buf + 20, obstacle + 3, 4);
                if (renderer_present_count() >= 900) memset(buf + 29, 0, 4);
                memset(buf + 24, 0, 4);
                n = 33;
            }
            memcpy(buf + 8, pos, 12);
        }
        int len = kind == 1 && mode == 3 ? test_outfit(buf, n, i) : n;
        receive_world(c, i + 1, buf, len, now, area);
    }
}

// Per-frame (camera update): send ours, hear theirs, draw them a little in their past.
static void world_net_tick(Cpu *c) {
    static uint16_t seq;
    static uint64_t sent_ms, outfit_ms, st_ms, level, capability_ms;
    static uint8_t last_pose[WORLD_POSE_BYTES + WORLD_HAND_BYTES];
    static int last_pose_n;
    static char room[6];
    static uint64_t sent_outfit[12];
    static float last_me[3], my_speed;
    static uint64_t last_me_ns;
    float pos[3], yaw;
    bool me_ok = pla_world_player_pos(pos, &yaw);
    uint64_t now = plat_now_ns();
    const NetLobbyInfo *info = net_lobby_active_info();
    bool in_lobby = info && info->type != 2;
    const char *test = ENV("LARECOMP_WORLD_TEST");
    int mode = !info && test ? atoi(test) : 0;
    if (!in_lobby && mode != 2 && mode != 3 && mode != 4) { world_disconnect(c); return; }
    const char *id = in_lobby ? info->id : "test02";
    if (!g_connected || level != g_level || memcmp(room, id, 6)) {
        world_disconnect(c);
        memcpy(room, id, 6);
        level = g_level;
        last_me_ns = sent_ms = st_ms = outfit_ms = capability_ms = 0;
        last_pose_n = 0;
        my_speed = 0;
        g_connected = true;
    }
    if (mode) {
        extern uint64_t renderer_present_count(void);
        if (renderer_present_count() < 650) return;
    }
    uint64_t ms = now / 1000000ull;
    uint32_t area = pla_world_area_tag();
    bool authority = in_lobby && net_lobby_is_host();
    if (field.area != area || field.authority != authority) {
        field_reset(c);
        field.area = area;
        field.authority = authority;
        if (authority && area) {
            WildEntry live[FIELD_ROOTS];
            int count = field_pool(live, ms);
            pthread_mutex_lock(&spawn_lock);
            registry_host = true;
            registry.rng = plat_now_ns();
            for (int i = 0; i < count; ++i) wild_reserve(&registry, live[i], ms, true);
            pthread_mutex_unlock(&spawn_lock);
        }
        field.guest = !authority && (in_lobby || (mode == 2 && ENV("LARECOMP_WILD_TEST")));
        want_wild_camera = (field.guest || field.authority) && area;
        record_wild_actions = area && (field.authority || field.guest);
    }
    pthread_mutex_lock(&render_lock);
    LocalSample sample = local_sample;
    RidePose ride;
    unsigned type = active_ride;
    bool mounted = type && type == local_ride.pose.type && local_ride.frame && g_frame - local_ride.frame <= 6;
    float mount_at[4];
    if (mounted) {
        ride = local_ride.pose;
        memcpy(mount_at, local_ride.at, sizeof mount_at);
    }
    pthread_mutex_unlock(&render_lock);
    // A slow present may take hundreds of ms with no game ticks. The
    // previous pose is still current then. The physics yaw can lag a turn.
    // During loading the first valid palette can still be at the model
    // origin. Wait for the local walking body before advertising a spawn
    // or placing a peer. Ignore a stale pre-warp palette as well.
    // The walking controller can stay behind on the ground. Only accept
    // the saddle transform paired with the current field's active mount.
    mounted = mounted && sample.frame && sample.owner == g_player_owner;
    if (mounted) {
        bool seated = type != 5 && g_frame - sample.frame <= 6 && distance_squared(sample.at, mount_at) < 36;
        memcpy(pos, seated ? sample.at : mount_at, sizeof pos);
        yaw = mount_at[3];
        me_ok = sample.valid = true;
        memcpy(ride.q[0], seated ? sample.orientation : ride.q[1], sizeof ride.q[0]);
        for (int j = 0; j < 3; ++j) ride.offset[j] = (int16_t)lroundf((mount_at[j]-pos[j])*4096);
    } else if (me_ok && sample.frame && sample.owner == g_player_owner && g_frame - sample.frame <= 3 &&
        world_pose_near_body(pos, sample.at)) {
        memcpy(pos, sample.at, sizeof pos);
        yaw = sample.at[3];
    } else {
        // At rest a missing skin update must not alternate between the
        // displayed facing and the collision controller's yaw.
        if (me_ok && sample.frame && sample.valid && sample.owner == g_player_owner &&
            fabsf(pos[0] - sample.at[0]) + fabsf(pos[2] - sample.at[2]) < 0.02f)
            yaw = sample.at[3];
        sample.valid = false;
    }
    if (me_ok) {
        g_me[0] = pos[0], g_me[1] = pos[1], g_me[2] = pos[2], g_me[3] = yaw;
        float dt = last_me_ns ? (float)(now - last_me_ns) * 1e-9f : 0;
        if (dt > 0.02f) {
            float dx = pos[0] - last_me[0], dz = pos[2] - last_me[2], v = sqrtf(dx * dx + dz * dz) / dt;
            my_speed = dt > 0.25f || v > 30 ? 0 : my_speed + (v - my_speed) * (1 - expf(-dt * 22));
            last_me[0] = pos[0], last_me[1] = pos[1], last_me[2] = pos[2], last_me_ns = now;
        } else if (!last_me_ns) last_me[0] = pos[0], last_me[1] = pos[1], last_me[2] = pos[2], last_me_ns = now;
    }
    // One broadcast goes to the entire room. The nearest peer sets
    // the required rate. Always keep a small position/map heartbeat so
    // either side can initiate a return, even after both stopped drawing.
    unsigned interval = mode ? 16 : 200;
    bool same_area = mode != 0;
    for (int i = 0; !mode && me_ok && i < MAXPEER; ++i) {
        Peer *p = &g_peers[i];
        if (!p->have || !p->area_ok || p->area != area || !p->play.n_snap ||
            now - p->heard_ns > 2000000000ull) continue;
        const Snap *last = &p->play.snap[p->play.n_snap - 1];
        same_area = true;
        unsigned rate = world_update_interval(pos, last->p);
        if (rate < interval) interval = rate;
    }
    bool nearby = interval == 16;
    if (nearby && !send_details) sent_ms = outfit_ms = st_ms = 0;
    send_details = nearby;
    party_interval = !same_area ? 0 : nearby ? 33 : interval;
    if (in_lobby && (!capability_ms || ms - capability_ms >= 2000)) {
        static const uint8_t capability[] = {'C','1'};
        net_lobby_send_world(2, capability, sizeof capability);
        // C1 clients only have a datagram-sized expansion buffer.
        static const uint8_t wide[] = {'C','2'};
        net_lobby_send_world(2, wide, sizeof wide);
        static const uint8_t rides[] = {'C','3'};
        net_lobby_send_world(2, rides, sizeof rides);
        if (field.authority) net_lobby_send_world(2, (const uint8_t *)"W06", 3);
        capability_ms = ms;
    }
    send_compact = mode ? mode == 2 : room_supports_compact(now);
    wide_party = send_compact && (mode || wide_party);
    send_rides = send_compact && (mode || send_rides);
    if (mounted && interval < 33) interval = 33;
    if (me_ok && ms - sent_ms >= interval) {
        uint8_t b[WORLD_POSE_BYTES + WORLD_HAND_BYTES + WORLD_STATE_BYTES] = {'P', '2'};
        uint32_t m32 = (uint32_t)ms;
        float v[5] = {pos[0], pos[1], pos[2], yaw, my_speed};
        memcpy(b + 4, &m32, 4), memcpy(b + 8, v, 20);
        b[28] = pla_world_gender() > 0;
        memcpy(b + 29, &area, 4);
        float gait = g_player_gait;
        memcpy(b + 33, &gait, 4);
        _Static_assert(sizeof b <= NET_WORLD_MAX, "pose exceeds lobby limit");
        int len = gait < 0 ? 33 : 37;
        if (sample.valid) {
            b[37] = 1;
            memcpy(b + 38, &sample.pose, sizeof sample.pose);
            len = WORLD_POSE_BYTES;
        }
        const char *loop = mode == 2 ? ENV("LARECOMP_THROW_LOOP") : NULL;
        bool ordered = !mode || (loop && atoi(loop) && !ENV("LARECOMP_HELD_TEST"));
        if (nearby && ordered) {
            uint16_t held = local_held_item();
            if (len == 33) len = 37; // gait -1 invokes the speed fallback
            b[len] = 'H';
            b[len+1] = '2';
            memcpy(b+len+2, &held, 2);
            len += WORLD_HAND_BYTES;
        }
        if (nearby) {
            // Bundle action changes with their exact pose. Separate S1
            // datagrams used to compete with P2 and B3 for the lobby's
            // 100 packets/s budget and miss short-lived transitions.
            static uint32_t sent_seq;
            static uint64_t repeat_ms;
            uint8_t ki[NMIRROR];
            char kt[NMIRROR];
            uint32_t kv[NMIRROR], sq;
            int ns = pla_world_my_state(ki, kt, kv, NMIRROR, &sq);
            // Repeat a fresh edge once for UDP loss. The receiver
            // deduplicates the counter. No extra datagram is needed.
            if (ns && (!st_ms || sq != sent_seq || ms - st_ms >= 500 ||
                       (repeat_ms && ms >= repeat_ms))) {
                repeat_ms = sq != sent_seq && memchr(kt, 'T', ns) ? ms + 55 : 0;
                uint8_t *o = b + len;
                o[0] = 'S'; o[1] = '1';
                memcpy(o+2, &m32, 4);
                o[6] = ns;
                for (int i = 0; i < ns; ++i) {
                    o[7+i*6] = ki[i];
                    o[8+i*6] = kt[i];
                    memcpy(o+9+i*6, &kv[i], 4);
                }
                if (ordered) len += 7 + ns*6;
                else send_world(c, mode, 2, o, 7 + ns*6, now, area, NULL);
                sent_seq = sq;
                st_ms = ms;
            }
        }
        if (mounted || !nearby || !ordered || !sent_ms || my_speed > 0.05f ||
            !world_defer_pose(last_pose, last_pose_n, b, len, ms - sent_ms)) {
            sent_ms = ms;
            seq++;
            memcpy(b+2, &seq, 2);
            last_pose_n = len;
            if (len == sizeof last_pose) memcpy(last_pose, b, sizeof last_pose);
            send_world(c, mode, 0, b, len, now, area, mounted ? &ride : NULL);
        }
    }
    if (me_ok) {  // ('O1': on change, and every second for who joined since)
        uint64_t mine[12];
        if (pla_world_my_outfit(mine) && (!outfit_ms || ms - outfit_ms >= 1000 || memcmp(mine, sent_outfit, sizeof mine))) {
            uint8_t o[WORLD_OUTFIT_BYTES];
            int n = encode_outfit(o, mine, pla_world_gender());
            memcpy(sent_outfit, mine, sizeof mine);
            outfit_ms = ms;
            send_world(c, mode, 1, o, n, now, area, NULL);
        }
    }
    uint8_t b[NET_WORLD_MAX];
    uint64_t from;
    int n;
    while (in_lobby && (n = net_lobby_recv_world(&from, b, sizeof b)) > 0)
        receive_world(c, from, b, n, now, area);
    for (int i = 0; i < MAXPEER; i++) {
        Peer *p = &g_peers[i];
        if (!p->have) continue;
        if (now - p->heard_ns > 5000000000ull) {  // (silent 5 s: gone)
            if (p->own >= 0) peer_let_go(c, p, "went quiet");
            p->have = false;
            continue;
        }
        if (!area || !p->area_ok || p->area != area || !p->play.n_snap || !p->has_outfit) {
            peer_let_go(c, p, "waiting for map or clothing");
            continue;
        }
        playback_draw(&p->play, ms);
        if (!p->play.started) continue;
        static const int ranges[] = {0, 30, 60, 100, 200};
        int limit = ranges[g_settings.mp_player_range];
        float d2 = distance_squared(p->play.tgt, g_me);
        if (limit && me_ok) {
            float boundary = limit + (p->own >= 0 ? 2 : 0);
            if (d2 > boundary * boundary) {
                if (p->own >= 0) peer_let_go(c, p, "player distance");
                continue;
            }
        }
        if (p->own >= 0 && g_own[p->own].state == 0) p->own = -1, p->bound = false, p->retry_ns = now + 500000000ull;  // (gone with a level)
        // Only initial creation needs a fresh local transform. Losing a
        // camera sample must never unbind a visible same-area avatar.
        if (p->own < 0 && me_ok && now >= p->retry_ns) {
            if (d2 < 0.64f * 0.64f) continue; // coincident saves
            int t = take_person(p);
            if (t < 0) {
                // A distant placement may never get a navigator. Create
                // it locally, hidden, then drive only its rendered matrix
                // from the remote transform until contact is possible.
                float staging[3] = {g_me[0] + 2, g_me[1], g_me[2]};
                t = pla_world_new(d2 > CONTACT_OUT*CONTACT_OUT ? staging : p->play.tgt, p->gender, p->outfit, true);
            }
            if (t < 0) p->retry_ns = now + 500000000ull;
            else p->own = t;
        }
        if (p->own < 0) continue;
        if (g_own[p->own].state == 3) {
            person_draw_update(c, p);
            state_apply(c, p);
        }
    }
    field_tick(c, ms, mode, me_ok);
    throw_tick(c, mode, area, ms);
    publish_tags();
}

// ---- dressed people: made with the player's body, wearing their outfit, walked like a player
// (adapted from LZ&A hle/pla_npc.c, MIT: create_hook desc swap, dress_owner)
#define NPC_MODEL_JOB 0x7001ae417cull
#define CREATE_MODEL 0x700142b4a4ull
#define NPC_MODEL_LR 0x7001ae48bcull
#define NPC_ENTITY_CB 0x70018fd9ecull
#define PLAYER_DESC 0x700125eb8cull
#define CC_WARP 0x7001983770ull
#define MOVE_FRONT 0x8416e8de8ea9a1ecull
#define ANIM_SET_FLOAT 0x7001950188ull

static uint64_t gcall4(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    uint64_t sx[32], snzcv = c->nzcv, r;
    __uint128_t sv[32];
    memcpy(sx, c->x, sizeof sx), memcpy(sv, c->v, sizeof sv);
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4;
    guest_call(c, fn);
    r = c->x[0];
    memcpy(c->x, sx, sizeof sx), memcpy(c->v, sv, sizeof sv), c->nzcv = snzcv;
    return r;
}

// ---- held item ('H1') and thrown projectile ('T1') sync across all 4 ThrowableObj classes ----
// PLA 1.1.1 ThrowableObj vtables:
//   0x7004137168  berries / food / bait (e.g. Oran Berry 0x9b; ctor via 0x7001a6ef10)
//   0x7004137538  base throwables / Poké Balls (e.g. 0x6ae; ctor 0x700191385c LR 0x7001cd2e0c)
//   0x700413c548  0x840-byte ball subclass (vt+0xf0 = 0x70019d1f80; LR 0x7001cd2290)
//   0x70041418c8  fourth throwable subclass (ctor via 0x7001a6ef10)
// Every class calls base ctor 0x7001a6ef10 inside spawn body 0x7001ccf1a4, runs setup-complete
// hide via 0x7001a74640(obj, 0) with LR 0x7001cd70b4 (setting obj+0x5b0), and launches via vt+0xf0.
#define THROW_COMP_UPDATE  0x7001a8c2acull
#define THROW_PARAM_BUILD  0x7001a8d454ull
#define THROW_FACTORY      0x7001cd88e4ull
#define THROW_HANDLE_RES   0x7000a64344ull
#define THROW_SPAWN        0x7001ccf1a4ull
#define THROW_BASE_CTOR    0x7001a6ef10ull
#define THROW_VIS          0x7001a74640ull
#define THROW_SETUP_VIS_LR 0x7001cd70b4ull
#define THROW_LAUNCH_BASE  0x7001a748b0ull
#define THROW_LAUNCH_BALL  0x70019d1f80ull
#define THROW_BALL_CALL_LR 0x70019d1fccull
#define THROW_HAND_VIS     0x7001a76b84ull
#define THROW_VT_COMP      0x7004142278ull
#define THROW_VT_BERRY     0x7004137168ull
#define THROW_VT_BASE      0x7004137538ull
#define THROW_VT_BALL      0x700413c548ull
#define THROW_VT_EXTRA     0x70041418c8ull
#define THROW_SETTLE_FRAMES 4
#define THROW_TIMEOUT_FRAMES 90

static bool in_main_text(uint64_t a) { return a >= 0x7000000000ull && a < 0x7004100000ull; }
static bool is_throw_vt(uint64_t vt) {
    return vt == THROW_VT_BERRY || vt == THROW_VT_BASE || vt == THROW_VT_BALL || vt == THROW_VT_EXTRA;
}
// The native action can be recycled as soon as setup completes. Keep the
// wrapper reference, and capture the model while THROW_SPAWN owns the action.
typedef struct {
    uint64_t serial, wrapper, obj, owner, ready, vt;
    uint64_t remote_emitter, emitter_serial;
    bool silent;
    uint16_t item;
} ThrowObject;
static pthread_mutex_t throw_lock = PTHREAD_MUTEX_INITIALIZER;
static float throw_listener[3];
static ThrowObject g_throw_objmap[64];
static uint64_t g_throw_serial;
static _Atomic uint64_t g_throw_comp;
static uint8_t *g_throw_scratch;
static __thread uint64_t t_spawn_obj;
static __thread bool t_inject_throw;
static struct {
    uint64_t held_obj, released_ms;
    uint16_t item;
    uint8_t launch[WORLD_THROW_BYTES];
    bool pending;
    uint64_t ball, ball_serial, ball_begin, ball_sent;
    float ball_pos[3];
} g_local_throw;
static struct {
    uint64_t ms;
    uint32_t area;
    uint16_t item;
    bool visible, repeat_hide;
} g_sent_held;

static uint16_t local_held_item(void) {
    pthread_mutex_lock(&throw_lock);
    uint16_t item = g_local_throw.held_obj ? g_local_throw.item : 0;
    pthread_mutex_unlock(&throw_lock);
    return item;
}

static ThrowObject *throw_find_locked(uint64_t obj) {
    for (int i = 0; i < 64 && i < g_throw_serial; ++i) {
        ThrowObject *o = &g_throw_objmap[(g_throw_serial - 1 - i) % 64];
        if (o->obj == obj) return o;
    }
    return NULL;
}

// Balance the intrusive reference returned by THROW_FACTORY.
static void release_rc_obj(Cpu *c, uint64_t obj) {
    if (!in_heap(obj)) return;
    uint64_t rc = *(const uint64_t *)(uintptr_t)(obj + 0x58);
    if (!in_heap(rc)) return;
    if (__sync_sub_and_fetch((uint32_t *)(uintptr_t)(rc + 0xc), 1) == 0) {
        *(uint64_t *)(uintptr_t)(rc + 0x18) = 0;
        uint64_t vt = *(const uint64_t *)(uintptr_t)obj;
        uint64_t dtor = in_heap(vt) ? *(const uint64_t *)(uintptr_t)(vt + 0x20) : 0;
        if (in_main_text(dtor)) gcall(c, dtor, obj, 0, 0, 0);
    }
}
static void set_voice_gender(Cpu *c, Own *o) {
    if (o->voice_set || !in_heap(o->owner) || *(const uint64_t *)(uintptr_t)o->owner != MODEL_OBJ_VTABLE) return;
    const uint64_t *b = *(const uint64_t **)(uintptr_t)(o->owner + 0x1d8);
    const uint64_t *e = *(const uint64_t **)(uintptr_t)(o->owner + 0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e - b > 256) return;
    for (const uint64_t *q = b; q < e; q++) {
        uint64_t cp = *q - 0x48;
        if (!in_heap(cp)) continue;
        uint64_t cvt = *(const uint64_t *)(uintptr_t)cp;
        if (cvt != 0x7004175588ull && cvt != 0x7004174fc8ull) continue;
        uint64_t fn = *(const uint64_t *)(uintptr_t)(cvt + 0xf0);
        if (!in_main_text(fn)) continue;
        static uint64_t *s_sw;
        if (!s_sw) s_sw = hle_alloc(128);
        // Group: "PL_EFV_SEX" (exact descriptors matching game code at 0x70024b5940).
        s_sw[0] = 0xca6caa8468bf0702ull;
        s_sw[1] = 0x700383e70aull;
        s_sw[2] = 10;
        s_sw[3] = 0;
        // State: "MALE" (0) or "FEMALE" (1).
        if (o->gender) {
            s_sw[4] = 0x8fc0cf3213e90db9ull;
            s_sw[5] = 0x70037e2d53ull;
            s_sw[6] = 6;
        } else {
            s_sw[4] = 0x51987091ba82b5d0ull;
            s_sw[5] = 0x70038655f0ull;
            s_sw[6] = 4;
        }
        s_sw[7] = 0;
        gcall(c, fn, cp, (uint64_t)(uintptr_t)&s_sw[0], (uint64_t)(uintptr_t)&s_sw[4], 0);
        o->voice_set = 1;
        LOG("[world] mpplayer_%d: voice gender switch PL_EFV_SEX=%s (sc=%llx vt=%llx fn=%llx)\n",
            o->k, o->gender ? "FEMALE" : "MALE", (unsigned long long)cp,
            (unsigned long long)cvt, (unsigned long long)fn);
        return;
    }
}

static uint64_t throw_spawn_factory(Cpu *c, uint16_t item) {
    uint64_t comp = g_throw_comp;
    if (!in_heap(comp) || *(const uint64_t *)(uintptr_t)comp != THROW_VT_COMP) return 0;
    if (!g_throw_scratch) g_throw_scratch = hle_alloc(0x260);
    if (!g_throw_scratch) return 0;
    uint32_t sv714, z = 0;
    uint8_t sv718, sv724, one = 1;
    uint64_t sv71c, enc = 0x0000000100000000ull | item;
    memcpy(&sv714, (const void *)(uintptr_t)(comp + 0x714), 4);
    memcpy(&sv718, (const void *)(uintptr_t)(comp + 0x718), 1);
    memcpy(&sv71c, (const void *)(uintptr_t)(comp + 0x71c), 8);
    memcpy(&sv724, (const void *)(uintptr_t)(comp + 0x724), 1);
    memcpy((void *)(uintptr_t)(comp + 0x714), &z, 4);
    memcpy((void *)(uintptr_t)(comp + 0x718), &one, 1);
    memcpy((void *)(uintptr_t)(comp + 0x71c), &enc, 8);
    memcpy((void *)(uintptr_t)(comp + 0x724), &one, 1);
    // Guest-visible scratch is only used on the camera thread.
    uint8_t *s_param = g_throw_scratch, *s_payload = s_param + 0x1c0;
    uint8_t *s_h16 = s_param + 0x1d0, *s_ctx = s_param + 0x1e0;
    uint64_t *s_out = (uint64_t *)(s_param + 0x200);
    memset(s_param, 0, 0x1c0);
    memset(s_payload, 0, 0x10);
    uint64_t ok = gcall4(c, THROW_PARAM_BUILD, comp, (uint64_t)(uintptr_t)s_param,
                         (uint64_t)(uintptr_t)s_payload, 1, 0);
    memcpy((void *)(uintptr_t)(comp + 0x714), &sv714, 4);
    memcpy((void *)(uintptr_t)(comp + 0x718), &sv718, 1);
    memcpy((void *)(uintptr_t)(comp + 0x71c), &sv71c, 8);
    memcpy((void *)(uintptr_t)(comp + 0x724), &sv724, 1);
    if (!(ok & 1)) return 0;
    memset(s_h16, 0, 0x10);
    gcall(c, THROW_HANDLE_RES, (uint64_t)(uintptr_t)s_h16, comp + 0x230, 0, 0);
    memcpy(s_ctx, (const void *)(uintptr_t)(comp + 8), 8);
    memcpy(s_ctx + 8, s_h16, 16);
    memset(s_ctx + 24, 0, 8);
    *s_out = 0;
    gcall(c, THROW_FACTORY, (uint64_t)(uintptr_t)s_ctx, (uint64_t)(uintptr_t)s_param, 0,
          (uint64_t)(uintptr_t)s_out);
    uint64_t wrapper = *s_out;
    if (ENV("LARECOMP_WORLD_TEST"))
        LOG("[throw] factory item=%x comp=%llx ok=%llx wr=%llx\n", item, (unsigned long long)comp,
            (unsigned long long)ok, (unsigned long long)wrapper);
    return in_heap(wrapper) ? wrapper : 0;
}

// The held mesh and the native projectile have different owners. The
// trail starts inside Launch, before the first physics step. Without a
// hand attachment the factory leaves the projectile at the map origin.
// Seed its first transform and previous position from the sender's wrist.
static void throw_seed_origin(uint64_t obj, const uint8_t *traj) {
    uint64_t ref = *(const uint64_t *)(obj + 0x1a8);
    if (!in_heap(ref)) return;
    uint64_t root = *(const uint64_t *)(ref + 0x18) - 0x50;
    if (!in_heap(root) || *(const uint64_t *)root != MODEL_OBJ_VTABLE ||
        *(const uint64_t *)(root + 0x58) != ref) return;
    // Never put a world position into a parent-relative attachment.
    if (*(const uint64_t *)(root + 0x260) || *(const uint64_t *)(root + 0x270)) return;
    memcpy((void *)(root + 0xd0), traj, 12);
    *(uint8_t *)(root + 0xe0) = 1;
    memcpy((void *)(obj + 0x620), traj, 12);
}

static bool throw_launch_obj(Cpu *c, uint64_t obj, const uint8_t traj[WORLD_THROW_TRAJ_BYTES]) {
    if (!in_heap(obj)) return false;
    uint64_t vt = *(const uint64_t *)(uintptr_t)obj;
    if (!is_throw_vt(vt)) return false;
    uint64_t fn = *(const uint64_t *)(uintptr_t)(vt + 0xf0);
    if (fn != THROW_LAUNCH_BASE && fn != THROW_LAUNCH_BALL) return false;
    if (!g_throw_scratch) return false;
    uint8_t *s_tb = g_throw_scratch + 0x210;
    memcpy(s_tb, traj, WORLD_THROW_TRAJ_BYTES);
    throw_seed_origin(obj, traj);
    t_inject_throw = true;
    gcall(c, fn, obj, (uint64_t)(uintptr_t)s_tb, 0, 0);
    t_inject_throw = false;
    return true;
}

static void throw_clear_held_binding(Peer *p) {
    if (p->own < 0 || p->own >= NOWN) return;
    RenderBinding *r = &g_render[p->own];
    pthread_mutex_lock(&render_lock);
    if (r->held_owner == p->spawn_owner) {
        r->held_owner = 0;
        r->flying = false;
    }
    pthread_mutex_unlock(&render_lock);
}

// 0x1a76b84 controls the held mesh via the alpha handle at obj+0x350.
// It toggles mask 0x2000 and updates ObjectAlpha AND the render passes.
// THROW_VIS controls a different part of the projectile setup.
static bool throw_ready(const Peer *p) {
    return in_heap(p->spawn_obj) && is_throw_vt(p->spawn_vt) &&
           *(const uint64_t *)(uintptr_t)p->spawn_obj == p->spawn_vt;
}

static void throw_show(Cpu *c, Peer *p, bool show) {
    if (p->shown == show || !throw_ready(p)) return;
    if (show && p->own >= 0) g_render[p->own].held_owner = p->spawn_owner;
    gcall(c, THROW_HAND_VIS, p->spawn_obj, show, 0, 0);
    if (!show) throw_clear_held_binding(p);
    p->shown = show;
    if (ENV("LARECOMP_WORLD_TEST"))
        LOG("[throw] peer=%d item=%x hand=%d obj=%llx\n", p->own, p->spawn_item, show,
            (unsigned long long)p->spawn_obj);
}

static void throw_drop_wrapper(Cpu *c, Peer *p) {
    throw_clear_held_binding(p);
    if (p->spawn_wrapper) release_rc_obj(c, p->spawn_wrapper);
    p->spawn_wrapper = p->spawn_obj = p->spawn_owner = p->spawn_vt = 0;
    p->spawn_item = 0;
    p->shown = false;
}

// Field partners use the model job's display descriptor. Never create a
// Buddy gameplay controller or bind a visitor to the receiver's party.
#define PARTNER_MODEL 0x7001c39894ull
#define PARTNER_MODEL_LR 0x7001c94470ull
#define FIELD_OBJECT 0x7001745684ull
#define FIELD_ITEM_LR 0x7001ccf468ull
typedef struct {
    uint64_t root, serial, level;
    WorldPartner mon;
    bool launched;
} PartnerSource;
static struct {
    uint64_t manager, level, alloc, template_level;
    uint64_t params[26];
    PartnerSource sources[WORLD_PARTNERS];
    int selected;
} partners;
static uint64_t last_partners_ms;
static unsigned partner_turn;
static _Atomic uint64_t source_parents[WORLD_PARTNERS];
static RigState source_poses[WORLD_PARTNERS];
static RigActivity source_activity[WORLD_PARTNERS];
static RigCursor source_cursor[WORLD_PARTNERS];
typedef struct {
    _Atomic uint64_t parent, skin;
    RigState pose;
} PartnerRender;
static PartnerRender partner_render[MAXPEER][WORLD_PARTNERS];
static __thread bool t_buddy_job, t_field_job;
static struct {
    PartnerSource source;
    uint32_t id;
    uint64_t slot, seed;
    uint8_t level;
    uint8_t move, action, played;
    bool negative_turn;
    uint64_t fired;
} field_roots[FIELD_ROOTS];

#define WILD_ANIM 0x7004147c18ull
#define WILD_MOVE_HASH 0xd5eb2f99669eefd4ull
#define WILD_TURN_HASH 0x4c11a2e6098d711aull
#define WILD_STOP_TRIGGER 0x9b1d549e1d27ef2aull
#define WILD_TURN_TRIGGER 0xc3cae0886d818461ull
static __thread bool applying_wild;
static void wild_play(Cpu *c, uint64_t anim, uint8_t move, unsigned action);
static uint32_t field_next_id;
static __thread uint64_t wild_params;

// PLA 1.1.1 roaming field job. At stage zero the game has selected its
// local placement, but has not yet created the individual, controller or
// model. A zero result asks the native job scheduler to retry next tick.
// Never use the party builder, a synthetic collision proxy or save edits.
static int wild_start_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    uint64_t job = c->x[0];
    if (g_game_is_la || !g_connected || c->x[30] != 0x7000ace34cull ||
        !in_heap(job) || *(const uint32_t *)(job+0x880)) return 0;
    uint64_t arg = *(const uint64_t *)(job+0x820);
    if (!in_heap(arg) || *(const uint64_t *)arg != 0x70041518a0ull ||
        *(const uint32_t *)(arg+0x178) != 0x8000) return 0;
    uint64_t slot = *(const uint64_t *)(arg+0xa8);
    if (!slot || slot != *(const uint64_t *)(arg+0x170)) return 0;
    float *pos = (float *)(arg+0x70);
    const float *rot = (const float *)(arg+0x80);
    WildEntry hint = {.slot=slot, .seed=*(const uint64_t *)(arg+0xb8),
        .level=*(const uint8_t *)(arg+0xe8), .mon={.scale=1,
        .species=*(const uint16_t *)(arg+0xe0), .form=*(const uint8_t *)(arg+0xe4)}};
    memcpy(hint.mon.at, pos, 12);
    hint.mon.at[3] = remainderf(2*atan2f(rot[1], rot[3]), 6.2831853f);
    if (!wild_spawn_valid(&hint)) return 0;
    uint64_t ms = plat_now_ns()/1000000ull;
    pthread_mutex_lock(&spawn_lock);
    bool controlled = host_spawns && approved_level == g_level;
    const WildEntry *match = controlled ? wild_placement(&approved, slot, ms) : NULL;
    if (registry_host && approved_level == g_level) {
        WildSlot *existing = wild_lookup(&registry, slot);
        WildSlot *s = wild_reserve(&registry, hint, ms, true);
        // Leave untouched native rotations alone on first registration.
        if (existing && s) match = &s->entry;
    }
    WildEntry entry = match ? *match : (WildEntry){0};
    if (controlled) wild_request(&spawn_queue, &hint, match != NULL, ms);
    bool defer = controlled && !match;
    pthread_mutex_unlock(&spawn_lock);
    if (!entry.id) {
        if (!defer) return 0;
        c->x[0] = 0;
        return 1;
    }
    // The native slot still determines the terrain, region and encounter
    // class. Reject implausible coordinates and unsupported form changes.
    if (!(wild_distance(entry.mon.at, pos) <= 60*60) ||
        entry.mon.form != *(const uint16_t *)(arg+0xe4)) return 0;
    memcpy((void *)(arg+0xb8), &entry.seed, 8);
    memcpy((void *)(arg+0xe0), &entry.mon.species, 2);
    *(uint8_t *)(arg+0xe8) = entry.level;
    memcpy(pos, entry.mon.at, 12);
    float q[4] = {0, sinf(entry.mon.at[3]*.5f), 0, cosf(entry.mon.at[3]*.5f)};
    memcpy((void *)(arg+0x80), q, sizeof q);
    return 0;
}
static uint64_t *partner_mem;

// Match the generation as well as the address. PLA recycles the selected
// model's storage on both party switches and recalls.

static bool partner_alive(uint64_t root, uint64_t serial) {
    return in_heap(root) && *(const uint64_t *)root == MODEL_OBJ_VTABLE &&
           *(const uint64_t *)(root + 0x60) == serial;
}

// PLA 1.1.1 preloads five special models per field. Their saddles and
// skeletons differ from ordinary party members, even for the same species.
// Keep a native descriptor copy without the local parent and load a
// render-only instance on demand. No ride controller or save state is shared.
#define RIDE_CALLBACK 0x7002604fc0ull
#define LOAD_MODEL 0x7001252900ull
#define RIDE_TOKEN 0x5249444500000000ull
typedef struct {
    uint64_t desc, alloc, args[2];
    _Atomic uint64_t parent, level, root;
} RideAsset;
static RideAsset ride_assets[RIDE_TYPES+1];
typedef struct {
    uint64_t ticket, request, level, serial, retry, ready, glow;
    bool summon;
    uint64_t glow_start, wake, splash;
    WaterRide water;
    bool double_jump, airborne;
    _Atomic uint64_t skin;
    unsigned type;
    RigState pose;
} RideModel;
static RideModel mounts[MAXPEER];
static uint32_t ride_serial;
static uint64_t *ride_mem;
static _Atomic uint64_t ride_manager;

static void ride_template(Cpu *c) {
    static const char *const names[] = {NULL, "pm1001_00_00", "pm1006_11_41", "pm1007_00_00",
                                       "pm0628_00_41", "pm1003_00_41"};
    const uint64_t *d = (const uint64_t *)c->x[3];
    if (!guest_ptr((uintptr_t)d) || !guest_ptr(d[0]) || !guest_ptr(c->x[2])) return;
    const char *path = *(const char **)(d[0]+16);
    if (!guest_ptr((uintptr_t)path)) return;
    unsigned type = 1;
    while (type <= RIDE_TYPES && !strstr(path, names[type])) ++type;
    if (type > RIDE_TYPES || !in_heap(d[36])) return;
    uint64_t root = *(const uint64_t *)(d[36]+0x18)-0x50;
    if (!in_heap(root) || *(const uint64_t *)(root+0x58) != d[36]) return;
    RideAsset *asset = &ride_assets[type];
    if (!asset->desc) asset->desc = (uint64_t)hle_alloc(0x400);
    if (!asset->desc) return;
    uint64_t *copy = (uint64_t *)(asset->desc+0x200);
    memcpy(copy, d, 0x1f0);
    copy[36] = copy[37] = copy[38] = 0; // optional parent weak reference and flag
    if (asset->alloc) gcall(c, 0x7000a17558ull, asset->desc, 0, 0, 0);
    gcall(c, 0x70009fadb8ull, asset->desc, (uint64_t)copy, 0, 0);
    asset->alloc = c->x[1];
    asset->root = root;
    asset->parent = d[36];
    memcpy(asset->args, (void *)c->x[2], sizeof asset->args);
    asset->level = g_level;
}

// Dispose the descriptor while the original field allocator is still live.
// A later visit to the map can reuse these addresses with a new generation.
static int ride_root_destroy(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_game_is_la || !c->x[0]) return 0;
    for (int i = 1; i <= RIDE_TYPES; ++i) {
        RideAsset *asset = &ride_assets[i];
        if (asset->root != c->x[0]) continue;
        asset->level = asset->root = asset->parent = 0;
        asset->alloc = 0;
        gcall(c, 0x7000a17558ull, asset->desc, 0, 0, 0);
        break;
    }
    return 0;
}

// The native completion closure owns its result. Consume only our own
// tickets, including stale completions after switching rides or maps.
static int ride_job(Cpu *c, uint64_t addr) {
    if (g_game_is_la) return 0;
    if (addr == LOAD_MODEL) {
        if (c->x[30] == 0x70025d8614ull) ride_manager = c->x[0];
        return 0;
    }
    if (!in_heap(c->x[0]) || !in_heap(c->x[1])) return 0;
    uint64_t ticket = *(const uint64_t *)c->x[0];
    if ((ticket & 0xffffffff00000000ull) != RIDE_TOKEN) return 0;
    uint64_t *result = (uint64_t *)c->x[1], job = *result;
    *result = 0;
    uint64_t skin = in_heap(job) ? *(const uint64_t *)(job+0x68) : 0;
    if (in_heap(skin) && *(const uint64_t *)skin == MODEL_OBJ_VTABLE) {
        uint64_t rc = *(const uint64_t *)(skin+0x58);
        if (in_heap(rc) && *(const uint64_t *)(rc+0x18) == skin+0x50) {
            gcall(c, 0x7002954690ull, skin, 0, 0, 0);
            pthread_mutex_lock(&render_lock);
            for (int i = 0; i < MAXPEER; ++i) {
                RideModel *model = &mounts[i];
                if (model->ticket != ticket || model->ready) continue;
                __sync_add_and_fetch((uint32_t *)(rc+12), 1);
                model->ready = skin;
                break;
            }
            pthread_mutex_unlock(&render_lock);
        }
    }
    release_rc_obj(c, job);
    return 1;
}

static void ride_request(Cpu *c, RideModel *model, unsigned type, uint64_t ms) {
    RideAsset *asset = &ride_assets[type];
    uint64_t manager = ride_manager;
    uint64_t root = asset->root, parent = asset->parent;
    if (!root || !parent || *(const uint64_t *)(parent+0x18) != root+0x50) return;
    if (asset->level != g_level || !in_heap(manager) || !in_heap(asset->alloc)) return;
    const uint64_t *slot = *(const uint64_t *const *)0x700427a788ull;
    if (!in_heap((uintptr_t)slot) || !in_heap(*slot)) return;
    uint64_t service = *slot;
    if (!ride_mem) ride_mem = hle_alloc(0x340);
    uint64_t *mem = ride_mem;
    if (!mem) return;
    memset(mem, 0, 0x100);
    memcpy(mem, asset->args, sizeof asset->args);
    uint64_t job = gcall4(c, CREATE_MODEL, 0, asset->alloc, (uint64_t)mem, asset->desc, 0);
    if (!in_heap(job)) return;
    uint64_t rc = *(const uint64_t *)(job+0x58);
    __sync_add_and_fetch((uint32_t *)(rc+12), 1);
    // The ride loader transfers a scene-service weak reference into the job.
    gcall(c, 0x7001d65a40ull, service, 0, 0, (uint64_t)(mem+12));
    gcall(c, 0x700125ad58ull, job+0x268, (uint64_t)(mem+12), 0, 0);
    mem[2] = job;
    // The game's single-word callback closure copies the ticket by value.
    mem[3] = RIDE_CALLBACK;
    mem[4] = 0x7002606574ull;
    mem[5] = 0x7002606578ull;
    mem[6] = 0x7002606584ull;
    pthread_mutex_lock(&render_lock);
    mem[7] = model->ticket = RIDE_TOKEN | ++ride_serial;
    model->type = type;
    model->level = g_level;
    model->retry = ms + 3000;
    pthread_mutex_unlock(&render_lock);
    uint64_t save = c->x[8];
    c->x[8] = (uint64_t)(mem+10);
    gcall4(c, LOAD_MODEL, manager, 0, (uint64_t)(mem+2), (uint64_t)(mem+3), 0);
    c->x[8] = save;
    model->request = mem[10];
    release_rc_obj(c, mem[2]);
}

// Native ride_change writes OverrideRimColor and OverrideRimPower via
// 0x70009e6804. Resolve the receiver's dressed model for both setters.
static uint64_t *ride_rim_args;
// A detached ride has the model component directly, without an NPC
// alpha wrapper. Follow the same two material setters as 0x70009e6804.
static void mount_rim(Cpu *c, uint64_t model, uint64_t *mem) {
    int count = *(const int *)(model+0x270);
    if (count < 1 || count > 128) return;
    uint64_t *key = mem, *empty = mem+4;
    empty[0] = EMPTY_HASH;
    empty[1] = 0x7003896322ull;
    empty[2] = empty[3] = key[3] = 0;
    key[2] = 31;
    for (int i = 0; i < count; ++i) {
        uint64_t label = gcall(c, 0x700299b354ull, model, i, 0, 0);
        if (!guest_ptr(label)) continue;
        uint64_t handle = gcall(c, 0x700299b144ull, model, label, 0, 0);
        if (!guest_ptr(handle)) continue;
        uint64_t material = *(const uint64_t *)handle;
        if (!in_heap(material)) continue;
        key[0] = 0x1eb774d1eef8fbe2ull;
        key[1] = 0x70039835a8ull;
        gcall4(c, 0x7002a39cb4ull, material, (uintptr_t)key, (uintptr_t)(mem+64), (uintptr_t)empty, 0);
        key[0] = 0xc48fa98e41e54f54ull;
        key[1] = 0x70039835c8ull;
        gcall4(c, 0x7002a39e1cull, material, (uintptr_t)key, (uintptr_t)(mem+66), (uintptr_t)empty, 0);
    }
}

static void ride_rim(Cpu *c, uint64_t owner, float intensity) {
    if (!in_heap(owner) || *(const uint64_t *)owner != MODEL_OBJ_VTABLE) return;
    const uint64_t *b = *(const uint64_t **)(owner+0x1d8);
    const uint64_t *e = *(const uint64_t **)(owner+0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e-b > 256) return;
    for (; b != e; ++b) {
        uint64_t cp = *b-0x48;
        if (!in_heap(cp)) continue;
        uint64_t vt = *(const uint64_t *)cp;
        if (vt != 0x7004145c70ull && vt != 0x70041805e8ull) continue;
        uint64_t ref = *(const uint64_t *)(cp+0x58);
        if (!in_heap(ref) || *(const uint64_t *)(ref+0x18) != cp+0x50) continue;
        if (!ride_rim_args) ride_rim_args = hle_alloc(0x220);
        if (!ride_rim_args) return;
        // The trainer's alpha component references the dressed model.
        // Resolve it directly, just as ApplyAlpha does, instead of passing
        // the alpha handle where ride_change expects its own wrapper.
        if (vt == 0x7004145c70ull) {
            uint64_t model_ref = *(const uint64_t *)(cp+0x1f0);
            if (!in_heap(model_ref)) continue;
            cp = *(const uint64_t *)(model_ref+0x18)-0x50;
            if (!in_heap(cp) || *(const uint64_t *)(cp+0x58) != model_ref) continue;
            if (*(const uint64_t *)cp != 0x70041805e8ull) continue;
        }
        float values[8] = {3*intensity, 3*intensity, 2*intensity, intensity, 1.5f-.8f*intensity};
        memcpy(ride_rim_args+64, values, sizeof values);
        mount_rim(c, cp, ride_rim_args);
        return;
    }
}

static void ride_drop(Cpu *c, int i) {
    RideModel *model = &mounts[i];
    pthread_mutex_lock(&render_lock);
    uint64_t skin = model->skin, request = model->request, ready = model->ready;
    model->glow_start = 0;
    bool current = model->level == g_level;
    model->skin = model->ready = model->request = model->ticket = model->type = 0;
    uint64_t wake = model->wake, splash = model->splash;
    model->glow = model->wake = model->splash = 0;
    model->water = (WaterRide){0};
    model->double_jump = model->airborne = false;
    model->summon = false;
    pthread_mutex_unlock(&render_lock);
    if (!current) return;
    if (partner_alive(skin, model->serial)) {
        if (wake) gcall(c, 0x7002b91f14ull, wake, 0, 0, 0);
        if (splash) gcall(c, 0x7002b91f14ull, splash, 0, 0, 0);
        release_rc_obj(c, skin);
    }
    if (ready) release_rc_obj(c, ready);
    if (request) release_rc_obj(c, request);
}

static bool partner_fx_ready(uint64_t fx);
static uint64_t character_emitter(uint64_t owner);
static void partner_post(Cpu *c, uint64_t emitter, const char *event);

// The five native ride loaders resolve the same field resource before
// the play call at 0x70025350e0. Bind our copy to the detached ride,
// never to the receiver's own ride controller or the parked trainer.
static uint64_t ride_effect(Cpu *c, uint64_t skin, uint64_t key) {
    uint64_t *io = ride_mem + 16;
    io[0] = key;
    io[1] = skin;
    io[2] = 0;
    gcall(c, 0x70025b7758ull, (uintptr_t)io, (uintptr_t)(io+1), 1, (uintptr_t)(io+2));
    uint64_t fx = io[2];
    if (!in_heap(fx)) return 0;
    gcall(c, 0x7002b90b3cull, fx, 0, 0, 0);
    release_rc_obj(c, fx); // the detached skin owns the component
    return fx;
}

// 1.1.1 AudioEmitter output volume passes s0 and the registered object
// at +430 to Wwise, listener = -1. Never change the global game mix.
static void peer_volume(Cpu *c, PeerSource *s, uint64_t emitter, float gain) {
    if (!in_heap(emitter)) return;
    uint64_t vt = *(const uint64_t *)emitter;
    if (vt != 0x7004175588ull && vt != 0x7004174fc8ull) return;
    uint64_t serial = *(const uint64_t *)(emitter+0x60);
    uint64_t object = *(const uint64_t *)(emitter+0x430);
    if (s->emitter == emitter && s->serial == serial && s->object == object && s->gain == gain) return;
    if (*(const uint8_t *)(emitter+0x32c)) return;
    uint64_t fn = 0x700280ceb8ull, arg = emitter;
    if (!dispatch_lookup(fn)) {
        fn = 0x7002d76cd0ull;
        if (!dispatch_lookup(fn) || !object || object == UINT64_MAX) return;
        arg = object;
    }
    __uint128_t saved = c->v[0];
    memcpy(&c->v[0], &gain, sizeof gain);
    bool applied = gcall(c, fn, arg, UINT64_MAX, 0, 0) != 0;
    c->v[0] = saved;
    if (applied) {
        object = *(const uint64_t *)(emitter+0x430);
        *s = (PeerSource){emitter, serial, object, gain};
    }
}

static float peer_gain_at(const float at[3]) {
    return roundf(world_audio_gain(g_me, at)*255)/255;
}

static void projectile_gain(Cpu *c, PeerAudio *mix, int k) {
    PeerSource *s = &mix->projectiles[k].source;
    if (!s->emitter) return;
    uint64_t owner = mix->projectiles[k].owner;
    if (!partner_alive(owner, mix->projectiles[k].serial) ||
        *(const uint64_t *)(s->emitter+0x60) != s->serial ||
        *(const uint64_t *)(s->emitter+0x430) != s->object) {
        *s = (PeerSource){0};
        return;
    }
    float gain = mix->gain;
    // Held props can have a parked physical transform. Only use their
    // own location once the native launch has taken over.
    if (mix->projectiles[k].released)
        gain = fminf(gain, peer_gain_at((const float *)(owner+0xa0)));
    peer_volume(c, s, s->emitter, gain);
}

static void peer_audio_tick(Cpu *c, Peer *p, uint64_t trainer) {
    PeerAudio *mix = &p->audio;
    mix->gain = peer_gain_at(p->play.tgt);
    uint64_t emitter = character_emitter(trainer);
    if (mix->trainer.emitter != emitter) mix->trainer = (PeerSource){0};
    peer_volume(c, &mix->trainer, emitter, mix->gain);
    for (int k = 0; k < 8; ++k) projectile_gain(c, mix, k);
}

static void ride_cue(Cpu *c, Peer *p, RideModel *m, const char *event) {
    if (!event || !m->skin || p->audio.gain <= 0 || !partner_alive(m->skin,m->serial)) return;
    uint64_t emitter = character_emitter(m->skin);
    if (!emitter) emitter = p->audio.trainer.emitter;
    if (emitter) partner_post(c,emitter,event);
}

static void water_effects(Cpu *c, Peer *p, RideModel *m, const float at[3], uint64_t ms) {
    int actions = water_motion(&m->water, at, ms);
    if (m->double_jump) ride_cue(c,p,m,"PLAY_PM_RIDE_SURFING_2NDJUMP_RND");
    else if (actions & WATER_JUMP) ride_cue(c,p,m,"PLAY_PM_RIDE_SURFING_JUMP_RND");
    if ((actions & WAKE_OFF) && m->wake) gcall(c, 0x7002b91f14ull, m->wake, 0, 0, 0);
    if ((actions & WAKE_ON) && partner_fx_ready(m->wake))
        gcall(c, 0x7002b90b50ull, m->wake, 1, 0, 0);
    if ((m->double_jump || (actions & WATER_JUMP)) && partner_fx_ready(m->splash)) {
        // Both native jump functions read only the +318 weak handle.
        // They choose the correct attachment and perform descriptor cleanup.
        ride_mem[0x318/8] = *(const uint64_t *)(m->splash+0x58);
        gcall(c, m->double_jump ? 0x70025314b8ull : 0x7002531354ull, (uintptr_t)ride_mem, 0, 0, 0);
    }
    if ((actions || m->double_jump) && ENV("LARECOMP_WORLD_TEST"))
        LOG("[ride] water actions=%u second=%d ready=%d/%d\n", actions, m->double_jump,
            partner_fx_ready(m->wake), partner_fx_ready(m->splash));
    m->double_jump = false;
}

static void ride_summon(Cpu *c, RideModel *model, uint64_t trainer, const float at[3]) {
    if (!model->summon) return;
    if (!model->glow) { model->summon = false; return; }
    // A component can exist before its effect resource is resolved.
    // The guest play function unconditionally dereferences both objects.
    if (!partner_fx_ready(model->glow)) return;
    model->summon = false;
    gcall(c, 0x7002b90b50ull, model->glow, 1, 0, 0);
    if (ENV("LARECOMP_WORLD_TEST")) LOG("[ride] summon %u\n", model->type);
    if (!world_audible(g_me, at, 32)) return;
    static const char *const cries[] = {NULL, "PLAY_PV_RD_899_00", "PLAY_PV_RD_902_00",
        "PLAY_PV_RD_901_00", "PLAY_PV_RD_628_00", "PLAY_PV_RD_903_00"};
    uint64_t emitter = character_emitter(model->skin);
    if (!emitter) emitter = character_emitter(trainer);
    if (emitter) partner_post(c, emitter, cries[model->type]);
}

static void ride_update(Cpu *c, Peer *p, uint64_t ms) {
    int i = (int)(p-g_peers);
    RideModel *model = &mounts[i];
    Playback *play = &p->play;
    const RidePose *a = &play->snap[play->ride_a].ride, *b = &play->snap[play->ride_b].ride;
    if (model->type && (model->type != a->type || model->level != g_level ||
        (model->skin && !partner_alive(model->skin, model->serial)))) ride_drop(c, i);
    uint64_t trainer = g_own[p->own].owner;
    if (p->displayed_ride != a->type) {
        p->displayed_ride = a->type;
        p->rider_flash = ms;
        p->flash_elapsed = 0;
        if (a->type && p->audio.gain > 0 && p->audio.trainer.emitter)
            partner_post(c, p->audio.trainer.emitter, "PLAY_SE_HA_SYS_FUE_RIDE");
    }
    if (world_ride_pending(play)) {
        p->rider_flash = ms;
        p->flash_elapsed = 0;
    }
    if (p->rider_flash) {
        // Asset loading can take longer than the entire flash. Count
        // displayed time and keep the peak until the mount is ready.
        uint64_t dt = ms-p->rider_flash;
        p->rider_flash = ms;
        p->flash_elapsed += dt > 40 ? 40 : (unsigned)dt;
        float light = world_rider_glow(p->flash_elapsed, a->type && !model->skin);
        ride_rim(c, trainer, light);
        if (!light) p->rider_flash = 0;
    }
    if (!a->type) return;
    if (!model->skin) {
        pthread_mutex_lock(&render_lock);
        uint64_t ready = model->ready;
        model->ready = 0;
        pthread_mutex_unlock(&render_lock);
        if (!ready) {
            if (model->type && ms >= model->retry) ride_drop(c, i);
            if (!model->type) ride_request(c, model, a->type, ms);
            return;
        }
        model->serial = *(const uint64_t *)(ready+0x60);
        model->skin = ready;
        model->summon = true;
        model->glow_start = ms;
        // Restart the hold when the new saddle actually becomes visible.
        p->rider_flash = ms;
        p->flash_elapsed = 0;
        ride_rim(c, trainer, 1);
        model->glow = ride_effect(c, ready, 0xd5c964d358df1941ull);
        if (model->type == 2) {
            model->wake = ride_effect(c, ready, 0x6094e38737dd67eeull);
            model->splash = ride_effect(c, ready, 0x8fc556a45e747da3ull);
        }
        if (ENV("LARECOMP_WORLD_TEST"))
            LOG("[ride] peer %d mounted type=%u joints=%u\n", i, a->type, a->count);

    }
    uint64_t skin = model->skin;
    float srt[11] = {1,1,1}, t = play->ride_blend;
    ride_rotation(srt+4, play, 1);
    for (int j = 0; j < 3; ++j)
        srt[8+j] = play->tgt[j] + (a->offset[j] + (b->offset[j]-a->offset[j])*t)/4096;
    memcpy((void *)(skin+0xb0), srt, sizeof srt);
    *(uint8_t *)(skin+0xe0) = 1;
    unfreeze(skin);
    peer_volume(c, &p->audio.mount, character_emitter(skin), p->audio.gain);
    ride_summon(c, model, trainer, srt+8);
    if (model->type == 2) water_effects(c, p, model, srt+8, ms);
    if (model->glow_start) {
        float t = fminf(1, (float)(ms-model->glow_start)/500);
        float light = (1-t)*(1-t);
        ride_rim(c, skin, light);
        if (t >= 1) model->glow_start = 0;
    }
    RigState rig = {.count = a->count};
    for (int k = 0; k < a->count; ++k) {
        ride_rotation(rig.q[k], play, k+2);
        rig.animated[k] = RIG_ROTATION;
        if (k >= RIDE_ROOTS) continue;
        rig.animated[k] |= RIG_POSITION;
        for (int j = 0; j < 3; ++j)
            rig.xyz[k][j] = (a->roots[k][j] + (b->roots[k][j]-a->roots[k][j])*t)/4096;
    }
    pthread_mutex_lock(&render_lock);
    model->pose = rig;
    pthread_mutex_unlock(&render_lock);
}

static int partner_factory_hook(Cpu *c, uint64_t addr) {
    if (g_game_is_la) return 0;
    // The shared model builder also handles scripted and static actors.
    // Keep the two verified callers separate, including nested jobs.
    if (addr == 0x7001c92924ull) {
        bool prior = t_buddy_job, prior_field = t_field_job;
        uint64_t previous_params = wild_params;
        t_field_job = c->x[30] == 0x7001cf1cecull;
        wild_params = t_field_job && in_heap(c->x[0]) ? *(const uint64_t *)(c->x[0]+0x820) : 0;
        t_buddy_job = c->x[30] == 0x7001ba1920ull;
        rt_call_original(c, addr);
        t_buddy_job = prior;
        t_field_job = prior_field;
        wild_params = previous_params;
        return 1;
    }
    if (addr == FIELD_OBJECT) {
        if (c->x[30] == FIELD_ITEM_LR) {
            pthread_mutex_lock(&throw_lock);
            partners.manager = c->x[0];
            effect_alloc = c->x[1];
            partners.level = g_level;
            pthread_mutex_unlock(&throw_lock);
        }
        return 0;
    }
    if ((!t_buddy_job && !t_field_job) || c->x[30] != PARTNER_MODEL_LR || !in_heap(c->x[0]) || !guest_ptr(c->x[2])) return 0;
    const uint64_t *args = (const uint64_t *)c->x[2];
    if (args[1] != c->x[0] || !guest_ptr(args[23])) return 0;
    const uint8_t *desc = (const uint8_t *)args[23], *flags = (const uint8_t *)(args + 24);
    PartnerSource src = {.root = c->x[0], .level = g_level};
    src.serial = *(const uint64_t *)(src.root + 0x60);
    src.mon = (WorldPartner){.species = *(const uint16_t *)desc, .form = desc[4],
        .gender = desc[8], .shiny = desc[12], .variant = desc[13],
        .alpha = flags[0], .special = flags[1]};
    memcpy(&src.mon.height, flags + 8, 4);
    pthread_mutex_lock(&throw_lock);
    if (t_field_job) {
        uint64_t arg = wild_params;
        if (!in_heap(arg) || *(const uint64_t *)arg != 0x70041518a0ull ||
            *(const uint32_t *)(arg+0x178) != 0x8000 ||
            *(const uint16_t *)(arg+0xe0) != src.mon.species ||
            *(const uint64_t *)(arg+0xa8) != *(const uint64_t *)(arg+0x170)) {
            pthread_mutex_unlock(&throw_lock);
            return 0;
        }
        uint64_t key = *(const uint64_t *)(arg+0xa8);
        int slot = -1;
        for (int i = 0; i < FIELD_ROOTS; ++i) {
            const PartnerSource *old = &field_roots[i].source;
            if (old->level == g_level && (old->root == src.root || field_roots[i].slot == key)) { slot = i; break; }
            if (slot < 0 && (old->level != g_level || !partner_alive(old->root, old->serial))) slot = i;
        }
        if (slot >= 0) {
            if (++field_next_id == 0) ++field_next_id;
            memset(&field_roots[slot], 0, sizeof field_roots[slot]);
            field_roots[slot].id = field_next_id;
            field_roots[slot].source = src;
            field_roots[slot].slot = key;
            field_roots[slot].seed = *(const uint64_t *)(arg+0xb8);
            field_roots[slot].level = *(const uint8_t *)(arg+0xe8);
        }
        pthread_mutex_unlock(&throw_lock);
        return 0;
    }
    partners.alloc = c->x[1];
    partners.template_level = g_level;
    memcpy(partners.params, args, sizeof partners.params);
    partners.selected = -1;
    for (int i = 0; i < WORLD_PARTNERS; ++i) {
        PartnerSource *old = &partners.sources[i];
        if (old->level == g_level && old->root != src.root && partner_alive(old->root, old->serial)) continue;
        *old = src;
        partners.selected = i;
        source_poses[i].count = 0;
        source_cursor[i] = (RigCursor){0};
        source_parents[i] = *(const uint64_t *)(src.root + 0x58);
        break;
    }
    pthread_mutex_unlock(&throw_lock);
    return 0;
}

// The field effect factory takes a pointer to a local resource key and
// an owner reference. It attaches the emitter to the owner and returns
// a second, temporary intrusive reference.
static void partner_fx_init(Cpu *c, PartnerModel *model) {
    static const uint64_t keys[] = {
        0xa47f3bda9bdcd7e5ull, 0x803be0d130c4b342ull,
        0x8670f8b4a0b9bf18ull, 0x402696da1a35cac1ull,
        0x5475168e5589757aull // standard ball opening
    };
    uint64_t *io = partner_mem + 38;
    // Joining a field with an already deployed partner skips the opening.
    if (model->mon.scale >= 0.99f) model->phase = 2;
    for (unsigned i = model->phase; i < 5; ++i) {
        if (i == 4 && model->phase == 2) continue;
        io[0] = keys[i];
        io[1] = model->root;
        io[2] = 0;
        gcall(c, 0x70016d31f8ull, (uint64_t)io, (uint64_t)(io+1), 0, (uint64_t)(io+2));
        uint64_t fx = io[2];
        if (!in_heap(fx)) continue;
        gcall(c, 0x7002b90b3cull, fx, 0, 0, 0);
        model->fx[i] = fx; // borrowed until the owning field root is dropped
        release_rc_obj(c, fx);
    }
}

static bool partner_fx_ready(uint64_t fx) {
    return in_heap(fx) && *(const uint64_t *)fx == 0x7004194fa8ull &&
           in_heap(*(const uint64_t *)(fx + 0x278)) &&
           in_heap(*(const uint64_t *)(fx + 0x2e8));
}

// Follow the actual scale envelope, including frames skipped by the network.
// Phase order is opening, growth, shrink and return trail.
static void partner_fx(Cpu *c, PartnerModel *model, float scale) {
    unsigned i = model->phase;
    float previous = model->mon.scale;
    model->mon.scale = scale;
    if (i >= 4 || (i == 1 && scale <= 0.101f) ||
        (i == 2 && (scale >= 0.99f || scale >= previous - 0.001f)) ||
        (i == 3 && scale > 0.18f)) return;
    if (i == 0 && partner_fx_ready(model->fx[4]))
        gcall(c, 0x7002b90b50ull, model->fx[4], 0, 0, 0);
    if (i == 1 && partner_fx_ready(model->fx[0]))
        gcall(c, 0x7002b91f14ull, model->fx[0], 0, 0, 0);
    if (partner_fx_ready(model->fx[i]))
        gcall(c, 0x7002b90b50ull, model->fx[i], i == 0 || i == 3, 0, 0);
    if (ENV("LARECOMP_WORLD_TEST"))
        LOG("[partner] effect %u scale %.3f\n", i, scale);
    model->pending_audio |= 1u << i;
    ++model->phase;
}

// The field model has its own positional emitter on the skin owner,
// separate from the field root and the trainer. Use local event names
// only. The game copies the descriptor during PostEvent.
static void partner_post(Cpu *c, uint64_t emitter, const char *event) {
    if (!partner_mem) partner_mem = hle_alloc(0x190);
    if (!partner_mem) return;
    uint64_t *desc = partner_mem + 38;
    char *name = (char *)(partner_mem + 42);
    size_t len = strlen(event);
    if (len >= 64) return;
    memcpy(name, event, len + 1);
    desc[0] = fnv64(name);
    desc[1] = (uint64_t)name;
    desc[2] = len;
    desc[3] = 0;
    uint64_t id = gcall(c, 0x700280b66cull, emitter, (uintptr_t)desc, 0, 0);
    if (ENV("LARECOMP_WORLD_TEST")) LOG("[partner] %s playing=%llx\n", event, (unsigned long long)id);
}

static uint64_t character_emitter(uint64_t owner) {
    if (!in_heap(owner) || *(const uint64_t *)owner != MODEL_OBJ_VTABLE) return 0;
    const uint64_t *b = *(const uint64_t **)(owner + 0x1d8);
    const uint64_t *e = *(const uint64_t **)(owner + 0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e-b > 256) return 0;
    for (; b < e; ++b) {
        uint64_t cp = *b - 0x48;
        if (in_heap(cp) && *(const uint64_t *)cp == 0x7004175588ull) return cp;
    }
    return 0;
}

static void partner_sound(Cpu *c, Peer *p, int slot, PartnerModel *model, const PartnerRender *r) {
    float gain = fminf(p->audio.gain, peer_gain_at(model->mon.at));
    if (!gain) model->pending_audio = 0;
    uint64_t skin = r->skin;
    if (!in_heap(skin) || *(const uint64_t *)(skin + 0x270) != r->parent) return;
    uint64_t emitter = character_emitter(skin);
    if (!emitter) return;
    peer_volume(c, &p->audio.party[slot], emitter, gain);
    if (!model->pending_audio) return;
    unsigned events = model->pending_audio;
    model->pending_audio = 0;
    if (events & 1) partner_post(c, emitter, "PLAY_BA_SYS_POKE_APPERANCE");
    if (events & 2) {
        char cry[40];
        snprintf(cry, sizeof cry, "PLAY_PV_%03u_%02u_00", model->mon.species, model->mon.form);
        partner_post(c, emitter, cry);
        partner_post(c, emitter, model->mon.alpha ? "PLAY_PM_FX_APPEAR_LL" : "PLAY_PM_FX_APPEAR_S");
    }
    if (events & 4) {
        uint64_t player = p->audio.trainer.emitter;
        if (player) partner_post(c, player, "PLAY_PL_CP_CALL_INTO_BAG");
        partner_post(c, emitter, "PLAY_BA_SYS_POKE_BALL");
    }
    if (events & 8) partner_post(c, emitter, "PLAY_BA_SYS_BALL_RETURN");
}

static void partner_drop(Cpu *c, PartnerModel *model) {
    if (model->level == g_level && partner_alive(model->root, model->serial))
        release_rc_obj(c, model->root);
    memset(model, 0, sizeof *model);
}

static void partner_place(uint64_t root, const WorldPartner *mon) {
    float scale = mon->scale;
    float srt[11] = {scale, scale, scale, 0, 0, sinf(mon->at[3]*0.5f), 0, cosf(mon->at[3]*0.5f),
                     mon->at[0], mon->at[1], mon->at[2]};
    memcpy((void *)(root + 0xb0), srt, sizeof srt);
    *(uint8_t *)(root + 0xe0) = 1;
}

static bool partner_make(Cpu *c, PartnerModel *model, const WorldPartner *mon) {
    if (!partner_mem) partner_mem = hle_alloc(0x190);
    uint64_t *mem = partner_mem;
    if (!mem) return false;
    memset(mem, 0, 0x160);
    uint64_t *args = mem + 8;
    pthread_mutex_lock(&throw_lock);
    bool ready = partners.level == g_level && partners.template_level == g_level;
    uint64_t manager = partners.manager, alloc = partners.alloc;
    memcpy(args, partners.params, sizeof partners.params);
    pthread_mutex_unlock(&throw_lock);
    if (!ready || !in_heap(manager) || !in_heap(alloc)) return false;
    // The field factory returns one owning reference in x8. Use a detached
    // model object with no local player's alpha or animation handles.
    mem[0] = 0x57351b38f351becfull;
    mem[1] = 0x70038460d7ull;
    mem[2] = 20;
    gcall(c, FIELD_OBJECT, manager, alloc, (uint64_t)mem, (uint64_t)(mem+4));
    uint64_t root = mem[4];
    if (!in_heap(root)) return false;
    partner_place(root, mon);
    args[1] = root;
    args[13] = args[14] = args[15] = args[16] = 0;
    args[23] = (uint64_t)(args+26);
    args[24] = 0x100000000ull | mon->alpha | ((uint64_t)mon->special << 8);
    args[25] = 0;
    memcpy(args+25, &mon->height, 4);
    args[26] = mon->species | ((uint64_t)mon->form << 32);
    args[27] = mon->gender | ((uint64_t)mon->shiny << 32) | ((uint64_t)mon->variant << 40);
    args[28] = 0xffffffff00000000ull;
    uint64_t job = gcall(c, PARTNER_MODEL, root, alloc, (uint64_t)args, 0);
    if (!in_heap(job)) {
        release_rc_obj(c, root);
        return false;
    }
    model->root = root;
    model->level = g_level;
    model->serial = *(const uint64_t *)(root + 0x60);
    model->mon = *mon;
    partner_fx_init(c, model);
    if (ENV("LARECOMP_WORLD_TEST"))
        LOG("[partner] species=%u form=%u gender=%u shiny=%u alpha=%u root=%llx at %.2f %.2f %.2f scale=%.2f\n",
            mon->species, mon->form, mon->gender, mon->shiny, mon->alpha, root, mon->at[0], mon->at[1], mon->at[2], mon->scale);
    return true;
}

// Capture only verified field graph controls. Several other actors use
// the same animation class, so match the live owner of the weak reference.
static void wild_record(Cpu *c, char type) {
    uint64_t a = c->x[0];
    if (!record_wild_actions || applying_wild || !in_heap(a) || *(const uint64_t *)a != WILD_ANIM ||
        !guest_ptr(c->x[1])) return;
    uint64_t key = *(const uint64_t *)c->x[1];
    float value;
    memcpy(&value, c->v, sizeof value);
    if (type == 'F') {
        if ((key != WILD_MOVE_HASH && key != WILD_TURN_HASH) || !isfinite(value)) return;
    } else if (type != 'T' || !c->x[2] || (key != WILD_STOP_TRIGGER && key != WILD_TURN_TRIGGER)) return;
    uint64_t ref = *(const uint64_t *)(a+0x1a8);
    if (!in_heap(ref)) return;
    uint64_t root = *(const uint64_t *)(ref+0x18)-0x50;
    pthread_mutex_lock(&throw_lock);
    for (int i = 0; i < FIELD_ROOTS; ++i) {
        const PartnerSource *s = &field_roots[i].source;
        if (s->root != root || s->level != g_level || !partner_alive(root, s->serial)) continue;
        if (key == WILD_MOVE_HASH)
            field_roots[i].move = (uint8_t)lroundf(fminf(255, fmaxf(0, value*32)));
        else if (key == WILD_TURN_HASH)
            field_roots[i].negative_turn = value < 0;
        else {
            unsigned code = key == WILD_STOP_TRIGGER ? WILD_STOP :
                field_roots[i].negative_turn ? WILD_LEFT : WILD_RIGHT;
            field_roots[i].action = wild_next_action(field_roots[i].action, code);
            field_roots[i].fired = plat_now_ns()/1000000ull;
        }
        break;
    }
    pthread_mutex_unlock(&throw_lock);
}


static bool field_component(uint64_t root, uint64_t vt, uint64_t *out) {
    const uint64_t *b=*(const uint64_t **)(root+0x1d8);
    const uint64_t *end=*(const uint64_t **)(root+0x1e0);
    if (!in_heap((uintptr_t)b) || end<b || end-b>256) return false;
    for (; b<end; ++b) {
        uint64_t cp=*b-0x48;
        if (in_heap(cp) && *(const uint64_t *)cp==vt &&
            *(const uint64_t *)(cp+0x1a8)==*(const uint64_t *)(root+0x58)) {
            *out=cp;
            return true;
        }
    }
    return false;
}

// A second, encounter-specific component changes four frames after
// contact. Do not infer a battle from targeting or a ball in flight.
static bool field_engaged(uint64_t root) {
    uint64_t a,b;
    return field_component(root,0x70041585b0ull,&a) && *(const uint8_t *)(a+0x3f0)==1 &&
           field_component(root,0x700413c288ull,&b) && *(const uint32_t *)(b+0x238)==2 &&
           *(const uint32_t *)(b+0x2b0)==4;
}

typedef struct {
    uint64_t root, serial, next;
    uint16_t sent;
    uint8_t phase, flags, ui;
} FieldActor;
static FieldActor actors[FIELD_ROOTS];

static WildSpectator *field_remote(uint64_t slot, uint64_t seed, uint64_t ms) {
    for (int i=0; i<WILD_MAX; ++i) {
        WildSpectator *s=observers+i;
        if (s->e.slot == slot && s->e.seed == seed &&
            ms < s->received+wild_expiry(s->e.phase)) return s;
    }
    return NULL;
}

static struct { uint64_t root, serial; uint32_t id; } live[FIELD_ROOTS];

static int field_pool(WildEntry pool[FIELD_ROOTS], uint64_t ms) {
    int count = 0;
    pthread_mutex_lock(&throw_lock);
    for (int i = 0; i < FIELD_ROOTS; ++i) {
        const PartnerSource *s = &field_roots[i].source;
        if (s->level != g_level || !partner_alive(s->root, s->serial)) continue;
        uint64_t ref = *(const uint64_t *)(s->root+0x58);
        if (!in_heap(ref) || *(const uint64_t *)(ref+0x18) != s->root+0x50) continue;
        const float *m = (const float *)(s->root+0x70);
        if (!m[12] && !m[14]) continue;
        WorldPartner mon = s->mon;
        memcpy(mon.at, m+12, 12);
        mon.at[3] = atan2f(m[8], m[10]);
        mon.scale = sqrtf(m[0]*m[0] + m[1]*m[1] + m[2]*m[2]);
        WildEntry e = {field_roots[i].id, mon, field_roots[i].slot, field_roots[i].seed,
            field_roots[i].level, field_roots[i].move, 0};
        if (ms < field_roots[i].fired+600) e.action = field_roots[i].action;
        if (wild_spawn_valid(&e)) {
            live[i].id=e.id;
            live[i].root=s->root;
            live[i].serial=s->serial;
            pool[count++] = e;
        }
    }
    pthread_mutex_unlock(&throw_lock);
    return count;
}

// The suffix is authenticated and removed by the lobby before decoding.
// A destination without an established route can still use the relay.
static void field_multicast(uint8_t *b, int n, const float at[3]) {
    _Static_assert(MAXPEER<=8, "Lobby recipient list limit");
    if (n+MAXPEER*8+1>NET_WORLD_MAX) return;
    int recipients=0;
    for (int i=0; i<MAXPEER; ++i) {
        Peer *p=g_peers+i;
        if (!p->have || !p->area_ok || p->area!=field.area || !p->play.n_snap ||
            !(wild_distance(p->play.snap[p->play.n_snap-1].p,at)<=90*90)) continue;
        memcpy(b+n+8*recipients++,&p->id,8);
    }
    if (!recipients) return;
    n+=8*recipients;
    b[n++]=(uint8_t)recipients;
    net_lobby_send_world(3,b,n);
}

static void field_send_fx(uint64_t ms) {
    if (ms<next_emission) return;
    next_emission=ms+60;
    uint8_t b[NET_WORLD_MAX]={'M','6'};
    int count=0;
    memcpy(b+2,&field.area,4);
    uint32_t stamp=(uint32_t)ms;
    memcpy(b+6,&stamp,4);
    pthread_mutex_lock(&encounter_lock);
    for (int i=0; i<WILD_FX_COUNT; ++i) {
        FieldEmitter *s=emitted+i;
        if (!s->fx) continue;
        bool valid=ms<s->began+7000 && partner_alive(s->root,s->generation) &&
                   *(uint64_t *)(s->fx+0x60)==s->serial;
        if (s->sent && (s->stop || !valid)) {
            s->sample.scale=0;
            s->fx=s->began=0;
        } else {
            if (!valid) { *s=(FieldEmitter){0}; continue; }
            const float *m=(const float *)(s->root+0x70);
            if (!(wild_distance(m+12,g_me)<85*85)) continue;
            int16_t q[4];
            if (!ride_orientation(q,m)) continue;
            float scale=sqrtf(m[0]*m[0]+m[1]*m[1]+m[2]*m[2]);
            if (s->sent && ms<s->sent+300 && wild_distance(s->sample.pos,m+12)<.001f &&
                !memcmp(s->sample.q,q,8) && fabsf(scale-s->sample.scale)<.01f) continue;
            memcpy(s->sample.pos,m+12,12);
            memcpy(s->sample.q,q,8);
            s->sample.scale=scale;
            s->sent=ms;
        }
        wild_fx_write(b+WILD_FX_HEADER+count++*WILD_FX_BYTES,&s->sample);
    }
    pthread_mutex_unlock(&encounter_lock);
    if (!count) return;
    b[10]=count;
    field_multicast(b,WILD_FX_HEADER+count*WILD_FX_BYTES,g_me);
}

static void field_local_events(uint64_t ms, const float *host) {
    WildEntry pool[FIELD_ROOTS];
    int count=field_pool(pool,ms);
    bool battling;
    WildEvent cue={0};
    pthread_mutex_lock(&encounter_lock);
    battling=encounter.battle;
    if (battling && encounter.sound_at && ms < encounter.sound_at+1600) {
        cue.stage = encounter.stage;
        cue.event = encounter.sound_id;
        cue.move_id = encounter.move_id;
    }
    pthread_mutex_unlock(&encounter_lock);
    field_send_fx(ms);
    for (int i=0; i<count; ++i) {
        WildEntry *e=pool+i;
        int idx=0;
        while (idx<FIELD_ROOTS && live[idx].id!=e->id) ++idx;
        if (idx==FIELD_ROOTS) continue;
        FieldActor *a=actors+idx;
        if (a->serial!=live[idx].serial || a->root!=live[idx].root)
            *a=(FieldActor){.root=live[idx].root,.serial=live[idx].serial};
        if (!partner_alive(a->root,a->serial)) continue;
        float dist=wild_distance(e->mon.at,g_me);
        bool busy=battling && dist<55*55 && field_engaged(a->root);
        WildEvent v=busy ? cue : (WildEvent){0};
        uint64_t ai;
        if (dist<55*55 && field_component(a->root,WILD_AI,&ai)) {
            unsigned ui=*(uint32_t *)(ai+0x818), state=*(uint32_t *)(ai+0x824);
            v.ui=ui<=2 ? ui : 0;
            v.state=state<=6 ? state : 0;
            v.meter=(uint8_t)fminf(100,fmaxf(0,*(float *)(ai+0x800)));
            if (v.ui) v.phase=v.ui==1 ? WILD_NOTICE : WILD_ALERT;
            if (*(uint8_t *)(ai+0x820) || *(uint8_t *)(ai+0x954)) {
                v.phase=WILD_AGGRO;
                if (*(uint8_t *)(ai+0x850)) v.flags|=WILD_ATTACK;
            }
            if (v.phase && *(uint8_t *)(ai+0x8d9)) v.flags|=WILD_NO_CATCH;
        }
        if (busy) {
            v.phase=WILD_BATTLE;
            v.flags|=WILD_NO_CATCH;
        }
        WildSpectator *remote=field_remote(e->slot,e->seed,ms);
        if (remote && remote->e.phase>=v.phase && !busy) {
            a->phase=0;
            continue;
        }
        // A stronger local transition supersedes a remote notice. Stop
        // applying its facing immediately while the packet is in flight.
        if (remote && v.phase>remote->e.phase) remote->received=0;
        if (!v.phase) {
            v.meter=v.state=0;
            if (!host || dist>90*90 || wild_distance(host,e->mon.at)<55*55) {
                a->phase=0;
                continue;
            }
        }
        if (ms<a->next && a->phase==v.phase && a->flags==v.flags && a->ui==v.ui && a->sent==v.event) continue;
        v.slot=e->slot;
        v.seed=e->seed;
        v.gait=e->move;
        v.action=e->action;
        v.stamp=(uint32_t)ms;
        memcpy(v.at,e->mon.at,sizeof v.at);
        a->phase=v.phase;
        a->ui=v.ui;
        a->flags=v.flags;
        a->sent=v.event;
        a->next=ms+(v.phase>=WILD_AGGRO ? 90 : v.phase ? 150 : WILD_STEP);
        if (field.authority && !field_accept(0,g_me,&v,ms)) continue;
        uint8_t msg[NET_WORLD_MAX];
        int n=wild_event_write(msg,&v,field.area,v.phase!=0);
        if (v.phase>=WILD_AGGRO) n+=field_pose(a->root,a->serial,ms,msg+n,NULL);
        if (v.phase) field_multicast(msg,n,v.at);
        else net_lobby_send_field(0,msg,n);
    }
}

// Snapshot the registered actors once per interest scan. Avoid returning
// a motion sample to its source. Guest observations have a short lease
// and never replace a host generation, seed or species.
static int field_host_pool(WildEntry *pool, uint64_t *owners, uint64_t ms) {
    int count=field_pool(pool,ms);
    pthread_mutex_lock(&spawn_lock);
    for (int i=0; i<count; ++i) {
        WildEntry *e=pool+i;
        WildSlot *s=wild_lookup(&registry,e->slot);
        if (!s) s=wild_reserve(&registry,*e,ms,true);
        if (!s || s->entry.seed!=e->seed || s->entry.mon.species!=e->mon.species) continue;
        s->native_ms=s->touched=ms;
        if (s->owner && s->phase && ms<s->expires) continue;
        e->id=s->entry.id;
        s->entry=*e;
        if (!s->phase || ms>=s->expires) s->owner=0;
    }
    count=0;
    for (int i=0; i<WILD_REGISTRY; ++i) {
        WildSlot *s=registry.slots+i;
        if (!s->entry.id || (s->native_ms!=ms && ms>=s->expires)) continue;
        // A6 carries the full active pose directly. W3 still needs the
        // placement even while ordinary W2 motion is suspended.
        owners[count]=ms<s->expires ? (s->phase ? UINT64_MAX : s->owner) : 0;
        pool[count++]=s->entry;
    }
    pthread_mutex_unlock(&spawn_lock);
    return count;
}

static void field_reset(Cpu *c) {
    want_wild_camera = record_wild_actions = false;
    pthread_mutex_lock(&wild_camera_lock);
    wild_camera_ms = 0;
    pthread_mutex_unlock(&wild_camera_lock);
    field_fx_reset(c);
    field_reactions(NULL,0,0);
    field_publish(NULL);
    memset(&field, 0, sizeof field);
    memset(observers, 0, sizeof observers);
    memset(actors, 0, sizeof actors);
    field_pose_until=0;
    pthread_mutex_lock(&render_lock);
    memset(field_poses,0,sizeof field_poses);
    pthread_mutex_unlock(&render_lock);
    pthread_mutex_lock(&encounter_lock);
    memset(&encounter,0,sizeof encounter);
    pthread_mutex_unlock(&encounter_lock);
    for (int i = 0; i < MAXPEER; ++i) {
        g_peers[i].view = (WildView){0};
        g_peers[i].wild = (WildSender){0};
    }
}

// Reconcile the native actor itself. A detached render-only model has
// neither the encounter handle nor the contact shape used by a thrown ball.
static void field_follow(Cpu *c, uint64_t ms) {
    const WildReceiver *rx = &field.rx;
    if (!rx->received || ms-rx->received > 1100) return;
    PartnerSource sources[WILD_MAX] = {0};
    int indices[WILD_MAX] = {0};
    pthread_mutex_lock(&throw_lock);
    for (int i = 0; i < rx->current.count; ++i) {
        const WildEntry *e = &rx->current.entries[i];
        for (int j = 0; j < FIELD_ROOTS; ++j) {
            const PartnerSource *s = &field_roots[j].source;
            if (field_roots[j].slot == e->slot && field_roots[j].seed == e->seed &&
                s->level == g_level && s->mon.species == e->mon.species && s->mon.form == e->mon.form) {
                sources[i] = *s;
                indices[i] = j;
                break;
            }
        }
    }
    pthread_mutex_unlock(&throw_lock);
    for (int i = 0; i < rx->current.count; ++i) {
        uint64_t root = sources[i].root;
        if (!partner_alive(root, sources[i].serial)) continue;
        uint64_t ref = *(const uint64_t *)(root+0x58);
        if (!in_heap(ref) || *(const uint64_t *)(ref+0x18) != root+0x50) continue;
        FieldActor *local=actors+indices[i];
        if ((local->root==root && local->serial==sources[i].serial && local->phase) ||
            field_remote(rx->current.entries[i].slot,rx->current.entries[i].seed,ms) ||
            field_engaged(root)) continue;
        WorldPartner mon = wild_sample(rx, i, ms);
        const float *m = (const float *)(root+0x70);
        float d2 = wild_distance(m+12, mon.at);
        float turn = remainderf(mon.at[3]-atan2f(m[8], m[10]), 6.2831853f);
        // Leave loading, recalls and discontinuities alone. The next
        // generation must go through the field job again.
        if (!(d2 < 60*60) || !isfinite(turn) ||
            !(m[0]*m[0]+m[1]*m[1]+m[2]*m[2] > .8f)) continue;
        const uint64_t *b = *(const uint64_t **)(root+0x1d8);
        const uint64_t *end = *(const uint64_t **)(root+0x1e0);
        if (!in_heap((uintptr_t)b) || end < b || end-b > 256) continue;
        uint64_t anim = 0, cc = 0;
        for (; b < end; ++b) {
            uint64_t cp = *b-0x48;
            if (!in_heap(cp)) continue;
            uint64_t vt = *(const uint64_t *)cp;
            if ((vt != WILD_ANIM && vt != 0x700413ef88ull) || *(const uint64_t *)(cp+0x1a8) != ref) continue;
            if (vt == WILD_ANIM) anim = cp;
            else cc = cp;
        }
        if (!cc) continue;
        if (d2 >= .0025f || fabsf(turn) >= .07f) cc_warp(c, cc, mon.at, mon.at[3]);
        if (anim) {
            const WildEntry *e = &rx->current.entries[i];
            unsigned action = 0;
            if (e->action && ms-rx->received < WILD_STEP) {
                int j = indices[i];
                pthread_mutex_lock(&throw_lock);
                if (field_roots[j].source.root == root && field_roots[j].source.serial == sources[i].serial &&
                    field_roots[j].played != e->action) {
                    field_roots[j].played = e->action;
                    action = e->action & 3;
                }
                pthread_mutex_unlock(&throw_lock);
            }
            wild_play(c, anim, e->move, action);
        }
    }
}


// Resolve network IDs only against the installed battle particle directory.
// The field manager's named effect lookup does not preload move resources.
extern int fs_romfs_list(void (*cb)(const char *, uint64_t, uint64_t, void *), void *);
typedef struct { uint64_t key, *path; char file[120]; } MoveAsset;
static MoveAsset move_assets[8192];
static int asset_count;
static void move_index(const char *path, uint64_t off, uint64_t size, void *user) {
    (void)off; (void)size; (void)user;
    if (asset_count>=8192 || !field_fx_path(path)) return;
    size_t len=strlen(path);
    if (len>=sizeof move_assets[0].file || strcmp(path+len-5,".ptcl")) return;
    MoveAsset *a=&move_assets[asset_count++];
    strcpy(a->file,path);
    a->key=fnv64(path);
    a->path=NULL;
}

static uint64_t *move_path(uint64_t key) {
    if (!key) return NULL;
    if (!asset_count) fs_romfs_list(move_index,NULL);
    for (int i=0; i<asset_count; ++i) {
        MoveAsset *a=move_assets+i;
        if (a->key!=key) continue;
        if (a->path) return a->path;
        // 1.1.1 resource path. Pin a single immutable descriptor per
        // used asset until guest teardown, including asynchronous loads.
        uint64_t *io=hle_alloc(320);
        if (!io) return NULL;
        memset(io,0,320);
        uint64_t *owner=io+8;
        char *full=(char *)(owner+16);
        strcpy(full,"data:/");
        strcat(full,a->file);
        owner[0]=0x700417d410ull;
        owner[9]=0x700417d448ull;
        owner[10]=1;
        owner[11]=fnv64(full);
        owner[12]=(uintptr_t)full;
        owner[13]=strlen(full);
        io[4]=io[0]=(uintptr_t)owner;
        io[1]=key;
        io[2]=(uintptr_t)(full+6);
        io[3]=strlen(a->file);
        return a->path=io;
    }
    return NULL;
}


typedef struct {
    uint64_t sender, received, root, serial, level, fx, fx_serial;
    uint32_t stamp;
    WildFx sample;
    float start[3];
    bool started;
} MoveEffect;
static MoveEffect move_effects[64];

static void field_fx_receive(uint64_t from, const float *eye, const uint8_t *b, int n, uint64_t ms) {
    if (n<WILD_FX_HEADER || memcmp(b+2,&field.area,4) || !b[10] || b[10]>WILD_FX_COUNT ||
        n!=WILD_FX_HEADER+b[10]*WILD_FX_BYTES || wild_distance(g_me,eye)>100*100) return;
    uint32_t stamp;
    memcpy(&stamp,b+6,4);
    for (int j=0; j<b[10]; ++j) {
        WildFx e;
        if (!wild_fx_read(&e,b+WILD_FX_HEADER+j*WILD_FX_BYTES,eye)) continue;
        MoveEffect *s=NULL,*free_slot=NULL;
        int active=0;
        for (unsigned i=0; i<sizeof move_effects/sizeof *move_effects; ++i) {
            MoveEffect *m=move_effects+i;
            if (!m->sender && !free_slot) free_slot=m;
            if (m->sender!=from) continue;
            if (m->sample.id==e.id) { s=m; break; }
            ++active;
        }
        if (!s) {
            if (!e.scale || active>=WILD_FX_COUNT || !free_slot || !move_path(e.key)) continue;
            s=free_slot;
            s->sender=from;
        } else if (s->sample.key!=e.key || !wild_newer(stamp,s->stamp,ms-s->received)) continue;
        if (s->received && ms<s->received+300 && wild_distance(e.pos,s->sample.pos)<8*8) {
            float t=fminf(1,(ms-s->received)/60.f);
            for (int k=0; k<3; ++k) s->start[k]+=t*(s->sample.pos[k]-s->start[k]);
        } else memcpy(s->start,e.pos,sizeof s->start);
        s->received=ms;
        s->stamp=stamp;
        s->sample=e;
    }
}

static void field_fx_drop(Cpu *c, MoveEffect *s) {
    if (c && s->level==g_level && partner_alive(s->root,s->serial)) {
        if (s->started && in_heap(s->fx) && *(uint64_t *)(s->fx+0x60)==s->fx_serial)
            gcall(c,0x7002b91f14ull,s->fx,0,0,0);
        release_rc_obj(c,s->root);
    }
    *s=(MoveEffect){0};
}

static void field_fx_reset(Cpu *c) {
    pthread_mutex_lock(&encounter_lock);
    memset(emitted,0,sizeof emitted);
    pthread_mutex_unlock(&encounter_lock);
    next_emission=0;
    for (unsigned i=0; i<sizeof move_effects/sizeof *move_effects; ++i)
        field_fx_drop(c,move_effects+i);
}

// Use an empty local field object as a transform only. The effect can be
// on a moving projectile, a defender or a trainer outside the battle.
static bool field_fx_create(Cpu *c, MoveEffect *s) {
    uint64_t *path=move_path(s->sample.key);
    if (!path) return false;
    pthread_mutex_lock(&throw_lock);
    uint64_t manager=partners.level==g_level ? partners.manager : 0, alloc=effect_alloc;
    pthread_mutex_unlock(&throw_lock);
    if (!in_heap(manager) || !in_heap(alloc)) return false;
    if (!partner_mem) partner_mem=hle_alloc(0x190);
    uint64_t *mem=partner_mem;
    if (!mem) return false;
    memset(mem,0,64);
    mem[0]=0x57351b38f351becfull;
    mem[1]=0x70038460d7ull;
    mem[2]=20;
    gcall(c,FIELD_OBJECT,manager,alloc,(uint64_t)mem,(uint64_t)(mem+4));
    uint64_t root=mem[4];
    if (!in_heap(root)) return false;
    s->root=root;
    s->serial=*(uint64_t *)(root+0x60);
    s->level=g_level;
    uint64_t ref=*(const uint64_t *)0x70042d1120ull;
    if (!in_heap(ref) || !in_heap(*(uint64_t *)(ref+0x18))) return false;
    path[6]=*(const uint64_t *)(ref+0x18)-0x50;
    uint64_t heap=*(const uint64_t *)(root+8);
    if (!in_heap(heap)) return false;
    uint64_t fx=gcall(c,0x70016d3d24ull,root,heap,(uintptr_t)(path+6),0);
    if (!in_heap(fx) || *(uint64_t *)fx!=0x7004194fa8ull) return false;
    gcall(c,0x7002b90b3cull,fx,0,0,0);
    uint64_t x5=c->x[5];
    c->x[5]=0;
    gcall4(c,0x70009d3ac4ull,fx+0x270,0,(uintptr_t)path,0,heap);
    c->x[5]=x5;
    s->fx=fx;
    s->fx_serial=*(uint64_t *)(fx+0x60);
    return true;
}

static void field_fx_tick(Cpu *c, uint64_t ms) {
    for (unsigned i=0; i<sizeof move_effects/sizeof *move_effects; ++i) {
        MoveEffect *s=move_effects+i;
        if (!s->sender) continue;
        const WildFx *e=&s->sample;
        if (!e->scale || ms>=s->received+850 || (!s->root && !field_fx_create(c,s)) ||
            !partner_alive(s->root,s->serial) || *(uint64_t *)(s->fx+0x60)!=s->fx_serial) {
            field_fx_drop(c,s);
            continue;
        }
        float srt[11]={e->scale,e->scale,e->scale};
        for (int j=0; j<4; ++j) srt[4+j]=e->q[j]/32767.f;
        float t=fminf(1,(ms-s->received)/60.f);
        for (int j=0; j<3; ++j) srt[8+j]=s->start[j]+t*(e->pos[j]-s->start[j]);
        memcpy((void *)(s->root+0xb0),srt,sizeof srt);
        *(uint8_t *)(s->root+0xe0)=1;
        if (!s->started && partner_fx_ready(s->fx)) {
            gcall(c,0x7002b90b50ull,s->fx,1,0,0);
            s->started=true;
            if (ENV("LARECOMP_WORLD_TEST")) LOG("[wild] move effect %llx at %.1f %.1f %.1f\n",
                (unsigned long long)e->key,e->pos[0],e->pos[1],e->pos[2]);
        }
    }
}
static void field_spectate(Cpu *c, uint64_t ms) {
    FieldReaction active[WILD_MAX];
    int count=0;
    spectator_fx=true;
    for (int i=0; i<WILD_MAX; ++i) {
        WildSpectator *s=observers+i;
        WildEvent *e=&s->e;
        if (!e->slot || ms>=s->received+wild_expiry(e->phase)) continue;
        PartnerSource a={0};
        pthread_mutex_lock(&throw_lock);
        for (int j=0; j<FIELD_ROOTS; ++j) {
            if (field_roots[j].slot==e->slot && field_roots[j].seed==e->seed &&
                field_roots[j].source.level==g_level) {
                a=field_roots[j].source;
                break;
            }
        }
        pthread_mutex_unlock(&throw_lock);
        if (!partner_alive(a.root,a.serial) || field_engaged(a.root)) continue;
        const float *pos=(const float *)(a.root+0xa0);
        float at[4];
        field_motion(s,ms,at);
        float d=wild_distance(pos,at);
        if (!(d<60*60)) continue;
        uint64_t ai,cc,anim;
        if (field_component(a.root,WILD_AI,&ai))
            active[count++]=(FieldReaction){ai,*(uint64_t *)(ai+0x60),s->received+wild_expiry(e->phase),
                                             e->ui,e->meter,!!(e->flags&WILD_NO_CATCH)};
        const float *m=(const float *)(a.root+0x70);
        float turn=remainderf(at[3]-atan2f(m[8],m[10]),6.2831853f);
        if ((d>.0025f || fabsf(turn)>.07f) && field_component(a.root,0x700413ef88ull,&cc))
            cc_warp(c,cc,at,at[3]);
        if (e->phase>=WILD_AGGRO && s->sample && ms<s->sample+350) {
            RigState pose;
            rig_blend(&pose,&s->previous,&s->target,(ms-s->sample)/90.f);
            field_pose(a.root,a.serial,ms,NULL,&pose);
        }
        if (field_component(a.root,WILD_ANIM,&anim))
            wild_play(c,anim,e->phase==WILD_BATTLE ? 0 : e->gait,0);
        bool sound=e->event && e->event!=s->played;
        s->played=e->event;
        if (sound && e->stage && ms<=s->received+400 && peer_gain_at(e->at)>0) {
            uint64_t emitter=character_emitter(a.root);
            if (emitter) {
                char sound[40];
                if (e->stage==WILD_HIT) partner_post(c,emitter,"PLAY_BA_SYS_HIT_M");
                else if (e->stage==WILD_DOWN) partner_post(c,emitter,"Play_Ba_sys_poke_down");
                else if (e->move_id) {
                    snprintf(sound,sizeof sound,"PLAY_EW%04u_%02u",e->move_id,e->stage);
                    partner_post(c,emitter,sound);
                }
            }
        }
    }
    field_reactions(active,count,ms);
    field_fx_tick(c,ms);
    spectator_fx=false;
}

static void field_tick(Cpu *c, uint64_t ms, int mode, bool me_ok) {
    if (!field.area) return;
    bool replay = mode == 2 && field.guest;
    bool same_host = false;
    const float *host_eye = NULL;
    if (field.guest && field.host && ms-field.advertised < 6000) {
        for (int i = 0; i < MAXPEER; ++i) {
            const Peer *p = &g_peers[i];
            if (p->have && p->id == field.host && p->area_ok && p->area == field.area) {
                same_host = true;
                if (p->play.n_snap) host_eye=p->play.snap[p->play.n_snap-1].p;
                break;
            }
        }
    }
    if (me_ok && (replay || same_host) && ms >= field.next_view) {
        uint8_t b[WILD_VIEW_BYTES];
        pthread_mutex_lock(&wild_camera_lock);
        bool fresh = wild_camera_ms && wild_camera_ms+500 >= ms;
        if (fresh) wild_view_write(b, field.area, (uint32_t)ms, wild_camera_vp);
        pthread_mutex_unlock(&wild_camera_lock);
        field.next_view = ms+250;
        if (fresh) {
            if (replay) wild_view_read(&g_peers[0].view, b, sizeof b, field.area, ms);
            else net_lobby_send_field(0, b, sizeof b);
        }
    }
    if (same_host && !replay) {
        if (!field.managed) {
            field.managed = true;
            field_publish(&field.rx);
        }
        for (int i = 0; i < 2; ++i) {
            uint8_t request[WILD_REQUEST_BYTES];
            pthread_mutex_lock(&spawn_lock);
            int n = wild_request_next(&spawn_queue, request, field.area, ms);
            pthread_mutex_unlock(&spawn_lock);
            if (!n) break;
            net_lobby_send_field(0, request, n);
        }
    }
    if (me_ok && (field.authority || same_host)) field_local_events(ms,host_eye);
    if ((field.authority || replay) && ms >= field.next_scan) {
        field.next_scan = ms + WILD_STEP;
        static WildEntry pool[WILD_REGISTRY], visible[WILD_REGISTRY];
        static uint64_t owners[WILD_REGISTRY];
        int count = -1;
        for (int i = 0; i < MAXPEER; ++i) {
            Peer *p = &g_peers[i];
            if (!p->have || !p->area_ok || p->area != field.area || !p->play.n_snap ||
                p->view.area != field.area || ms-p->view.received > 6000) continue;
            if (count < 0) count = replay ? field_pool(pool, ms) : field_host_pool(pool, owners, ms);
            const float *eye = replay ? g_me : p->play.snap[p->play.n_snap-1].p;
            uint8_t b[WILD_MAX_BYTES];
            int size = wild_bootstrap(b, &p->wild, pool, count, eye, field.area, ms);
            if (size && !replay) net_lobby_send_field(p->id, b, size);
            if (ms-p->view.received > 1100) continue;
            int nv=0;
            for (int k=0; k<count; ++k)
                if (replay || (owners[k]!=UINT64_MAX && owners[k]!=p->id)) visible[nv++]=pool[k];
            WildSet set = wild_select(&p->view, eye, visible, nv);
            int n = wild_encode(b, &p->wild, &set, field.area, ms);
            if (!n) continue;
            if (replay) {
                if (wild_decode(&field.rx, b, n, field.area, ms))
                    LOG("[wild] pool=%d visible=%d bytes=%d\n", count, field.rx.current.count, n);
            } else net_lobby_send_field(p->id, b, n);
        }
    }
    if (field.managed) {
        // Motion and placement lifetimes are independent.
        if (!same_host) {
            field.managed = false;
            field.rx = (WildReceiver){0};
            field_publish(NULL);
        } else if (field.rx.received && ms-field.rx.received > 2400) {
            field.rx = (WildReceiver){0};
        }
    }
    if (field.guest && me_ok) field_follow(c, ms);
    if (me_ok && (field.authority || same_host)) field_spectate(c,ms);
    else if (reaction_until || next_emission) {
        field_reactions(NULL,0,0);
        field_fx_reset(c);
    }

}

// The model owner stores the parent's weak reference at +0x270.
// A detached model has no field actor to enable its render passes.
static int partner_draw(uint64_t owner) {
    if (!in_heap(owner) || *(const uint64_t *)owner != MODEL_OBJ_VTABLE) return 0;
    uint64_t parent = *(const uint64_t *)(owner + 0x270);
    if (!parent) return 0;
    for (int k = 0; k < WORLD_PARTNERS; ++k)
        if (source_parents[k] == parent) return -1-k;
    PartnerRender *match = NULL;
    int index = 0;
    for (int i = 0; i < MAXPEER && !match; ++i) for (int k = 0; k < WORLD_PARTNERS; ++k) {
        if (partner_render[i][k].parent == parent) {
            match = &partner_render[i][k];
            index = 1 + i*WORLD_PARTNERS + k;
            break;
        }
    }
    if (!match) return 0;
    const uint64_t *b = *(const uint64_t **)(owner + 0x1d8);
    const uint64_t *e = *(const uint64_t **)(owner + 0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e-b > 256) return 0;
    for (; b != e; ++b) {
        uint64_t cp = *b - 0x48;
        if (!in_heap(cp) || *(const uint64_t *)cp != 0x70041801a0ull) continue;
        uint64_t lod = *(const uint64_t *)(cp + 0x1f0);
        if (!in_heap(lod)) continue;
        *(uint8_t *)(lod + 0x180) = 1;
    }
    match->skin = owner;
    return index;
}

// Partner character controller on the source field root. The parameter
// block already includes the individual's size and Alpha scaling.
static PartnerSize partner_size(uint64_t root) {
    const uint64_t *b = *(const uint64_t **)(root + 0x1d8);
    const uint64_t *e = *(const uint64_t **)(root + 0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e-b > 256) return (PartnerSize){0};
    for (; b != e; ++b) {
        uint64_t cp = *b - 0x48;
        if (!in_heap(cp) || *(const uint64_t *)cp != 0x700413ef88ull) continue;
        const float *params = (const float *)(cp + 0x580);
        float radius = params[0], height = params[1] + params[2];
        if (radius > 0 && radius <= 4 && height > 0 && height <= 10)
            return (PartnerSize){lroundf(radius*100), lroundf(height*100)};
    }
    return (PartnerSize){0};
}

#define PARTY_STAGING (WORLD_PARTY3_BYTES + NET_WORLD_MAX * 3 / 2)
static int partner_send(int mode, uint32_t area, uint64_t ms, PartnerContact *local) {
    if (!area) return 0;
    WorldPartner list[WORLD_PARTNERS] = {0};
    PartnerSize sizes[WORLD_PARTNERS] = {0};
    PartnerSource sources[WORLD_PARTNERS];
    pthread_mutex_lock(&throw_lock);
    memcpy(sources, partners.sources, sizeof sources);
    // A new job can briefly inherit the previous occupant's transform
    // before loading its mesh. Wait for this generation's first skin.
    for (int k = 0; k < WORLD_PARTNERS; ++k)
        if (!sources[k].launched || !source_poses[k].count) sources[k].root = 0;
    pthread_mutex_unlock(&throw_lock);
    bool any = false;
    int count = 0;
    for (int k = 0; k < WORLD_PARTNERS; ++k) {
        PartnerSource *s = &sources[k];
        if (s->level != g_level || !partner_alive(s->root, s->serial)) continue;
        const float *m = (const float *)(s->root + 0x70);
        // The game preloads the selected partner at the origin.
        if (m[12] == 0 && m[14] == 0) continue;
        WorldPartner mon = s->mon;
        memcpy(mon.at, m+12, 12);
        mon.at[3] = atan2f(m[8], m[10]);
        mon.scale = sqrtf(m[0]*m[0] + m[1]*m[1] + m[2]*m[2]);
        if (!world_partner_valid(&mon)) continue;
        sizes[k] = partner_size(s->root);
        // Contact uses the live field root, even between packets. Do not
        // alter its controller, interaction target or Speak action.
        if (partner_contact(&local[count], &mon, sizes[k])) ++count;
        if (mode) world_offset_replay((uint8_t *)mon.at);
        list[k] = mon;
        any = true;
    }
    const char *loop = mode == 2 ? ENV("LARECOMP_THROW_LOOP") : NULL;
    if (!party_interval || (mode && !(loop && atoi(loop))) || ms - last_partners_ms < party_interval) return count;
    // Send the first empty party on the next update after recall. While partners
    // are out, leave headroom under the 100 packets/s lobby budget.
    if (!any && !sending_partners && ms - last_partners_ms < 500) return count;
    sending_partners = any;
    last_partners_ms = ms;
    uint8_t b[PARTY_STAGING] = {'B','3'};
    _Static_assert(WORLD_PARTNER_BYTES + sizeof(PartnerPose) <= NET_WORLD_MAX, "field party exceeds lobby limit");
    uint32_t stamp = (uint32_t)ms;
    memcpy(b+2, &stamp, 4);
    memcpy(b+6, &area, 4);
    memcpy(b+10, list, sizeof list);
    memcpy(b + WORLD_PARTNER_BYTES, sizes, sizeof sizes);
    int n = WORLD_PARTY3_BYTES;
    int remaining = NET_WORLD_MAX - n;
    if (wide_party) {
        remaining = NET_WORLD_MAX - 11;
        for (int k = 0; k < WORLD_PARTNERS; ++k)
            if (list[k].species) remaining -= sizeof(WorldPartner) + sizeof(PartnerSize);
    }
    pthread_mutex_lock(&throw_lock);
    for (unsigned j = 0; j < WORLD_PARTNERS; ++j) {
        unsigned k = partner_turn++ % WORLD_PARTNERS;
        const RigState *pose = &source_poses[k];
        if (!list[k].species || !pose->count || sources[k].serial != partners.sources[k].serial) continue;
        int bytes = rig_encode(b+n, remaining, k, pose, &source_cursor[k],
                               n == (int)WORLD_PARTY3_BYTES, wide_party);
        if (!bytes) {
            --partner_turn; // start the next datagram with this slot
            break;
        }
        remaining -= bytes - (wide_party ? 3*b[n+2] : 0);
        n += bytes;
    }
    pthread_mutex_unlock(&throw_lock);
    uint8_t compact[NET_WORLD_MAX];
    int bytes = send_compact ? world_transcode_party(compact, sizeof compact, b, n, true) : 0;
    const uint8_t *packet = b;
    if (bytes && bytes < n) packet = compact, n = bytes;
    if (n > NET_WORLD_MAX) return count;
    if (!mode) net_lobby_send_world(3, packet, n);
    else throw_incoming_pkt(1, packet, n, area);
    return count;
}

// Queue entries include six joint arrays. Rotate indices instead of
// shifting the entire buffer for each received frame.
static PartnerUpdate *party_sample(Peer *p, unsigned offset) {
    return &p->updates[(p->party_head + offset) % 16];
}

static void partner_advance(Peer *p, int64_t ms) {
    if ((!p->n_party && !p->party_at) || !p->play.n_snap) return;
    int64_t latest = p->n_party ? party_sample(p, p->n_party-1)->at : p->party_at;
    // Share the sender's clock epoch, not the trainer's packet cadence.
    int64_t target = ms - p->play.off_min - p->timing.delay;
    int64_t t = party_draw_time(target, latest, p->last_rig_tick, ms - p->party_clock_ms);
    p->party_clock_ms = ms;
    while (p->n_party && party_sample(p, 0)->at <= t) {
        PartnerUpdate *u = party_sample(p, 0);
        p->party_at = u->at;
        for (int k = 0; k < WORLD_PARTNERS; ++k) {
            if (world_hold_partner(&p->party[k], &u->mons[k], p->party_at, &p->missing[k])) {
                u->mons[k] = p->party[k];
                u->sizes[k] = p->sizes[k];
            }
            if (memcmp(&p->party[k], &u->mons[k], offsetof(WorldPartner, at))) {
                p->appeared[k] = u->mons[k].species ? p->party_at : 0;
                p->poses[k].count = p->prev_pose[k].count = 0;
                p->rig_time[k] = p->pose_at[k] = p->prev_at[k] = 0;
            }
            const RigState *pose = &u->poses[k];
            if (!pose->count) continue;
            p->prev_pose[k] = p->poses[k];
            p->prev_at[k] = p->pose_at[k];
            p->poses[k] = *pose;
            rig_continue(&p->poses[k], &p->prev_pose[k]);
            p->pose_at[k] = p->party_at;
        }
        memcpy(p->party, u->mons, sizeof p->party);
        memcpy(p->sizes, u->sizes, sizeof p->sizes);
        --p->n_party;
        ++p->party_head;
    }
    for (int k = 0; k < WORLD_PARTNERS; ++k) {
        if (!p->poses[k].count) continue;
        int64_t gap = p->prev_pose[k].count ? p->pose_at[k] - p->prev_at[k] : 0;
        // Only add buffering for a rig rotating slower than the party.
        int extra = p->timing.delay - 95;
        p->rig_time[k] = rig_draw_time(t, p->last_rig_tick, p->rig_time[k], gap - extra);
    }
    p->last_rig_tick = t;
}

static bool partner_peer_ready(Peer *p, uint32_t area) {
    return p->have && area && p->area_ok && p->area == area && p->own >= 0 && g_own[p->own].state == 3;
}

static void partner_visibility(uint32_t area, uint64_t ms, unsigned visible[MAXPEER]) {
    static const int ranges[] = {0, 15, 30, 60, 100};
    static const int limits[] = {0, 6, 8, 10, 12};
    int range = ranges[g_settings.mp_partner_range], limit = limits[g_settings.mp_partner_limit];
    PartnerView view = {0};
    for (int i = 0; i < MAXPEER; ++i) {
        Peer *p = &g_peers[i];
        if (!partner_peer_ready(p, area)) continue;
        partner_advance(p, ms);
        if (!p->party_at || p->play.draw_t - p->party_at > 2500) continue;
        for (int k = 0; k < WORLD_PARTNERS; ++k) {
            const WorldPartner *mon = &p->party[k];
            if (!mon->species || distance_squared(mon->at, p->play.tgt) > 80*80) continue;
            if (p->missing[k] && p->play.draw_t - p->missing[k] >= 120) continue;
            // A short margin avoids repeatedly rebuilding two models
            // that alternate at the distance or population boundary.
            float d = distance_squared(mon->at, g_me);
            bool drawn = p->models[k].root != 0;
            int boundary = range + (drawn ? 2 : 0);
            if (range && d > boundary*boundary) continue;
            if (!limit) { visible[i] |= 1u << k; continue; }
            world_offer_partner(&view, limit, i, k, sqrtf(d), drawn);
        }
    }
    for (int j = 0; j < view.n; ++j)
        visible[view.best[j].peer] |= 1u << view.best[j].slot;
}

static void partner_update(Cpu *c, Peer *p, int i, unsigned visible) {
    int64_t t = p->last_rig_tick;
    for (int k = 0; k < WORLD_PARTNERS; ++k) {
        PartnerModel *model = &p->models[k];
        WorldPartner mon = p->party[k];
        if (!(visible & (1u << k))) mon.species = 0;
        if (mon.species && p->n_party && party_sample(p, 0)->at > p->party_at) {
            const WorldPartner *next = &party_sample(p, 0)->mons[k];
            if (!memcmp(next, &mon, offsetof(WorldPartner, at))) {
                float f = (float)(t - p->party_at) / (party_sample(p, 0)->at - p->party_at);
                for (int j = 0; j < 3; ++j) mon.at[j] += f * (next->at[j] - mon.at[j]);
                mon.at[3] += f * remainderf(next->at[3] - mon.at[3], 6.2831853f);
                mon.scale += f * (next->scale - mon.scale);
            }
        }
        if (model->root && (memcmp(&model->mon, &mon, offsetof(WorldPartner, at)) ||
            !partner_alive(model->root, model->serial))) {
            partner_render[i][k].parent = 0;
            partner_render[i][k].skin = 0;
            partner_drop(c, model);
        }
        if (!mon.species) continue;
        if (!model->root) {
            if (t < p->party_at || t < p->next_model) continue;
            p->next_model = t + 150;
            if (!partner_make(c, model, &mon)) continue;
        } else {
            partner_place(model->root, &mon);
            memcpy(model->mon.at, mon.at, sizeof mon.at);
            if (model->phase || !world_partner_flying(&p->party[k]))
                partner_fx(c, model, mon.scale);
        }
        if (model->root) {
            PartnerRender *r = &partner_render[i][k];
            RigState drawn = p->poses[k];
            int64_t delta = p->rig_time[k] - p->pose_at[k];
            int64_t interval = p->pose_at[k] - p->prev_at[k];
            if (delta < 0 && drawn.count && p->prev_pose[k].count && interval > 0 && interval < 650)
                rig_blend(&drawn, &p->prev_pose[k], &p->poses[k], 1 + (float)delta / interval);
            // Stop searching at a recall or appearance change.
            for (int j = 0; delta >= 0 && j < p->n_party && drawn.count; ++j) {
                const PartnerUpdate *u = party_sample(p, j);
                if (memcmp(&mon, &u->mons[k], offsetof(WorldPartner, at))) break;
                if (!u->poses[k].count) continue;
                int64_t span = u->at - p->pose_at[k];
                if (span > 0 && span < 650)
                    rig_blend(&drawn, &p->poses[k], &u->poses[k], (float)delta / span);
                break;
            }
            pthread_mutex_lock(&render_lock);
            r->pose = drawn;
            r->parent = *(const uint64_t *)(model->root + 0x58);
            pthread_mutex_unlock(&render_lock);
            uint64_t skin = r->skin;
            if (in_heap(skin) && *(const uint64_t *)(skin + 0x270) == r->parent) unfreeze(skin);
            partner_sound(c, p, k, model, r);
        }
    }
}

static void throw_peer_release(Cpu *c, int peer_idx) {
    Peer *p = &g_peers[peer_idx];
    if (p->rider_flash && p->own >= 0) ride_rim(c, g_own[p->own].owner, 0);
    p->rider_flash = p->displayed_ride = 0;
    p->audio = (PeerAudio){0};
    ride_drop(c, peer_idx);
    throw_show(c, p, false);
    if (p->spawn_wrapper) throw_drop_wrapper(c, p);
    p->held_item = p->spawn_item = 0;
    p->flight_at = 0;
    p->ball = (BallTrack){0};
    memset(p->appeared, 0, sizeof p->appeared);
    p->n_launch = 0;
    for (int k = 0; k < WORLD_PARTNERS; ++k) {
        partner_render[peer_idx][k].parent = 0;
        partner_render[peer_idx][k].skin = 0;
        partner_drop(c, &p->models[k]);
    }
    p->n_party = 0;
    p->party_at = p->next_model = p->last_rig_tick = p->party_clock_ms = 0;
    memset(p->missing, 0, sizeof p->missing);
    p->timing = (PartyTiming){0};
    memset(p->party, 0, sizeof p->party);
    memset(p->poses, 0, sizeof p->poses);
    p->held_vis = false;
    p->held_seen_ms = 0;
    p->ordered_hand = false;
}

static void throw_reset(void) {
    sending_partners = false;
    last_partners_ms = 0;
    pthread_mutex_lock(&throw_lock);
    memset(&g_local_throw, 0, sizeof g_local_throw);
    pthread_mutex_unlock(&throw_lock);
    memset(&g_sent_held, 0, sizeof g_sent_held);
}

// A partner uses the ordinary projectile for flight only. Its appearance,
// cry and recall have separate emitters. Match the weak handle and generation
// so an empty ball reusing the same storage keeps its normal audio.
static void bind_projectile_audio(Cpu *c, Peer *p, bool released, bool partner) {
    uint64_t obj = p->spawn_obj;
    if (!in_heap(obj)) return;
    uint64_t ref = *(const uint64_t *)(obj + 0x380);
    if (!in_heap(ref)) return;
    uint64_t emitter = *(const uint64_t *)(ref + 0x18) - 0x50;
    if (!in_heap(emitter) || *(const uint64_t *)emitter != 0x7004174fc8ull ||
        *(const uint64_t *)(emitter + 0x58) != ref) return;
    PeerAudio *mix = &p->audio;
    int k = 0;
    while (k < 8 && mix->projectiles[k].source.emitter != emitter) ++k;
    if (k == 8) k = mix->next++ % 8;
    mix->projectiles[k].owner = p->spawn_owner;
    mix->projectiles[k].serial = in_heap(p->spawn_owner) ? *(const uint64_t *)(p->spawn_owner+0x60) : 0;
    mix->projectiles[k].released = released;
    peer_volume(c, &mix->projectiles[k].source, emitter, mix->gain);
    pthread_mutex_lock(&throw_lock);
    ThrowObject *o = throw_find_locked(obj);
    if (o) {
        o->remote_emitter = emitter;
        o->silent = partner;
        o->emitter_serial = *(const uint64_t *)(emitter + 0x60);
    }
    pthread_mutex_unlock(&throw_lock);
}

static int ready_sound_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_connected && c->x[30] == 0x7001a77f64ull && in_heap(c->x[0]) &&
        *(const uint64_t *)c->x[0] == 0x7004174fc8ull) {
        bool silent = false;
        pthread_mutex_lock(&throw_lock);
        for (int i = 0; i < 64; ++i) {
            const ThrowObject *o = &g_throw_objmap[i];
            if (o->remote_emitter == c->x[0] && o->emitter_serial == *(const uint64_t *)(c->x[0]+0x60)) {
                silent = o->silent;
                if (!silent && in_heap(o->owner) && *(const uint64_t *)o->owner == MODEL_OBJ_VTABLE)
                    silent = !world_audible(throw_listener, (const float *)(o->owner+0xa0), 32);
                break;
            }
        }
        pthread_mutex_unlock(&throw_lock);
        // Keep cleanup events (STOP_*) even on the replay projectile.
        if (!silent || !guest_ptr(c->x[1])) return 0;
        const uint64_t *desc = (const uint64_t *)c->x[1];
        if (desc[2] < 5 || !guest_ptr(desc[1]) || desc[1] > GUEST_HI-5 ||
            memcmp((const void *)desc[1], "PLAY_", 5)) return 0;
        if (ENV("LARECOMP_WORLD_TEST"))
            LOG("[throw] suppressed remote projectile sound %llx\n", *(const uint64_t *)c->x[1]);
        c->x[0] = 0;
        return 1;
    }
    if (!g_connected || !in_heap(c->x[0]) || !guest_ptr(c->x[1]) ||
        *(const uint64_t *)c->x[0] != 0x7004175588ull) return 0;
    const uint64_t *name = (const uint64_t *)c->x[1];
    if (name[2] >= 5 && guest_ptr(name[1]) && name[1] <= GUEST_HI-5 &&
        !memcmp((const void *)name[1], "PLAY_", 5)) {
        uint64_t ref = *(const uint64_t *)(c->x[0]+0x1a8);
        for (int i = 0; i < NOWN; ++i) {
            RenderBinding *r = &g_render[i];
            uint64_t owner = r->owner;
            if (!owner || !in_heap(ref) || *(const uint64_t *)(ref+0x18) != owner+0x50) continue;
            pthread_mutex_lock(&render_lock);
            bool far = r->owner == owner && !world_audible(r->listener, r->draw, 32);
            pthread_mutex_unlock(&render_lock);
            if (far) { c->x[0] = 0; return 1; }
            break;
        }
    }
    // Only collapse an identical rapid retrigger from the same character.
    uint64_t event = *(const uint64_t *)c->x[1];
    if (event != 0x9672a902a5265005ull && event != 0xa93ae1b37a2ba3e3ull &&
        event != 0x22fa218c9e1ac11aull) return 0;
    static struct { uint64_t emitter, event, at; } recent[16];
    static unsigned next;
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&throw_lock);
    for (int i = 0; i < 16; ++i) {
        if (recent[i].emitter == c->x[0] && recent[i].event == event && now - recent[i].at < 65000000) {
            pthread_mutex_unlock(&throw_lock);
            c->x[0] = 0;
            return 1;
        }
    }
    unsigned slot = next++ % 16;
    recent[slot].emitter = c->x[0];
    recent[slot].event = event;
    recent[slot].at = now;
    pthread_mutex_unlock(&throw_lock);
    return 0;
}

static int throw_comp_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_game_is_la && in_heap(c->x[0]) && *(const uint64_t *)(uintptr_t)c->x[0] == THROW_VT_COMP)
        g_throw_comp = c->x[0];
    return 0;
}

static int throw_spawn_hook(Cpu *c, uint64_t addr) {
    uint64_t a = c->x[0];
    if (g_game_is_la || !in_heap(a)) return 0;
    uint64_t param = *(const uint64_t *)(uintptr_t)(a + 0x148);
    uint64_t wr = *(const uint64_t *)(uintptr_t)(a + 0x70);
    if (!in_heap(param) || !in_heap(wr)) return 0;
    uint16_t item = *(const uint16_t *)(uintptr_t)(param + 0xc0);
    if (!item || item > WORLD_THROW_MAX_ITEM) return 0;
    uint64_t previous = t_spawn_obj;
    t_spawn_obj = 0;
    rt_call_original(c, addr);
    uint64_t obj = t_spawn_obj;
    t_spawn_obj = previous;
    if (in_heap(obj)) {
        uint64_t owner = *(const uint64_t *)(uintptr_t)(a + 0x1c8);
        pthread_mutex_lock(&throw_lock);
        ThrowObject *o = &g_throw_objmap[g_throw_serial % 64];
        *o = (ThrowObject){.serial = ++g_throw_serial, .wrapper = wr, .obj = obj, .owner = owner, .item = item};
        pthread_mutex_unlock(&throw_lock);
    }
    return 1;
}

static int throw_base_ctor_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    t_spawn_obj = c->x[0];
    return 0;
}

static int throw_vis_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (c->x[30] != THROW_SETUP_VIS_LR || !in_heap(c->x[0])) return 0;
    pthread_mutex_lock(&throw_lock);
    ThrowObject *o = throw_find_locked(c->x[0]);
    if (o) {
        o->vt = *(const uint64_t *)(uintptr_t)o->obj;
        o->ready = g_frame;
    }
    pthread_mutex_unlock(&throw_lock);
    return 0;
}

// Remote objects never become the local player's held object.
static int throw_hand_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    // Only a native aim can start a hold. Any native hide of the
    // exact same object ends it (including swaps during aim).
    if (g_game_is_la || ((c->x[1] & 1) && c->x[30] != 0x7001a915e8ull)) return 0;
    pthread_mutex_lock(&throw_lock);
    ThrowObject *o = throw_find_locked(c->x[0]);
    if (o && (c->x[1] & 1)) {
        g_local_throw.held_obj = o->obj;
        g_local_throw.released_ms = 0;
        g_local_throw.item = o->item;
    } else if (g_local_throw.held_obj == c->x[0]) {
        g_local_throw.held_obj = 0;
    }
    pthread_mutex_unlock(&throw_lock);
    return 0;
}

static int throw_launch_hook(Cpu *c, uint64_t addr) {
    if (g_game_is_la || t_inject_throw) return 0;
    // Selection and recall both preload a fresh model. Only the actual
    // partner-ball launch promotes the selected generation to a field
    // partner. Remember it even if we join a lobby after the throw.
    if (addr == THROW_LAUNCH_BALL && c->x[30] == 0x7001a8ed50ull) {
        pthread_mutex_lock(&throw_lock);
        if (partners.selected >= 0) {
            PartnerSource *src = &partners.sources[partners.selected];
            if (src->level == g_level) src->launched = true;
            partners.selected = -1;
        }
        pthread_mutex_unlock(&throw_lock);
    }
    if (!g_connected) return 0;
    if (addr == THROW_LAUNCH_BASE && c->x[30] == THROW_BALL_CALL_LR) return 0;
    uint64_t obj = c->x[0], traj = c->x[1];
    if (!in_heap(obj) || !in_heap(traj)) return 0;
    uint64_t vt = *(const uint64_t *)(uintptr_t)obj;
    if (!is_throw_vt(vt)) return 0;
    pthread_mutex_lock(&throw_lock);
    ThrowObject *o = throw_find_locked(obj);
    if (o || g_local_throw.held_obj == obj) {
        uint8_t *b = g_local_throw.launch;
        b[0] = 'T'; b[1] = '1';
        uint16_t item = g_local_throw.held_obj == obj ? g_local_throw.item : o->item;
        memcpy(b + 2, &item, 2);
        b[4] = vt == THROW_VT_BALL;
        b[5] = 0;
        // The native launcher consumes bytes 0..0x4b. Do not transmit
        // uninitialized padding in the last word of the T1 record.
        memcpy(b + 10, (const void *)(uintptr_t)traj, 0x4c);
        memset(b + 10 + 0x4c, 0, 4);
        g_local_throw.pending = true;
        g_local_throw.ball = o && world_visual_ball(item,false) && !b[4] ? obj : 0;
        if (g_local_throw.ball) {
            g_local_throw.ball_serial = o->serial;
            g_local_throw.ball_begin = g_local_throw.ball_sent = plat_now_ns()/1000000ull;
            memcpy(g_local_throw.ball_pos,b+10,12);
        }
        if (g_local_throw.held_obj == obj) g_local_throw.held_obj = 0;
    }
    pthread_mutex_unlock(&throw_lock);
    return 0;
}

static void throw_incoming_pkt(uint64_t from, const uint8_t *b, int n, uint32_t area) {
    Peer *p = NULL;
    for (int i = 0; i < MAXPEER; ++i)
        if (g_peers[i].have && g_peers[i].id == from) { p = &g_peers[i]; break; }
    if (!p || !area || !p->area_ok || p->area != area || !p->play.n_snap) return;

    // T1 and legacy H1 have no timestamp. Use the most recent P2
    // so a release doesn't run ahead of the interpolated throwing arm.
    int64_t at = p->play.snap[p->play.n_snap - 1].ms;
    if (b[0] == 'T' && b[1] == '2') {
        world_ball_sample(&p->ball,b,n,area,at);
        return;
    }
    if (b[0] == 'B') {
        uint8_t expanded[PARTY_STAGING];
        if (b[1] == '4') {
            n = world_transcode_party(expanded, sizeof expanded, b, n, false);
            if (!n) return;
            b = expanded;
        }
        PartnerUpdate update = {0};
        uint32_t stamp;
        int base = WORLD_PARTNER_BYTES;
        if (n < base || !world_partners_decode(update.mons, &stamp, b, base, area)) return;
        if (b[1] == '3') {
            if (n < (int)WORLD_PARTY3_BYTES) return;
            memcpy(update.sizes, b+base, sizeof update.sizes);
            base = WORLD_PARTY3_BYTES;
            for (int i = 0; i < WORLD_PARTNERS; ++i)
                if (update.sizes[i].radius > 400 || update.sizes[i].height > 1000) return;
        }
        if (b[1] == '2' || (b[1] == '3' && n > base)) {
            if (!rig_decode(update.poses, update.mons, b+base, n-base, b[1] == '3')) return;
        } else if (n > base) {
            PartnerPose old;
            if (!partner_pose_decode(&old, b+base, n-base) || !update.mons[old.slot].species) return;
            RigState *r = &update.poses[old.slot];
            r->count = old.count;
            for (int i = 0; i < old.count; ++i) {
                r->animated[i] = RIG_ROTATION;
                for (int j = 0; j < 4; ++j) r->q[i][j] = old.q[i][j] / 127.f;
            }
        }
        update.at = world_time_near(at, stamp);
        int64_t last = p->n_party ? party_sample(p, p->n_party-1)->at : p->party_at;
        if ((last && update.at <= last) || update.at < at - 1200 || update.at > at + 500) return;
        int64_t received = (int64_t)(plat_now_ns() / 1000000ull);
        party_note_arrival(&p->timing, last ? update.at-last : 0, received-p->play.off_min-update.at);
        if (p->n_party == 16) {
            ++p->party_head;
            --p->n_party;
        }
        *party_sample(p, p->n_party++) = update;
        return;
    }
    uint16_t item;
    uint32_t tag;
    bool visible;
    if (world_held_decode(&item, &visible, &tag, b, n)) {
        if (tag != area || p->ordered_hand) return;
        if (p->held_item != item || p->held_vis != visible) p->held_at = at;
        p->held_item = item;
        p->held_vis = visible;
        p->held_seen_ms = plat_now_ns() / 1000000ull;
        return;
    }
    if (p->n_launch >= 4) return;
    int k = p->n_launch;
    if (!world_throw_decode(p->launches[k].traj, &item, &tag, b, n) || tag != area) return;
    p->launches[k].partner = b[4] != 0;
    p->launches[k].item = item;
    p->launches[k].at = at;
    p->ball = (BallTrack){0};
    if (world_visual_ball(item,false) && !b[4]) {
        p->ball.item = item;
        p->ball.start = p->ball.at = at;
        memcpy(p->ball.pos,p->launches[k].traj,12);
    }
    p->n_launch++;
    if (p->held_item == item) p->held_vis = false;
}

extern bool input_zr_down(void);
// Empty capture balls have no party pose stream. Sample only that local
// projectile, including its actual bounce. No receiving gameplay launch.
static void ball_send(int mode, uint32_t area, uint64_t ms) {
    uint8_t msg[WORLD_BALL_SAMPLE] = {'T','2'};
    bool send = false;
    pthread_mutex_lock(&throw_lock);
    uint64_t obj = g_local_throw.ball;
    if (obj && ms >= g_local_throw.ball_sent+85) {
        ThrowObject *o = throw_find_locked(obj);
        float pos[3];
        if (!o || o->serial != g_local_throw.ball_serial || ms > g_local_throw.ball_begin+2200 ||
            !is_throw_vt(*(const uint64_t *)obj) || *(const uint64_t *)obj!=o->vt) {
            g_local_throw.ball = 0;
        } else {
            memcpy(pos,(const void *)(obj+0x620),12);
            float d = wild_distance(g_local_throw.ball_pos,pos);
            if (!(d < 35*35)) g_local_throw.ball = 0;
            else if (d > .0004f) {
                uint32_t stamp = (uint32_t)ms;
                memcpy(msg+2,&area,4);
                memcpy(msg+6,&o->item,2);
                memcpy(msg+8,&stamp,4);
                memcpy(msg+12,pos,12);
                memcpy(g_local_throw.ball_pos,pos,12);
                g_local_throw.ball_sent = ms;
                send = true;
            }
        }
    }
    pthread_mutex_unlock(&throw_lock);
    if (!send) return;
    if (!mode) net_lobby_send_world(3,msg,sizeof msg);
    else {
        world_offset_replay(msg+12);
        throw_incoming_pkt(1,msg,sizeof msg,area);
    }
}

static void throw_send(int mode, uint32_t area, uint64_t ms) {
    uint8_t launch[WORLD_THROW_BYTES];
    bool aiming = input_zr_down();
    pthread_mutex_lock(&throw_lock);
    // A native action can disappear before its cancel hook. Give the
    // normal post-ZR windup time to launch before retiring a stale hold.
    if (!g_local_throw.held_obj || aiming) g_local_throw.released_ms = 0;
    else if (!g_local_throw.released_ms) g_local_throw.released_ms = ms;
    else if (ms - g_local_throw.released_ms >= 250) g_local_throw.held_obj = 0;
    bool pending = g_local_throw.pending;
    if (pending) memcpy(launch, g_local_throw.launch, sizeof launch);
    g_local_throw.pending = false;
    uint16_t item = g_local_throw.item;
    bool visible = g_local_throw.held_obj != 0;
    pthread_mutex_unlock(&throw_lock);

    if (!send_details || !area || (mode && mode != 2)) return;
    const char *test = mode == 2 ? ENV("LARECOMP_HELD_TEST") : NULL;
    uint64_t comp = g_throw_comp;
    if (!visible && in_heap(comp) && *(const uint64_t *)(uintptr_t)comp == THROW_VT_COMP) {
        uint16_t sel = *(const uint16_t *)(uintptr_t)(comp + 0x71c);
        item = *(const uint8_t *)(uintptr_t)(comp + 0x718) && *(const uint8_t *)(uintptr_t)(comp + 0x724)
               && sel <= WORLD_THROW_MAX_ITEM ? sel : 0;
        visible = item && test && atoi(test);
    }
    const char *loop = mode ? ENV("LARECOMP_THROW_LOOP") : NULL;
    if (mode && !(loop && atoi(loop)) && !(test && atoi(test))) return;
    if (pending && (!mode || (loop && atoi(loop)))) {
        memcpy(launch + 6, &area, 4);
        if (!mode) net_lobby_send_world(3, launch, sizeof launch);
        else {
            // Apply exactly the simulated avatar's translation, once.
            world_offset_replay(launch + 10);
            throw_incoming_pkt(1, launch, sizeof launch, area);
        }
    }
    ball_send(mode,area,ms);
    // Live P2 carries an ordered H2 on every close-range sample.
    if (!mode) return;
    bool changed = pending || g_sent_held.item != item || g_sent_held.visible != visible ||
                   g_sent_held.area != area;
    unsigned refresh = visible ? 200 : g_sent_held.repeat_hide ? 80 : 500;
    if (!changed && g_sent_held.ms && ms - g_sent_held.ms < refresh) return;
    g_sent_held.repeat_hide = !visible && g_sent_held.visible;
    g_sent_held.ms = ms;
    g_sent_held.area = area;
    g_sent_held.item = item;
    g_sent_held.visible = visible;
    uint8_t b[WORLD_HELD_BYTES] = {'H', '1'};
    memcpy(b + 2, &item, 2);
    b[4] = visible;
    memcpy(b + 6, &area, 4);
    throw_incoming_pkt(1, b, sizeof b, area);
}

// One factory request serves both a held item and a throw arriving during
// its setup. Wait for native readiness instead of creating a second object.
static bool throw_prepare(Cpu *c, Peer *p, uint16_t item) {
    if (!p->spawn_wrapper && p->spawn_item == item && g_frame - p->spawn_frame < THROW_TIMEOUT_FRAMES)
        return false; // Back off if this map cannot build the selected item.
    if (p->spawn_wrapper && p->spawn_item != item) {
        throw_show(c, p, false);
        throw_drop_wrapper(c, p);
    }
    if (!p->spawn_wrapper) {
        pthread_mutex_lock(&throw_lock);
        p->spawn_serial = g_throw_serial;
        pthread_mutex_unlock(&throw_lock);
        p->spawn_wrapper = throw_spawn_factory(c, item);
        p->spawn_item = item;
        p->spawn_frame = g_frame;
        return false;
    }
    if (p->spawn_obj) {
        if (throw_ready(p)) return true;
        throw_drop_wrapper(c, p);
        return false;
    }
    ThrowObject found = {0};
    pthread_mutex_lock(&throw_lock);
    for (int i = 0; i < 64; ++i) {
        const ThrowObject *o = &g_throw_objmap[i];
        if (o->serial > p->spawn_serial && o->wrapper == p->spawn_wrapper && o->item == item) {
            found = *o;
            break;
        }
    }
    pthread_mutex_unlock(&throw_lock);
    if (found.ready && g_frame - found.ready >= THROW_SETTLE_FRAMES && in_heap(found.obj) &&
        is_throw_vt(found.vt) && *(const uint64_t *)(uintptr_t)found.obj == found.vt) {
        p->spawn_obj = found.obj;
        p->spawn_vt = found.vt;
        p->spawn_owner = found.owner;
        bind_projectile_audio(c, p, false, false);
        return true;
    }
    if (g_frame - p->spawn_frame > THROW_TIMEOUT_FRAMES) throw_drop_wrapper(c, p);
    return false;
}

// Keep the mesh bound to our visual matrix only. Launching a remote
// party ball as an empty native ball let it capture in the receiver's save.
static void ball_draw(Peer *p, const float pos[3]) {
    RenderBinding *r = &g_render[p->own];
    pthread_mutex_lock(&render_lock);
    memcpy(r->flight,pos,sizeof r->flight);
    r->flying = true;
    r->held_owner = p->spawn_owner;
    pthread_mutex_unlock(&render_lock);
}

static bool ball_flight(Peer *p) {
    int64_t t = p->last_rig_tick, age = p->play.draw_t - p->flight_at;
    if (age < 0 || age > 3000 || !throw_ready(p) || !in_heap(p->spawn_owner)) return false;
    float pos[3];
    if (!p->flight_partner && p->ball.at > p->flight_at) {
        if (!world_ball_position(&p->ball,p->play.draw_t,pos)) return false;
        ball_draw(p,pos);
        return true;
    }
    int slot = -1;
    for (int k = 0; k < WORLD_PARTNERS; ++k)
        if (p->appeared[k] && p->appeared[k] >= p->flight_at - 150 &&
            (slot < 0 || p->appeared[k] > p->appeared[slot])) slot = k;
    if (!p->flight_partner || slot < 0) {
        if (!world_ball_predict(pos,p->flight_traj,age)) return false;
        ball_draw(p,pos);
        return true;
    }
    if (t - p->party_at > 650) return false;
    const WorldPartner *mon = &p->party[slot];
    if (!mon->species || mon->scale > 0.101f) return false;
    memcpy(pos, mon->at, sizeof pos);
    if (p->n_party && party_sample(p, 0)->at > p->party_at) {
        const WorldPartner *next = &party_sample(p, 0)->mons[slot];
        if (!memcmp(next, mon, offsetof(WorldPartner, at))) {
            float f = (float)(t - p->party_at) / (party_sample(p, 0)->at - p->party_at);
            for (int j = 0; j < 3; ++j) pos[j] += f * (next->at[j] - pos[j]);
        }
    }
    ball_draw(p,pos);
    return true;
}

static void throw_tick(Cpu *c, int mode, uint32_t area, uint64_t ms) {
    PartnerContact list[MAX_CONTACTS];
    pthread_mutex_lock(&throw_lock);
    memcpy(throw_listener, g_me, sizeof throw_listener);
    pthread_mutex_unlock(&throw_lock);
    throw_send(mode, area, ms);
    int count = partner_send(mode, area, ms, list);
    if (!party_interval) sending_partners = false;
    unsigned visible[MAXPEER] = {0};
    partner_visibility(area, ms, visible);
    for (int i = 0; i < MAXPEER; ++i) {
        Peer *p = &g_peers[i];
        if (!p->have || !p->area_ok || p->area != area || p->own < 0) {
            if (p->spawn_wrapper || p->n_launch || p->party_at || p->n_party) throw_peer_release(c, i);
            continue;
        }
        if (g_own[p->own].state != 3) continue;
        // A warped NPC controller can miss a physics step during re-entry.
        // Always sweep against the same feet position that we draw.
        if (g_own[p->own].draw_valid && !p->play.snap[p->play.ride_a].ride.type)
            list[count++] = trainer_contact(p->play.tgt);
        partner_update(c, p, i, visible[i]);
        for (int k = 0; k < WORLD_PARTNERS; ++k) {
            const PartnerModel *model = &p->models[k];
            if (model->root && model->phase == 2 && partner_render[i][k].skin &&
                partner_contact(&list[count], &model->mon, p->sizes[k])) ++count;
        }
        if (p->flight_at) {
            if (!p->n_launch && !p->held_vis && ball_flight(p)) continue;
            p->flight_at = 0;
            throw_show(c, p, false);
            throw_drop_wrapper(c, p);
        }
        if (p->n_launch) {
            int64_t age = p->play.draw_t - p->launches[0].at;
            if (age <= 1000 && (!throw_prepare(c, p, p->launches[0].item) || age < 0)) continue;
            if (age <= 1000) {
                throw_show(c, p, true);
                if (world_visual_ball(p->launches[0].item,p->launches[0].partner)) {
                    p->flight_at = p->launches[0].at;
                    p->flight_partner = p->launches[0].partner;
                    memcpy(p->flight_traj,p->launches[0].traj,sizeof p->flight_traj);
                    if (!ball_flight(p)) {
                        p->flight_at = 0;
                        throw_show(c,p,false);
                        throw_drop_wrapper(c,p);
                    }
                    if (ENV("LARECOMP_WORLD_TEST"))
                        LOG("[throw] visual ball partner=%d active=%d\n",p->flight_partner,!!p->flight_at);
                } else {
                    // Ordinary items still use their native projectile path.
                    throw_clear_held_binding(p);
                    bind_projectile_audio(c, p, true, p->launches[0].partner);
                    bool launched = throw_launch_obj(c, p->spawn_obj, p->launches[0].traj);
                    if (!launched) throw_show(c, p, false);
                    else if (ENV("LARECOMP_WORLD_TEST")) {
                        float pos[3];
                        memcpy(pos, p->launches[0].traj, sizeof pos);
                        LOG("[throw] peer=%d launched item=%x obj=%llx from %.2f %.2f %.2f\n", p->own,
                            p->spawn_item, (unsigned long long)p->spawn_obj, pos[0], pos[1], pos[2]);
                    }
                    throw_drop_wrapper(c, p);
                }
            }
            --p->n_launch;
            memmove(p->launches, p->launches + 1, p->n_launch * sizeof p->launches[0]);
            continue;
        }
        // H1 rides unreliable UDP. A dropped cancel must not survive
        // indefinitely while position packets continue or playback stalls.
        bool expired = ms > p->held_seen_ms + 900;
        if (expired) p->held_vis = false;
        if (!p->held_vis) {
            if (expired || p->play.draw_t >= p->held_at) {
                throw_show(c, p, false);
                if (p->spawn_wrapper) throw_drop_wrapper(c, p);
            }
            continue;
        }
        if (!throw_prepare(c, p, p->held_item) || p->play.draw_t < p->held_at) continue;
        if (!in_heap(p->spawn_owner) || *(const uint64_t *)(uintptr_t)p->spawn_owner != MODEL_OBJ_VTABLE) continue;
        pthread_mutex_lock(&render_lock);
        bool valid = g_render[p->own].hand_valid;
        pthread_mutex_unlock(&render_lock);
        throw_show(c, p, valid);
    }
    publish_contacts(list, count);
}

static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t x8) {
    uint64_t sx[32], snzcv = c->nzcv, r;
    __uint128_t sv[32];
    memcpy(sx, c->x, sizeof sx), memcpy(sv, c->v, sizeof sv);
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[8] = x8;
    guest_call(c, fn);
    r = c->x[0];
    memcpy(c->x, sx, sizeof sx), memcpy(c->v, sv, sizeof sv), c->nzcv = snzcv;
    return r;
}

static __thread uint64_t t_job_chr;
static int job_hook(Cpu *c, uint64_t addr) {
    uint64_t prev = t_job_chr;
    t_job_chr = c->x[0];
    rt_call_original(c, addr);
    t_job_chr = prev;
    return 1;
}

// The model maker call from a person's model job: ours made with an outfit heard get the player
// desc (shared body) instead of the senior's, so they can wear the player's items.
static int create_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (c->x[30] == 0x70025d8494ull && !g_game_is_la) ride_template(c);
    if (c->x[30] != NPC_MODEL_LR) return 0;
    uint64_t d = c->x[3];
    if (!guest_ptr(d)) return 0;
    uint64_t v0 = *(const uint64_t *)(uintptr_t)d, v1 = *(const uint64_t *)(uintptr_t)(d + 8);
    if (!guest_ptr(v0) || v1 <= v0) return 0;
    uint64_t sp = *(const uint64_t *)(uintptr_t)(v0 + 0x10);
    const char *path = guest_ptr(sp) ? (const char *)(uintptr_t)sp : "";
    if (!strstr(path, "tr0036_00_senpai_m.trmdl") && !strstr(path, "tr0037_00_senpai_f.trmdl")) return 0;
    Own *o = NULL;
    pthread_mutex_lock(&g_lock);
    // Prefer a recorded character identity. For an early job, bind only an
    // unclaimed pending request near its own navigator, never another live slot.
    for (int i = 0; i < NOWN && !o; i++)
        if (t_job_chr && g_own[i].state && g_own[i].chr == t_job_chr &&
            g_own[i].has_outfit && !g_own[i].modeled) o = &g_own[i];
    if (!o && t_job_chr) {
        float nearest = 1;
        for (int q = 0; q < 32; q++) {
            if (g_navchr[q] != t_job_chr || !in_heap(g_navq[q]) ||
                *(const uint64_t *)(uintptr_t)g_navq[q] != NAV_VTABLE) continue;
            const float *pos = (const float *)(uintptr_t)(g_navq[q] + 0x3e0);
            for (int i = 0; i < NOWN; i++) {
                Own *a = &g_own[i];
                if (a->state != 2 || !a->has_outfit || a->chr || a->modeled) continue;
                float x = pos[0] - a->at[0], z = pos[2] - a->at[2];
                float d = x*x + z*z;
                if (d < nearest && fabsf(pos[1] - a->at[1]) < 2) o = a, nearest = d;
            }
        }
    }
    if (o) o->chr = t_job_chr;
    int gender = 0;
    if (o) gender = o->gender, o->dressed = 1, o->modeled = 1;
    pthread_mutex_unlock(&g_lock);
    if (!o) return 0;
    uint64_t alloc = c->x[1];
    static __thread uint8_t *desc;
    if (!desc) desc = hle_alloc(0x200);
    memset(desc, 0, 0x200);
    gcall(c, PLAYER_DESC, alloc, (uint64_t)gender, 0, (uint64_t)(uintptr_t)desc);
    c->x[3] = (uint64_t)(uintptr_t)desc;
    rt_call_original(c, addr);
    pthread_mutex_lock(&g_lock);
    o->alloc = alloc, o->model = c->x[0], o->chr = t_job_chr;
    pthread_mutex_unlock(&g_lock);
    LOG("[world] mpplayer_%d made with the player's body: model %llx (%s)\n", o->k, (unsigned long long)c->x[0], gender ? "p2" : "p1");
    return 1;
}

// (2)+(3): on the person's owner, in its entity callback (the game's own order), make its
// dress-up component with the heard outfit and put the items on (adapted from LZ&A dress_owner).
static void dress_owner(Cpu *c, Own *o, uint64_t ent) {
    static __thread uint64_t *t;
    if (!t) t = hle_alloc(0x400);
    memset(t, 0, 0x400);
    uint64_t owner = *(const uint64_t *)(uintptr_t)(ent + 0x68), dctx = *(const uint64_t *)(uintptr_t)(ent + 0xb0), al = o->alloc;
    if (!in_heap(owner) || *(const uint64_t *)(uintptr_t)owner != MODEL_OBJ_VTABLE) {
        LOG("[world] mpplayer_%d: its entity %llx has no owner (%llx) - not dressed\n", o->k, (unsigned long long)ent, (unsigned long long)owner);
        return;
    }
#define T(i) ((uint64_t)(uintptr_t)&t[(i) * 2])
    uint64_t h0 = gcall(c, 0x700125be64ull, owner, al, 0, 0);
    if (in_heap(h0)) {
        gcall(c, 0x7000a17fa0ull, ent, 0, 0, T(0));
        if (in_heap(t[0])) {
            gcall(c, 0x70007802f0ull, T(1), t[0] + 0x58, 0, 0);
            gcall(c, 0x70009b3c84ull, T(2), T(1), 0, 0);
            gcall(c, 0x7000a1b5bcull, h0 + 0x1f0, T(2), 0, 0);
        }
        gcall(c, *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)h0 + 0xf0), h0, 0, 0, 0);
        gcall(c, 0x70009ae1c0ull, h0, 0, 0, T(3));
        gcall(c, 0x700125c614ull, *(const uint64_t *)(uintptr_t)(h0 + 0x200), T(3), 0, 0);
    }
    uint64_t h1 = gcall(c, 0x700125c050ull, owner, al, 0, 0);
    if (in_heap(h1)) {
        gcall(c, 0x7000a18014ull, ent, 0, 0, T(4));
        if (in_heap(t[8])) {
            gcall(c, 0x70007802f0ull, T(5), t[8] + 0x58, 0, 0);
            gcall(c, 0x70009a03f0ull, T(6), T(5), 0, 0);
            gcall(c, 0x70009eaa8cull, h1 + 0x1f0, T(6), 0, 0);
        }
        gcall(c, *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)h1 + 0xf0), h1, 0, 0, 0);
        gcall(c, 0x700099ecd4ull, h1, 0, 0, T(7));
        gcall(c, 0x700125cd08ull, *(const uint64_t *)(uintptr_t)(h1 + 0x200), T(7), 0, 0);
    }
    uint64_t h2 = gcall(c, 0x700142f590ull, owner, al, 0, 0);
    if (in_heap(h2)) {
        gcall(c, 0x7000a18098ull, ent, 0, 0, T(11));
        if (in_heap(t[22])) {
            gcall(c, *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)t[22] + 0x10), t[22], 0, 0, T(12));
            gcall(c, 0x70014300dcull, T(13), T(12), 0, 0);
            gcall(c, 0x700142fad0ull, h2 + 0x1f0, T(13), 0, 0);
        }
        gcall(c, *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)h2 + 0xf0), h2, 0, 0, 0);
        gcall(c, 0x700142d920ull, h2, 0, 0, T(14));
        gcall(c, 0x700142f8a0ull, *(const uint64_t *)(uintptr_t)(h2 + 0x200), T(14), 0, 0);
    }
    uint8_t *pr = (uint8_t *)&t[0x40];
    if (in_heap(h0)) gcall(c, 0x70009ae1c0ull, h0, 0, 0, T(8)), gcall(c, 0x70009b196cull, (uint64_t)(uintptr_t)pr, T(8), 0, 0);
    if (in_heap(h1)) gcall(c, 0x700099ecd4ull, h1, 0, 0, T(9)), gcall(c, 0x70009b166cull, (uint64_t)(uintptr_t)(pr + 0x10), T(9), 0, 0);
    if (in_heap(h2)) gcall(c, 0x700142d920ull, h2, 0, 0, T(15)), gcall(c, 0x700142def0ull, (uint64_t)(uintptr_t)(pr + 0x40), T(15), 0, 0);
#undef T
    memcpy(pr + 0x50, &o->outfit[11], 8);
    pr[0x58] = (uint8_t)o->gender;
    uint64_t comp = gcall(c, DRESS_MAKE, owner, dctx, (uint64_t)(uintptr_t)pr, 0);
    o->owner = owner;
    if (o->remote) set_opacity(c, o, 0);
    int n = 0;
    for (int i = 0; i < 11 && in_heap(comp); i++) {
        if (!o->outfit[i] || o->outfit[i] == EMPTY_HASH) continue;
        t[0x60] = o->outfit[i];
        gcall(c, MODEL_BUILD, comp, (uint64_t)(uintptr_t)&t[0x60], 0, 0);
        n++;
    }
    memcpy(o->worn, o->outfit, sizeof o->worn);
    o->comp = in_heap(comp) ? comp : 0;
    LOG("[world] mpplayer_%d dressed: owner %llx, dress-up %llx, %d items\n", o->k, (unsigned long long)owner,
        (unsigned long long)comp, n);
}

static int entity_hook(Cpu *c, uint64_t addr) {
    uint64_t ent = guest_ptr(c->x[1]) ? *(const uint64_t *)(uintptr_t)c->x[1] : 0;
    Own *o = NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < NOWN && !o && in_heap(ent); i++)
        if (g_own[i].dressed == 1 && !g_own[i].comp && g_own[i].chr == c->x[0]) o = &g_own[i];
    if (o) o->dressed = 2;
    pthread_mutex_unlock(&g_lock);
    if (!o) return 0;
    rt_call_original(c, addr);  // (the person's own setup first: then its owner is ready)
    dress_owner(c, o, ent);
    return 1;
}

// Its parts drawn: LOD 0 in the mask when the shared player body has none (else nothing draws).
static void lod_show(Own *o) {
    if (!in_heap(o->owner)) return;
    const uint64_t *b = (const uint64_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(o->owner + 0xf0 + 0xe8);
    const uint64_t *e = (const uint64_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(o->owner + 0xf0 + 0xf0);
    if (!in_heap((uint64_t)(uintptr_t)b) || e < b || e - b > 256) return;
    for (const uint64_t *q = b; q < e; q++) {
        uint64_t cp = *q - 0x48;
        if (!in_heap(cp) || *(const uint64_t *)(uintptr_t)cp != 0x70041801a0ull) continue;
        uint64_t l = *(const uint64_t *)(uintptr_t)(cp + 0x1f0);
        if (!in_heap(l)) continue;
        uint64_t *mask = (uint64_t *)(uintptr_t)(l + 0x178);
        // An active controller can retain a valid mask while the render
        // pass is disabled. Leave parked and pending owners alone.
        if (o->remote && o->draw_valid) *(uint8_t *)(l + 0x180) = 1;
        if (!*mask) {
            *mask = 1;
            if (!o->lod_set) o->lod_set = 1, LOG("[world] mpplayer_%d: its LOD controller %llx had no LOD - LOD 0 shown\n", o->k, (unsigned long long)l);
        }
    }
}

// The field visibility job writes owner+0x33c *after* the camera tick.
// If a remote trainer leaves the view, suspending the skeleton here
// prevents its bounds from ever following the next network sample.
// Keep the job running only for live, dressed peer owners. Ordinary
// NPCs and retired slots keep the game's visibility decision.
static int trainer_sleep_hook(Cpu *c, uint64_t addr) {
    bool disable = addr == 0x700299d180ull;
    if (!g_connected || !in_heap(c->x[0]) ||
        (disable ? (c->x[1] & 1) != 0 : c->x[30] != 0x7001d10ec0ull)) return 0;
    uint64_t ref = *(const uint64_t *)(c->x[0] + 0x1a8);
    if (!in_heap(ref)) return 0;
    for (int i = 0; i < NOWN; ++i) {
        uint64_t owner = g_render[i].owner;
        if (owner && *(const uint64_t *)(owner + 0x58) == ref &&
            *(const uint64_t *)(ref + 0x18) == owner + 0x50) {
            // Reject a late LOD disable between the camera and mesh jobs.
            // Explicit hiding (basket, fade, release) still uses material alpha.
            if (disable) { c->x[1] = 1; return 0; }
            c->x[0] = 0;
            return 1;
        }
    }
    if (disable) return 0;
    for (int i = 0; i < MAXPEER; ++i) {
        uint64_t skin = mounts[i].skin;
        if (skin && *(const uint64_t *)(ref+0x18) == skin+0x50 && *(const uint64_t *)(skin+0x58) == ref) {
            c->x[0] = 0;
            return 1;
        }
    }
    for (int i = 0; i < MAXPEER; ++i) for (int k = 0; k < WORLD_PARTNERS; ++k) {
        PartnerRender *r = &partner_render[i][k];
        uint64_t skin = r->skin;
        if (skin && *(const uint64_t *)(ref+0x18) == skin+0x50 &&
            *(const uint64_t *)(skin+0x58) == ref && r->parent && *(const uint64_t *)(skin+0x270) == r->parent) {
            c->x[0] = 0;
            return 1;
        }
    }
    return 0;
}

static void unfreeze(uint64_t owner) {
    if (!in_heap(owner) || *(const uint64_t *)(uintptr_t)owner != MODEL_OBJ_VTABLE) return;
    uint8_t *f = (uint8_t *)(uintptr_t)(owner + 0x33c);
    if (*f) *f = 0;
}

// NPC alpha component. The native setter iterates every model part, updates
// ObjectAlpha and enables dithering while alpha is below 1.
#define ALPHA_VTABLE 0x7004145c70ull
#define APPLY_ALPHA 0x7001adb280ull
static void set_opacity(Cpu *c, Own *o, float alpha) {
    if (!in_heap(o->owner) || *(const uint64_t *)(uintptr_t)o->owner != MODEL_OBJ_VTABLE) return;
    const uint64_t *b = *(const uint64_t **)(uintptr_t)(o->owner + 0x1d8);
    const uint64_t *e = *(const uint64_t **)(uintptr_t)(o->owner + 0x1e0);
    if (!in_heap((uintptr_t)b) || e < b || e - b > 256) return;
    for (; b != e; b++) {
        uint64_t cp = *b - 0x48;
        if (!in_heap(cp) || *(const uint64_t *)(uintptr_t)cp != ALPHA_VTABLE) continue;
        __uint128_t save = c->v[0];
        memcpy(&c->v[0], &alpha, sizeof alpha);
        gcall(c, APPLY_ALPHA, cp, 0, 0, 0);
        c->v[0] = save;
        if (o->opacity < 1 && alpha == 1 && ENV("LARECOMP_WORLD_TEST")) LOG("[world] mpplayer_%d fade complete\n", o->k);
        o->opacity = alpha;
        break;
    }
}

static uint64_t *g_hash_slot;
static void anim_set(Cpu *c, uint64_t actl, uint64_t fn, uint64_t hash, float f, uint32_t i) {
    if (!in_heap(actl)) return;
    uint64_t av = *(const uint64_t *)(uintptr_t)actl;
    if (av != ANIM_VTABLE && !(applying_wild && av == WILD_ANIM)) return;
    if (!g_hash_slot) g_hash_slot = hle_alloc(16);
    g_hash_slot[0] = hash;
    uint64_t sx[32], snzcv = c->nzcv;
    __uint128_t sv[32];
    memcpy(sx, c->x, sizeof sx), memcpy(sv, c->v, sizeof sv);
    c->x[0] = actl, c->x[1] = (uint64_t)(uintptr_t)g_hash_slot, c->x[2] = i;
    memset(&c->v[0], 0, 16), memcpy(&c->v[0], &f, 4);
    guest_call(c, fn);
    memcpy(c->x, sx, sizeof sx), memcpy(c->v, sv, sizeof sv), c->nzcv = snzcv;
}

static const float k_mf_speed[11] = {0, 0.25f, 0.52f, 0.82f, 1.12f, 1.45f, 1.83f, 2.30f, 2.90f, 3.71f, 4.84f};
static float mf_for(float v) {
    if (v <= 0) return 0;
    for (int i = 1; i < 11; i++)
        if (v <= k_mf_speed[i]) return (i - 1 + (v - k_mf_speed[i - 1]) / (k_mf_speed[i] - k_mf_speed[i - 1])) * 0.1f;
    return 1.0f;
}

static void cc_warp(Cpu *c, uint64_t cc, const float at[3], float yaw) {
    if (!warp_vec) warp_vec = hle_alloc(32);
    float *w = warp_vec;
    w[0] = at[0], w[1] = at[1], w[2] = at[2], w[3] = 0, w[4] = 0, w[5] = sinf(yaw * 0.5f), w[6] = 0, w[7] = cosf(yaw * 0.5f);
    guest_call_saved(c, CC_WARP, cc, (uint64_t)(uintptr_t)w, (uint64_t)(uintptr_t)(w + 4), 0, 0);
}

static bool outfit_any(const uint64_t *h) {
    for (int i = 0; h && i < 12; i++)
        if (h[i] && h[i] != EMPTY_HASH) return true;
    return false;
}
static bool needs_remake(const uint64_t *worn, const uint64_t *outfit) {
    for (int j = 0; j < 12; j++)
        if (worn[j] && worn[j] != EMPTY_HASH && (!outfit[j] || outfit[j] == EMPTY_HASH)) return true;
    return worn[11] != outfit[11];
}
// Their outfit heard: store it when the person can still take it; 1 when it must be remade dressed.
static int pla_world_outfit(int i, const uint64_t *outfit) {
    if (i < 0 || i >= NOWN || !outfit_any(outfit)) return 0;
    pthread_mutex_lock(&g_lock);
    Own *o = &g_own[i];
    int r = 0;
    if (o->state == 1 || ((o->state == 2) && !o->modeled) || (o->dressed && !o->comp))
        memcpy(o->outfit, outfit, sizeof o->outfit), o->has_outfit = 1;
    else if (o->comp) {
        if (needs_remake(o->worn, outfit)) r = 1;
        else if (memcmp(o->outfit, outfit, sizeof o->outfit)) memcpy(o->outfit, outfit, sizeof o->outfit), o->redress = 1;
    } else if (o->state == 3 || o->state == 4) r = 1;
    pthread_mutex_unlock(&g_lock);
    return r;
}

// ---- their state ('S1'): our anim parameters watched as the game sets them, sent, and set on
// their person at the moment they are drawn there (adapted from LZ&A hle/pla_npc.c, MIT).
#define PLAYER_ANIM_VTABLE 0x7004147468ull
#define PLAYER_CC_VTABLE 0x700413db58ull
#define PLAYER_CC_CROUCH 0x7001a0d110ull
#define PLAYER_CC_SWIM 0x7001a16cf4ull
#define ANIM_SET_INT 0x7001951334ull
#define ANIM_SET_BOOL 0x700195bd74ull
#define ANIM_SET_TRIGGER 0x700194f4d4ull
static const char *const k_mirror[] = {
    "rolling_direction_int", "set_squat_bool", "swim_bool", "swim_action_int", "dive_bool", "set_ride_bool", "ride_type_int",
    "ride_action_bool", "ride_action_int", "ride_dive_bool", "aerial", "aerial_type_int", "landing_type_int", "down_bool",
    "slipdown_bool", "slipdown_int", "rolling_triger", "upperbody_one_action_trigger", "double_jump_trigger",
};
static uint64_t g_mirror_hash[NMIRROR];
static int g_mirror_hash_ready;
static void mirror_hashes_init(void) {
    if (g_mirror_hash_ready) return;
    for (int k = 0; k < NMIRROR; k++) g_mirror_hash[k] = fnv64(k_mirror[k]);
    g_mirror_hash_ready = 1;
}
static pthread_mutex_t mirror_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_my_state[NMIRROR], g_my_state_seq;
static uint64_t g_trigger_ms[NMIRROR];
static char g_my_type[NMIRROR];
static int mirror_index(uint64_t h) {
    mirror_hashes_init();
    for (int k = 0; k < NMIRROR; k++)
        if (g_mirror_hash[k] == h) return k;
    return -1;
}
static void record_state(int k, char type, uint32_t value) {
    if (k < 0) return;
    pthread_mutex_lock(&mirror_lock);
    if (type == 'T') {
        value = g_my_state[k] + 1;
        g_trigger_ms[k] = plat_now_ns()/1000000ull;
    }
    if (type == 'B') value &= 1;
    if (g_my_type[k] != type || g_my_state[k] != value) {
        g_my_state[k] = value;
        g_my_type[k] = type;
        if (k == 5 || k == 6)
            active_ride = g_my_state[5] && g_my_state[6] <= RIDE_TYPES ? g_my_state[6] : 0;
        g_my_state_seq++;
    }
    pthread_mutex_unlock(&mirror_lock);
}
static void wild_play(Cpu *c, uint64_t anim, uint8_t move, unsigned action) {
    if (!in_heap(anim) || *(const uint64_t *)anim != WILD_ANIM) return;
    applying_wild = true;
    anim_set(c, anim, ANIM_SET_FLOAT, WILD_MOVE_HASH, move/32.0f, 0);
    if (action == WILD_STOP)
        anim_set(c, anim, ANIM_SET_TRIGGER, WILD_STOP_TRIGGER, 0, 1);
    else if (action == WILD_LEFT || action == WILD_RIGHT) {
        anim_set(c, anim, ANIM_SET_FLOAT, WILD_TURN_HASH, action == WILD_LEFT ? -1 : 1, 0);
        anim_set(c, anim, ANIM_SET_TRIGGER, WILD_TURN_TRIGGER, 0, 1);
    }
    applying_wild = false;
    if (action && ENV("LARECOMP_WILD_TEST")) LOG("[wild] native action=%u move=%u\n", action, move);
}

static void my_set(Cpu *c, char type) {
    if (type == 'T') wild_record(c, type);
    uint64_t a = c->x[0];
    if (!in_heap(a) || *(const uint64_t *)(uintptr_t)a != PLAYER_ANIM_VTABLE || !in_heap(c->x[1])) return;
    record_state(mirror_index(*(const uint64_t *)(uintptr_t)c->x[1]), type, (uint32_t)c->x[2]);
}
static void my_flag(const char *name, uint32_t v) {
    record_state(mirror_index(fnv64(name)), 'B', v);
}
static int crouch_hook(Cpu *c, uint64_t addr) {
    uint64_t cc = c->x[0];
    rt_call_original(c, addr);
    if (in_heap(cc) && *(const uint64_t *)(uintptr_t)cc == PLAYER_CC_VTABLE) my_flag("set_squat_bool", *(const uint8_t *)(uintptr_t)(cc + 0x910) != 0);
    return 1;
}
static int swim_hook(Cpu *c, uint64_t addr) {
    uint64_t cc = c->x[0];
    rt_call_original(c, addr);
    if (in_heap(cc) && *(const uint64_t *)(uintptr_t)cc == PLAYER_CC_VTABLE) my_flag("swim_bool", *(const uint32_t *)(uintptr_t)(cc + 0x918) == 1);
    return 1;
}
static int myset_f(Cpu *c, uint64_t addr) {
    (void)addr;
    wild_record(c, 'F');
    // NPC AI must not turn the gait back to idle between the camera and pose jobs.
    if (in_heap(c->x[1]) && *(const uint64_t *)(uintptr_t)c->x[1] == MOVE_FRONT) {
        if (in_heap(c->x[0]) && *(const uint64_t *)(uintptr_t)c->x[0] == PLAYER_ANIM_VTABLE) {
            float gait;
            memcpy(&gait, &c->v[0], 4);
            if (isfinite(gait)) g_player_gait = fminf(1, fmaxf(0, gait));
            return 0;
        }
        for (int i = 0; i < NOWN; i++) {
            RenderBinding *r = &g_render[i];
            if (r->actl && r->actl == c->x[0]) {
                pthread_mutex_lock(&render_lock);
                if (r->actl == c->x[0]) memcpy(&c->v[0], &r->move_front, 4);
                pthread_mutex_unlock(&render_lock);
                break;
            }
        }
    }
    return 0;
}
static int myset_i(Cpu *c, uint64_t addr) { (void)addr; my_set(c, 'I'); return 0; }
static int myset_b(Cpu *c, uint64_t addr) { (void)addr; my_set(c, 'B'); return 0; }
static int myset_t(Cpu *c, uint64_t addr) { (void)addr; my_set(c, 'T'); return 0; }
int pla_world_my_state(uint8_t *idx, char *type, uint32_t *val, int max, uint32_t *seq) {
    int n = 0;
    pthread_mutex_lock(&mirror_lock);
    uint64_t now = plat_now_ns()/1000000ull;
    for (int k = 0; k < NMIRROR && n < max; k++) {
        if (!g_my_type[k] || !world_action_live(g_my_type[k], g_trigger_ms[k], now)) continue;
        idx[n] = (uint8_t)k;
        type[n] = g_my_type[k];
        val[n++] = g_my_state[k];
    }
    if (seq) *seq = g_my_state_seq;
    pthread_mutex_unlock(&mirror_lock);
    return n;
}

// ModelObject::worldMatrix returns four vector registers, including the transform
// the pose callers at 0x70029abfcc / 0x70029ac084 are about to store at sk+0x410.
// Bind by the actual owner, never by scanning nearby characters or writing their bodies.
#define MODEL_MATRIX 0x7002952bd8ull
static void put_axes(float *m, const float *at, float yaw) {  // (axes turned to yaw about y, keeping lengths; position)
    float sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]),
          sz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    float cy = cosf(yaw), sn = sinf(yaw);
    m[0] = cy * sx, m[1] = 0, m[2] = -sn * sx;
    m[4] = 0, m[5] = sy, m[6] = 0;
    m[8] = sn * sz, m[9] = 0, m[10] = cy * sz;
    m[12] = at[0], m[13] = at[1], m[14] = at[2];
}
static void compose_joint(float *m, const float *parent, const float *scale,
                          const float *q, const float *t);
static int matrix_hook(Cpu *c, uint64_t addr) {
    uint64_t owner = c->x[0];
    if (!owner || owner == g_player_owner) return 0;
    float draw[4], hand[16], scale[3];
    bool matched_body = false, matched_hand = false, mounted = false;
    float saddle[4];
    for (int i = 0; i < NOWN; i++) {
        RenderBinding *r = &g_render[i];
        if (r->owner == owner) {
            pthread_mutex_lock(&render_lock);
            if (r->owner == owner) {
                memcpy(draw, r->draw, sizeof draw);
                // A stationary camera can cache a failed visibility test.
                // Keep only the update proxy at the camera target. The mesh,
                // bones and spatial audio always use the remote transform.
                if (c->x[30] == 0x700299d070ull) memcpy(draw, r->listener, sizeof r->listener);
                matched_body = true;
                mounted = r->mounted;
                if (mounted) memcpy(saddle, r->saddle, sizeof saddle);
            }
            pthread_mutex_unlock(&render_lock);
            break;
        }
        if (r->held_owner == owner) {
            pthread_mutex_lock(&render_lock);
            if (r->held_owner == owner && r->flying) {
                memcpy(draw, r->flight, sizeof r->flight);
                pthread_mutex_unlock(&render_lock);
                rt_call_original(c, addr);
                memcpy(&c->v[3], draw, sizeof r->flight);
                return 1;
            }
            if (r->held_owner == owner && r->hand_valid) {
                memcpy(draw, r->draw, sizeof draw);
                memcpy(hand, r->hand_mat, sizeof hand);
                memcpy(scale, r->hand_scale, sizeof scale);
                matched_hand = true;
            }
            pthread_mutex_unlock(&render_lock);
            break;
        }
    }
    if (!matched_body && !matched_hand) return 0;
    // The mesh pass (2997e0c) fetches its own transform for each dressed
    // part. It must agree with the skeleton even when physics is parked.
    // 280d370 supplies the positional sound component. Using its native
    // controller matrix here put distant footsteps under the listener.
    if (matched_body && c->x[30] != 0x700280d370ull && c->x[30] != 0x700299d070ull && c->x[30] != 0x7002997e0cull && c->x[30] != 0x70029abef4ull &&
        c->x[30] != 0x70029abfccull && c->x[30] != 0x70029ac084ull) return 0;
    // Both character and projectile sound components resolve their
    // emitter through this matrix getter. Place the trainer source at
    // chest height, including on a moving saddle. Attached item sounds
    // already follow the wrist, released items follow their own object.
    if (matched_body && c->x[30] == 0x700280d370ull) draw[1] += mounted ? .55f : 1.05f;
    else if (matched_body) unfreeze(owner);
    if (matched_hand) {
        // The last wrist sample is relative to the trainer. A culled
        // skin can skip updates while P2 keeps moving and turning.
        world_hand_matrix(hand, draw, scale);
        // Only override the returned world matrix. Writing world coordinates
        // into the attachment's local SRT corrupts its transform after release.
        // Keep the actual item's world scale. The attachment is 1 for
        // a Poke Ball and 5/8 for an Oran Berry. The peer's hand supplies
        // orientation and translation only.
        rt_call_original(c, addr);
        float native[16];
        memcpy(native, c->v, sizeof native);
        for (int j = 0; j < 3; ++j) {
            float *axis = hand + 4*j;
            const float *src = native + 4*j;
            float len = axis[0]*axis[0] + axis[1]*axis[1] + axis[2]*axis[2];
            float size = src[0]*src[0] + src[1]*src[1] + src[2]*src[2];
            if (len > 1e-8f && size > 0 && isfinite(size)) {
                float scale = sqrtf(size / len);
                for (int k = 0; k < 3; ++k) axis[k] *= scale;
            }
        }
        memcpy(c->v, hand, sizeof hand);
        return 1;
    }
    rt_call_original(c, addr);
    float m[16];
    memcpy(m, c->v, sizeof m);
    if (mounted) {
        static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        compose_joint(m, identity, (float[]){1,1,1}, saddle, draw);
    } else put_axes(m, draw, draw[3]);
    memcpy(c->v, m, sizeof m);
    return 1;
}

static void state_heard(Peer *p, uint32_t ms, int n, const uint8_t *idx, const char *type, const uint32_t *val) {
    for (int j = 0; j < n; j++) {
        int k = idx[j];
        if (k >= NMIRROR || type[j] != "IBBIBBIBIBIIIBBITTT"[k]) continue;
        if (p->heard_type[k] && (int32_t)(ms - p->heard_at[k]) <= 0) continue;
        p->heard_at[k] = ms;
        if (p->heard_type[k] && p->heard_val[k] == val[j]) continue;
        p->heard_type[k] = type[j], p->heard_val[k] = val[j];
        if (p->nsq == 128) {
            memmove(p->sq, p->sq + 1, 127 * sizeof p->sq[0]);
            p->nsq--;
        }
        int i = p->nsq++;
        while (i && (int32_t)(ms - p->sq[i-1].ms) < 0) {
            p->sq[i] = p->sq[i-1];
            i--;
        }
        p->sq[i].ms = ms, p->sq[i].k = (uint8_t)k;
        p->sq[i].type = type[j], p->sq[i].val = val[j];
    }
}
static void mirror_apply_one(Cpu *c, Own *o, int k, char type, uint32_t val) {
    if (k >= 5 && k <= 9) return;  // The detached ride and trainer palettes already carry these actions.
    uint64_t fn = type == 'I' ? ANIM_SET_INT : type == 'B' ? ANIM_SET_BOOL : ANIM_SET_TRIGGER;
    if (getenv("LARECOMP_WORLD_TEST")) LOG("[world] test mirror %d %c %u\n", k, type, val);
    anim_set(c, o->actl, fn, g_mirror_hash[k], 0, val);
}
static void state_apply(Cpu *c, Peer *p) {
    Own *o = &g_own[p->own];
    if (!o->draw_valid || !o->actl || *(const uint64_t *)(uintptr_t)o->actl != ANIM_VTABLE) return;
    int j = 0;
    for (; j < p->nsq; j++) {
        int64_t age = p->play.draw_t - world_time_near(p->play.draw_t, p->sq[j].ms);
        if (age < 0) break;
        int k = p->sq[j].k;
        char type = p->sq[j].type;
        uint32_t value = p->sq[j].val;
        p->due_type[k] = type, p->due_val[k] = value;
        RideModel *mount = &mounts[p-g_peers];
        if (mount->type && k >= 10 && k <= 12) {
            // Mounted poses already contain aerial and landing actions.
            // The standing trainer graph would also post human landing FX.
            if (k == 10) {
                const char *event = world_ride_air(mount->type, (int32_t)value, &mount->airborne);
                if (p->bound && age < 200) ride_cue(c,p,mount,event);
            }
            continue;
        }
        if (k == 18 && type == 'T' && mounts[p-g_peers].type == 2) {
            if (p->bound && age < 200) mounts[p-g_peers].double_jump = true;
            continue;
        }
        if (p->bound && (type != 'T' || (age < 200 && world_audible(g_me, p->play.tgt, 28)))) {
            mirror_apply_one(c, o, k, type, value);
            o->active_type[k] = type;
        }
    }
    if (j) memmove(p->sq, p->sq + j, (p->nsq - j) * sizeof p->sq[0]), p->nsq -= j;
    if (p->bound) return;
    // Reset sticky flags on a recycled model. Never replay old one-shot actions
    // and never consume changes dated after the current playback time.
    for (int k = 0; k < NMIRROR; k++) {
        if (mounts[p-g_peers].type && k >= 10 && k <= 12) continue;
        char type = p->due_type[k] ? p->due_type[k] : o->active_type[k];
        if (type && type != 'T') mirror_apply_one(c, o, k, type, p->due_type[k] ? p->due_val[k] : 0);
        o->active_type[k] = p->due_type[k];
    }
    p->bound = true;
}

static void person_draw_update(Cpu *c, Peer *p) {
    Own *o = &g_own[p->own];
    if (!o->comp || !o->owner || !o->actl ||
        *(const uint64_t *)(uintptr_t)o->actl != ANIM_VTABLE) return;
    const float *target = p->play.tgt;
    uint64_t ms = plat_now_ns() / 1000000ull;
    float mf = world_native_gait(p->play.tgt_gait, p->play.snap[p->play.ride_a].ride.type != 0, g_me, target);
    publish_pose(o, &p->play);
    peer_audio_tick(c, p, o->owner);
    // Native PostEvent also calls this update. Refresh between events
    // while the hidden movement controller is parked or asleep, so
    // sustained sounds keep following the visual actor as it travels.
    if ((o->detached || mounts[p-g_peers].type) && (g_frame & 1) == 0) {
        uint64_t emitter = character_emitter(o->owner);
        if (emitter && *(const uint64_t *)(emitter+0x1a8) == *(const uint64_t *)(o->owner+0x58))
            gcall(c, 0x700280d21cull, emitter, 0, 0, 0);
    }
    ride_update(c, p, ms);
    if (!o->stopped) {
        guest_call_saved(c, NAV_STOP, o->nav, 0, 0, 0, 0);
        o->stopped = true;
    }
    if (o->cc && *(const uint64_t *)(uintptr_t)o->cc == CC_VTABLE) {
        // The native NPC animation accumulates root motion relative to its
        // controller. Our sample already includes this displacement.
        memset((void *)(uintptr_t)(o->owner + 0xd0), 0, 12);
        *(uint8_t *)(uintptr_t)(o->owner + 0xe0) = 1;
        float x = g_me[0]-target[0], y = g_me[1]-target[1], z = g_me[2]-target[2];
        float radius = o->detached ? CONTACT_IN : CONTACT_OUT;
        if (p->play.snap[p->play.ride_a].ride.type || x*x + y*y + z*z > radius*radius) {
            float px = g_me[0]-o->parked[0], pz = g_me[2]-o->parked[2];
            if (!o->detached || px*px + pz*pz > 4 || fabsf(g_me[1]-o->parked[1]) > 1.5f)
                park_controller(c, o);
            o->detached = true;
        } else {
            o->detached = false;
            const float *pos = (const float *)(uintptr_t)(o->owner + 0xa0);
            float dx = pos[0]-target[0], dz = pos[2]-target[2];
            const float *forward = (const float *)(o->owner + 0x90);
            float turn = remainderf(atan2f(forward[0], forward[2]) - target[3], 6.2831853f);
            if (!o->anchored || dx*dx + dz*dz > 0.0001f || fabsf(pos[1]-target[1]) > 0.02f ||
                fabsf(turn) > 0.02f) {
                cc_warp(c, o->cc, target, target[3]);
                o->anchored = true;
            }
        }
    }
    anim_set(c, o->actl, ANIM_SET_FLOAT, MOVE_FRONT, mf, 0);
    if (!o->fade_tick) {
        o->fade_tick = ms;
        LOG("[world] remote %d ready at %.2f %.2f %.2f\n", o->k, target[0], target[1], target[2]);
    }
    uint64_t dt = ms - o->fade_tick;
    o->fade_tick = ms;
    // Initial overlap is handled before spawning. Once solid, walking
    // up to another player must not restart their arrival fade.
    if (o->fade_elapsed < WORLD_FADE_MS) o->fade_elapsed += dt > 50 ? 50 : dt;
    // Sneasler carries the player inside the basket.
    float alpha = p->play.snap[p->play.ride_a].ride.type == 5 ? 0 : world_fade(o->fade_elapsed);
    // Native culling can restore the material independently of this cache.
    if (alpha != o->opacity || g_frame % 30 == 0) set_opacity(c, o, alpha);
}

RT_ON_RESET(pla_world_reset) {
    reset_level_bindings();
    for (int i = 0; i < NOWN; ++i) {
        g_render[i].matrices = NULL;
        g_render[i].held_owner = 0;
        g_render[i].flying = false;
        g_render[i].hand_valid = false;
    }
    memset(g_own, 0, sizeof g_own);
    memset(g_peers, 0, sizeof g_peers);
    publish_tags();
    memset(g_my_type, 0, sizeof g_my_type);
    memset(g_trigger_ms, 0, sizeof g_trigger_ms);
    memset(g_my_state, 0, sizeof g_my_state);
    memset(g_throw_objmap, 0, sizeof g_throw_objmap);
    memset(&g_local_throw, 0, sizeof g_local_throw);
    memset(&g_sent_held, 0, sizeof g_sent_held);
    g_throw_serial = g_throw_comp = 0;
    g_throw_scratch = NULL;
    asset_count=0;
    field_fx_reset(NULL);
    field_reactions(NULL,0,0);
    effect_alloc=0;
    partner_mem = ride_mem = ride_rim_args = NULL;
    ride_manager = 0;
    memset(mounts, 0, sizeof mounts);
    memset(ride_assets, 0, sizeof ride_assets);
    sending_partners = false;
    partner_turn = 0;
    last_partners_ms = 0;
    memset(&partners, 0, sizeof partners);
    memset(field_roots, 0, sizeof field_roots);
    memset(&field, 0, sizeof field);
    memset(observers, 0, sizeof observers);
    memset(actors, 0, sizeof actors);
    field_pose_until=0;
    pthread_mutex_lock(&render_lock);
    memset(field_poses,0,sizeof field_poses);
    pthread_mutex_unlock(&render_lock);
    pthread_mutex_lock(&encounter_lock);
    memset(&encounter,0,sizeof encounter);
    pthread_mutex_unlock(&encounter_lock);
    field_publish(NULL);
    want_wild_camera = record_wild_actions = false;
    pthread_mutex_lock(&wild_camera_lock);
    wild_camera_ms = 0;
    pthread_mutex_unlock(&wild_camera_lock);
    publish_contacts(NULL, 0);
    memset(partner_render, 0, sizeof partner_render);
    memset(source_parents, 0, sizeof source_parents);
    memset(source_poses, 0, sizeof source_poses);
    memset(windows, 0, sizeof windows);
    memset(vec, 0, sizeof vec);
    redress_item = g_hash_slot = NULL;
    warp_vec = NULL;
    g_connected = false;
    g_cam = g_seen_body = g_mgr = g_frame = 0;
    g_player_comp = g_player_owner = g_save_dress = 0;
    g_gender = -1;
    g_player_gait = -1;
    g_count = g_nent = 0;
    g_level++;
}

// The two field-model callers keep the dressed owner at [sp+8]. Carry
// the skeleton into the palette upload, inside the native skeleton lock.
// The recompiler can keep non-argument registers in host temporaries.
#define SKIN_PALETTE 0x70029c983cull
#define PALETTE_LR 0x7002a6bb88ull
static void compose_joint(float *m, const float *parent, const float *scale,
                          const float *q, const float *t) {
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float axes[3][3] = {
        {1-2*(y*y+z*z), 2*(x*y+w*z), 2*(x*z-w*y)},
        {2*(x*y-w*z), 1-2*(x*x+z*z), 2*(y*z+w*x)},
        {2*(x*z+w*y), 2*(y*z-w*x), 1-2*(x*x+y*y)}
    };
    for (int j = 0; j < 3; j++) {
        for (int k = 0; k < 3; k++)
            m[4*j+k] = scale[j] * (parent[k]*axes[j][0] + parent[4+k]*axes[j][1] + parent[8+k]*axes[j][2]);
        m[12+j] = parent[12+j] + parent[j]*t[0] + parent[4+j]*t[1] + parent[8+j]*t[2];
    }
    m[3] = m[7] = m[11] = 0;
    m[15] = 1;
}

static __thread uint64_t t_skeleton, t_pose_owner;
static __thread int t_partner;
enum { RIDE_OWNER = MAXPEER * WORLD_PARTNERS + 1 };

// The flyer and climber use two extra attachment nodes. Follow only
// validated parent links, never a nearest-model or species match.
static int ride_owner(uint64_t owner) {
    for (int i = 0; i < MAXPEER; ++i) if (mounts[i].skin == owner) return RIDE_OWNER+i;
    unsigned type = active_ride;
    if (!type || ride_assets[type].level != g_level) return 0;
    uint64_t ref = ride_assets[type].parent;
    for (int depth = 0; depth < 3 && in_heap(owner); ++depth) {
        if (*(const uint64_t *)owner != MODEL_OBJ_VTABLE) break;
        uint64_t parent = *(const uint64_t *)(owner+0x270);
        if (!in_heap(parent)) break;
        if (parent == ref) return -RIDE_OWNER-(int)type;
        owner = *(const uint64_t *)(parent+0x18)-0x50;
        if (!in_heap(owner) || *(const uint64_t *)(owner+0x58) != parent) break;
    }
    return 0;
}

static void ride_capture(unsigned type, int count, const float (*locals)[12]) {
    const float *m = (const float *)(t_skeleton+0x410);
    if (count < RIDE_ROOTS || count > RIDE_JOINTS) return;
    RidePose pose = {.type = type, .count = count};
    if (!ride_orientation(pose.q[1], m)) return;
    for (int i = 0; i < count; ++i)
        if (!ride_pack_q(pose.q[i+2], locals[i]+4)) return;
    for (int i = 0; i < RIDE_ROOTS; ++i) for (int j = 0; j < 3; ++j) {
        float x = locals[i][8+j];
        if (!(fabsf(x) < 7.999f)) return;
        pose.roots[i][j] = (int16_t)lroundf(x*4096);
    }
    for (int j = 0; j < 3; ++j) if (!(fabsf(m[12+j]) < 1e5f)) return;
    pthread_mutex_lock(&render_lock);
    local_ride.pose = pose;
    local_ride.frame = g_frame;
    memcpy(local_ride.at, m+12, 12);
    local_ride.at[3] = atan2f(m[8], m[10]);

    pthread_mutex_unlock(&render_lock);
}

static int partner_palette(Cpu *c, int count, const float (*locals)[12],
                           const int16_t *parents) {
    _Static_assert(PARTNER_JOINTS == MAX_BONES, "partner protocol must cover the full skeleton");
    int n = count;
    uint64_t parent = *(const uint64_t *)(t_pose_owner + 0x270);
    if (t_partner < -RIDE_OWNER) {
        ride_capture(-t_partner-RIDE_OWNER, count, locals);
        return 0;
    }
    if (t_partner < 0) {
        int k = -1 - t_partner;
        RigState pose = {0};
        rig_capture(&pose, locals, n);
        pthread_mutex_lock(&throw_lock);
        if (source_parents[k] == parent) {
            rig_sample(&pose, &source_poses[k], &source_activity[k]);
            source_poses[k] = pose;
        }
        pthread_mutex_unlock(&throw_lock);
        return 0;
    }
    RigState pose;
    bool bound;
    pthread_mutex_lock(&render_lock);
    if (t_partner >= FIELD_POSE_OWNER) {
        FieldPose *m=field_poses+(t_partner-FIELD_POSE_OWNER);
        bound=m->parent==parent;
        if (bound && m->sender) {
            RigState captured={0};
            rig_capture(&captured,locals,count);
            rig_sample(&captured,&m->pose,&m->activity);
            m->pose=captured;
            pthread_mutex_unlock(&render_lock);
            return 0;
        }
        pose=m->pose;
    } else if (t_partner >= RIDE_OWNER) {
        RideModel *model = &mounts[t_partner-RIDE_OWNER];
        pose = model->pose;
        bound = model->skin == t_pose_owner;
    } else {
        int index = t_partner - 1;
        PartnerRender *r = &partner_render[index/WORLD_PARTNERS][index%WORLD_PARTNERS];
        pose = r->pose;
        bound = r->parent == parent;
    }
    pthread_mutex_unlock(&render_lock);
    if (!bound || (pose.count != n && !(t_partner < RIDE_OWNER && n > LEGACY_JOINTS &&
                                         pose.count == LEGACY_JOINTS))) return 0;
    // The detached model also uses this joint vector for bounds and
    // shadows. A private upload leaves the native ground adjustment
    // (sometimes tens of metres below the field) in those passes.
    // Only touch the locked skeleton of this remote generation.
    float (*out)[16] = (float (*)[16])(uintptr_t)c->x[2];
    if (!in_heap(c->x[2]) || *(const uint64_t *)(t_skeleton + 0x2a8) != c->x[2] ||
        *(const uint64_t *)(t_skeleton + 0x2b0) != (uintptr_t)(out + count)) return 0;
    for (int i = 0; i < count; ++i)
        if (parents[i] < -1 || parents[i] >= i) return 0;
    static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    for (int i = 0; i < count; ++i) {
        int p = parents[i];
        float q[4];
        int channels = i < pose.count ? pose.animated[i] : 0;
        if (channels & RIG_ROTATION) {
            float norm = 0;
            for (int j = 0; j < 4; ++j) norm += pose.q[i][j]*pose.q[i][j];
            float inv = 1.f/sqrtf(norm);
            for (int j = 0; j < 4; ++j) q[j] = pose.q[i][j]*inv;
        }
        compose_joint(out[i], p < 0 ? identity : out[p], locals[i],
                      channels & RIG_ROTATION ? q : locals[i]+4,
                      channels & RIG_POSITION ? pose.xyz[i] : locals[i]+8);
    }
    return 0; // original upload consumes the corrected vector
}
static int pose_hook(Cpu *c, uint64_t addr) {
    if (g_game_is_la || !g_connected || !in_heap(c->sp) ||
        (c->x[30] != 0x70029abff0ull && c->x[30] != 0x70029ac0a8ull)) return 0;
    uint64_t owner = *(const uint64_t *)(uintptr_t)(c->sp + 8);
    if (!owner) return 0;
    int partner = 0;
    if (owner != g_player_owner) {
        int i = 0;
        while (i < NOWN && g_render[i].owner != owner) ++i;
        if (i == NOWN) {
            partner = ride_owner(owner);
            if (!partner) partner = partner_draw(owner);
            if (!partner) partner = field_pose_owner(owner);
            if (!partner) return 0;
        }
    }
    uint64_t prev = t_skeleton, prev_owner = t_pose_owner;
    int prev_partner = t_partner;
    t_partner = partner;
    t_pose_owner = owner;
    t_skeleton = c->x[0];
    rt_call_original(c, addr);
    t_skeleton = prev;
    t_pose_owner = prev_owner;
    t_partner = prev_partner;
    return 1;
}

static int palette_hook(Cpu *c, uint64_t addr) {
    if (!t_skeleton || c->x[30] != PALETTE_LR) return 0;
    uint64_t owner = t_pose_owner;
    uint64_t sk = t_skeleton;
    if (!owner || !in_heap(sk) || c->x[4] < (t_partner ? 1 : BODY_JOINTS) || c->x[4] > MAX_BONES) return 0;
    int count = (int)c->x[4];
    const int16_t *slots = (const int16_t *)(uintptr_t)c->x[3];
    const float (*locals)[12] = *(const float (**)[12])(uintptr_t)(sk + 0x270);
    const int16_t *parents = *(const int16_t **)(uintptr_t)(sk + 0x100);
    if (!in_heap((uintptr_t)locals) || !in_heap((uintptr_t)parents) || !in_heap(c->x[3]) ||
        *(uint64_t *)(uintptr_t)(sk + 0x278) != (uintptr_t)(locals + count) ||
        *(uint64_t *)(uintptr_t)(sk + 0x358) != (uintptr_t)(slots + count) ||
        *(uint64_t *)(uintptr_t)(sk + 0x108) != (uintptr_t)(parents + count)) return 0;
    if (t_partner) return partner_palette(c, count, locals, parents);
    if (owner == g_player_owner) {
        if (!g_connected) return 0;
        const float *m = (const float *)(uintptr_t)(sk + 0x410);
        LocalSample sample = {.owner = owner, .frame = g_frame, .at = {m[12], m[13], m[14], atan2f(m[8], m[10])}};
        for (int i = 0; i < 4; ++i) if (!isfinite(sample.at[i])) return 0;
        sample.valid = pose_pack(&sample.pose, locals, slots, count);
        if (!ride_orientation(sample.orientation, m)) sample.orientation[3] = 32767;
        pthread_mutex_lock(&render_lock);
        if (sample.valid) local_sample = sample;
        pthread_mutex_unlock(&render_lock);
        return 0;
    }
    for (int i = 0; i < NOWN; ++i) {
        RenderBinding *r = &g_render[i];
        if (r->owner != owner) continue;
        pthread_mutex_lock(&render_lock);
        BodyPose pose = r->body;
        float (*out)[16] = r->owner == owner ? r->matrices : NULL;
        pthread_mutex_unlock(&render_lock);
        if (!out || !pose.valid) return 0;
        // Build a private palette. Don't write to the animation graph, bone
        // lengths, or dirty flags. Unmapped hair and clothes keep native SRT.
        static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        int hand_j = -1;
        float top = 0;
        for (int j = 0; j < count; ++j) {
            int s = slots[j], p = parents[j];
            if (p >= j || p < -1) return 0;
            const float *q = s >= 0 && s < BODY_JOINTS ? pose.q[s] : locals[j]+4;
            const float *t = s == HIP_SLOT ? pose.hip : locals[j]+8;
            compose_joint(out[j], p < 0 ? identity : out[p], locals[j], q, t);
            if (s == HAND_SLOT) hand_j = j;
            if (s >= 0 && s < BODY_JOINTS) {
                const float *world = (const float *)(sk + 0x410);
                top = fmaxf(top, world[1]*out[j][12] + world[5]*out[j][13] + world[9]*out[j][14]);
            }
        }
        if (hand_j >= 0) {
            const float *world = (const float *)(uintptr_t)(sk + 0x410);
            pthread_mutex_lock(&render_lock);
            if (r->owner == owner) {
                memcpy(r->hand_mat, out[hand_j], sizeof r->hand_mat);
                for (int j = 0; j < 3; j++) {
                    const float *axis = world + 4*j;
                    r->hand_scale[j] = sqrtf(axis[0]*axis[0] + axis[1]*axis[1] + axis[2]*axis[2]);
                }
                r->tag_height = top;
                r->hand_valid = true;
            }
            pthread_mutex_unlock(&render_lock);
        }
        c->x[2] = (uintptr_t)out;
        rt_call_original(c, addr);
        return 1;
    }
    return 0;
}
__attribute__((constructor)) static void pla_world_init(void) {
    rt_register_fnhook_at(0x700299d20cull, trainer_sleep_hook);
    rt_register_fnhook_at(0x700299d180ull, trainer_sleep_hook);
    rt_register_fnhook_at(0x7002a6ba60ull, pose_hook);
    rt_register_fnhook_at(SKIN_PALETTE, palette_hook);
    rt_register_fnhook_at(CAM_FN, cam_hook_full);
    rt_register_fnhook_at(BODY_FN, body_hook);
    rt_register_fnhook_at(PLACE_NPC, place_hook);
    rt_register_fnhook_at(FACTORY_CREATE, fcreate_hook);
    rt_register_fnhook_at(MODEL_BUILD, model_hook);
    rt_register_fnhook_at(DRESS_MAKE, dressmake_hook);
    rt_register_fnhook_at(SAVE_DRESS_SLOT, dressmake_hook);
    rt_register_fnhook_at(CHAR_BUILD, build_hook);
    rt_register_fnhook_at(ANIM_CTOR, actor_hook);
    rt_register_fnhook_at(NPC_MODEL_CTOR, chr_ctor_hook);
    rt_register_fnhook_at(NAV_POS_FN, nav_pos_hook);
    rt_register_fnhook_at(SET_NAVIGATOR, setnav_hook);
    rt_register_fnhook_at(NAV_OUT_OF_TOL, tol_hook);
    rt_register_fnhook_at(NPC_MODEL_JOB, job_hook);
    rt_register_fnhook_at(0x7002952414ull, ride_root_destroy);
    rt_register_fnhook_at(LOAD_MODEL, ride_job);
    rt_register_fnhook_at(RIDE_CALLBACK, ride_job);
    rt_register_fnhook_at(CREATE_MODEL, create_hook);
    rt_register_fnhook_at(NPC_ENTITY_CB, entity_hook);
    mirror_hashes_init();
    rt_register_fnhook_at(MODEL_MATRIX, matrix_hook);
    rt_register_fnhook_at(ANIM_SET_FLOAT, myset_f);
    rt_register_fnhook_at(ANIM_SET_INT, myset_i);
    rt_register_fnhook_at(ANIM_SET_BOOL, myset_b);
    rt_register_fnhook_at(ANIM_SET_TRIGGER, myset_t);
    rt_register_fnhook_at(PLAYER_CC_CROUCH, crouch_hook);
    rt_register_fnhook_at(PLAYER_CC_SWIM, swim_hook);
    rt_register_fnhook_at(0x700280b66cull, ready_sound_hook);
    rt_register_fnhook_at(THROW_COMP_UPDATE, throw_comp_hook);
    rt_register_fnhook_at(THROW_SPAWN, throw_spawn_hook);
    rt_register_fnhook_at(THROW_BASE_CTOR, throw_base_ctor_hook);
    rt_register_fnhook_at(THROW_VIS, throw_vis_hook);
    rt_register_fnhook_at(THROW_LAUNCH_BASE, throw_launch_hook);
    rt_register_fnhook_at(THROW_LAUNCH_BALL, throw_launch_hook);
    rt_register_fnhook_at(0x7002837678ull, field_sound_hook);
    rt_register_fnhook_at(0x7001332598ull, field_plate_hook);
    rt_register_fnhook_at(0x7001332d1cull, field_plate_hook);
    rt_register_fnhook_at(0x7001341aa8ull, field_meter_hook);
    rt_register_fnhook_at(0x7001342628ull, field_meter_hook);
    rt_register_fnhook_at(0x7001a99ce0ull, field_focus_hook);
    rt_register_fnhook_at(0x7001aa085cull, field_ball_hook);
    rt_register_fnhook_at(0x7002b91f14ull, field_effect_hook);
    rt_register_fnhook_at(0x7002b90b50ull, field_effect_hook);
    rt_register_fnhook_at(0x7001cf1c08ull, wild_start_hook);
    rt_register_fnhook_at(0x7001c92924ull, partner_factory_hook);
    rt_register_fnhook_at(PARTNER_MODEL, partner_factory_hook);
    rt_register_fnhook_at(FIELD_OBJECT, partner_factory_hook);
    rt_register_fnhook_at(THROW_HAND_VIS, throw_hand_hook);
}
