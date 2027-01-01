// Widescreen: the camera code's 16:9 aspect literal loads are patched (tools/patches.py) to call
// rt_aspect_site(); the renderer sets the wide factor (output aspect / 16:9) each frame.
#include "../game_addresses.h"
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"
#include "pla_world_tags.h"

#define BACKDROP_HASHES 0x71fe31bbf03c3515ull

static float g_wide = 1.0f;  // output aspect divided by 16:9 (1 = normal)

void widescreen_set_factor(float f) { g_wide = f; }
float widescreen_factor(void) { return g_wide; }

// Pokémon Legends: Arceus: its perspective cameras' aspect, read by the projection builder (tools/pla_patches.py,
// 0x7002994e2c; the math: widescreen_proj.h). Every 16:9 camera follows the window's shape - the main view, battles,
// cutscenes - so the picture fills the reshaped render targets unstretched, and what the game derives from the built
// matrix sees the wider view too. The aspect field itself keeps the game's 16:9. LARECOMP_NO_WIDESCREEN=1 (or F1 > Aspect ratio > Original 16:9): g_wide stays 1, the game's own
// projection. Before (v0.26.5) the vertex uniforms were rescaled after the fact (exec.c), which missed the camera.
#include "widescreen_proj.h"
// F1 > Video > Field of view, here too: a 16:9 perspective camera's tan(fovy / 2) times tan(fov / 2) / tan(30 deg) (60:
// the game's own view). Every matrix the game builds sees it - the scene, its particles and fire, Pokémon's eyes and
// alert marks, culling. Scaled afterwards in the scene camera's uniforms instead (exec.c, v0.26.6 and before), only the
// draws reading that buffer widened: at fov 90 (x0.577) torch fire, Ponyta's mane and the alert marks stayed where
// the 60-degree view had them (user screenshots, 2026-11-14). LARECOMP_FOV_UBO=1: the old way.
static float pla_fov_tan_scale(void) {
    static int ubo = -1;
    if (ubo < 0) ubo = ENV("LARECOMP_FOV_UBO") && atoi(ENV("LARECOMP_FOV_UBO")) != 0;
    int fov = g_settings.fov;
    if (ubo || fov < FOV_MIN || fov > FOV_MAX || fov == FOV_DEFAULT) return 1.0f;
    return tanf((float)fov * 0.5f * (float)M_PI / 180.0f) / tanf(30.0f * (float)M_PI / 180.0f);
}

// Cameras that keep their own fovy: 2D content laid out in front of a perspective camera, sized for its view - the
// title screen's scene picture (a 30-degree camera; the field's is 50), which shrank to a 0.58 box at fov 90
// (2026-11-14). LARECOMP_FOV_KEEP=<deg>,<deg>...: the fovy values (+-0.05 degrees) left alone instead of 30 (empty:
// none). Every new camera's fovy and aspect is logged ("[fov] camera seen", 48 at most) to find them.
static bool fov_keep(float deg) {
    static float keep[16];
    static int nkeep = -1;
    if (nkeep < 0) {
        nkeep = 0;
        const char *e = ENV("LARECOMP_FOV_KEEP");
        if (!e) keep[nkeep++] = 30.0f;  // (the title screen's camera)
        for (const char *p = e; p && *p && nkeep < 16;) {
            keep[nkeep++] = (float)atof(p);
            p = strchr(p, ',');
            if (p) p++;
        }
    }
    for (int i = 0; i < nkeep; i++) if (fabsf(deg - keep[i]) < 0.05f) return true;
    return false;
}

static void fov_seen(float aspect, float deg) {
    static struct { float a, d; } seen[48];
    static int nseen;
    for (int i = 0; i < nseen; i++) if (fabsf(seen[i].a - aspect) < 1e-3f && fabsf(seen[i].d - deg) < 0.05f) return;
    if (nseen >= 48) return;
    seen[nseen].a = aspect, seen[nseen].d = deg, nseen++;
    extern uint64_t renderer_present_count(void);
    LOG("[fov] camera seen: fovy %.2f degrees, aspect %.4f (frame %llu)\n", deg, aspect,
        (unsigned long long)renderer_present_count());
}

