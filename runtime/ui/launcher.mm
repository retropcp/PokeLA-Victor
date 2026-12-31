#include "../project.h"
// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher): PLAY (with
// ‹ Vanilla / seed › picker), SETTINGS, QUIT, game-files status at the lower left. Nothing of the game ships with
// LAS Recomp: on first launch the user picks the folder with their own game files (v1.0.0), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The background is a frame of the game's own title movie (from the user's files) once extracted.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Title screen" comes back here without leaving the process (runtime/main.c reboots the game).
#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "peer_ping.h"
#ifdef IMGUI_ENABLE_FREETYPE
#include "misc/freetype/imgui_freetype.h"
#endif
#include "../../third_party/monocypher/monocypher.h"
#include "victor.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "pad_nav.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"

extern "C" {
#include "platform.h"
#include "paths.h"
#include "gamebuild.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "settings.h"
#include "input_bind.h"
#include "xbox_attack_layout.h"
#include "net_lobby.h"
#include "net_voice.h"
extern "C" bool menu_ptt_capture_key(int scancode);
extern "C" bool menu_ptt_capturing(void);
bool controls_ui_took_back(void);  // ui/controls_ui.mm: B went back a step on Configure inputs
void input_mouse_release(SDL_Window *w);   // runtime/hle/input.c
void ui_window_init(void);
SDL_Window *ui_window(void);
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
extern "C" const char *vk_driver_advice(void);  // (runtime/nvn/vulkan/device.c: an old graphics driver)
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
#endif
}
#ifdef __APPLE__
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else fprintf(stderr, "[launcher] can't write %s\n", path);
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

static const uint8_t BUILD_ID[8] = {0xae, 0x16, 0xf7, 0x1e, 0x00, 0x2a, 0xf8, 0xcb};  // Link's Awakening v1.0.0 main
// Pokémon Legends Z-A's main builds (tools/patches.py ZA_BUILDS): set up from the player's .xci / .nsp and keys by the
// bundled tools/zaimport (no extracted folder), no romfs/ copy - the game reads romfs.bin (+ aoc/ for the DLC)
static const struct { uint8_t id[8]; const char *version; } ZA_BUILDS[] = {
    {{0x72, 0x22, 0xe1, 0x3e, 0xcf, 0x6a, 0xdb, 0x32}, "1.0.0"},
    {{0x8a, 0x1c, 0x86, 0xc4, 0x37, 0x39, 0x4b, 0x69}, "2.0.0"},
    {{0xb1, 0xf1, 0x2f, 0xd9, 0x19, 0xea, 0xe8, 0x6a}, "2.0.2"},
    // Pokémon Legends Arceus (tools/pla_patches.py PLA_BUILDS): set up the same way, zaimport reads its packages too
    {{0xae, 0xe8, 0xf1, 0x50, 0xdd, 0xa1, 0xb5, 0xa8}, "1.1.1"},
};
// the version of a main module's build id: NULL = not one we know
static const char *build_version(const uint8_t id[8]) {
    if (!memcmp(id, BUILD_ID, 8)) return "1.0.0";
    for (auto &b : ZA_BUILDS)
        if (!memcmp(id, b.id, 8)) return b.version;
    return NULL;
}
static bool build_is_za(const uint8_t id[8]) { return build_version(id) && memcmp(id, BUILD_ID, 8); }
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): PokeLA-Victor's v<major>.<minor>.<patch>.
#define LARECOMP_VERSION "v1.2.0"
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (runtime/main.c: the log's first line)
extern "C" const char *larecomp_version(void) { return LARECOMP_VERSION; }  // (the shader caches' tag)


// ------------------------------------------------------------------ update check
// Fetch the latest published release once per launch. Offline failures stay silent.
#define RELEASES_URL VICTOR_RELEASES
#define RELEASE_PAGE VICTOR_URL "/releases/tag/"

static long long tag_rank(const std::string &t) {
    int n, a, b, c;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1 && n > 0) return n;
    if (sscanf(t.c_str(), "v%d.%d.%d%c", &a, &b, &c, &end) == 3 && a >= 0 && b >= 0 && c >= 0 && b < 4096 && c < 4096)
        return (1LL << 48) + ((long long)a << 24) + ((long long)b << 12) + c;
    return -1;
}

// "Beta 2" / "1.0.0" (with_word: "Version 1.0.0")
static std::string tag_label(const std::string &t, bool with_word) {
    int n;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    std::string v = t.size() > 1 && t[0] == 'v' ? t.substr(1) : t;
    return with_word ? "Version " + v : v;
}

static std::string g_update_tag;  // a newer release's tag (g_update_lock)
static std::string g_update_url;  // its Windows zip (browser_download_url: the download counts on GitHub as a click)
static long long g_update_size;
static pthread_mutex_t g_update_lock = PTHREAD_MUTEX_INITIALIZER;
#define UPDATE_ASSET "PokeLA-Victor-windows-x64.zip"

// The check runs in the background. Only show a stable release tagged
// vN.N.N above this build's LARECOMP_VERSION - the bottom bar then says "New version ... available", a link to its
// release page. LARECOMP_NO_UPDATE_CHECK=1: no check. The in-place updater ("Update now": download the Windows zip and
// swap the program's files) stays hidden until it is tested with this project's zips: LARECOMP_UPDATER=1 shows it.
static bool managed_updates(void) {
    const char *e = getenv("RECOMPLAUNCHER");
    return e && !strcmp(e, "1");
}
static bool updater_on(void) {
    const char *e = getenv("LARECOMP_UPDATER");
    return !managed_updates() && e && atoi(e);
}
static void *update_thread(void *) {
    std::string body;
    if (const char *t = getenv("LARECOMP_UPDATE_TAGS")) {  // (test) "beta_2,v1.0.0": these releases, no network
        for (const char *p = t; *p;) {
            const char *c = strchr(p, ',');
            body += "\"tag_name\": \"" + std::string(p, c ? c - p : strlen(p)) + "\"\n";
            p = c ? c + 1 : p + strlen(p);
        }
    } else {
#ifdef _WIN32
        const char *sr = getenv("SystemRoot");
        std::string curl = std::string(sr ? sr : "C:\\Windows") + "\\System32\\curl.exe";
#else
        std::string curl = "/usr/bin/curl";
#endif
        std::string out = std::string(rt_data_root()) + "/cache/releases.json";
        mkdir((std::string(rt_data_root()) + "/cache").c_str(), 0755);
        const char *av[] = {curl.c_str(), "-fsSL", "--max-time", "15", "-H", "Accept: application/vnd.github+json",
                            "-A", "PokeLA-Victor/" LARECOMP_VERSION, RELEASES_URL, NULL};
        PlatProc p = plat_spawn(av, out.c_str(), false);
        if (!p || plat_proc_wait(p, true) != 0) { remove(out.c_str()); return NULL; }
        if (FILE *f = fopen(out.c_str(), "rb")) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0 && body.size() < (8u << 20)) body.append(buf, n);
            fclose(f);
        }
        remove(out.c_str());
    }
    std::string best, url;
    long long best_rank = tag_rank(LARECOMP_VERSION), size = 0;
    for (size_t at = 0; (at = body.find("\"tag_name\"", at)) != std::string::npos;) {
        size_t q1 = body.find('"', body.find(':', at) + 1), q2 = q1 == std::string::npos ? q1 : body.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string tag = body.substr(q1 + 1, q2 - q1 - 1);
        if (tag.size() <= 32 && tag.find_first_not_of("v0123456789.") == std::string::npos && tag_rank(tag) > best_rank) {
            best_rank = tag_rank(tag), best = tag, url.clear(), size = 0;
            // its assets follow the tag in GitHub's release object, up to the next release's tag
            size_t end = body.find("\"tag_name\"", q2), u = q2;
            while ((u = body.find("\"browser_download_url\"", u)) != std::string::npos && u < end) {
                size_t a = body.find('"', body.find(':', u) + 1), b = a == std::string::npos ? a : body.find('"', a + 1);
                if (b == std::string::npos) break;
                std::string link = body.substr(a + 1, b - a - 1);
                if (link == VICTOR_URL "/releases/download/" + tag + "/" UPDATE_ASSET) {
                    url = link;
                    size_t sz = body.rfind("\"size\"", u);  // (the asset's own size comes before its link)
                    if (sz != std::string::npos && sz > q2) size = atoll(body.c_str() + body.find(':', sz) + 1);
                    break;
                }
                u = b;
            }
        }
        at = q2;
    }
    if (const char *z = getenv("LARECOMP_UPDATE_ZIP"))  // (test) install this zip: a local file or a link
        url = strncmp(z, "http", 4) ? std::string("file:") + z : std::string(z), size = getenv("LARECOMP_UPDATE_SIZE") ? atoll(getenv("LARECOMP_UPDATE_SIZE")) : 0;
    if (!best.empty()) fprintf(stderr, "[launcher] update available: %s (this build %s)%s\n", best.c_str(), LARECOMP_VERSION,
                               url.empty() ? "" : ", installable from the start screen");
    pthread_mutex_lock(&g_update_lock);
    g_update_tag = best;
    g_update_url = url;
    g_update_size = size;
    pthread_mutex_unlock(&g_update_lock);
    return NULL;
}

// ------------------------------------------------------------------ updater (Windows, #75)
// "Update now" on the start screen: the release's zip from GitHub (its own download link - counted there like a click,
// no server of ours), unpacked by Windows' tar into <program folder>/_update, and its files moved over the program's.
// A file in use (this exe, its DLLs) can be renamed but not overwritten: the old one becomes <name>.old (deleted at
// the next start). The player's larecomp.ini is never replaced; the data folder (extracted game and its compiled code,
// saves, caches, mods) is elsewhere or not in the zip, untouched - only a release that changes the game code's id
// compiles it again. Then the program starts again. Any failure: a message, the files as they were, the download page.
enum { UPD_IDLE, UPD_DOWNLOAD, UPD_UNPACK, UPD_INSTALL, UPD_DONE, UPD_FAILED };
static std::atomic<int> g_upd_state{UPD_IDLE};
static std::string g_upd_error;  // (g_update_lock)
static std::string g_upd_zip;    // the download's path (progress: its size)
static bool g_update_go;         // "Update now" clicked (the start screen's thread)
static std::string g_updated_tag;  // this run follows an update to it ("Updated to version ..." on the bar; g_update_lock)

#ifdef _WIN32
#include <filesystem>
namespace fs = std::filesystem;
static fs::path u8p(const std::string &s) { return fs::u8path(s); }

static void upd_fail(const char *what) {
    fprintf(stderr, "[update] failed: %s\n", what);
    pthread_mutex_lock(&g_update_lock);
    g_upd_error = what;
    pthread_mutex_unlock(&g_update_lock);
    g_upd_state = UPD_FAILED;
}

static void *upd_thread(void *) {
    pthread_mutex_lock(&g_update_lock);
    std::string url = g_update_url, tag = g_update_tag;
    pthread_mutex_unlock(&g_update_lock);
    std::string dir = rt_exe_dir(), work = dir + "\\_update", zip = work + "\\" UPDATE_ASSET;
    std::error_code ec;
    fs::remove_all(u8p(work), ec);
    fs::create_directories(u8p(work), ec);
    if (ec) return upd_fail("can't create the _update folder next to the program"), (void *)NULL;
    const char *sr = getenv("SystemRoot");
    std::string sys = std::string(sr ? sr : "C:\\Windows") + "\\System32\\";
    fprintf(stderr, "[update] %s: %s -> %s\n", tag.c_str(), url.c_str(), zip.c_str());
    if (url.compare(0, 5, "file:") == 0) {
        fs::copy_file(u8p(url.substr(5)), u8p(zip), fs::copy_options::overwrite_existing, ec);
        if (ec) return upd_fail("can't copy the test zip"), (void *)NULL;
    } else {
        g_upd_zip = zip;
        std::string curl = sys + "curl.exe";
        const char *av[] = {curl.c_str(), "-fsSL", "--retry", "2", "--max-time", "1800", "-A", "PokeLA-Victor/" LARECOMP_VERSION,
                            "-o", zip.c_str(), url.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the download didn't finish"), (void *)NULL;
    }
    g_upd_state = UPD_UNPACK;
    {
        std::string tar = sys + "tar.exe";
        const char *av[] = {tar.c_str(), "-xf", zip.c_str(), "-C", work.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the zip couldn't be unpacked"), (void *)NULL;
    }
    fs::path src = u8p(work) / u8p("PokeLA-Victor");
    if (!fs::exists(src / "PokeLA-Victor.exe")) return upd_fail("the zip isn't a PokeLA-Victor release"), (void *)NULL;
    g_upd_state = UPD_INSTALL;
    // every file first: a half-moved update would mix two versions - moves only once the list is complete
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) files.push_back(fs::relative(it->path(), src, ec));
    if (ec || files.empty()) return upd_fail("the unpacked files can't be listed"), (void *)NULL;
    int moved = 0, kept = 0;
    for (const fs::path &rel : files) {
        fs::path to = u8p(dir) / rel, from = src / rel;
        if (rel == u8p("larecomp.ini") && fs::exists(to)) { kept++; continue; }  // (the player's settings)
        fs::create_directories(to.parent_path(), ec);
        if (fs::exists(to)) {
            fs::path old = to;
            old += ".old";
            fs::remove(old, ec);
            if (fs::exists(old)) {  // (an .old still in use: another name)
                old = to;
                old += "." + std::to_string((long long)time(NULL)) + ".old";
            }
            fs::rename(to, old, ec);
            if (ec) { fprintf(stderr, "[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a program file couldn't be replaced (in use?)"), (void *)NULL; }
        }
        fs::rename(from, to, ec);
        if (ec) { fprintf(stderr, "[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a new file couldn't be put in place"), (void *)NULL; }
        moved++;
    }
    fs::remove_all(u8p(work), ec);
    fprintf(stderr, "[update] %s installed: %d files (%d of the player's kept)\n", tag.c_str(), moved, kept);
    if (FILE *f = fopen((dir + "\\_updated.txt").c_str(), "wb")) { fputs(tag.c_str(), f); fclose(f); }  // (the next run says so)
    g_upd_state = UPD_DONE;
    return NULL;
}

// At start: the files an update renamed (<name>.old, <name>.<time>.old), no longer in use, and a left _update folder
static void *upd_cleanup(void *) {
    std::error_code ec;
    fs::path dir = u8p(rt_exe_dir());
    fs::remove_all(dir / "_update", ec);
    std::string note = (dir / "_updated.txt").u8string();
    if (FILE *f = fopen(note.c_str(), "rb")) {
        char tag[64] = {0};
        if (fgets(tag, sizeof tag, f)) {
            pthread_mutex_lock(&g_update_lock);
            g_updated_tag = tag;
            pthread_mutex_unlock(&g_update_lock);
            fprintf(stderr, "[update] this run follows the update to %s\n", tag);
        }
        fclose(f);
        remove(note.c_str());
    }
    int n = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            std::string name = it->path().filename().u8string();
            if (name == "extracted" || name == "save" || name == "cache" || name == "mods" || name == "textures" || name == "logs")
                it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() == ".old" && fs::remove(it->path(), ec)) n++;
    }
    if (n) fprintf(stderr, "[update] %d replaced files deleted\n", n);
    return NULL;
}
#endif

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The main module's build id (false: no such file)
static bool read_build_id(const std::string &main_path, uint8_t id[8]) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    memset(id, 0, 8);
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    return n == 8;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    uint8_t id[8];
    if (!read_build_id(root + "/exefs/main", id)) return "No game files";
    if (!build_version(id)) return "Wrong game version";
    // (the game data: romfs.bin - Pokémon Z-A's packages, read by zaimport - or the copied romfs/ folder, which
    // runtime/services/fs.c serves itself)
    if (!file_exists(root + "/romfs.bin") && !file_exists(root + (build_is_za(id) ? "/romfs" : "/romfs/region_common")))
        return "Game data missing";
    return "";
}

// "Nintendo Switch · v2.0.0" under the status line: the set-up files' version
static std::string game_version(const std::string &root) {
    uint8_t id[8];
    const char *v = read_build_id(root + "/exefs/main", id) ? build_version(id) : NULL;
    return v ? v : "?";
}

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    return why;
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/ (or Pokémon Z-A's .xci / .nsp packages,
// read by zaimport into exefs/ and romfs.bin). They're copied into the data root (APFS clones / hard links where the
// file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-8>, screenshots). The
// job line and launcher use the same error message.
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_KEYS, FAIL_IMPORT };
static int g_fail;                 // the last failure's kind (0: none)
static std::string g_fail_detail;  // (from zaimport or the check: technical, as it came)
static const char *fail_head(int k) {
    static const char *const en[] = {"", "No game files found in that folder", "Those files can't be used",
                                     "Setup didn't finish", "Wrong version of the game", "Game files incomplete",
                                     "The game code didn't build", "prod.keys not found",
                                     "The game couldn't be read from your files"};
    return k >= 1 && k <= 8 ? en[k] : "";
}
static const char *fail_hint(int k) {
    static const char *const en[] = {
        "",
        "Choose the folder with your Pok\xc3\xa9mon Legends: Arceus game extracted (exefs and romfs folders), or with your "
        "dump (.xci / .nsp) and your prod.keys.",
        "Pok\xc3\xa9mon Legends: Arceus's base game isn't among those files. Choose the folder with your own dump.",
        "Make sure there's about 12 GB free and try again.",
        "PokeLA-Victor runs version 1.1.1 of the game (base game + the 1.1.1 / v262144 update).",
        "Some files are missing. Choose the folder again; if it happens again, dump the game again.",
        "Make sure there's about 4 GB free and try again. If it keeps happening, report it on GitHub.",
        "Put the prod.keys (and title.keys) dumped from your own Switch in the folder with the game files. Any file "
        "name works (prod.keys.txt, keys.txt...): it is recognized by what is inside it.",
        "The full reason is in logs/PokeLA-Victor.log, in the program's folder."};
    return k >= 1 && k <= 8 ? en[k] : "";
}
static void set_failure(int k, const std::string &detail = "") {
    if (k < 1 || k > 8) return;
    g_fail = k, g_fail_detail = detail;
    set_job(fail_head(k), true, detail.empty() ? fail_hint(k) : detail + "\n" + fail_hint(k));
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// exefs: the folder with main and main.npdm; romfs: the folder with region_common (Link's Awakening's data root) or
// arc/data.trpfs (Pokémon Z-A's: its packs). Found in the picked folder or a few levels below it (some folder layouts
// nest them).
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && (is_dir(dir + "/region_common") || file_exists(dir + "/arc/data.trpfs"))) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (n != "region_common" && n != "arc" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable);
}

static bool build_id_ok(const std::string &main_path) {
    uint8_t id[8];
    return read_build_id(main_path, id) && build_version(id);
}

// ------------------------------------------------------------------ Z-A: the player's packages -> game files
// Game packages (.xci / .nsp) in the picked folder or a few levels below it
// (compressed: .nsz / .xcz seen - NSZ's compressed packages, not readable here)
static void find_packages(const std::string &dir, int depth, std::vector<std::string> &out, int &compressed) {
    if (depth > 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
        else if (ext == ".xci" || ext == ".nsp") out.push_back(dir + "/" + n);
        else if (ext == ".nsz" || ext == ".xcz") compressed++;
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_packages(s, depth + 1, out, compressed);
}

// The player's keys files, told apart by what is in them, whatever they are named (prod.keys, prod.keys.txt - Windows'
// hidden extensions -, "prod (1).keys", keys.txt...): a file named *.keys / *.key / *.txt (under 1 MB) is
// KEYS_PROD with a header_key line, KEYS_TITLE when its lines are "<rights id> = <title key>" (32 hex digits each).
enum { KEYS_NONE, KEYS_PROD, KEYS_TITLE };
static bool keys_file_name(std::string n) {
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    auto ends = [&](const char *x) { size_t k = strlen(x); return n.size() > k && !n.compare(n.size() - k, k, x); };
    return ends(".keys") || ends(".key") || ends(".txt");
}
static bool hex32(const std::string &s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!isxdigit((unsigned char)c)) return false;
    return true;
}
static int keys_kind(const std::string &path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (1 << 20)) return KEYS_NONE;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return KEYS_NONE;
    std::string s((size_t)st.st_size, 0);
    s.resize(fread(&s[0], 1, s.size(), f));
    fclose(f);
    for (auto &ch : s) ch = (char)tolower((unsigned char)ch);
    if (s.find("header_key") != std::string::npos) return KEYS_PROD;
    int title = 0;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        std::string line;
        for (size_t i = at; i < end; i++)
            if (!isspace((unsigned char)s[i])) line += s[i];
        size_t eq = line.find('=');
        if (eq != std::string::npos && hex32(line.substr(0, eq)) && hex32(line.substr(eq + 1))) title++;
        at = end + 1;
    }
    return title ? KEYS_TITLE : KEYS_NONE;
}

// A keys file of that kind in dir (prod.keys / title.keys first), "" if none. bad: a keys-named file that is neither
// (for the error: the player sees which file was looked at).
static std::string keys_in_dir(const std::string &dir, int kind, std::string *bad) {
    std::string named = dir + (kind == KEYS_PROD ? "/prod.keys" : "/title.keys");
    if (keys_kind(named) == kind) return named;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d))
        if (e->d_name[0] != '.' && keys_file_name(e->d_name)) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) {
        int k = keys_kind(dir + "/" + n);
        if (k == kind) return dir + "/" + n;
        if (k == KEYS_NONE && bad && bad->empty()) *bad = n;
    }
    return "";
}

// The player's prod.keys: in the picked folder (or a few levels below it), next to the app (keys/), or where emulators
// keep them
static std::string find_keys(const std::string &src, std::string *bad) {
    std::vector<std::string> stack = {src, src + "/keys"};
    for (int depth = 0; depth < 3; depth++) {
        std::vector<std::string> next;
        for (auto &dir : stack) {
            std::string k = keys_in_dir(dir, KEYS_PROD, bad);
            if (!k.empty()) return k;
            DIR *d = opendir(dir.c_str());
            if (!d) continue;
            while (struct dirent *e = readdir(d)) {
                std::string n = e->d_name;
                if (n[0] != '.' && is_dir(dir + "/" + n)) next.push_back(dir + "/" + n);
            }
            closedir(d);
        }
        std::sort(next.begin(), next.end());
        stack.swap(next);
    }
    std::vector<std::string> dirs = {src + "/..", "keys", "."};
    if (const char *a = getenv("APPDATA")) {
        dirs.push_back(std::string(a) + "/Ryujinx/system");
        dirs.push_back(std::string(a) + "/yuzu/keys");
    }
    if (const char *h = getenv("USERPROFILE")) dirs.push_back(std::string(h) + "/.switch");
    if (const char *h = getenv("HOME")) dirs.push_back(std::string(h) + "/.switch");
    for (auto &d : dirs) {
        std::string k = keys_in_dir(d, KEYS_PROD, NULL);
        if (!k.empty()) return k;
    }
    return "";
}

// title.keys (only needed for packages without their tickets): next to prod.keys or in the picked folder
static std::string find_title_keys(const std::string &src, const std::string &prod) {
    std::string dir = prod.substr(0, prod.find_last_of("/\\"));
    std::string k = keys_in_dir(dir, KEYS_TITLE, NULL);
    return k.empty() ? keys_in_dir(src, KEYS_TITLE, NULL) : k;
}

static std::atomic<unsigned long long> g_done, g_total;  // (progress: below)
static bool g_import_mode;                               // Z-A packages: the bar is the import, then the build

// zaimport (tools/zaimport, shipped as zaimport/zaimport.exe) writes <root>/exefs, romfs.bin, aoc/; its progress
// lines ("progress <done> <total>") go to the bar, its last line is the reason when it fails
static bool cli_setup;
static bool import_packages(const std::vector<std::string> &pkgs, const std::string &keys, const std::string &title_keys,
                            std::string &err) {
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX,
                     tool, sizeof tool)) {
        err = "the game file importer is missing from this copy of PokeLA-Victor";
        return false;
    }
    std::string log = g_root + "/import.log";
    std::vector<const char *> argv = {tool};
    if (!title_keys.empty()) argv.push_back("--title-keys"), argv.push_back(title_keys.c_str());
    argv.push_back(keys.empty() ? "--nup" : keys.c_str());
    argv.push_back(g_root.c_str());
    for (auto &p : pkgs) argv.push_back(p.c_str());
    argv.push_back(NULL);
    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) { err = "the game file importer didn't start"; return false; }
    int r;
    char last[512] = "";
    for (;;) {
        r = plat_proc_wait(p, false);
        FILE *f = fopen(log.c_str(), "rb");
        if (f) {  // the newest progress line
            char buf[4096];
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
            size_t k = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[k] = 0;
            while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
            char *nl = strrchr(buf, '\n');
            snprintf(last, sizeof last, "%s", nl ? nl + 1 : buf);
            unsigned long long d, t;
            const char *pl = NULL;
            for (const char *q = strstr(buf, "progress "); q; q = strstr(q + 1, "progress ")) pl = q;
            if (pl && sscanf(pl, "progress %llu %llu", &d, &t) == 2) g_total = t, g_done = d;
        }
        if (r >= 0) break;
        if (cli_setup && g_total) {
            printf("progress %.4f Reading game files\n", 0.25 * (double)g_done / (double)g_total);
            fflush(stdout);
        }
        SDL_Delay(100);
    }
    fprintf(stderr, "[launcher] zaimport: exit %d, %s\n", r, last);
    if (r != 0) {
        err = !strncmp(last, "error: ", 7) ? last + 7 : last;
        return false;
    }
    remove(log.c_str());
    return true;
}

// Pokémon Z-A's button icons redrawn for the keyboard and the controllers (textures/prompts/<style>/, the one
// runtime/hle/pl.c picks at boot) from the player's own game files by zaprompts (tools/za/prompt_textures.py frozen,
// with ooz: GPLv3, a program of its own - third_party/ooz/README.ZARecomp.md). Each icon names the key or button bound
// to its input, so they are made for one set of bindings: textures/prompts/.made holds the stamp they were made for
// (PROMPTS_VERSION + a hash of the bindings), and they are made again when it differs - at the setup (waited for: the
// first boot has them), at a boot (runtime/main.c: a set-up copy skips this screen) and right after a rebind in the
// Controls tab (both in the background: from the next start). zaprompts --install draws them into textures/prompts.new
// and swaps that in whole itself (a game never sees half a set). Up to 3 tries per stamp (textures/prompts.tried):
// failing leaves the game's own icons. Log: textures/prompts.log.
#define PROMPTS_VERSION "4-xbox1"
static std::atomic<bool> g_prompts_busy{false};
static PlatProc g_prompts_proc;  // (the one left running: a newer rebind ends it and starts over)
static std::string prompts_stamp(void) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void *p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    };
    mix(g_bind_pad, sizeof g_bind_pad);
    mix(g_bind_key, sizeof g_bind_key);
    // An imported/replaced game must regenerate its private resources too, even
    // when bindings did not change. Runtime still verifies the actual source bytes.
    for (const char *name : {"/romfs.bin", "/exefs/main"}) {
        struct stat sb;
        uint64_t identity[2] = {0, 0};
        if (!stat((g_root + name).c_str(), &sb)) identity[0] = sb.st_size, identity[1] = sb.st_mtime;
        mix(identity, sizeof identity);
    }
    uint8_t build_id[32] = {0};  // NSO build ID: updates with preserved size/mtime must not reuse old assets
    if (FILE *f = fopen((g_root + "/exefs/main").c_str(), "rb")) {
        if (!fseek(f, 0x40, SEEK_SET)) fread(build_id, 1, sizeof build_id, f);
        fclose(f);
    }
    mix(build_id, sizeof build_id);
    char s[48];
    snprintf(s, sizeof s, "%s-%016llx", PROMPTS_VERSION, (unsigned long long)h);
    return s;
}
// a marker file holding this stamp, and (textures/prompts.tried: "<stamp> <tries>") its count
static bool prompts_marked(const char *path, int *tries = NULL) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char v[48] = "";
    int n = 0;
    bool ok = fscanf(f, "%47s %d", v, &n) >= (tries ? 2 : 1) && prompts_stamp() == v;
    fclose(f);
    if (tries) *tries = ok ? n : 0;
    return ok;
}
// A negative preparation is remembered only for this game/helper stamp. An
// unsupported layout must not make every launch redraw all controller icons.
static bool xbox_layout_wanted(void) {
    int ready = 0;
    if (!prompts_marked(XBOX_ATTACK_STATUS, &ready)) return true;
    if (!ready) return false;
    if (ready != 1) return true;
    uint8_t bytes[XBOX_ATTACK_METADATA_SIZE];
    XboxAttackResource xr;
    FILE *f = fopen(XBOX_ATTACK_METADATA, "rb");
    if (!f) return true;
    bool ok = fread(bytes, 1, sizeof bytes, f) == sizeof bytes && fgetc(f) == EOF && !ferror(f) &&
              xbox_attack_resource(bytes, sizeof bytes, &xr);
    fclose(f);
    struct stat sb;
    return !ok || stat(XBOX_ATTACK_HOST, &sb) || (uint64_t)sb.st_size != xr.arc_size;
}
// (3 tries: a game closed before zaprompts is done may end it with the process)
static bool prompts_wanted(void) {
    char tool[1100];
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    return rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) &&
           file_exists(g_root + "/romfs.bin") && !prompts_marked("textures/prompts/.made") && tries < 3;
}
// wait: until made (the setup), else started and left running (a boot, a rebind)
static bool make_prompts(bool wait) {
    char tool[1100];
    if (g_prompts_busy.exchange(true)) return false;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        g_prompts_busy = false;
        return false;
    }
    if (g_prompts_proc && plat_proc_wait(g_prompts_proc, false) < 0) plat_proc_kill(g_prompts_proc);  // (made for old bindings)
    g_prompts_proc = 0;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp();
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    if (FILE *f = fopen("textures/prompts.tried", "wb")) fprintf(f, "%s %d", stamp.c_str(), tries + 1), fclose(f);
    std::string romfs = g_root + "/romfs.bin";
    const char *ini = getenv("LARECOMP_SETTINGS");  // (as runtime/settings.c: the bindings the icons name)
    if (!ini || !*ini) ini = "larecomp.ini";
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--settings", ini, "--mods", "mods", "--out", "textures/prompts",
                          "--install", stamp.c_str(), NULL};
    PlatProc p = plat_spawn(argv, "textures/prompts.log", false);
    if (!wait || !p) {
        fprintf(stderr, "[launcher] button icons: %s\n", p ? "being made (zaprompts, textures/prompts.log)" : "zaprompts didn't start");
        g_prompts_proc = p;
        g_prompts_busy = false;
        return p != 0;
    }
    int r = plat_proc_wait(p, true);
    fprintf(stderr, "[launcher] button icons: %s (zaprompts exit %d; textures/prompts.log)\n", r == 0 ? "made" : "not made", r);
    g_prompts_busy = false;
    return r == 0;
}
// The Xbox battle layout (only with its option on): zaprompts takes the one battle archive out of the game into
// mods/_XboxAttackLayout before the game mounts the RomFS. Only that archive, not the icons: a second or two.
static void xbox_layout_before_play(void) {
    if (!g_settings.xbox_attack_layout || !xbox_layout_wanted()) return;
    char tool[1100];
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) ||
        !file_exists(g_root + "/romfs.bin"))
        return;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp(), romfs = g_root + "/romfs.bin";
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--mods", "mods", "--install", stamp.c_str(),
                          "--xbox-attack-layout-only", NULL};
    PlatProc p = plat_spawn(argv, "textures/xbox-layout.log", false);
    int r = p ? plat_proc_wait(p, true) : -1;
    fprintf(stderr, "[launcher] Xbox battle layout: %s (zaprompts exit %d; textures/xbox-layout.log)\n",
            r == 0 ? "prepared" : "not prepared", r);
}
// runtime/main.c, a set-up copy booting straight into the game: the icons made in the background if they never were,
// or were made for other bindings
extern "C" void launcher_prompts_kick(const char *root) {
    g_root = root;
    settings_load();  // (the bindings: the boot loads them later, runtime/main.c boot)
    xbox_layout_before_play();
    if (prompts_wanted()) make_prompts(false);
}
// runtime/ui/controls_ui.mm, a binding changed (larecomp.ini saved): the icons made again for it, from the next start
extern "C" void launcher_prompts_refresh(void) {
    if (!g_root.empty() && prompts_wanted()) make_prompts(false);
}

// progress (the overlay's bar): the romfs copy, then the image build - each about the size of romfs/ (g_done, g_total)
// The bar: copying and the data image are the first tenth, building the game code (runtime/gamebuild.c) the rest
static unsigned long long g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_cancel_build{false};  // (the Play page's Cancel while compiling)
static bool build_cancelled(void) { return g_cancel_build.load(); }
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    if (cli_setup) {
        printf("progress %.4f %s\n", 0.25 + 0.74 * f, step ? step : "Building game code");
        fflush(stdout);
    }
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float pre = g_import_mode ? 0.25f : 0.1f;  // (Z-A: reading the packages is a quarter of it)
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : pre + (1 - pre) * b) : t ? pre * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(void) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    // Normal chunks use far less than 2 GB each; concurrent hot-giant (-O1) compiles are capped at 2 in gamebuild.c,
    // so 16 GB / 12-thread CPUs can safely run 10 parallel jobs instead of idling 5 threads at 7.
    int ram_jobs = ram_gb >= 6 ? (ram_gb * 2) / 3 : 1;
    int jobs = cores < ram_jobs ? cores : ram_jobs;
    if (jobs < 1) jobs = 1;
    if (jobs > 12) jobs = 12;
    GameBuildOpts o = {build_progress, jobs, build_cancelled};
    char why[256] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        if (g_cancel_build) set_job("Compilation cancelled. Completed files are kept.");
        else set_failure(FAIL_BUILD, gamebuild_killed() ? why : "");
    }
    return ok;
}

// RecompLauncher's temporary directory is on the same volume and cleaned
// between attempts. Only publish a complete import to the persistent data root.
extern "C" int launcher_prepare(int argc, char **argv) {
    cli_setup = true;
    auto fail = [](const std::string &why) {
        fprintf(stderr, "%s\n", why.c_str());
        return 1;
    };
    std::string game, update, prod, title;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        auto read_arg = [&](const char *flag, std::string &value) {
            if (arg == flag && i + 1 < argc) value = argv[++i];
            else if (arg.find(std::string(flag) + "=") == 0) value = arg.substr(strlen(flag) + 1);
            else return false;
            return !value.empty();
        };
        if (!read_arg("--game", game) && !read_arg("--update", update) &&
            !read_arg("--prod-keys", prod) && !read_arg("--title-keys", title))
            return fail("Unknown setup option or missing path.");
    }
    const std::string root = "extracted";
    auto valid = [&](const std::string &dir) {
        uint8_t id[8];
        const char *version = read_build_id(dir + "/exefs/main", id) ? build_version(id) : NULL;
        return version && !strcmp(version, "1.1.1") && check_copied_files(dir).empty();
    };
    if (!valid(root)) {
        if (game.empty()) return fail("Select your copy of Pokémon Legends: Arceus 1.1.1.");
#ifdef _WIN32
        const char *tmp = getenv("TEMP");
#else
        const char *tmp = getenv("TMPDIR");
#endif
        if (!tmp || !*tmp) return fail("No setup temporary directory.");
        g_root = std::string(tmp) + "/pla-import";
        if (g_root.size() > 950 || mkdir(g_root.c_str(), 0755))
            return fail("Could not create the setup folder. Restart Easy Setup.");
        puts("progress 0.01 Reading Pokémon Legends: Arceus");
        fflush(stdout);
        std::string ext = game.substr(game.find_last_of('.') + 1);
        for (auto &c : ext) c = (char)tolower((unsigned char)c);
        if (file_exists(game + "/exefs/main") && file_exists(game + "/romfs")) {
            if (!update.empty()) return fail("Select an extracted folder with 1.1.1 already applied.");
            if (!valid(game)) return fail("Select the extracted 1.1.1 folder containing exefs and romfs.");
            if (!romfs_copy_tree((game + "/exefs").c_str(), (g_root + "/exefs").c_str(), NULL) ||
                !romfs_copy_tree((game + "/romfs").c_str(), (g_root + "/romfs").c_str(), NULL))
                return fail("Could not copy the game. Check the files and free space.");
        } else {
            std::vector<std::string> inputs{game};
            if (ext == "nup") {
                if (!update.empty()) return fail("Select a NUP containing the 1.1.1 update.");
                prod.clear();
                title.clear();
            } else if (ext == "nsp" || ext == "xci") {
                if (prod.empty() || title.empty()) return fail("Select prod.keys and title.keys for this game.");
                if (!update.empty()) inputs.push_back(update);
            } else return fail("Choose a NUP, XCI, NSP or an extracted game folder.");
            std::string error;
            if (!import_packages(inputs, prod, title, error)) return fail("Import failed. " + error);
        }
        if (!valid(g_root)) return fail("This port requires Pokémon Legends: Arceus with update 1.1.1.");
        if (file_exists(root)) rmdir(root.c_str()); // only an empty directory
        if (rename(g_root.c_str(), root.c_str()))
            return fail("Could not install the game. Check for an existing incomplete extracted folder.");
    }
    g_root = root;
    mkdir("mods", 0755);
    if (gamelib_present(root.c_str())) {
        puts("progress 1 Already built");
        return 0;
    }
    puts("progress 0.25 Building game code");
    fflush(stdout);
    if (!build_game_code() || !gamelib_present(root.c_str()))
        return fail("Could not build game code. Check the build log and free space.");
    puts("progress 1 Ready to play");
    return 0;
}

