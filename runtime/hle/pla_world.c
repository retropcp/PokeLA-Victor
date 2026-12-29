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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../net_lobby.h"
#include "../rt.h"
#include "pla_world_sync.h"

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
typedef struct {
    int state;  // 0 free, 1 asked for, 2 made (navigator not seen yet), 3 up (orders taken), 4 up, nobody's
    int gender, k;
    float at[3], dest[3];
    uint64_t nav, ctrl, cc, actl, chr, made_frame, up_frame;
    int order, run, run_set, nav_stopped;
    // dressed (made with the player's body + their outfit: create/entity hooks below)
    uint64_t outfit[12], worn[12];
    int has_outfit, dressed, modeled, redress, lod_set;
    uint64_t comp, owner, alloc, model;
    bool remote, released, draw_valid, stopped;
    uint64_t fade_tick, fade_elapsed;
    bool anchored;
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
} LocalSample;
static LocalSample local_sample;
// Render workers can run concurrently with camera and model jobs. Publish a
// complete pose, and use atomics only as a fast filter for unrelated models.
typedef struct {
    _Atomic uint64_t owner, actl;
    float draw[4], move_front;
    BodyPose body;
    float (*matrices)[16];
} RenderBinding;
static RenderBinding g_render[NOWN];
static pthread_mutex_t render_lock = PTHREAD_MUTEX_INITIALIZER;
static void publish_pose(Own *o, const Playback *play) {
    RenderBinding *r = &g_render[o - g_own];
    pthread_mutex_lock(&render_lock);
    if (play) {
        memcpy(r->draw, play->tgt, sizeof r->draw);
        r->body = play->body;
        if (r->body.valid && !r->matrices) r->matrices = hle_alloc(MAX_BONES * sizeof *r->matrices);
        r->move_front = play->tgt_gait;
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

static int body_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_game_is_la) return 0;
    // Keep the same body through overlaps. Sampling a second camera-target match
    // here fed a remote player's own coordinates back to them at shared spawns.
    uint64_t seen = g_seen_body;
    if (seen && *(const uint64_t *)(uintptr_t)seen == BODY_VTABLE) return 0;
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
static void world_disconnect(Cpu *c);
static int pla_world_outfit(int i, const uint64_t *outfit);
static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t x8);
static void set_opacity(Cpu *c, Own *o, float alpha);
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
    local_sample.frame = 0;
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
// field until it is rebound. A pending navigator may arrive after release.
static void park_controller(Cpu *c, Own *o) {
    if (o->cc && *(const uint64_t *)(uintptr_t)o->cc == CC_VTABLE) {
        float pos[3] = {o->at[0], o->at[1] - 20, o->at[2]};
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
            // Late-loaded clothing and LOD changes can restore native opacity.
            if (o->owner && g_frame % 30 == 0) set_opacity(c, o, 0);
            continue;
        }
        if (o->comp && in_heap(o->owner) && *(const uint64_t *)(uintptr_t)o->owner == MODEL_OBJ_VTABLE && g_frame % 10 == 0) lod_show(o);
        if (o->owner && (o->state == 3 || o->state == 4)) unfreeze(o->owner);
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
#define MAXPEER 8
#define SHOW 4
#define OWN_RANGE 50.0f
#define ASK_RANGE 30.0f
typedef struct {
    uint64_t id, heard_ns, retry_ns;
    int gender, own;
    bool have, has_seq, has_outfit;
    uint16_t seq;
    Playback play;
    uint64_t outfit[12];
    struct { uint32_t ms; uint8_t k; char type; uint32_t val; } sq[128];
    int nsq;
    uint32_t heard_val[NMIRROR], heard_at[NMIRROR], due_val[NMIRROR];
    char heard_type[NMIRROR], due_type[NMIRROR];
    bool bound;
} Peer;
static Peer g_peers[MAXPEER];
static float g_me[4];
static volatile uint64_t g_me_frame;

static void peer_let_go(Cpu *c, Peer *p, const char *why) {
    if (p->own < 0) return;
    Own *o = &g_own[p->own];
    o->released = true;
    publish_pose(o, NULL);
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
    for (int i = 0; i < MAXPEER; i++)
        if (g_peers[i].have) peer_let_go(c, &g_peers[i], "left lobby");
    memset(g_peers, 0, sizeof g_peers);
    g_connected = false;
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
static void receive_world(Cpu *c, uint64_t from, const uint8_t *b, int n, uint64_t now, uint32_t area) {
    uint64_t ms = now / 1000000ull;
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
        peer_let_go(c, p, "different map");
        memset(&p->play, 0, sizeof p->play);
        p->nsq = 0;
        memset(p->heard_type, 0, sizeof p->heard_type);
        memset(p->due_type, 0, sizeof p->due_type);
        return;
    }
    // P2 can append move_front and a versioned body sample. A 33-byte
    // sender only knows speed. Keep that fallback out of interpolation.
    float gait = -1;
    if (n >= 37) memcpy(&gait, b + 33, 4);
    v[4] = gait >= 0 && gait <= 1 ? gait : mf_for(v[4] < 0.08f ? 0 : v[4]);
    int status = playback_push(&p->play, ms, sm, v);
    if (status == SNAP_OLD) return;
    Snap *snap = &p->play.snap[p->play.n_snap - 1];
    snap->has_pose = pose_decode(&snap->pose, b, n);
    if (status == SNAP_CUT || p->gender != b[28]) peer_let_go(c, p, "new position or body");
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

// Offline loopback: 2 follows beside us, 3 exercises four different rigs,
// 4 moves a peer across the player's path and stops it for collision tests.
static void send_world(Cpu *c, int mode, int kind, const uint8_t *data, int n, uint64_t now, uint32_t area) {
    if (!mode) {
        net_lobby_send_world(kind, data, n);
        return;
    }
    if (mode == 4 && kind == 2) return;
    for (int i = 0; i < (mode == 3 ? SHOW : 1); i++) {
        uint8_t buf[NET_WORLD_MAX];
        memcpy(buf, data, n);
        if (!kind) {
            float pos[3];
            memcpy(pos, buf + 8, 12);
            pos[0] -= 3;
            pos[2] += mode == 2 ? 1.6f : (i - 1.5f) * 1.5f;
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
    static uint64_t sent_ms, outfit_ms, st_ms, level;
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
        last_me_ns = sent_ms = st_ms = outfit_ms = g_me_frame = 0;
        my_speed = 0;
        g_connected = true;
    }
    if (mode) {
        extern uint64_t renderer_present_count(void);
        if (renderer_present_count() < 650) return;
    }
    uint32_t area = pla_world_area_tag();
    pthread_mutex_lock(&render_lock);
    LocalSample sample = local_sample;
    pthread_mutex_unlock(&render_lock);
    // A slow present may take hundreds of ms with no game ticks. The
    // previous pose is still current then. The physics yaw can lag a turn.
    if (sample.frame && sample.owner == g_player_owner && g_frame - sample.frame <= 3) {
        memcpy(pos, sample.at, sizeof pos);
        yaw = sample.at[3];
        me_ok = true;
    } else sample.valid = false;
    if (me_ok) {
        g_me[0] = pos[0], g_me[1] = pos[1], g_me[2] = pos[2], g_me[3] = yaw, g_me_frame = g_frame;
        float dt = last_me_ns ? (float)(now - last_me_ns) * 1e-9f : 0;
        if (dt > 0.02f) {
            float dx = pos[0] - last_me[0], dz = pos[2] - last_me[2], v = sqrtf(dx * dx + dz * dz) / dt;
            my_speed = dt > 0.25f || v > 30 ? 0 : my_speed + (v - my_speed) * (1 - expf(-dt * 22));
            last_me[0] = pos[0], last_me[1] = pos[1], last_me[2] = pos[2], last_me_ns = now;
        } else if (!last_me_ns) last_me[0] = pos[0], last_me[1] = pos[1], last_me[2] = pos[2], last_me_ns = now;
    }
    uint64_t ms = now / 1000000ull;
    if (me_ok && ms - sent_ms >= 16) {  // ('P2' on a 16 ms beat: interpolation covers the rest)
        sent_ms = ms;
        uint8_t b[WORLD_POSE_BYTES] = {'P', '2'};
        uint32_t m32 = (uint32_t)ms;
        float v[5] = {pos[0], pos[1], pos[2], yaw, my_speed};
        seq++;
        memcpy(b + 2, &seq, 2), memcpy(b + 4, &m32, 4), memcpy(b + 8, v, 20);
        b[28] = pla_world_gender() > 0;
        memcpy(b + 29, &area, 4);
        float gait = g_player_gait;
        memcpy(b + 33, &gait, 4);
        _Static_assert(WORLD_POSE_BYTES <= NET_WORLD_MAX, "pose exceeds lobby limit");
        int len = gait < 0 ? 33 : 37;
        if (sample.valid) {
            b[37] = 1;
            memcpy(b + 38, &sample.pose, sizeof sample.pose);
            len = sizeof b;
        }
        send_world(c, mode, 0, b, len, now, area);
    }
    if (me_ok) {  // ('O1': on change, and every second for who joined since)
        uint64_t mine[12];
        if (pla_world_my_outfit(mine) && (!outfit_ms || ms - outfit_ms >= 1000 || memcmp(mine, sent_outfit, sizeof mine))) {
            uint8_t o[WORLD_OUTFIT_BYTES];
            int n = encode_outfit(o, mine, pla_world_gender());
            memcpy(sent_outfit, mine, sizeof mine);
            outfit_ms = ms;
            send_world(c, mode, 1, o, n, now, area);
        }
    }
    if (me_ok) {  // ('S1': our state on change, and every 0.5 s)
        static uint32_t sent_seq;
        uint8_t ki[NMIRROR];
        char kt[NMIRROR];
        uint32_t kv[NMIRROR], sq;
        int ns = pla_world_my_state(ki, kt, kv, NMIRROR, &sq);
        if (ns > 0 && (!st_ms || (sq != sent_seq && ms - st_ms >= 32) || ms - st_ms >= 500)) {
            uint8_t o[WORLD_STATE_BYTES] = {'S', '1'};
            uint32_t m32 = (uint32_t)ms;
            memcpy(o + 2, &m32, 4), o[6] = (uint8_t)ns;
            for (int i = 0; i < ns; i++) o[7 + i * 6] = ki[i], o[8 + i * 6] = (uint8_t)kt[i], memcpy(o + 9 + i * 6, &kv[i], 4);
            send_world(c, mode, 2, o, 7 + ns * 6, now, area);
            sent_seq = sq, st_ms = ms;
        }
    }
    uint8_t b[NET_WORLD_MAX];
    uint64_t from;
    int n;
    while (in_lobby && (n = net_lobby_recv_world(&from, b, sizeof b)) > 0)
        receive_world(c, from, b, n, now, area);
    bool me_fresh = g_me_frame && g_frame - g_me_frame < 10;
    // (nearest-first own-range selection, simplified from LZ&A: nearest SHOW within range keep theirs)
    int order[MAXPEER], no = 0;
    for (int i = 0; i < MAXPEER; i++) {
        Peer *p = &g_peers[i];
        if (!p->have) continue;
        if (now - p->heard_ns > 5000000000ull) {  // (silent 5 s: gone)
            if (p->own >= 0) peer_let_go(c, p, "went quiet");
            p->have = false;
            continue;
        }
        if (!area || !p->play.n_snap || !p->has_outfit) {
            peer_let_go(c, p, "waiting for map or clothing");
            continue;
        }
        playback_draw(&p->play, ms);
        if (!p->play.started) continue;
        if (p->own >= 0 && g_own[p->own].state == 0) p->own = -1, p->bound = false, p->retry_ns = now + 500000000ull;  // (gone with a level)
        order[no++] = i;
    }
    for (int i = 1; i < no; i++)
        for (int j = i; j > 0; j--) {
            Peer *a = &g_peers[order[j - 1]], *b2 = &g_peers[order[j]];
            float da = (a->play.tgt[0] - g_me[0]) * (a->play.tgt[0] - g_me[0]) + (a->play.tgt[2] - g_me[2]) * (a->play.tgt[2] - g_me[2]);
            float db = (b2->play.tgt[0] - g_me[0]) * (b2->play.tgt[0] - g_me[0]) + (b2->play.tgt[2] - g_me[2]) * (b2->play.tgt[2] - g_me[2]);
            if (db < da) { int t = order[j]; order[j] = order[j - 1], order[j - 1] = t; }
        }
    int nw = 0;
    for (int r = 0; r < no; r++) {
        Peer *p = &g_peers[order[r]];
        float dx = p->play.tgt[0] - g_me[0], dy = p->play.tgt[1] - g_me[1], dz = p->play.tgt[2] - g_me[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        bool want = me_fresh && nw < SHOW && d < (p->own >= 0 ? OWN_RANGE + 5 : OWN_RANGE);
        if (!want) { peer_let_go(c, p, "out of range"); continue; }
        // Don't create a solid controller inside the local player when
        // two saves start at the same coordinates.
        if (p->own < 0 && d >= 0.64f && now >= p->retry_ns) {
            int t = take_person(p);
            if (t < 0 && d < ASK_RANGE)
                t = pla_world_new(p->play.tgt, p->gender, p->outfit, true);
            if (t < 0) p->retry_ns = now + 500000000ull;
            else p->own = t;
        }
        if (p->own < 0) continue;
        nw++;
        if (g_own[p->own].state == 3) {
            person_draw_update(c, p);
            state_apply(c, p);
        }
    }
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
        if (!*mask) {
            *mask = 1;
            if (!o->lod_set) o->lod_set = 1, LOG("[world] mpplayer_%d: its LOD controller %llx had no LOD - LOD 0 shown\n", o->k, (unsigned long long)l);
        }
    }
}

// Its model owner's freeze byte (+0x33c) cleared each frame (left set, a person that left the
// view froze there and never came back).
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
    if (av != ANIM_VTABLE) return;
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
    if (type == 'T') value = g_my_state[k] + 1;
    if (type == 'B') value &= 1;
    if (g_my_type[k] != type || g_my_state[k] != value) {
        g_my_state[k] = value;
        g_my_type[k] = type;
        g_my_state_seq++;
    }
    pthread_mutex_unlock(&mirror_lock);
}
static void my_set(Cpu *c, char type) {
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
    for (int k = 0; k < NMIRROR && n < max; k++)
        if (g_my_type[k]) idx[n] = (uint8_t)k, type[n] = g_my_type[k], val[n] = g_my_state[k], n++;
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
static int matrix_hook(Cpu *c, uint64_t addr) {
    uint64_t owner = c->x[0];
    if (!owner || owner == g_player_owner) return 0;
    float draw[4];
    bool matched = false;
    for (int i = 0; i < NOWN; i++) {
        RenderBinding *r = &g_render[i];
        if (r->owner != owner) continue;
        pthread_mutex_lock(&render_lock);
        if (r->owner == owner) {
            memcpy(draw, r->draw, sizeof draw);
            matched = true;
        }
        pthread_mutex_unlock(&render_lock);
        break;
    }
    if (!matched) return 0;
    rt_call_original(c, addr);
    float m[16];
    memcpy(m, c->v, sizeof m);
    put_axes(m, draw, draw[3]);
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
    if (k >= 5 && k <= 9) return;  // Mount state is recorded for future ride support.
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
        if (p->bound && (type != 'T' || age < 300)) {
            mirror_apply_one(c, o, k, type, value);
            o->active_type[k] = type;
        }
    }
    if (j) memmove(p->sq, p->sq + j, (p->nsq - j) * sizeof p->sq[0]), p->nsq -= j;
    if (p->bound) return;
    // Reset sticky flags on a recycled model. Never replay old one-shot actions
    // and never consume changes dated after the current playback time.
    for (int k = 0; k < NMIRROR; k++) {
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
    float mf = p->play.tgt_gait;
    publish_pose(o, &p->play);
    if (!o->stopped) {
        guest_call_saved(c, NAV_STOP, o->nav, 0, 0, 0, 0);
        o->stopped = true;
    }
    if (o->cc && *(const uint64_t *)(uintptr_t)o->cc == CC_VTABLE) {
        // The native NPC animation accumulates root motion relative to its
        // controller. Our sample already includes this displacement.
        memset((void *)(uintptr_t)(o->owner + 0xd0), 0, 12);
        *(uint8_t *)(uintptr_t)(o->owner + 0xe0) = 1;
        const float *pos = (const float *)(uintptr_t)(o->owner + 0xa0);
        float dx = pos[0]-target[0], dz = pos[2]-target[2];
        if (!o->anchored || dx*dx + dz*dz > 0.0001f || fabsf(pos[1]-target[1]) > 0.02f) {
            cc_warp(c, o->cc, target, target[3]);
            o->anchored = true;
        }
    }
    anim_set(c, o->actl, ANIM_SET_FLOAT, MOVE_FRONT, mf, 0);
    if (!o->fade_tick) {
        o->fade_tick = ms;
        LOG("[world] remote %d ready at %.2f %.2f %.2f\n", o->k, target[0], target[1], target[2]);
    }
    uint64_t dt = ms - o->fade_tick;
    o->fade_tick = ms;
    // Coincident saves can put several avatars inside the local model. Fade
    // them in as they separate, without an artificial offset or pop on exit.
    float x = target[0] - g_me[0], y = target[1] - g_me[1], z = target[2] - g_me[2];
    float distance = sqrtf(x*x + y*y + z*z);
    if (distance < 0.14f) o->fade_elapsed = 0;
    else if (o->fade_elapsed < WORLD_FADE_MS) o->fade_elapsed += dt > 50 ? 50 : dt;
    float alpha = world_fade(o->fade_elapsed) * fminf(1, fmaxf(0, (distance - 0.14f) / 0.5f));
    if (alpha != o->opacity || (!alpha && g_frame % 15 == 0)) set_opacity(c, o, alpha);
}

RT_ON_RESET(pla_world_reset) {
    reset_level_bindings();
    for (int i = 0; i < NOWN; ++i) g_render[i].matrices = NULL;
    memset(g_own, 0, sizeof g_own);
    memset(g_peers, 0, sizeof g_peers);
    memset(g_my_type, 0, sizeof g_my_type);
    memset(g_my_state, 0, sizeof g_my_state);
    memset(windows, 0, sizeof windows);
    memset(vec, 0, sizeof vec);
    redress_item = g_hash_slot = NULL;
    warp_vec = NULL;
    g_connected = false;
    g_cam = g_seen_body = g_mgr = g_frame = g_me_frame = 0;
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
static int pose_hook(Cpu *c, uint64_t addr) {
    if (g_game_is_la || !g_connected || !in_heap(c->sp) ||
        (c->x[30] != 0x70029abff0ull && c->x[30] != 0x70029ac0a8ull)) return 0;
    uint64_t owner = *(const uint64_t *)(uintptr_t)(c->sp + 8);
    if (!owner) return 0;
    if (owner != g_player_owner) {
        int i = 0;
        while (i < NOWN && g_render[i].owner != owner) ++i;
        if (i == NOWN) return 0;
    }
    uint64_t prev = t_skeleton, prev_owner = t_pose_owner;
    t_pose_owner = owner;
    t_skeleton = c->x[0];
    rt_call_original(c, addr);
    t_skeleton = prev;
    t_pose_owner = prev_owner;
    return 1;
}

static int palette_hook(Cpu *c, uint64_t addr) {
    if (!t_skeleton || c->x[30] != PALETTE_LR) return 0;
    uint64_t owner = t_pose_owner;
    uint64_t sk = t_skeleton;
    if (!owner || !in_heap(sk) || c->x[4] < BODY_JOINTS || c->x[4] > MAX_BONES) return 0;
    int count = (int)c->x[4];
    const int16_t *slots = (const int16_t *)(uintptr_t)c->x[3];
    const float (*locals)[12] = *(const float (**)[12])(uintptr_t)(sk + 0x270);
    const int16_t *parents = *(const int16_t **)(uintptr_t)(sk + 0x100);
    if (!in_heap((uintptr_t)locals) || !in_heap((uintptr_t)parents) || !in_heap(c->x[3]) ||
        *(uint64_t *)(uintptr_t)(sk + 0x278) != (uintptr_t)(locals + count) ||
        *(uint64_t *)(uintptr_t)(sk + 0x358) != (uintptr_t)(slots + count) ||
        *(uint64_t *)(uintptr_t)(sk + 0x108) != (uintptr_t)(parents + count)) return 0;
    if (owner == g_player_owner) {
        if (!g_connected) return 0;
        const float *m = (const float *)(uintptr_t)(sk + 0x410);
        LocalSample sample = {.owner = owner, .frame = g_frame, .at = {m[12], m[13], m[14], atan2f(m[8], m[10])}};
        for (int i = 0; i < 4; ++i) if (!isfinite(sample.at[i])) return 0;
        sample.valid = pose_pack(&sample.pose, locals, slots, count);
        pthread_mutex_lock(&render_lock);
        local_sample = sample;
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
        for (int j = 0; j < count; ++j) {
            int s = slots[j], p = parents[j];
            if (p >= j || p < -1) return 0;
            const float *q = s >= 0 && s < BODY_JOINTS ? pose.q[s] : locals[j]+4;
            const float *t = s == HIP_SLOT ? pose.hip : locals[j]+8;
            compose_joint(out[j], p < 0 ? identity : out[p], locals[j], q, t);
        }
        c->x[2] = (uintptr_t)out;
        rt_call_original(c, addr);
        return 1;
    }
    return 0;
}
__attribute__((constructor)) static void pla_world_init(void) {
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
}