// (exec.c draw_) a camera-attached effect drawn for the game's 60-degree view: its viewport is widened by this much in
// x and y (centred) so it covers the screen at a wider field of view. The damage vignette (the brush-stroke frame when
// the player is hurt: a 96-vertex mesh in front of the camera, the one draw of its pass without depth testing - F9 dump
// of 2026-11-14, pass 79; the 3996-index draws next to it are the flowers): at fov 90 it shrank to a box in the middle
// of the screen. LARECOMP_FOV_STRETCH_FS=<hex hash>,...: other fragment shader hashes as well (F9's frame dump lists
// every draw's); each one is logged the first time it is stretched.
float fov_effect_stretch(uint64_t fs_hash) {
    static uint64_t k[16];
    static int nk = -1;
    if (nk < 0) {
        nk = 0;
        k[nk++] = 0x850d6a5d7a51e34bull;  // damage vignette
        for (const char *p = ENV("LARECOMP_FOV_STRETCH_FS"); p && *p && nk < 16;) {
            k[nk++] = strtoull(p, NULL, 16);
            p = strchr(p, ',');
            if (p) p++;
        }
    }
    float t = pla_fov_tan_scale();
    if (t == 1.0f || g_game_is_la) return 1.0f;
    static uint16_t logged;
    for (int i = 0; i < nk; i++)
        if (k[i] == fs_hash) {
            if (!(logged & (1u << i))) {
                logged |= (uint16_t)(1u << i);
                LOG("[fov] camera-attached effect stretched x%.3f (fs hash %016llx)\n", t, (unsigned long long)fs_hash);
            }
            return t;
        }
    return 1.0f;
}

float rt_pla_proj_aspect(float aspect, float *half_fovy) {
    float t = pla_fov_tan_scale(), deg = *half_fovy * 360.0f / (float)M_PI;
    fov_seen(aspect, deg);
    if (t != 1.0f && fabsf(aspect - WIDESCREEN_PROJ_ASPECT_16_9) < 0.01f && *half_fovy > 0.0f && *half_fovy < 1.5707f &&
        !fov_keep(deg)) {
        float h = atanf(tanf(*half_fovy) * t);
        static int logged_fov;
        if (logged_fov != g_settings.fov) {
            logged_fov = g_settings.fov;
            LOG("[fov] camera fovy %.1f -> %.1f degrees (F1 > Video > Field of view %d)\n", *half_fovy * 360.0f / (float)M_PI,
                h * 360.0f / (float)M_PI, g_settings.fov);
        }
        *half_fovy = h;
    }
    float wide = g_wide, a = widescreen_proj_aspect(aspect, wide, half_fovy);
    static float logged = 1.0f;  // (once per shape: the camera that took it)
    if (a != aspect && wide != logged) {
        logged = wide;
        LOG("[widescreen] camera aspect %.4f -> %.4f (output %.3f x 16:9%s)\n", aspect, a, wide,
            wide < 1.0f ? ", taller: vertical view widened" : "");
    }
    return a;
}

// Effects drawn as a mesh around the camera, sized to cover a 16:9 view: with the widened camera their outer edge
// shows (Mysterious Woods fog ring: a hard-edged oval at 32:9, a stray cloud piece at the far left). Their draws
// get a viewport widened by the widescreen factor (centred), so they cover the window as they cover 16:9.
// Identified by fragment shader hash (both backends hash the shader code the same way).
float widescreen_effect_stretch(uint64_t fs_hash) {
    static const uint64_t k[] = {
        0xffad3b2d795231a7ull,  // Mysterious Woods fog ring (Field 06C...; found 2026-10-09 by skipping shaders)
        0xd66b33b13b2eac29ull,  // Mysterious Woods haze layer
        0x1372d4fe34dd4bb4ull,  // Mysterious Woods light-shaft boxes (their sides: vertical streaks at the far left)
    };
    if (g_wide <= 1.0f) return 1.0f;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (k[i] == fs_hash) return g_wide;
    // dungeon darkness around the camera: a hard-edged dark oval once a room shows wider than 16:9 (boxed rooms
    // keep the original vignette)
    extern bool g_room_wide;
    if (fs_hash == 0xc42e882c08c5e5ebull && g_room_wide) return g_wide;
    return 1.0f;
}