static void *extract_thread(void *) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_import_mode = false;
    g_fail = 0, g_fail_detail.clear();
    g_cancel_build = false;
    std::string exefs, romfs;
    std::vector<std::string> pkgs;
    bool unusable = false;  // (game packages rather than its files)
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    find_game(src, 0, exefs, romfs, unusable);
    if ((exefs.empty() || romfs.empty()) && unusable) {  // packages: Pokémon Legends Z-A's (zaimport reads them)
        int compressed = 0;
        find_packages(src, 0, pkgs, compressed);
        if (pkgs.empty() && compressed) {
            set_failure(FAIL_UNUSABLE, "Your dump is compressed (.nsz / .xcz): decompress it to .nsp / .xci with "
                                          "NSZ first.");
            goto done;
        }
        std::string bad, keys = find_keys(src, &bad), err;
        if (keys.empty()) {
            set_failure(FAIL_KEYS, bad.empty() ? "" : "\"" + bad + "\" isn't a prod.keys: it has no header_key line.");
            goto done;
        }
        std::string title_keys = find_title_keys(src, keys);
        fprintf(stderr, "[launcher] %zu package(s), keys %s, title keys %s\n", pkgs.size(), keys.c_str(),
                title_keys.empty() ? "-" : title_keys.c_str());
        rt_remove_game_files(g_root.c_str());
        mkdir(g_root.c_str(), 0755);
        g_import_mode = true;
        set_job("Reading your game files...");
        if (!import_packages(pkgs, keys, title_keys, err)) {
            set_failure(err.find("base game") != std::string::npos || err.find("no game packages") != std::string::npos
                            ? FAIL_UNUSABLE : FAIL_IMPORT, err);
            goto done;
        }
        if (!build_id_ok(g_root + "/exefs/main")) { set_failure(FAIL_VERSION); goto done; }
        if (!build_game_code()) goto done;
        goto check;
    }
    if (exefs.empty() || romfs.empty()) { set_failure(unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND); goto done; }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    {
        // (the picked folder can't be LAS Recomp's own copy: setting up again deletes that first)
        char a[4096], b[4096];
        mkdir(g_root.c_str(), 0755);
        if (realpath(exefs.c_str(), a) && realpath(g_root.c_str(), b) && !strncmp(a, b, strlen(b)) &&
            (a[strlen(b)] == '/' || a[strlen(b)] == '\\' || !a[strlen(b)])) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        mkdir(g_root.c_str(), 0755);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        g_phase_base = rbytes, g_done = rbytes;
        // (no data image: runtime/services/fs.c serves the copied romfs/ folder itself.) Retrying a cancelled
        // compilation then uses the copied files and their build cache.
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
        if (why.empty() && prompts_wanted()) {
            set_job("Drawing the button icons for your controller...");
            make_prompts(true);
        }
        if (why.empty()) set_job("Game files ready.");
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ a save from the player's Switch (or another copy)
// The game's save is its own files, as JKSV backs them up on a modded Switch (SD card: JKSV/<game>/<user - date>/,
// holding "main") and as save/save_0/ holds them here (runtime/services/fs.c): copied over as they are. The picked
// folder may be that backup, or one above it (the game's JKSV folder: its newest backup). The current save is moved
// to save/backup-<date>/ first.
static std::string g_save_pick, g_save_msg;
static bool g_save_failed;

static void SDLCALL picked_save(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

// the folder holding "main" (the newest one, a few levels down)
static void find_save(const std::string &dir, int depth, std::string &best, time_t &best_t) {
    struct stat st;
    if (stat((dir + "/main").c_str(), &st) == 0 && S_ISREG(st.st_mode) && (best.empty() || st.st_mtime > best_t))
        best = dir, best_t = st.st_mtime;
    if (depth >= 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] != '.' && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    for (auto &s : sub) find_save(s, depth + 1, best, best_t);
}

// plain copies (never links: the game writes its save in place, the backup it came from stays as it was)
static bool copy_save_tree(const std::string &src, const std::string &dst) {
    mkdir(dst.c_str(), 0755);
    DIR *d = opendir(src.c_str());
    if (!d) return false;
    bool ok = true;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string a = src + "/" + n, b = dst + "/" + n;
        if (is_dir(a)) { ok &= copy_save_tree(a, b); continue; }
        FILE *in = fopen(a.c_str(), "rb"), *out = in ? fopen(b.c_str(), "wb") : NULL;
        if (in && out) {
            char buf[65536];
            size_t k;
            while ((k = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, k, out) == k;
        } else {
            ok = false;
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
    }
    closedir(d);
    return ok;
}

static std::string system_tar(void);
static bool run_tool(const std::vector<const char *> &args, const char *log);
static void import_save() {
    pthread_mutex_lock(&g_lock);
    std::string pick;
    pick.swap(g_save_pick);
    pthread_mutex_unlock(&g_lock);
    if (pick.empty()) return;
    g_save_failed = true;
    mkdir("save", 0755);
    std::string tmp;
    if (!is_dir(pick)) {  // a file: a .zip of the save (JKSV can zip its backups), opened into save/.import
        tmp = "save/.import";
        plat_remove_tree(tmp.c_str());
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = std::string(rt_data_root()) + "/save/.import.log";
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            plat_remove_tree(tmp.c_str());
            g_save_msg = "That file couldn't be opened: choose the save's folder, or a .zip of it.";
            return;
        }
        remove(log.c_str());
    }
    std::string from;
    time_t t = 0;
    find_save(tmp.empty() ? pick : tmp, 0, from, t);
    if (from.empty()) {
        if (!tmp.empty()) plat_remove_tree(tmp.c_str());
        g_save_msg = "No save found there (a folder with the file \"main\").";
        return;
    }
    std::string backup;
    if (is_dir("save/save_0")) {
        char name[64];
        time_t now = time(NULL);
        strftime(name, sizeof name, "save/backup-%Y%m%d-%H%M%S", localtime(&now));
        backup = name;
        if (rename("save/save_0", backup.c_str()) != 0) {
            if (!tmp.empty()) plat_remove_tree(tmp.c_str());
            g_save_msg = "The current save couldn't be moved aside: nothing changed.";
            return;
        }
    }
    bool ok = copy_save_tree(from, "save/save_0");
    if (!tmp.empty()) plat_remove_tree(tmp.c_str());
    if (!ok) {
        g_save_msg = std::string("The save couldn't be copied.") +
                     (backup.empty() ? "" : std::string(" Your previous save is in ") + backup + ".");
        return;
    }
    fprintf(stderr, "[launcher] save imported from %s%s%s\n", pick.c_str(), backup.empty() ? "" : ", previous one in ", backup.c_str());
    g_save_failed = false;
    g_save_msg = std::string("Save imported.") +
                 (backup.empty() ? "" : std::string(" Your previous save was kept as a backup."));
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    int ok = 0, skipped = 0;
    for (auto &src : picks) {
        std::string base = src.substr(src.find_last_of('/') + 1), low = base;
        for (auto &c : low) c = (char)tolower(c);
        bool known = false;
        for (auto n : FONT_STD) known |= low == n;
        for (auto n : FONT_EXT) known |= low == n;
        if (!known) { skipped++; continue; }
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            ok++;
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    g_font_msg = std::to_string(ok) + " font file(s) imported" + (skipped ? ", " + std::to_string(skipped) + " not recognized" : "") +
                 ". Used from the next game start.";
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = "Imported fonts removed: the substitute font is used.";
}

// ------------------------------------------------------------------ helpers for the Mods and Saves pages
// A system tool beside the OS: Windows 10+ ships bsdtar (libarchive: .zip, .rar, .7z) as System32\tar.exe; macOS's
// tar is bsdtar too; Linux: bsdtar when installed, else GNU tar (.tar archives only)
static std::string system_tar(void) {
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return std::string(sr ? sr : "C:\\Windows") + "\\System32\\tar.exe";
#else
    return file_exists("/usr/bin/bsdtar") ? "/usr/bin/bsdtar" : "/usr/bin/tar";
#endif
}
static bool run_tool(const std::vector<const char *> &args, const char *log) {
    std::vector<const char *> av = args;
    av.push_back(NULL);
    PlatProc p = plat_spawn(av.data(), log, false);
    return p && plat_proc_wait(p, true) == 0;
}
static std::string lower(std::string s) {
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string base_name(const std::string &p) {
    std::string s = p;
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    size_t k = s.find_last_of("/\\");
    return k == std::string::npos ? s : s.substr(k + 1);
}
static bool is_archive(const std::string &p) {
    std::string l = lower(p);
    for (const char *x : {".zip", ".rar", ".7z", ".tar", ".tar.gz", ".tgz"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return true;
    return false;
}
static std::string strip_archive_ext(std::string n) {
    std::string l = lower(n);
    for (const char *x : {".tar.gz", ".tgz", ".zip", ".rar", ".7z", ".tar"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return n.substr(0, n.size() - strlen(x));
    return n;
}
// a folder name that works on every OS: no separators or reserved characters, no trailing dots / spaces
static std::string safe_name(std::string n) {
    std::string o;
    for (char c : n) o += strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32 ? '_' : c;
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && (o[0] == '.' || o[0] == '_' || o[0] == ' ')) o.erase(0, 1);  // (fs.c: those are off)
    return o.empty() ? "mod" : o;
}
static int count_files(const std::string &dir, int depth = 0) {
    if (depth > 12) return 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        n += is_dir(p) ? count_files(p, depth + 1) : 1;
    }
    closedir(d);
    return n;
}
// newest file time and total size under dir
static void tree_stat(const std::string &dir, time_t &newest, unsigned long long &bytes, int depth = 0) {
    DIR *d = depth < 8 ? opendir(dir.c_str()) : NULL;
    if (!d) return;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) tree_stat(p, newest, bytes, depth + 1);
        else bytes += (unsigned long long)st.st_size, newest = st.st_mtime > newest ? st.st_mtime : newest;
    }
    closedir(d);
}
static std::string fmt_time(time_t t) {
    char b[64];
    strftime(b, sizeof b, "%Y-%m-%d, %H:%M", localtime(&t));
    return b;
}
static std::string fmt_size(unsigned long long n) {
    char b[32];
    if (n >= (1ull << 30)) snprintf(b, sizeof b, "%.1f GB", n / 1073741824.0);
    else if (n >= (1ull << 20)) snprintf(b, sizeof b, "%.1f MB", n / 1048576.0);
    else snprintf(b, sizeof b, "%llu KB", (n + 1023) / 1024);
    std::string s = b;
    return s;
}

// ------------------------------------------------------------------ mods (mods/<name>/romfs: runtime/services/fs.c)
// The list in the order fs.c layers them (settings mods_order, the rest by name: the first one wins where two replace
// the same file), each on unless it's in mods_off. Installed from a downloaded archive (.zip / .rar / .7z, by the
// system's tar) or a folder: the folder holding a romfs/ (or an arc/ - a romfs without its own folder) in it becomes
// mods/<name>/romfs. Mods of the game's code (exefs, IPS patches, cheats) are refused: this port has no such layer.
struct ModEntry { std::string name; bool on; int files; };
static std::vector<ModEntry> g_mods;
static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_mod_pick, g_mod_msg;  // a pick waiting to install; the last install's result
static std::string g_mod_installed;        // its folder name, for the UI thread to put first (g_mod_lock)
static bool g_mod_failed;
static std::atomic<bool> g_mod_busy{false}, g_mods_changed{true};

static void mods_reload(void) {
    std::vector<std::string> names;
    if (DIR *d = opendir("mods")) {
        while (struct dirent *e = readdir(d))
            if (e->d_name[0] != '.' && e->d_name[0] != '_' && is_dir(std::string("mods/") + e->d_name + "/romfs"))
                names.push_back(e->d_name);
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    std::vector<std::string> ordered;
    for (const char *p = g_settings.mods_order; *p;) {  // (listed ones that still exist, in their order)
        const char *bar = strchr(p, '|');
        std::string n(p, bar ? (size_t)(bar - p) : strlen(p));
        if (std::find(names.begin(), names.end(), n) != names.end() &&
            std::find(ordered.begin(), ordered.end(), n) == ordered.end())
            ordered.push_back(n);
        if (!bar) break;
        p = bar + 1;
    }
    for (auto &n : names)
        if (std::find(ordered.begin(), ordered.end(), n) == ordered.end()) ordered.push_back(n);
    g_mods.clear();
    for (auto &n : ordered)
        g_mods.push_back({n, !settings_list_has(g_settings.mods_off, n.c_str()), count_files("mods/" + n + "/romfs")});
}
static void mods_store(void) {
    std::string order, off;
    for (auto &m : g_mods) {
        order += (order.empty() ? "" : "|") + m.name;
        if (!m.on) off += (off.empty() ? "" : "|") + m.name;
    }
    snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
    snprintf(g_settings.mods_off, sizeof g_settings.mods_off, "%s", off.c_str());
    settings_save();
}

// the mod's romfs inside dir (a few levels down): a folder named romfs, or one holding arc/ (Pokémon Z-A's packs).
// exefs: a folder named exefs was seen (a code mod).
static std::string find_mod_romfs(const std::string &dir, int depth, bool &exefs) {
    if (depth > 5) return "";
    if (is_dir(dir + "/arc")) return dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || !is_dir(dir + "/" + n)) continue;
        if (lower(n) == "romfs") { closedir(d); return dir + "/" + n; }
        if (lower(n) == "exefs") exefs = true;
        sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) {
        std::string r = find_mod_romfs(s, depth + 1, exefs);
        if (!r.empty()) return r;
    }
    return "";
}

static void *mod_install_thread(void *) {
    pthread_mutex_lock(&g_mod_lock);
    std::string pick;
    pick.swap(g_mod_pick);
    pthread_mutex_unlock(&g_mod_lock);
    std::string msg;
    bool ok = false;
    mkdir("mods", 0755);
    const std::string tmp = "mods/.install";  // (fs.c skips '.' folders)
    plat_remove_tree(tmp.c_str());
    std::string base = pick, name = safe_name(strip_archive_ext(base_name(pick)));
    bool archive = !is_dir(pick);
    if (archive) {
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = std::string(rt_data_root()) + "/mods/.install.log";
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            msg = "That file couldn't be opened (a .zip, .rar or .7z is expected).";
            goto done;
        }
        remove(log.c_str());
        base = tmp;
    }
    {
        bool exefs = false;
        std::string romfs = find_mod_romfs(base, 0, exefs);
        if (romfs.empty()) {
            msg = exefs ? "This mod changes the game's code (exefs/pchtxt). Performance mods like 60 FPS are already built into PokeLA-Victor! For visual mods, use RomFS."
                        : "No romfs folder in it: this doesn't look like a mod of the game's files.";
            goto done;
        }
        // the mod's name: the folder around its romfs (as mods come: "<Name>/romfs"), else the file / folder name
        std::string parent = romfs.substr(0, romfs.find_last_of('/'));
        if (lower(base_name(romfs)) == "romfs" && parent != base && parent.size() > base.size()) name = safe_name(base_name(parent));
        std::string dst = "mods/" + name;
        for (int i = 2; file_exists(dst); i++) dst = "mods/" + name + " (" + std::to_string(i) + ")";
        name = dst.substr(5);
        mkdir(dst.c_str(), 0755);
        ok = archive ? plat_rename(romfs.c_str(), (dst + "/romfs").c_str()) == 0 : copy_save_tree(romfs, dst + "/romfs");
        if (!ok) {
            plat_remove_tree(dst.c_str());
            msg = "The mod couldn't be copied into the mods folder (disk full?).";
            goto done;
        }
        msg = std::string("Installed: ") + name;
        fprintf(stderr, "[launcher] mod installed: %s -> %s\n", pick.c_str(), dst.c_str());
    }
done:
    if (archive) plat_remove_tree(tmp.c_str());
    if (!ok) fprintf(stderr, "[launcher] mod install from %s: %s\n", pick.c_str(), msg.c_str());
    pthread_mutex_lock(&g_mod_lock);
    g_mod_msg = msg, g_mod_failed = !ok;
    if (ok) g_mod_installed = name;
    pthread_mutex_unlock(&g_mod_lock);
    g_mods_changed = true;
    g_mod_busy = false;
    return NULL;
}
static void mod_install(const std::string &path) {
    if (path.empty() || g_mod_busy.exchange(true)) return;
    pthread_mutex_lock(&g_mod_lock);
    g_mod_pick = path, g_mod_msg = "Installing...";
    g_mod_failed = false;
    pthread_mutex_unlock(&g_mod_lock);
    pthread_t t;
    if (pthread_create(&t, NULL, mod_install_thread, NULL) == 0) pthread_detach(t);
    else g_mod_busy = false;
}
static void SDLCALL picked_mod(void *, const char *const *files, int) {
    if (files && files[0]) mod_install(files[0]);
}

// ------------------------------------------------------------------ saves (save/save_0, its backups beside it)
struct SaveBackup { std::string dir; time_t when; };
static std::vector<SaveBackup> g_backups;
static time_t g_save_time;
static unsigned long long g_save_bytes;
static bool g_save_scanned;
static std::string g_export_pick;

static void saves_scan(void) {
    g_save_time = 0, g_save_bytes = 0;
    // (the save the game plays: LARECOMP_SAVE_DIR as runtime/services/fs.c, else the data root's - as party_load)
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    std::string s0 = sd && *sd ? std::string(sd) + "/save_0" : std::string("save/save_0");
    if (is_dir(s0.c_str())) tree_stat(s0.c_str(), g_save_time, g_save_bytes);
    g_backups.clear();
    if (DIR *d = opendir("save")) {
        while (struct dirent *e = readdir(d)) {
            int Y, M, D, h, m, sec;
            if (sscanf(e->d_name, "backup-%4d%2d%2d-%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) != 6) continue;
            struct tm tm = {};
            tm.tm_year = Y - 1900, tm.tm_mon = M - 1, tm.tm_mday = D, tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = sec;
            tm.tm_isdst = -1;
            g_backups.push_back({std::string("save/") + e->d_name, mktime(&tm)});
        }
        closedir(d);
    }
    std::sort(g_backups.begin(), g_backups.end(), [](const SaveBackup &a, const SaveBackup &b) { return a.when > b.when; });
    g_save_scanned = true;
}
// the current save moved aside as a dated backup ("" when there was none; false: it couldn't be)
static bool save_set_aside(std::string &backup) {
    backup.clear();
    if (!is_dir("save/save_0")) return true;
    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof name, "save/backup-%Y%m%d-%H%M%S", localtime(&now));
    backup = name;
    for (int i = 2; file_exists(backup); i++) backup = std::string(name) + "-" + std::to_string(i);
    return rename("save/save_0", backup.c_str()) == 0;
}
static void save_restore(const std::string &dir) {
    std::string backup;
    g_save_failed = true;
    if (!save_set_aside(backup)) { g_save_msg = "The current save couldn't be moved aside: nothing changed."; return; }
    if (!copy_save_tree(dir, "save/save_0")) {
        g_save_msg = "The backup couldn't be copied.";
        return;
    }
    fprintf(stderr, "[launcher] save restored from %s%s%s\n", dir.c_str(), backup.empty() ? "" : ", previous one in ",
            backup.c_str());
    g_save_failed = false;
    g_save_msg = "Backup restored. The save it replaced is now a backup too.";
}
static void SDLCALL picked_export(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_export_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}
static void save_export(void) {
    pthread_mutex_lock(&g_lock);
    std::string out;
    out.swap(g_export_pick);
    pthread_mutex_unlock(&g_lock);
    if (out.empty()) return;
    if (lower(out).size() < 4 || lower(out).compare(lower(out).size() - 4, 4, ".zip")) out += ".zip";
    std::string tar = system_tar(), log = std::string(rt_data_root()) + "/save/.export.log";
    remove(out.c_str());
    // -a: the archive type from the name (.zip)
    bool ok = run_tool({tar.c_str(), "-a", "-c", "-f", out.c_str(), "-C", "save", "save_0"}, log.c_str());
    if (ok) remove(log.c_str());
    g_save_failed = !ok;
    g_save_msg = ok ? std::string("Save exported to ") + out
                    : "The save couldn't be exported (save/.export.log says why).";
    fprintf(stderr, "[launcher] save export to %s: %s\n", out.c_str(), ok ? "ok" : "failed");
}

// ------------------------------------------------------------------ screen
// Launcher layout in design units. The minimum content width keeps navigation visible.
static ImFont *g_font_title, *g_font_menu, *g_font_small;  // (the in-game menu's tabs and the first-play questions)
static ImFont *F_BODY, *F_SMALL, *F_LABEL, *F_H2, *F_H1, *F_BTN;  // the start screen's own sizes
static float g_fb = 1;  // pixel size per unit of a font's nominal size (Baloo 2 runs small: 1.5)
static float g_s = 1;   // window pixels per layout unit
static ImVec2 g_o;      // the window's top left
static float W_ = 1280, H_ = 720;  // the window in layout units
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up (no game loaded: don't read its memory)
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
// The Randomizer tab's Play / Play Now on the start screen (rando_tab.mm, Link's Awakening): start with that seed
static bool g_play_pending;
extern "C" void launcher_play_seed(const char *seed) {
    snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", seed ? seed : "");
    g_play_pending = true;
}

static const ImU32 C_TEXT = IM_COL32(255, 248, 241, 255), C_SOFT = IM_COL32(224, 215, 232, 255),
                   C_MUTED = IM_COL32(185, 174, 204, 255), C_CORAL = IM_COL32(255, 137, 111, 255),
                   C_CORAL_HI = IM_COL32(255, 198, 143, 255), C_LILAC = IM_COL32(189, 174, 255, 255),
                   C_GREEN = IM_COL32(74, 208, 138, 255), C_RED = IM_COL32(255, 138, 112, 255),
                   C_INK = IM_COL32(39, 20, 36, 255), C_PANEL = IM_COL32(37, 32, 57, 218),
                   C_LINE = IM_COL32(255, 255, 255, 28), C_GLASS = IM_COL32(255, 255, 255, 16);

static ImVec2 P(float x, float y) { return ImVec2(g_o.x + x * g_s, g_o.y + y * g_s); }
// the last item is hovered, or has the keyboard / controller cursor while that cursor shows (not the focus a mouse
// user never sees)
static bool item_hot(void) { return ImGui::IsItemHovered() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible); }
static ImVec2 S(float w, float h) { return ImVec2(w * g_s, h * g_s); }
// text of `size` units (the design's px at 720p); wrap: units, 0 = one line. Returns its size in units.
static ImVec2 text_size(ImFont *f, float size, const char *t, float wrap = 0) {
    ImVec2 v = f->CalcTextSizeA(size * g_fb * g_s, FLT_MAX, wrap * g_s, t);
    return ImVec2(v.x / g_s, v.y / g_s);
}
static ImVec2 text(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t, float wrap = 0) {
    dl->AddText(f, size * g_fb * g_s, P(x, y), col, t, NULL, wrap * g_s);
    return text_size(f, size, t, wrap);
}
static void panel(ImDrawList *dl, float x, float y, float w, float h, ImU32 fill = C_PANEL, ImU32 border = C_LINE,
                  float r = 9) {
    dl->AddRectFilled(P(x, y), P(x + w, y + h), fill, r * g_s);
    if (border) dl->AddRect(P(x, y), P(x + w, y + h), border, r * g_s, 0, 1.2f * g_s);
}

// line icons, drawn (the fonts have none): size = the box's side in units, centred on cx, cy
enum Icon { IC_NONE, IC_PLAY, IC_FOLDER, IC_UP_ARROW, IC_DOWN_ARROW, IC_CHECK, IC_CHEV_UP, IC_CHEV_DOWN, IC_TRASH,
            IC_LAYERS, IC_SAVE, IC_RESTORE, IC_GLOBE, IC_GAMEPAD,
            IC_PLUS, IC_REFRESH, IC_FILTER, IC_USERS, IC_LOCK, IC_JOIN, IC_FLAG, IC_CHEV_LEFT, IC_CHEV_RIGHT,
            IC_COPY, IC_BLOCK, IC_EXIT, IC_KICK, IC_SEND, IC_CROWN, IC_INFO, IC_EDIT, IC_WARN, IC_CLOSE, IC_CHAT, IC_CHAT_OFF, IC_BAN, IC_MIC, IC_MIC_OFF };
static void icon(ImDrawList *dl, int k, float cx, float cy, float size, ImU32 col) {
    float u = size / 24, t = 2.0f * u * g_s;
    auto Q = [&](float x, float y) { return P(cx + (x - 12) * u, cy + (y - 12) * u); };
    auto L = [&](float x0, float y0, float x1, float y1) { dl->AddLine(Q(x0, y0), Q(x1, y1), col, t); };
    switch (k) {
    case IC_PLAY: dl->AddTriangleFilled(Q(7, 4), Q(20, 12), Q(7, 20), col); break;
    case IC_FOLDER: {
        ImVec2 p[] = {Q(3, 6), Q(9, 6), Q(11, 8), Q(21, 8), Q(21, 19), Q(3, 19)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case IC_UP_ARROW: L(12, 16, 12, 4), L(7, 9, 12, 4), L(17, 9, 12, 4), L(4, 20, 20, 20); break;
    case IC_DOWN_ARROW: L(12, 4, 12, 16), L(7, 11, 12, 16), L(17, 11, 12, 16), L(4, 20, 20, 20); break;
    case IC_CHECK: L(5, 12, 10, 17), L(10, 17, 19, 7); break;
    case IC_CHEV_UP: L(6, 15, 12, 9), L(12, 9, 18, 15); break;
    case IC_CHEV_DOWN: L(6, 9, 12, 15), L(12, 15, 18, 9); break;
    case IC_TRASH: L(4, 7, 20, 7), L(9, 7, 9, 4), L(9, 4, 15, 4), L(15, 4, 15, 7), L(6, 7, 7, 20), L(7, 20, 17, 20),
                   L(17, 20, 18, 7); break;
    case IC_LAYERS: {
        ImVec2 a[] = {Q(12, 3), Q(21, 8), Q(12, 13), Q(3, 8)};
        dl->AddPolyline(a, 4, col, ImDrawFlags_Closed, t);
        L(3, 13, 12, 18), L(12, 18, 21, 13);
        break;
    }
    case IC_SAVE: {
        ImVec2 a[] = {Q(5, 3), Q(16, 3), Q(19, 6), Q(19, 21), Q(5, 21)};
        dl->AddPolyline(a, 5, col, ImDrawFlags_Closed, t);
        L(8, 3, 8, 9), L(8, 9, 16, 9), L(16, 9, 16, 3);
        break;
    }
    case IC_RESTORE:
        dl->PathArcTo(Q(12, 12), 8 * u * g_s, 3.14159f * 1.15f, 3.14159f * 2.95f, 20);
        dl->PathStroke(col, 0, t);
        L(4, 4, 4, 8), L(4, 8, 8, 8);
        break;
    case IC_GLOBE:
        dl->AddCircle(Q(12, 12), 9 * u * g_s, col, 24, t);
        dl->AddEllipse(Q(12, 12), ImVec2(4 * u * g_s, 9 * u * g_s), col, 0, 24, t);
        L(3, 12, 21, 12);
        break;
    case IC_GAMEPAD: {
        ImVec2 p[] = {Q(4, 9), Q(20, 9), Q(21, 15), Q(18, 20), Q(15, 19), Q(13, 14), Q(11, 14), Q(9, 19), Q(6, 20), Q(3, 15)};
        dl->AddPolyline(p, 10, col, ImDrawFlags_Closed, t);
        L(6, 12, 10, 12); L(8, 10, 8, 14);
        dl->AddCircleFilled(Q(15, 12), 1.2f * u * g_s, col);
        dl->AddCircleFilled(Q(18, 12), 1.2f * u * g_s, col);
        break;
    }
    case IC_PLUS:
        L(12, 5, 12, 19); L(5, 12, 19, 12);
        break;
    case IC_REFRESH:
        dl->PathArcTo(Q(12, 12), 7.5f * u * g_s, 0.35f, 3.14159f * 1.78f, 20);
        dl->PathStroke(col, 0, t);
        L(17.5f, 4, 18.2f, 8.8f); L(13.5f, 8.2f, 18.2f, 8.8f);
        break;
    case IC_FILTER: {
        ImVec2 p[] = {Q(3, 5), Q(21, 5), Q(14, 13), Q(14, 19.5f), Q(10, 17.5f), Q(10, 13)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case IC_USERS:
        dl->AddCircle(Q(9.5f, 8.5f), 3.3f * u * g_s, col, 18, t);
        dl->PathArcTo(Q(9.5f, 20.5f), 6.2f * u * g_s, 3.14159f * 1.12f, 3.14159f * 1.88f, 16);
        dl->PathStroke(col, 0, t);
        dl->AddCircle(Q(16.5f, 9.5f), 2.5f * u * g_s, col, 16, t);
        dl->PathArcTo(Q(16.5f, 19.5f), 4.6f * u * g_s, 3.14159f * 1.25f, 3.14159f * 1.88f, 12);
        dl->PathStroke(col, 0, t);
        break;
    case IC_LOCK:
        dl->AddRect(Q(5.5f, 11), Q(18.5f, 20.5f), col, 2.2f * u * g_s, 0, t);
        dl->PathArcTo(Q(12, 11), 4.0f * u * g_s, 3.14159f, 3.14159f * 2.0f, 16);
        dl->PathStroke(col, 0, t);
        dl->AddCircleFilled(Q(12, 15.6f), 1.3f * u * g_s, col);
        break;
    case IC_JOIN:
        L(14, 4, 20, 4); L(20, 4, 20, 20); L(20, 20, 14, 20);
        L(4, 12, 15, 12); L(11, 8, 15, 12); L(11, 16, 15, 12);
        break;
    case IC_FLAG:
        L(6, 4, 6, 20.5f);
        L(6, 5, 18.5f, 5); L(18.5f, 5, 15.5f, 9.2f); L(15.5f, 9.2f, 18.5f, 13.5f); L(18.5f, 13.5f, 6, 13.5f);
        break;
    case IC_CHEV_LEFT: L(15, 6, 9, 12); L(9, 12, 15, 18); break;
    case IC_CHEV_RIGHT: L(9, 6, 15, 12); L(15, 12, 9, 18); break;
    case IC_COPY:
        dl->AddRect(Q(9, 9), Q(19.5f, 19.5f), col, 2.0f * u * g_s, 0, t);
        L(15, 9, 15, 5); L(15, 5, 5, 5); L(5, 5, 5, 15); L(5, 15, 9, 15);
        break;
    case IC_BLOCK: {
        float bt = 1.85f * u * g_s;
        dl->AddCircle(Q(12, 12), 8.2f * u * g_s, col, 28, bt);
        dl->AddLine(Q(6.4f, 6.4f), Q(17.6f, 17.6f), col, bt);
        break;
    }
    case IC_EXIT:
        L(10, 4, 4, 4); L(4, 4, 4, 20); L(4, 20, 10, 20);
        L(9, 12, 20, 12); L(16, 8, 20, 12); L(16, 16, 20, 12);
        break;
    case IC_KICK:
        dl->AddCircle(Q(9.5f, 8.5f), 3.3f * u * g_s, col, 18, t);
        dl->PathArcTo(Q(9.5f, 20.5f), 6.2f * u * g_s, 3.14159f * 1.12f, 3.14159f * 1.88f, 16);
        dl->PathStroke(col, 0, t);
        L(16, 12, 21, 12);
        break;
    case IC_SEND: {
        ImVec2 p[] = {Q(3, 11), Q(21, 3), Q(14, 21), Q(11, 13)};
        dl->AddPolyline(p, 4, col, ImDrawFlags_Closed, t);
        L(11, 13, 21, 3);
        break;
    }
    case IC_CROWN: {
        float ct = 1.85f * u * g_s;
        ImVec2 p[] = {Q(3.5f, 16.5f), Q(4.8f, 7.2f), Q(9.3f, 11.8f), Q(12, 5.2f), Q(14.7f, 11.8f), Q(19.2f, 7.2f), Q(20.5f, 16.5f)};
        dl->AddPolyline(p, 7, col, ImDrawFlags_Closed, ct);
        dl->AddLine(Q(4.2f, 20.5f), Q(19.8f, 20.5f), col, ct);
        break;
    }
    case IC_INFO: {
        ImVec2 p0 = P(cx, cy);
        ImVec2 ic = ImVec2(floorf(p0.x) + 0.5f, floorf(p0.y) + 0.5f);
        float r = floorf(size * 0.43f * g_s) + 0.5f;
        float sw = fmaxf(1.3f, size * 0.09f * g_s);
        float hw = fmaxf(0.85f, r * 0.145f);
        dl->AddCircle(ic, r, col, 32, sw);
        dl->AddCircleFilled(ImVec2(ic.x, ic.y - r * 0.42f), fmaxf(1.1f, r * 0.165f), col, 16);
        dl->AddRectFilled(ImVec2(ic.x - hw, ic.y - r * 0.12f),
                          ImVec2(ic.x + hw, ic.y + r * 0.55f), col, hw);
        break;
    }
    case IC_EDIT: {
        ImVec2 p[] = {Q(16.5f, 4), Q(20, 7.5f), Q(8.5f, 19), Q(4.5f, 19.5f), Q(5, 15.5f)};
        dl->AddPolyline(p, 5, col, ImDrawFlags_Closed, t);
        L(14, 6.5f, 17.5f, 10);
        break;
    }
    case IC_WARN: {
        ImVec2 p[] = {Q(12, 3.8f), Q(21, 19.5f), Q(3, 19.5f)};
        dl->AddPolyline(p, 3, col, ImDrawFlags_Closed, t);
        L(12, 9.5f, 12, 14.2f);
        dl->AddCircleFilled(Q(12, 16.8f), 1.05f * u * g_s, col);
        break;
    }
    case IC_CLOSE:
        L(6, 6, 18, 18); L(18, 6, 6, 18);
        break;
    case IC_CHAT: {
        float ct = 1.8f * u * g_s;
        ImVec2 p[] = {Q(3.5f, 4.5f), Q(20.5f, 4.5f), Q(20.5f, 16.2f), Q(10.5f, 16.2f), Q(6.2f, 20.2f), Q(6.2f, 16.2f), Q(3.5f, 16.2f)};
        dl->AddPolyline(p, 7, col, ImDrawFlags_Closed, ct);
        dl->AddLine(Q(8.0f, 8.6f), Q(16.0f, 8.6f), col, 1.55f * u * g_s);
        dl->AddLine(Q(8.0f, 12.4f), Q(13.5f, 12.4f), col, 1.55f * u * g_s);
        break;
    }
    case IC_CHAT_OFF: {
        float ct = 1.8f * u * g_s;
        ImVec2 p[] = {Q(3.5f, 4.5f), Q(20.5f, 4.5f), Q(20.5f, 16.2f), Q(10.5f, 16.2f), Q(6.2f, 20.2f), Q(6.2f, 16.2f), Q(3.5f, 16.2f)};
        dl->AddPolyline(p, 7, col, ImDrawFlags_Closed, ct);
        dl->AddLine(Q(8.0f, 8.6f), Q(16.0f, 8.6f), col, 1.55f * u * g_s);
        dl->AddLine(Q(8.0f, 12.4f), Q(13.5f, 12.4f), col, 1.55f * u * g_s);
        dl->AddLine(Q(3.5f, 3.5f), Q(20.5f, 20.5f), col, 1.9f * u * g_s);
        break;
    }
    case IC_BAN: {
        float bt = 1.85f * u * g_s;
        ImVec2 p[] = {Q(12, 2.8f), Q(20.4f, 6.2f), Q(19.6f, 13.8f), Q(12, 21.2f), Q(4.4f, 13.8f), Q(3.6f, 6.2f)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, bt);
        dl->AddLine(Q(9.0f, 9.0f), Q(15.0f, 15.0f), col, 1.6f * u * g_s);
        dl->AddLine(Q(15.0f, 9.0f), Q(9.0f, 15.0f), col, 1.6f * u * g_s);
        break;
    }
    case IC_MIC: {
        float mt = 1.8f * u * g_s;
        dl->AddRect(Q(9.0f, 3.0f), Q(15.0f, 13.0f), col, 3.0f * u * g_s, 0, mt);
        dl->PathArcTo(Q(12.0f, 11.5f), 5.6f * u * g_s, 0.0f, 3.14159f, 16);
        dl->PathStroke(col, 0, mt);
        dl->AddLine(Q(12.0f, 17.1f), Q(12.0f, 20.5f), col, mt);
        dl->AddLine(Q(8.5f, 20.5f), Q(15.5f, 20.5f), col, mt);
        break;
    }
    case IC_MIC_OFF: {
        float mt = 1.8f * u * g_s;
        dl->AddRect(Q(9.0f, 3.0f), Q(15.0f, 13.0f), col, 3.0f * u * g_s, 0, mt);
        dl->PathArcTo(Q(12.0f, 11.5f), 5.6f * u * g_s, 0.0f, 3.14159f, 16);
        dl->PathStroke(col, 0, mt);
        dl->AddLine(Q(12.0f, 17.1f), Q(12.0f, 20.5f), col, mt);
        dl->AddLine(Q(8.5f, 20.5f), Q(15.5f, 20.5f), col, mt);
        dl->AddLine(Q(4.2f, 4.2f), Q(19.8f, 19.8f), col, mt);
        break;
    }
    }
}
// Shared Victor mark for the launcher and F1 menu.
static void logo(ImDrawList *dl, float x, float y, float size) {
    victor_mark(dl, P(x, y), size * g_s);
}

// A button. kind: primary (coral), secondary (glass), ghost (text), tab. w <= 0: as wide as its text. True when pressed.
enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST, BTN_DANGER };
static bool button(const char *id, const char *label, float x, float y, float w, float h, int kind, bool enabled = true,
                   int ic = IC_NONE, ImFont *f = NULL, float fs = 15, bool default_focus = false) {
    if (!f) f = F_LABEL;
    float isz = fs * 1.15f, pad = h * 0.42f, tw = text_size(f, fs, label).x, gap = (ic && label && *label) ? isz * 0.55f : 0;
    if (w <= 0) w = tw + 2 * pad + (ic ? isz + gap : 0);
    ImGui::SetCursorScreenPos(P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    if (default_focus) ImGui::SetItemDefaultFocus();
    bool hot = enabled && item_hot();
    ImGui::EndDisabled();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = fminf(9, h * 0.2f);
    ImU32 fg = C_TEXT;
    if (!enabled && kind == BTN_GHOST) {
        fg = IM_COL32(185, 174, 204, 70);  // (an arrow with nowhere to go: just faded)
    } else if (!enabled) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 14), r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 30), r * g_s, 0, 1.2f * g_s);
        fg = C_MUTED;
    } else if (kind == BTN_PRIMARY) {
        dl->AddRectFilled(P(x, y + 3), P(x + w, y + h + 3), IM_COL32(142, 55, 67, 255), r * g_s);
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? C_CORAL_HI : C_CORAL, r * g_s);
        fg = C_INK;
    } else if (kind == BTN_SECONDARY || kind == BTN_DANGER) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 255, 255, 34) : C_GLASS, r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), kind == BTN_DANGER ? IM_COL32(255, 138, 112, hot ? 200 : 120)
                                              : IM_COL32(255, 255, 255, hot ? 90 : 42), r * g_s, 0, 1.2f * g_s);
        if (kind == BTN_DANGER) fg = C_RED;
    } else {
        if (hot) dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 22), r * g_s);
        fg = hot ? C_TEXT : C_SOFT;
    }
    float cx = x + (w - tw - (ic ? isz + gap : 0)) / 2, th = text_size(f, fs, label).y;
    ImU32 ic_col = (ic == IC_CHECK && enabled && kind != BTN_PRIMARY) ? C_GREEN : fg;
    if (ic) icon(dl, ic, cx + isz / 2, y + h / 2, isz, ic_col), cx += isz + gap;
    text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
    return pressed;
}
// an on / off switch (a button: A / click flips it)
static bool toggle(const char *id, bool *v, float x, float y) {
    float w = 54, h = 30;
    ImGui::SetCursorScreenPos(P(x, y));
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    bool hot = item_hot();
    if (pressed) *v = !*v;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(P(x, y), P(x + w, y + h), *v ? IM_COL32(63, 191, 127, 255) : IM_COL32(255, 255, 255, hot ? 70 : 46),
                      h / 2 * g_s);
    float kx = *v ? x + w - h / 2 : x + h / 2;
    dl->AddCircleFilled(P(kx, y + h / 2), (h / 2 - 3) * g_s, *v ? IM_COL32(255, 255, 255, 255) : C_SOFT);
    return pressed;
}

