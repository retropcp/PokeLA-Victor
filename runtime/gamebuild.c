// Builds the game code library on the player's machine (runtime/gamebuild.h).
#include "gamebuild.h"
#include "build_cache.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <signal.h>
#endif

#include <pthread.h>
#include <stdarg.h>

#include "gamelib.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"

// From the Makefile: the flags the game code is compiled and linked with (as `make` builds it in a source checkout)
#ifndef GAMELIB_CFLAGS
#define GAMELIB_CFLAGS "-O1 -fno-strict-aliasing -fvisibility=hidden"
#endif
#ifndef GAMELIB_SHARED
#define GAMELIB_SHARED "-shared"
#endif
#ifndef GAMELIB_BASE_ID
#define GAMELIB_BASE_ID "dev"
#endif

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

// ------------------------------------------------------------------ child processes
// Every one running, so that quitting mid-build ends them too (atexit) instead of leaving compilers behind.
#define MAX_PROCS 80
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static PlatProc g_procs[MAX_PROCS];
static int g_nprocs;
static bool g_quitting;

static void end_all(void) {
    pthread_mutex_lock(&g_plock);
    g_quitting = true;
    for (int i = 0; i < g_nprocs; i++) plat_proc_kill(g_procs[i]);
    g_nprocs = 0;
    pthread_mutex_unlock(&g_plock);
}

static PlatProc spawn(char **argv, const char *log) {
    pthread_mutex_lock(&g_plock);
    PlatProc p = g_quitting ? 0 : plat_spawn((const char *const *)argv, log, false);
    if (p && g_nprocs < MAX_PROCS) g_procs[g_nprocs++] = p;
    pthread_mutex_unlock(&g_plock);
    return p;
}

// plat_proc_wait without blocking, then forgotten once it has ended
static int finished(PlatProc p) {
    pthread_mutex_lock(&g_plock);
    int r = plat_proc_wait(p, false);
    if (r >= 0)
        for (int i = 0; i < g_nprocs; i++)
            if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; break; }
    pthread_mutex_unlock(&g_plock);
    return r;
}

static void stop(PlatProc p) {  // ends one that is still running, then forgotten
    pthread_mutex_lock(&g_plock);
    bool ours = false;
    for (int i = 0; i < g_nprocs; i++)
        if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; ours = true; break; }
    pthread_mutex_unlock(&g_plock);
    if (ours) plat_proc_kill(p);
}

static void sleep_ms(int ms) { plat_sleep_until_ns(plat_now_ns() + (uint64_t)ms * 1000000ull); }

// ------------------------------------------------------------------ argument lists
typedef struct { char **v; int n, cap; } Args;
static void add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->v = (char **)realloc(a->v, sizeof *a->v * a->cap);
    }
    a->v[a->n++] = strdup(s);
    a->v[a->n] = NULL;
}
static void add_split(Args *a, const char *flags) {  // (space-separated, no quoting)
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", flags);
    for (char *t = strtok(buf, " "); t; t = strtok(NULL, " ")) add(a, t);
}
static void args_free(Args *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    memset(a, 0, sizeof *a);
}

// ------------------------------------------------------------------ the tools
typedef struct {
    char gen[1100], gen_script[1100];  // generator: lasgen, or (source checkout) the venv's python + tools/gen.py
    char cc[1100];                     // compiler: zig (as `zig cc`), or LARECOMP_CC / clang
    bool zig;
    char inc[1100], entry[1100], hle[1100];  // headers the game code includes, tools/gamelib_entry.c, HLE names
#ifdef _WIN32
    char implib[1100];  // the .exe's import library (the runtime functions the game code calls)
    char zig_rt[1100];  // the release's zig: its runtime built ahead of time (zig/rt, tools/zig_slim.sh), "" = none
#endif
} Tools;

