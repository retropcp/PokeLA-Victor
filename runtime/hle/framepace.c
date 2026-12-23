// Frame pacing: the game's speed doesn't depend on the frame rate.
// The game advances its world each frame by its frame period (16.67 ms) times the swap interval its frame timer
// (f_700000c910) reads from the system object - normally 1. When a frame takes longer than a vsync (GPU-bound at
// 32:9, a hitch), the next frame starts a vsync later but still advanced only 16.67 ms: slow motion (30 fps = half
// speed). tools/patches.py FRAME_STEPS_SITE routes that read here: we return how many vsyncs really passed since
// the last frame, so the world advances by the time that passed. The game's own waiting is unaffected (it reads
// the interval nowhere else). Shared by the macOS and Windows builds.
// FINDING (2026-10-09): forcing 2 steps did NOT change Link's walking speed - gameplay is a true fixed step per
// frame; this timer feeds something else. Kept for research, off by default. (2026-10-18: the read is the game's
// dynamic resolution's frame budget - tools/patches.py GAME_DYNRES_SITE, now off, so it no longer runs at all.)
//   LARECOMP_FRAMEPACE=1     hand the timer the vsyncs elapsed (default: the game's own value)
//   LARECOMP_FRAME_STEPS_MAX maximum steps per frame (default 4: after a long stall the game doesn't jump ahead)
//   LARECOMP_FORCE_STEPS=<n> (test) always n
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"

extern volatile uint64_t g_vsync_count;  // runtime/hle/vi.c
uint64_t g_frame_steps_late;             // (stats) frames that advanced more than one step

uint32_t rt_frame_steps(uint32_t interval) {
    static int on = -1, max_steps, forced;
    if (on < 0) {
        const char *e = ENV("LARECOMP_FRAMEPACE");
        on = e ? atoi(e) != 0 : 0;  // off by default: the world (Link's movement) doesn't use this step (tested)
        e = ENV("LARECOMP_FRAME_STEPS_MAX");
        max_steps = e ? atoi(e) : 4;
        if (max_steps < 1) max_steps = 1;
        e = ENV("LARECOMP_FORCE_STEPS");
        forced = e ? atoi(e) : 0;
    }
    static int ncall;
    if (ENV("LARECOMP_LOG_FRAMEPACE") && ncall++ % 120 == 0) LOG("[framepace] call %d interval %u vsync %llu\n", ncall, interval, (unsigned long long)g_vsync_count);
    if (forced > 0) return (uint32_t)forced;
    static uint64_t last;
    uint64_t now = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
    uint64_t steps = last ? now - last : 1;
    last = now;
    if (!on) return interval;
    if (steps < interval) steps = interval;  // (the game's own 30 fps mode: it waits that many vsyncs anyway)
    if (steps < 1) steps = 1;
    if (steps > (uint64_t)max_steps) steps = (uint64_t)max_steps;
    if (steps > 1) g_frame_steps_late++;
    return (uint32_t)steps;
}