// Sunset over the lake. The focal point follows the right side on wide screens.
static void draw_art(ImDrawList *dl, ImVec2 o, ImVec2 ds) {
    float k = ds.y / 720.f, right = ds.x / k;
    auto A = [&](float x, float y) { return ImVec2(o.x + (right - 1280 + x) * k, o.y + y * k); };
    auto band = [&](float a, float b, ImU32 top, ImU32 bottom) {
        dl->AddRectFilledMultiColor(ImVec2(o.x, o.y + a*k), A(1280, b), top, top, bottom, bottom);
    };
    const ImU32 sky = IM_COL32(40, 32, 73, 255), rose = IM_COL32(200, 88, 114, 255);
    const ImU32 peach = IM_COL32(255, 172, 119, 255), pine = IM_COL32(29, 25, 52, 255);
    band(0, 300, sky, rose);
    band(300, 453, rose, peach);
    band(453, 720, IM_COL32(165, 84, 117, 255), pine);
    for (int i = 1; i < 56; ++i) {
        float x = 550 + i * 131 % 720, y = 74 + i * i * 13 % 147;
        dl->AddCircleFilled(A(x, y), (i % 4 ? .8f : 1.4f)*k, IM_COL32(255, 226, 196, 160), 6);
    }
    for (int i = 6; i > 0; --i)
        dl->AddCircleFilled(A(1004, 297), (100 + 18*i)*k, IM_COL32(255, 157, 95, 13), 80);
    dl->AddCircleFilled(A(1004, 297), 100*k, IM_COL32(255, 220, 161, 255), 96);
    for (int i = 0; i < 5; ++i) {
        float x = 850 + i*30, y = 193 - i*5 + (i%3)*11;
        dl->AddLine(A(x-7, y-3), A(x, y), pine, 1.6f*k);
        dl->AddLine(A(x, y), A(x+6, y-5), pine, 1.6f*k);
    }
    auto ridge = [&](const ImVec2 *points, int count, float base, ImU32 color) {
        for (int i = 1; i < count; ++i) {
            ImVec2 l = points[i-1], r = points[i];
            dl->AddQuadFilled(A(l.x, l.y), A(r.x, r.y), A(r.x, base), A(l.x, base), color);
        }
    };
    const ImVec2 far_hills[] = {{0,380},{618,293},{710,355},{790,321},{860,378},{920,350},{973,371},
                                {1070,298},{1103,326},{1140,305},{1188,350},{1280,290}};
    ridge(far_hills, IM_ARRAYSIZE(far_hills), 453, IM_COL32(153, 74, 105, 255));
    dl->AddTriangleFilled(A(1070,298), A(973,371), A(1048,338), IM_COL32(255, 157, 130, 255));
    const ImVec2 near_hills[] = {{0,365},{637,319},{720,358},{812,277},{832,300},{844,296},{899,365},
                                 {950,394},{1025,425},{1098,396},{1160,391},{1280,325}};
    ridge(near_hills, IM_ARRAYSIZE(near_hills), 453, IM_COL32(87, 54, 92, 255));
    dl->AddTriangleFilled(A(812,277), A(720,358), A(793,322), IM_COL32(220, 109, 117, 255));
    for (int i = 0; i < 45; ++i) {
        float y = 456 + i * 4.5f, x = 1004 + i * 79 % 91 - 45, w = 8 + i * 23 % 54;
        dl->AddLine(A(x-w, y), A(x+w, y), IM_COL32(255, 192, 141, 185 - i*4), k*(1+i%3));
    }
    auto cedar = [&](float x, float y, float h) {
        dl->AddLine(A(x,y), A(x,y-h*.82f), pine, h*.035f*k);
        for (int j = 0; j < 5; ++j) {
            float w = h*(.083f+.025f*j), t = y-h+j*.136f*h;
            dl->AddTriangleFilled(A(x,t), A(x+w,t+h*.32f), A(x-w,t+h*.32f), pine);
        }
    };
    const ImVec2 shore[] = {{0,395},{622,375},{740,421},{824,481},{916,524},{981,566},
                            {1080,547},{1172,488},{1280,465}};
    ridge(shore, IM_ARRAYSIZE(shore), 720, pine);
    for (int i = 0; i < 22; ++i) {
        cedar(1280-i*9, 472+i*4, 40+(i*71%83)*(22-i)/15.f);
        cedar(675+i*10, 406+i*5, 40+(i*47%73)*(22-i)/13.f);
    }
    cedar(1220, 520, 257);
    cedar(1166, 538, 172);
    cedar(746, 451, 154);
}

static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip / :aspect)
static bool g_video_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:video - the recommended video settings question)
static bool begin_question(const char *id, float s) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.085f, 0.074f, 0.145f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.54f, 0.44f, 0.5f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    if (open) ImGui::SetWindowFontScale(1.25f);
    return open;
}
// Record a notice only after ImGui displays it. Keep this outside the shader
// cache so clearing cached data does not re-open a dismissed notice.
static bool notice_seen(const std::string &path, const std::string &tag) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char value[256] = {};
    size_t n = fread(value, 1, sizeof value, f);
    fclose(f);
    return std::string(value, n) == VICTOR_REPOSITORY "\n" + tag;
}

static void remember_notice(const std::string &path, const std::string &tag) {
    FILE *f = fopen(path.c_str(), "wb");
    if (f) {
        bool ok = fprintf(f, "%s\n%s", VICTOR_REPOSITORY, tag.c_str()) > 0;
        if (!fclose(f) && ok) return;
    }
    fprintf(stderr, "[update] unable to save the notification receipt\n");
}

static void release_notice(const std::string &tag, float s, bool available) {
    if (tag.empty()) return;
    static std::string checked, recorded;
    static bool pending;
    static const std::string path = std::string(rt_data_root()) + "/victor-update-seen.txt";
    const char *id = "##victorRelease";
    if (checked != tag) {
        checked = tag;
        pending = !notice_seen(path, tag);
    }
    if (pending && available && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        ImGui::OpenPopup(id);
    if (!ImGui::IsPopupOpen(id) || !begin_question(id, s)) return;
    pending = false;
    if (recorded != tag) {
        remember_notice(path, tag);
        recorded = tag;
    }
    ImVec2 pos = ImGui::GetCursorScreenPos();
    victor_mark(ImGui::GetWindowDrawList(), pos, 48*s);
    ImGui::Dummy(ImVec2(62*s, 48*s));
    ImGui::SameLine();
    ImGui::PushFont(F_H1);
    ImGui::TextColored(ImVec4(1, .73f, .56f, 1), "%s", "New update available");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 12*s));
    ImGui::Text("Installed   %s       Available   %s", LARECOMP_VERSION, tag.c_str());
    ImGui::Spacing();
    ImGui::TextWrapped("%s", "See what changed and download the new version from GitHub. You can also use the link at the bottom of the launcher later.");
    ImGui::Dummy(ImVec2(0, 20*s));
    float w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * .5f;
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.62f,.22f,.28f,1));
    if (ImGui::Button("View release", ImVec2(w, 54*s))) {
        SDL_OpenURL((RELEASE_PAGE + tag).c_str());
        ImGui::CloseCurrentPopup();
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::Button("Later", ImVec2(w, 54*s)) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    ImGui::SetItemDefaultFocus();
    ImGui::EndPopup();
}

static bool aspect_prompt(float s) {
    bool done = false;
    if (begin_question("##aspect", s)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted("How would you like to play?");
        ImGui::Spacing();
        ImGui::TextDisabled("%s", "You can change this any time in Settings.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        float bw = 300 * s, gap = 20 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Authentic 16:9", ImVec2(bw, 44 * s))) pick = ASPECT_ORIGINAL;
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Unlocked (ultrawide)", ImVec2(bw, 44 * s))) pick = ASPECT_UNLOCKED;
        if (pick >= 0) {
            g_settings.aspect = pick;
            g_settings.aspect_asked = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::EndPopup();
    }
    return done;
}
// ---- first PLAY with a settings file from before the recommendation: offer this PC's video settings (settings.c
// settings_video_recommend). Either answer is kept (video_recommended = done): asked once.
static const char *res_label(int m) {
    static char b[2][24];
    static int k;
    char *o = b[k ^= 1];
    const char *n = settings_res_name(m);
    if (!strcmp(n, "match")) snprintf(o, 24, "%s", "the window's");
    else snprintf(o, 24, "%s", n);
    return o;
}
static bool video_prompt(float s) {
    bool done = false;
    if (begin_question("##videorec", s)) {
        const VideoRec *r = &g_video_rec;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted("Recommended video settings for your PC");
        ImGui::Spacing();
        ImGui::TextDisabled("%s (%s %s)", r->gpu, "profile", video_profile_name(r->profile));
        ImGui::Spacing();
        auto fps_text = [](bool fps60, bool lock) {
            return !fps60 ? "30 fps" : lock ? "60 fps (stays at 60)"
                                            : "60 fps (drops to 30 when needed)";
        };
        ImGui::Text("%s  %s %s, %s", "Recommended:", "resolution", res_label(r->res_mode),
                    fps_text(r->fps60, r->fps60));
        ImGui::TextDisabled("%s  %s %s, %s", "Now:", "resolution", res_label(g_settings.res_mode),
                            fps_text(g_settings.fps60, g_settings.fps60_lock));
        ImGui::Spacing();
        ImGui::TextDisabled("%s", "You can change this any time in Settings.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        float bw = 300 * s, gap = 20 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Use the recommended", ImVec2(bw, 44 * s))) pick = 1;
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Keep mine", ImVec2(bw, 44 * s))) pick = 0;
        if (pick >= 0) {
            if (pick) settings_video_apply_recommended();
            fprintf(stderr, "[launcher] recommended video settings %s\n", pick ? "applied" : "declined");
            g_settings.video_rec = VREC_DONE;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::EndPopup();
    }
    return done;
}
static bool menu_tip(float s) {
    bool go = false;
    if (begin_question("##menutip", s)) {
        // the controller's home button first (what players reach for: the PS button on a DualSense), the combo second
        static const char *const home_en[] = {"Home button", "Xbox button", "PlayStation button"};  // (bind_label_family)
        static const char *const pad[] = {"Minus + Plus", "View + Menu", "Create + Options"};
        int fam = bind_label_family() % 3;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted("PokeLA-Victor has its own menu for settings: F1 (or Minus+Plus on a controller).");
        ImGui::Spacing();
        ImGui::Text("Open it in game with F1 or Esc, or on a controller with the %s (or %s together).", home_en[fam], pad[fam]);
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("OK", ImVec2(180 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// Full screen or a window? Asked at every PLAY (2026-11-19: the game always went full screen, and the start screen's
// picture stayed in a corner of the black full screen while the game booted), until "Don't ask again" - then the
// choice stays (fullscreen in larecomp.ini; F1 > Video changes it, Alt+Enter too). The window takes the choice here,
// before the game starts, so the switch happens once.
static bool screen_prompt(float s) {
    bool go = false;
    if (begin_question("##screenmode", s)) {
        static bool dont_ask;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted("How do you want to play?");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 10 * s));
        float bw = 200 * s, gap = 16 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        if (g_settings.fullscreen) ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Full screen", ImVec2(bw, 48 * s))) pick = 1;
        ImGui::SameLine(0, gap);
        if (!g_settings.fullscreen) ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Window", ImVec2(bw, 48 * s))) pick = 0;
        ImGui::Dummy(ImVec2(0, 8 * s));
        ImGui::Checkbox("Don't ask again (F1 > Video changes it)", &dont_ask);
        if (pick >= 0) {
            g_settings.fullscreen = pick;
            g_settings.screen_mode_set = dont_ask;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL, confirm / back as the Controls
// tab's Confirm button says (pad_nav.h: the game's layout, or the controller's convention); d-pad / left stick move;
// L / R change pages. (ImGui's own SDL gamepad handling is switched off.)
static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
}
// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        ImGuiKey k = ui_pad_key(e.gbutton.which, e.gbutton.button, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only): pressed past half
        // way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

// "Save logs to...": the logs (PokeLA-Victor.log, its backups, play.log), larecomp.ini and the newest crash report copied
// into a folder the player picks (the Desktop, say), so sending them is easy - on Linux the data folder is hidden
// (~/.local/share/plarecomp). The copy goes into <folder>/PokeLA-Victor-logs-<date>; the result shows on the bottom bar.
static std::string g_logs_saved;  // (the bottom bar's note: where they went, or that it failed)
static bool copy_one(const std::string &from, const std::string &to) {
    FILE *in = fopen(from.c_str(), "rb");
    if (!in) return false;
    FILE *out = fopen(to.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    char buf[1 << 16];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, n, out) == n;
    fclose(in);
    ok &= fclose(out) == 0;
    return ok;
}
static void SDLCALL picked_logs_dir(void *, const char *const *list, int) {
    if (!list || !list[0]) return;
    char when[32];
    time_t now = time(NULL);
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", localtime(&now));
    std::string dst = std::string(list[0]) + "/PokeLA-Victor-logs-" + when;
    std::string root = rt_data_root();
    int copied = 0;
    if (SDL_CreateDirectory(dst.c_str())) {
        if (copy_one(root + "/larecomp.ini", dst + "/larecomp.ini")) copied++;
        std::string newest_report;
        int nfiles = 0;
        char **names = SDL_GlobDirectory((root + "/logs").c_str(), NULL, 0, &nfiles);
        for (int i = 0; names && i < nfiles; i++) {
            std::string nm = names[i];
            if (nm.size() > 4 && nm.compare(nm.size() - 4, 4, ".log") == 0 && nm.find('/') == std::string::npos)
                copied += copy_one(root + "/logs/" + nm, dst + "/" + nm);
            else if (nm.rfind("report-", 0) == 0 && nm.find('/') == std::string::npos && nm > newest_report)
                newest_report = nm;
        }
        SDL_free(names);
        if (!newest_report.empty()) {  // (the newest crash report's files, in their own folder)
            std::string rd = dst + "/" + newest_report;
            SDL_CreateDirectory(rd.c_str());
            int nr = 0;
            char **rn = SDL_GlobDirectory((root + "/logs/" + newest_report).c_str(), NULL, 0, &nr);
            for (int i = 0; rn && i < nr; i++) copied += copy_one(root + "/logs/" + newest_report + "/" + rn[i], rd + "/" + rn[i]);
            SDL_free(rn);
        }
    }
    g_logs_saved = copied ? std::string("Logs saved to ") + dst
                          : std::string("Couldn't save the logs to ") + list[0];
    if (copied) reveal_folder(dst);
}

// Settings' first tab, on the start screen only: the set-up game files (size, delete) and the player's own Switch
// fonts (import / back to the substitute)
static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
static void prelaunch_tab(float sc) {
    const ImVec4 gold(1.0f, 0.54f, 0.44f, 1);
    auto heading = [&](const char *t) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(gold, "%s", t);
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();
    };
    heading("Game files");
    static double gb = -1;
    if (gb < 0) gb = rt_game_files_size(g_root.c_str()) / 1e9;
    if (ImGui::Button("Open the folder")) reveal_folder(g_root);
    ImGui::SameLine();
    static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
    if (ImGui::Button("Delete game files") || shot_del)
        ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (ImGui::BeginPopupModal("##delfiles", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", "Are you sure?");
        ImGui::PopFont();
        ImGui::Text("This deletes PokeLA-Victor's copy of the game files (%.1f GB).", gb);
        ImGui::TextDisabled("%s", "Saves, mods and settings are kept. Your own game files aren't touched.");
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Dev checkout: this is %s", where.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(220 * sc, 0))) {
            bool ok = rt_remove_game_files(g_root.c_str());  // (runtime/paths.c: only what the extraction made)
            set_job(ok ? "Game files deleted." : "Could not delete the game files (not in PokeLA-Victor's data folder?).", !ok);
            g_files_deleted = true, gb = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Game font");
    import_fonts();
    bool fs = have_font(FONT_STD, 4), fe = have_font(FONT_EXT, 2);
    ImGui::Text("Text: %s    Button icons: %s",
                fs ? "Nintendo font (imported)" : "substitute",
                fe ? "imported" : "substitute");
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", "Fonts aren't included. For the original look, import your own copies of: "
                                 "nintendo_udsg-r_std_003.bfttf (text) and nintendo_ext_003.bfttf (button icons). "
                                 ".ttf versions with the same names work too.");
    ImGui::PopTextWrapPos();
    if (!g_font_msg.empty()) ImGui::Text("%s", g_font_msg.c_str());
    static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
    if (ImGui::Button("Import fonts")) SDL_ShowOpenFileDialog(picked_fonts, NULL, g_launcher_win, font_f, 1, NULL, true);
    if (fs || fe) {
        ImGui::SameLine();
        if (ImGui::Button("Use substitute font")) remove_fonts();
    }
}

// ---- the pages
enum Tab { TAB_PLAY, TAB_MODS, TAB_ONLINE, TAB_SAVES, TAB_SETTINGS, TAB_ABOUT, N_TABS };
static int g_tab = TAB_PLAY;
static bool g_changing_folder;  // Play page: "Change game folder" pressed on a set-up copy
static bool g_focus_play;       // put the controller's cursor on PLAY (opening, back from a page)

// a status line's kind for the bottom bar
struct Status { ImU32 dot; std::string text; };

static void page_title(ImDrawList *dl, float x, float y, const char *kicker, const char *title) {
    if (kicker && *kicker) {
        dl->AddRectFilled(P(x, y+6), P(x+22, y+9), C_CORAL);
        text(dl, F_SMALL, 13, x+32, y, C_LILAC, kicker);
        y += 24;
    }
    text(dl, F_H1, 46, x, y, C_TEXT, title);
}

// chips under the Play page's title: version, mods on, the save's date
static float chip(ImDrawList *dl, float x, float y, int ic, const std::string &t) {
    float tw = text_size(F_BODY, 14, t.c_str()).x, w = tw + 30 + 22, h = 34;
    dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 18), h / 2 * g_s);
    dl->AddRect(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 32), h / 2 * g_s, 0, 1.2f * g_s);
    icon(dl, ic, x + 22, y + h / 2, 16, C_LILAC);
    text(dl, F_BODY, 14, x + 36, y + (h - text_size(F_BODY, 14, t.c_str()).y) / 2, C_TEXT, t.c_str());
    return w;
}

static int mods_on_count(void) {
    int n = 0;
    for (auto &m : g_mods) n += m.on;
    return n;
}

extern "C" int input_family_of_type(int type);

static std::string active_controller_label(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (!ids || n <= 0) {
        if (ids) SDL_free(ids);
        return "Keyboard & Mouse";
    }
    const char *name = SDL_GetGamepadNameForID(ids[0]);
    int type = SDL_GetGamepadTypeForID(ids[0]);
    int fam = input_family_of_type(type);
    SDL_free(ids);
    const char *fam_str = fam == 2 ? "PlayStation" : fam == 1 ? "Xbox" : "Nintendo Switch";
    if (name && *name) {
        std::string nstr = name;
        if (nstr.size() > 22) nstr = nstr.substr(0, 19) + "...";
        return nstr + " (" + fam_str + ")";
    }
    return std::string(fam_str);
}

// ------------------------------------------------------------------ "Your team" (the Play page, from the player's save)
// The party read straight out of save/save_0/main (read only), re-implemented from the format as PKHeX documents it:
// the file XORed with a 0x7F-byte pad (its last 32 bytes a SHA-256, not checked), then blocks of u32 key + type
// (+ size) + data, each XORed by a xorshift32 stream seeded by its key. The party is block 0x3AA1A9AD: 6 slots of
// 0x1E0, each a Gen 8 Pokémon (0x148 bytes LCG-encrypted from the encryption constant and shuffled in 4 blocks of
// 0x50, then the party stats, level at 0x148).
struct PartyMon { int species, form, level; bool egg, shiny; std::string name; };
static std::vector<PartyMon> g_party;
static time_t g_party_time = -1;  // (the save's time it was read for: read again when saves_scan sees a new one)

struct SaveXs {  // the blocks' xorshift32 stream: bytes LSB first, the state advanced popcount(key) times first
    uint32_t s;
    int c = 0;
    static uint32_t adv(uint32_t s) { s ^= s << 2; s ^= s >> 15; s ^= s << 13; return s; }
    explicit SaveXs(uint32_t key) : s(key) { for (int i = __builtin_popcount(key); i > 0; i--) s = adv(s); }
    uint8_t next(void) {
        uint8_t r = (uint8_t)(s >> (c * 8));
        if (c == 3) s = adv(s), c = 0;
        else c++;
        return r;
    }
    uint32_t next32(void) { uint32_t v = next(); v |= next() << 8; v |= next() << 16; return v | (uint32_t)next() << 24; }
};

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static bool party_block(std::vector<uint8_t> &p, std::vector<uint8_t> &out) {
    static const uint8_t pad[0x7F] = {
        0xA0, 0x92, 0xD1, 0x06, 0x07, 0xDB, 0x32, 0xA1, 0xAE, 0x01, 0xF5, 0xC5, 0x1E, 0x84, 0x4F, 0xE3, 0x53, 0xCA, 0x37,
        0xF4, 0xA7, 0xB0, 0x4D, 0xA0, 0x18, 0xB7, 0xC2, 0x97, 0xDA, 0x5F, 0x53, 0x2B, 0x75, 0xFA, 0x48, 0x16, 0xF8, 0xD4,
        0x8A, 0x6F, 0x61, 0x05, 0xF4, 0xE2, 0xFD, 0x04, 0xB5, 0xA3, 0x0F, 0xFC, 0x44, 0x92, 0xCB, 0x32, 0xE6, 0x1B, 0xB9,
        0xB1, 0x2E, 0x01, 0xB0, 0x56, 0x53, 0x36, 0xD2, 0xD1, 0x50, 0x3D, 0xDE, 0x5B, 0x2E, 0x0E, 0x52, 0xFD, 0xDF, 0x2F,
        0x7B, 0xCA, 0x63, 0x50, 0xA4, 0x67, 0x5D, 0x23, 0x17, 0xC0, 0x52, 0xE1, 0xA6, 0x30, 0x7C, 0x2B, 0xB6, 0x70, 0x36,
        0x5B, 0x2A, 0x27, 0x69, 0x33, 0xF5, 0x63, 0x7B, 0x36, 0x3F, 0x26, 0x9B, 0xA3, 0xED, 0x7A, 0x53, 0x00, 0xA4, 0x48,
        0xB3, 0x50, 0x9E, 0x14, 0xA0, 0x52, 0xDE, 0x7E, 0x10, 0x2B, 0x1B, 0x77, 0x6E};
    static const int width[18] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 2, 4, 8, 1, 2, 4, 8, 4, 8};  // (types 8..17: numbers)
    if (p.size() < 64) return false;
    size_t n = p.size() - 32;
    for (size_t i = 0; i < n; i++) p[i] ^= pad[i % 0x7F];
    for (size_t o = 0; o + 5 <= n;) {
        uint32_t key = rd32(&p[o]);
        o += 4;
        SaveXs x(key);
        uint8_t t = p[o++] ^ x.next();
        uint64_t size;
        if (t == 1 || t == 2) continue;  // (a bool: no data)
        if (t == 4) {  // an object
            if (o + 4 > n) return false;
            size = rd32(&p[o]) ^ x.next32(), o += 4;
        } else if (t == 5) {  // an array of numbers
            if (o + 5 > n) return false;
            uint32_t cnt = rd32(&p[o]) ^ x.next32();
            uint8_t sub = p[o + 4] ^ x.next();
            o += 5;
            if (sub >= 18 || !width[sub]) return false;
            size = (uint64_t)cnt * width[sub];
        } else if (t < 18 && width[t]) size = width[t];
        else return false;  // (a type this doesn't know: the rest can't be walked)
        if (o + size > n) return false;
        if (key == 0x3AA1A9AD) {
            out.resize(size);
            for (uint64_t i = 0; i < size; i++) out[i] = p[o + i] ^ x.next();
            return true;
        }
        o += size;
    }
    return false;
}

static void party_decrypt(uint8_t *d) {  // one slot's first 0x158 bytes, in place
    static const uint8_t pos[96] = {0, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3, 1, 0, 3, 2, 1, 1, 0, 2, 3, 1, 0,
                                    3, 2, 2, 0, 1, 3, 3, 0, 1, 2, 2, 0, 3, 1, 3, 0, 2, 1, 1, 2, 0, 3, 1, 3, 0, 2, 2, 1, 0, 3,
                                    3, 1, 0, 2, 2, 3, 0, 1, 3, 2, 0, 1, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3,
                                    1, 0, 3, 2, 1, 0};
    uint32_t ec = rd32(d), seed = ec;
    for (int i = 8; i < 0x158; i += 2) {
        if (i == 0x148) seed = ec;  // (the party stats: their own run from the same seed)
        seed = 0x41C64E6D * seed + 0x6073;
        uint16_t v = (uint16_t)(d[i] | d[i + 1] << 8) ^ (uint16_t)(seed >> 16);
        d[i] = (uint8_t)v, d[i + 1] = (uint8_t)(v >> 8);
    }
    uint8_t src[0x140];
    memcpy(src, d + 8, sizeof src);
    int sv = (int)((ec >> 13) & 31) % 24;
    for (int b = 0; b < 4; b++) memcpy(d + 8 + 0x50 * b, src + 0x50 * pos[sv * 4 + b], 0x50);
}

static int party_model(int species);
static void party_load(void) {
    g_party.clear();
    g_party_time = g_save_time;
    // (the save the game plays: LARECOMP_SAVE_DIR, as runtime/services/fs.c, else the data root's - the panel showed
    // another team than the one played when a run pointed the game at a copy)
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    std::string main_path = sd && *sd ? std::string(sd) + "/save_0/main" : std::string("save/save_0/main");
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> p, blk;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size > 0 && size < (64 << 20)) {
        p.resize(size);
        if (fread(p.data(), 1, size, f) != (size_t)size) p.clear();
    }
    fclose(f);
    if (!party_block(p, blk)) {
        if (!p.empty()) fprintf(stderr, "[launcher] team: no party in %s\n", main_path.c_str());
        return;
    }
    for (size_t i = 0; i + 0x158 <= blk.size() && i < 6 * 0x1E0; i += 0x1E0) {
        uint8_t d[0x158];
        memcpy(d, &blk[i], sizeof d);
        if (!rd32(d)) continue;  // (an empty slot)
        party_decrypt(d);
        PartyMon m;
        m.species = d[8] | d[9] << 8, m.form = d[0x24], m.level = d[0x148];
        m.egg = rd32(d + 0x8C) >> 30 & 1;
        uint32_t pid = rd32(d + 0x1C), id = rd32(d + 0x0C);
        m.shiny = ((pid >> 16) ^ (pid & 0xFFFF) ^ (id >> 16) ^ (id & 0xFFFF)) < 16;
        for (int k = 0; k < 13; k++) {  // the nickname (the species' name when not nicknamed), UTF-16 -> UTF-8
            unsigned c = d[0x58 + 2 * k] | d[0x59 + 2 * k] << 8;
            if (!c) break;
            if (c < 0x80) m.name += (char)c;
            else if (c < 0x800) m.name += (char)(0xC0 | c >> 6), m.name += (char)(0x80 | (c & 63));
            else m.name += (char)(0xE0 | c >> 12), m.name += (char)(0x80 | (c >> 6 & 63)), m.name += (char)(0x80 | (c & 63));
        }
        if (m.species <= 0 || m.species > 1025 || m.level > 100) continue;  // (not a Pokémon: a format this misreads)
        g_party.push_back(m);
    }
    fprintf(stderr, "[launcher] team: %d in the party\n", (int)g_party.size());
    for (auto &m : g_party)  // (what each card's icon is looked up by: party_icon)
        fprintf(stderr, "[launcher]   %s: species %d form %d model %d%s, level %d\n", m.egg ? "egg" : m.name.c_str(), m.species,
                m.form, party_model(m.species), m.shiny ? " shiny" : "", m.level);
}

// The icons: the game's own (pm<model>_<form>_00_00_<0|1>, 0 normal / 1 shiny), drawn from the player's romfs.bin into
// cache/party_icons/ by zaprompts --party-icons (tools/za/prompt_textures.py: ~10 s, in the background, once; never
// shipped). The model numbers are the National Dex ones up to Gen 5 and the game's own after that: Kalos in X / Y's
// development order, the later ones in theirs (matched by eye to the game's icons).
#define PARTY_ICONS "cache/party_icons"
static int party_model(int species) {
    static const short kalos[72] = {  // 650 Chespin ... 721 Volcanion
        720, 721, 722, 717, 718, 719, 723, 724, 725, 711, 712, 753, 754, 755, 706, 707, 708, 704, 705, 713, 714, 715, 728, 729,
        752, 730, 701, 733, 734, 744, 745, 746, 758, 759, 742, 743, 726, 727, 747, 748, 709, 710, 756, 757, 731, 732, 737, 738,
        739, 740, 767, 761, 741, 766, 763, 764, 765, 760, 702, 703, 735, 736, 749, 751, 716, 762, 768, 769, 770, 772, 774, 773};
    static const short later[][2] = {
        {739, 859}, {740, 860}, {767, 866}, {768, 867}, {769, 822}, {770, 823}, {778, 819}, {780, 856}, {801, 882},
        {802, 883}, {807, 888}, {808, 891}, {809, 892}, {821, 918}, {822, 919}, {823, 920}, {827, 901}, {828, 902},
        {848, 921}, {849, 922}, {850, 923}, {851, 923}, {852, 964}, {853, 965}, {876, 942}, {877, 941}, {920, 1002},
        {926, 1074}, {927, 1075}, {931, 1064}, {932, 1067}, {933, 1068}, {934, 1069}, {935, 1107}, {936, 1108},
        {937, 1109}, {942, 1076}, {943, 1077}, {951, 1042}, {952, 1043}, {957, 1104}, {958, 1105}, {959, 1106},
        {965, 1072}, {966, 1073}, {967, 1057}, {969, 1070}, {970, 1071}, {971, 1028}, {972, 1029}, {973, 1065},
        {977, 1035}, {978, 1056}, {979, 1114}, {996, 1053}, {997, 1054}, {998, 1055}, {999, 1080}, {1000, 1081}};
    if (species < 650) return species;
    if (species <= 721) return kalos[species - 650];
    for (auto &l : later)
        if (l[0] == species) return l[1];
    return -1;
}

static PlatProc g_party_icons_proc;
static void party_icons_kick(void) {  // made when missing (3 tries: cache/party_icons.tried)
    static bool asked;  // (once a start)
    char tool[1100];
    if (asked) return;
    asked = true;
    // (the game's data: the RomFS image the setup makes, else a romfs/ folder extracted by the player)
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    if (file_exists(PARTY_ICONS "/.made") || !file_exists(romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "")) ||
        !rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    int tries = 0;
    if (FILE *f = fopen(PARTY_ICONS ".tried", "rb")) tries = fscanf(f, "%d", &tries) == 1 ? tries : 0, fclose(f);
    if (tries >= 3) return;
    mkdir("cache", 0755);
    if (FILE *f = fopen(PARTY_ICONS ".tried", "wb")) fprintf(f, "%d", tries + 1), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--party-icons", PARTY_ICONS, NULL};
    g_party_icons_proc = plat_spawn(argv, PARTY_ICONS ".log", false);
    fprintf(stderr, "[launcher] team icons: %s\n", g_party_icons_proc ? "being made (" PARTY_ICONS ".log)" : "zaprompts didn't start");
}

#ifdef __APPLE__
static uint64_t party_texture(const void *rgba, int w, int h) {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:w * 4];
    return (uint64_t)(__bridge_retained void *)t;
}
#else
static uint64_t party_texture(const void *rgba, int w, int h) { return vk_imgui_texture_rgba(rgba, w, h); }
#endif

static std::vector<std::pair<std::string, uint64_t>> g_party_icons;  // (mon -> texture, 0 = none: emptied when made)
static uint64_t party_icon(const PartyMon &m) {  // 0: none (yet)
    int model = m.egg ? 0 : party_model(m.species);
    if (model < 0) return 0;
    char name[64];
    snprintf(name, sizeof name, "%d/%d/%d", model, m.form, m.shiny);
    std::string key = name;
    for (auto &l : g_party_icons)
        if (l.first == key) return l.second;
    // the form's own icon (a form number, or 11 + it for species whose base form is 11: Vivillon, Furfrou...), else
    // the base form's; the shiny one, else the normal one. An all-grey icon is the game's own placeholder ball (no art
    // for that shiny form: Zygarde's 14 / 15, a grey ball on a shiny Zygarde's card): the next one is used instead
    uint64_t tex = 0;
    for (int sh = m.shiny && !m.egg ? 1 : 0; sh >= 0 && !tex; sh--)
        for (int form : {m.egg ? 0 : m.form, m.egg ? 0 : 11 + m.form, 0, 11}) {
            snprintf(name, sizeof name, PARTY_ICONS "/pm%04d_%02d_00_00_%d.png", model, form, sh);
            SDL_Surface *s0 = file_exists(name) ? SDL_LoadPNG(name) : NULL;
            if (!s0) continue;
            if (SDL_Surface *s = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_ABGR8888)) {  // (R, G, B, A bytes)
                std::vector<uint8_t> px((size_t)s->w * s->h * 4);
                for (int y = 0; y < s->h; y++) memcpy(&px[(size_t)y * s->w * 4], (uint8_t *)s->pixels + (size_t)y * s->pitch, (size_t)s->w * 4);
                bool grey = true;
                for (size_t i = 0; i < px.size() && grey; i += 4)
                    grey = px[i + 3] < 16 || (px[i] == px[i + 1] && px[i + 1] == px[i + 2]);
                if (!grey) tex = party_texture(px.data(), s->w, s->h);
                SDL_DestroySurface(s);
            }
            SDL_DestroySurface(s0);
            if (tex) break;
        }
    g_party_icons.push_back({key, tex});
    return tex;
}

// the panel: up to six cards (icon, name, level) - drawn only with a save that has a party
static float party_panel(ImDrawList *dl, float x, float y, float w) {
    if (g_party_time != g_save_time) party_load();
    if (g_party.empty()) return 0;
    if (g_party_icons_proc && plat_proc_wait(g_party_icons_proc, false) >= 0)
        g_party_icons_proc = 0, g_party_icons.clear();  // (made: looked for again)
    text(dl, F_LABEL, 13, x, y, C_CORAL_HI, "YOUR TEAM");
    y += 26;
    float gap = 10, cw = (w - gap * 5) / 6, ch = cw + 44;
    for (size_t i = 0; i < g_party.size(); i++) {
        const PartyMon &m = g_party[i];
        float cx = x + i * (cw + gap);
        panel(dl, cx, y, cw, ch, IM_COL32(37, 32, 57, 200), m.shiny ? IM_COL32(255, 198, 143, 110) : C_LINE, 14);
        float is = cw - 30;  // (inset: the art touched the card's border)
        if (uint64_t tex = party_icon(m))
            dl->AddImage((ImTextureID)tex, P(cx + 15, y + 12), P(cx + 15 + is, y + 12 + is));
        else {  // (no icon: a ball drawn in its place)
            ImVec2 c = P(cx + cw / 2, y + 12 + is / 2);
            float r = is * 0.3f * g_s;
            dl->AddCircleFilled(c, r, IM_COL32(255, 255, 255, 30), 32);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), IM_COL32(255, 255, 255, 60), 2 * g_s);
            dl->AddCircle(c, r * 0.3f, IM_COL32(255, 255, 255, 60), 16, 2 * g_s);
        }
        if (m.shiny) {  // a five-pointed star, drawn (the start screen's font has no U+2605: it showed "?")
            ImVec2 c = P(cx + cw - 13, y + 13), pts[10];
            for (int k = 0; k < 10; k++) {
                float a = -1.5707963f + k * 0.6283185f, r = (k & 1 ? 2.6f : 6.5f) * g_s;
                pts[k] = ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r);
            }
            dl->AddConcavePolyFilled(pts, 10, C_CORAL_HI);
        }
        const char *nm = m.egg ? "Egg" : m.name.c_str();
        float nw = fminf(text_size(F_BODY, 13, nm).x, cw - 8);
        dl->PushClipRect(P(cx + 4, y), P(cx + cw - 4, y + ch), true);
        text(dl, F_BODY, 13, cx + (cw - nw) / 2, y + cw - 8, C_TEXT, nm);
        dl->PopClipRect();
        if (!m.egg) {
            char lv[24];
            snprintf(lv, sizeof lv, "Lv. %d", m.level);
            text(dl, F_LABEL, 13, cx + (cw - text_size(F_LABEL, 13, lv).x) / 2, y + cw + 12, C_LILAC, lv);
        }
    }
    return 26 + ch;
}