static bool file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool find_tools(Tools *t) {
    memset(t, 0, sizeof *t);
    const char *e = getenv("LARECOMP_GEN");
    if (e && *e) snprintf(t->gen, sizeof t->gen, "%s", e);
    else if (!rt_resource("lasgen" SEP "lasgen" PLAT_EXE_SUFFIX, NULL, t->gen, sizeof t->gen) &&
             !(rt_resource(NULL, "tools/" PLAT_VENV_PYTHON, t->gen, sizeof t->gen) &&
               rt_resource(NULL, "tools/gen.py", t->gen_script, sizeof t->gen_script)))
        return false;
    e = getenv("LARECOMP_CC");
    if (e && *e) snprintf(t->cc, sizeof t->cc, "%s", e);
    else if (rt_resource("zig" SEP "zig" PLAT_EXE_SUFFIX, NULL, t->cc, sizeof t->cc)) t->zig = true;
#ifndef _WIN32
    else if (rt_dev_mode() && file_exists("/usr/bin/clang")) snprintf(t->cc, sizeof t->cc, "/usr/bin/clang");
#endif
    else return false;
    if (!rt_resource("gamelib-src" SEP "cpu.h", "runtime/cpu.h", t->inc, sizeof t->inc) ||
        !rt_resource("gamelib-src" SEP "gamelib_entry.c", "tools/gamelib_entry.c", t->entry, sizeof t->entry) ||
        !rt_resource("gamelib-src" SEP "hle_symbols.txt", "runtime/hle/hle_symbols.txt", t->hle, sizeof t->hle))
        return false;
    char *s = strrchr(t->inc, '/'), *b = strrchr(t->inc, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
#ifdef _WIN32
    if (!rt_resource("PokeLA-Victor.dll.a", "build/PokeLA-Victor.dll.a", t->implib, sizeof t->implib) &&
        !rt_resource("PokeL-ARecomp.dll.a", "build/PokeL-ARecomp.dll.a", t->implib, sizeof t->implib) &&
        !rt_resource("lasrecomp.dll.a", "build/lasrecomp.dll.a", t->implib, sizeof t->implib)) return false;
    t->zig_rt[0] = 0;
    // (zig/rt-v2: the same runtime built for x86-64-v2, for gamelib_old_cpu)
    const char *rsp = gamelib_old_cpu() ? "zig" SEP "rt-v2" SEP "link.rsp" : "zig" SEP "rt" SEP "link.rsp";
    if (t->zig && rt_resource(rsp, NULL, t->zig_rt, sizeof t->zig_rt)) {
        char *s = strrchr(t->zig_rt, '/'), *b = strrchr(t->zig_rt, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else t->zig_rt[0] = 0;
    }
#endif
    return true;
}

bool gamebuild_available(void) {
    Tools t;
    return find_tools(&t);
}

// zig cc on Linux: an explicit target, so it uses its own glibc headers and stubs instead of looking for the system's
// (SteamOS and other systems without development packages have none: "failed to find libc installation", #181)
#if defined(__linux__) && defined(__x86_64__)
#define ZIG_TARGET "x86_64-linux-gnu"
#elif defined(__linux__) && defined(__aarch64__)
#define ZIG_TARGET "aarch64-linux-gnu"
#else
#define ZIG_TARGET ""
#endif

static void compiler(Args *a, const Tools *t) {
    add(a, t->cc);
    if (t->zig) add(a, "cc");
    if (t->zig && ZIG_TARGET[0]) add(a, "-target"), add(a, ZIG_TARGET);
}

// ------------------------------------------------------------------ generator progress (its log)
typedef struct {
    const char *name;
    char log[1100], out[1100];
    PlatProc p;
    int exit;                // -1 while running
    bool retried, retry_wait;  // (Windows: ran again once, alone, after ending with nothing written - #45)
    int idx;                 // its place in gens[] (base address, --hle)
    int files;               // chunk files written so far (complete)
    unsigned long long ci, n;  // functions written / all
} Gen;
// One module's generator run (gamebuild_run: every module at once, and a retry alone)
static PlatProc gen_spawn(const Tools *tl, Gen *g, const char *base, const char *game_dir, const char *main_input) {
    char nso[1100];
    snprintf(nso, sizeof nso, "%s" SEP "exefs" SEP "%s", game_dir, g->name);
    if (!strcmp(g->name, "main")) snprintf(nso, sizeof nso, "%s", main_input);  // (with the code cheats, above)
    Args a = {0};
    add(&a, tl->gen);
    if (tl->gen_script[0]) add(&a, tl->gen_script);
    add(&a, g->name);
    add(&a, nso);
    add(&a, base);
    add(&a, g->out);
    if (g->idx == 1) { add(&a, "--hle"); add(&a, tl->hle); }
    PlatProc p = spawn(a.v, g->log);
    args_free(&a);
    return p;
}

// ------------------------------------------------------------------ the live build log (the launcher's "Show log")
// The last lines of what the build is doing - the generator's progress, each file compiled and how long it took, the
// outcome - kept here for the start screen to show while it runs (gamebuild_log_text). Also written to the log file.
#define BLOG_LINES 400
static char g_blog[BLOG_LINES][200];
static int g_blog_n, g_blog_head;  // (lines kept, the oldest one's slot)
static uint64_t g_blog_t0;
static _Atomic int g_build_eta_s = -1;
static pthread_mutex_t g_blog_lock = PTHREAD_MUTEX_INITIALIZER;
int gamebuild_eta_seconds(void) { return g_build_eta_s; }
static void blog_reset(void) {
    pthread_mutex_lock(&g_blog_lock);
    g_blog_n = g_blog_head = 0;
    g_blog_t0 = plat_now_ns();
    pthread_mutex_unlock(&g_blog_lock);
}
static void blog_add(const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    size_t ll = strlen(line);
    while (ll && (line[ll - 1] == 10 || line[ll - 1] == 13)) line[--ll] = 0;  // (a trailing newline: one line each)
    pthread_mutex_lock(&g_blog_lock);
    double s = g_blog_t0 ? (double)(plat_now_ns() - g_blog_t0) / 1e9 : 0;
    int slot = (g_blog_head + g_blog_n) % BLOG_LINES;
    if (g_blog_n == BLOG_LINES) g_blog_head = (g_blog_head + 1) % BLOG_LINES; else g_blog_n++;
    snprintf(g_blog[slot], sizeof g_blog[slot], "%02d:%02d  %s", (int)s / 60, (int)s % 60, line);
    pthread_mutex_unlock(&g_blog_lock);
}
// (to the log file and the live log)
#define NOTE(...) do { LOG("[gamebuild] " __VA_ARGS__); blog_add(__VA_ARGS__); } while (0)

size_t gamebuild_log_text(char *out, size_t cap) {
    size_t n = 0;
    if (!cap) return 0;
    out[0] = 0;
    pthread_mutex_lock(&g_blog_lock);
    for (int i = 0; i < g_blog_n && n + 1 < cap; i++) {
        int w = snprintf(out + n, cap - n, "%s\n", g_blog[(g_blog_head + i) % BLOG_LINES]);
        if (w < 0) break;
        n += (size_t)w < cap - n ? (size_t)w : cap - n - 1;
    }
    pthread_mutex_unlock(&g_blog_lock);
    return n;
}

static void read_gen_log(Gen *g) {
    FILE *f = fopen(g->log, "rb");
    if (!f) return;
    static char buf[1 << 16];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0;
    fseek(f, from, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *last = NULL;
    for (const char *p = strstr(buf, ": progress "); p; p = strstr(p + 1, ": progress ")) last = p;
    unsigned long long ci, all;
    int files;
    if (last && sscanf(last, ": progress %llu/%llu files %d", &ci, &all, &files) == 3) {
        g->ci = ci, g->n = all;
        if (files > g->files) g->files = files;
    }
}

static void log_tail(const char *path, char *out, size_t n) {  // the last line of a log (an error message)
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[4096];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
    char *nl = strrchr(buf, '\n');
    snprintf(out, n, "%s", nl ? nl + 1 : buf);
}

// the end of a failed step's log into PokeLA-Victor.log: a frozen generator's last line is only PyInstaller's "unhandled
// exception" - the Python traceback above it is what tells (players send PokeLA-Victor.log, not .gamebuild/gen_*.log)
static void log_dump_tail(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[3072];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    char *p = size > (long)sizeof buf - 1 ? strchr(buf, '\n') : NULL;  // (from a whole line)
    p = p ? p + 1 : buf;
    for (char *line = strtok(p, "\r\n"); line; line = strtok(NULL, "\r\n")) LOG("[gamebuild]   | %s\n", line);
}

// A helper that failed (plat_proc_wait's r != 0): its log's last line for our log, and how it ended when that says
// nothing or a signal ended it (the system killing it for memory writes nothing). A signal also gives the player why.
static bool g_killed;
static void helper_failed(const char *what, int r, const char *log, char *why, size_t why_size) {
    char last[300], how[120] = "";
    log_tail(log, last, sizeof last);
#ifndef _WIN32
    if (r > PLAT_PROC_SIGNALED) {
        int sig = r - PLAT_PROC_SIGNALED;
        if (sig == SIGKILL) {
            snprintf(how, sizeof how, "killed by signal %d (SIGKILL: likely out of memory)", sig);
            snprintf(why, why_size, "A build helper was killed by the system, likely out of memory.");
        } else {
            snprintf(how, sizeof how, "killed by signal %d (%s)", sig, strsignal(sig));
            snprintf(why, why_size, "A build helper crashed (signal %d).", sig);
        }
        g_killed = true;
    } else
#endif
    if (!last[0]) {
        snprintf(how, sizeof how, "exit status %d", r);
#ifdef _WIN32
        {   // the whole code (plat_proc_wait caps it at 255): a crash's NTSTATUS says what killed it
            unsigned long code = plat_proc_last_exit_code();
            const char *meaning = code == 0xC0000005ul ? "access violation"
                                : code == 0xC0000017ul || code == 0xC000012Dul ? "out of memory (commit limit: page file)"
                                : code == 0xC0000135ul ? "a DLL it needs is missing"
                                : code == 0xC0000142ul ? "it couldn't start (DLL initialisation failed)"
                                : code == 0xC0000409ul ? "stack buffer overrun / fail-fast"
                                : code == 0xC00000FDul ? "stack overflow"
                                : code == 0xC0000022ul ? "access denied"
                                : code == 0xC000013Aul ? "ended by Ctrl+C / closing"
                                : code == 255 ? "ended with 255 (killed, or an error before it could write)" : "";
            snprintf(how, sizeof how, "exit code 0x%08lX%s%s", code, meaning[0] ? ": " : "", meaning);
        }
        // The generator (a PyInstaller program) ending at once with nothing written: it never got to run - most
        // often an antivirus blocking lasgen\lasgen.exe or its _internal files (issue #45: 3 s, exit 255, empty log).
        // Said to the player (gamebuild_killed: the start screen shows why).
        if (!strncmp(what, "generator", 9) && (r == 255 || r == -1)) {
            snprintf(why, why_size, "The game code generator (lasgen\\lasgen.exe) stopped as soon as it started, which is "
                     "usually an antivirus blocking it. Allow the PokeLA-Victor folder in your antivirus (or restore "
                     "lasgen from its quarantine) and try again.");
            g_killed = true;
        }
#endif
    }
    NOTE("%s failed: %s%s%s\n", what, how, how[0] && last[0] ? ": " : "", last);
}

bool gamebuild_killed(void) { return g_killed; }

// ------------------------------------------------------------------ compiling
typedef struct {
    char src[1100], obj[1100], tmp[1100], log[1100], stem[64], source_hash[65];
    unsigned long long bytes;
    uint64_t started;  // (plat_now_ns at its compile's start: the live log's time per file)
    int kind;          // -1: unchecked, 0: normal, 1: cold giant (-O0), 2: hot giant (-O1)
    bool dispatched;   // true once reused from cache or started compiling
    bool is_entry;     // true for gamelib_entry (always compiled)
    bool is_hot_var;   // cached from unit_variant (first function in HOT_GIANTS)
    bool var_checked;
} Unit;

typedef struct {
    Unit *u;
    int n, cap;
} Units;

static void add_unit(Units *us, const char *src, const char *work, const char *stem) {
    if (us->n == us->cap) {
        us->cap = us->cap ? us->cap * 2 : 64;
        us->u = (Unit *)realloc(us->u, sizeof *us->u * us->cap);
    }
    Unit *u = &us->u[us->n++];
    memset(u, 0, sizeof *u);
    u->kind = -1;
    snprintf(u->src, sizeof u->src, "%s", src);
    snprintf(u->obj, sizeof u->obj, "%s" SEP "%s.o", work, stem);
    snprintf(u->tmp, sizeof u->tmp, "%s" SEP "%s.o.tmp", work, stem);
    snprintf(u->stem, sizeof u->stem, "%s", stem);
    snprintf(u->log, sizeof u->log, "%s" SEP "%s.log", work, stem);
    struct stat st;
    u->bytes = stat(src, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

// Giant functions. The generator gives a function of thousands of instructions a file of its own, and clang -O1
// takes minutes on some of them (its optimizations grow faster than the function: Pokémon Z-A's slowest, f_7000cc0310,
// 10 minutes alone - 0.7 s at -O0). 166 such files were half the compile time and held the end of the build (the
// bar standing at ~96%). Those are compiled at -O0: they run once in a while (setup, loading tables), and the game
// doesn't notice. The few that do run every frame are listed (HOT_GIANTS, found with the sampling profiler over a
// recorded play: ~3x slower at -O0) and stay at -O1. LARECOMP_GAMEBUILD_GIANT=<instructions> (0: none) for tests.
#define GIANT_INSNS 1000
static const char *const HOT_GIANTS[] = {
    // Pokémon Z-A 2.0.0 (a recorded 7-minute play: city, Pokémon Center, menus); other builds: all at -O0, slower
    "f_70000064b0", "f_700001ee3c", "f_7000028b70", "f_7000035f20", "f_7000048720", "f_700009f010",
    "f_700012ee50", "f_70002182f0", "f_700021bb80", "f_7000435b10", "f_7000b11660", "f_7000da8320",
    "f_7000e74fb0", "f_7000f15740", "f_7001810840", "f_7001835870", "f_7001b51e18",
    // Pokémon Legends: Arceus 1.1.1 (issue #10): stack samples of the game thread over a Jubilife / field play, the
    // giants among the hottest leaves. f_7002fd9e98 alone was 5.9% of the game's samples, these together ~15%, all at
    // -O0 (~40% of their instructions stack spills). At -O1 on a Xeon E5-2650 v4 (2.2 GHz) they compile in 5-124 s
    // each; the remaining hot giants (f_70024ee204, f_7002fb006c, f_7002f64c70: 0.1% each, up to 250 s) stay at -O0.
    "f_7002fd9e98", "f_7002e6776c", "f_7002f1fa10", "f_700007f0d0", "f_70000abf20", "f_7002ecf6c4",
    "f_7002cdfb14", "f_7002f683d8", "f_7002fad530", "f_70000766f0",
};

// 0: an ordinary file, 1: a giant compiled at -O0, 2: a hot giant (HOT_GIANTS) kept at -O1
static int giant_kind(const char *src) {
    static long limit = -2;
    if (limit == -2) limit = getenv("LARECOMP_GAMEBUILD_GIANT") ? atol(getenv("LARECOMP_GAMEBUILD_GIANT")) : GIANT_INSNS;
    if (limit <= 0) return 0;
    FILE *f = fopen(src, "rb");
    if (!f) return 0;
    char line[512], name[64] = "";
    long labels = 0;
    int defs = 0;
    while (fgets(line, sizeof line, f)) {  // (the generator's own layout: "void f_<addr>(Cpu *c) {", "L_<addr>:;")
        if (line[0] == 'L' && line[1] == '_') labels++;
        else if (!strncmp(line, "void f_", 7) && strstr(line, "(Cpu *c) {")) {
            if (++defs > 1) break;
            sscanf(line + 5, "%63[^(]", name);
        }
    }
    fclose(f);
    for (size_t i = 0; defs == 1 && i < sizeof HOT_GIANTS / sizeof HOT_GIANTS[0]; i++)
        if (!strcmp(name, HOT_GIANTS[i])) return 2;  // (also just under the limit: it can move with the code cheats)
    return defs == 1 && labels > limit ? 1 : 0;
}
// The cache receipt's variant for a unit (build_cache_object): a hot giant's object compiled at -O0 by an older build
// (before it was listed) doesn't validate and is compiled again at -O1.
// Only the file's first function is looked at (a giant has its file to itself), so the cached files of a build aren't
// all read through again.
static const char *unit_variant(const char *src) {
    FILE *f = fopen(src, "rb");
    if (!f) return "";
    char line[512], name[64] = "";
    for (int n = 0; n < 4000 && fgets(line, sizeof line, f); n++)  // (past its callees' prototypes)
        if (!strncmp(line, "void f_", 7) && strstr(line, "(Cpu *c) {")) { sscanf(line + 5, "%63[^(]", name); break; }
    fclose(f);
    for (size_t i = 0; name[0] && i < sizeof HOT_GIANTS / sizeof HOT_GIANTS[0]; i++)
        if (!strcmp(name, HOT_GIANTS[i])) return "+hot";
    return "";
}

// The flags the game code was built with (GAMELIB_CFLAGS, part of its id). zig cc reads -march=<cpu> with its own CPU
// names (x86_64_v3) and takes "-<feature>" off the end, so x86-64-v3 would be CPU "x86": the same CPU as -mcpu there.
// A CPU without AVX2 / FMA / BMI2 (gamelib_old_cpu) gets x86-64-v2: the same results (tools/test_simd.py), the fused
// multiply-adds done by the C library - slower.
static void add_cflags(Args *a, const Tools *t, bool giant) {
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", GAMELIB_CFLAGS);
    for (char *f = strtok(buf, " "); f; f = strtok(NULL, " ")) {
        if (!strcmp(f, "-march=x86-64-v3") && gamelib_old_cpu()) f = (char *)"-march=x86-64-v2";
        if (giant && f[0] == '-' && f[1] == 'O') f = (char *)"-O0";
        if (t->zig && !strncmp(f, "-march=", 7)) {
            char cpu[128];
            snprintf(cpu, sizeof cpu, "-mcpu=%s", f + 7);
            for (char *c = cpu + 6; *c; c++) if (*c == '-') *c = '_';
            add(a, cpu);
        } else {
            add(a, f);
        }
    }
}

static char g_full_id[GAMELIB_FULL_ID_SIZE];  // this build's library id (gamelib_full_id): GAMELIB_ID-<build ID>

static PlatProc start_compile(const Tools *t, Unit *u) {
    Args a = {0};
    compiler(&a, t);
    if (u->kind < 0) u->kind = giant_kind(u->src);
    bool giant = u->kind == 1;
    add_cflags(&a, t, giant);
    // no debug info (zig cc adds it by default: a fifth of the compile time, and nothing reads it); -O0 in zig cc
    // also turns on its undefined-behaviour checks, whose runtime the game library doesn't link
    add(&a, "-g0");
    if (giant) { add(&a, "-fno-sanitize=all"); add(&a, "-fno-stack-protector"); }
    char inc[1200];
    snprintf(inc, sizeof inc, "-I%s", t->inc);
    add(&a, inc);
    char id[GAMELIB_FULL_ID_SIZE + 32];
    snprintf(id, sizeof id, "-DGAMELIB_ID=\"%s\"", g_full_id);
    add(&a, id);
    add(&a, "-c");
    add(&a, u->src);
    add(&a, "-o");
    add(&a, u->tmp);
    PlatProc p = spawn(a.v, u->log);
    args_free(&a);
    return p;
}

// ------------------------------------------------------------------ the build
bool gamebuild_run(const char *game_dir, const GameBuildOpts *o, char *why, size_t why_size) {
    uint64_t t0 = plat_now_ns();
    g_build_eta_s = -1;
    blog_reset();
    blog_add("Build started");
    static bool registered;
    if (!registered) registered = true, atexit(end_all);
    g_killed = false;
    extern bool gamelib_want_id(const char *game_dir, char *out, size_t size);  // (runtime/gamelib.c: with the code cheats)
    if (!gamelib_want_id(game_dir, g_full_id, sizeof g_full_id)) {
        snprintf(why, why_size, "the game files' exefs/main is missing or unreadable");
        return false;
    }
    Tools t;
    if (!find_tools(&t)) {
        snprintf(why, why_size, "the game code builder is missing from this copy of PokeLA-Victor");
        return false;
    }
    char work[1100], tmp[1100];
    snprintf(work, sizeof work, "%s" SEP ".gamebuild", game_dir);
    snprintf(tmp, sizeof tmp, "%s" SEP "%s.tmp", work, GAMELIB_NAME);
    char input_paths[8][1100], spec[4096];
    snprintf(input_paths[0], sizeof input_paths[0], "%s" SEP "exefs" SEP "main", game_dir);
    {   // the code cheats (runtime/pla_cheats.c) built in: the generator lifts a copy of exefs/main with their writes
        extern bool pla_cheats_code_active(void);
        extern bool pla_cheats_patch_nso(const char *src, const char *dst);
        // (next to .gamebuild, not in it: build_cache_open empties .gamebuild on a first build and whenever the inputs'
        // identity changes - which turning a code cheat on does - so the patched copy written there was deleted
        // before the build read it: "cannot make canonical path ... main_cheats", the game never built, issue #36).
        // Named "main" in a folder of its own: the generator reads the game's build ID from the file "main" next to the
        // module it lifts (tools/gen.py) - a ".main_cheats" next to nothing called main failed with "No such file
        // ... extracted\main". The copy keeps the original header, build ID included.
        char dir[1100], patched[1100];
        snprintf(dir, sizeof dir, "%s" SEP ".cheats", game_dir);
        snprintf(patched, sizeof patched, "%s" SEP "main", dir);
        if (pla_cheats_code_active()) mkdir(dir, 0755);
        if (pla_cheats_code_active() && pla_cheats_patch_nso(input_paths[0], patched))
            snprintf(input_paths[0], sizeof input_paths[0], "%s", patched);
    }
    snprintf(input_paths[1], sizeof input_paths[1], "%s" SEP "exefs" SEP "sdk", game_dir);
    // subsdkN: only some games have them (Pokémon Legends Arceus: subsdk0, subsdk1), numbered from 0 without gaps as the
    // loader reads them (runtime/loader.c), each generated at its load address (SUBSDK_BASE + N * SUBSDK_STEP)
    int nsub = 0;
    for (; nsub < 2; nsub++) {
        snprintf(input_paths[6 + nsub], sizeof input_paths[6 + nsub], "%s" SEP "exefs" SEP "subsdk%d", game_dir, nsub);
        if (!file_exists(input_paths[6 + nsub])) break;
    }
    const char *headers[] = {"cpu.h", "simd.h", "simd_fp.h", "gamelib.h"};
    for (int i = 0; i < 4; ++i) snprintf(input_paths[i+2], sizeof input_paths[i+2], "%s" SEP "%s", t.inc, headers[i]);
    // Generator changes should rebuild only chunks whose C changed, as in the existing incremental builder.
    // Compiler/header/flag changes invalidate every object; entry always rebuilds because it embeds the library id.
    const char *inputs[] = {input_paths[2], input_paths[3], input_paths[4], input_paths[5], t.cc};
    // The compiler's contents identify it, so relocating the app does not discard reusable objects.
    snprintf(spec, sizeof spec, "LASBUILD3\n%s\n%s\n%s\nzig=%d pointer=%d%s%s\n", GAMELIB_BASE_ID,
             GAMELIB_CFLAGS, GAMELIB_SHARED, t.zig, (int)sizeof(void *),  // (+ the Linux zig target: objects from
             t.zig && ZIG_TARGET[0] ? " target=" : "", t.zig ? ZIG_TARGET : "");  // before it are rebuilt once)
    if (o->progress) o->progress(0, "Checking completed build files...");
    bool resuming = build_cache_resumable(game_dir);  // (a cancelled or interrupted build; read before open marks this one)
    BuildCache *cache = build_cache_open(game_dir, spec, inputs, 5, why, why_size);
    if (!cache) return false;
    // an update keeps the last good build's objects (open drops them when compiler, headers or flags changed)
    bool update = false;
    if (!resuming) {
        char rp[1200];
        struct stat st;
        snprintf(rp, sizeof rp, "%s" SEP "gamelib_entry.receipt", work);
        update = stat(rp, &st) == 0;
    }
    const char *gen_inputs[7] = {input_paths[0], input_paths[1], t.gen, t.hle};
    int ngen = 4;
    if (t.gen_script[0]) gen_inputs[ngen++] = t.gen_script;
    for (int i = 0; i < nsub; i++) gen_inputs[ngen++] = input_paths[6 + i];
    if (!build_cache_prepare_generation(cache, GAMELIB_ID, gen_inputs, ngen, why, why_size)) {
        build_cache_failed(cache);
        build_cache_close(cache);
        return false;
    }
    if (t.zig) {  // keep its caches with this installation; the explicit Clear action removes them too
        // (an absolute path, made here: zig under Wine / Proton couldn't open the relative one - "unable to open
        // global cache directory: Unexpected" on the Steam Deck, issue #79)
        char zc[1200], rel[1200];
        snprintf(rel, sizeof rel, "%s" SEP "zig-cache", work);
        mkdir(rel, 0755);
#ifdef _WIN32
        if (!_fullpath(zc, rel, sizeof zc)) strlcpy(zc, rel, sizeof zc);
#else
        if (!realpath(rel, zc)) strlcpy(zc, rel, sizeof zc);
#endif
#ifdef _WIN32
        _putenv_s("ZIG_GLOBAL_CACHE_DIR", zc);
        _putenv_s("ZIG_LOCAL_CACHE_DIR", zc);
#else
        setenv("ZIG_GLOBAL_CACHE_DIR", zc, 1);
        setenv("ZIG_LOCAL_CACHE_DIR", zc, 1);
#endif
    }
    NOTE("generator %s%s%s, compiler %s%s, %d jobs\n", t.gen, t.gen_script[0] ? " " : "", t.gen_script,
        t.cc, t.zig ? " cc" : "", o->jobs);
    if (gamelib_old_cpu()) NOTE("CPU without AVX2 / FMA / BMI2: built for x86-64-v2\n");

    // 1. the generator, every module at once; their finished files are compiled while it goes on
    Gen gens[4] = {{.name = "main"}, {.name = "sdk"}, {.name = "subsdk0"}, {.name = "subsdk1"}};
    static const char *const base[4] = {"0x7000000000", "0x7008000000", "0x700a000000", "0x700b000000"};
    _Static_assert(SUBSDK_BASE == 0x700a000000ull && SUBSDK_STEP == 0x1000000ull, "base[] follows the loader");
    const int nmods = 2 + nsub;
    bool ok = true;
    for (int i = 0; i < nmods && ok; i++) {
        Gen *g = &gens[i];
        g->exit = -1;
        snprintf(g->log, sizeof g->log, "%s" SEP "gen_%s.log", work, g->name);
        snprintf(g->out, sizeof g->out, "%s" SEP "%s", work, g->name);
        if (build_cache_generation(cache, g->name, &g->files)) {
            g->exit = 0;
            NOTE("reused generated %s: %d chunks\n", g->name, g->files);
            continue;
        }
        g->idx = i;
        g->p = gen_spawn(&t, g, base[i], game_dir, input_paths[0]);
        if (!g->p) { snprintf(why, why_size, "the game code builder didn't start"); ok = false; }
    }

    Units units = {0};
    int queued[4] = {0};  // chunk files of each module put in units so far
    bool tables[4] = {false};
    int next = 0, jobs = o->jobs < 1 ? 1 : o->jobs > 64 ? 64 : o->jobs;
    struct { PlatProc p; int unit; } run[64];
    int nrun = 0, hot_running = 0, dispatched = 0;
    int reused = 0, compiled = 0;
    unsigned long long done_bytes = 0, reused_bytes = 0, comp_bytes = 0;
    uint64_t comp_t0 = 0, eta_last_t = 0;
    unsigned long long eta_last_b = 0;
    double bps_ema = 0;
    double shown = 0;
    {
        add_unit(&units, t.entry, work, "gamelib_entry");
        units.u[0].is_entry = true;
    }
    while (ok) {
        if (o->cancelled && o->cancelled()) {
            snprintf(why, why_size, "Compilation cancelled. Completed files are kept for Resume."); ok = false; break;
        }
        // generator progress, newly finished files
        bool gens_done = true;
        double gen_frac = 0;
        unsigned long long written = 0;
        for (int i = 0; i < nmods; i++) {
            Gen *g = &gens[i];
            if (g->retry_wait) {  // (the retry below: once the other modules' generators are done, alone)
                bool others = false;
                for (int k = 0; k < nmods; k++) others |= k != i && gens[k].exit < 0 && !gens[k].retry_wait;
                if (!others) {
                    g->retry_wait = false;
                    NOTE("generator (%s): running it again, alone\n", g->name);
                    g->p = gen_spawn(&t, g, base[i], game_dir, input_paths[0]);
                    if (!g->p) { snprintf(why, why_size, "the game code builder didn't start"); ok = false; g->exit = 255; }
                }
            } else if (g->exit < 0) {
                read_gen_log(g);
                int r = finished(g->p);
                if (r >= 0) {
                    g->exit = r;
                    read_gen_log(g);
                    struct stat ls;
                    // Windows: ended at once with nothing written (#45: exit 255, an empty log - an antivirus scan of a
                    // new program, or four generators at once on a PC short of memory): once more, alone, before
                    // failing the build. The first run's ending is logged.
                    bool silent = r != 0 && !g->files && (stat(g->log, &ls) != 0 || ls.st_size == 0);
#ifndef _WIN32
                    silent = false;
#endif
                    if (silent && !g->retried) {
                        char what[64], w2[512] = "";
                        snprintf(what, sizeof what, "generator (%s)", g->name);
                        bool killed = g_killed;  // (not the build's end yet: the retry decides)
                        helper_failed(what, r, g->log, w2, sizeof w2);
                        g_killed = killed;
                        g->retried = g->retry_wait = true;
                        g->exit = -1;
                        g->p = 0;
                        gens_done = false;
                        continue;
                    }
                    if (r != 0) {
                        char what[64];
                        snprintf(what, sizeof what, "generator (%s)", g->name);
                        snprintf(why, why_size, "the game code couldn't be prepared");
                        helper_failed(what, r, g->log, why, why_size);
                        log_dump_tail(g->log);
                        ok = false;
                    } else if (!build_cache_save_generation(cache, g->name, g->files, why, why_size)) {
                        ok = false;
                    }
                }
            }
            if (g->exit != 0) gens_done = false;
            for (; queued[i] < g->files; queued[i]++) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_%03d", g->name, queued[i]);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
            }
            if (g->exit == 0 && !tables[i]) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_table", g->name);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
                tables[i] = true;
            }
            {   // (the live log: each module's generator every 10%)
                static int last_dec[4] = {-1, -1, -1, -1};
                if (!queued[i] && !g->ci) last_dec[i] = -1;
                int dec = g->exit == 0 ? 10 : g->n ? (int)(10 * g->ci / g->n) : -1;
                if (dec > last_dec[i]) {
                    last_dec[i] = dec;
                    if (dec >= 0) blog_add("generator %s: %d%% (%d files of C so far)", g->name, dec * 10, g->files);
                }
            }
            // (main half the generator's share, the rest split among the others: main is most of its time)
            double w = i == 0 ? 0.5 : 0.5 / (nmods - 1);
            gen_frac += g->exit == 0 ? w : g->n ? w * (double)g->ci / (double)g->n : 0;
        }
        if (!ok) break;
        for (int k = 0; k < units.n; k++) written += units.u[k].bytes;

        // Check newly queued units against cache once, and pick the largest waiting units first (LPT) so slow
        // giants run early alongside smaller files instead of stalling alone at the end. Cap concurrent hot giants
        // (-O1) at 2 to keep peak RAM safe on 12-16 GB machines running 10+ parallel jobs.
        while (nrun < jobs && dispatched < units.n) {
            int pick = -1, pick_fallback = -1;
            for (int k = 0; k < units.n; k++) {
                Unit *u = &units.u[k];
                if (u->dispatched) continue;
                if (!u->var_checked) {
                    u->is_hot_var = unit_variant(u->src)[0] != 0;
                    u->var_checked = true;
                    int cached = build_cache_object(cache, u->stem, u->src, u->is_hot_var ? "+hot" : "", u->source_hash);
                    if (cached < 0) { snprintf(why, why_size, "A generated source file is missing or unreadable."); ok = false; break; }
                    if (cached && !u->is_entry) {
                        u->dispatched = true;
                        dispatched++;
                        done_bytes += u->bytes;
                        reused_bytes += u->bytes;
                        ++reused;
                        continue;
                    }
                }
                if (u->is_hot_var && hot_running >= 2) {
                    if (pick_fallback < 0 || u->bytes > units.u[pick_fallback].bytes) pick_fallback = k;
                    continue;
                }
                if (pick < 0) pick = k;
                else {
                    bool u_prio = u->is_hot_var || u->is_entry;
                    bool p_prio = units.u[pick].is_hot_var || units.u[pick].is_entry;
                    if ((u_prio && !p_prio) || (u_prio == p_prio && u->bytes > units.u[pick].bytes)) pick = k;
                }
            }
            if (!ok) break;
            if (pick < 0) pick = (nrun == 0 ? pick_fallback : -1);
            if (pick < 0) break;
            Unit *u = &units.u[pick];
            if (u->kind < 0) u->kind = giant_kind(u->src);
            PlatProc p = start_compile(&t, u);
            if (!p) { snprintf(why, why_size, "the compiler didn't start"); ok = false; break; }
            u->started = plat_now_ns();
            if (!comp_t0) comp_t0 = u->started;
            u->dispatched = true;
            dispatched++;
            if (u->kind == 2) hot_running++;
            blog_add("compiling %s (%llu KB)%s", u->stem, u->bytes / 1024, u->kind == 1 ? " - big function, -O0" : u->kind == 2 ? " - big hot function, optimised" : "");
            run[nrun].p = p, run[nrun].unit = pick;
            nrun++;
        }
        (void)next;
        for (int k = 0; k < nrun; k++) {
            int r = finished(run[k].p);
            if (r < 0) continue;
            Unit *u = &units.u[run[k].unit];
            if (u->kind == 2 && hot_running > 0) hot_running--;
            if (r != 0 && g_quitting) { ok = false; break; }  // (quitting mid-build ended the compilers: not a failure)
            if (r != 0) {
                char what[1200];
                snprintf(what, sizeof what, "compiling %s", u->src);
                snprintf(why, why_size, "the game code didn't compile");
                helper_failed(what, r, u->log, why, why_size);
                ok = false;
            } else if (!build_cache_save_object(cache, u->stem, u->src, u->is_hot_var ? "+hot" : "", u->source_hash, why, why_size)) {
                ok = false;
            } else {
                ++compiled;
                comp_bytes += u->bytes;
                double el = (double)(plat_now_ns() - u->started) / 1e9;
                if (el >= 20) blog_add("  %s done in %.0f s", u->stem, el);  // (the slow ones: the rest would flood it)
            }
            done_bytes += u->bytes;
            run[k--] = run[--nrun];
        }
        if (!ok) break;
        if (gens_done && dispatched == units.n && nrun == 0) break;

        // progress: the generator's share (its functions written), the compiler's (bytes of C compiled, of an
        // estimate of all of it while the generator still writes)
        double est_total = gens_done ? (double)written : gen_frac > 0.02 ? (double)written / gen_frac : 0;
        double comp_frac = est_total > 0 ? (double)done_bytes / est_total : 0;
        if (comp_frac > 1) comp_frac = 1;
        // ETA from actual compiled bytes (excluding reused cache hits and extraction time), blending overall
        // compile throughput with a recent window so slow files push the estimate up accurately.
        if (comp_t0 && compiled >= 6) {
            uint64_t now_ns = plat_now_ns();
            double comp_s = (double)(now_ns - comp_t0) / 1e9;
            double rem_b = est_total > (double)done_bytes ? est_total - (double)done_bytes : 0;
            if (comp_s >= 25.0 && comp_bytes > 0 && est_total > (double)reused_bytes) {
                double avg_bps = (double)comp_bytes / comp_s;
                if (!eta_last_t) { eta_last_t = now_ns; eta_last_b = comp_bytes; bps_ema = avg_bps; }
                else if (now_ns - eta_last_t >= 15000000000ull) {
                    double dt_w = (double)(now_ns - eta_last_t) / 1e9;
                    double win_bps = (double)(comp_bytes - eta_last_b) / dt_w;
                    if (win_bps > 0) bps_ema = bps_ema > 0 ? 0.65 * bps_ema + 0.35 * win_bps : win_bps;
                    eta_last_t = now_ns;
                    eta_last_b = comp_bytes;
                }
                double eff_bps = bps_ema > 0 ? 0.5 * avg_bps + 0.5 * bps_ema : avg_bps;
                if (eff_bps > 1.0) {
                    double eta = rem_b / eff_bps + (gens_done ? 0.0 : 20.0 * (1.0 - gen_frac)) + 15.0;  // (+ link margin)
                    if (eta < 0) eta = 0;
                    g_build_eta_s = (int)eta;
                }
            }
        }
        // (an update that keeps the last build's pieces compiles little: generating the C is most of its time)
        double f = update ? 0.85 * gen_frac + 0.1 * comp_frac : 0.2 * gen_frac + 0.75 * comp_frac;
        double secs = (double)(plat_now_ns() - t0) / 1e9;
        if (gen_frac == 0) f = 0.05 * (secs / (secs + 20));  // (the generator's first pass: no count yet)
        if (f > shown) shown = f;
        if (o->progress) o->progress(shown, gen_frac < 1 && !gens_done ? "Reading the game code..." : resuming ? "Resuming compilation..." : "Recompiling...");
        sleep_ms(50);
    }
    for (int k = 0; k < nrun; k++) stop(run[k].p);  // (a failure: the rest is of no use - the failure shows at once)
    for (int i = 0; i < nmods; i++)
        if (gens[i].p && gens[i].exit < 0) stop(gens[i].p);

    // 2. link
    if (ok) {
        if (o->progress) o->progress(shown > 0.95 ? shown : 0.95, "Finishing...");
        char rsp[1100], log[1100];
        snprintf(rsp, sizeof rsp, "%s" SEP "link.rsp", work);
        snprintf(log, sizeof log, "%s" SEP "link.log", work);
        FILE *f = fopen(rsp, "wb");
        if (f) {
            for (int k = 0; k < units.n; k++) {  // (forward slashes: the response file's backslashes are escapes)
                fputc('"', f);
                for (const char *c = units.u[k].obj; *c; c++) fputc(*c == '\\' ? '/' : *c, f);
                fputs("\"\n", f);
            }
            fclose(f);
        }
        Args a = {0};
        char at[1200];
        snprintf(at, sizeof at, "@%s", rsp);
#ifdef _WIN32
        if (t.zig_rt[0]) {  // the linker itself, with the runtime built ahead of time (its flags and libraries: link.rsp)
            char opt[1200];
            add(&a, t.cc);
            add(&a, "lld-link");
            snprintf(opt, sizeof opt, "@%s" SEP "link.rsp", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-LIBPATH:%s", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-OUT:%s", tmp);
            add(&a, opt);
            add(&a, at);
            add(&a, t.implib);
        } else
#endif
        {
            compiler(&a, &t);
            add_split(&a, GAMELIB_SHARED);
            add(&a, "-o");
            add(&a, tmp);
            add(&a, at);
#ifdef _WIN32
            add(&a, t.implib);
#endif
        }
        PlatProc p = f ? spawn(a.v, log) : 0;
        args_free(&a);
        int r = p ? -1 : 255;
        while (p && (r = finished(p)) < 0) {
            if (o->cancelled && o->cancelled()) { stop(p); r = 130; break; }
            sleep_ms(50);
        }
        if (r == 130) {
            NOTE("linking cancelled\n");
            snprintf(why, why_size, "Compilation cancelled. Completed files are kept for Resume.");
            ok = false;
        } else if (!p) {
            NOTE("linking failed: the linker didn't start\n");
            snprintf(why, why_size, "the game code didn't link");
            ok = false;
        } else if (r != 0) {
            snprintf(why, why_size, "the game code didn't link");
            helper_failed("linking", r, log, why, why_size);
            ok = false;
        }
    }
    if (ok) ok = build_cache_publish(cache, GAMELIB_NAME, g_full_id, why, why_size);
    bool cancelled = !ok && o->cancelled && o->cancelled();
    if (!ok && !cancelled) build_cache_failed(cache);
    free(units.u);
    build_cache_close(cache);
    g_build_eta_s = -1;
    NOTE("reused %d objects, compiled %d objects\n", reused, compiled);
    NOTE("%s in %.0fs\n", ok ? "done" : cancelled ? "cancelled" : "failed", (double)(plat_now_ns() - t0) / 1e9);
    if (ok && o->progress) o->progress(1, "Finishing...");
    return ok;
}