// Untextured quads drawn with a full-screen viewport are taken for fades and flashes and fill the window
// (runtime/nvn/renderer.m), but a layout pane draws that way too, whatever its size: the speaker-less message box's
// dark band (622x46 behind the rounded box, "Wow! This looks pretty heavy!...") came out stretched to the window's
// width, two dark bars beside the box at 32:9 (user 2026-10-20). A layout (ui2d) draw's vertex uniforms hold the
// projection (floats 0-15), the pane's model-view rows (16-27) and its rect (132-135: width, height, left, top; y up):
// true when they describe a pane that doesn't cover the screen (such a draw stays in the 16:9 box).
bool widescreen_ui_pane_partial(const float *u, uint64_t size) {
    if (!u || size != 560) return false;
    if (u[15] != 1 || u[12] != 0 || u[13] != 0 || !(u[0] > 0) || u[5] == 0) return false;  // (orthographic projection)
    float w = u[132], h = u[133], l = u[134], t = u[135];  // (a flipped pane: negative w / h, same corners below)
    if (!(fabsf(w) > 0) || !(fabsf(h) > 0) || !(fabsf(w) < 1e5f) || !(fabsf(h) < 1e5f)) return false;
    float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
    for (int i = 0; i < 4; i++) {
        float x = l + (i & 1 ? w : 0), y = t - (i & 2 ? h : 0);
        float X = u[16] * x + u[17] * y + u[19], Y = u[20] * x + u[21] * y + u[23], Z = u[24] * x + u[25] * y + u[27];
        float n[2] = {u[0] * X + u[1] * Y + u[2] * Z + u[3], u[4] * X + u[5] * Y + u[6] * Z + u[7]};
        for (int k = 0; k < 2; k++) lo[k] = fminf(lo[k], n[k]), hi[k] = fmaxf(hi[k], n[k]);
    }
    return lo[0] > -0.99f || hi[0] < 0.99f || lo[1] > -0.99f || hi[1] < 0.99f;
}

// Pokémon Legends: Arceus draws its HUD (ui2d layout panes, as above) into a 1920x1080 composite target that the
// renderer reshaped like the scene, and copies that to the window texture: exec.c's "UI goes in a centred 16:9 box"
// (draws into the window texture) never sees it, and every pane came out stretched across the wider target (32:9:
// round Poké Balls 2x wide, issue #1). Its panes that don't cover the screen get that box too, so the HUD keeps the
// game's own layout and shape; full-screen panes (fades, menu backdrops) still fill the window. Its text (labels,
// counts: "Poké Balls", "48") is drawn by the font renderer, not as a pane: 128-byte vertex uniforms whose first 16
// floats are the layout's projection and the text's place in one matrix (rows, y down: scale / 960, -scale / 540, the
// translation in the last column; found 2026-11-12 with LARECOMP_DEBUG_FRAME + LARECOMP_DEBUG_DATA) - boxed alike.
// LARECOMP_WIDE_UI_BOX=0: as before (stretched).
static bool ui_text_draw(const float *u, uint64_t size) {
    if (!u || size != 128) return false;
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1) return false;  // (affine: no 3D view-projection)
    if (u[2] != 0 || u[6] != 0 || u[8] != 0 || u[9] != 0) return false;  // (flat 2D UI; allow in-plane rotation)
    // the same scale in the 1920x1080 layout's units, both ways (either sign / rotation: a mirrored icon or tilted
    // label is HUD too; before, rotated text failed and stretched horizontally on ultrawide)
    float sx = hypotf(u[0], u[1]) * 960, sy = hypotf(u[4], u[5]) * 540;
    return sx > 0.05f && sx < 20 && fabsf(sx - sy) < 1e-3f * sx;
}
bool widescreen_ui_boxed(const float *u, uint64_t size) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_WIDE_UI_BOX") || atoi(ENV("LARECOMP_WIDE_UI_BOX")) != 0;
    return on && !g_game_is_la && (widescreen_ui_pane_partial(u, size) || ui_text_draw(u, size));
}