// ------------------------------------------------------------------ Online Multiplayer (LAN / private virtual-LAN UDP)
// Uses runtime/net_lobby.c (port 47900 broadcast/multicast + direct ephemeral UDP + Monocypher X25519/XChaCha20-Poly1305).
enum LobbyType { LOBBY_CASUAL = 0, LOBBY_PVP = 1, LOBBY_TRADE = 2 };
static int g_online_page = 0;
static const int ONLINE_PAGE_SIZE = 10;
static int g_online_filter_type = -1;     // -1 = All, else LobbyType
static int g_online_filter_vis = -1;      // -1 = All, 0 = Public, 1 = Private
static int g_online_filter_mission = 0;   // 0 = Any, 1..27 = <= mission (desc)
static int g_online_filter_rank = -1;     // -1 = Any, 0..10 = <= star rank (desc)
static char g_online_filter_level[4] = ""; // empty = Any, 1..100 = <= level cap (desc)
static char g_online_filter_id[8] = "";
static bool g_online_filter_chat = false;
static bool g_online_filter_mic = false;
static std::vector<std::string> g_online_blocked_ids;
static std::string g_online_copied_id;
static double g_online_copied_until = 0.0;
static std::string g_online_msg;
static bool g_online_msg_err = false;
static char g_online_chat_input[NET_LOBBY_CHAT_LEN + 1] = "";

static const char *online_self_name(void) {
    static char nm[16];
    if (!nm[0]) snprintf(nm, sizeof nm, "Trainer");
    return nm;
}
struct PlaTrainerProfile {
    bool has_save;
    bool eligible;
    bool in_galaxy_team;
    int party_count;
    uint32_t team_rank;
    uint32_t tid; // 6-digit display ID (ID32 % 1000000)
    uint8_t mission_num;    // 0 if unknown, 1..27 main mission
    uint8_t max_pkmn_level; // highest level across Party + Boxes
    bool save_valid;        // verified via PKHeX.Core (zaimport --verify-save)
    char save_err[160];
    uint8_t party_check[6 * 18];
    uint8_t party_check_count;
    char name[16];
};
static const char *pla_mission_title(int m) {
    static const char *const kMissions[28] = {
        "Any mission",
        "In an Unfamiliar Land",
        "The Galaxy Team's Entry Trial",
        "The Basics of Crafting",
        "Getting to Work on Research Tasks",
        "A Request from Mai",
        "Summoned by Commander Kamado",
        "The Frenzy of the Lord of the Woods",
        "Arezu's Predicament",
        "A New Mission",
        "The Lordless Island",
        "Scaling Perilous Heights",
        "The Slumbering Lord of the Tundra",
        "Disaster Looming",
        "The Trial of Lake Verity",
        "The Trial of Lake Acuity",
        "The Trial of Lake Valor",
        "Atop Mount Coronet",
        "The Counterpart",
        "A New Day Dawns",
        "The Researcher of Myths",
        "The Plate of the Lakes",
        "The Plate of Firespit Island",
        "The Plate of Moonview Arena",
        "The Plate of Snowpoint Temple",
        "The Plate of Prelude Beach",
        "Seeking the Remaining Plates",
        "The Deified Pokémon"
    };
    return (m >= 1 && m <= 27) ? kMissions[m] : "Any mission";
}
// Minimal read-only PA8 level extractor (used ONLY for Level Cap enforcement; legality & checksums run in PKHeX.Core via zaimport --verify-save).
static uint8_t pa8_read_level(const uint8_t *raw, bool is_party) {
    uint32_t ec = rd32(raw);
    if (ec == 0) return 0; // empty slot
    if (is_party) {
        // Party stats tail (0x168..0x177) uses a fresh LCG seed=ec; Stat_Level is u8 at 0x168.
        uint32_t tseed = ec * 0x41C64E6Du + 0x6073u;
        uint16_t v = (uint16_t)(raw[0x168] | (raw[0x169] << 8));
        v ^= (uint16_t)(tseed >> 16);
        uint8_t lv = (uint8_t)(v & 0xFF);
        if (lv >= 1 && lv <= 100) return lv;
    }
    // Boxed PA8 fallback: decrypt body to read EXP at 0x10 and estimate minimum possible level (never overestimates).
    uint8_t buf[0x168];
    memcpy(buf, raw, 0x168);
    uint32_t seed = ec;
    for (size_t off = 0x08; off + 2 <= 0x168; off += 2) {
        seed = seed * 0x41C64E6Du + 0x6073u;
        uint16_t v = (uint16_t)(buf[off] | (buf[off + 1] << 8));
        v ^= (uint16_t)(seed >> 16);
        buf[off] = (uint8_t)(v & 0xFF);
        buf[off + 1] = (uint8_t)(v >> 8);
    }
    static const uint8_t pos[24][4] = {
        {0,1,2,3},{0,1,3,2},{0,2,1,3},{0,3,1,2},{0,2,3,1},{0,3,2,1},
        {1,0,2,3},{1,0,3,2},{2,0,1,3},{3,0,1,2},{2,0,3,1},{3,0,2,1},
        {1,2,0,3},{1,3,0,2},{2,1,0,3},{3,1,0,2},{2,3,0,1},{3,2,0,1},
        {1,2,3,0},{1,3,2,0},{2,1,3,0},{3,1,2,0},{2,3,1,0},{3,2,1,0}
    };
    uint32_t sv = ((ec >> 13) & 0x1Fu) % 24u;
    const uint8_t *blkA = buf + 8 + (size_t)pos[sv][0] * 0x58;
    uint16_t sp = (uint16_t)(blkA[0] | (blkA[1] << 8));
    if (sp == 0) return 0;
    uint32_t exp = rd32(blkA + 0x08);
    // Conservative lower-bound level from EXP (max Slow/Fluctuating curve <= 1.25 * (lv+1)^3)
    for (uint8_t lv = 1; lv < 100; lv++) {
        uint32_t nx = (uint32_t)(lv + 1);
        uint32_t cap = (lv >= 99) ? 1640000u : (uint32_t)(nx * nx * nx * 5u / 4u + 16u);
        if (exp < cap) return lv;
    }
    return 100;
}

static bool pkhex_verify_save(const std::string &path, uint8_t max_level_cap, bool is_snapshot, char err_out[160], uint8_t *out_max_lv = NULL) {
    err_out[0] = 0;
    char tool[1024];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        fprintf(stderr, "[online] zaimport not found; failing closed\n");
        snprintf(err_out, 160, "Save verifier component is missing.");
        return false;  // fail closed: a missing verifier must never silently pass legality checks
    }
    std::string log = path + ".verify.tmp";
    char cap_str[16];
    snprintf(cap_str, sizeof cap_str, "%u", (unsigned)max_level_cap);
    const char *mode = is_snapshot ? "--verify-pkms" : "--verify-save";
    const char *argv[] = {tool, mode, path.c_str(), max_level_cap > 0 ? cap_str : NULL, NULL};
    PlatProc p = plat_spawn(argv, log.c_str(), false);
    if (!p) {
        snprintf(err_out, 160, "Could not launch save verifier.");
        return false;
    }
    int rc = -1;
    {   // Bounded wait: a crafted snapshot must not hang the verifier (and with it the calling thread) forever.
        uint64_t deadline = SDL_GetTicks() + 20000;
        while ((rc = plat_proc_wait(p, false)) < 0 && SDL_GetTicks() < deadline) SDL_Delay(50);
        if (rc < 0) {
            plat_proc_kill(p);
            remove(log.c_str());
            snprintf(err_out, 160, "Save verification timed out.");
            fprintf(stderr, "[online] save verify timed out\n");
            return false;
        }
    }
    char line[192] = "";
    if (FILE *lf = fopen(log.c_str(), "rb")) {
        size_t n = fread(line, 1, sizeof(line) - 1, lf);
        line[n] = 0;
        fclose(lf);
    }
    remove(log.c_str());
    while (char *nl = strpbrk(line, "\r\n")) *nl = 0;
    if (rc == 0 && strncmp(line, "OK", 2) == 0) {
        if (out_max_lv && line[2] == ' ') {
            int ml = atoi(line + 3);
            if (ml >= 0 && ml <= 100) *out_max_lv = (uint8_t)ml;
        }
        return true;
    }
    if (strncmp(line, "FAIL ", 5) == 0) snprintf(err_out, 160, "%s", line + 5);
    else if (strncmp(line, "error: ", 7) == 0) snprintf(err_out, 160, "%s", line + 7);
    else snprintf(err_out, 160, "Save verification failed (exit %d).", rc);
    fprintf(stderr, "[online] save verify failed: %s\n", err_out);
    return false;
}
static bool pkhex_verify_save_c(const char *path, uint8_t max_level_cap, bool is_snapshot, char err_out[160]) {
    return path && pkhex_verify_save(std::string(path), max_level_cap, is_snapshot, err_out, NULL);
}
static uint8_t g_online_save_hash[32] = {0};
static bool g_online_have_hash = false;
static bool g_play_reverify_waiting = false;
static bool g_play_reverify_approved = false;
static bool compute_file_blake2b(const std::string &path, uint8_t out[32]) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 32);
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) crypto_blake2b_update(&ctx, buf, n);
    fclose(f);
    crypto_blake2b_final(&ctx, out);
    return true;
}
static PlaTrainerProfile g_online_profile;
static bool g_online_profile_scanned = false;
static std::string g_online_save_path;  // (save_0/main: the path net_lobby verifies this client's save against)

static void online_scan_profile(void) {
    memset(&g_online_profile, 0, sizeof g_online_profile);
    g_online_profile_scanned = true;
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    std::string main_path = sd && *sd ? std::string(sd) + "/save_0/main" : std::string("save/save_0/main");
    g_online_save_path = main_path;
    net_lobby_set_save_path(main_path.c_str());  // (the in-game Online tab runs this scan too: set it even without a save)
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 64 || size >= (64 << 20)) { fclose(f); return; }
    std::vector<uint8_t> p(size);
    if (fread(p.data(), 1, size, f) != (size_t)size) { fclose(f); return; }
    fclose(f);

    static const uint8_t pad[0x7F] = {
        0xA0,0x92,0xD1,0x06,0x07,0xDB,0x32,0xA1,0xAE,0x01,0xF5,0xC5,0x1E,0x84,0x4F,0xE3,0x53,0xCA,0x37,
        0xF4,0xA7,0xB0,0x4D,0xA0,0x18,0xB7,0xC2,0x97,0xDA,0x5F,0x53,0x2B,0x75,0xFA,0x48,0x16,0xF8,0xD4,
        0x8A,0x6F,0x61,0x05,0xF4,0xE2,0xFD,0x04,0xB5,0xA3,0x0F,0xFC,0x44,0x92,0xCB,0x32,0xE6,0x1B,0xB9,
        0xB1,0x2E,0x01,0xB0,0x56,0x53,0x36,0xD2,0xD1,0x50,0x3D,0xDE,0x5B,0x2E,0x0E,0x52,0xFD,0xDF,0x2F,
        0x7B,0xCA,0x63,0x50,0xA4,0x67,0x5D,0x23,0x17,0xC0,0x52,0xE1,0xA6,0x30,0x7C,0x2B,0xB6,0x70,0x36,
        0x5B,0x2A,0x27,0x69,0x33,0xF5,0x63,0x7B,0x36,0x3F,0x26,0x9B,0xA3,0xED,0x7A,0x53,0x00,0xA4,0x48,
        0xB3,0x50,0x9E,0x14,0xA0,0x52,0xDE,0x7E,0x10,0x2B,0x1B,0x77,0x6E};
    static const int width[18] = {0,0,0,1,0,0,0,0,1,2,4,8,1,2,4,8,4,8};
    size_t n = p.size() - 32;
    for (size_t i = 0; i < n; i++) p[i] ^= pad[i % 0x7F];

    bool got_status = false;
    g_online_profile.save_valid = true;
    for (size_t o = 0; o + 5 <= n;) {
        uint32_t key = rd32(&p[o]);
        o += 4;
        SaveXs x(key);
        uint8_t t = p[o++] ^ x.next();
        if (t == 1 || t == 2) {
            if (key == 0x24C0252Du) g_online_profile.in_galaxy_team = (t == 2); // KUnlockedArea01 (FSYS_AREA_01_OPEN)
            continue;
        }
        uint64_t bsz = 0;
        if (t == 4) { if (o + 4 > n) break; bsz = rd32(&p[o]) ^ x.next32(); o += 4; }
        else if (t == 5) {
            if (o + 5 > n) break;
            uint32_t cnt = rd32(&p[o]) ^ x.next32();
            uint8_t sub = p[o + 4] ^ x.next();
            o += 5;
            if (sub >= 18 || !width[sub]) break;
            bsz = (uint64_t)cnt * width[sub];
        } else if (t < 18 && width[t]) bsz = width[t];
        else break;
        if (o + bsz > n) break;

        if (key == 0xF25C070Eu && bsz >= 0x3A) { // KMyStatus (MyStatus8a)
            std::vector<uint8_t> d(bsz);
            for (uint64_t i = 0; i < bsz; i++) d[i] = p[o + i] ^ x.next();
            uint32_t id32 = rd32(&d[0x10]);
            g_online_profile.tid = id32 % 1000000u;
            size_t j = 0;
            for (int k = 0; k < 13 && j + 4 < sizeof g_online_profile.name; k++) {
                unsigned c = d[0x20 + 2 * k] | (d[0x21 + 2 * k] << 8);
                if (!c) break;
                if (c < 0x80) g_online_profile.name[j++] = (char)c;
                else if (c < 0x800) { g_online_profile.name[j++] = (char)(0xC0 | (c >> 6)); g_online_profile.name[j++] = (char)(0x80 | (c & 63)); }
                else { g_online_profile.name[j++] = (char)(0xE0 | (c >> 12)); g_online_profile.name[j++] = (char)(0x80 | ((c >> 6) & 63)); g_online_profile.name[j++] = (char)(0x80 | (c & 63)); }
            }
            g_online_profile.name[j] = 0;
            got_status = j > 0;
        } else if (key == 0x2985FE5Du && bsz > 6 * 0x178) { // KParty (Party8a)
            std::vector<uint8_t> d(bsz);
            for (uint64_t i = 0; i < bsz; i++) d[i] = p[o + i] ^ x.next();
            g_online_profile.party_count = d[6 * 0x178];
            int pc = g_online_profile.party_count < 6 ? g_online_profile.party_count : 6;
            g_online_profile.party_check_count = 0;
            for (int si = 0; si < pc; si++) {
                uint8_t lv = pa8_read_level(&d[si * 0x178], true);
                if (lv > g_online_profile.max_pkmn_level) g_online_profile.max_pkmn_level = lv;
            }
        } else if (key == 0x47E1CEABu && bsz >= 32u * 30u * 0x168u) { // KBox (Pastures: 32x30 PA8)
            std::vector<uint8_t> d(bsz);
            for (uint64_t i = 0; i < bsz; i++) d[i] = p[o + i] ^ x.next();
            for (size_t si = 0; si < 32u * 30u; si++) {
                uint8_t lv = pa8_read_level(&d[si * 0x168], false);
                if (lv > g_online_profile.max_pkmn_level) g_online_profile.max_pkmn_level = lv;
            }
        } else if (key == 0x549B6033u && bsz >= 32) { // EventWork table (24-byte entries starting at +8)
            std::vector<uint8_t> d(bsz);
            for (uint64_t i = 0; i < bsz; i++) d[i] = p[o + i] ^ x.next();
            const uint64_t kNowQuest = 0x1CB3542E27B0AA2Aull; // FNV-1a 64-bit("now_quest")
            for (uint64_t off = 8; off + 24 <= bsz; off += 24) {
                uint64_t ek = (uint64_t)rd32(&d[off]) | ((uint64_t)rd32(&d[off + 4]) << 32);
                if (ek == kNowQuest) {
                    int64_t ev = (int64_t)((uint64_t)rd32(&d[off + 8]) | ((uint64_t)rd32(&d[off + 12]) << 32));
                    if (ev >= 1 && ev <= 27) g_online_profile.mission_num = (uint8_t)ev;
                    break;
                }
            }
        } else if (key == 0x50FE632Au && bsz >= 4) { // KExpeditionTeamRank
            uint8_t d[4];
            for (int i = 0; i < 4; i++) d[i] = p[o + i] ^ x.next();
            g_online_profile.team_rank = rd32(d);
        }
        o += bsz;
    }
    if (got_status) {
        g_online_profile.has_save = true;
        g_online_profile.eligible = g_online_profile.party_count >= 1 &&
                                    (g_online_profile.in_galaxy_team || g_online_profile.team_rank >= 1);
        net_lobby_set_save_path(main_path.c_str());
        if (g_online_profile.eligible) {
            uint8_t exact_max_lv = 0;
            g_online_profile.save_valid = pkhex_verify_save(main_path, 0, false, g_online_profile.save_err, &exact_max_lv);
            if (exact_max_lv > g_online_profile.max_pkmn_level)
                g_online_profile.max_pkmn_level = exact_max_lv;
            g_online_have_hash = g_online_profile.save_valid && compute_file_blake2b(main_path, g_online_save_hash);
        }
    }
    // =========================================================================
    // TEMPORARY LAN MULTI-INSTANCE TESTING OVERRIDE (dev-main-exp only!)
    // Randomizes ONLY display Trainer Name & TID per launched process so you
    // can open multiple copies on the same PC to test hosting, joining, host
    // transfer, kick/ban, and chat. All real save checks (eligibility, mission,
    // Galaxy Star Rank, Party/Box levels, PA8 checksums) remain 100% genuine.
    //
    // TODO(REVERT BEFORE MAIN RELEASE):
    //   Change LARECOMP_TEMP_RANDOM_TEST_ID from 1 to 0 (or remove this block).
    // =========================================================================
#define LARECOMP_TEMP_RANDOM_TEST_ID 1
#if LARECOMP_TEMP_RANDOM_TEST_ID
    if (g_online_profile.has_save) {
        static const char *const k_test_names[] = {
            "Akari", "Rei", "Volo", "Adaman", "Irida", "Mai", "Arezu", "Melli", "Ingo", "Cyllene", "Laventon", "Kamado"
        };
        uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)&g_online_profile * 2654435761ull)
                        ^ ((uint64_t)getpid() << 20) ^ SDL_GetTicksNS();
        seed ^= seed >> 30; seed *= 0xBF58476D1CE4E5B9ull;
        seed ^= seed >> 27; seed *= 0x94D049BB133111EBull;
        seed ^= seed >> 31;
        size_t idx = (size_t)(seed % (sizeof(k_test_names) / sizeof(k_test_names[0])));
        uint32_t suffix = (uint32_t)((seed >> 16) % 900u) + 100u;
        snprintf(g_online_profile.name, sizeof g_online_profile.name, "%s%u", k_test_names[idx], suffix);
        g_online_profile.tid = (uint32_t)((seed >> 28) % 900000u) + 100000u;
    }
#endif
}
extern "C" const char *launcher_pla_mission_title(int m) { return pla_mission_title(m); }
// The in-game Online tab shares the launcher's online backend setup: the save verifier (pkhex), the save path, and the
// cached profile scan. Launcher-run does this itself when TAB_ONLINE is entered; the in-game menu has no launcher loop.
extern "C" void launcher_online_prepare(void) {
    if (!g_online_profile_scanned) online_scan_profile();
    else net_lobby_set_save_path(g_online_save_path.c_str());
    net_lobby_set_save_verifier(pkhex_verify_save_c);
    net_lobby_set_skip_trailer_id_check(LARECOMP_TEMP_RANDOM_TEST_ID != 0);
}
extern "C" void launcher_online_rescan_profile(void) { online_scan_profile(); }
extern "C" void launcher_get_online_profile(
    bool *has_save, bool *eligible, bool *save_valid,
    char name_out[16], uint32_t *tid, uint8_t *mission_num,
    uint8_t *max_pkmn_level, uint8_t *star_rank,
    uint8_t party_check_out[6 * 18], uint8_t *party_check_count,
    char save_err_out[160], int *party_count_out, bool *in_galaxy_out) {
    if (!g_online_profile_scanned) online_scan_profile();
    if (has_save) *has_save = g_online_profile.has_save;
    if (eligible) *eligible = g_online_profile.eligible;
    if (save_valid) *save_valid = g_online_profile.save_valid;
    if (name_out) snprintf(name_out, 16, "%s", g_online_profile.name);
    if (tid) *tid = g_online_profile.tid;
    if (mission_num) *mission_num = g_online_profile.mission_num;
    if (max_pkmn_level) *max_pkmn_level = g_online_profile.max_pkmn_level;
    if (star_rank) *star_rank = (uint8_t)(g_online_profile.team_rank <= 10 ? g_online_profile.team_rank : 10);
    if (party_check_out) memcpy(party_check_out, g_online_profile.party_check, 6 * 18);
    if (party_check_count) *party_check_count = g_online_profile.party_check_count;
    if (save_err_out) snprintf(save_err_out, 160, "%s", g_online_profile.save_err);
    if (party_count_out) *party_count_out = g_online_profile.party_count;
    if (in_galaxy_out) *in_galaxy_out = g_online_profile.in_galaxy_team;
}
static bool online_is_blocked(const std::string &id) {
    return std::find(g_online_blocked_ids.begin(), g_online_blocked_ids.end(), id) != g_online_blocked_ids.end();
}
static const char *lobby_type_label(LobbyType t) {
    return t == LOBBY_PVP ? "PvP" : t == LOBBY_TRADE ? "Trade" : "Casual";
}
static ImU32 lobby_type_fg(LobbyType t) {
    return t == LOBBY_PVP ? C_CORAL_HI : t == LOBBY_TRADE ? IM_COL32(127, 230, 224, 255) : C_LILAC;
}
static ImU32 lobby_type_bg(LobbyType t) {
    return t == LOBBY_PVP ? IM_COL32(255, 137, 111, 42)
         : t == LOBBY_TRADE ? IM_COL32(127, 230, 224, 34)
         : IM_COL32(189, 174, 255, 38);
}
static std::string online_new_lobby_id(void) {
    char id[7];
    net_lobby_new_id(id);  // CSPRNG (was a fixed-seed LCG with a predictable sequence)
    return std::string(id);
}
static std::string online_trim(const char *raw) {
    if (!raw) return "";
    std::string s = raw;
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    return s;
}
static void draw_round_icon_local(ImDrawList *dl, int k, ImVec2 c, float size, ImU32 col) {
    float u = size / 24.0f, t = 2.0f * u;
    auto Q = [&](float x, float y) { return ImVec2(c.x + (x - 12.0f) * u, c.y + (y - 12.0f) * u); };
    auto L = [&](float x0, float y0, float x1, float y1) { dl->AddLine(Q(x0, y0), Q(x1, y1), col, t); };
    switch (k) {
    case IC_CHECK: L(5, 12, 10, 17); L(10, 17, 19, 7); break;
    case IC_CHEV_DOWN: L(6, 9, 12, 15); L(12, 15, 18, 9); break;
    case IC_CLOSE: L(6, 6, 18, 18); L(18, 6, 6, 18); break;
    case IC_PLUS: L(12, 6, 12, 18); L(6, 12, 18, 12); break;
    default: break;
    }
}
static bool begin_online_modal(const char *id, float s, float width_units = 468.0f) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.90f, width_units * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * s, 22 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 9 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.2f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, 9 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12 * s, 6 * s));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.039f, 0.031f, 0.086f, 0.61f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.090f, 0.078f, 0.157f, 1.0f)); // #171428 ModalBg
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.45f));  // CoralBd
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.145f, 0.125f, 0.227f, 1.0f)); // #25203A InputBg
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.176f, 0.153f, 0.275f, 1.0f)); // #2D2746 InputHov
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.145f, 0.125f, 0.227f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.973f, 0.945f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.157f, 0.137f, 0.243f, 1.0f)); // SecBg
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.220f, 0.196f, 0.322f, 1.0f)); // SecHov
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.250f, 0.220f, 0.360f, 1.0f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    // Match AddText(size * g_fb * g_s): fonts are baked at 1.5x and io.FontGlobalScale is g_s * 0.5f
    if (open) ImGui::SetWindowFontScale(4.0f / 3.0f);
    else { ImGui::PopStyleColor(10); ImGui::PopStyleVar(8); }
    return open;
}
static void end_online_modal(void) {
    ImGui::EndPopup();
    ImGui::PopStyleColor(10);
    ImGui::PopStyleVar(8);
}
static bool online_modal_header(const char *title, ImU32 title_col, const char *subtitle, float s, float title_px = 24.0f) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float avail_w = ImGui::GetContentRegionAvail().x;
    // Close X button (top right, matches DarkModalForm)
    ImVec2 xb_pos(p0.x + avail_w - 22 * s, p0.y - 4 * s);
    ImGui::SetCursorScreenPos(xb_pos);
    bool closed = ImGui::InvisibleButton("##modal_close_x", ImVec2(28 * s, 28 * s));
    bool xhot = ImGui::IsItemHovered();
    if (xhot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (xhot) dl->AddRectFilled(xb_pos, ImVec2(xb_pos.x + 28 * s, xb_pos.y + 28 * s), IM_COL32(255, 255, 255, 22), 7 * g_s);
    draw_round_icon_local(dl, IC_CLOSE, ImVec2(xb_pos.x + 14 * s, xb_pos.y + 14 * s), 13 * s,
                          xhot ? IM_COL32(255, 248, 241, 255) : IM_COL32(185, 174, 204, 255));
    // Heading
    ImGui::SetCursorScreenPos(p0);
    dl->AddText(F_H2, title_px * g_fb * s, p0, title_col, title);
    float y_next = p0.y + (title_px + 6) * s;
    if (subtitle && *subtitle) {
        dl->AddText(F_SMALL, 13.0f * g_fb * s, ImVec2(p0.x, y_next), IM_COL32(185, 174, 204, 255), subtitle);
        y_next += 24 * s;
    } else {
        y_next += 8 * s;
    }
    ImGui::SetCursorScreenPos(ImVec2(p0.x, y_next));
    return closed;
}
static void online_field_label(const char *lbl, float s, float px = 14.0f) {
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddText(F_LABEL, px * g_fb * s, p0, IM_COL32(224, 215, 232, 255), lbl);
    ImGui::Dummy(ImVec2(0, (px + 4) * s));
}
static bool online_modal_btn(const char *id, const char *label, float w, float h, bool primary, float s) {
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImVec2 sz(w, h);
    bool pressed = ImGui::InvisibleButton(id, sz);
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float rad = 9.0f * s;
    ImVec2 p1(p0.x + w, p0.y + h);
    if (primary) {
        dl->AddRectFilled(ImVec2(p0.x, p0.y + 3 * s), ImVec2(p1.x, p1.y + 3 * s), IM_COL32(142, 55, 67, 255), rad);
        dl->AddRectFilled(p0, p1, hot ? C_CORAL_HI : C_CORAL, rad);
    } else {
        dl->AddRectFilled(p0, p1, hot ? IM_COL32(56, 50, 82, 255) : IM_COL32(40, 35, 62, 255), rad);
        dl->AddRect(p0, p1, IM_COL32(78, 70, 108, 255), rad, 0, 1.2f * s);
    }
    ImVec2 ts = F_LABEL->CalcTextSizeA(15.0f * g_fb * s, FLT_MAX, 0, label);
    dl->AddText(F_LABEL, 15.0f * g_fb * s, ImVec2(p0.x + (w - ts.x) * 0.5f, p0.y + (h - ts.y) * 0.5f),
                primary ? C_INK : C_TEXT, label);
    return pressed;
}
static bool online_input_styled(const char *id, char *buf, size_t sz, ImGuiInputTextFlags flags,
                                const char *hint, const char *title, float w, float h, float s) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float prev_fws = ImGui::GetCurrentWindow()->FontWindowScale;
    ImGui::SetWindowFontScale(4.0f / 3.0f);
    ImGui::PushFont(F_BODY);
    float pad_y = fmaxf(3.0f * s, (h - ImGui::GetFontSize()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));
    ImGui::SetNextItemWidth(w);
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    bool changed = ui_input_text(id, buf, sz, flags, hint, title);
    bool active = ImGui::IsItemActive();
    bool hovered = ImGui::IsItemHovered();
    ImVec2 bg_p0 = ImGui::GetItemRectMin();
    ImVec2 bg_p1 = ImGui::GetItemRectMax();
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(bg_p0, bg_p1, (hovered && !active) ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(bg_p0, bg_p1, active ? C_CORAL : hovered ? IM_COL32(78, 70, 108, 255) : IM_COL32(70, 62, 102, 255),
                9 * s, 0, (active ? 1.6f : 1.2f) * s);
    dl->ChannelsMerge();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::SetWindowFontScale(prev_fws);
    return changed;
}
static bool online_stepper(const char *id, int *val, int min_v, int max_v, float w, float h, float s) {
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool changed = false;
    float bw = 34 * s;
    ImGui::PushID(id);
    // Background rounded pill
    dl->AddRectFilled(p0, p1, IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, IM_COL32(70, 62, 102, 255), 9 * s, 0, 1.2f * s);
    // Minus button
    ImGui::SetCursorScreenPos(p0);
    bool dec_en = *val > min_v;
    bool dec = ImGui::InvisibleButton("##dec", ImVec2(bw, h)) && dec_en;
    bool dec_hot = dec_en && ImGui::IsItemHovered();
    if (dec_hot) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x + 2 * s, p0.y + 2 * s), ImVec2(p0.x + bw, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    dl->AddLine(ImVec2(p0.x + bw * 0.5f - 5 * s, p0.y + h * 0.5f),
                ImVec2(p0.x + bw * 0.5f + 5 * s, p0.y + h * 0.5f),
                dec_en ? C_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    if (dec) { (*val)--; changed = true; }
    // Plus button
    ImGui::SetCursorScreenPos(ImVec2(p1.x - bw, p0.y));
    bool inc_en = *val < max_v;
    bool inc = ImGui::InvisibleButton("##inc", ImVec2(bw, h)) && inc_en;
    bool inc_hot = inc_en && ImGui::IsItemHovered();
    if (inc_hot) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p1.x - bw, p0.y + 2 * s), ImVec2(p1.x - 2 * s, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    draw_round_icon_local(dl, IC_PLUS, ImVec2(p1.x - bw * 0.5f, p0.y + h * 0.5f), 13 * s,
                          inc_en ? C_TEXT : IM_COL32(130, 120, 152, 255));
    if (inc) { (*val)++; changed = true; }
    // Centered value
    char num[16];
    snprintf(num, sizeof num, "%d", *val);
    ImVec2 ns = F_LABEL->CalcTextSizeA(16.0f * g_fb * s, FLT_MAX, 0, num);
    dl->AddText(F_LABEL, 16.0f * g_fb * s, ImVec2(p0.x + (w - ns.x) * 0.5f, p0.y + (h - ns.y) * 0.5f), C_TEXT, num);
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::PopID();
    return changed;
}
static bool online_stepper_editable(const char *id, int *val, char *buf, size_t buf_sz, int min_v, int max_v, float w, float h, float s) {
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool changed = false;
    float bw = 30 * s;
    ImGui::PushID(id);
    dl->AddRectFilled(p0, p1, IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, IM_COL32(70, 62, 102, 255), 9 * s, 0, 1.2f * s);
    // Minus button
    ImGui::SetCursorScreenPos(p0);
    bool dec_en = *val > min_v;
    bool dec = ImGui::InvisibleButton("##dec", ImVec2(bw, h)) && dec_en;
    if (dec_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x + 2 * s, p0.y + 2 * s), ImVec2(p0.x + bw, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    dl->AddLine(ImVec2(p0.x + bw * 0.5f - 4.5f * s, p0.y + h * 0.5f),
                ImVec2(p0.x + bw * 0.5f + 4.5f * s, p0.y + h * 0.5f),
                dec_en ? C_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    if (dec) { (*val)--; snprintf(buf, buf_sz, "%d", *val); changed = true; }
    // Plus button
    ImGui::SetCursorScreenPos(ImVec2(p1.x - bw, p0.y));
    bool inc_en = *val < max_v;
    bool inc = ImGui::InvisibleButton("##inc", ImVec2(bw, h)) && inc_en;
    if (inc_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p1.x - bw, p0.y + 2 * s), ImVec2(p1.x - 2 * s, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    draw_round_icon_local(dl, IC_PLUS, ImVec2(p1.x - bw * 0.5f, p0.y + h * 0.5f), 12 * s,
                          inc_en ? C_TEXT : IM_COL32(130, 120, 152, 255));
    if (inc) { (*val)++; snprintf(buf, buf_sz, "%d", *val); changed = true; }
    // Centered editable numeric input between - and +
    float prev_fws = ImGui::GetCurrentWindow()->FontWindowScale;
    ImGui::SetWindowFontScale(4.0f / 3.0f);
    ImGui::PushFont(F_LABEL);
    float inner_w = w - bw * 2;
    const char *disp = buf[0] ? buf : "2";
    ImVec2 dsz = ImGui::CalcTextSize(disp);
    float pad_x = fmaxf(2.0f * s, (inner_w - dsz.x) * 0.5f);
    float pad_y = fmaxf(3.0f * s, (h - ImGui::GetFontSize()) * 0.5f);
    ImGui::SetCursorScreenPos(ImVec2(p0.x + bw, p0.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad_x, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));
    ImGui::SetNextItemWidth(inner_w);
    if (ui_input_text("##num", buf, buf_sz, ImGuiInputTextFlags_CharsDecimal, "2", "Max players")) {
        int parsed = atoi(buf);
        if (parsed >= min_v && parsed <= max_v) *val = parsed;
        changed = true;
    }
    if (ImGui::IsItemDeactivated()) {
        int parsed = atoi(buf);
        if (parsed < min_v) parsed = min_v;
        if (parsed > max_v) parsed = max_v;
        *val = parsed;
        snprintf(buf, buf_sz, "%d", *val);
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::SetWindowFontScale(prev_fws);
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::PopID();
    return changed;
}
static bool online_checkbox(const char *id, const char *label, bool *val, float s, bool disabled = false) {
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float box = 20 * s;
    ImVec2 ts = F_BODY->CalcTextSizeA(14.0f * g_fb * s, FLT_MAX, 0, label);
    float total_w = box + 10 * s + ts.x;
    bool pressed = ImGui::InvisibleButton(id, ImVec2(total_w, fmaxf(box, ts.y) + 4 * s));
    bool hot = !disabled && ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (disabled) pressed = false;
    else if (pressed) *val = !*val;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float by = p0.y + (fmaxf(box, ts.y) + 4 * s - box) * 0.5f;
    ImVec2 b0(p0.x, by), b1(p0.x + box, by + box);
    if (*val) {
        ImU32 fill = disabled ? IM_COL32(115, 86, 86, 130) : (hot ? C_CORAL_HI : C_CORAL);
        ImU32 chk  = disabled ? IM_COL32(220, 200, 200, 150) : C_INK;
        dl->AddRectFilled(b0, b1, fill, 6 * s);
        draw_round_icon_local(dl, IC_CHECK, ImVec2(b0.x + box * 0.5f, b0.y + box * 0.5f), 14 * s, chk);
    } else {
        ImU32 fill = disabled ? IM_COL32(30, 26, 46, 170) : (hot ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255));
        ImU32 bd   = disabled ? IM_COL32(58, 52, 82, 140) : (hot ? IM_COL32(120, 108, 158, 255) : IM_COL32(78, 70, 108, 255));
        dl->AddRectFilled(b0, b1, fill, 6 * s);
        dl->AddRect(b0, b1, bd, 6 * s, 0, 1.3f * s);
    }
    dl->AddText(F_BODY, 14.0f * g_fb * s, ImVec2(p0.x + box + 10 * s, p0.y + (fmaxf(box, ts.y) + 4 * s - ts.y) * 0.5f),
                disabled ? IM_COL32(130, 120, 152, 165) : C_SOFT, label);
    return pressed;
}
static bool online_radio_row(const char *id, const char *label, bool selected, float w, float h, float s) {
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 bg = selected ? IM_COL32(255, 137, 111, 38) : hot ? IM_COL32(58, 50, 88, 180) : IM_COL32(37, 32, 58, 220);
    ImU32 bd = selected ? IM_COL32(255, 137, 111, 210) : hot ? IM_COL32(105, 95, 145, 255) : IM_COL32(70, 62, 102, 200);
    dl->AddRectFilled(p0, p1, bg, 8 * s);
    dl->AddRect(p0, p1, bd, 8 * s, 0, 1.2f * s);
    ImVec2 rc(p0.x + 17 * s, p0.y + h * 0.5f);
    if (selected) {
        dl->AddCircle(rc, 7.0f * s, C_CORAL, 20, 1.6f * s);
        dl->AddCircleFilled(rc, 3.8f * s, C_CORAL, 16);
    } else {
        dl->AddCircle(rc, 7.0f * s, IM_COL32(130, 120, 152, 255), 20, 1.4f * s);
    }
    ImVec2 ts = F_BODY->CalcTextSizeA(14.0f * g_fb * s, FLT_MAX, 0, label);
    dl->AddText(F_BODY, 14.0f * g_fb * s, ImVec2(p0.x + 32 * s, p0.y + (h - ts.y) * 0.5f),
                selected ? C_CORAL_HI : hot ? C_TEXT : C_SOFT, label);
    return pressed;
}
static bool online_dropdown(const char *id, const char *const *items, int count, int *sel, float w, float h, float s) {
    bool changed = false;
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    char pop_id[64];
    snprintf(pop_id, sizeof pop_id, "%s_pop", id);
    ImGui::PushID(id);
    bool is_open = ImGui::IsPopupOpen(pop_id);
    if (ImGui::InvisibleButton("##ddbtn", ImVec2(w, h))) ImGui::OpenPopup(pop_id);
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddRectFilled(p0, p1, (hot && !is_open) ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, is_open ? C_CORAL : hot ? IM_COL32(78, 70, 108, 255) : IM_COL32(70, 62, 102, 255),
                9 * s, 0, (is_open ? 1.6f : 1.2f) * s);
    const char *cur = (*sel >= 0 && *sel < count) ? items[*sel] : "";
    dl->PushClipRect(ImVec2(p0.x + 12 * s, p0.y), ImVec2(p1.x - 32 * s, p1.y), true);
    ImVec2 ts = F_BODY->CalcTextSizeA(14.5f * g_fb * s, FLT_MAX, 0, cur);
    dl->AddText(F_BODY, 14.5f * g_fb * s, ImVec2(p0.x + 14 * s, p0.y + (h - ts.y) * 0.5f), C_TEXT, cur);
    dl->PopClipRect();
    draw_round_icon_local(dl, IC_CHEV_DOWN, ImVec2(p1.x - 18 * s, p0.y + h * 0.5f), 14 * s, is_open ? C_CORAL_HI : C_MUTED);
    ImGui::SetNextWindowPos(ImVec2(p0.x, p1.y + 4 * s));
    float max_h = fminf(count, 7) * 34 * s + 12 * s;
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, max_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6 * s, 6 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 3 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.122f, 0.106f, 0.196f, 1.0f)); // #1F1B32
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.45f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(1.0f, 0.537f, 0.435f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.537f, 0.435f, 0.85f));
    if (ImGui::BeginPopup(pop_id)) {
        ImDrawList *pdl = ImGui::GetWindowDrawList();
        float iw = ImGui::GetContentRegionAvail().x;
        for (int i = 0; i < count; i++) {
            ImVec2 rp0 = ImGui::GetCursorScreenPos(), rp1(rp0.x + iw, rp0.y + 32 * s);
            ImGui::PushID(i);
            bool clicked = ImGui::InvisibleButton("##opt", ImVec2(iw, 32 * s));
            bool rhot = ImGui::IsItemHovered();
            ImGui::PopID();
            bool rsel = (*sel == i);
            if (rhot) { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); pdl->AddRectFilled(rp0, rp1, IM_COL32(58, 50, 88, 255), 7 * s); }
            else if (rsel) pdl->AddRectFilled(rp0, rp1, IM_COL32(255, 137, 111, 42), 7 * s);
            if (rsel) pdl->AddCircleFilled(ImVec2(rp0.x + 12 * s, rp0.y + 16 * s), 3.0f * s, C_CORAL, 12);
            pdl->PushClipRect(ImVec2(rp0.x + (rsel ? 22 : 12) * s, rp0.y), ImVec2(rp1.x - 6 * s, rp1.y), true);
            ImVec2 ots = F_BODY->CalcTextSizeA(14.0f * g_fb * s, FLT_MAX, 0, items[i]);
            pdl->AddText(F_BODY, 14.0f * g_fb * s, ImVec2(rp0.x + (rsel ? 24 : 12) * s, rp0.y + (32 * s - ots.y) * 0.5f),
                         rsel ? C_CORAL_HI : rhot ? C_TEXT : C_SOFT, items[i]);
            pdl->PopClipRect();
            if (clicked) { *sel = i; changed = true; ImGui::CloseCurrentPopup(); }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(5);
    ImGui::PopID();
    return changed;
}
static void online_tooltip(const char *title, const char *sub1, const char *sub2, float s, const char *sub3 = NULL,
                           const ImVec2 *anc_min = NULL, const ImVec2 *anc_max = NULL) {
    ImVec2 rmin = anc_min ? *anc_min : ImGui::GetIO().MousePos;
    ImVec2 rmax = anc_max ? *anc_max : ImGui::GetIO().MousePos;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float gap = 10.0f * s;
    float est_w = 240.0f * s;
    if (F_LABEL && title) est_w = fmaxf(est_w, F_LABEL->CalcTextSizeA(15.0f * g_fb * s, FLT_MAX, 0, title).x + 36.0f * s);
    if (F_SMALL && sub1) est_w = fmaxf(est_w, F_SMALL->CalcTextSizeA(13.0f * g_fb * s, FLT_MAX, 0, sub1).x + 36.0f * s);
    float tx = (rmin.x + rmax.x) * 0.5f;
    if (tx - est_w * 0.5f < 8.0f) tx = 8.0f + est_w * 0.5f;
    if (tx + est_w * 0.5f > ds.x - 8.0f) tx = ds.x - 8.0f - est_w * 0.5f;
    bool below = (rmax.y + gap + 88.0f * s <= ds.y);
    ImGui::SetNextWindowPos(ImVec2(tx, below ? (rmax.y + gap) : (rmin.y - gap)), ImGuiCond_Always,
                            ImVec2(0.5f, below ? 0.0f : 1.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.094f, 0.078f, 0.157f, 0.98f)); // #181428
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.60f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 10 * s));
    ImGui::BeginTooltip();
    ImGui::SetWindowFontScale(4.0f / 3.0f);
    ImGui::PushFont(F_LABEL);
    ImGui::TextColored(ImVec4(1.0f, 0.776f, 0.561f, 1.0f), "%s", title);
    ImGui::PopFont();
    ImGui::PushFont(F_SMALL);
    if (sub1 && *sub1) ImGui::TextColored(ImVec4(0.878f, 0.843f, 0.910f, 1.0f), "%s", sub1);
    if (sub2 && *sub2) ImGui::TextColored(ImVec4(0.741f, 0.682f, 1.0f, 1.0f), "%s", sub2);
    if (sub3 && *sub3) ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "%s", sub3);
    ImGui::PopFont();
    ImGui::EndTooltip();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}
