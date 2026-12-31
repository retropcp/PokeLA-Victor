#include "project.h"
#include "platform.h"
// "Report on GitHub" (the crash dialog's button, platform/windows.c and linux.c plat_fatal_notice): everything a bug
// report needs, gathered in one click - the player's settings (larecomp.ini), this session's log and the game's last
// two play logs, and a system.txt with the PC (version, OS, CPU, RAM, GPU and driver, the video profile: the log's
// own first lines) - copied into logs/report-<date>/, that folder shown, and the GitHub bug-report form opened in the
// browser with its required fields (version, system, GPU, CPU/RAM, what happened, mods, logs) prefilled. GitHub can't
// take files through a link, so the logs field asks for the folder's files to be dragged in; nothing is sent anywhere
// by itself. The start screen's About tab uses the same URL builder with generic values.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include <SDL3/SDL.h>

#define REPORT_REPO VICTOR_URL
extern const char *rt_version(void);  // runtime/ui/launcher.mm

static bool copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb");
    if (!in) return false;
    FILE *out = fopen(to, "wb");
    if (!out) { fclose(in); return false; }
    char buf[65536];
    size_t k;
    while ((k = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, k, out);
    fclose(in);
    fclose(out);
    return true;
}

// the whole file (at most max bytes from its end when tail, else from its start), NUL-terminated; NULL if unreadable
static char *read_part(const char *path, size_t max, bool tail) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (size < 0) { fclose(f); return NULL; }
    size_t n = (size_t)size < max ? (size_t)size : max;
    fseek(f, tail ? size - (long)n : 0, SEEK_SET);
    char *b = malloc(n + 1);
    if (b) b[fread(b, 1, n, f)] = 0;
    fclose(f);
    return b;
}

static void append(char *dst, size_t cap, const char *s, size_t len) {
    size_t have = strlen(dst);
    if (have + 1 >= cap) return;
    if (len > cap - have - 1) len = cap - have - 1;
    memcpy(dst + have, s, len);
    dst[have + len] = 0;
}

// The PC, from the log's first lines (main.c log_system and the Vulkan device setup write them): one line each
static void system_lines(const char *log_head, char *out, size_t cap) {
    static const char *const keys[] = {"[system]", "[vk] using", "[vk] gpu ", "[settings] recommended", "[settings] loaded",
                                       "[game]", "[pcore] hybrid", "[audout] opened",
                                       // (the mods and cheats on, the Vulkan features in use: the usual suspects)
                                       "[mods] on:", "[cheats]", "[vk] Vulkan 1."};
    out[0] = 0;
    for (const char *p = log_head; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        for (size_t k = 0; k < sizeof keys / sizeof *keys; k++)
            if (!strncmp(p, keys[k], strlen(keys[k]))) { append(out, cap, p, len); append(out, cap, "\n", 1); break; }
        p = e ? e + 1 : NULL;
    }
}

// The crash itself: from the log's last "*** exception" / "FATAL" / "[crash]" line, up to 24 lines
static void crash_lines(const char *log_tail, char *out, size_t cap) {
    out[0] = 0;
    if (!log_tail) return;
    const char *best = NULL;
    static const char *const marks[] = {"*** exception", "FATAL", "[crash]", "[vk] device lost", "abort"};
    for (size_t k = 0; k < sizeof marks / sizeof *marks; k++)
        for (const char *p = log_tail; (p = strstr(p, marks[k])); p++) {
            const char *line = p;
            while (line > log_tail && line[-1] != '\n') line--;
            if (!best || line > best) best = line;
            if (k == 0) break;  // (the first exception is the cause; later lines are the dialog's)
        }
    if (!best) return;
    const char *p = best;
    for (int i = 0; i < 24 && *p; i++) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        append(out, cap, p, len < 200 ? len : 200);
        append(out, cap, "\n", 1);
        if (!e) break;
        p = e + 1;
    }
}

// First value after `prefix` on any line of the logs (trimmed), false if no line has it.
static bool field_line(const char *const *texts, int ntexts, const char *prefix, char *out, size_t cap) {
    size_t plen = strlen(prefix);
    for (int t = 0; t < ntexts; t++) {
        for (const char *p = texts[t]; p && *p;) {
            const char *e = strchr(p, '\n');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            if (len >= plen && !strncmp(p, prefix, plen)) {
                const char *v = p + plen;
                while (v < p + len && (*v == ' ' || *v == '\t')) v++;
                while (len > (size_t)(v - p) && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) len--;
                size_t vl = len - (size_t)(v - p);
                if (vl >= cap) vl = cap - 1;
                memcpy(out, v, vl);
                out[vl] = 0;
                if (vl) return true;
            }
            p = e ? e + 1 : NULL;
        }
    }
    return false;
}