// Off in rooms that should keep 16:9 framing (interiors, dungeons) -- see widescreen_update.
static bool g_allowed = true;
static bool g_indoor;
bool widescreen_allowed(void) { return g_allowed && g_settings.aspect == ASPECT_UNLOCKED && !ENV("LARECOMP_NO_WIDESCREEN"); }
void widescreen_set_allowed(bool on) { g_allowed = on; }

// Interiors and dungeons use cameras that never load the patched overworld aspect (site 0). Count
// site-0 loads per presented frame; frames without any are framed 16:9 (pillar/letterboxed).
static volatile uint64_t g_site0_frame = ~0ull;
static int g_indoor_streak, g_outdoor_streak;

RT_ON_RESET(widescreen_reset) { g_indoor = false; g_indoor_streak = g_outdoor_streak = 0; }

void widescreen_frame_end(uint64_t frame) {
    bool saw = g_site0_frame == frame;
    if (saw) { g_outdoor_streak++; g_indoor_streak = 0; }
    else { g_indoor_streak++; g_outdoor_streak = 0; }
    bool was = g_indoor;
    if (!g_indoor && g_indoor_streak >= 3) g_indoor = true;
    if (g_indoor && g_outdoor_streak >= 1) g_indoor = false;
    if (was != g_indoor && ENV("LARECOMP_LOG_INDOOR"))
        LOG("[widescreen] %s at frame %llu\n", g_indoor ? "interior (16:9 framing)" : "overworld (wide)", (unsigned long long)frame);
}

float rt_aspect_site(int site) {
    if (site == 0) { extern uint64_t renderer_present_count(void); g_site0_frame = renderer_present_count(); }
    static long mask = -2;
    if (mask == -2) mask = getenv("LARECOMP_ASPECT_SITES") ? strtol(getenv("LARECOMP_ASPECT_SITES"), NULL, 0) : -1;
    float base = 16.0f / 9.0f;
    if (mask != -1 && !(mask & (1L << site))) return base;
    return base * g_wide;  // the output's aspect (wider or narrower than 16:9)
}

// Culling aspect: the game's own value (camera field), widened like the camera.
float rt_cull_aspect(float orig) {
    static float last = -1;
    if (orig != last && ENV("LARECOMP_LOG_CULL")) { LOG("[widescreen] culling aspect field %f\n", orig); last = orig; }
    return rt_aspect_site(6) * (orig > 0.1f && orig < 10.0f ? orig / (16.0f / 9.0f) : 1.0f);
}

// Sky and sea pieces past the north edge (tools/patches.py SKYSEA_BOX_SITES): a piece shows while Link is within
// its reach plus half a 16:9 view (7.5). A wider view reaches further: half its extra width, doubled for the far
// (top) edge of the perspective view, where the sky is.
float rt_skysea_margin(void) {
    return g_wide > 1.0f ? 15.0f * (g_wide - 1.0f) : 0.0f;
}

// Vertical field of view: scaled by user FOV setting (g_settings.fov, default 60);
// for tall outputs (factor < 1) widened so the horizontal view stays what the game shows at 16:9.
float rt_fovy(float orig) {
    static float last = -1;
    if (orig != last && ENV("LARECOMP_LOG_CULL")) { LOG("[widescreen] fovy field %f\n", orig); last = orig; }
    if (!(orig > 0)) return orig;
    bool degrees = orig > 3.2f;  // radians otherwise
    float half = (degrees ? orig * (float)M_PI / 180.0f : orig) * 0.5f;
    if (g_settings.fov >= FOV_MIN && g_settings.fov <= FOV_MAX && g_settings.fov != FOV_DEFAULT) {
        float fov_scale = tanf(((float)g_settings.fov * 0.5f) * (float)M_PI / 180.0f) / tanf(30.0f * (float)M_PI / 180.0f);
        half = atanf(tanf(half) * fov_scale);
    }
    if (g_wide < 1.0f) {
        half = atanf(tanf(half) / g_wide);
    }
    float wide = 2.0f * half;
    return degrees ? wide * 180.0f / (float)M_PI : wide;
}