// Pokémon Z-A's frame mode (tools/patches.py ZA_BUILDS): its configured vsyncs per frame - 1 (1: 30 fps). With
// the fps60 setting (or LARECOMP_FPS=60) 0: it presents every vsync and steps its world 1/60 s a frame. A frame
// that takes longer still steps 1/60 s: below 60 fps the whole game moves in slow motion (a player's log: 35 fps
// = 58% speed; the CPU-side game code couldn't keep up, an RTX 4060 waiting half the time). So the setting backs off
// by itself: presented below FPS60_MIN for FPS60_SLOW_S seconds in a row (after FPS60_WARM_S to settle - shaders
// building right after the switch), the game goes back to 30 fps for the rest of the session and the overlay says so
// (menu_notice). Choosing 60 again in F1 tries again. LARECOMP_FPS=30: as is; LARECOMP_FPS=60 or F1's "60 fps (always)"
// (fps60_lock): 60, no backing off - for players who'd rather have some slow motion than 30 fps.
// Seconds spent building shaders count neither way (#22: an RX 9070 XT with a cold pipeline cache had three 1-2 s
// shader stalls in a battle and went back to 30 for the session, holding 60 otherwise).
#include "../settings.h"
#include "../platform.h"
#define FPS60_MIN 50
#define FPS60_SLOW_S 5
#define FPS60_WARM_S 5
bool g_za_frame_hook;    // (the game is Pokémon Z-A: exec.c leaves its GPU timing counters alone)
bool g_fps60_fell_back;  // (60 fps chosen, but this session went back to 30: runtime/ui/menu.mm says so)
static bool fps60_holds(void) {
    extern uint64_t renderer_present_count(void);
    extern void menu_notice(const char *text, int seconds);
    static int last_setting = -1, warm, slow;
    static uint64_t t0, p0;
    int setting = g_settings.fps60 | g_settings.fps60_lock << 1;
    if (last_setting != setting) {  // (chosen again in F1: a new try)
        last_setting = setting;
        g_fps60_fell_back = false, warm = slow = 0, t0 = 0;
    }
    if (!g_settings.fps60 || g_fps60_fell_back) return false;
    if (g_settings.framegen) return true;  // (60 chosen with frame generation: never drops to the 30 fps fallback)
    if (g_settings.fps60_lock) return true;
    uint64_t now = plat_now_ns(), pc = renderer_present_count();
    if (!t0) { t0 = now, p0 = pc; return true; }
    if (now - t0 < 1000000000ull) return true;
    double fps = (double)(pc - p0) * 1e9 / (double)(now - t0);
    t0 = now, p0 = pc;
    if (warm < FPS60_WARM_S) { warm++; return true; }
    static double min = -1;  // LARECOMP_FPS60_MIN: another floor (tests: 59 makes a busy scene back off)
    if (min < 0) min = ENV("LARECOMP_FPS60_MIN") ? atof(ENV("LARECOMP_FPS60_MIN")) : FPS60_MIN;
    extern uint64_t renderer_shader_builds(void);  // (the renderer: builds done, top bit = one being built now)
    static uint64_t b0;
    uint64_t b = renderer_shader_builds();
    bool building = (b >> 63) || (b & ~(1ull << 63)) - (b0 & ~(1ull << 63)) >= 2;  // (one now, or a few this second)
    b0 = b;
    if (!building) slow = fps < min ? slow + 1 : 0;
    if (slow < FPS60_SLOW_S) return true;
    g_fps60_fell_back = true;
    LOG("[pace] 60 fps not held (%.0f fps for %d s): back to 30 fps - below 60 the game moves in slow motion\n", fps, slow);
    menu_notice("60 fps turned off: this PC didn't keep 60 fps, and below that the game moves in slow motion. "
                "Back to 30 fps (choose 60 again in F1 to retry).", 8);
    return false;
}
int32_t rt_za_frame_cfg(int32_t cfg) {
    g_za_frame_hook = true;
    const char *e = ENV("LARECOMP_FPS");
    bool on = e ? atoi(e) >= 60 : fps60_holds();
    static int logged = -1;
    if (logged != (int)on) { logged = on; LOG("[pace] game frame mode %d -> %d (%s)\n", cfg, on ? 0 : cfg, on ? "60 fps" : "as is"); }
    return on ? 0 : cfg;
}

bool rt_pla_is_60fps(void) {
    g_za_frame_hook = true;
    static int env_fps = -2;
    if (env_fps == -2) {
        const char *e = ENV("LARECOMP_FPS");
        env_fps = e ? (atoi(e) >= 60 ? 1 : 0) : -1;
    }
    if (env_fps >= 0) return env_fps != 0;
    // Frame generation no longer forces the 60 fps clock: it doubles whatever the game runs at. Pokémon Legends: Arceus
    // counts frames in some of its systems (thrown food lasts half as long at 60 - wild Pokémon can't reach it, #9;
    // menus, dialogue and some effects run fast; the reason FPSLocker never made it a 60 fps patch), so 30 fps with
    // frame generation keeps the Switch's game logic and still shows 60.
    return g_settings.fps60;
}

// Pokémon Legends: Arceus 1.1.1 dynamic frame delta-time (tools/pla_patches.py):
// PLA's frame clock (vtable 0x7004171538, f_70027812dc -> f_7002783048) loads a 64-bit nanosecond duration from
// 0x700397e8d0 (mode 0 = 0x00fe502b = 16,666,667 ns for 60 FPS; mode 1 = 0x01fca056 = 33,333,334 ns for 30 FPS)
// into 4 clock slots (0..3), and every game subsystem divides that nanosecond value by 1e9 to obtain float dt (seconds).
// By supplying the real wall-clock frame duration in nanoseconds (clamped to [16.67 ms, 50.0 ms] when 60 FPS is on),
// PLA runs at 1.0x normal speed at 60 FPS (no 2x speed-up) AND stays at 1.0x speed if FPS dips below 60 (no slow-motion),
// matching TotK Recomp's dynamic delta-time behavior.
static uint64_t g_pla_cur_dt_ns = 0x01fca056ull;