// Appends `&name=value` (URL-encoded), stopping at max_enc encoded bytes or the output's capacity.
static void url_add(char *url, size_t cap, const char *name, const char *value, size_t max_enc) {
    if (!value || !*value) return;
    size_t l = strlen(url), nl = strlen(name);
    if (l + 1 + nl + 1 >= cap) return;
    url[l++] = '&';
    memcpy(url + l, name, nl);
    l += nl;
    url[l++] = '=';
    url[l] = 0;
    static const char hex[] = "0123456789ABCDEF";
    size_t enc = 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        bool plain = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
                     *p == '-' || *p == '_' || *p == '.' || *p == '~';
        size_t need = plain ? 1 : 3;
        if (max_enc && enc + need > max_enc) break;
        if (l + need >= cap) break;
        if (plain) url[l++] = (char)*p;
        else url[l++] = '%', url[l++] = hex[*p >> 4], url[l++] = hex[*p & 15];
        enc += need;
    }
    url[l] = 0;
}

// Builds https://github.com/<repo>/issues/new?template=bug_report.yml&... with the issue form's field ids.
bool rt_bug_report_url(char *out, size_t cap, const char *title, const char *what, const char *log_path,
                       const char *report_dir) {
    if (!out || cap < 256) return false;
    PlatSysInfo si = {0};
    plat_system_info(&si);
    // Read the session log and the game's play log (both are where the startup lines and the [vk]/[mods] lines go).
    char *texts[3] = {NULL, NULL, NULL};
    int ntexts = 0;
    const char *paths[3] = {log_path && *log_path ? log_path : NULL, "logs/PokeLA-Victor.log", "logs/play.log"};
    for (int i = 0; i < 3; i++) {
        if (!paths[i]) continue;
        bool dup = false;
        for (int j = 0; j < i; j++) if (paths[j] && !strcmp(paths[j], paths[i])) dup = true;
        if (dup) continue;
        char *t = read_part(paths[i], 64 << 10, false);
        if (t) texts[ntexts++] = t;
    }

    char version[96];
    const char *ver = rt_version();
    snprintf(version, sizeof version, "%s", ver && *ver ? ver : "unknown");
    if (!ver || !*ver) field_line((const char *const *)texts, ntexts, "[info] PokeLA-Victor ", version, sizeof version);

    const char *os_value;
#if defined(_WIN32)
    os_value = "Windows 10 / 11";
#else
    // Only Windows and Linux are released (macOS dev builds have no form option and fall into "Linux (other)").
    if (strstr(si.os, "SteamOS") || strstr(si.os, "Steam Deck") || strstr(si.os, "steamdeck")) os_value = "Steam Deck / SteamOS";
    else if (si.package && !strcmp(si.package, "AppImage")) os_value = "Linux (AppImage)";
    else os_value = "Linux (other)";
#endif

    char gpu[512], mods[512], cpu[512];
    if (!field_line((const char *const *)texts, ntexts, "[vk] using ", gpu, sizeof gpu) &&
        !field_line((const char *const *)texts, ntexts, "[vk] gpu ", gpu, sizeof gpu))
        snprintf(gpu, sizeof gpu, "Unknown - not in the logs yet (please fill in)");
    if (!field_line((const char *const *)texts, ntexts, "[mods] on:", mods, sizeof mods))
        snprintf(mods, sizeof mods, "Unknown - check start screen > Mods and F1 > Cheats (write none if none)");

    char ram[48] = "";
    if (si.ram) {
        unsigned long long tenths = (si.ram * 10 + (1ull << 29)) >> 30;
        if (tenths % 10) snprintf(ram, sizeof ram, "%llu.%llu GB RAM", tenths / 10, tenths % 10);
        else snprintf(ram, sizeof ram, "%llu GB RAM", tenths / 10);
    }
    size_t cn = 0;
    cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, "%s", si.cpu[0] ? si.cpu : "Unknown CPU");
    if (cn < sizeof cpu && (si.cores > 0 || si.threads > 0)) {
        cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, " (");
        if (si.cores > 0) cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, "%d cores", si.cores);
        if (si.cores > 0 && si.threads > si.cores) cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, " / ");
        if (si.threads > si.cores) cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, "%d threads", si.threads);
        cn += (size_t)snprintf(cpu + cn, sizeof cpu - cn, ")");
    }
    if (cn < sizeof cpu && ram[0]) snprintf(cpu + cn, sizeof cpu - cn, ", %s", ram);

    char logs[1200], what_default[512];
    if (report_dir && *report_dir)
        snprintf(logs, sizeof logs,
                 "Please drag the files from this folder into the issue (larecomp.ini, the logs, system.txt):\n`%s`",
                 report_dir);
    else
        snprintf(logs, sizeof logs,
                 "Attach larecomp.ini (save it as a .txt file) and the newest PokeLA-Victor.log from the logs folder. "
                 "Use \"Save logs to...\" on the About tab to collect them. A screenshot (F12) helps.");
    if (!what || !*what) {
        snprintf(what_default, sizeof what_default,
                 "What happened?\n\nWhat I was doing (area, battle, menu, cutscene):\n");
        what = what_default;
    }

    snprintf(out, cap, REPORT_REPO "/issues/new?template=bug_report.yml");
    url_add(out, cap, "title", title, 300);
    url_add(out, cap, "version", version, 96);
    url_add(out, cap, "os", os_value, 96);
    url_add(out, cap, "gpu", gpu, 1500);
    url_add(out, cap, "cpu", cpu, 900);
    url_add(out, cap, "mods", mods, 1200);
    url_add(out, cap, "logs", logs, 1500);
    url_add(out, cap, "what", what, 3600);
    for (int i = 0; i < ntexts; i++) free(texts[i]);
    return true;
}