static void online_mini_tooltip(const char *label, float s, const ImVec2 *anc_min = NULL, const ImVec2 *anc_max = NULL) {
    ImVec2 rmin = anc_min ? *anc_min : ImGui::GetItemRectMin();
    ImVec2 rmax = anc_max ? *anc_max : ImGui::GetItemRectMax();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float gap = 8.0f * s;
    float tw = F_SMALL->CalcTextSizeA(13.0f * g_fb * s, FLT_MAX, 0, label).x + 18.0f * s;
    float tx = (rmin.x + rmax.x) * 0.5f;
    if (tx - tw * 0.5f < 8.0f) tx = 8.0f + tw * 0.5f;
    if (tx + tw * 0.5f > ds.x - 8.0f) tx = ds.x - 8.0f - tw * 0.5f;
    bool below = (rmax.y + gap + 30.0f * s <= ds.y);
    ImGui::SetNextWindowPos(ImVec2(tx, below ? (rmax.y + gap) : (rmin.y - gap)), ImGuiCond_Always,
                            ImVec2(0.5f, below ? 0.0f : 1.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.094f, 0.078f, 0.157f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.55f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 7 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9 * s, 4 * s));
    ImGui::BeginTooltip();
    ImGui::SetWindowFontScale(4.0f / 3.0f);
    ImGui::PushFont(F_SMALL);
    ImGui::TextColored(ImVec4(1.0f, 0.776f, 0.561f, 1.0f), "%s", label);
    ImGui::PopFont();
    ImGui::EndTooltip();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    settings_load();
    static bool update_checked;  // (once per launch, not again after a "Title screen" reboot)
    if (!managed_updates() && !update_checked && !getenv("LARECOMP_NO_UPDATE_CHECK")) {
        update_checked = true;
        pthread_t t;
        if (pthread_create(&t, NULL, update_thread, NULL) == 0) pthread_detach(t);
#ifdef _WIN32
        if (pthread_create(&t, NULL, upd_cleanup, NULL) == 0) pthread_detach(t);
#endif
    }
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;
    input_mouse_release(win);  // (back from the game: its mouse camera held the cursor)
#ifdef __APPLE__
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Title screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    g_font_small = g_font_menu = g_font_title = NULL;
    F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = NULL;
    // Baloo 2 SemiBold (OFL, shipped: third_party/fonts/Baloo2) - rounded, game-like; it runs small, hence the sizes
    char baloo[1024];
    std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
    const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",  // (test)
                           own.c_str(), "fonts/nintendo_udsgr_std_003.ttf", "/System/Library/Fonts/Avenir Next.ttc",
                           "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
    // Latin-1 (names and accents) + – ‹ › → ✓ ▸ — … • ≤
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2013, 0x2014, 0x2022, 0x2022, 0x2026, 0x2026, 0x2039, 0x203A,
                                     0x2192, 0x2192, 0x2264, 0x2264, 0x25B8, 0x25B8, 0x2713, 0x2713, 0};
    char dejavu[1024];
    std::string sym_font = rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", dejavu, sizeof dejavu)
                               ? dejavu
                               : (file_exists("C:/Windows/Fonts/seguisym.ttf") ? "C:/Windows/Fonts/seguisym.ttf"
                                  : (file_exists("C:/Windows/Fonts/segoeui.ttf") ? "C:/Windows/Fonts/segoeui.ttf" : ""));
    static const ImWchar sym_ranges[] = {0x2013, 0x2014, 0x2022, 0x2022, 0x2264, 0x2264, 0x25B8, 0x25B8,
                                         0x2605, 0x2605, 0x2713, 0x2713, 0};
    auto merge_syms = [&](float units) {
        if (sym_font.empty()) return;
        ImFontConfig scfg;
        scfg.MergeMode = true;
        scfg.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF(sym_font.c_str(), units * g_fb * 1.45f, &scfg, sym_ranges);
    };
    for (const char *p : fonts) {
        if (g_font_menu || !*p || !file_exists(p)) continue;
        bool b2 = p == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
        g_font_small = io.Fonts->AddFontFromFileTTF(p, 30 * (b2 ? 1.75f : 1), NULL, ranges);
        g_font_menu = io.Fonts->AddFontFromFileTTF(p, 52 * (b2 ? 1.85f : 1), NULL, ranges);
        // the start screen's own sizes, built at 1.5x the 720p layout (sharp up to about 1080p)
        g_fb = b2 ? 1.5f : 1;
        auto add = [&](float units) { return io.Fonts->AddFontFromFileTTF(p, units * g_fb * 1.5f, NULL, ranges); };
        F_SMALL = add(13); merge_syms(13);
        F_BODY = add(15);  merge_syms(15);
        // Merge Windows color emoji glyphs into F_BODY (IMGUI_USE_WCHAR32 + IMGUI_ENABLE_FREETYPE).
        // Windows seguiemj.ttf is scalable COLR/CPAL vector; FreeType LoadColor renders it in full color.
        static const ImWchar emoji_ranges[] = {0x2600, 0x27BF, 0x2B00, 0x2BFF, 0x1F000, 0x1FAFF, 0};
        const char *emoji_font = "C:/Windows/Fonts/seguiemj.ttf";
        if (file_exists(emoji_font)) {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.PixelSnapH = true;
#ifdef IMGUI_ENABLE_FREETYPE
            cfg.FontBuilderFlags |= ImGuiFreeTypeBuilderFlags_LoadColor;
#endif
            // seguiemj.ttf fills its em-box ~1.5x larger than Baloo 2's cap height; scale to ~0.60x to match text.
            cfg.GlyphOffset = ImVec2(0.0f, 2.0f);
            io.Fonts->AddFontFromFileTTF(emoji_font, 15 * g_fb * 1.5f * 0.60f, &cfg, emoji_ranges);
        }
        F_LABEL = add(17); merge_syms(17);
        F_H2 = add(26), F_BTN = add(28), F_H1 = add(56);
    }
    if (!g_font_menu) {
        g_font_small = g_font_menu = io.Fonts->AddFontDefault();
        F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = g_font_small;
    }
    g_font_title = g_font_menu;
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.54f, 0.44f, 1);
    st.Colors[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.07f);
    st.Colors[ImGuiCol_ButtonHovered] = ImVec4(1.0f, 0.54f, 0.44f, 0.35f);
    st.Colors[ImGuiCol_ButtonActive] = ImVec4(1.0f, 0.54f, 0.44f, 0.55f);
    st.FrameRounding = st.WindowRounding = 7;
    st.Colors[ImGuiCol_PopupBg] = ImVec4(.12f, .105f, .19f, 1);
    st.Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(.045f, .035f, .10f, .79f);
#ifdef __APPLE__
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    std::string status = check_game_files(g_root);
    if (status.empty() && prompts_wanted()) make_prompts(false);  // (set up before the icons existed: made now, aside)
    g_tab = TAB_PLAY, g_focus_play = true, g_changing_folder = false;
    g_mods_changed = true, g_save_scanned = false;
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: mods /
    // saves / about / settings[:<tab>] / askdelete / setup / extracting / fail<1-8> / tip / aspect
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    bool test_busy = false;
    if (shot_at) {
#ifdef __APPLE__
        layer.framebufferOnly = NO;
#endif
        const char *spec = getenv("LARECOMP_LAUNCHER_SHOT"), *pg = strchr(spec, ':');
        if (pg && !strncmp(pg + 1, "mods", 4)) g_tab = TAB_MODS;
        if (pg && !strncmp(pg + 1, "online", 6)) g_tab = TAB_ONLINE;
        if (pg && !strncmp(pg + 1, "saves", 5)) g_tab = TAB_SAVES;
        if (pg && !strncmp(pg + 1, "about", 5)) g_tab = TAB_ABOUT;
        if (pg && (!strncmp(pg + 1, "settings", 8) || !strcmp(pg + 1, "askdelete"))) g_tab = TAB_SETTINGS, menu_tabs_focus(true);
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':' && isdigit((unsigned char)pg[10])) g_tab_request_ext = atoi(pg + 10);
        if (pg && !strncmp(pg + 1, "setup", 5)) g_changing_folder = true;
        if (pg && !strncmp(pg + 1, "extracting", 10)) test_busy = true;
        if (pg && !strncmp(pg + 1, "ready", 5)) status.clear();  // (the ready page without a built game library)
        if (pg && !strncmp(pg + 1, "fail", 4)) g_changing_folder = true, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "tip", 3)) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "aspect", 6)) g_settings.aspect_asked = g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "video", 5)) g_settings.video_rec = VREC_ASK, g_video_test = true;
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    if (ap && status.empty() && !(runs && !strcmp(ap, "once"))) play = true;  // (test: PLAY at once)
    runs++;
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>: set the game files up, log, exit
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n%s\n", g_job.c_str(),
                check_game_files(g_root).empty() ? "READY" : "NOT READY", g_job_hint.c_str());
        exit(0);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_SETUP")) {  // (test) <folder>: setup started on the start screen
        g_src = t;
        g_busy = true;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_IMPORT_SAVE")) {  // (test) <folder>: Import save, logged
        g_save_pick = t;
        import_save();
        fprintf(stderr, "[launcher] import save: %s\n", g_save_msg.c_str());
    }
    if (const char *t = getenv("LARECOMP_MOD_INSTALL")) {  // (test) <archive or folder>: install it, log, exit
        mod_install(t);
        while (g_mod_busy) SDL_Delay(50);
        fprintf(stderr, "[launcher] mod install: %s (%s)\n", g_mod_msg.c_str(), g_mod_failed ? "failed" : "ok");
        exit(g_mod_failed);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
    }
    static bool typed_before;
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bind_capture_cancel(); settings_save(); g_tab = TAB_PLAY; }
        }
        if (g_mods_changed.exchange(false)) {  // (an install finished, or a mod was deleted)
            pthread_mutex_lock(&g_mod_lock);
            std::string fresh;
            fresh.swap(g_mod_installed);
            pthread_mutex_unlock(&g_mod_lock);
            if (!fresh.empty()) {  // on and first: a mod just installed wins over the older ones
                std::string order = fresh + (g_settings.mods_order[0] ? "|" : "") + g_settings.mods_order;
                snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
            }
            mods_reload();
            if (!fresh.empty()) mods_store();
        }
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (g_tab == TAB_SETTINGS && e.type == SDL_EVENT_KEY_DOWN && menu_ptt_capturing()) {
                if (menu_ptt_capture_key((int)e.key.scancode)) continue;
            }
            if (g_tab == TAB_SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !ui_text_busy() &&
                g_settings.mic_toggle_key >= 4 && (int)e.key.scancode == g_settings.mic_toggle_key) {
                g_settings.mic_enabled = !g_settings.mic_enabled;
                settings_save();
            }
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
                // a file or folder dropped on the window: a mod on the Mods page, a save on the Saves page, the game's
                // folder on the Play page while it isn't set up
                std::string path = e.drop.data;
                if (g_tab == TAB_MODS) mod_install(path);
                else if (g_tab == TAB_SAVES) { pthread_mutex_lock(&g_lock); g_save_pick = path; pthread_mutex_unlock(&g_lock); }
                else if (g_tab == TAB_PLAY && !busy && (!status.empty() || g_changing_folder)) {
                    pthread_mutex_lock(&g_lock);
                    g_src = is_dir(path) ? path : path.substr(0, path.find_last_of("/\\"));
                    pthread_mutex_unlock(&g_lock);
                }
                continue;
            }
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) { net_lobby_shutdown(); exit(0); }
        }
        // setup finished: check again
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) g_changing_folder = false, g_focus_play = true;
        }
        was_busy = busy;
        busy |= test_busy;
        // minimised, the window has no size: DisplaySize 0 made g_s 0 and every button zero-sized, and ImGui's assert
        // in InvisibleButton then stopped the start screen in the middle of a game code build (#39, #53). The build
        // and setup go on in their threads; nothing to draw until the window is back
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }

#ifdef __APPLE__
        int w, h;
        SDL_GetWindowSizeInPixels(win, &w, &h);
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.04, 0.09, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            // one frame per refresh of the window's display: the swapchain presents without waiting (mailbox, for the
            // game's own pacing: device.c), so the start screen alone would draw as fast as the GPU goes
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.02f, 0.04f, 0.09f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = fminf(ds.y / 720.0f, ds.x / 1024.0f);
            g_s = s, g_o = ImVec2(0, 0), W_ = ds.x / s, H_ = ds.y / s;
            io.FontGlobalScale = s * 0.5f;  // (the in-game menu's tabs and the questions: fonts built for ~2x)
            bool typing = typed_before || ui_text_busy();
            bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);

            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            bg->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(29, 25, 52, 255));
            draw_art(bg, ImVec2(0, 0), ImVec2(ds.x, 720 * s));
            ImU32 shade = IM_COL32(21, 19, 39, 255);
            float edge = fmaxf(580, W_ - 750);
            bg->AddRectFilled(P(0, 0), P(edge, H_), shade);
            bg->AddRectFilledMultiColor(P(edge, 0), P(edge + 330, H_), shade, 0, 0, shade);
            if (g_tab != TAB_PLAY) bg->AddRectFilled(P(0, 0), P(W_, H_), IM_COL32(21, 19, 39, 214));

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                                 ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar();
            ImGui::SetScrollX(0), ImGui::SetScrollY(0);
            ImDrawList *dl = ImGui::GetWindowDrawList();

            // ---- top bar: logo, version, the pages
            dl->AddRectFilled(P(0, 0), P(W_, 64), IM_COL32(22, 19, 37, 247));
            dl->AddLine(P(0, 64), P(W_, 64), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            logo(dl, 26, 17, 30);
            float lx = 64 + text(dl, F_H2, 20, 64, 32 - text_size(F_H2, 20, "PokeLA-Victor").y / 2, C_TEXT, "PokeLA-Victor").x;
            text(dl, F_SMALL, 13, lx + 8, 32 - text_size(F_SMALL, 13, "v").y / 2 + 1, C_MUTED, LARECOMP_VERSION);
            const char *tab_names[N_TABS] = {"Home", "Mods", "Online", "Saves",
                                             "Settings", "About"};
            float tabs_w = 0;
            for (int i = 0; i < N_TABS; i++) tabs_w += text_size(F_LABEL, 15, tab_names[i]).x + 32 + 4;
            float tx = fmaxf(lx + 48, W_ - tabs_w - 22);
            int prev_tab = g_tab;
            for (int i = 0; i < N_TABS; i++) {
                float tw = text_size(F_LABEL, 15, tab_names[i]).x + 32;
                bool cur = g_tab == i;
                ImGui::SetCursorScreenPos(P(tx, 12));
                ImGui::PushID(i);
                bool en = !busy || i != TAB_SETTINGS;  // (settings stay put while the game is being set up)
                ImGui::BeginDisabled(!en);
                if (ui_invisible_button("##tab", S(tw, 40), ImGuiButtonFlags_EnableNav)) g_tab = i;
                ImGui::EndDisabled();
                bool hot = item_hot();
                ImGui::PopID();
                if (cur) {
                    dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(255, 131, 111, 36), 7 * g_s);
                    dl->AddRectFilled(P(tx + tw / 2 - 12, 50), P(tx + tw / 2 + 12, 53), C_CORAL, 2 * g_s);
                } else if (hot) dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(255, 255, 255, 18), 10 * g_s);
                float th = text_size(F_LABEL, 15, tab_names[i]).y;
                text(dl, F_LABEL, 15, tx + 16, 32 - th / 2, cur ? C_CORAL_HI : !en ? IM_COL32(185, 174, 204, 110) : C_SOFT,
                     tab_names[i]);
                tx += tw + 4;
            }
            // L / R (Q / E) change pages (not while typing, in a question, or setting a binding)
            int cap_dev;
            bind_capture_active(&cap_dev, NULL, NULL);
            if (!typing && !popup && cap_dev < 0 && !(busy && g_tab == TAB_PLAY)) {
                int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_E, false)) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_Q, false)) ? -1 : 0;
                if (g_tab == TAB_SETTINGS) step = 0;  // (L / R are the settings tabs' own there)
                if (step) g_tab = (g_tab + step + N_TABS) % N_TABS;
            }
            if (g_tab != prev_tab) {
                bind_capture_cancel();
                settings_save();
                if (g_tab == TAB_SETTINGS) { static bool opened; menu_tabs_focus(!opened); opened = true; }
                if (g_tab == TAB_SAVES) g_save_scanned = false;
                if (g_tab == TAB_ONLINE) g_online_profile_scanned = false;
                if (g_tab == TAB_MODS) g_mods_changed = true;
                if (g_tab == TAB_PLAY) g_focus_play = true;
            }
            // B / Esc on a page goes back to Play
            bool back_key = !typing && !popup && cap_dev < 0 &&
                            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));

            pthread_mutex_lock(&g_lock);
            std::string src = g_src, job = g_job;
            bool failed = g_job_failed;
            pthread_mutex_unlock(&g_lock);
            bool ready = status.empty();
            Status bar = {C_GREEN, "All set · game files checked · game code built"};

            // ================= Play
            if (g_tab == TAB_PLAY) {
                float x = 56, w = fminf(650, W_ - 112);
                // (the setup's clock, from the click on Set up / Compile / Recompile; and the live log's switch)
                static double build_t0 = 0;
                static bool show_build_log = false;
                if (!busy) build_t0 = 0;
                else if (build_t0 == 0) build_t0 = ImGui::GetTime();
                if (busy) {
                    // ---- setting up: the steps, the bar, PLAY greyed out until it's done
                    float f = test_busy ? 0.62f : extract_progress();
                    bool building = g_build_frac >= 0, icons = job.find("button icons") != std::string::npos;
                    int step = icons ? 2 : building ? 1 : 0;
                    page_title(dl, x, 104, "FIRST TIME · ONLY ONCE",
                               "Getting the game ready");
                    text(dl, F_BODY, 16, x, 196, C_SOFT, "Your game files are read and the game's code is compiled for "
                                                            "your processor. You can leave this window open and do "
                                                            "something else.", w);
                    float cy = 262, ch = 230;
                    panel(dl, x, cy, w, ch);
                    char pct[16];
                    snprintf(pct, sizeof pct, "%d%%", (int)(f * 100));
                    ImVec2 ps = text(dl, F_H2, 30, x + 24, cy + 16, C_CORAL_HI, pct);
                    const char *now_t = step == 0 ? "Reading your game files"
                                      : step == 1 ? "Compiling the game's code"
                                                  : "Drawing the button icons";
                    text(dl, F_BODY, 15, x + 34 + ps.x, cy + 16 + ps.y - text_size(F_BODY, 15, now_t).y - 4, C_SOFT, now_t);
                    float by = cy + 24 + ps.y;
                    dl->AddRectFilled(P(x + 24, by), P(x + w - 24, by + 12), IM_COL32(255, 255, 255, 22), 6 * g_s);
                    if (f > 0) dl->AddRectFilledMultiColor(P(x + 24, by), P(x + 24 + (w - 48) * f, by + 12), C_LILAC, C_CORAL,
                                                           C_CORAL, C_LILAC);
                    const char *steps[3] = {"Read your game files",
                                            "Compile the game's code (the longest part)",
                                            "Draw the button icons"};
                    for (int i = 0; i < 3; i++) {
                        float ly = by + 30 + i * 34;
                        ImU32 c = i < step ? C_TEXT : i == step ? C_CORAL_HI : C_MUTED;
                        if (i < step) icon(dl, IC_CHECK, x + 36, ly + 10, 20, C_GREEN);
                        else if (i == step) {
                            float t = (float)ImGui::GetTime() * 5;
                            dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, IM_COL32(255, 198, 143, 70), 24, 2 * g_s);
                            dl->PathArcTo(P(x + 36, ly + 10), 8 * g_s, t, t + 1.8f, 12);
                            dl->PathStroke(C_CORAL_HI, 0, 2.2f * g_s);
                        } else dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, C_MUTED, 24, 1.6f * g_s);
                        text(dl, F_BODY, 15, x + 56, ly, c, steps[i]);
                    }
                    {   // the time since the click, and the button that opens the live log below
                        int el = (int)(ImGui::GetTime() - build_t0);
                        char tm[96];
                        int n = snprintf(tm, sizeof tm, "Time: %02d:%02d:%02d", el / 3600, el / 60 % 60, el % 60);
                        int eta_s = (step == 1) ? gamebuild_eta_seconds() : -1;
                        if (eta_s >= 60) {
                            snprintf(tm + n, sizeof tm - n, "  ·  ~%d min left", (eta_s + 30) / 60);
                        } else if (eta_s >= 0) {
                            snprintf(tm + n, sizeof tm - n, "  ·  <1 min left");
                        }
                        ImVec2 ts = text_size(F_LABEL, 17, tm);
                        text(dl, F_LABEL, 17, x + w - 24 - ts.x, cy + 22, C_TEXT, tm);
                        const char *lbl = show_build_log ? "Hide log" : "Show log";
                        if (button("##build_log", lbl, x + w - 24 - 170, cy + ch - 54, 170, 40, BTN_SECONDARY))
                            show_build_log = !show_build_log;
                    }
                    if (!show_build_log) {  // (PLAY waits, greyed out: the live log takes its row while open)
                        button("##play_wait", "PLAY", x, cy + ch + 26, 200, 60, BTN_PRIMARY, false, IC_PLAY, F_BTN, 24);
                        text(dl, F_BODY, 14, x + 220, cy + ch + 46, C_MUTED,
                             "After an update only what changed is compiled again.");
                    } else {
                        {  // the live log (runtime/gamebuild.c gamebuild_log_text), along the bottom
                            static char logbuf[400 * 200];
                            gamebuild_log_text(logbuf, sizeof logbuf);
                            float lx = x, lw = W_ - x - 24, ly = cy + ch + 16, lh = H_ - 44 - ly;  // (in the PLAY row's place, under the panel)
                            panel(dl, lx, ly, lw, lh, IM_COL32(6, 12, 22, 250));
                            {   // copy it all (to paste into an issue) / the logs folder (the build's files to attach)
                                float bw = 150, by = ly + 8, bx = lx + lw - 12 - bw;
                                if (button("##log_folder", "Logs folder", bx, by, bw, 34, BTN_GHOST, true, IC_FOLDER))
                                    reveal_folder("logs");
                                if (button("##log_copy", "Copy log", bx - 8 - bw, by, bw, 34, BTN_GHOST))
                                    SDL_SetClipboardText(logbuf);
                                lw -= 2 * bw + 20;  // (the text beside them)
                            }
                            ImGui::SetCursorScreenPos(P(lx + 10, ly + 8));
                            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                            ImGui::BeginChild("##build_log_view", ImVec2((lw - 20) * g_s, (lh - 16) * g_s), false,
                                              ImGuiWindowFlags_HorizontalScrollbar);
                            bool at_end = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4;
                            ImGui::TextUnformatted(logbuf[0] ? logbuf : "(waiting for the build to start...)");
                            if (at_end) ImGui::SetScrollHereY(1.0f);  // (follows the end unless scrolled up to read)
                            ImGui::EndChild();
                            ImGui::PopStyleColor();
                        }
                    }
                    bar = {C_CORAL, "Setting up the game..."};
                } else if (!ready || g_changing_folder) {
                    // ---- not set up (or choosing another dump): the folder with the dump + keys, then set up
                    bool rebuild = !ready && src.empty() && check_copied_files(g_root).empty();  // (an update: new code)
                    page_title(dl, x, 104, rebuild ? "AFTER AN UPDATE" : "SET UP",
                               rebuild ? "The game code needs a rebuild"
                                       : "Let's set the game up");
                    const char *what = rebuild
                        ? "This version of PokeLA-Victor builds the game's code a little differently. Your game files "
                             "are already here: only the code is compiled again (a few minutes)."
                        : "Choose the folder with your own copy of Pokémon Legends: Arceus, either way:\n"
                             "· the game extracted (exefs and romfs folders, as an emulator or your Switch extracts them): "
                             "no keys needed;\n"
                             "· or your dump: the base game (.xci or .nsp), optionally the update and the DLC (.nsp), and "
                             "the prod.keys from your Switch.\n"
                             "You can also drop the folder on this window. The game isn't included with PokeLA-Victor.";
                    float ty = 196 + text(dl, F_BODY, 16, x, 196, C_SOFT, what, w).y + 22;
                    if (!rebuild) {
                        panel(dl, x, ty, w, 64, C_PANEL);
                        icon(dl, IC_FOLDER, x + 30, ty + 32, 22, src.empty() ? C_MUTED : C_LILAC);
                        std::string shown = src.empty() ? "No folder chosen yet" : src;
                        dl->PushClipRect(P(x + 50, ty), P(x + w - 150, ty + 64), true);
                        text(dl, F_BODY, 15, x + 52, ty + 32 - text_size(F_BODY, 15, "A").y / 2, src.empty() ? C_MUTED : C_TEXT,
                             shown.c_str());
                        dl->PopClipRect();
                        if (button("##pick", "Choose...", x + w - 138, ty + 12, 124, 40, BTN_SECONDARY))
                            SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                        ty += 84;
                    }
                    bool can = rebuild || !src.empty();
                    const char *setup_txt = rebuild ? "Compile now" : "Set up the game";
                    float setup_w = text_size(F_LABEL, 17, setup_txt).x + 2 * (54 * 0.42f) + (17 * 1.15f + 17 * 1.15f * 0.55f);
                    if (button("##setup", setup_txt, x, ty, setup_w, 54, BTN_PRIMARY, can, IC_PLAY, F_LABEL, 17, true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    float cur_x = x + setup_w + 16;
                    // The standalone extractor (tools/PokeL-Extractor) is set aside for now: not built, not shipped, no
                    // button (2026-11-19). The start screen's own setup (extract_thread) reads .nsp / .xci directly.
                    // LARECOMP_SHOW_EXTRACTOR=1: the button again (for a copy of PokeL-Extractor.exe next to the app).
                    if (!rebuild && getenv("LARECOMP_SHOW_EXTRACTOR")) {
                        const char *ext_txt = "Extract ROM (PokeL-Extractor)";
                        float ext_w = text_size(F_LABEL, 16, ext_txt).x + 2 * (54 * 0.42f) + (16 * 1.15f + 16 * 1.15f * 0.55f);
                        if (button("##extractor", ext_txt, cur_x, ty, ext_w, 54, BTN_SECONDARY, true, IC_FOLDER, F_LABEL, 16)) {
                            std::string ext = std::string(rt_data_root()) + "/PokeL-Extractor.exe";
                            if (!file_exists(ext)) ext = "PokeL-Extractor.exe";
                            const char *av[] = {ext.c_str(), NULL};
                            plat_spawn(av, NULL, false);
                        }
                        cur_x += ext_w + 16;
                    }
                    if (g_changing_folder && ready) {
                        if (button("##cancel_folder", "Cancel", cur_x, ty + 7, 0, 40, BTN_GHOST) || back_key)
                            g_changing_folder = false, g_focus_play = true;
                    }
                    ty += 74;
                    if (failed && g_fail) {  // what went wrong, and what to do
                        std::string hint = g_fail_detail.empty() ? fail_hint(g_fail) : g_fail_detail + "\n" + fail_hint(g_fail);
                        float hh = text_size(F_BODY, 14, hint.c_str(), w - 48).y;
                        panel(dl, x, ty, w, hh + 64, IM_COL32(40, 12, 10, 220), IM_COL32(255, 138, 112, 90));
                        text(dl, F_LABEL, 16, x + 24, ty + 14, C_RED, fail_head(g_fail));
                        text(dl, F_BODY, 14, x + 24, ty + 42, C_SOFT, hint.c_str(), w - 48);
                    }
                    bar = failed && g_fail ? Status{C_RED, fail_head(g_fail)}
                        : Status{C_CORAL, rebuild ? "The game code needs a rebuild"
                                                 : "Set up the game files to play"};
                } else {
                    // ---- ready
                    text(dl, F_LABEL, 15, x, 102, C_LILAC, "HISUI   /   EXPEDITION");
                    text(dl, F_H1, 48, x, 132, C_TEXT, "Pokémon Legends: Arceus");
                    float ty = 218;
                    if (!g_save_scanned) saves_scan();
                    float cx = x;
                    cx += chip(dl, cx, ty, IC_CHECK, std::string("Version ") + game_version(g_root) +
                                                      (is_dir(g_root + "/aoc") ? " + DLC" : "")) + 8;
                    int on = mods_on_count();
                    char mods_t[64];
                    snprintf(mods_t, sizeof mods_t, on == 1 ? "1 mod on" : "%d mods on", on);
                    cx += chip(dl, cx, ty, IC_LAYERS, mods_t) + 8;
                    ty += 42;
                    cx = x + chip(dl, x, ty, IC_GAMEPAD, active_controller_label()) + 8;
                    if (g_save_time) chip(dl, cx, ty, IC_SAVE, std::string("Save from ") + fmt_time(g_save_time));
                    ty += 34;
                    {   // this PC's likely trouble, before PLAY: an old graphics driver (#43), little RAM (#24)
                        std::string warn;
                        if (const char *d = vk_driver_advice()) warn = d;
                        int ram_mb = SDL_GetSystemRAM();
                        if (ram_mb > 0 && ram_mb <= 8 * 1024 + 512) {
                            if (!warn.empty()) warn += "\n";
                            warn += "This PC has 8 GB of RAM or less: close the browser and other programs before playing.";
                        }
                        if (!warn.empty()) {
                            dl->AddCircleFilled(P(x + 9, ty + 10), 4 * g_s, C_CORAL_HI);  // (a dot: the launcher has no info icon)
                            ty += text(dl, F_BODY, 14, x + 26, ty, C_CORAL_HI, warn.c_str(), w - 26).y + 12;
                        } else ty += 34;
                    }
                    bool pressed = button("##play", "Play game", x, ty, 190, 68, BTN_PRIMARY, true, IC_PLAY, F_BTN, 22);
                    if (g_focus_play) ImGui::SetKeyboardFocusHere(-1), g_focus_play = false;
                    float pw = ImGui::GetItemRectSize().x / g_s;
                    if (button("##chg", "Game folder", x + pw + 14, ty + 8, 0, 52, BTN_SECONDARY,
                               true, IC_FOLDER)) {
                        g_changing_folder = true;
                        pthread_mutex_lock(&g_lock);
                        g_src.clear();
                        pthread_mutex_unlock(&g_lock);
                    }
                    float chg_w = ImGui::GetItemRectSize().x / g_s;
                    if (button("##rebuild", "Recompile game", x + pw + 14 + chg_w + 14, ty + 8, 0, 52, BTN_SECONDARY,
                               true)) {
                        std::string lib = g_root + "/" + GAMELIB_NAME;
                        std::string lib_id = lib + ".id";
                        remove(lib.c_str());
                        remove(lib_id.c_str());
                        pthread_mutex_lock(&g_lock);
                        g_src = g_root;
                        pthread_t th;
                        pthread_create(&th, NULL, extract_thread, NULL);
                        pthread_detach(th);
                        pthread_mutex_unlock(&g_lock);
                    }
                    party_icons_kick();
                    party_panel(dl, x, ty + 68 + 34, w);
                    if (g_play_pending) pressed = true, g_play_pending = false;
                    // (a settings file from before the recommendation that already holds it: nothing to offer)
                    if (g_settings.video_rec == VREC_ASK && g_video_rec.known && settings_video_matches_recommended())
                        g_settings.video_rec = VREC_DONE, settings_save();
                    bool offer_video = g_settings.video_rec == VREC_ASK && g_video_rec.known;
                    if (pressed && net_lobby_state() != NET_STATE_IDLE) {
                        if (g_play_reverify_approved) {
                            g_play_reverify_approved = false;
                        } else if (g_play_reverify_waiting) {
                            pressed = false;
                        } else {
                            // Anti-swap check: verify save wasn't replaced since joining lobby before launching game
                            const char *sd = getenv("LARECOMP_SAVE_DIR");
                            std::string mp = sd && *sd ? std::string(sd) + "/save_0/main" : std::string("save/save_0/main");
                            uint8_t cur_hash[32];
                            bool h_ok = compute_file_blake2b(mp, cur_hash);
                            bool changed = !h_ok || !g_online_have_hash || memcmp(cur_hash, g_online_save_hash, 32) != 0;
                            if (changed) {
                                const NetLobbyInfo *al_chk = net_lobby_active_info();
                                uint8_t cap = al_chk ? al_chk->level_cap : 0;
                                char verr[160] = "";
                                if (!h_ok || !pkhex_verify_save(mp, cap, false, verr, NULL)) {
                                    pressed = false;
                                    net_lobby_leave();
                                    g_online_msg = std::string("Save changed since joining lobby — ") + (verr[0] ? verr : "verification failed.");
                                    g_online_msg_err = true;
                                    bar = Status{C_RED, g_online_msg};
                                } else {
                                    memcpy(g_online_save_hash, cur_hash, 32);
                                    g_online_have_hash = true;
                                }
                            }
                            if (pressed && net_lobby_state() == NET_STATE_JOINED) {
                                // Require explicit host OK (MSG_REVERIFY_OK matching snapshot BLAKE2b hash) before starting game
                                pressed = false;
                                if (net_lobby_reverify_save(mp.c_str())) {
                                    g_play_reverify_waiting = true;
                                    bar = Status{C_CORAL, "Verifying save with host before launching..."};
                                } else {
                                    bool nerr = true;
                                    const char *ns = net_lobby_status(&nerr);
                                    g_online_msg = (ns && *ns) ? ns : "Could not send save verification to host.";
                                    g_online_msg_err = true;
                                    net_lobby_clear_status();
                                    bar = Status{C_RED, g_online_msg};
                                }
                            }
                        }
                    }
                    if (g_play_reverify_waiting)
                        bar = Status{C_CORAL, "Verifying save with host before launching..."};
                    else if (g_online_msg_err && !g_online_msg.empty() && net_lobby_state() == NET_STATE_IDLE)
                        bar = Status{C_RED, g_online_msg};
                    if (pressed) {  // first PLAY ever: this PC's video settings, the aspect ratio question, how to reach our menu
                        if (offer_video) ImGui::OpenPopup("##videorec");
                        else if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
                        else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else if (!g_settings.screen_mode_set) ImGui::OpenPopup("##screenmode"); else play = true;
                    }
                    if (g_tip_test) ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect"), g_tip_test = false;
                    if (g_video_test && g_video_rec.known) ImGui::OpenPopup("##videorec"), g_video_test = false;
                    if (video_prompt(s)) {
                        if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
                        else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else if (!g_settings.screen_mode_set) ImGui::OpenPopup("##screenmode"); else play = true;
                    }
                    if (aspect_prompt(s)) {
                        if (g_settings.menu_tip_seen) { if (!g_settings.screen_mode_set) ImGui::OpenPopup("##screenmode"); else play = true; }
                        else ImGui::OpenPopup("##menutip");
                    }
                    if (menu_tip(s)) { if (!g_settings.screen_mode_set) ImGui::OpenPopup("##screenmode"); else play = true; }
                    if (screen_prompt(s)) play = true;
                }
            }

            // ================= Mods
            if (g_tab == TAB_MODS) {
                float x = 56, w = W_ - 112, y = 88;
                ImVec2 ts = text(dl, F_H1, 36, x, y, C_TEXT, "Mods");
                char cnt[64];
                snprintf(cnt, sizeof cnt, "%d of %d on", mods_on_count(), (int)g_mods.size());
                float cw = text_size(F_LABEL, 13, cnt).x + 24;
                dl->AddRectFilled(P(x + ts.x + 14, y + ts.y / 2 - 13), P(x + ts.x + 14 + cw, y + ts.y / 2 + 13),
                                  IM_COL32(189, 174, 255, 40), 13 * g_s);
                text(dl, F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 - text_size(F_LABEL, 13, cnt).y / 2, IM_COL32(127, 230, 224, 255), cnt);
                float open_w = 200, en_w = 120, dis_w = 135, gap = 8;
                float rx = x + w - open_w;
                if (button("##openmods", "Open mods folder", rx, y + 6, open_w, 44, BTN_SECONDARY,
                           true, IC_FOLDER)) {
                    mkdir("mods", 0755);
                    reveal_folder("mods");
                }
                rx -= (en_w + gap);
                if (button("##enall", "Enable all", rx, y + 6, en_w, 44, BTN_SECONDARY, !g_mods.empty())) {
                    for (auto &m : g_mods) m.on = true;
                    mods_store();
                }
                rx -= (dis_w + gap);
                if (button("##disall", "Disable all", rx, y + 6, dis_w, 44, BTN_GHOST, !g_mods.empty())) {
                    for (auto &m : g_mods) m.on = false;
                    mods_store();
                }
                y += ts.y + 10;
                y += text(dl, F_BODY, 15, x, y, C_SOFT, "Mods can replace textures, models and other RomFS files. "
                          "If two mods replace the same file, the higher one takes priority. This page does not support "
                          "code changes, IPS patches or cheats.", w).y + 16;
                float list_h = H_ - 48 - 24 - 112 - 16 - y;
                ImGui::SetCursorScreenPos(P(x, y));
                ImGui::BeginChild("##modlist", S(w, list_h), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                int move_from = -1, move_to = -1, remove_at = -1;
                bool changed = false;
                if (g_mods.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 15 * g_fb * g_s, ImVec2(o.x, o.y + 10 * g_s), C_MUTED,
                                "No mods yet. Install one below, or drop a .zip / folder on this window.");
                }
                for (int i = 0; i < (int)g_mods.size(); i++) {
                    ModEntry &m = g_mods[i];
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    float rw = w - 16, rh = 64;
                    ImVec2 save_o = g_o;
                    g_o = ImVec2(o.x - 0, o.y);  // (row-local coordinates for the helpers)
                    ImU32 row_bg = m.on ? C_PANEL : IM_COL32(37, 32, 57, 170);
                    ImU32 row_border = C_LINE;
                    cl->AddRectFilled(P(0, 0), P(rw, rh), row_bg, 14 * g_s);
                    cl->AddRect(P(0, 0), P(rw, rh), row_border, 14 * g_s, 0, 1.2f * g_s);
                    cl->AddRectFilled(P(12, 10), P(56, 54), m.on ? IM_COL32(189, 174, 255, 36) : IM_COL32(255, 255, 255, 16), 10 * g_s);
                    std::string ini = m.name.substr(0, 2);
                    for (auto &c : ini) c = (char)toupper((unsigned char)c);
                    ImVec2 is = text_size(F_H2, 16, ini.c_str());
                    text(cl, F_H2, 16, 34 - is.x / 2, 32 - is.y / 2, m.on ? IM_COL32(127, 230, 224, 255) : C_MUTED, ini.c_str());
                    text(cl, F_LABEL, 17, 70, 10, m.on ? C_TEXT : C_SOFT, m.name.c_str());
                    char sub[96];
                    snprintf(sub, sizeof sub, "%d files · mods/%s%s", m.files, m.name.c_str(),
                             m.on ? "" : " · off");
                    text(cl, F_BODY, 13, 70, 36, C_MUTED, sub);
                    ImGui::PushID(i);
                    float bx = rw - 16 - 54 - 3 * 44;
                    if (toggle("##on", &m.on, bx, 17)) changed = true;
                    if (button("##up", "", bx + 66, 14, 36, 36, BTN_GHOST, i > 0, IC_CHEV_UP)) move_from = i, move_to = i - 1;
                    if (button("##dn", "", bx + 106, 14, 36, 36, BTN_GHOST, i + 1 < (int)g_mods.size(), IC_CHEV_DOWN))
                        move_from = i, move_to = i + 1;
                    if (button("##rm", "", bx + 146, 14, 36, 36, BTN_GHOST, true, IC_TRASH)) remove_at = i;
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 10) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
                if (move_from >= 0) std::swap(g_mods[move_from], g_mods[move_to]), changed = true;
                static std::string confirm_name;
                if (remove_at >= 0) confirm_name = g_mods[remove_at].name, ImGui::OpenPopup("##rmmod");
                if (begin_question("##rmmod", s)) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::Text("Delete the mod \"%s\"?", confirm_name.c_str());
                    ImGui::TextDisabled("%s", "Its folder in mods/ is deleted. To keep it, just switch it off.");
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 10 * s));
                    if (ImGui::Button("Delete", ImVec2(220 * s, 44 * s))) {
                        plat_remove_tree(("mods/" + confirm_name).c_str());
                        fprintf(stderr, "[launcher] mod deleted: %s\n", confirm_name.c_str());
                        g_mods_changed = true;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    ImGui::SetItemDefaultFocus();
                    if (ImGui::Button("Cancel", ImVec2(220 * s, 44 * s)) ||
                        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                if (changed) mods_store();
                // install: a big drop zone (also a button: the file picker)
                float zy = H_ - 48 - 24 - 112;
                bool mbusy = g_mod_busy;
                static const SDL_DialogFileFilter mod_f[] = {{"Mods (.zip, .rar, .7z)", "zip;rar;7z"}};
                if (button("##install", "", x, zy, w - 236, 112, BTN_GHOST, !mbusy))
                    SDL_ShowOpenFileDialog(picked_mod, NULL, win, mod_f, 1, NULL, false);
                ImVec2 a = P(x, zy), b = P(x + w - 236, zy + 112);
                {  // the dashed border
                    float seg = 14 * g_s, gap = 8 * g_s;
                    for (float px = a.x; px < b.x; px += seg + gap) {
                        dl->AddLine(ImVec2(px, a.y), ImVec2(fminf(px + seg, b.x), a.y), IM_COL32(255, 137, 111, 130), 2 * g_s);
                        dl->AddLine(ImVec2(px, b.y), ImVec2(fminf(px + seg, b.x), b.y), IM_COL32(255, 137, 111, 130), 2 * g_s);
                    }
                    for (float py = a.y; py < b.y; py += seg + gap) {
                        dl->AddLine(ImVec2(a.x, py), ImVec2(a.x, fminf(py + seg, b.y)), IM_COL32(255, 137, 111, 130), 2 * g_s);
                        dl->AddLine(ImVec2(b.x, py), ImVec2(b.x, fminf(py + seg, b.y)), IM_COL32(255, 137, 111, 130), 2 * g_s);
                    }
                }
                icon(dl, IC_UP_ARROW, x + 46, zy + 56, 30, C_CORAL);
                text(dl, F_LABEL, 18, x + 78, zy + 26, C_TEXT, mbusy ? "Installing..." : "Install a mod");
                text(dl, F_BODY, 14, x + 78, zy + 56, C_SOFT, "Drop a .zip, .rar, .7z or a folder here, or click to choose a file",
                     w - 236 - 100);
                if (button("##installdir", "Install a folder...", x + w - 220, zy + 34, 220, 44,
                           BTN_SECONDARY, !mbusy, IC_FOLDER))
                    SDL_ShowOpenFolderDialog(picked_mod, NULL, win, NULL, false);
                pthread_mutex_lock(&g_mod_lock);
                std::string mm = g_mod_msg;
                bool mf = g_mod_failed;
                pthread_mutex_unlock(&g_mod_lock);
                bar = mbusy ? Status{C_CORAL, "Installing a mod..."}
                    : !mm.empty() ? Status{mf ? C_RED : C_GREEN, mm}
                    : Status{C_LILAC, "Changes apply from the next game start"};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // Keep UDP beacons, heartbeats, and encrypted chat alive while on Online tab or in a lobby
            static bool g_show_banned_modal = false;
            if (g_tab == TAB_ONLINE || net_lobby_state() != NET_STATE_IDLE || g_play_reverify_waiting) {
                if (!net_lobby_ready()) {
                    net_lobby_set_save_verifier(pkhex_verify_save_c);
                    net_lobby_set_skip_trailer_id_check(LARECOMP_TEMP_RANDOM_TEST_ID != 0);
                    net_lobby_init();
                }
                bool tx_active = false;
                if (net_lobby_voice_allowed() && g_settings.mic_enabled) {
                    if (!g_settings.mic_push_to_talk) {
                        tx_active = true;
                    } else if (!ui_text_busy()) {
                        const bool *ks = SDL_GetKeyboardState(NULL);
                        int psc = g_settings.ptt_key;
                        if (ks && psc >= 4 && psc < SDL_SCANCODE_COUNT && ks[psc]) tx_active = true;
                    }
                }
                net_voice_set_config(g_settings.mic_enabled, g_settings.mic_device,
                                     tx_active, net_lobby_voice_allowed());
                net_lobby_tick();
                if (net_lobby_take_banned_alert()) g_show_banned_modal = true;
                bool nerr = false;
                const char *ns = net_lobby_status(&nerr);
                if (ns && *ns) {
                    g_online_msg = ns;
                    g_online_msg_err = nerr;
                    net_lobby_clear_status();
                }
                if (g_play_reverify_waiting) {
                    int rs = net_lobby_reverify_status();
                    if (rs == 2) {
                        net_lobby_clear_reverify();
                        g_play_reverify_waiting = false;
                        g_play_reverify_approved = true;
                        g_play_pending = true;
                    } else if (rs == -1 || net_lobby_state() != NET_STATE_JOINED) {
                        net_lobby_clear_reverify();
                        g_play_reverify_waiting = false;
                        if (g_online_msg.empty() || !g_online_msg_err) {
                            g_online_msg = "Host save verification failed — game launch canceled.";
                            g_online_msg_err = true;
                        }
                    }
                }
            }

            // ================= Online Multiplayer (LAN / private virtual-LAN UDP + E2EE chat)
            if (g_tab == TAB_ONLINE) {
                if (!g_online_profile_scanned) online_scan_profile();
                if (!g_online_profile.has_save || !g_online_profile.eligible || !g_online_profile.save_valid) {
                    float x = 56, w = W_ - 112, y = 80;
                    text(dl, F_H1, 34, x, y + 2, C_TEXT, "Online Multiplayer");
                    float area_y = y + 66, area_h = H_ - 48 - 20 - area_y;
                    const char *t_msg = !g_online_profile.has_save ? "No save data found"
                                      : !g_online_profile.eligible ? "Complete the tutorial to unlock Online"
                                      : "Save verification failed";
                    char s_msg[256];
                    if (!g_online_profile.has_save) {
                        snprintf(s_msg, sizeof s_msg, "Start Pokémon Legends: Arceus and save your game before using Online Multiplayer.");
                    } else if (!g_online_profile.eligible) {
                        snprintf(s_msg, sizeof s_msg,
                                 "You need at least 1 Pokémon in your party and to officially join the Galaxy Team (no star required).\n"
                                 "Trainer: %s   ·   Party: %d   ·   Galaxy Team: %s",
                                 g_online_profile.name, g_online_profile.party_count,
                                 (g_online_profile.in_galaxy_team || g_online_profile.team_rank >= 1) ? "Joined" : "Not joined");
                    } else {
                        snprintf(s_msg, sizeof s_msg,
                                 "Your save file did not pass integrity and Pokémon legality checks.\n%s",
                                 g_online_profile.save_err[0] ? g_online_profile.save_err : "Invalid save or illegal Pokémon detected.");
                    }
                    ImVec2 tsz = text_size(F_H2, 22, t_msg);
                    ImVec2 ssz = text_size(F_BODY, 14, s_msg, w - 120);
                    float block_h = tsz.y + 12 + ssz.y + 52;
                    float cy0 = area_y + (area_h - block_h) / 2.0f;
                    text(dl, F_H2, 22, x + (w - tsz.x) / 2.0f, cy0, C_TEXT, t_msg);
                    text(dl, F_BODY, 14, x + (w - ssz.x) / 2.0f, cy0 + tsz.y + 12, C_MUTED, s_msg, w - 120);
                    if (button("##ol_rescan", "Check again", x + (w - 150) / 2.0f, cy0 + tsz.y + 12 + ssz.y + 18, 150, 38,
                               BTN_SECONDARY, true, IC_REFRESH, F_LABEL, 13))
                        online_scan_profile();
                    bar = Status{!g_online_profile.save_valid && g_online_profile.eligible ? C_RED : C_CORAL,
                                 !g_online_profile.has_save ? "No save data found"
                               : !g_online_profile.eligible ? "Online locked until tutorial is completed"
                               : "Online locked: save verification failed"};
                    if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
                } else {
                static bool open_create = false, open_edit = false, edit_from_promote = false;
                static bool open_filter = false, open_join = false, open_report = false, open_exit = false;
                static char cr_name[16] = "", cr_pass[32] = "", cr_lvlcap[4] = "", cr_maxp_buf[4] = "4";
                static int cr_max_players = 4, cr_type = LOBBY_CASUAL;
                static bool cr_private = false, cr_ffa = false, cr_stars = true, cr_chat = true, cr_mic = false;
                static std::string cr_err;
                static uint64_t g_active_dm_uid = 0;
                static NetLobbyInfo join_target;
                static char join_pass[32] = "";
                static std::string join_err;
                static char rep_target_name[16] = "", rep_target_id[7] = "";
                static int rep_reason = -1;
                static std::string rep_err;
                static const char *const k_rep_reasons[5] = {
                    "Inappropriate lobby name", "Inappropriate host name", "Spam or fake lobby",
                    "Harassment or toxic behavior", "Cheating or exploiting"
                };

                auto load_edit_fields = [&](const NetLobbyInfo *src) {
                    snprintf(cr_name, sizeof cr_name, "%s", src->name);
                    cr_pass[0] = 0;
                    if (src->level_cap > 0) snprintf(cr_lvlcap, sizeof cr_lvlcap, "%u", src->level_cap);
                    else cr_lvlcap[0] = 0;
                    cr_type = src->type <= 2 ? src->type : LOBBY_CASUAL;
                    int mcap = (cr_type == LOBBY_TRADE) ? NET_LOBBY_MAX_PLAYERS : 5;
                    cr_max_players = src->max_players < 2 ? 2 : (src->max_players > mcap ? mcap : src->max_players);
                    snprintf(cr_maxp_buf, sizeof cr_maxp_buf, "%d", cr_max_players);
                    cr_private = src->is_private;
                    cr_ffa = src->free_for_all;
                    cr_stars = src->enforce_stars;
                    cr_chat = src->chat_enabled;
                    cr_mic = (cr_type != LOBBY_TRADE) && src->mic_enabled;
                    cr_err.clear();
                };

                auto render_create_edit_modal = [&](const char *popup_id, bool is_edit, int min_players) {
                    if (!begin_online_modal(popup_id, s, 468.0f)) return;
                    const char *m_title = is_edit ? (edit_from_promote ? "You are now Host \xE2\x80\x94 Review Settings" : "Edit Lobby") : "Create Lobby";
                    const char *m_sub = is_edit ? (edit_from_promote ? "Joins are paused until you save or cancel." : "Update lobby rules for incoming players.")
                                                : "Visible to players on your local or virtual LAN.";
                    bool x_closed = online_modal_header(m_title, C_CORAL_HI, m_sub, s, (is_edit && edit_from_promote) ? 19.5f : 25.0f);
                    float cw = ImGui::GetContentRegionAvail().x;

                    online_field_label("Lobby name (5\xE2\x80\x93" "15 characters)", s);
                    online_input_styled("##cr_name", cr_name, sizeof cr_name, 0, "e.g. Hisui Hangout", "Lobby name", cw, 40 * s, s);
                    ImGui::Dummy(ImVec2(0, 12 * s));

                    // 3-column row matching OnlinePreview.cs: Max players stepper | Type dropdown | Visibility dropdown
                    float gap_c = 12 * s;
                    float col1_w = 136 * s;
                    float col2_w = (cw - col1_w - gap_c * 2) * 0.5f;
                    float col3_w = cw - col1_w - col2_w - gap_c * 2;
                    static const char *const k_type_items[3] = {"Casual", "PvP", "Trade"};
                    static const char *const k_vis_items[2] = {"Public", "Private"};
                    int vis_idx = cr_private ? 1 : 0;

                    ImGui::BeginGroup();
                    if (cr_type == LOBBY_TRADE) {
                        online_field_label("Max players (2\xE2\x80\x93" "100)", s);
                        if (cr_max_players < min_players) { cr_max_players = min_players; snprintf(cr_maxp_buf, sizeof cr_maxp_buf, "%d", cr_max_players); }
                        online_stepper_editable("##cr_maxp_tr", &cr_max_players, cr_maxp_buf, sizeof cr_maxp_buf, min_players, 100, col1_w, 40 * s, s);
                    } else {
                        online_field_label("Max players (2\xE2\x80\x93" "5)", s);
                        if (cr_max_players < min_players) cr_max_players = min_players;
                        int norm_cap = min_players > 5 ? min_players : 5;
                        if (cr_max_players > norm_cap) cr_max_players = norm_cap;
                        snprintf(cr_maxp_buf, sizeof cr_maxp_buf, "%d", cr_max_players);
                        online_stepper("##cr_maxp", &cr_max_players, min_players, norm_cap, col1_w, 40 * s, s);
                    }
                    ImGui::EndGroup();
                    ImGui::SameLine(0, gap_c);
                    ImGui::BeginGroup();
                    online_field_label("Type", s);
                    if (online_dropdown("##cr_type", k_type_items, 3, &cr_type, col2_w, 40 * s, s)) {
                        int tcap = (cr_type == LOBBY_TRADE) ? 100 : (min_players > 5 ? min_players : 5);
                        if (cr_max_players > tcap) cr_max_players = tcap;
                        snprintf(cr_maxp_buf, sizeof cr_maxp_buf, "%d", cr_max_players);
                        cr_err.clear();
                    }
                    ImGui::EndGroup();
                    ImGui::SameLine(0, gap_c);
                    ImGui::BeginGroup();
                    online_field_label("Visibility", s);
                    if (online_dropdown("##cr_vis", k_vis_items, 2, &vis_idx, col3_w, 40 * s, s)) {
                        cr_private = (vis_idx == 1);
                        if (!cr_private) cr_pass[0] = 0;
                        cr_err.clear();
                    }
                    ImGui::EndGroup();

                    if (cr_private) {
                        ImGui::Dummy(ImVec2(0, 12 * s));
                        online_field_label(is_edit ? "Password (leave blank to keep current)" : "Password (required)", s);
                        online_input_styled("##cr_pass", cr_pass, sizeof cr_pass, ImGuiInputTextFlags_Password,
                                            "Enter lobby password", "Password", cw, 40 * s, s);
                    }

                    ImGui::Dummy(ImVec2(0, 12 * s));
                    bool is_trade_cr = (cr_type == LOBBY_TRADE);
                    bool ffa_disp = is_trade_cr ? true : cr_ffa;
                    online_checkbox("##cr_ffa", is_trade_cr ? "Free for all (always on for Trade)" : "Free for all (allow any main mission)",
                                    &ffa_disp, s, is_trade_cr);
                    if (!is_trade_cr) cr_ffa = ffa_disp;
                    ImGui::Dummy(ImVec2(0, 4 * s));
                    char star_lbl[64];
                    uint32_t my_rank = g_online_profile.team_rank <= 10 ? g_online_profile.team_rank : 10;
                    snprintf(star_lbl, sizeof star_lbl, "Enforce Galaxy Star Rank (max \xE2\x98\x85%u)", my_rank);
                    online_checkbox("##cr_stars", star_lbl, &cr_stars, s);
                    ImGui::Dummy(ImVec2(0, 4 * s));
                    online_checkbox("##cr_chat", "Chat enabled", &cr_chat, s);
                    ImGui::Dummy(ImVec2(0, 4 * s));
                    bool mic_disp = is_trade_cr ? false : cr_mic;
                    online_checkbox("##cr_mic", is_trade_cr ? "Mic enabled (disabled for Trade)" : "Mic enabled",
                                    &mic_disp, s, is_trade_cr);
                    if (!is_trade_cr) cr_mic = mic_disp;

                    ImGui::Dummy(ImVec2(0, 10 * s));
                    online_field_label("Level cap (1\xE2\x80\x93" "100, optional)", s);
                    online_input_styled("##cr_lvlcap", cr_lvlcap, sizeof cr_lvlcap, ImGuiInputTextFlags_CharsDecimal,
                                        "No cap", "Level cap", 148 * s, 40 * s, s);
                    ImGui::SameLine(0, 12 * s);
                    ImVec2 hp = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddText(F_SMALL, 12.5f * g_fb * s,
                        ImVec2(hp.x, hp.y + (40 * s - 12.5f * s) * 0.5f), IM_COL32(185, 174, 204, 255), "Checks Party & Boxes");
                    ImGui::Dummy(ImVec2(140 * s, 0));

                    if (!cr_err.empty()) {
                        ImGui::Dummy(ImVec2(0, 6 * s));
                        ImGui::PushFont(F_SMALL);
                        ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", cr_err.c_str());
                        ImGui::PopFont();
                    }
                    ImGui::Dummy(ImVec2(0, 14 * s));
                    float abw = (cw - 12 * s) * 0.5f;
                    if (online_modal_btn("##cr_submit", is_edit ? "Save Changes" : "Create Lobby", abw, 44 * s, true, s)) {
                        std::string nm = online_trim(cr_name), pw = online_trim(cr_pass), lc = online_trim(cr_lvlcap);
                        int parsed_cap = 0;
                        bool bad_cap = false;
                        if (!lc.empty()) {
                            for (char c : lc) if (c < '0' || c > '9') bad_cap = true;
                            if (!bad_cap) { parsed_cap = atoi(lc.c_str()); if (parsed_cap < 1 || parsed_cap > 100) bad_cap = true; }
                        }
                        int eff_max_p = cr_max_players;
                        bool bad_maxp = false;
                        if (cr_type == LOBBY_TRADE) {
                            std::string mps = online_trim(cr_maxp_buf);
                            if (mps.empty()) bad_maxp = true;
                            for (char c : mps) if (c < '0' || c > '9') bad_maxp = true;
                            if (!bad_maxp) {
                                eff_max_p = atoi(mps.c_str());
                                if (eff_max_p < min_players || eff_max_p > 100) bad_maxp = true;
                            }
                        }
                        if (nm.size() < 5 || nm.size() > 15) cr_err = "Lobby name must be 5 to 15 characters.";
                        else if (bad_maxp) {
                            char em[80];
                            snprintf(em, sizeof em, "Max players must be a whole number from %d to 100.", min_players);
                            cr_err = em;
                        }
                        else if (!is_edit && cr_private && pw.empty()) cr_err = "Password is required for private lobbies.";
                        else if (cr_private && !pw.empty() && pw.size() < 8) cr_err = "Password must be at least 8 characters.";
                        else if (bad_cap) cr_err = "Level cap must be a whole number from 1 to 100.";
                        else {
                            cr_max_players = eff_max_p;
                            bool ffa = (cr_type == LOBBY_TRADE) ? true : cr_ffa;
                            uint8_t mreq = ffa ? 0 : g_online_profile.mission_num;
                            bool eff_mic = (cr_type != LOBBY_TRADE) && cr_mic;
                            if (is_edit) {
                                net_lobby_update(nm.c_str(), (uint8_t)cr_type, (uint8_t)cr_max_players, cr_private,
                                                 cr_private ? pw.c_str() : "", ffa, mreq, (uint8_t)parsed_cap, cr_stars,
                                                 (uint8_t)my_rank, cr_chat, eff_mic);
                                edit_from_promote = false;
                            } else {
                                std::string id = online_new_lobby_id();
                                net_lobby_create(id.c_str(), nm.c_str(), g_online_profile.name, g_online_profile.tid, (uint8_t)cr_type,
                                                 (uint8_t)cr_max_players, cr_private, cr_private ? pw.c_str() : "",
                                                 ffa, mreq, (uint8_t)parsed_cap, cr_stars, (uint8_t)my_rank, cr_chat, eff_mic);
                            }
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    ImGui::SameLine(0, 12 * s);
                    if (online_modal_btn("##cr_cancel", "Cancel", abw, 44 * s, false, s) || x_closed ||
                        (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                             ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))) {
                        if (is_edit) { net_lobby_cancel_edit(); edit_from_promote = false; }
                        ImGui::CloseCurrentPopup();
                    }
                    end_online_modal();
                };

                auto render_report_modal = [&](const char *popup_id) {
                    if (!begin_online_modal(popup_id, s, 460.0f)) return;
                    char rsub[48];
                    snprintf(rsub, sizeof rsub, "%s  (%s)", rep_target_name, rep_target_id);
                    bool x_closed = online_modal_header("Report Lobby", C_CORAL_HI, rsub, s);
                    float cw = ImGui::GetContentRegionAvail().x;
                    online_field_label("Select a reason", s);
                    for (int r = 0; r < 5; r++) {
                        char rid[24];
                        snprintf(rid, sizeof rid, "##rp_opt_%d", r);
                        if (online_radio_row(rid, k_rep_reasons[r], rep_reason == r, cw, 32 * s, s)) {
                            rep_reason = r;
                            rep_err.clear();
                        }
                        if (r < 4) ImGui::Dummy(ImVec2(0, 3 * s));
                    }
                    if (!rep_err.empty()) {
                        ImGui::Dummy(ImVec2(0, 4 * s));
                        ImGui::PushFont(F_SMALL);
                        ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", rep_err.c_str());
                        ImGui::PopFont();
                    }
                    ImGui::Dummy(ImVec2(0, 12 * s));
                    float abw = (cw - 12 * s) * 0.5f;
                    if (online_modal_btn("##rp_sub", "Submit Report", abw, 42 * s, true, s)) {
                        if (rep_reason < 0) rep_err = "Please select a reason.";
                        else {
                            if (net_lobby_report(rep_target_id, (uint8_t)rep_reason)) {
                                g_online_msg = std::string("Report submitted for \"") + rep_target_name + "\" (" + rep_target_id + ")";
                                g_online_msg_err = false;
                            } else {
                                bool rerr = true;
                                const char *rs = net_lobby_status(&rerr);
                                g_online_msg = (rs && *rs) ? rs : "Could not submit report.";
                                g_online_msg_err = true;
                                net_lobby_clear_status();
                            }
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    ImGui::SameLine(0, 12 * s);
                    if (online_modal_btn("##rp_cancel", "Cancel", abw, 42 * s, false, s) || x_closed ||
                        (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                             ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
                        ImGui::CloseCurrentPopup();
                    end_online_modal();
                };

                const NetLobbyInfo *al = net_lobby_active_info();
                if (al != NULL) {
                    // Auto-open Edit modal when promoted to Host (joins locked until saved or canceled)
                    if (net_lobby_take_edit_prompt()) {
                        load_edit_fields(al);
                        edit_from_promote = true;
                        open_edit = true;
                    }
                    // ---- Active Lobby Details View (only one lobby can be joined at a time)
                    float x = 56, w = W_ - 112, y = 80;
                    ImVec2 ts = text(dl, F_H1, 34, x, y + 2, C_TEXT, al->name);
                    LobbyType alt = (LobbyType)(al->type <= 2 ? al->type : 0);
                    const char *tl = lobby_type_label(alt);
                    float tl_w = text_size(F_LABEL, 13, tl).x + 26;
                    dl->AddRectFilled(P(x + ts.x + 14, y + ts.y / 2 - 11), P(x + ts.x + 14 + tl_w, y + ts.y / 2 + 15),
                                      lobby_type_bg(alt), 13 * g_s);
                    text(dl, F_LABEL, 13, x + ts.x + 27, y + ts.y / 2 + 2 - text_size(F_LABEL, 13, tl).y / 2,
                         lobby_type_fg(alt), tl);

                    auto abtn_w = [&](const char *lbl, float fs, float h) {
                        float isz = fs * 1.15f, pad = h * 0.42f, gap = isz * 0.55f;
                        return text_size(F_LABEL, fs, lbl).x + 2 * pad + isz + gap + 6;
                    };
                    float bw_report = fmaxf(112, abtn_w("Report", 14, 40));
                    float bw_exit = fmaxf(98, abtn_w("Exit", 14, 40));
                    float bw_edit = fmaxf(96, abtn_w("Edit", 14, 40));
                    float rx = x + w;
                    if (!net_lobby_is_host() && !net_lobby_has_reported(al->id)) {
                        rx -= bw_report;
                        if (button("##al_report", "Report", rx, y + 3, bw_report, 40, BTN_SECONDARY, true, IC_FLAG, F_LABEL, 14)) {
                            snprintf(rep_target_name, sizeof rep_target_name, "%s", al->name);
                            snprintf(rep_target_id, sizeof rep_target_id, "%s", al->id);
                            rep_reason = -1;
                            rep_err.clear();
                            open_report = true;
                        }
                        rx -= 8;
                    }
                    rx -= bw_exit;
                    if (button("##al_exit", "Exit", rx, y + 3, bw_exit, 40, BTN_DANGER, true, IC_EXIT, F_LABEL, 14))
                        open_exit = true;
                    if (net_lobby_is_host()) {
                        rx -= bw_edit + 8;
                        if (button("##al_edit", "Edit", rx, y + 3, bw_edit, 40, BTN_SECONDARY, true, IC_EDIT, F_LABEL, 14)) {
                            load_edit_fields(al);
                            edit_from_promote = false;
                            open_edit = true;
                        }
                    }

                    // Two-column layout: Players list (left) + Lobby ID & E2EE Chat (right, matching bottom Y)
                    float body_y = y + 66;
                    float right_w = fmaxf(320.0f, w * 0.34f);
                    float gap_col = 20.0f;
                    float players_w = w - right_w - gap_col;
                    float body_h = H_ - 48 - 20 - body_y;

                    NetLobbyPlayer plist[NET_LOBBY_MAX_PLAYERS];
                    int pcount = net_lobby_get_players(plist, NET_LOBBY_MAX_PLAYERS);
                    bool am_host = net_lobby_is_host();

                    // Players panel
                    panel(dl, x, body_y, players_w, body_h, C_PANEL, C_LINE, 14);
                    ImVec2 ph = text(dl, F_H2, 22, x + 24, body_y + 20, C_TEXT, "Players");
                    char pcnt[32];
                    snprintf(pcnt, sizeof pcnt, "%d/%d", pcount, al->max_players);
                    float picon_x = x + 24 + ph.x + 16;
                    float picon_y = body_y + 20 + ph.y / 2;
                    icon(dl, IC_USERS, picon_x + 8, picon_y, 18, C_LILAC);
                    ImVec2 pc_sz = text(dl, F_LABEL, 15, picon_x + 24, picon_y - text_size(F_LABEL, 15, "A").y / 2, C_SOFT, pcnt);
                    // Requirement badge pill right beside player count (matches preview 1:1)
                    char rbadge[96] = "";
                    size_t rpos = 0;
                    if (alt == LOBBY_TRADE) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "FFA");
                    else if (al->free_for_all || al->mission_req == 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Free for all");
                    else rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Mission %u", al->mission_req);
                    if (al->level_cap > 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, " \xC2\xB7 Lv.%u", al->level_cap);
                    if (al->enforce_stars) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, " \xC2\xB7 \xE2\x98\x85%u", al->star_req);
                    ImVec2 rb_sz = text_size(F_LABEL, 12, rbadge);
                    float rbx = picon_x + 24 + pc_sz.x + 14;
                    dl->AddRectFilled(P(rbx, picon_y - 11), P(rbx + rb_sz.x + 20, picon_y + 11), IM_COL32(189, 174, 255, 36), 11 * g_s);
                    text(dl, F_LABEL, 12, rbx + 10, picon_y - rb_sz.y / 2, C_LILAC, rbadge);
                    // Voice mute/unmute toggle (only shown when lobby enables mic and is NOT a Trade lobby)
                    if (alt != LOBBY_TRADE && al->mic_enabled) {
                        float vrx = x + players_w - 20 - 34;
                        float vry = body_y + 20 + ph.y / 2 - 16;
                        bool force_muted = net_lobby_self_mic_muted();
                        bool self_spk = !force_muted && net_voice_self_speaking();
                        bool mic_on_ui = g_settings.mic_enabled && !force_muted;
                        if (button("##al_mictog", "", vrx, vry, 34, 32,
                                   mic_on_ui ? (self_spk ? BTN_PRIMARY : BTN_SECONDARY) : BTN_DANGER, !force_muted,
                                   mic_on_ui ? IC_MIC : IC_MIC_OFF, F_LABEL, 15)) {
                            g_settings.mic_enabled = !g_settings.mic_enabled;
                            settings_save();
                        }
                        if (ImGui::IsItemHovered()) {
                            if (force_muted) {
                                online_mini_tooltip("Muted by host", g_s);
                            } else {
                                const char *mkn = SDL_GetScancodeName((SDL_Scancode)g_settings.mic_toggle_key);
                                char mtip[64];
                                snprintf(mtip, sizeof mtip, "%s (%s)",
                                         g_settings.mic_enabled ? "Mute mic" : "Unmute mic",
                                         (mkn && *mkn) ? mkn : "M");
                                online_mini_tooltip(mtip, g_s);
                            }
                        }
                    }

                    // Smooth vertical slide animation when Host transfers (scrollable for Trade lobbies up to 100 players)
                    static std::unordered_map<uint64_t, float> s_row_y;
                    static std::unordered_map<uint64_t, double> s_host_glow;
                    static std::unordered_map<uint64_t, bool> s_was_host;
                    float dt = ImGui::GetIO().DeltaTime;
                    if (dt <= 0.0f || dt > 0.1f) dt = 0.016f;
                    float ease = 1.0f - expf(-dt * 14.0f);
                    double now_sec = ImGui::GetTime();
                    float prh = 48;
                    float list_px = x + 20, list_py = body_y + 66, list_pw = players_w - 40, list_ph = body_h - 84;
                    float total_list_h = pcount * (prh + 8) - 8;
                    float row_w = total_list_h > list_ph ? list_pw - 12 : list_pw - 2;
                    int order[NET_LOBBY_MAX_PLAYERS];
                    for (int i = 0; i < pcount; i++) order[i] = i;
                    int host_pos = -1;
                    for (int i = 0; i < pcount; i++) if (plist[i].is_host) host_pos = i;
                    if (host_pos >= 0 && host_pos != pcount - 1) {
                        for (int i = host_pos; i < pcount - 1; i++) order[i] = order[i + 1];
                        order[pcount - 1] = host_pos;
                    }
                    int kick_idx = -1, ban_idx = -1, host_idx = -1, mute_idx = -1;
                    uint64_t dm_open_uid = 0, block_uid = 0;
                    char dm_open_name[16] = "", block_name[16] = "";
                    const char *icon_tip = NULL;
                    ImVec2 tip_p0(0, 0), tip_p1(0, 0);
                    auto set_icon_tip = [&](const char *t) {
                        icon_tip = t;
                        tip_p0 = ImGui::GetItemRectMin();
                        tip_p1 = ImGui::GetItemRectMax();
                    };

                    ImGui::SetCursorScreenPos(P(list_px, list_py));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.11f, 0.09f, 0.19f, 0.0f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.38f, 0.33f, 0.52f, 0.72f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.54f, 0.44f, 0.80f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 0.54f, 0.44f, 1.0f));
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
                    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * g_s);
                    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * g_s);
                    ImGui::BeginChild("##ol_players_list", S(list_pw, list_ph), 0, ImGuiWindowFlags_None);
                    ImDrawList *pdl = ImGui::GetWindowDrawList();
                    ImVec2 save_go = g_o;
                    g_o = ImGui::GetCursorScreenPos();
                    for (int oi = 0; oi < pcount; oi++) {
                        int pi = order[oi];
                        const NetLobbyPlayer &pl = plist[pi];
                        float target_y = pi * (prh + 8);
                        if (!s_row_y.count(pl.uid)) s_row_y[pl.uid] = target_y;
                        float &cur_y = s_row_y[pl.uid];
                        cur_y += (target_y - cur_y) * ease;
                        if (fabsf(target_y - cur_y) < 0.4f) cur_y = target_y;
                        if (pl.is_host && !s_was_host[pl.uid]) s_host_glow[pl.uid] = now_sec + 0.9;
                        s_was_host[pl.uid] = pl.is_host;
                        float py = cur_y;
                        float glow = 0.0f;
                        if (s_host_glow.count(pl.uid) && now_sec < s_host_glow[pl.uid])
                            glow = (float)((s_host_glow[pl.uid] - now_sec) / 0.9);
                        ImU32 rbg = glow > 0 ? IM_COL32(255, 137, 111, (int)(16 + 44 * glow)) : IM_COL32(255, 255, 255, 13);
                        ImU32 rbd = glow > 0 ? IM_COL32(255, 152, 128, (int)(120 + 130 * glow)) : C_LINE;
                        panel(pdl, 0, py, row_w, prh, rbg, rbd, 10);
                        bool is_blk = net_lobby_is_blocked(pl.uid);
                        bool pl_spk = (alt != LOBBY_TRADE && al->mic_enabled) && !pl.mic_muted && (pl.is_self || !is_blk) &&
                                      (pl.is_self ? net_voice_self_speaking() : net_voice_is_speaking(pl.uid));
                        if (pl_spk) {
                            ImVec2 spc = P(10, py + prh / 2);
                            pdl->AddCircleFilled(spc, 4.0f * g_s, C_GREEN, 12);
                        }
                        ImVec2 nsz = text(pdl, F_LABEL, 15, 18, py + (prh - text_size(F_LABEL, 15, "A").y) / 2
                                          - (pl.is_self ? 0 : 8), C_TEXT, pl.name);
                        if (!pl.is_self) peer_ping(pdl, F_LABEL, P(18, py+26), 13*g_s, pl.ping_ms);
                        float tag_x = 18 + (pl.is_self ? nsz.x : fmaxf(68, nsz.x)) + 10;
                        if (pl.is_host) {
                            float hbw = text_size(F_LABEL, 12, "Host").x + 18;
                            pdl->AddRectFilled(P(tag_x, py + (prh - 22) / 2), P(tag_x + hbw, py + (prh + 22) / 2),
                                               IM_COL32(255, 137, 111, 44), 11 * g_s);
                            text(pdl, F_LABEL, 12, tag_x + 9, py + (prh - text_size(F_LABEL, 12, "Host").y) / 2,
                                 C_CORAL_HI, "Host");
                            tag_x += hbw + 6;
                        }
                        if (pl.is_self) {
                            float ybw = text_size(F_LABEL, 12, "You").x + 18;
                            pdl->AddRectFilled(P(tag_x, py + (prh - 22) / 2), P(tag_x + ybw, py + (prh + 22) / 2),
                                               IM_COL32(127, 230, 224, 38), 11 * g_s);
                            text(pdl, F_LABEL, 12, tag_x + 9, py + (prh - text_size(F_LABEL, 12, "You").y) / 2,
                                 IM_COL32(127, 230, 224, 255), "You");
                            tag_x += ybw + 6;
                        }
                        if (pl.mic_muted) {
                            float mbw = text_size(F_LABEL, 11, "Muted").x + 16;
                            pdl->AddRectFilled(P(tag_x, py + (prh - 20) / 2), P(tag_x + mbw, py + (prh + 20) / 2),
                                               IM_COL32(255, 137, 111, 38), 10 * g_s);
                            text(pdl, F_LABEL, 11, tag_x + 8, py + (prh - text_size(F_LABEL, 11, "Muted").y) / 2,
                                 C_CORAL_HI, "Muted");
                            tag_x += mbw + 6;
                        }
                        if (!pl.is_self && is_blk) {
                            float bbw = text_size(F_LABEL, 11, "Blocked").x + 16;
                            pdl->AddRectFilled(P(tag_x, py + (prh - 20) / 2), P(tag_x + bbw, py + (prh + 20) / 2),
                                               IM_COL32(255, 116, 120, 38), 10 * g_s);
                            text(pdl, F_LABEL, 11, tag_x + 8, py + (prh - text_size(F_LABEL, 11, "Blocked").y) / 2,
                                 C_RED, "Blocked");
                        }
                        if (!pl.is_self) {
                            ImGui::PushID(1000 + pi);
                            const float bw_i = 34, bh_i = 32, bgap = 6;
                            float bx = row_w - 12 - bw_i;
                            float by = py + (prh - bh_i) / 2;
                            if (am_host && !pl.is_host) {
                                // Host order: [Chat] [Make Host] [Force Mute*] [Block] [Kick] [Ban]
                                if (button("##ban", "", bx, by, bw_i, bh_i, BTN_DANGER, true, IC_BAN, F_LABEL, 16)) ban_idx = pi;
                                if (ImGui::IsItemHovered()) set_icon_tip("Ban");
                                bx -= bw_i + bgap;
                                if (button("##kick", "", bx, by, bw_i, bh_i, BTN_SECONDARY, true, IC_KICK, F_LABEL, 16)) kick_idx = pi;
                                if (ImGui::IsItemHovered()) set_icon_tip("Kick");
                                bx -= bw_i + bgap;
                                if (button("##blk", "", bx, by, bw_i, bh_i, is_blk ? BTN_DANGER : BTN_SECONDARY, true, IC_BLOCK, F_LABEL, 16)) {
                                    block_uid = pl.uid; snprintf(block_name, sizeof block_name, "%s", pl.name);
                                }
                                if (ImGui::IsItemHovered()) set_icon_tip(is_blk ? "Unblock" : "Block chat & mic");
                                bx -= bw_i + bgap;
                                if (alt != LOBBY_TRADE && al->mic_enabled) {
                                    if (button("##fmute", "", bx, by, bw_i, bh_i, pl.mic_muted ? BTN_DANGER : BTN_SECONDARY, true,
                                               pl.mic_muted ? IC_MIC_OFF : IC_MIC, F_LABEL, 15)) mute_idx = pi;
                                    if (ImGui::IsItemHovered()) set_icon_tip(pl.mic_muted ? "Unmute mic" : "Force mute mic");
                                    bx -= bw_i + bgap;
                                }
                                if (button("##mkhost", "", bx, by, bw_i, bh_i, BTN_SECONDARY, true, IC_CROWN, F_LABEL, 16)) host_idx = pi;
                                if (ImGui::IsItemHovered()) set_icon_tip("Make Host");
                                bx -= bw_i + bgap;
                                if (button("##dm", "", bx, by, bw_i, bh_i, BTN_SECONDARY, true, IC_CHAT, F_LABEL, 16)) {
                                    dm_open_uid = pl.uid; snprintf(dm_open_name, sizeof dm_open_name, "%s", pl.name);
                                }
                                if (ImGui::IsItemHovered()) set_icon_tip("Chat");
                            } else {
                                // Non-host order: [Chat] [Block]
                                if (button("##blk", "", bx, by, bw_i, bh_i, is_blk ? BTN_DANGER : BTN_SECONDARY, true, IC_BLOCK, F_LABEL, 16)) {
                                    block_uid = pl.uid; snprintf(block_name, sizeof block_name, "%s", pl.name);
                                }
                                if (ImGui::IsItemHovered()) set_icon_tip(is_blk ? "Unblock" : "Block chat & mic");
                                bx -= bw_i + bgap;
                                if (button("##dm", "", bx, by, bw_i, bh_i, BTN_SECONDARY, true, IC_CHAT, F_LABEL, 16)) {
                                    dm_open_uid = pl.uid; snprintf(dm_open_name, sizeof dm_open_name, "%s", pl.name);
                                }
                                if (ImGui::IsItemHovered()) set_icon_tip("Chat");
                            }
                            ImGui::PopID();
                        }
                    }
                    ImGui::SetCursorScreenPos(P(0, total_list_h > 0 ? total_list_h : 1));
                    ImGui::Dummy(S(row_w, 4));
                    g_o = save_go;
                    ImGui::EndChild();
                    ImGui::PopStyleVar(3);
                    ImGui::PopStyleColor(5);
                    if (icon_tip) online_mini_tooltip(icon_tip, g_s, &tip_p0, &tip_p1);
                    if (dm_open_uid && net_lobby_open_dm(dm_open_uid, dm_open_name)) g_active_dm_uid = dm_open_uid;
                    else if (block_uid) {
                        net_lobby_toggle_block(block_uid, block_name);
                        if (g_active_dm_uid == block_uid) g_active_dm_uid = 0;
                    }
                    else if (mute_idx >= 0) net_lobby_toggle_mic_mute(mute_idx);
                    else if (host_idx >= 0) net_lobby_make_host(host_idx);
                    else if (kick_idx >= 0) net_lobby_kick(kick_idx);
                    else if (ban_idx >= 0) net_lobby_ban(ban_idx);

                    // Right top: separate Lobby ID box
                    float ix = x + players_w + gap_col;
                    float id_card_h = al->is_private ? 136.0f : 112.0f;
                    panel(dl, ix, body_y, right_w, id_card_h, C_PANEL, C_LINE, 14);
                    text(dl, F_SMALL, 12, ix + 22, body_y + 18, C_LILAC, "LOBBY ID");
                    bool id_copied = !g_online_copied_id.empty() && g_online_copied_id == al->id && ImGui::GetTime() < g_online_copied_until;
                    text(dl, F_H2, 26, ix + 22, body_y + 42, C_TEXT, al->id);
                    if (button("##al_copy_id", "", ix + right_w - 22 - 38, body_y + 40, 38, 38, BTN_SECONDARY, true,
                               id_copied ? IC_CHECK : IC_COPY, F_LABEL, 14)) {
                        SDL_SetClipboardText(al->id);
                        g_online_copied_id = al->id;
                        g_online_copied_until = ImGui::GetTime() + 2.0;
                    }
                    if (al->is_private) {
                        icon(dl, IC_LOCK, ix + 30, body_y + 104, 15, C_CORAL_HI);
                        text(dl, F_BODY, 13, ix + 44, body_y + 104 - text_size(F_BODY, 13, "A").y / 2, C_SOFT, "Private lobby");
                    }

                    // Right bottom: Encrypted Lobby Chat card (bottom edge matches Players card bottom edge exactly)
                    float chat_y = body_y + id_card_h + 16.0f;
                    float chat_h = (body_y + body_h) - chat_y;
                    panel(dl, ix, chat_y, right_w, chat_h, C_PANEL, C_LINE, 14);

                    // Chat tabs strip (replaces the Chat header label when one or more 1-on-1 DM tabs are open)
                    static uint32_t g_last_pub_seq = 0;
                    static bool g_pub_unread = false;
                    uint32_t cur_pub_seq = net_lobby_chat_seq();
                    if (g_active_dm_uid == 0) { g_last_pub_seq = cur_pub_seq; g_pub_unread = false; }
                    else if (cur_pub_seq != g_last_pub_seq) { g_pub_unread = true; }
                    NetDmTab dm_tabs[NET_LOBBY_MAX_DM_TABS];
                    int dm_count = net_lobby_get_dm_tabs(dm_tabs, NET_LOBBY_MAX_DM_TABS);
                    char active_dm_name[16] = "";
                    if (g_active_dm_uid != 0) {
                        bool found = false;
                        for (int ti = 0; ti < dm_count; ti++) {
                            if (dm_tabs[ti].peer_uid == g_active_dm_uid) {
                                found = true;
                                snprintf(active_dm_name, sizeof active_dm_name, "%s", dm_tabs[ti].peer_name);
                                net_lobby_mark_dm_read(g_active_dm_uid);
                                break;
                            }
                        }
                        if (!found) { g_active_dm_uid = 0; g_last_pub_seq = cur_pub_seq; g_pub_unread = false; }
                    }
                    if (dm_count == 0) {
                        ImVec2 ch_t = text(dl, F_H2, 18, ix + 20, chat_y + 14, C_TEXT, "Chat");
                        float lock_x = ix + 20 + ch_t.x + 12;
                        icon(dl, IC_LOCK, lock_x + 6, chat_y + 14 + ch_t.y / 2, 13, C_GREEN);
                        text(dl, F_SMALL, 11, lock_x + 18, chat_y + 14 + ch_t.y / 2 - text_size(F_SMALL, 11, "E").y / 2, C_GREEN, "Encrypted");
                    } else {
                        ImGui::SetCursorScreenPos(P(ix + 14, chat_y + 12));
                        ImGui::BeginChild("##ol_chat_tabs", S(right_w - 28, 30), 0,
                                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                        ImGui::SetWindowFontScale(4.0f / 3.0f);
                        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
                            float mw = ImGui::GetIO().MouseWheel;
                            float mwh = ImGui::GetIO().MouseWheelH;
                            if (mw != 0.0f || mwh != 0.0f) {
                                float next_x = ImGui::GetScrollX() + (mwh != 0.0f ? -mwh : -mw) * 48.0f * g_s;
                                float max_x = ImGui::GetScrollMaxX();
                                if (next_x < 0.0f) next_x = 0.0f;
                                if (next_x > max_x) next_x = max_x;
                                ImGui::SetScrollX(next_x);
                            }
                        }
                        ImDrawList *tdl = ImGui::GetWindowDrawList();
                        auto draw_chat_tab = [&](const char *tid, const char *label, bool active, int unread, bool closable, bool *out_close) {
                            ImVec2 tp0 = ImGui::GetCursorScreenPos();
                            ImVec2 lsz = F_LABEL->CalcTextSizeA(12.5f * g_fb * g_s, FLT_MAX, 0, label);
                            float tw = lsz.x + (closable ? 36.0f : 20.0f) * g_s + (unread > 0 && !active ? 10.0f * g_s : 0.0f);
                            float th = 26.0f * g_s;
                            ImVec2 tp1(tp0.x + tw, tp0.y + th);
                            bool clicked = ImGui::InvisibleButton(tid, ImVec2(tw - (closable ? 18 * g_s : 0), th));
                            bool hot = ImGui::IsItemHovered();
                            if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            tdl->AddRectFilled(tp0, tp1, active ? IM_COL32(255, 137, 111, 44) : hot ? IM_COL32(255, 255, 255, 22) : IM_COL32(255, 255, 255, 10), 7 * g_s);
                            if (active) tdl->AddRect(tp0, tp1, IM_COL32(255, 137, 111, 140), 7 * g_s, 0, 1.0f * g_s);
                            tdl->AddText(F_LABEL, 12.5f * g_fb * g_s, ImVec2(tp0.x + 10 * g_s, tp0.y + (th - lsz.y) * 0.5f),
                                         active ? C_CORAL_HI : C_SOFT, label);
                            float cx_off = tp0.x + 10 * g_s + lsz.x;
                            if (unread > 0 && !active) {
                                tdl->AddCircleFilled(ImVec2(cx_off + 7 * g_s, tp0.y + th * 0.5f), 3.4f * g_s, C_CORAL, 12);
                                cx_off += 11 * g_s;
                            }
                            if (closable && out_close) {
                                char cid[32]; snprintf(cid, sizeof cid, "%s_x", tid);
                                ImGui::SetCursorScreenPos(ImVec2(tp1.x - 19 * g_s, tp0.y));
                                *out_close = ImGui::InvisibleButton(cid, ImVec2(19 * g_s, th));
                                bool xh = ImGui::IsItemHovered();
                                if (xh) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                draw_round_icon_local(tdl, IC_CLOSE, ImVec2(tp1.x - 9.5f * g_s, tp0.y + th * 0.5f), 9.5f * g_s, xh ? C_RED : C_MUTED);
                            }
                            ImGui::SetCursorScreenPos(ImVec2(tp1.x + 6 * g_s, tp0.y));
                            return clicked;
                        };
                        if (draw_chat_tab("##ct_pub", "Public", g_active_dm_uid == 0, g_pub_unread ? 1 : 0, false, NULL)) {
                            g_active_dm_uid = 0;
                            g_last_pub_seq = cur_pub_seq;
                            g_pub_unread = false;
                        }
                        uint64_t close_uid = 0;
                        for (int ti = 0; ti < dm_count; ti++) {
                            char tid[32]; snprintf(tid, sizeof tid, "##ct_dm_%d", ti);
                            bool cl_tab = false;
                            if (draw_chat_tab(tid, dm_tabs[ti].peer_name, g_active_dm_uid == dm_tabs[ti].peer_uid,
                                              dm_tabs[ti].unread, true, &cl_tab)) {
                                g_active_dm_uid = dm_tabs[ti].peer_uid;
                                net_lobby_mark_dm_read(g_active_dm_uid);
                            }
                            if (cl_tab) close_uid = dm_tabs[ti].peer_uid;
                        }
                        if (close_uid) {
                            net_lobby_close_dm(close_uid);
                            if (g_active_dm_uid == close_uid) g_active_dm_uid = 0;
                        }
                        ImGui::Dummy(ImVec2(1, 1));
                        ImGui::EndChild();
                    }
                    dl->AddLine(P(ix + 16, chat_y + 46), P(ix + right_w - 16, chat_y + 46), C_LINE, 1.0f * g_s);
                    float tab_bar_h = 0.0f;

                    // Scrollable messages list (Public or active 1-on-1 DM tab)
                    float composer_h = 46.0f;
                    float msgs_y = chat_y + 52.0f + tab_bar_h;
                    float msgs_h = chat_h - 52.0f - tab_bar_h - composer_h - 10.0f;
                    static int last_chat_count = 0;
                    static uint64_t last_chat_tab = 0;
                    NetChatMsg cmsgs[NET_LOBBY_MAX_CHAT];
                    int ccount = (g_active_dm_uid == 0)
                        ? net_lobby_get_chat(cmsgs, NET_LOBBY_MAX_CHAT)
                        : net_lobby_get_dm_chat(g_active_dm_uid, cmsgs, NET_LOBBY_MAX_CHAT);

                    ImGui::SetCursorScreenPos(P(ix + 14, msgs_y));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.11f, 0.09f, 0.19f, 0.0f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.38f, 0.33f, 0.52f, 0.72f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.54f, 0.44f, 0.80f));
                    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 0.54f, 0.44f, 1.0f));
                    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * g_s);
                    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * g_s);
                    ImGui::BeginChild("##ol_chat_msgs", S(right_w - 28, msgs_h), 0, ImGuiWindowFlags_None);
                    ImGui::SetWindowFontScale(4.0f / 3.0f);
                    ImGui::PushFont(F_BODY);
                    ImGui::PushTextWrapPos(0.0f);
                    if (g_active_dm_uid != 0 && ccount == 0) {
                        ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "Private encrypted chat with %s.", active_dm_name);
                    }
                    for (int ci = 0; ci < ccount; ci++) {
                        const NetChatMsg &m = cmsgs[ci];
                        if (m.is_system) {
                            ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "%s", m.text);
                        } else {
                            ImVec4 sc = m.is_self ? ImVec4(1.0f, 0.776f, 0.561f, 1.0f) : ImVec4(0.741f, 0.682f, 1.0f, 1.0f);
                            ImGui::TextColored(sc, "%s:", m.sender);
                            ImGui::SameLine(0, 5 * g_s);
                            ImGui::TextWrapped("%s", m.text);
                        }
                        ImGui::Dummy(ImVec2(0, 2 * g_s));
                    }
                    ImGui::PopTextWrapPos();
                    ImGui::PopFont();
                    if (ccount > last_chat_count || last_chat_tab != g_active_dm_uid) ImGui::SetScrollHereY(1.0f);
                    last_chat_count = ccount;
                    last_chat_tab = g_active_dm_uid;
                    ImGui::EndChild();
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(5);

                    // Chat input + Send icon button (greyed out / Send hidden when chat disabled by host)
                    float comp_y = chat_y + chat_h - composer_h;
                    float send_w = 38.0f;
                    bool can_type = al->chat_enabled && (g_active_dm_uid == 0 || !net_lobby_is_blocked(g_active_dm_uid));
                    float input_w = can_type ? (right_w - 28 - send_w - 8) : (right_w - 28);
                    char dm_hint[48];
                    snprintf(dm_hint, sizeof dm_hint, "Message %s...", active_dm_name[0] ? active_dm_name : "player");
                    ImGui::SetCursorScreenPos(P(ix + 14, comp_y + 4));
                    ImGui::BeginDisabled(!can_type);
                    bool send_enter = online_input_styled("##ol_chat_in", g_online_chat_input, sizeof g_online_chat_input,
                                                          ImGuiInputTextFlags_EnterReturnsTrue,
                                                          !al->chat_enabled ? "Chat is disabled by host"
                                                          : !can_type ? "Player is blocked"
                                                          : g_active_dm_uid == 0 ? "Type a message..." : dm_hint,
                                                          "Chat", input_w * g_s, 36 * g_s, g_s);
                    ImGui::EndDisabled();
                    if (can_type) {
                        bool send_click = button("##ol_chat_send", "", ix + 14 + input_w + 8, comp_y + 4, send_w, 36,
                                                 BTN_PRIMARY, true, IC_SEND, F_LABEL, 14);
                        if ((send_enter || send_click) && g_online_chat_input[0]) {
                            bool sent = (g_active_dm_uid == 0)
                                ? net_lobby_send_chat(g_online_chat_input)
                                : net_lobby_send_dm(g_active_dm_uid, g_online_chat_input);
                            if (sent) g_online_chat_input[0] = 0;
                        }
                    }

                    if (open_edit) ImGui::OpenPopup("##online_edit"), open_edit = false;
                    if (open_exit) ImGui::OpenPopup("##online_exit"), open_exit = false;
                    if (open_report) ImGui::OpenPopup("##online_report"), open_report = false;
                    render_create_edit_modal("##online_edit", true, pcount < 2 ? 2 : pcount);
                    if (begin_online_modal("##online_exit", s, 420.0f)) {
                        bool x_closed = online_modal_header("Leave Lobby?", C_CORAL_HI, NULL, s);
                        ImGui::PushFont(F_BODY);
                        ImGui::TextWrapped("Are you sure you want to leave \"%s\"?", al->name);
                        ImGui::PopFont();
                        ImGui::Dummy(ImVec2(0, 14 * s));
                        float abw = (ImGui::GetContentRegionAvail().x - 12 * s) * 0.5f;
                        if (online_modal_btn("##ex_leave", "Leave", abw, 42 * s, true, s)) {
                            std::string left_name = al->name, left_id = al->id;
                            net_lobby_leave();
                            g_online_msg = "Left lobby \"" + left_name + "\" (" + left_id + ")";
                            g_online_msg_err = false;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine(0, 12 * s);
                        if (online_modal_btn("##ex_cancel", "Cancel", abw, 42 * s, false, s) || x_closed ||
                            ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
                            ImGui::CloseCurrentPopup();
                        end_online_modal();
                    }
                    render_report_modal("##online_report");

                    bar = g_online_msg.empty() ? Status{C_GREEN, std::string("In lobby: ") + al->name + " (" + al->id + ") \xC2\xB7 Encrypted chat"}
                                               : Status{g_online_msg_err ? C_RED : C_GREEN, g_online_msg};
                    if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
                } else {
                    // ---- Lobby Browser Listing (live UDP beacons on port 47900)
                    NetLobbyInfo raw_lobbies[NET_LOBBY_MAX_LIST];
                    int raw_count = net_lobby_get_lobbies(raw_lobbies, NET_LOBBY_MAX_LIST);
                    std::vector<int> filtered;
                    std::string fid_q = online_trim(g_online_filter_id);
                    for (char &ch : fid_q) ch = (char)toupper((unsigned char)ch);
                    int flv = atoi(g_online_filter_level);
                    if (flv < 1 || flv > 100) flv = 0;
                    for (int i = 0; i < raw_count; i++) {
                        const NetLobbyInfo &l = raw_lobbies[i];
                        if (online_is_blocked(l.id)) continue;
                        if (g_online_filter_type >= 0 && (int)l.type != g_online_filter_type) continue;
                        if (g_online_filter_vis == 0 && l.is_private) continue;
                        if (g_online_filter_vis == 1 && !l.is_private) continue;
                        if (!fid_q.empty() && std::string(l.id).find(fid_q) == std::string::npos) continue;
                        if (g_online_filter_mission > 0) {
                            int lm = (l.type == LOBBY_TRADE || l.free_for_all) ? 0 : (int)l.mission_req;
                            if (lm > g_online_filter_mission) continue;
                        }
                        if (g_online_filter_rank >= 0 && (int)l.star_req > g_online_filter_rank) continue;
                        if (flv > 0 && (l.level_cap == 0 || (int)l.level_cap > flv)) continue;
                        if (g_online_filter_chat && !l.chat_enabled) continue;
                        if (g_online_filter_mic && (l.type == LOBBY_TRADE || !l.mic_enabled)) continue;
                        filtered.push_back(i);
                    }
                    if (g_online_filter_mission > 0 || g_online_filter_rank >= 0 || flv > 0) {
                        std::stable_sort(filtered.begin(), filtered.end(), [&](int a, int b) {
                            const NetLobbyInfo &la = raw_lobbies[a], &lb = raw_lobbies[b];
                            if (g_online_filter_mission > 0) {
                                int ma = (la.type == LOBBY_TRADE || la.free_for_all) ? 0 : (int)la.mission_req;
                                int mb = (lb.type == LOBBY_TRADE || lb.free_for_all) ? 0 : (int)lb.mission_req;
                                if (ma != mb) return ma > mb;
                            }
                            if (g_online_filter_rank >= 0 && la.star_req != lb.star_req)
                                return la.star_req > lb.star_req;
                            if (flv > 0 && la.level_cap != lb.level_cap)
                                return la.level_cap > lb.level_cap;
                            return false;
                        });
                    }
                    int total = (int)filtered.size();
                    int total_pages = (total + ONLINE_PAGE_SIZE - 1) / ONLINE_PAGE_SIZE;
                    if (total_pages < 1) total_pages = 1;
                    if (g_online_page >= total_pages) g_online_page = total_pages - 1;
                    if (g_online_page < 0) g_online_page = 0;

                    float x = 56, w = W_ - 112, y = 80;
                    ImVec2 ts = text(dl, F_H1, 34, x, y + 2, C_TEXT, "Online Multiplayer");
                    char cnt[64];
                    snprintf(cnt, sizeof cnt, total == 1 ? "1 lobby" : "%d lobbies", total);
                    float cnt_w = text_size(F_LABEL, 13, cnt).x + 24;
                    dl->AddRectFilled(P(x + ts.x + 14, y + ts.y / 2 - 11), P(x + ts.x + 14 + cnt_w, y + ts.y / 2 + 15),
                                      IM_COL32(189, 174, 255, 40), 13 * g_s);
                    text(dl, F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 + 2 - text_size(F_LABEL, 13, cnt).y / 2,
                         IM_COL32(127, 230, 224, 255), cnt);

                    bool filter_active = g_online_filter_type >= 0 || g_online_filter_vis >= 0 || !fid_q.empty()
                                      || g_online_filter_mission > 0 || g_online_filter_rank >= 0 || flv > 0
                                      || g_online_filter_chat || g_online_filter_mic;
                    auto btn_w = [&](const char *lbl, float fs, float h) {
                        float isz = fs * 1.15f, pad = h * 0.42f, gap = isz * 0.55f;
                        return text_size(F_LABEL, fs, lbl).x + 2 * pad + isz + gap + 6;
                    };
                    float bw_filter = fmaxf(104, btn_w("Filter", 14, 40));
                    float bw_refresh = fmaxf(116, btn_w("Refresh", 14, 40));
                    float bw_create = fmaxf(112, btn_w("Create", 14, 40));
                    float bgap = 8;
                    float rx = x + w - bw_filter;
                    if (button("##ol_filter", "Filter", rx, y + 3, bw_filter, 40, BTN_SECONDARY, true, IC_FILTER, F_LABEL, 14))
                        open_filter = true;
                    if (filter_active) dl->AddCircleFilled(P(rx + bw_filter - 10, y + 11), 4 * g_s, C_CORAL);
                    rx -= bw_refresh + bgap;
                    if (button("##ol_refresh", "Refresh", rx, y + 3, bw_refresh, 40, BTN_SECONDARY, true, IC_REFRESH, F_LABEL, 14))
                        net_lobby_refresh();
                    rx -= bw_create + bgap;
                    if (button("##ol_create", "Create", rx, y + 3, bw_create, 40, BTN_PRIMARY, true, IC_PLUS, F_LABEL, 14)) {
                        cr_name[0] = 0;
                        cr_pass[0] = 0;
                        cr_lvlcap[0] = 0;
                        cr_max_players = 4;
                        snprintf(cr_maxp_buf, sizeof cr_maxp_buf, "%d", cr_max_players);
                        cr_type = LOBBY_CASUAL;
                        cr_private = false;
                        cr_ffa = false;
                        cr_stars = true;
                        cr_chat = true;
                        cr_mic = false;
                        cr_err.clear();
                        edit_from_promote = false;
                        open_create = true;
                    }

                    // Column labels bar (hidden while refreshing or when list is empty)
                    bool refreshing = net_lobby_is_refreshing();
                    y += 52;
                    float col_lock = 14, col_name = 40, col_type = w * 0.23f, col_req = w * 0.31f;
                    float col_host = w * 0.45f, col_feat = w * 0.57f, col_id = w * 0.66f, col_players = w * 0.78f;
                    if (!refreshing && total > 0) {
                        text(dl, F_SMALL, 11, x + col_name, y, C_MUTED, "LOBBY");
                        text(dl, F_SMALL, 11, x + col_type, y, C_MUTED, "TYPE");
                        text(dl, F_SMALL, 11, x + col_req, y, C_MUTED, "REQUIREMENT");
                        text(dl, F_SMALL, 11, x + col_host, y, C_MUTED, "HOST");
                        text(dl, F_SMALL, 11, x + col_feat, y, C_MUTED, "FEATURES");
                        text(dl, F_SMALL, 11, x + col_id, y, C_MUTED, "LOBBY ID");
                        text(dl, F_SMALL, 11, x + col_players, y, C_MUTED, "PLAYERS");
                        float act_lbl_w = text_size(F_SMALL, 11, "ACTIONS").x;
                        text(dl, F_SMALL, 11, x + w - 16 - act_lbl_w, y, C_MUTED, "ACTIONS");
                    }
                    y += 20;

                    float footer_h = 44;
                    float list_h = H_ - 48 - 10 - footer_h - 8 - y;
                    int start = g_online_page * ONLINE_PAGE_SIZE;
                    int end = start + ONLINE_PAGE_SIZE;
                    if (end > total) end = total;

                    ImGui::SetCursorScreenPos(P(x, y));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                    ImGui::BeginChild("##online_list", S(w, list_h), 0, ImGuiWindowFlags_NavFlattened);
                    ImDrawList *cl = ImGui::GetWindowDrawList();
                    if (refreshing) {
                        // Three vertical pill dots: one grows in height, then passes to the next in a loop
                        float cx0 = x + w / 2.0f, cy0 = y + list_h / 2.0f;
                        double cycle = fmod(ImGui::GetTime() * 1.15, 1.0) * 3.0;
                        for (int d = 0; d < 3; d++) {
                            double dist = fabs(cycle - d);
                            if (dist > 1.5) dist = 3.0 - dist;
                            float grow = (float)fmax(0.0, 1.0 - dist * 1.15);
                            grow = grow * grow * (3.0f - 2.0f * grow); // smoothstep
                            float bw = 10.0f, bh = 10.0f + grow * 20.0f;
                            float bx = cx0 + (d - 1) * 22.0f - bw * 0.5f;
                            float by = cy0 - bh * 0.5f;
                            int alpha = 105 + (int)(150.0f * grow);
                            cl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), IM_COL32(255, 137, 111, alpha), (bw * 0.5f) * g_s);
                        }
                        text(cl, F_BODY, 14, cx0 - text_size(F_BODY, 14, "Scanning local LAN...").x / 2, cy0 + 26, C_MUTED, "Scanning local LAN...");
                    } else if (total == 0) {
                        const char *empty_msg = filter_active
                            ? "No lobbies match your current filter."
                            : "No lobbies found";
                        const char *sub_msg = filter_active
                            ? ""
                            : "Create a lobby above, or connect with friends on a private network (ZeroTier, Tailscale, Radmin).";
                        ImVec2 esz = text_size(F_H2, 20, empty_msg);
                        ImVec2 ssz = sub_msg[0] ? text_size(F_BODY, 14, sub_msg) : ImVec2(0, 0);
                        float total_h = esz.y + (sub_msg[0] ? 10 + ssz.y : 0);
                        float cy0 = y + (list_h - total_h) / 2.0f;
                        text(cl, F_H2, 20, x + (w - esz.x) / 2.0f, cy0, C_TEXT, empty_msg);
                        if (sub_msg[0])
                            text(cl, F_BODY, 14, x + (w - ssz.x) / 2.0f, cy0 + esz.y + 10, C_MUTED, sub_msg);
                    }
                    float rh = 42, rgap = 4;
                    for (int row = refreshing ? end : start; row < end; row++) {
                        int idx = filtered[row];
                        const NetLobbyInfo &l = raw_lobbies[idx];
                        ImVec2 o = ImGui::GetCursorScreenPos();
                        ImVec2 save_o = g_o;
                        g_o = o;
                        float rw = total > 0 && (end - start) * (rh + rgap) > list_h ? w - 14 : w;

                        cl->AddRectFilled(P(0, 0), P(rw, rh), C_PANEL, 10 * g_s);
                        cl->AddRect(P(0, 0), P(rw, rh), C_LINE, 10 * g_s, 0, 1.0f * g_s);

                        if (l.is_private)
                            icon(cl, IC_LOCK, col_lock + 10, rh / 2, 16, C_CORAL_HI);

                        float name_max = col_type - col_name - (l.report_count > 2 ? 52 : 12);
                        cl->PushClipRect(P(col_name, 0), P(col_name + name_max, rh), true);
                        ImVec2 lnm_sz = text(cl, F_LABEL, 14, col_name, (rh - text_size(F_LABEL, 14, "A").y) / 2, C_TEXT, l.name);
                        cl->PopClipRect();
                        if (l.report_count > 2) {
                            char rlbl[8];
                            snprintf(rlbl, sizeof rlbl, l.report_count >= 5 ? "5+" : "%u", l.report_count);
                            ImVec2 rlsz = text_size(F_SMALL, 11, rlbl);
                            float wrx = col_name + fminf(lnm_sz.x, name_max) + 8;
                            float wrw = 20.0f + rlsz.x + 8.0f;
                            float wry = (rh - 22) / 2;
                            ImVec2 mp = ImGui::GetIO().MousePos;
                            ImVec2 wp0 = P(wrx, wry), wp1 = P(wrx + wrw, wry + 22);
                            bool whot = (mp.x >= wp0.x && mp.x <= wp1.x && mp.y >= wp0.y && mp.y <= wp1.y);
                            cl->AddRectFilled(wp0, wp1, whot ? IM_COL32(255, 116, 120, 80) : IM_COL32(255, 116, 120, 42), 9 * g_s);
                            icon(cl, IC_WARN, wrx + 10.5f, rh / 2, 12.0f, C_RED);
                            text(cl, F_SMALL, 11, wrx + 20.0f, (rh - rlsz.y) / 2, C_RED, rlbl);
                            if (whot) {
                                char rt[48], s1[192] = "", s2[192] = "";
                                snprintf(rt, sizeof rt, l.report_count >= 5 ? "5+ reports on this lobby" : "%u reports on this lobby", l.report_count);
                                int added = 0;
                                size_t o1 = 0, o2 = 0;
                                for (int ri = 0; ri < 5; ri++) {
                                    if (!l.report_reasons[ri]) continue;
                                    if (added < 2) o1 += snprintf(s1 + o1, sizeof s1 - o1, "%s\xE2\x80\xA2 %s (%u)", o1 ? "   " : "", k_rep_reasons[ri], l.report_reasons[ri]);
                                    else o2 += snprintf(s2 + o2, sizeof s2 - o2, "%s\xE2\x80\xA2 %s (%u)", o2 ? "   " : "", k_rep_reasons[ri], l.report_reasons[ri]);
                                    added++;
                                }
                                if (!o1) snprintf(s1, sizeof s1, "\xE2\x80\xA2 Reported by multiple players");
                                const char *more = l.report_count >= 5 ? "and more..." : NULL;
                                ImVec2 rp0 = P(wrx, 6), rp1 = P(wrx + wrw, rh - 6);
                                online_tooltip(rt, s1, s2[0] ? s2 : NULL, g_s, more, &rp0, &rp1);
                            }
                        }

                        LobbyType lt = (LobbyType)(l.type <= 2 ? l.type : 0);
                        const char *tl = lobby_type_label(lt);
                        ImVec2 tsz = text_size(F_LABEL, 12, tl);
                        float pw = tsz.x + 20, ph = 22, py = (rh - ph) / 2;
                        cl->AddRectFilled(P(col_type, py), P(col_type + pw, py + ph), lobby_type_bg(lt), 11 * g_s);
                        text(cl, F_LABEL, 12, col_type + 10, py + (ph - tsz.y) / 2, lobby_type_fg(lt), tl);

                        // Requirement column: Mission # / FFA + Level cap + Galaxy Rank + hover info tooltip (matches preview 1:1)
                        char req_buf[64] = "";
                        size_t rq = 0;
                        if (lt == LOBBY_TRADE || l.free_for_all || l.mission_req == 0) rq += snprintf(req_buf + rq, sizeof req_buf - rq, "FFA");
                        else rq += snprintf(req_buf + rq, sizeof req_buf - rq, "M#%u", l.mission_req);
                        if (l.level_cap > 0) rq += snprintf(req_buf + rq, sizeof req_buf - rq, " \xC2\xB7 Lv.%u", l.level_cap);
                        if (l.enforce_stars) rq += snprintf(req_buf + rq, sizeof req_buf - rq, " \xC2\xB7 \xE2\x98\x85%u", l.star_req);
                        ImVec2 rsz = text(cl, F_BODY, 13, col_req, (rh - text_size(F_BODY, 13, "A").y) / 2, C_SOFT, req_buf);
                        if (lt != LOBBY_TRADE && !l.free_for_all && l.mission_req >= 1 && l.mission_req <= 27) {
                            float ix_ic = col_req + rsz.x + 12, iy_ic = rh / 2;
                            ImVec2 mp = ImGui::GetIO().MousePos;
                            ImVec2 ic_s = P(ix_ic, iy_ic);
                            bool ihot = fabsf(mp.x - ic_s.x) <= 10 * g_s && fabsf(mp.y - ic_s.y) <= 10 * g_s;
                            icon(cl, IC_INFO, ix_ic, iy_ic, 14, ihot ? C_CORAL_HI : C_LILAC);
                            if (ihot) {
                                char tt[96], s1[96], s2[96] = "";
                                snprintf(tt, sizeof tt, "Mission %u: %s", l.mission_req, pla_mission_title(l.mission_req));
                                snprintf(s1, sizeof s1, "Only players on Mission %u or earlier can join.", l.mission_req);
                                size_t o2 = 0;
                                if (l.level_cap > 0) o2 += snprintf(s2 + o2, sizeof s2 - o2, "Lv. %u cap (Party & Boxes)", l.level_cap);
                                if (l.enforce_stars) o2 += snprintf(s2 + o2, sizeof s2 - o2, "%sMax Galaxy Rank: \xE2\x98\x85%u", o2 ? "  \xC2\xB7  " : "", l.star_req);
                                ImVec2 ip0 = P(ix_ic - 10, 6), ip1 = P(ix_ic + 10, rh - 6);
                                online_tooltip(tt, s1, s2[0] ? s2 : NULL, g_s, NULL, &ip0, &ip1);
                            }
                        }

                        // Host name (Trainer IDs hidden in UI to prevent spoofing)
                        cl->PushClipRect(P(col_host, 0), P(col_feat - 10, rh), true);
                        text(cl, F_BODY, 14, col_host, (rh - text_size(F_BODY, 14, "A").y) / 2, C_SOFT, l.host_display);
                        cl->PopClipRect();

                        // Features column: Chat + Mic icons (green = enabled, red slashed = disabled)
                        {
                            bool f_chat = l.chat_enabled;
                            bool f_mic = (lt != LOBBY_TRADE) && l.mic_enabled;
                            ImVec2 mp = ImGui::GetIO().MousePos;
                            float cx_ch = col_feat + 14, cy_ch = rh / 2;
                            icon(cl, f_chat ? IC_CHAT : IC_CHAT_OFF, cx_ch, cy_ch, 16, f_chat ? C_GREEN : C_RED);
                            ImVec2 ch_p0 = P(cx_ch - 10, 6), ch_p1 = P(cx_ch + 10, rh - 6);
                            if (mp.x >= ch_p0.x && mp.x <= ch_p1.x && mp.y >= ch_p0.y && mp.y <= ch_p1.y)
                                online_mini_tooltip(f_chat ? "Chat enabled" : "Chat disabled", g_s, &ch_p0, &ch_p1);
                            float cx_mc = col_feat + 42, cy_mc = rh / 2;
                            icon(cl, f_mic ? IC_MIC : IC_MIC_OFF, cx_mc, cy_mc, 16, f_mic ? C_GREEN : C_RED);
                            ImVec2 mc_p0 = P(cx_mc - 10, 6), mc_p1 = P(cx_mc + 10, rh - 6);
                            if (mp.x >= mc_p0.x && mp.x <= mc_p1.x && mp.y >= mc_p0.y && mp.y <= mc_p1.y)
                                online_mini_tooltip(f_mic ? "Mic enabled" : "Mic disabled", g_s, &mc_p0, &mc_p1);
                        }

                        ImVec2 id_sz = text(cl, F_LABEL, 13, col_id, (rh - text_size(F_LABEL, 13, "A").y) / 2, C_LILAC, l.id);
                        ImGui::PushID(idx);
                        bool is_copied = !g_online_copied_id.empty() && g_online_copied_id == l.id && ImGui::GetTime() < g_online_copied_until;
                        if (button("##copy_id", "", col_id + id_sz.x + 6, (rh - 24) / 2, 24, 24, BTN_GHOST, true,
                                   is_copied ? IC_CHECK : IC_COPY, F_LABEL, 12)) {
                            SDL_SetClipboardText(l.id);
                            g_online_copied_id = l.id;
                            g_online_copied_until = ImGui::GetTime() + 2.0;
                        }

                        char pc[24];
                        snprintf(pc, sizeof pc, "%d/%d", l.current, l.max_players);
                        icon(cl, IC_USERS, col_players + 9, rh / 2, 16, C_MUTED);
                        text(cl, F_BODY, 14, col_players + 24, (rh - text_size(F_BODY, 14, "A").y) / 2, C_TEXT, pc);

                        float bx_block = rw - 10 - 34;
                        bool can_rep = net_lobby_has_joined(l.id) && !net_lobby_has_reported(l.id);
                        float bx_report = bx_block - 6 - 34;
                        float bx_join = (can_rep ? bx_report : bx_block) - 6 - 34;
                        if (button("##join", "", bx_join, (rh - 30) / 2, 34, 30, BTN_SECONDARY, l.current < l.max_players, IC_JOIN, F_LABEL, 14)) {
                            if (l.is_private) {
                                join_target = l;
                                join_pass[0] = 0;
                                join_err.clear();
                                open_join = true;
                            } else {
                                net_lobby_join(&l, g_online_profile.name, g_online_profile.tid, "",
                                               g_online_profile.mission_num, g_online_profile.max_pkmn_level,
                                               (uint8_t)(g_online_profile.team_rank <= 10 ? g_online_profile.team_rank : 10),
                                               g_online_profile.save_valid, g_online_profile.party_check, g_online_profile.party_check_count);
                            }
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                            online_mini_tooltip(l.current < l.max_players ? "Join lobby" : "Lobby full", g_s);
                        if (can_rep) {
                            if (button("##report", "", bx_report, (rh - 30) / 2, 34, 30, BTN_DANGER, true, IC_FLAG, F_LABEL, 14)) {
                                snprintf(rep_target_name, sizeof rep_target_name, "%s", l.name);
                                snprintf(rep_target_id, sizeof rep_target_id, "%s", l.id);
                                rep_reason = -1;
                                rep_err.clear();
                                open_report = true;
                            }
                            if (ImGui::IsItemHovered()) online_mini_tooltip("Report lobby", g_s);
                        }
                        if (button("##block", "", bx_block, (rh - 30) / 2, 34, 30, BTN_DANGER, true, IC_BLOCK, F_LABEL, 14)) {
                            g_online_blocked_ids.push_back(l.id);
                            g_online_msg = std::string("Blocked lobby \"") + l.name + "\" (" + l.id + ")";
                            g_online_msg_err = false;
                        }
                        if (ImGui::IsItemHovered()) online_mini_tooltip("Hide lobby", g_s);
                        ImGui::PopID();

                        g_o = save_o;
                        ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + rgap) * g_s));
                        ImGui::Dummy(ImVec2(1, 0));
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleColor();

                    // Pagination bar (only shown when lobbies exist)
                    if (!refreshing && total > 0) {
                    float fy = H_ - 48 - 10 - footer_h;
                    panel(dl, x, fy, w, footer_h, IM_COL32(37, 32, 57, 175), C_LINE, 10);
                    char range_t[64];
                    snprintf(range_t, sizeof range_t, "Showing %d\xE2\x80\x93%d of %d", start + 1, end, total);
                    text(dl, F_BODY, 13, x + 16, fy + (footer_h - text_size(F_BODY, 13, "A").y) / 2, C_MUTED, range_t);

                    float pbtn_w = 88, pbtn_h = 30, pby = fy + (footer_h - pbtn_h) / 2;
                    float prx = x + w - 12 - pbtn_w;
                    if (button("##ol_next", "Next", prx, pby, pbtn_w, pbtn_h, BTN_SECONDARY, g_online_page + 1 < total_pages,
                               IC_CHEV_RIGHT, F_LABEL, 13))
                        g_online_page++;
                    char pg_t[48];
                    snprintf(pg_t, sizeof pg_t, "Page %d / %d", g_online_page + 1, total_pages);
                    ImVec2 pgsz = text_size(F_LABEL, 13, pg_t);
                    prx -= pgsz.x + 22;
                    text(dl, F_LABEL, 13, prx + 4, fy + (footer_h - pgsz.y) / 2, C_TEXT, pg_t);
                    prx -= pbtn_w + 12;
                    if (button("##ol_prev", "Prev", prx, pby, pbtn_w, pbtn_h, BTN_SECONDARY, g_online_page > 0,
                               IC_CHEV_LEFT, F_LABEL, 13))
                        g_online_page--;
                    }

                    if (open_create) ImGui::OpenPopup("##online_create"), open_create = false;
                    if (open_filter) ImGui::OpenPopup("##online_filter"), open_filter = false;
                    if (open_join) ImGui::OpenPopup("##online_join"), open_join = false;
                    if (open_report) ImGui::OpenPopup("##online_report"), open_report = false;
                    if (g_show_banned_modal) ImGui::OpenPopup("##online_banned"), g_show_banned_modal = false;

                    if (begin_online_modal("##online_banned", s, 400.0f)) {
                        bool x_closed = online_modal_header("Banned", C_RED, NULL, s);
                        ImGui::PushFont(F_BODY);
                        ImGui::TextWrapped("%s", "You are banned from this lobby.");
                        ImGui::PopFont();
                        ImGui::Dummy(ImVec2(0, 14 * s));
                        if (online_modal_btn("##ban_ok", "OK", ImGui::GetContentRegionAvail().x, 42 * s, true, s) || x_closed ||
                            ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_Enter, false))
                            ImGui::CloseCurrentPopup();
                        end_online_modal();
                    }

                    // ---- Create Lobby Modal (1:1 with OnlinePreview.cs)
                    render_create_edit_modal("##online_create", false, 2);

                    // ---- Join Private Lobby Modal (nonce challenge-response over UDP)
                    if (begin_online_modal("##online_join", s, 420.0f)) {
                        char jsub[128];
                        snprintf(jsub, sizeof jsub, "%s  (%s)  \xC2\xB7  Host: %s  \xC2\xB7  %d/%d",
                                 join_target.name, join_target.id, join_target.host_display,
                                 join_target.current, join_target.max_players);
                        bool x_closed = online_modal_header("Private Lobby", C_CORAL_HI, jsub, s);
                        float cw = ImGui::GetContentRegionAvail().x;
                        online_field_label("Enter password", s);
                        bool enter = online_input_styled("##join_pass", join_pass, sizeof join_pass,
                                                         ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue,
                                                         "Lobby password", "Password", cw, 40 * s, s);
                        if (!join_err.empty()) {
                            ImGui::Dummy(ImVec2(0, 6 * s));
                            ImGui::PushFont(F_SMALL);
                            ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", join_err.c_str());
                            ImGui::PopFont();
                        }
                        ImGui::Dummy(ImVec2(0, 14 * s));
                        float abw = (cw - 12 * s) * 0.5f;
                        if (online_modal_btn("##jn_submit", "Join", abw, 42 * s, true, s) || enter) {
                            std::string pw = online_trim(join_pass);
                            if (pw.empty()) join_err = "Please enter the password.";
                            else {
                                net_lobby_join(&join_target, g_online_profile.name, g_online_profile.tid, pw.c_str(),
                                               g_online_profile.mission_num, g_online_profile.max_pkmn_level,
                                               (uint8_t)(g_online_profile.team_rank <= 10 ? g_online_profile.team_rank : 10),
                                               g_online_profile.save_valid, g_online_profile.party_check, g_online_profile.party_check_count);
                                ImGui::CloseCurrentPopup();
                            }
                        }
                        ImGui::SameLine(0, 12 * s);
                        if (online_modal_btn("##jn_cancel", "Cancel", abw, 42 * s, false, s) || x_closed ||
                            (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                                 ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
                            ImGui::CloseCurrentPopup();
                        end_online_modal();
                    }

                    // ---- Report Lobby Modal (1:1 ReportOptionRow radio list)
                    render_report_modal("##online_report");

                    // ---- Filter Modal (1:1 with OnlinePreview.cs filter_modal_centered.png)
                    if (begin_online_modal("##online_filter", s, 428.0f)) {
                        bool x_closed = online_modal_header("Filter Lobbies", C_CORAL_HI, NULL, s);
                        float cw = ImGui::GetContentRegionAvail().x;
                        float hw = (cw - 12 * s) * 0.5f;
                        static const char *const k_ft_items[4] = {"All", "Casual", "PvP", "Trade"};
                        static const char *const k_fv_items[3] = {"All", "Public", "Private"};
                        static const char *const k_rk_items[12] = {
                            "Any rank", "\xE2\x98\x85" "0 Stars", "\xE2\x98\x85" "1 Star", "\xE2\x98\x85" "2 Stars",
                            "\xE2\x98\x85" "3 Stars", "\xE2\x98\x85" "4 Stars", "\xE2\x98\x85" "5 Stars",
                            "\xE2\x98\x85" "6 Stars", "\xE2\x98\x85" "7 Stars", "\xE2\x98\x85" "8 Stars",
                            "\xE2\x98\x85" "9 Stars", "\xE2\x98\x85" "10 Stars"
                        };
                        static char s_m_items_buf[28][56];
                        static const char *s_m_items[28];
                        if (!s_m_items[0]) {
                            s_m_items[0] = "Any mission";
                            for (int m = 1; m <= 27; m++) {
                                snprintf(s_m_items_buf[m], sizeof s_m_items_buf[m], "M#%d \xE2\x80\x94 %s", m, pla_mission_title(m));
                                s_m_items[m] = s_m_items_buf[m];
                            }
                        }
                        int ft_idx = g_online_filter_type + 1;
                        int fv_idx = g_online_filter_vis + 1;
                        int fr_idx = g_online_filter_rank + 1;

                        // Row 1: Type | Visibility dropdowns
                        ImGui::BeginGroup();
                        online_field_label("Type", s);
                        if (online_dropdown("##ol_ft", k_ft_items, 4, &ft_idx, hw, 40 * s, s)) { g_online_filter_type = ft_idx - 1; g_online_page = 0; }
                        ImGui::EndGroup();
                        ImGui::SameLine(0, 12 * s);
                        ImGui::BeginGroup();
                        online_field_label("Visibility", s);
                        if (online_dropdown("##ol_fv", k_fv_items, 3, &fv_idx, hw, 40 * s, s)) { g_online_filter_vis = fv_idx - 1; g_online_page = 0; }
                        ImGui::EndGroup();
                        ImGui::Dummy(ImVec2(0, 10 * s));

                        // Row 2: Mission dropdown (full width)
                        online_field_label("Mission (shows selected & lower)", s);
                        if (online_dropdown("##ol_fm", s_m_items, 28, &g_online_filter_mission, cw, 40 * s, s)) g_online_page = 0;
                        ImGui::Dummy(ImVec2(0, 10 * s));

                        // Row 3: Galaxy Rank dropdown | Level cap box
                        ImGui::BeginGroup();
                        online_field_label("Galaxy Rank (\xE2\x89\xA4)", s);
                        if (online_dropdown("##ol_fr", k_rk_items, 12, &fr_idx, hw, 40 * s, s)) { g_online_filter_rank = fr_idx - 1; g_online_page = 0; }
                        ImGui::EndGroup();
                        ImGui::SameLine(0, 12 * s);
                        ImGui::BeginGroup();
                        online_field_label("Level cap (\xE2\x89\xA4 1\xE2\x80\x93" "100)", s);
                        if (online_input_styled("##ol_flv", g_online_filter_level, sizeof g_online_filter_level,
                                                ImGuiInputTextFlags_CharsDecimal, "Any (1\xE2\x80\x93" "100)", "Level cap", hw, 40 * s, s)) {
                            int v = atoi(g_online_filter_level);
                            if (v > 100) snprintf(g_online_filter_level, sizeof g_online_filter_level, "100");
                            else if (g_online_filter_level[0] == '0') g_online_filter_level[0] = 0;
                            g_online_page = 0;
                        }
                        ImGui::EndGroup();
                        ImGui::Dummy(ImVec2(0, 10 * s));

                        // Row 4: Lobby ID
                        online_field_label("Lobby ID", s);
                        if (online_input_styled("##ol_fid", g_online_filter_id, sizeof g_online_filter_id,
                                                ImGuiInputTextFlags_CharsUppercase, "e.g. H7K2P9", "Lobby ID", cw, 40 * s, s))
                            g_online_page = 0;
                        ImGui::Dummy(ImVec2(0, 10 * s));

                        // Row 4b: Chat & Mic enabled checkboxes
                        if (online_checkbox("##ol_fchat", "Chat enabled", &g_online_filter_chat, s)) g_online_page = 0;
                        ImGui::SameLine(0, 18 * s);
                        if (online_checkbox("##ol_fmic", "Mic enabled", &g_online_filter_mic, s)) g_online_page = 0;
                        ImGui::Dummy(ImVec2(0, 14 * s));

                        // Row 5: Clear | Apply (coral primary with shadow)
                        if (online_modal_btn("##ol_fclear", "Clear", hw, 42 * s, false, s)) {
                            g_online_filter_type = -1;
                            g_online_filter_vis = -1;
                            g_online_filter_mission = 0;
                            g_online_filter_rank = -1;
                            g_online_filter_level[0] = 0;
                            g_online_filter_id[0] = 0;
                            g_online_filter_chat = false;
                            g_online_filter_mic = false;
                            g_online_page = 0;
                        }
                        ImGui::SameLine(0, 12 * s);
                        if (online_modal_btn("##ol_fapply", "Apply", hw, 42 * s, true, s) || x_closed ||
                            (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                                 ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
                            ImGui::CloseCurrentPopup();
                        end_online_modal();
                    }

                    bar = g_online_msg.empty() ? Status{C_LILAC, "LAN / private virtual-LAN discovery active"}
                                               : Status{g_online_msg_err ? C_RED : C_GREEN, g_online_msg};
                    if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
                }
                }  // end eligible save gate
            }

            // ================= Saves
            if (g_tab == TAB_SAVES) {
                import_save();  // (a folder picked or dropped: runs here, on the UI thread)
                save_export();
                static std::string last_msg;
                if (g_save_msg != last_msg) last_msg = g_save_msg, g_save_scanned = false;
                if (!g_save_scanned) saves_scan();
                float x = 56, gap = 20, cw = (W_ - 112 - gap) / 2, y = 88, h = H_ - 48 - 24 - y;
                panel(dl, x, y, cw, h);
                float ly = y + 22;
                ly += text(dl, F_H1, 32, x + 26, ly, C_TEXT, "Saves").y + 10;
                panel(dl, x + 26, ly, cw - 52, 96, IM_COL32(189, 174, 255, 26), IM_COL32(189, 174, 255, 90), 14);
                text(dl, F_SMALL, 12, x + 44, ly + 14, C_LILAC, "CURRENT SAVE");
                std::string cur = g_save_time ? std::string("Saved ") + fmt_time(g_save_time)
                                              : "No save yet";
                text(dl, F_H2, 20, x + 44, ly + 32, C_TEXT, cur.c_str());
                if (g_save_time) text(dl, F_BODY, 13, x + 44, ly + 66, C_SOFT, (fmt_size(g_save_bytes) + " · save/save_0").c_str());
                ly += 112;
                float bx = x + 26;
                if (button("##import", "Import save...", bx, ly, 0, 46, BTN_PRIMARY, true, IC_UP_ARROW,
                           F_LABEL, 15, false))
                    SDL_ShowOpenFolderDialog(picked_save, NULL, win, NULL, false);
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                static const SDL_DialogFileFilter zip_f[] = {{"Zip", "zip"}};
                if (button("##export", "Export (.zip)", bx, ly, 0, 46, BTN_SECONDARY, g_save_time != 0,
                           IC_DOWN_ARROW))
                    SDL_ShowSaveFileDialog(picked_export, NULL, win, zip_f, 1, "PokeLA-Victor save.zip");
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                if (button("##opensave", "Open folder", bx, ly, 0, 46, BTN_SECONDARY, true, IC_FOLDER)) {
                    mkdir("save", 0755);
                    reveal_folder("save");
                }
                ly += 64;
                const char *from = "Where from: a JKSV backup (modded Switch: JKSV/Pokémon Legends Arceus/...), a save from "
                                      "an emulator or from another copy of PokeLA-Victor. Choose the folder holding the file "
                                      "\"main\", or drop it (or a .zip) on this window. Your current save becomes a backup "
                                      "first, so nothing is lost. The save must be from the same game version or older.";
                float fh = text_size(F_BODY, 14, from, cw - 92).y;
                panel(dl, x + 26, ly, cw - 52, fh + 32, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 40), 14);
                text(dl, F_BODY, 14, x + 46, ly + 16, C_SOFT, from, cw - 92);
                ly += fh + 48;
                if (!g_save_msg.empty())
                    text(dl, F_BODY, 14, x + 26, ly, g_save_failed ? C_RED : C_GREEN, g_save_msg.c_str(), cw - 52);

                float rx = x + cw + gap;
                panel(dl, rx, y, cw, h);
                ImVec2 bt = text(dl, F_H2, 24, rx + 26, y + 22, C_TEXT, "Backups");
                text(dl, F_BODY, 13, rx + 36 + bt.x, y + 22 + bt.y - text_size(F_BODY, 13, "A").y - 4, C_MUTED,
                     "made on their own before an import or a restore");
                ImGui::SetCursorScreenPos(P(rx + 20, y + 30 + bt.y));
                ImGui::BeginChild("##backups", S(cw - 40, h - 46 - bt.y - 34), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                static std::string confirm_dir;
                if (g_backups.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 14 * g_fb * g_s, ImVec2(o.x + 6 * g_s, o.y + 8 * g_s), C_MUTED,
                                "No backups yet.");
                }
                for (size_t i = 0; i < g_backups.size(); i++) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    ImVec2 save_o = g_o;
                    g_o = o;
                    float rw = cw - 56, rh = 58;
                    cl->AddRectFilled(P(0, 0), P(rw, rh), IM_COL32(255, 255, 255, 13), 12 * g_s);
                    icon(cl, IC_RESTORE, 26, 29, 20, C_MUTED);
                    text(cl, F_LABEL, 15, 50, 9, C_TEXT, fmt_time(g_backups[i].when).c_str());
                    text(cl, F_BODY, 12, 50, 32, C_MUTED, g_backups[i].dir.c_str());
                    ImGui::PushID((int)i);
                    if (button("##restore", "Restore", rw - 128, 11, 116, 36, BTN_SECONDARY))
                        confirm_dir = g_backups[i].dir, ImGui::OpenPopup("##restore_q");
                    if (begin_question("##restore_q", s)) {
                        ImGui::PushTextWrapPos(0);
                        ImGui::TextUnformatted("Restore this backup?");
                        ImGui::TextDisabled("%s", "The save you have now becomes a backup too.");
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 10 * s));
                        if (ImGui::Button("Restore", ImVec2(220 * s, 44 * s))) {
                            save_restore(confirm_dir);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        ImGui::SetItemDefaultFocus();
                        if (ImGui::Button("Cancel", ImVec2(220 * s, 44 * s)) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 8) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
                bar = {C_LILAC, "Saves live in the save folder next to PokeLA-Victor"};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Settings: the in-game menu's tabs (runtime/ui/menu.mm), in a panel
            if (g_tab == TAB_SETTINGS) {
                float sc = ds.y / 1080.0f;
                ImGui::SetCursorScreenPos(P(40, 80));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.085f, 0.074f, 0.145f, 0.94f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 18 * g_s);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 22 * sc));
                ImGui::BeginChild("##settings", S(W_ - 80, H_ - 80 - 64), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, prelaunch_tab);
                ImGui::PopFont();
                ImGui::EndChild();
                bar = {C_LILAC, "Settings are saved as you change them · in game: F1"};
                if (back_key && !controls_ui_took_back() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    bind_capture_cancel();
                    settings_save();
                    g_tab = TAB_PLAY, g_focus_play = true;
                }
            }

            // ================= About
            if (g_tab == TAB_ABOUT) {
                float x = 72, w = fminf(760, W_ - 144), y = 100;
                y += text(dl, F_H1, 40, x, y, C_TEXT, "PokeLA-Victor").y + 4;
                y += text(dl, F_LABEL, 16, x, y, C_CORAL_HI,
                          (std::string("Version ") + tag_label(LARECOMP_VERSION, false)).c_str()).y + 18;
                const char *about = "PokeLA-Victor is independently maintained by retropcp. It runs Pokémon Legends: Arceus "
                                    "on PC by translating the original game code into native PC code.\n\n"
                                    "This fork is based on the port by fabioschmidt01 (v0.27.2) with selected v0.27.3 fixes. "
                                    "It builds on LAS Recomp by Peiikai and contributors, with Ryujinx as a reference.\n\n"
                                    "Game files and keys are not included. Pokémon and Nintendo Switch are trademarks "
                                    "of their respective owners. This project is not affiliated with the trademark owners.";
                y += text(dl, F_BODY, 16, x, y, C_SOFT, about, w).y + 26;
                if (button("##gh", "Project page (GitHub)", x, y, 0, 48, BTN_SECONDARY))
                    SDL_OpenURL(VICTOR_URL);
                float bx2 = x + ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##issues", "Report a problem", bx2, y, 0, 48, BTN_SECONDARY)) {
                    char issue_url[8192];
                    if (rt_bug_report_url(issue_url, sizeof issue_url, NULL, NULL, NULL, NULL))
                        SDL_OpenURL(issue_url);
                    else
                        SDL_OpenURL(VICTOR_URL "/issues/new?template=bug_report.yml");
                }
                bx2 += ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##logs", "Open the logs folder", bx2, y, 0, 48, BTN_SECONDARY, true, IC_FOLDER))
                    reveal_folder("logs");
                y += 48 + 12;
                if (button("##savelogs", "Save logs to...", x, y, 0, 48, BTN_SECONDARY, true, IC_SAVE))
                    SDL_ShowOpenFolderDialog(picked_logs_dir, NULL, g_launcher_win, NULL, false);
                text(dl, F_BODY, 14, x + ImGui::GetItemRectSize().x / g_s + 14, y + 15, C_MUTED,
                     "Copies the logs and settings to a folder you pick, to attach to a bug report.");
                bar = g_logs_saved.empty() ? Status{C_LILAC, "Thank you for playing!"}
                                           : Status{C_GREEN, g_logs_saved.c_str()};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ---- bottom bar: status, and a newer release when the update check found one
            dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(P(0, H_ - 48), P(W_, H_), IM_COL32(20, 17, 34, 185));
            dl->AddLine(P(0, H_ - 48), P(W_, H_ - 48), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            dl->AddCircleFilled(P(32, H_ - 24), 4.5f * g_s, bar.dot);
            text(dl, F_BODY, 14, 46, H_ - 24 - text_size(F_BODY, 14, "A").y / 2, C_SOFT, bar.text.c_str());
            {
                pthread_mutex_lock(&g_update_lock);
                std::string upd = g_update_tag, upd_url = g_update_url, upd_err = g_upd_error;
                long long upd_size = g_update_size;
                pthread_mutex_unlock(&g_update_lock);
                int ust = g_upd_state.load();
                release_notice(upd, s, ust == UPD_IDLE && !busy && !play && !typing && cap_dev < 0 &&
                               !getenv("LARECOMP_UPDATE_AUTO"));
#ifdef _WIN32
                if (ust == UPD_DONE) {  // the new program, same command line; this one ends
                    fprintf(stderr, "[update] starting the new version\n");
                    if (plat_relaunch()) exit(0);
                    rt_paths_restart();  // (could not start it detached: the old way, waited for)
                }
                static bool auto_upd = getenv("LARECOMP_UPDATE_AUTO") != NULL;  // (test) no click
                if (!upd.empty() && !upd_url.empty() && ust == UPD_IDLE && (auto_upd || g_update_go)) {
                    g_update_go = false;
                    g_upd_state = UPD_DOWNLOAD;
                    pthread_t t;
                    if (pthread_create(&t, NULL, upd_thread, NULL) == 0) pthread_detach(t);
                    else g_upd_state = UPD_IDLE;
                    ust = g_upd_state.load();
                }
#else
                (void)upd_url, (void)upd_size;
#endif
                if (ust != UPD_IDLE && ust != UPD_DONE) {  // (updating: its progress instead of the link)
                    std::string msg;
                    float frac = -1;  // the bar: done part, or -1 (unknown: a moving segment)
                    if (ust == UPD_DOWNLOAD) {
                        long long got = 0;
                        if (FILE *f = fopen(g_upd_zip.c_str(), "rb")) { fseek(f, 0, SEEK_END); got = ftell(f); fclose(f); }
                        int pc = upd_size > 0 ? (int)(got * 100 / upd_size) : -1;
                        if (pc >= 0) frac = (pc > 100 ? 100 : pc) / 100.0f;
                        msg = std::string("Downloading ") + tag_label(upd, false) +
                              (pc >= 0 ? " — " + std::to_string(pc > 100 ? 100 : pc) + "%" : std::string("…"));
                    } else if (ust == UPD_UNPACK) msg = "Unpacking the update…";
                    else if (ust == UPD_INSTALL) msg = "Installing the update…";
                    else msg = std::string("Update failed (") + upd_err +
                               ") — download it from the releases page";
                    ImVec2 ms = text_size(F_LABEL, 14, msg.c_str());
                    float mx = W_ - 28 - ms.x, my = H_ - 24 - ms.y / 2;
                    if (ust != UPD_FAILED) {
                        float bw = 180, bx0 = mx - 16 - bw, by0 = H_ - 24 - 3;
                        dl->AddRectFilled(P(bx0, by0), P(bx0 + bw, by0 + 6), IM_COL32(255, 255, 255, 30), 3 * g_s);
                        if (frac >= 0) dl->AddRectFilled(P(bx0, by0), P(bx0 + bw * frac, by0 + 6), C_LILAC, 3 * g_s);
                        else {
                            float t = (float)fmod(SDL_GetTicks() / 1000.0, 1.4) / 1.4f, seg = bw * 0.3f, a = bx0 + (bw + seg) * t - seg;
                            float lo = a < bx0 ? bx0 : a, hi = a + seg > bx0 + bw ? bx0 + bw : a + seg;
                            if (hi > lo) dl->AddRectFilled(P(lo, by0), P(hi, by0 + 6), C_LILAC, 3 * g_s);
                        }
                    }
                    if (ust == UPD_FAILED) {
                        ImGui::SetCursorScreenPos(P(mx, my));
                        if (ui_invisible_button("##updfail", S(ms.x, ms.y), ImGuiButtonFlags_EnableNav)) SDL_OpenURL((RELEASE_PAGE + upd).c_str());
                        if (item_hot()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    text(dl, F_LABEL, 14, mx, my, ust == UPD_FAILED ? C_CORAL : C_SOFT, msg.c_str());
                    upd.clear();  // (no link meanwhile)
                }
                pthread_mutex_lock(&g_update_lock);
                std::string updated = g_updated_tag;
                pthread_mutex_unlock(&g_update_lock);
                if (!updated.empty() && upd.empty() && ust == UPD_IDLE) {  // (just updated: said for this run)
                    std::string m = std::string("Updated to version ") + tag_label(updated, false);
                    ImVec2 ms = text_size(F_LABEL, 14, m.c_str());
                    float mx = W_ - 28 - ms.x, my = H_ - 24 - ms.y / 2;
                    dl->AddCircleFilled(P(mx - 12, H_ - 24), 4.5f * g_s, C_LILAC);
                    text(dl, F_LABEL, 14, mx, my, C_LILAC, m.c_str());
                }
                if (!upd.empty()) {
                    std::string link = std::string("New version ") + tag_label(upd, false) +
                                       " available — see what's new";
                    ImVec2 ls = text_size(F_LABEL, 14, link.c_str());
                    float lx2 = W_ - 28 - ls.x, ly2 = H_ - 24 - ls.y / 2;
                    ImGui::SetCursorScreenPos(P(lx2, ly2));
                    bool click = ui_invisible_button("##update", S(ls.x, ls.y), ImGuiButtonFlags_EnableNav);
                    bool hover = item_hot();
                    text(dl, F_LABEL, 14, lx2, ly2, hover ? C_CORAL_HI : C_CORAL, link.c_str());
                    if (hover) {
                        dl->AddLine(P(lx2, ly2 + ls.y), P(lx2 + ls.x, ly2 + ls.y), C_CORAL_HI, 1.2f * g_s);
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    if (click) SDL_OpenURL((RELEASE_PAGE + upd).c_str());
#ifdef _WIN32
                    if (!upd_url.empty() && !busy && updater_on()) {  // "Update now" before it (not while the game code builds)
                        const char *bl = "Update now";
                        ImVec2 bs = text_size(F_LABEL, 14, bl);
                        float bx = lx2 - 24 - bs.x - 20, by = H_ - 24 - (bs.y + 10) / 2;
                        ImGui::SetCursorScreenPos(P(bx, by));
                        bool go = ui_invisible_button("##updnow", S(bs.x + 20, bs.y + 10), ImGuiButtonFlags_EnableNav);
                        bool hot = item_hot();
                        dl->AddRectFilled(P(bx, by), P(bx + bs.x + 20, by + bs.y + 10), hot ? C_CORAL_HI : C_CORAL, 6 * g_s);
                        text(dl, F_LABEL, 14, bx + 10, by + 5, IM_COL32(8, 14, 24, 255), bl);
                        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        // asked first: what happens, and that the player's things stay (LARECOMP_LAUNCHER_SHOT=<f>:askupdate)
                        static bool shot_upd = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askupdate");
                        if (go || shot_upd) ImGui::OpenPopup("##updask"), shot_upd = false;
                        ImGui::SetNextWindowPos(P(W_ / 2, H_ / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                        if (ImGui::BeginPopupModal("##updask", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
                            ImGui::PushFont(g_font_menu);
                            ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", (std::string("Update to version ") +
                                                                                 tag_label(upd, false) + "?").c_str());
                            ImGui::PopFont();
                            if (upd_size > 0)
                                ImGui::Text("PokeLA-Victor downloads it (%.0f MB) from GitHub, replaces its program files and opens again.",
                                            upd_size / 1e6);
                            else
                                ImGui::Text("%s", "PokeLA-Victor downloads it from GitHub, replaces its program files and opens again.");
                            ImGui::TextDisabled("%s", "Saves, mods, settings and the compiled game are kept as they are.");
                            ImGui::Spacing();
                            if (ImGui::Button("Update", ImVec2(220 * g_s, 0))) g_update_go = true, ImGui::CloseCurrentPopup();
                            ImGui::SameLine();
                            ImGui::SetItemDefaultFocus();
                            if (ImGui::Button("Cancel", ImVec2(220 * g_s, 0)) ||
                                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                                ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                        }
                    }
#endif
                }
            }
            if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                const char *b = strrchr(f, '/');
                dl->AddText(P(8, 70), IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
            }
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            ImGui::Render();
#ifdef __APPLE__
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            const char *shot_path = getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png";
            if (shot) remove(shot_path);  // (an old one mustn't pass for this one below)
            vk_frame_end(shot ? shot_path : NULL);
            if (shot) {  // (the PNG is written on a thread of its own: wait for it, or exit could cut it off)
                for (long last = -1, i = 0; i < 100; i++) {
                    SDL_Delay(50);
                    struct stat st;
                    long size = stat(shot_path, &st) == 0 ? (long)st.st_size : -1;
                    if (size > 0 && size == last) break;
                    last = size;
                }
                exit(0);
            }
#endif
        }
    }
    // play: hand the window to the game (keep any active Online lobby + voice chat alive in-game!)
    settings_save();
    xbox_layout_before_play();
    // (full screen is not switched on here: nothing redraws the window until the game's first frame, so the start
    // screen's last picture sat in the top-left corner of a black full screen - user screenshot 2026-11-19. The game
    // applies it with its first frame: runtime/ui/menu.mm menu_apply_window_requests)
    (void)win;
#ifdef __APPLE__
    ImGui_ImplMetal_Shutdown();
#else
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}
