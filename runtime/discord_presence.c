#include "project.h"
// Discord Rich Presence ("Playing PokeLA-Victor" on the player's Discord profile): Discord's local RPC, spoken
// directly - no SDK. The client listens on a named pipe (Windows: \\.\pipe\discord-ipc-0..9) or a Unix socket
// ($XDG_RUNTIME_DIR / $TMPDIR / /tmp, also the Flatpak and Snap folders: discord-ipc-0..9). Each message is a frame:
// opcode (u32 LE), length (u32 LE), JSON. Handshake (op 0) with the application's id, then SET_ACTIVITY commands
// (op 1); Discord answers each, and those answers are read and dropped. Nothing personal is sent: the game's name,
// the frame rate setting, this program's version and the play time.
//
// Its own thread, started at boot (main.c): while Discord isn't running it tries again every RETRY_S seconds without a
// word (one log line per change), and refreshes the activity every UPDATE_S seconds (the fps setting may change). The
// activity goes away by itself when the game closes (Discord drops it with the connection). Off: F1 > Video "Discord
// status" (discord_presence = 0 in larecomp.ini) or LARECOMP_DISCORD=0. LARECOMP_DISCORD_APP_ID=<id> uses another
// Discord application (testing).
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "settings.h"

// The Discord application (discord.com/developers/applications): its name is what profiles show after "Playing",
// and its Rich Presence art holds the "logo" image named below. Empty: presence off (logged once).
#define DISCORD_APP_ID "1576262169253908781"
#define DISCORD_IMAGE "logo"
#define PROJECT_URL VICTOR_URL

enum { RETRY_S = 15, UPDATE_S = 15, OP_HANDSHAKE = 0, OP_FRAME = 1, OP_CLOSE = 2 };

const char *rt_version(void);  // runtime/ui/launcher.mm

#ifdef _WIN32
typedef HANDLE conn_t;
#define BAD_CONN INVALID_HANDLE_VALUE

static conn_t conn_open(void) {
    for (int i = 0; i < 10; i++) {
        char name[64];
        snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
        HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return BAD_CONN;
}
static bool conn_write(conn_t c, const void *p, uint32_t n) {
    DWORD w = 0;
    return WriteFile(c, p, n, &w, NULL) && w == n;
}
static bool conn_read(conn_t c, void *p, uint32_t n) {
    for (uint32_t got = 0; got < n;) {
        DWORD r = 0;
        if (!ReadFile(c, (char *)p + got, n - got, &r, NULL) || !r) return false;
        got += r;
    }
    return true;
}
static void conn_close(conn_t c) { CloseHandle(c); }
static void sleep_s(int s) { Sleep((DWORD)s * 1000); }
static long self_pid(void) { return (long)GetCurrentProcessId(); }
#else
typedef int conn_t;
#define BAD_CONN (-1)

static conn_t conn_open(void) {
    const char *roots[] = {getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), getenv("TMP"), getenv("TEMP"), "/tmp"};
    // (Discord installed as a Flatpak or a Snap puts its socket in its own folder under the runtime dir)
    const char *subs[] = {"", "app/com.discordapp.Discord/", "snap.discord/", ".flatpak/dev.vencord.Vesktop/xdg-run/"};
    for (size_t r = 0; r < sizeof roots / sizeof *roots; r++) {
        if (!roots[r] || !*roots[r]) continue;
        for (size_t s = 0; s < sizeof subs / sizeof *subs; s++)
            for (int i = 0; i < 10; i++) {
                struct sockaddr_un a = {.sun_family = AF_UNIX};
                int n = snprintf(a.sun_path, sizeof a.sun_path, "%s/%sdiscord-ipc-%d", roots[r], subs[s], i);
                if (n <= 0 || (size_t)n >= sizeof a.sun_path) continue;
                int fd = socket(AF_UNIX, SOCK_STREAM, 0);
                if (fd < 0) return BAD_CONN;
                if (!connect(fd, (struct sockaddr *)&a, sizeof a)) return fd;
                close(fd);
            }
    }
    return BAD_CONN;
}
static bool conn_write(conn_t c, const void *p, uint32_t n) {
    for (uint32_t done = 0; done < n;) {
#ifdef MSG_NOSIGNAL
        ssize_t w = send(c, (const char *)p + done, n - done, MSG_NOSIGNAL);  // (no SIGPIPE when Discord quits)
#else
        ssize_t w = send(c, (const char *)p + done, n - done, 0);
#endif
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return false; }
        done += (uint32_t)w;
    }
    return true;
}
static bool conn_read(conn_t c, void *p, uint32_t n) {
    for (uint32_t got = 0; got < n;) {
        ssize_t r = recv(c, (char *)p + got, n - got, 0);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return false; }
        got += (uint32_t)r;
    }
    return true;
}
static void conn_close(conn_t c) { close(c); }
static void sleep_s(int s) { sleep((unsigned)s); }
static long self_pid(void) { return (long)getpid(); }
#endif