static uint64_t pla_frame_dt_ns(uint32_t slot, uint64_t default_ns) {
    bool fps60 = rt_pla_is_60fps();
    uint64_t target_ns = fps60 ? 0x00fe502bull : (default_ns ? default_ns : 0x01fca056ull);
    static uint64_t last_ns, cur_dt_ns;
    static int logged_mode = -1;
    if (logged_mode != (int)fps60) {
        logged_mode = (int)fps60;
        last_ns = 0;
        cur_dt_ns = target_ns;
        LOG("[pace] PLA frame clock mode: %s (target dt = %.3f ms, dynamic delta-time enabled)\n",
            fps60 ? "60 FPS" : "30 FPS", (double)target_ns / 1e6);
    }
    if (slot == 0 || !cur_dt_ns) {
        uint64_t now = plat_now_ns();
        uint64_t real_ns = last_ns ? (now - last_ns) : target_ns;
        last_ns = now;
        const char *dyn = ENV("LARECOMP_DYNAMIC_DT");
        if (dyn && atoi(dyn) == 0) {
            cur_dt_ns = target_ns;
        } else if (real_ns > 100000000ull) {
            // Ignore long loading / shader-compile stalls (> 100 ms) so the player doesn't jump ahead
            cur_dt_ns = target_ns;
        } else {
            // Clamp to the active mode's target frame time floor and 20 FPS ceiling (50 ms) max step;
            // in 30 FPS mode, absorb minor sleep/present jitter up to 40 ms so 30 FPS stays rock-steady
            if (!fps60 && real_ns <= 40000000ull) {
                cur_dt_ns = target_ns;
            } else {
                if (real_ns < target_ns) real_ns = target_ns;
                if (real_ns > 50000000ull) real_ns = 50000000ull;  // floor at 20 FPS (50 ms) max step
                cur_dt_ns = cur_dt_ns ? (cur_dt_ns * 3 + real_ns) / 4 : real_ns;
            }
        }
        __atomic_store_n(&g_pla_cur_dt_ns, cur_dt_ns, __ATOMIC_RELAXED);
    }
    return cur_dt_ns;
}

float rt_pla_dt_sec(void) {
    uint64_t ns = __atomic_load_n(&g_pla_cur_dt_ns, __ATOMIC_RELAXED);
    if (!ns) ns = rt_pla_is_60fps() ? 16666667ull : 33333333ull;
    if (ns == 33333333ull || ns == 33333334ull) return 1.0f / 30.0f;
    float dt = (float)((double)ns / 1e9);
    if (dt < (1.0f / 120.0f)) dt = 1.0f / 120.0f;
    if (dt > 0.05f) dt = 0.05f;
    return dt;
}

uint32_t rt_pla_dt_bits(void) {
    float dt = rt_pla_dt_sec();
    uint32_t bits;
    memcpy(&bits, &dt, sizeof(bits));
    return bits;
}

// Convert per-frame calls on 30Hz integer counters into 30Hz steps using real delta-time.
uint32_t rt_pla_step30_slot(uint32_t slot) {
    enum { NSLOTS = 8 };
    static int lock;
    static double acc[NSLOTS];
    if (slot >= NSLOTS) slot = 0;
    float dt = rt_pla_dt_sec();
    double inc = (double)dt * 30.0;
    if (fabs(inc - 1.0) < 1e-4) inc = 1.0;
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    acc[slot] += inc;
    uint32_t steps = (uint32_t)(acc[slot] + 1e-5);
    if (steps > 0) {
        acc[slot] -= (double)steps;
        if (acc[slot] < 0.0) acc[slot] = 0.0;
    }
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return steps;
}