// Gathers the report and opens the folder and the issue page. head: what happened, in plain words (crash_explain.c's
// first line); log_path: this session's log. Returns false when nothing could be gathered.
bool rt_crash_report(const char *head, const char *log_path) {
    char when[32], dir[256], path[512];
    time_t now = time(NULL);
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", localtime(&now));
    SDL_CreateDirectory("logs");
    snprintf(dir, sizeof dir, "logs/report-%s", when);
    if (!SDL_CreateDirectory(dir)) return false;
    snprintf(path, sizeof path, "%s/larecomp.ini", dir);
    copy_file("larecomp.ini", path);
    if (log_path && *log_path) {
        const char *name = strrchr(log_path, '/'), *bs = strrchr(log_path, '\\');
        if (bs && (!name || bs > name)) name = bs;
        snprintf(path, sizeof path, "%s/%s", dir, name ? name + 1 : log_path);
        copy_file(log_path, path);
    }
    snprintf(path, sizeof path, "%s/play.log", dir);
    copy_file("logs/play.log", path);
    snprintf(path, sizeof path, "%s/play-anterior.log", dir);
    copy_file("logs/play-anterior.log", path);

    char *log_head = log_path ? read_part(log_path, 64 << 10, false) : NULL;
    char *log_tail = log_path ? read_part(log_path, 256 << 10, true) : NULL;
    static char sys[4096], crash[6144], what[4096], url[8192];
    system_lines(log_head, sys, sizeof sys);
    crash_lines(log_tail, crash, sizeof crash);
    free(log_head);
    free(log_tail);
    snprintf(path, sizeof path, "%s/system.txt", dir);
    FILE *f = fopen(path, "w");
    if (f) { fputs(sys, f); fclose(f); }

    char abs_dir[1100];
    const char *cwd = SDL_GetCurrentDirectory();
    snprintf(abs_dir, sizeof abs_dir, "%s%s", cwd ? cwd : "", dir);
    SDL_free((void *)cwd);
#ifdef _WIN32
    for (char *c = abs_dir; *c; c++) if (*c == '/') *c = '\\';
#endif
    snprintf(what, sizeof what,
             "%s\n\nWhat I was doing (area, battle, menu, cutscene):\n\n\nCrash lines:\n%s",
             head && *head ? head : "The game crashed",
             crash[0] ? crash : "(no crash lines in the log)");
    char title[256];
    snprintf(title, sizeof title, "Crash: %s", head && *head ? head : "the game crashed");
    if (!rt_bug_report_url(url, sizeof url, title, what, log_path, abs_dir))
        snprintf(url, sizeof url, REPORT_REPO "/issues/new?template=bug_report.yml");

    char folder_url[1200];
#ifdef _WIN32
    snprintf(folder_url, sizeof folder_url, "file:///%s", abs_dir);
#else
    snprintf(folder_url, sizeof folder_url, "file://%s", abs_dir);
#endif
    SDL_OpenURL(folder_url);
    SDL_OpenURL(url);
    fprintf(stderr, "[report] gathered in %s and the issue page opened\n", abs_dir);
    return true;
}

// The crash dialog itself (both platforms' plat_fatal_notice): the explanation (crash_explain.c) with three buttons -
// report it (above), show the logs folder, or close. In the start screen's language.
void rt_crash_dialog(const char *text, const char *log_path) {
    char head[200] = "";
    const char *nl = strchr(text, '\n');
    snprintf(head, sizeof head, "%.*s", nl ? (int)(nl - text) : (int)strlen(text), text);
    const SDL_MessageBoxButtonData b[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Report on GitHub"},
        {0, 2, "Open the logs folder"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"}};
    char msg[2200];
    snprintf(msg, sizeof msg, "%s\n\n%s", text,
             "\"Report on GitHub\" puts your larecomp.ini, the logs and your PC's details in one folder and opens an "
                  "issue already filled in: just drag the folder's files into it.");
    const SDL_MessageBoxData box = {SDL_MESSAGEBOX_ERROR, NULL, "PokeLA-Victor", msg, 3, b, NULL};
    int k = 0;
    if (!SDL_ShowMessageBox(&box, &k)) { fprintf(stderr, "%s\n", text); return; }
    if (k == 1) rt_crash_report(head, log_path);
    if (k == 2) {
        const char *cwd = SDL_GetCurrentDirectory();
        char u[1200];
#ifdef _WIN32
        snprintf(u, sizeof u, "file:///%slogs", cwd ? cwd : "");
#else
        snprintf(u, sizeof u, "file://%slogs", cwd ? cwd : "");
#endif
        SDL_free((void *)cwd);
        SDL_OpenURL(u);
    }
}