// Interiors: the indoor shadow setup runs while an interior is rendered (tools/patches.py).
static uint64_t g_indoor_frame;
float rt_indoor_aspect(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    if (ENV("LARECOMP_LOG_INDOOR") && f / 60 != g_indoor_frame / 60) LOG("[widescreen] indoor at frame %llu\n", (unsigned long long)f);
    g_indoor_frame = f;
    return 16.0f / 9.0f;
}

void romfs_file_read_hook(const char *path) { (void)path; }

// Interior backdrop (16:9 quad covering the overworld behind rooms), identified by shader code hash.
static uint64_t g_backdrop_hash = 0;  // set below once known
static uint64_t g_backdrop_frame = ~0ull;
void widescreen_backdrop_seen(uint64_t hash) {
    static const uint64_t known[] = {BACKDROP_HASHES};
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (known[i] && hash == known[i]) { extern uint64_t renderer_exec_frame(void); g_backdrop_frame = renderer_exec_frame(); }
    (void)g_backdrop_hash;
}
// Interiors and dungeons only render their 16:9 centre. Besides the backdrop detection, the game's current level
// decides: in play and not on the overworld ("Field") -> boxed. That also covers fades and loading frames, where
// no backdrop is drawn and the sides would show stale pixels.
static bool level_is_interior(void) {
    extern int game_in_play(void);
    if (!game_in_play()) return false;
    uint64_t ps = LD64(GA(PLAYER_STATUS_PTR));  // PlayerStatus*: current level name at +0
    if (!ps) return false;
    const char *lv = (const char *)(uintptr_t)ps;
    return lv[0] && strcmp(lv, "Field") != 0;
}

bool widescreen_frame_boxed(uint64_t frame) {
    // Another game (Pokémon Legends: Arceus): nothing below applies - game_in_play() is Link's Awakening's and is 0
    // there, which boxed every frame: the centre 1/wide of the reshaped image drawn into a 16:9 box (issue #1, 32:9:
    // black bars beside a 2x stretched picture). Its cameras follow the window (rt_pla_proj_aspect): the whole image.
    // LARECOMP_PLA_BOX=1: boxed as before.
    if (!g_game_is_la) return ENV("LARECOMP_PLA_BOX") && strcmp(ENV("LARECOMP_PLA_BOX"), "0") != 0;
    static bool last;
    static uint64_t interior_until;  // keep boxing briefly after leaving: the first (dark) frames still show stale sides
    bool in = level_is_interior();
    if (in) interior_until = frame + 8;
    // title / file select (not in play): 16:9 screens; the title's logo glow is drawn too large in the wide image
    // (a blurred copy in the left bar, user 2026-10-09)
    extern int game_in_play(void);
    bool b = g_backdrop_frame == frame || in || frame < interior_until || !game_in_play();
    if (b != last && ENV("LARECOMP_LOG_INDOOR")) LOG("[widescreen] boxed %d at frame %llu\n", b, (unsigned long long)frame);
    last = b;
    return b;
}