static bool frame_send(conn_t c, uint32_t op, const char *json) {
    uint32_t len = (uint32_t)strlen(json), hdr[2] = {op, len};  // (both little-endian on every platform we build for)
    return conn_write(c, hdr, sizeof hdr) && conn_write(c, json, len);
}

// one frame from Discord, thrown away (its answer to the handshake / a command); false: the connection is gone or
// Discord refused (op CLOSE: a bad application id, logged)
static bool frame_drop(conn_t c) {
    uint32_t hdr[2];
    if (!conn_read(c, hdr, sizeof hdr) || hdr[1] > (1u << 20)) return false;
    char buf[512];
    uint32_t keep = hdr[1] < sizeof buf - 1 ? hdr[1] : (uint32_t)sizeof buf - 1;
    if (!conn_read(c, buf, keep)) return false;
    buf[keep] = 0;
    for (uint32_t left = hdr[1] - keep; left;) {  // (the rest of a long answer)
        char skip[256];
        uint32_t n = left < sizeof skip ? left : (uint32_t)sizeof skip;
        if (!conn_read(c, skip, n)) return false;
        left -= n;
    }
    if (hdr[0] == OP_CLOSE) {
        LOG("[discord] Discord closed the connection: %.200s\n", buf);
        return false;
    }
    return true;
}

static bool activity_send(conn_t c, long long started) {
    static unsigned nonce;
    char json[1400];
    snprintf(json, sizeof json,
             "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\",\"args\":{\"pid\":%ld,\"activity\":{"
             "\"details\":\"Pok\\u00e9mon Legends: Arceus\","
             "\"state\":\"%s\","
             "\"timestamps\":{\"start\":%lld},"
             "\"assets\":{\"large_image\":\"" DISCORD_IMAGE "\",\"large_text\":\"PokeLA-Victor %s\"},"
             "\"buttons\":[{\"label\":\"Get PokeLA-Victor\",\"url\":\"" PROJECT_URL "\"}]}}}",
             ++nonce, self_pid(), g_settings.fps60 ? "Playing at 60 fps" : "Playing at 30 fps", started, rt_version());
    return frame_send(c, OP_FRAME, json) && frame_drop(c);
}

static void *presence_main(void *arg) {
    const char *id = (const char *)arg;
    long long started = (long long)time(NULL);
    bool was_connected = false, told_missing = false;
    while (g_settings.discord) {
        conn_t c = conn_open();
        if (c == BAD_CONN) {
            if (!told_missing) told_missing = true, LOG("[discord] Discord isn't running: status not shown (tries again every %d s)\n", RETRY_S);
            sleep_s(RETRY_S);
            continue;
        }
        char hs[128];
        snprintf(hs, sizeof hs, "{\"v\":1,\"client_id\":\"%s\"}", id);
        bool ok = frame_send(c, OP_HANDSHAKE, hs) && frame_drop(c);
        if (ok && !was_connected) LOG("[discord] status shown on Discord\n");
        was_connected = ok, told_missing = false;
        while (ok && g_settings.discord) {
            ok = activity_send(c, started);
            if (ok) sleep_s(UPDATE_S);
        }
        if (!g_settings.discord && ok) {  // (turned off in F1: an activity-less SET_ACTIVITY clears it now)
            char off[128];
            snprintf(off, sizeof off, "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"off\",\"args\":{\"pid\":%ld}}", self_pid());
            if (frame_send(c, OP_FRAME, off)) frame_drop(c);
        }
        conn_close(c);
        if (was_connected && !ok) LOG("[discord] connection to Discord lost\n"), was_connected = false;
        if (g_settings.discord) sleep_s(RETRY_S);
    }
    return NULL;
}

// (main.c, at boot) the presence thread, unless it's off; turning the setting on later takes the next start
void discord_presence_start(void) {
    const char *e = getenv("LARECOMP_DISCORD");
    if ((e && !atoi(e)) || !g_settings.discord) return;
    const char *id = getenv("LARECOMP_DISCORD_APP_ID");
    if (!id || !*id) id = DISCORD_APP_ID;
    if (!*id) { LOG("[discord] no Discord application id in this build: status off\n"); return; }
    for (const char *p = id; *p; p++)
        if (*p < '0' || *p > '9') { LOG("[discord] application id \"%.40s\" isn't a number: status off\n", id); return; }
    pthread_t t;
    if (!pthread_create(&t, NULL, presence_main, (void *)id)) pthread_detach(t);
}