// Per-object 30Hz stepper (e.g. FieldMessageWindow): independent accumulator per pointer so
// multiple simultaneous windows never steal steps from each other.
uint32_t rt_pla_step30_key(uint64_t key) {
    enum { N = 256, PROBE = 8 };
    static int lock;
    static uint32_t use_seq;
    static struct { uint64_t key; uint32_t last_use; double acc; } tab[N];
    float dt = rt_pla_dt_sec();
    double inc = (double)dt * 30.0;
    if (fabs(inc - 1.0) < 1e-4) inc = 1.0;
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 56);
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    uint32_t seq = ++use_seq;
    int slot = -1, oldest = (int)h;
    for (uint32_t i = 0; i < PROBE; i++) {
        uint32_t j = (h + i) & (N - 1);
        if (tab[j].key == key) { slot = (int)j; break; }
        if (tab[j].key == 0 && slot < 0) slot = (int)j;
        if ((int32_t)(tab[j].last_use - tab[oldest].last_use) < 0) oldest = (int)j;
    }
    if (slot < 0) slot = oldest;
    if (tab[slot].key != key) { tab[slot].key = key; tab[slot].acc = 0.0; }
    tab[slot].last_use = seq;
    tab[slot].acc += inc;
    uint32_t steps = (uint32_t)(tab[slot].acc + 1e-5);
    if (steps > 0) {
        tab[slot].acc -= (double)steps;
        if (tab[slot].acc < 0.0) tab[slot].acc = 0.0;
    }
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return steps;
}

// Convert PLA's AI/BT per-entity +1 frame step (0x7001051868, [entity + 0x88]) into 30Hz ticks.
// [entity + 0x84] and [entity + 0x88] are reset every active BT tick, so fractional 1/30s remainder
// is tracked per entity pointer across frames to keep wait/cooldown timers at exact 1.0x speed.
uint32_t rt_pla_bt_tick_inc(uint64_t entity_ptr, uint32_t prev_ticks, float dt_sec) {
    if (dt_sec <= 0.0f || dt_sec > 0.2f) dt_sec = rt_pla_dt_sec();
    enum { NENT = 4096, PROBE = 8 };
    static int lock;
    static uint32_t evict_rr;
    static struct { uint64_t ptr; float rem; } tab[NENT];
    const float step30 = 1.0f / 30.0f;
    if (fabsf(dt_sec - step30) < 1e-4f) dt_sec = step30;
    uint32_t base = (uint32_t)((entity_ptr >> 4) ^ (entity_ptr >> 16)) & (NENT - 1);
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    uint32_t idx = base;
    for (uint32_t k = 0; k < PROBE; k++) {
        uint32_t i = (base + k) & (NENT - 1);
        if (tab[i].ptr == entity_ptr || tab[i].ptr == 0) {
            idx = i;
            break;
        }
        if (k == PROBE - 1) idx = (base + (evict_rr++ & (PROBE - 1))) & (NENT - 1);
    }
    if (tab[idx].ptr != entity_ptr) {
        tab[idx].ptr = entity_ptr;
        tab[idx].rem = 0.0f;
    }
    float rem = tab[idx].rem + dt_sec;
    uint32_t inc = 0;
    while (rem + 1e-5f >= step30) {
        rem -= step30;
        if (rem < 0.0f) rem = 0.0f;
        inc++;
    }
    tab[idx].rem = rem;
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return prev_ticks + inc;
}