// Rooms wider than one screen (multi-cell dungeon rooms, caves, side-view passages) show what the wide camera sees as
// far as the 16:9 view ever reaches on each side, at its scroll limit there (the whole end wall, its doors and the
// dark past it), instead of the 16:9 box; past that, black. Single-screen rooms stay boxed (the 16:9 view doesn't
// scroll there).
// The current camera zone (the level's zone record: id, AABB min at +0x10, max at +0x20, camera params at +0x30)
// is reached through [[sdk+0xcf9e38]+0x680] (found 2026-10-09 by pointer scans, LARECOMP_FIND_FLOATS_PATH);
// the camera's view-projection comes from the scene UBO (vertex slot 5: view, projection, view-projection).
static float g_vp[16];  // rows
bool g_room_wide;  // the last presented frame showed a room wider than 16:9
static uint64_t g_vp_frame = ~0ull;
void widescreen_scene_ubo(const float *u, uint64_t size) {
    // (the frame being translated, as the present that crops it numbers it: with the render thread on, the game
    // thread's counter is already a frame ahead here, and every room read as "no scene camera" - boxed 16:9)
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (g_vp_frame == f) return;
    if (!g_game_is_la) {
        if (size < 48*sizeof(float) || fabsf(fabsf(u[30])-1) > 0.001f ||
            u[31] != 0 || u[15] != 1 || u[12] != 0 || u[13] != 0 || u[14] != 0) return;
        float fw = u[44]*u[44]+u[45]*u[45]+u[46]*u[46];
        if (!(fw > .99f && fw < 1.01f)) return;
        memcpy(g_vp, u+32, sizeof g_vp);
        pla_world_camera(g_vp);
        g_vp_frame = f;
        return;
    }
    if (size != 320) return;  // (the frame's first scene draw)
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1 || u[30] != -1 || u[31] != 0) return;  // perspective
    memcpy(g_vp, u + 32, sizeof g_vp);
    g_vp_frame = f;
}

// Both render backends call this from presentation on the scene thread.
bool pla_tag_camera(float vp[16], float *aspect) {
    extern uint64_t renderer_exec_frame(void);
    if (g_game_is_la || renderer_exec_frame() - g_vp_frame > 1 || g_vp_frame == ~0ull) return false;
    memcpy(vp, g_vp, sizeof g_vp);
    *aspect = g_wide * (16.f/9.f);
    return true;
}

static bool heap_ptr(uint64_t p) { return p >= HEAP_BASE && p + 0x40 <= HEAP_BASE + HEAP_MAX && !(p & 7); }

// The world point seen at ndc (x, y) of the scene camera (g_vp): on the floor (y 0) for top-down rooms, on the plane
// z = zc for side views.
static bool view_point(float x, float y, bool side, float zc, float p[3]) {
    const float *r0 = g_vp, *r1 = g_vp + 4, *r3 = g_vp + 12;
    // (r0 - x r3) . p = 0, (r1 - y r3) . p = 0 with p = (x, 0, z, 1) or (x, y, zc, 1)
    float q0[4], q1[4];
    for (int i = 0; i < 4; i++) q0[i] = r0[i] - x * r3[i], q1[i] = r1[i] - y * r3[i];
    int j = side ? 1 : 2, k = side ? 2 : 1;  // (j: the unknown besides x; k: the fixed coordinate)
    float kv = side ? zc : 0;
    float a = q0[0], b = q0[j], e = -(q0[k] * kv + q0[3]), d = q1[0], f = q1[j], g = -(q1[k] * kv + q1[3]);
    float det = a * f - b * d;
    if (fabsf(det) < 1e-6f) return false;
    p[0] = (e * f - b * g) / det, p[j] = (a * g - e * d) / det, p[k] = kv;
    return true;
}

// Current camera zone's box; false when there is none (title, overworld, loading).
static bool current_zone(float lo[3], float hi[3], uint32_t *id) {
    if (!g_game_is_la) return false;
    uint64_t o = LD64(GA(SDK_SYSTEM_OBJECT));
    if (!heap_ptr(o)) return false;
    uint64_t z = LD64(o + 0x680);
    if (!heap_ptr(z)) return false;
    const float *f = (const float *)(uintptr_t)(z + 0x10);
    for (int i = 0; i < 3; i++) {
        lo[i] = f[i], hi[i] = f[4 + i];
        if (!(hi[i] > lo[i]) || hi[i] - lo[i] > 2000) return false;
    }
    *id = *(const uint32_t *)(uintptr_t)z;
    return true;
}

// The current camera zone record (a dungeon room, an interior), 0 when there is none (overworld, title, loading).
// (Frame pacing: runtime/nvn/pace.c - a room change is a new scene.)
uint64_t game_camera_zone(void) {
    float lo[3], hi[3];
    uint32_t id;
    return current_zone(lo, hi, &id) ? LD64(LD64(GA(SDK_SYSTEM_OBJECT)) + 0x680) : 0;
}

// Horizontal crop (uv of the wide image): ROOM_CROP for a room wider than one screen (u0..u1), ROOM_BOX for a
// single-screen room (16:9 box), ROOM_FULL when the zone doesn't match the camera (no box: the game's camera clamps
// for the wide view, so a 16:9 box around a stale zone's centre cut Link out - user 2026-10-09), ROOM_KEEP when
// there's no recent scene camera (keep the last choice; after half a second without one, e.g. menus: box).
enum { ROOM_KEEP, ROOM_BOX, ROOM_CROP, ROOM_FULL };
static int room_crop(uint64_t frame, double shape, float *u0, float *u1) {
    float lo[3], hi[3];
    uint32_t id;
    if (ENV("LARECOMP_NO_ROOM_WIDE")) return ROOM_BOX;
    if (g_vp_frame > frame || g_vp_frame + 4 < frame) return g_vp_frame + 30 < frame ? ROOM_BOX : ROOM_KEEP;  // (menus: no scene)
    if (!current_zone(lo, hi, &id)) return ROOM_FULL;
    const float *r0 = g_vp, *r3 = g_vp + 12;
    bool side = hi[2] - lo[2] < 6.0f;  // side-view zones are thin in z (the camera looks along z)
    // the point under the screen centre (ndc 0, 0): on the floor (y 0) for top-down rooms, on the zone's centre
    // plane for side views
    float c[3];
    if (!view_point(0, 0, side, (lo[2] + hi[2]) / 2, c)) return ROOM_KEEP;
    int r;
    bool wide = hi[0] - lo[0] >= 16.0f;  // (cells are 15)
    if (c[0] < lo[0] - 1 || c[0] > hi[0] + 1) r = ROOM_FULL;  // camera outside the zone: stale zone
    else if (!wide) r = fabsf(c[0] - (lo[0] + hi[0]) / 2) < 1.0f ? ROOM_BOX : ROOM_FULL;  // centred or stale
    else {
        // The 16:9 game camera's scroll range in this zone: it stops where the bottom corner of its view on the floor
        // is one tile (1.5) past the zone's edge (Key Cavern 03B-03C at 16:9 and 21:9, Ukuku Prairie cave 02C), in
        // side views where its edge meets the zone's (Bottle Grotto 05D); a zone narrower than that keeps it at the
        // centre. The wide camera is clamped the same way for its own wider view, so it scrolls less (or not at all).
        float zc = (lo[2] + hi[2]) / 2, pb[3], pb0[3], pm[3];
        if (!view_point(1, -1, side, zc, pb) || !view_point(0, -1, side, zc, pb0) || !view_point(1, 0, side, zc, pm))
            return ROOM_KEEP;
        float bottom16 = (pb[0] - pb0[0]) / g_wide, mid16 = (pm[0] - c[0]) / g_wide;  // half widths of a 16:9 view
        float mid = (lo[0] + hi[0]) / 2;
        float margin = side ? 0.0f : 1.5f;
        float cmin = fminf(mid, lo[0] - margin + bottom16), cmax = fmaxf(mid, hi[0] + margin - bottom16);
        // Shown: as far as the 16:9 view ever reaches on each side (at the scroll limit: the whole wall, its doors and
        // the dark past it), taken on the screen's middle row, never less than the 16:9 box. A room the wide view
        // holds whole shows black on both sides.
        float ndc[2];
        r = ROOM_CROP;
        for (int e = 0; e < 2; e++) {
            float x = e ? cmax + mid16 : cmin - mid16;
            float w = r3[0] * x + r3[1] * c[1] + r3[2] * c[2] + r3[3];
            if (!(w > 0.01f)) return ROOM_KEEP;
            ndc[e] = (r0[0] * x + r0[1] * c[1] + r0[2] * c[2] + r0[3]) / w;
        }
        float b0 = (float)((1.0 - 1.0 / shape) / 2), b1 = 1.0f - b0;
        *u0 = fminf(b0, fmaxf(0.0f, (ndc[0] + 1) / 2));
        *u1 = fmaxf(b1, fminf(1.0f, (ndc[1] + 1) / 2));
        if (ENV("LARECOMP_LOG_ROOMCAM") && frame % 30 == 0)
            LOG("[roomcam] f%llu zone %u x %.2f..%.2f, camera x %.2f, 16:9 camera range %.2f..%.2f -> shown x %.2f..%.2f "
                "(u %.3f..%.3f)\n", (unsigned long long)frame, id, lo[0], hi[0], c[0], cmin, cmax, cmin - mid16,
                cmax + mid16, *u0, *u1);
    }
    static uint32_t last_id = ~0u;
    static int last_r = -1;
    if ((id != last_id || r != last_r) && ENV("LARECOMP_LOG_INDOOR"))
        LOG("[widescreen] zone %u x %.1f..%.1f z %.1f..%.1f%s, camera x %.1f: %s at frame %llu\n", id, lo[0], hi[0], lo[2],
            hi[2], side ? " (side view)" : "", c[0], r == ROOM_CROP ? "crop" : r == ROOM_BOX ? "box" : "full (stale zone)",
            (unsigned long long)frame);
    last_id = id, last_r = r;
    return r;
}