// Delta-time stepper for PLA BattleSequence (.wbin) frame cursors ([x19+0xe8]) so battles run at 1.0x speed
// at any FPS while hitting exact integer keyframe equality checks (fcmp s1, s0; b.eq).
float rt_pla_bt_seq_next(uint64_t seq_ptr, float cur, float rate) {
    if (rate == 0.0f) return cur;
    enum { NSEQ = 2048, PROBE = 8 };
    static int lock;
    static uint32_t evict_rr;
    static struct { uint64_t ptr; float expected; float rem; } tab[NSEQ];
    float scale = rt_pla_dt_sec() * 30.0f;
    if (fabsf(scale - 1.0f) < 1e-4f) scale = 1.0f;
    float delta = rate * scale;
    uint32_t base = (uint32_t)((seq_ptr >> 4) ^ (seq_ptr >> 16)) & (NSEQ - 1);
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    uint32_t idx = base;
    for (uint32_t k = 0; k < PROBE; k++) {
        uint32_t i = (base + k) & (NSEQ - 1);
        if (tab[i].ptr == seq_ptr || tab[i].ptr == 0) {
            idx = i;
            break;
        }
        if (k == PROBE - 1) idx = (base + (evict_rr++ & (PROBE - 1))) & (NSEQ - 1);
    }
    float carry = 0.0f;
    if (tab[idx].ptr == seq_ptr && fabsf(cur - tab[idx].expected) < 1e-3f) carry = tab[idx].rem;
    else tab[idx].ptr = seq_ptr;
    float raw = cur + carry + delta;
    if (fabsf(raw - roundf(raw)) < 1e-5f) raw = roundf(raw);
    float next = raw;
    float rem = 0.0f;
    if (delta > 0.0f) {
        float c0 = floorf(cur + 1e-5f);
        float c1 = floorf(raw);
        if (c1 > c0) {
            next = c0 + 1.0f;
            rem = raw - next;
        }
    } else if (delta < 0.0f) {
        float c0 = ceilf(cur - 1e-5f);
        float c1 = ceilf(raw);
        if (c1 < c0) {
            next = c0 - 1.0f;
            rem = raw - next;
        }
    }
    tab[idx].expected = next;
    tab[idx].rem = rem;
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return next;
}

// Game time handed out (slot 0: once per game frame), for pace_report's speed check
static _Atomic uint64_t g_game_time_ns, g_game_frames;
_Atomic uint64_t g_fg_presents;  // (runtime/nvn/vulkan/device.c: frame generation's in-between frames shown)
uint64_t rt_pla_frame_dt_ns(uint32_t slot, uint64_t default_ns) {
    uint64_t dt = pla_frame_dt_ns(slot, default_ns);
    if (slot == 0) g_game_time_ns += dt, g_game_frames++;
    return dt;
}

// The log's pacing report (game thread, every present: runtime/nvn/objects.c present_pace), so a speed problem shows
// in a player's log by itself - "the game runs fast" was only found by asking (2026-11-13: 30 fps with VSync off
// (Unlimited) ran 1.5x in the field and 8x in menus, the log only had fps lines):
// - [speed] every LARECOMP_SPEED_LOG seconds (default 10, 0: off): game time against real time (1.00x: the
//   Switch's speed; flagged past 1.15x / under 0.85x), the game's and the screen's frame rates, the clock mode,
//   the present interval, VSync and whether the presents are paced, frame generation;
// - [settings] changed: the frame rate, frame generation, VSync, aspect ratio, FOV and resolution, when F1 changes them.
void pace_report(int interval, bool paced) {
    static int every = -1;
    if (every < 0) every = ENV("LARECOMP_SPEED_LOG") ? atoi(ENV("LARECOMP_SPEED_LOG")) : 10;
    static struct { int fps60, lock, fg, vsync, aspect, fov, res; } last = {-1, -1, -1, -1, -1, -1, -1};
    if (last.fps60 != g_settings.fps60 || last.lock != g_settings.fps60_lock || last.fg != g_settings.framegen ||
        last.vsync != g_settings.vsync || last.aspect != g_settings.aspect || last.fov != g_settings.fov ||
        last.res != g_settings.res_mode) {
        static const char *const vs[] = {"off (mailbox)", "on (60 Hz)", "off (unlimited)"};
        if (last.fps60 >= 0)
            LOG("[settings] changed: frame rate %s%s, frame generation %s, vsync %s, aspect %s, fov %d, resolution %s\n",
                g_settings.fps60 ? "60 (experimental)" : "30", g_settings.fps60 && !g_settings.fps60_lock ? " (drop to 30)" : "",
                g_settings.framegen ? "on" : "off", vs[g_settings.vsync >= 0 && g_settings.vsync < 3 ? g_settings.vsync : 0],
                g_settings.aspect == ASPECT_ORIGINAL ? "16:9" : "unlocked", g_settings.fov, settings_res_name(g_settings.res_mode));
        last.fps60 = g_settings.fps60, last.lock = g_settings.fps60_lock, last.fg = g_settings.framegen;
        last.vsync = g_settings.vsync, last.aspect = g_settings.aspect, last.fov = g_settings.fov, last.res = g_settings.res_mode;
    }
    if (!every) return;
    extern uint64_t renderer_present_count(void);
    static uint64_t t0, gt0, gf0, pc0, fg0;
    uint64_t now = plat_now_ns(), gt = g_game_time_ns, gf = g_game_frames, pc = renderer_present_count(), fg = g_fg_presents;
    if (!t0 || now < t0) { t0 = now, gt0 = gt, gf0 = gf, pc0 = pc, fg0 = fg; return; }
    if (now - t0 < (uint64_t)every * 1000000000ull) return;
    double wall = (double)(now - t0) / 1e9, game = (double)(gt - gt0) / 1e9, ratio = game / wall;
    uint64_t frames = gf - gf0;
    double drawn = (double)(pc - pc0) / wall, shown = (double)(pc - pc0 + fg - fg0) / wall;
    static const char *const vs[] = {"off (mailbox)", "on (60 Hz)", "off (unlimited)"};
    LOG("[speed] %.0f s: game time %.2fx real time%s (%llu game frames, %.1f ms each), %.1f fps drawn, %.1f fps on screen%s, "
        "clock %s, present interval %d %s, vsync %s\n", wall, ratio,
        !frames ? " (clock not running: loading / start screen)" : ratio > 1.15 ? " <- FASTER than real time" :
        ratio < 0.85 ? " <- slow motion" : "",
        (unsigned long long)frames, frames ? (double)(gt - gt0) / 1e6 / (double)frames : 0.0, drawn, shown,
        g_settings.framegen ? " (frame generation on)" : "", rt_pla_is_60fps() ? "60 fps (dynamic dt)" : "30 fps (dynamic dt)",
        interval, paced ? "(paced)" : "(not paced)", vs[g_settings.vsync >= 0 && g_settings.vsync < 3 ? g_settings.vsync : 0]);
    t0 = now, gt0 = gt, gf0 = gf, pc0 = pc, fg0 = fg;
}