// Presented part of the image (crop: uv origin and size) and its place in the window: interiors and dungeons show
// their 16:9 centre (taller outputs: the 16:9 band), rooms wider than one screen what 16:9 shows of them (room_crop).
void widescreen_present_crop(uint64_t frame, double shape, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    static uint64_t last;  // (last wide boxed frame: room changes slide the edges instead of jumping)
    static float cu0, cu1;
    crop[0] = crop[1] = 0, crop[2] = crop[3] = 1;
    g_room_wide = false;
    if (shape == 1.0 && ENV("LARECOMP_LOG_ROOMCAM")) {  // (LARECOMP_LOG_ROOMCAM: the camera and crop every 30 frames,
        float a, b;                                     // at 16:9 too, to check the scroll range against the game's)
        extern int game_in_play(void);
        if (game_in_play()) room_crop(frame, shape, &a, &b);
    }
    if (shape == 1.0 || !widescreen_frame_boxed(frame)) return;
    if (shape < 1.0) {
        crop[1] = (float)((1.0 - shape) / 2); crop[3] = (float)shape;
        double nh = *vh * shape; *vy += (*vh - nh) / 2; *vh = nh;
        return;
    }
    static int mode = ROOM_BOX;
    float u0 = 0, u1 = 1;
    static float k0, k1;  // (ROOM_KEEP: the last target)
    extern int game_in_play(void);
    int m = game_in_play() ? room_crop(frame, shape, &u0, &u1) : ROOM_BOX;
    if (m == ROOM_KEEP) m = mode, u0 = k0, u1 = k1;
    if (m == ROOM_BOX) u0 = (float)((1.0 - 1.0 / shape) / 2), u1 = 1.0f - u0;
    if (m == ROOM_FULL) u0 = 0, u1 = 1;
    mode = m, k0 = u0, k1 = u1;
    g_room_wide = m != ROOM_BOX;
    if (frame <= last + 2 && frame > last) {
        const float step = 0.03f;  // of the image width per frame
        cu0 += fmaxf(-step, fminf(step, u0 - cu0));
        cu1 += fmaxf(-step, fminf(step, u1 - cu1));
    } else {
        cu0 = u0, cu1 = u1;
    }
    last = frame;
    crop[0] = cu0, crop[2] = cu1 - cu0;
    *vx += *vw * cu0, *vw *= cu1 - cu0;
}

// Current level name for logs ("-" when not in play).
const char *game_level_name(void) {
    if (!g_game_is_la) return "-";  // (Link's Awakening's player status: no level name for another game)
    extern int game_in_play(void);
    uint64_t ps = LD64(GA(PLAYER_STATUS_PTR));
    return game_in_play() && ps && *(const char *)(uintptr_t)ps ? (const char *)(uintptr_t)ps : "-";
}