uint32_t rt_pla_inv_dt_bits(void) {
    float inv = 1.0f / rt_pla_dt_sec();
    if (fabsf(inv - 30.0f) < 1e-3f) return 0x41efffffu;
    uint32_t u;
    memcpy(&u, &inv, sizeof u);
    return u;
}

uint32_t rt_pla_inv_dt30_bits(void) {
    float inv = 1.0f / rt_pla_dt_sec();
    uint32_t u;
    memcpy(&u, &inv, sizeof u);
    return u;
}



float rt_pla_dt30_scale(void) {
    float s = rt_pla_dt_sec() * 30.0f;
    if (s < 0.1f) s = 0.1f;
    if (s > 3.0f) s = 3.0f;
    return s;
}

uint32_t rt_pla_30hz_step_for(uint64_t key, uint32_t val, int dir) {
    enum { N = 2048, PROBE = 16 };
    typedef struct {
        uint64_t key;
        uint32_t last_val;
        uint32_t last_use;
        float acc;
    } StepEntry;
    static StepEntry tbl[N];
    static volatile int lock = 0;
    static uint32_t use_seq = 0;

    float inc = rt_pla_dt30_scale();
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 53);
    uint32_t step = 0;

    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    uint32_t seq = ++use_seq;
    int slot = -1, oldest = (int)h;
    for (uint32_t i = 0; i < PROBE; i++) {
        uint32_t j = (h + i) & (N - 1);
        if (tbl[j].key == key) {
            slot = (int)j;
            break;
        }
        if (tbl[j].key == 0 && slot < 0) slot = (int)j;
        if ((int32_t)(tbl[j].last_use - tbl[oldest].last_use) < 0) oldest = (int)j;
    }
    if (slot < 0) slot = oldest;

    StepEntry *e = &tbl[slot];
    bool fresh = (e->key != key) ||
                 (dir == 0 ? (val > e->last_val) : (val < e->last_val));
    if (fresh) {
        e->key = key;
        e->acc = 0.0f;
    }
    e->last_use = seq;
    e->acc += inc;
    if (e->acc >= 1.0f) {
        step = (uint32_t)e->acc;
        e->acc -= (float)step;
    }
    if (dir == 0) {
        if (step > val) step = val;
        uint32_t next = val - step;
        if (next == 0) {
            e->key = 0;
            e->last_val = 0;
            e->last_use = 0;
            e->acc = 0.0f;
        } else {
            e->last_val = next;
        }
    } else {
        e->last_val = val + step;
    }
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return step;
}
