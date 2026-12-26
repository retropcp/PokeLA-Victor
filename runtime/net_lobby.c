// Serverless LAN / private virtual-LAN UDP lobby discovery, authentication, and E2EE chat.
// - Discovery socket: UDP port 47900 (SO_REUSEADDR, broadcast 255.255.255.255 + multicast 239.255.47.90)
// - Direct socket:    UDP ephemeral port 0 (handles join/auth/heartbeat/kick/ban/exit/chat cleanly even
//                     when two instances run on the same PC)
// - Crypto (Monocypher 4.0.2):
//     * Ephemeral X25519 ECDH per join handshake
//     * Random 32-byte nonce challenge-response using BLAKE2b (never sends plaintext passwords)
//     * Full host name withheld in beacons for private lobbies; sent only inside AEAD-encrypted JOIN_OK
//     * Per-lobby XChaCha20-Poly1305 room key for encrypted chat + room state (rotated on leave/kick/ban)
#ifdef _WIN32
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET net_sock_t;
#define NET_INVALID_SOCK INVALID_SOCKET
#define net_close(s) closesocket(s)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
typedef int net_sock_t;
#define NET_INVALID_SOCK (-1)
#define net_close(s) close(s)
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_lobby.h"
#include "../third_party/monocypher/monocypher.h"

#define NET_MAGIC       0x4C564C50u /* "PLVL" LE */
#define NET_PROTO_VER   1
#define NET_MAX_PKT     1024
#define NET_BEACON_MS   1500
#define NET_HB_MS       2000
#define NET_PEER_TTL_MS 8000
#define NET_LOBBY_TTL_MS 6000
#define NET_CHAT_RATE_MS 800
#define NET_MAX_BANS    64

enum {
    MSG_BEACON    = 1,
    MSG_JOIN_REQ  = 2,
    MSG_CHALLENGE = 3,
    MSG_JOIN_AUTH = 4,
    MSG_JOIN_OK   = 5,
    MSG_JOIN_ERR  = 6,
    MSG_HEARTBEAT = 7,
    MSG_STATE     = 8,
    MSG_KICK      = 9,
    MSG_BAN       = 10,
    MSG_EXIT      = 11,
    MSG_CHAT      = 12,
    MSG_PROMOTE   = 13,
    MSG_HOST_CHG  = 14,
    MSG_REPORT    = 15,
    MSG_SYNC      = 16
};

enum {
    ERR_PASSWORD = 1,
    ERR_FULL     = 2,
    ERR_BANNED   = 3,
    ERR_NOTFOUND = 4,
    ERR_BADNAME  = 5,
    ERR_MISSION  = 6,
    ERR_LEVELCAP = 7,
    ERR_STARS    = 8,
    ERR_LOCKED   = 9,
    ERR_INVALID_SAVE = 10
};

typedef struct {
    struct sockaddr_in addr;
    bool active;
    bool authed;
    uint64_t uid;
    uint32_t tid;
    char name[16];
    uint8_t client_pk[32];
    uint8_t host_sk[32];
    uint8_t host_pk[32];
    uint8_t auth_nonce[32];
    uint8_t session_key[32];
    uint64_t last_seen_ms;
    uint64_t last_chat_ms;
} HostPeer;

static struct {
    bool inited;
    net_sock_t bcast_sock;
    net_sock_t direct_sock;
    uint16_t direct_port;
    uint64_t instance_id;

    int state;
    NetLobbyInfo discovered[NET_LOBBY_MAX_LIST];
    int discovered_count;

    NetLobbyInfo active;
    bool is_host;
    char self_name[16];
    uint32_t self_tid;
    char host_password[64];
    uint8_t room_key[32];

    // Host-side peer table & banlist
    HostPeer peers[NET_LOBBY_MAX_PLAYERS];
    uint32_t ban_ips[NET_MAX_BANS];
    int ban_count;

    // Guest-side handshake state
    struct sockaddr_in host_addr;
    uint8_t guest_sk[32];
    uint8_t guest_pk[32];
    uint8_t guest_session_key[32];
    char pending_password[64];
    char pending_lobby_id[7];
    uint64_t connect_start_ms;
    uint64_t last_hb_ms;
    uint64_t last_hb_sent_ms;
    uint64_t last_beacon_ms;
    uint64_t last_chat_send_ms;
    uint64_t chat_send_hist[2]; // 2 msg/sec sliding window
    uint64_t last_create_ms;
    uint64_t last_join_ms;
    uint64_t last_leave_ms;
    uint64_t last_refresh_ms;
    uint64_t last_report_ms;
    uint32_t state_seq;
    uint32_t local_state_seq;
    bool edit_prompt;

    // Host-verified joined-only reporting (BLAKE2b keyed join receipt via Monocypher)
    uint8_t host_report_secret[32];
    uint64_t host_joined_uids[64];
    int host_joined_count;
    struct { char id[7]; uint8_t receipt[32]; } joined_history[32];
    int joined_history_count;

    // P2P deduplicated reports (lobby_id, reporter_uid) -> reason (capped at 5 per lobby)
    struct { char id[7]; uint64_t uid; uint8_t reason; } reports[256];
    int report_entry_count;

    // Snapshot of players (both host & guest)
    NetLobbyPlayer players[NET_LOBBY_MAX_PLAYERS];
    int player_count;

    // Decrypted chat history
    NetChatMsg chat[NET_LOBBY_MAX_CHAT];
    int chat_count;

    char status_msg[160];
    bool status_err;
    bool banned_alert;
    uint64_t refresh_until_ms;
} g;

// ------------------------------------------------------------------ utilities
static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
#endif
}

static void random_bytes(uint8_t *out, size_t n) {
#ifdef _WIN32
    for (size_t i = 0; i < n;) {
        unsigned int v = 0;
        if (rand_s(&v) != 0) v = (unsigned int)GetTickCount() ^ (unsigned int)(i * 2654435761u);
        size_t take = n - i < 4 ? n - i : 4;
        memcpy(out + i, &v, take);
        i += take;
    }
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        size_t got = fread(out, 1, n, f);
        fclose(f);
        if (got == n) return;
    }
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(rand() & 0xFF);
#endif
}

static void set_nonblock(net_sock_t s) {
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

static void set_status(const char *msg, bool err) {
    snprintf(g.status_msg, sizeof g.status_msg, "%s", msg ? msg : "");
    g.status_err = err;
}

static void censor_name(const char *in, char out[16]) {
    size_t len = strlen(in);
    if (len <= 2) snprintf(out, 16, "%s....", in);
    else snprintf(out, 16, "%.2s....", in);
}

static void sanitize_text(const char *in, char *out, size_t cap) {
    if (!cap) return;
    size_t i = 0, j = 0;
    while (in[i] && j + 1 < cap) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7F) { i++; continue; }
        size_t seq = (c < 0x80) ? 1 : (c >= 0xC2 && c < 0xE0) ? 2 : (c >= 0xE0 && c < 0xF0) ? 3 : (c >= 0xF0 && c < 0xF5) ? 4 : 1;
        if (j + seq >= cap) break;
        bool valid = true;
        for (size_t k = 1; k < seq; k++)
            if (!in[i + k] || ((unsigned char)in[i + k] & 0xC0) != 0x80) { valid = false; break; }
        if (!valid) { i++; continue; }
        // Strip emoji variation selectors (U+FE0E / U+FE0F) so ImGui doesn't render stray '?' boxes after hearts/emojis
        if (seq == 3 && (unsigned char)in[i] == 0xEF && (unsigned char)in[i + 1] == 0xB8 &&
            ((unsigned char)in[i + 2] == 0x8E || (unsigned char)in[i + 2] == 0x8F)) {
            i += 3;
            continue;
        }
        memcpy(out + j, in + i, seq);
        j += seq;
        i += seq;
    }
    out[j] = 0;
}

static void push_chat(const char *sender, uint32_t sender_tid, const char *text, bool is_self, bool is_system) {
    if (g.chat_count == NET_LOBBY_MAX_CHAT) {
        memmove(&g.chat[0], &g.chat[1], sizeof(NetChatMsg) * (NET_LOBBY_MAX_CHAT - 1));
        g.chat_count--;
    }
    NetChatMsg *m = &g.chat[g.chat_count++];
    snprintf(m->sender, sizeof m->sender, "%s", sender ? sender : "");
    m->sender_tid = sender_tid;
    sanitize_text(text ? text : "", m->text, sizeof m->text);
    m->is_self = is_self;
    m->is_system = is_system;
}

static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void put_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get_u32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put_u64(uint8_t *p, uint64_t v) { put_u32(p, (uint32_t)v); put_u32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t get_u64(const uint8_t *p) { return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32); }

static void send_pkt(net_sock_t s, const struct sockaddr_in *to, uint8_t type, const uint8_t *payload, uint16_t len) {
    if (s == NET_INVALID_SOCK || len > NET_MAX_PKT - 8) return;
    uint8_t buf[NET_MAX_PKT];
    put_u32(buf, NET_MAGIC);
    buf[4] = NET_PROTO_VER;
    buf[5] = type;
    put_u16(buf + 6, len);
    if (len && payload) memcpy(buf + 8, payload, len);
    sendto(s, (const char *)buf, 8 + len, 0, (const struct sockaddr *)to, sizeof(*to));
}

static void derive_session_key(uint8_t out[32], const uint8_t sk[32], const uint8_t pk[32], const uint8_t nonce[32]) {
    uint8_t shared[32];
    crypto_x25519(shared, sk, pk);
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 32);
    crypto_blake2b_update(&ctx, shared, 32);
    crypto_blake2b_update(&ctx, nonce, 32);
    crypto_blake2b_final(&ctx, out);
    crypto_wipe(shared, sizeof shared);
}

static void password_proof(uint8_t out[32], const uint8_t nonce[32], const char *pw) {
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 32);
    crypto_blake2b_update(&ctx, nonce, 32);
    crypto_blake2b_update(&ctx, (const uint8_t *)pw, strlen(pw));
    crypto_blake2b_final(&ctx, out);
}

// ------------------------------------------------------------------ host helpers
static void host_rebuild_players(void) {
    g.player_count = 0;
    g.players[g.player_count].uid = g.instance_id;
    g.players[g.player_count].tid = g.self_tid;
    snprintf(g.players[g.player_count].name, 16, "%s", g.self_name);
    g.players[g.player_count].is_host = true;
    g.players[g.player_count].is_self = true;
    g.player_count++;
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS && g.player_count < g.active.max_players; i++) {
        if (!g.peers[i].active || !g.peers[i].authed) continue;
        g.players[g.player_count].uid = g.peers[i].uid;
        g.players[g.player_count].tid = g.peers[i].tid;
        snprintf(g.players[g.player_count].name, 16, "%s", g.peers[i].name);
        g.players[g.player_count].is_host = false;
        g.players[g.player_count].is_self = false;
        g.player_count++;
    }
    g.active.current = (uint8_t)g.player_count;
}

static bool host_is_banned(uint32_t ip) {
    for (int i = 0; i < g.ban_count; i++)
        if (g.ban_ips[i] == ip) return true;
    return false;
}

static void host_broadcast_beacon(void) {
    uint8_t p[72];
    memset(p, 0, sizeof p);
    put_u64(p + 0, g.instance_id);
    put_u16(p + 8, g.direct_port);
    memcpy(p + 10, g.active.id, 6);
    memcpy(p + 17, g.active.name, 15);
    p[33] = g.active.type;
    p[34] = g.active.current;
    p[35] = g.active.max_players;
    p[36] = g.active.is_private ? 1 : 0;
    // Security fix #2: host pre-censors its own name & hides TID inside public beacons for private lobbies.
    char disp[16];
    if (g.active.is_private) censor_name(g.self_name, disp);
    else snprintf(disp, sizeof disp, "%s", g.self_name);
    memcpy(p + 37, disp, 15);
    put_u32(p + 53, g.active.is_private ? 0u : g.self_tid);
    p[57] = g.active.free_for_all ? 1 : 0;
    p[58] = g.active.mission_req;
    p[59] = g.active.level_cap;
    p[60] = g.active.enforce_stars ? 1 : 0;
    p[61] = g.active.star_req;
    p[62] = g.active.locked_for_edit ? 1 : 0;
    p[63] = g.active.chat_enabled ? 1 : 0;

    struct sockaddr_in bcast = {0};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(NET_LOBBY_PORT);
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_pkt(g.direct_sock, &bcast, MSG_BEACON, p, 64);

    struct sockaddr_in mcast = {0};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(NET_LOBBY_PORT);
    inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mcast.sin_addr);
    send_pkt(g.direct_sock, &mcast, MSG_BEACON, p, 64);
}

static void write_lobby_meta(uint8_t out[12]) {
    memset(out, 0, 12);
    out[0] = g.active.type;
    out[1] = g.active.is_private ? 1 : 0;
    out[2] = g.active.free_for_all ? 1 : 0;
    out[3] = g.active.mission_req;
    out[4] = g.active.level_cap;
    out[5] = g.active.enforce_stars ? 1 : 0;
    out[6] = g.active.star_req;
    out[7] = g.active.locked_for_edit ? 1 : 0;
    out[8] = g.active.chat_enabled ? 1 : 0;
    put_u16(out + 9, g.active.report_count);
}

static void read_lobby_meta(const uint8_t in[12]) {
    g.active.type = in[0] <= 2 ? in[0] : 0;
    g.active.is_private = in[1] != 0;
    g.active.free_for_all = in[2] != 0;
    g.active.mission_req = in[3] <= 27 ? in[3] : 0;
    g.active.level_cap = in[4] <= 100 ? in[4] : 0;
    g.active.enforce_stars = in[5] != 0;
    g.active.star_req = in[6] <= 10 ? in[6] : 0;
    g.active.locked_for_edit = in[7] != 0;
    g.active.chat_enabled = in[8] != 0;
}

static void host_send_state(bool rotate_key) {
    uint8_t old_key[32];
    memcpy(old_key, g.room_key, 32);
    if (rotate_key) random_bytes(g.room_key, 32);
    g.state_seq++;
    host_rebuild_players();

    uint8_t plain[32 + 4 + 12 + 2 + NET_LOBBY_MAX_PLAYERS * 29];
    size_t off = 0;
    memcpy(plain + off, g.room_key, 32); off += 32;
    put_u32(plain + off, g.state_seq); off += 4;
    write_lobby_meta(plain + off); off += 12;
    plain[off++] = (uint8_t)g.player_count;
    plain[off++] = g.active.max_players;
    for (int i = 0; i < g.player_count; i++) {
        put_u64(plain + off, g.players[i].uid); off += 8;
        put_u32(plain + off, g.players[i].tid); off += 4;
        memset(plain + off, 0, 17);
        memcpy(plain + off, g.players[i].name, 15);
        plain[off + 16] = g.players[i].is_host ? 1 : 0;
        off += 17;
    }

    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_STATE;

    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
        if (!g.peers[i].active || !g.peers[i].authed) continue;
        uint8_t pkt[24 + 16 + sizeof plain];
        random_bytes(pkt, 24);
        crypto_aead_lock(pkt + 40, pkt + 24, rotate_key ? g.peers[i].session_key : old_key,
                         pkt, ad, sizeof ad, plain, off);
        send_pkt(g.direct_sock, &g.peers[i].addr, MSG_STATE, pkt, (uint16_t)(40 + off));
    }
    crypto_wipe(old_key, sizeof old_key);
    crypto_wipe(plain, sizeof plain);
}

static void host_relay_chat(const char *sender, uint32_t sender_tid, const char *text, int exclude_slot) {
    uint8_t plain[20 + NET_LOBBY_CHAT_LEN + 1];
    memset(plain, 0, sizeof plain);
    snprintf((char *)plain, 16, "%s", sender);
    put_u32(plain + 16, sender_tid);
    size_t tlen = strlen(text);
    if (tlen > NET_LOBBY_CHAT_LEN) tlen = NET_LOBBY_CHAT_LEN;
    memcpy(plain + 20, text, tlen);
    size_t plen = 20 + tlen;

    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_CHAT;

    uint8_t pkt[24 + 16 + sizeof plain];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, plain, plen);
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
        if (i == exclude_slot || !g.peers[i].active || !g.peers[i].authed) continue;
        send_pkt(g.direct_sock, &g.peers[i].addr, MSG_CHAT, pkt, (uint16_t)(40 + plen));
    }
}

static int find_peer_by_addr(const struct sockaddr_in *from) {
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
        if (g.peers[i].active && g.peers[i].addr.sin_addr.s_addr == from->sin_addr.s_addr &&
            g.peers[i].addr.sin_port == from->sin_port)
            return i;
    return -1;
}

// ------------------------------------------------------------------ packet handlers
static void compute_join_receipt(uint8_t out[32], const uint8_t secret[32], const char *id, uint64_t uid) {
    uint8_t msg[14];
    memset(msg, 0, sizeof msg);
    memcpy(msg, id, 6);
    put_u64(msg + 6, uid);
    crypto_blake2b_keyed(out, 32, secret, 32, msg, sizeof msg);
}

static bool host_has_joined_uid(uint64_t uid) {
    for (int i = 0; i < g.host_joined_count; i++)
        if (g.host_joined_uids[i] == uid) return true;
    return false;
}

static void host_add_joined_uid(uint64_t uid) {
    if (host_has_joined_uid(uid)) return;
    if (g.host_joined_count < 64) g.host_joined_uids[g.host_joined_count++] = uid;
}

static bool get_join_receipt(const char *id, uint8_t out[32]) {
    for (int i = 0; i < g.joined_history_count; i++) {
        if (!strcmp(g.joined_history[i].id, id)) {
            if (out) memcpy(out, g.joined_history[i].receipt, 32);
            return true;
        }
    }
    return false;
}

static void save_join_receipt(const char *id, const uint8_t receipt[32]) {
    for (int i = 0; i < g.joined_history_count; i++) {
        if (!strcmp(g.joined_history[i].id, id)) {
            memcpy(g.joined_history[i].receipt, receipt, 32);
            return;
        }
    }
    if (g.joined_history_count < 32) {
        snprintf(g.joined_history[g.joined_history_count].id, 7, "%.6s", id);
        memcpy(g.joined_history[g.joined_history_count].receipt, receipt, 32);
        g.joined_history_count++;
    }
}

static void apply_reports_to_lobby(NetLobbyInfo *info) {
    info->report_count = 0;
    memset(info->report_reasons, 0, sizeof info->report_reasons);
    for (int i = 0; i < g.report_entry_count; i++) {
        if (!strcmp(g.reports[i].id, info->id)) {
            if (info->report_count >= 5) break; // cap at 5 reports per lobby
            info->report_count++;
            if (g.reports[i].reason < 5 && info->report_reasons[g.reports[i].reason] < 255)
                info->report_reasons[g.reports[i].reason]++;
        }
    }
}

static void record_report(const char *id, uint64_t uid, uint8_t reason) {
    if (!id || !id[0] || reason >= 5) return;
    int existing = 0;
    for (int i = 0; i < g.report_entry_count; i++) {
        if (!strcmp(g.reports[i].id, id)) {
            if (g.reports[i].uid == uid) return;
            existing++;
        }
    }
    if (existing >= 5) return; // stop counting beyond 5 reports
    if (g.report_entry_count < 256) {
        snprintf(g.reports[g.report_entry_count].id, 7, "%.6s", id);
        g.reports[g.report_entry_count].uid = uid;
        g.reports[g.report_entry_count].reason = reason;
        g.report_entry_count++;
    }
    for (int i = 0; i < g.discovered_count; i++) {
        if (!strcmp(g.discovered[i].id, id)) apply_reports_to_lobby(&g.discovered[i]);
    }
}

// Exact Gen-8 (Pokémon Legends: Arceus) min/max EXP per level across all 6 growth rates (0 false positives).
static const uint32_t k_pa8_min_exp[101] = {
    0,0,4,13,32,65,112,178,276,393,540,742,967,1230,1591,1957,2457,3046,3732,4526,
    5440,6458,7577,8825,10208,11735,13411,15244,17242,19411,21600,23832,26214,28749,31443,34300,37324,40522,43897,47455,
    51200,55136,59270,63605,68147,72900,77868,83058,88473,94119,100000,106120,112486,119101,125971,133100,140492,148154,156089,164303,
    172800,181584,190662,200037,209715,219700,229996,240610,251545,262807,274400,286328,296358,305767,316074,326531,336255,346965,357812,367807,
    378880,390077,400293,411686,423190,433572,445239,457001,467489,479378,491346,501878,513934,526049,536557,548720,560922,571333,583539,591882,
    600000
};
static const uint32_t k_pa8_max_exp[101] = {
    0,14,56,121,236,405,636,941,1325,1799,2368,3040,3821,4718,5736,6880,8154,9563,11110,12799,
    14631,16609,18736,21011,23436,26011,28736,31609,34631,37799,41110,44563,48154,51880,55736,59718,63821,68589,74147,79999,
    86150,92609,99382,106479,113905,121669,129777,138239,147060,156249,165812,175759,186095,196829,207967,219519,231490,243889,256722,269999,
    283725,300292,315058,335543,351519,373743,390990,415049,433630,459619,479599,507616,529062,559208,582186,614565,639145,673862,700114,737279,
    765274,804996,834808,877200,908904,954083,987753,1035836,1071551,1122659,1160498,1214752,1254795,1312321,1354651,1415576,1460275,1524730,1571883,1639999,
    1640000
};

// Sanity-check compact party summary sent by joiner (18 bytes per slot: sp u16, exp u32, lv u8, chk_ok u8, moves 4xu16, iv_ok u8, pad u8)
static bool host_verify_party_summary(const uint8_t *buf, uint8_t count) {
    if (count == 0 || count > 6) return false;
    for (int i = 0; i < count; i++) {
        const uint8_t *s = buf + i * 18;
        uint16_t sp = get_u16(s);
        uint32_t exp = get_u32(s + 2);
        uint8_t lv = s[6];
        uint8_t chk_ok = s[7];
        if (!chk_ok || sp == 0 || sp > 905 || lv < 1 || lv > 100) return false;
        if (exp < k_pa8_min_exp[lv] || exp > k_pa8_max_exp[lv]) return false;
        int nz_moves = 0;
        uint16_t m[4];
        for (int k = 0; k < 4; k++) {
            m[k] = get_u16(s + 8 + k * 2);
            if (m[k] > 850) return false;
            if (m[k] != 0) nz_moves++;
            for (int j = 0; j < k; j++)
                if (m[k] != 0 && m[k] == m[j]) return false;
        }
        if (nz_moves == 0 || !s[16]) return false;
    }
    return true;
}

static bool is_emoji_cp(uint32_t cp) {
    return (cp >= 0x2600 && cp <= 0x27BF) || (cp >= 0x2B00 && cp <= 0x2BFF) || (cp >= 0x1F000 && cp <= 0x1FAFF);
}

static bool ascii_ieq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (!ca) return false;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

static bool chat_contains_link(const char *s) {
    static const char *const tlds[] = {".com",".net",".org",".io",".gg",".tv",".me",".co",".ru",".uk",".de",".fr",".jp",".xyz",".info",".link",".ly",".be",".app",".dev", NULL};
    for (const char *p = s; *p; p++) {
        if (ascii_ieq(p, "http://", 7) || ascii_ieq(p, "https://", 8) || ascii_ieq(p, "ftp://", 6) ||
            ascii_ieq(p, "www.", 4) || ascii_ieq(p, "discord.gg", 10) || ascii_ieq(p, "t.me/", 5) || ascii_ieq(p, "bit.ly/", 7))
            return true;
        if (*p == '.' && p > s && ((p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') || (p[-1] >= '0' && p[-1] <= '9'))) {
            for (int i = 0; tlds[i]; i++) {
                size_t tl = strlen(tlds[i]);
                if (ascii_ieq(p, tlds[i], tl)) {
                    char nx = p[tl];
                    if (nx == 0 || nx == '/' || nx == ' ' || nx == '?' || nx == '#' || nx == ':' || nx == ',' || nx == '.')
                        return true;
                }
            }
        }
    }
    return false;
}

static int chat_count_emojis(const char *s) {
    int count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = *p;
        int len = 1;
        if ((cp & 0xE0) == 0xC0 && p[1]) { cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
        else if ((cp & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((cp & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
        else if ((cp & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { cp = ((cp & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4; }
        p += len;
        if (cp == 0xFE0F || cp == 0x200D) continue;
        if (is_emoji_cp(cp)) count++;
    }
    return count;
}

static const char *chat_validate(const char *s) {
    if (chat_count_emojis(s) > 3) return "Max 3 emojis per message.";
    if (chat_contains_link(s)) return "Links are not allowed in chat.";
    return NULL;
}

static void handle_beacon(const struct sockaddr_in *from, const uint8_t *p, uint16_t len) {
    if (len < 57) return;
    uint64_t inst = get_u64(p);
    if (inst == g.instance_id) return; // ignore own beacon

    uint64_t t = now_ms();
    NetLobbyInfo info;
    memset(&info, 0, sizeof info);
    info.instance_id = inst;
    info.addr_ip = from->sin_addr.s_addr;
    info.direct_port = get_u16(p + 8);
    memcpy(info.id, p + 10, 6);
    memcpy(info.name, p + 17, 15);
    info.type = p[33] <= 2 ? p[33] : 0;
    info.current = p[34];
    info.max_players = p[35] < 2 ? 2 : (p[35] > 5 ? 5 : p[35]);
    info.is_private = p[36] != 0;
    memcpy(info.host_display, p + 37, 15);
    info.host_tid = get_u32(p + 53);
    if (len >= 60) {
        info.free_for_all = p[57] != 0;
        info.mission_req = p[58];
        info.level_cap = p[59] <= 100 ? p[59] : 0;
    }
    if (len >= 63) {
        info.enforce_stars = p[60] != 0;
        info.star_req = p[61] <= 10 ? p[61] : 0;
        info.locked_for_edit = p[62] != 0;
    }
    info.chat_enabled = (len >= 64) ? (p[63] != 0) : true;
    apply_reports_to_lobby(&info);
    info.last_seen_ms = t;

    for (int i = 0; i < g.discovered_count; i++) {
        if (!strcmp(g.discovered[i].id, info.id)) {
            g.discovered[i] = info;
            return;
        }
    }
    if (g.discovered_count < NET_LOBBY_MAX_LIST) g.discovered[g.discovered_count++] = info;
}

static int peer_slot_for_player_idx(int player_idx);

static bool host_transfer_to_slot(int new_host_slot, bool old_host_leaving) {
    if (new_host_slot < 0 || !g.peers[new_host_slot].active || !g.peers[new_host_slot].authed) return false;
    HostPeer target = g.peers[new_host_slot];
    uint8_t old_room_key[32];
    memcpy(old_room_key, g.room_key, 32);

    struct { uint32_t ip; uint16_t port; uint64_t uid; uint32_t tid; char name[16]; } carry[NET_LOBBY_MAX_PLAYERS];
    int carry_n = 0;
    if (!old_host_leaving && carry_n < NET_LOBBY_MAX_PLAYERS) {
        carry[carry_n].ip = 0;
        carry[carry_n].port = g.direct_port;
        carry[carry_n].uid = g.instance_id;
        carry[carry_n].tid = g.self_tid;
        snprintf(carry[carry_n].name, 16, "%s", g.self_name);
        carry_n++;
    }
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS && carry_n < NET_LOBBY_MAX_PLAYERS; i++) {
        if (i == new_host_slot || !g.peers[i].active || !g.peers[i].authed) continue;
        carry[carry_n].ip = g.peers[i].addr.sin_addr.s_addr;
        carry[carry_n].port = ntohs(g.peers[i].addr.sin_port);
        carry[carry_n].uid = g.peers[i].uid;
        carry[carry_n].tid = g.peers[i].tid;
        snprintf(carry[carry_n].name, 16, "%s", g.peers[i].name);
        carry_n++;
    }

    uint8_t plain[NET_MAX_PKT];
    size_t off = 0;
    memcpy(plain + off, g.room_key, 32); off += 32;
    memcpy(plain + off, g.active.id, 6); off += 6;
    plain[off++] = g.active.type;
    plain[off++] = g.active.max_players;
    plain[off++] = g.active.is_private ? 1 : 0;
    memset(plain + off, 0, 16); snprintf((char *)(plain + off), 16, "%s", g.active.name); off += 16;
    memset(plain + off, 0, 32); snprintf((char *)(plain + off), 32, "%s", g.host_password); off += 32;
    plain[off++] = (uint8_t)carry_n;
    for (int i = 0; i < carry_n && off + 34 < sizeof plain - 64; i++) {
        put_u32(plain + off, carry[i].ip); off += 4;
        put_u16(plain + off, carry[i].port); off += 2;
        put_u64(plain + off, carry[i].uid); off += 8;
        put_u32(plain + off, carry[i].tid); off += 4;
        memset(plain + off, 0, 16); snprintf((char *)(plain + off), 16, "%s", carry[i].name); off += 16;
    }
    int bans_send = g.ban_count;
    if (off + 1 + bans_send * 4 > sizeof plain - 64) bans_send = (int)((sizeof plain - 64 - off - 1) / 4);
    plain[off++] = (uint8_t)bans_send;
    for (int i = 0; i < bans_send; i++) { put_u32(plain + off, g.ban_ips[i]); off += 4; }

    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_PROMOTE;
    uint8_t pkt[NET_MAX_PKT];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, target.session_key, pkt, ad, sizeof ad, plain, off);
    send_pkt(g.direct_sock, &target.addr, MSG_PROMOTE, pkt, (uint16_t)(40 + off));
    crypto_wipe(plain, sizeof plain);

    uint8_t chg_plain[34];
    put_u32(chg_plain, target.addr.sin_addr.s_addr);
    put_u16(chg_plain + 4, ntohs(target.addr.sin_port));
    put_u64(chg_plain + 6, target.uid);
    put_u32(chg_plain + 14, target.tid);
    memset(chg_plain + 18, 0, 16);
    snprintf((char *)(chg_plain + 18), 16, "%s", target.name);
    uint8_t chg_ad[7];
    memcpy(chg_ad, g.active.id, 6);
    chg_ad[6] = MSG_HOST_CHG;
    uint8_t chg_pkt[24 + 16 + sizeof chg_plain];
    random_bytes(chg_pkt, 24);
    crypto_aead_lock(chg_pkt + 40, chg_pkt + 24, old_room_key, chg_pkt, chg_ad, sizeof chg_ad, chg_plain, sizeof chg_plain);
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
        if (i == new_host_slot || !g.peers[i].active || !g.peers[i].authed) continue;
        send_pkt(g.direct_sock, &g.peers[i].addr, MSG_HOST_CHG, chg_pkt, (uint16_t)(40 + sizeof chg_plain));
    }
    crypto_wipe(old_room_key, sizeof old_room_key);

    if (!old_host_leaving) {
        g.host_addr = target.addr;
        // All remaining peers share room_key, so future PROMOTE packets use room_key too.
        memcpy(g.guest_session_key, g.room_key, 32);
        // Immediately flip the Host tag locally (no wait for round-trip STATE packet).
        for (int i = 0; i < g.player_count; i++)
            g.players[i].is_host = (g.players[i].uid == target.uid);
        g.active.host_tid = target.tid;
        snprintf(g.active.host_display, sizeof g.active.host_display, "%s", target.name);
        memset(g.peers, 0, sizeof g.peers);
        g.state = NET_STATE_JOINED;
        g.is_host = false;
        g.last_hb_ms = now_ms();
        g.last_hb_sent_ms = g.last_hb_ms;
        char msg[64];
        snprintf(msg, sizeof msg, "%s is now the host.", target.name);
        push_chat("", 0, msg, false, true);
        set_status(msg, false);
    }
    return true;
}

static void handle_direct_pkt(const struct sockaddr_in *from, uint8_t type, const uint8_t *p, uint16_t len) {
    uint64_t t = now_ms();

    if (g.state == NET_STATE_HOSTING) {
        if (type == MSG_JOIN_REQ && len >= 67) {
            if (strncmp((const char *)p, g.active.id, 6) != 0) {
                uint8_t e = ERR_NOTFOUND;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
            if (host_is_banned(from->sin_addr.s_addr)) {
                uint8_t e = ERR_BANNED;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
            host_rebuild_players();
            if (g.player_count >= g.active.max_players) {
                uint8_t e = ERR_FULL;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
            int slot = find_peer_by_addr(from);
            if (slot < 0) {
                for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
                    if (!g.peers[i].active) { slot = i; break; }
            }
            if (slot < 0) {
                uint8_t e = ERR_FULL;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
            if (g.active.locked_for_edit) {
                uint8_t e = ERR_LOCKED;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
            if (len >= 72) {
                bool j_save_ok = p[70] != 0;
                uint8_t j_pcnt = p[71];
                if (!j_save_ok || len < (uint16_t)(72 + j_pcnt * 18) || !host_verify_party_summary(p + 72, j_pcnt)) {
                    uint8_t e = ERR_INVALID_SAVE;
                    send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                    return;
                }
            }
            if (len >= 69) {
                uint8_t j_mission = p[67];
                uint8_t j_maxlvl  = p[68];
                uint8_t j_stars   = len >= 70 ? p[69] : 0;
                if (g.active.type != 2 && !g.active.free_for_all && g.active.mission_req > 0 && j_mission > g.active.mission_req) {
                    uint8_t e = ERR_MISSION;
                    send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                    return;
                }
                if (g.active.level_cap > 0 && j_maxlvl > g.active.level_cap) {
                    uint8_t e = ERR_LEVELCAP;
                    send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                    return;
                }
                if (g.active.enforce_stars && j_stars > g.active.star_req) {
                    uint8_t e = ERR_STARS;
                    send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                    return;
                }
            }
            HostPeer *hp = &g.peers[slot];
            crypto_wipe(hp, sizeof *hp);
            hp->active = true;
            hp->authed = false;
            hp->addr = *from;
            hp->last_seen_ms = t;
            sanitize_text((const char *)(p + 7), hp->name, sizeof hp->name);
            if (!hp->name[0]) snprintf(hp->name, sizeof hp->name, "Trainer");
            memcpy(hp->client_pk, p + 23, 32);
            hp->uid = get_u64(p + 55);
            hp->tid = get_u32(p + 63);
            random_bytes(hp->host_sk, 32);
            crypto_x25519_public_key(hp->host_pk, hp->host_sk);
            random_bytes(hp->auth_nonce, 32);
            derive_session_key(hp->session_key, hp->host_sk, hp->client_pk, hp->auth_nonce);

            uint8_t ch[65];
            ch[0] = g.active.is_private ? 1 : 0;
            memcpy(ch + 1, hp->host_pk, 32);
            memcpy(ch + 33, hp->auth_nonce, 32);
            send_pkt(g.direct_sock, from, MSG_CHALLENGE, ch, sizeof ch);
            return;
        }
        int slot = find_peer_by_addr(from);
        if (slot < 0) return;
        HostPeer *hp = &g.peers[slot];
        hp->last_seen_ms = t;

        if (type == MSG_JOIN_AUTH && !hp->authed && len >= 39) {
            if (strncmp((const char *)p, g.active.id, 6) != 0) return;
            if (g.active.is_private) {
                uint8_t expected[32];
                password_proof(expected, hp->auth_nonce, g.host_password);
                int bad = crypto_verify32(expected, p + 7);
                crypto_wipe(expected, sizeof expected);
                if (bad != 0) {
                    uint8_t e = ERR_PASSWORD;
                    send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                    crypto_wipe(hp, sizeof *hp);
                    return;
                }
            }
            hp->authed = true;
            host_add_joined_uid(hp->uid);
            uint8_t rcpt[32];
            compute_join_receipt(rcpt, g.host_report_secret, g.active.id, hp->uid);
            host_rebuild_players();
            // Build AEAD-encrypted JOIN_OK with room_key + receipt + state_seq + meta + full host name + TID.
            uint8_t plain[32 + 32 + 4 + 12 + 20 + 2 + NET_LOBBY_MAX_PLAYERS * 29];
            size_t off = 0;
            memcpy(plain + off, g.room_key, 32); off += 32;
            memcpy(plain + off, rcpt, 32); off += 32;
            put_u32(plain + off, g.state_seq); off += 4;
            write_lobby_meta(plain + off); off += 12;
            memset(plain + off, 0, 16);
            memcpy(plain + off, g.self_name, strlen(g.self_name) < 15 ? strlen(g.self_name) : 15);
            off += 16;
            put_u32(plain + off, g.self_tid); off += 4;
            plain[off++] = (uint8_t)g.player_count;
            plain[off++] = g.active.max_players;
            for (int i = 0; i < g.player_count; i++) {
                put_u64(plain + off, g.players[i].uid); off += 8;
                put_u32(plain + off, g.players[i].tid); off += 4;
                memset(plain + off, 0, 17);
                memcpy(plain + off, g.players[i].name, 15);
                plain[off + 16] = g.players[i].is_host ? 1 : 0;
                off += 17;
            }
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_JOIN_OK;
            uint8_t pkt[24 + 16 + sizeof plain];
            random_bytes(pkt, 24);
            crypto_aead_lock(pkt + 40, pkt + 24, hp->session_key, pkt, ad, sizeof ad, plain, off);
            send_pkt(g.direct_sock, from, MSG_JOIN_OK, pkt, (uint16_t)(40 + off));
            crypto_wipe(plain, sizeof plain);
            push_chat("", 0, "A player joined the lobby.", false, true);
            host_send_state(false);
            return;
        }
        if (!hp->authed) return;

        if (type == MSG_HEARTBEAT) {
            uint8_t seqb[4];
            put_u32(seqb, g.state_seq);
            send_pkt(g.direct_sock, from, MSG_HEARTBEAT, seqb, 4);
            return;
        }
        if (type == MSG_SYNC) {
            host_send_state(false);
            return;
        }
        if (type == MSG_EXIT) {
            char msg[64];
            snprintf(msg, sizeof msg, "%s left the lobby.", hp->name);
            crypto_wipe(hp, sizeof *hp);
            push_chat("", 0, msg, false, true);
            host_send_state(true); // rotate room key so departed peer cannot decrypt future chat
            return;
        }
        if (type == MSG_CHAT && len > 40 + 20) {
            if (t - hp->last_chat_ms < NET_CHAT_RATE_MS) return;
            hp->last_chat_ms = t;
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_CHAT;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) != 0) return;
            plain[ct_len] = 0;
            char text[NET_LOBBY_CHAT_LEN + 1];
            if (!g.active.chat_enabled) return;
            sanitize_text((const char *)(plain + 20), text, sizeof text);
            if (!text[0] || chat_validate(text) != NULL) return;
            push_chat(hp->name, hp->tid, text, false, false);
            host_relay_chat(hp->name, hp->tid, text, slot);
            return;
        }
        return;
    }

    if (g.state == NET_STATE_CONNECTING) {
        if (from->sin_addr.s_addr != g.host_addr.sin_addr.s_addr || from->sin_port != g.host_addr.sin_port) return;
        if (type == MSG_JOIN_ERR && len >= 1) {
            const char *why = p[0] == ERR_PASSWORD ? "Incorrect password."
                            : p[0] == ERR_FULL ? "Lobby is full."
                            : p[0] == ERR_BANNED ? "You are banned from this lobby."
                            : p[0] == ERR_MISSION ? "Blocked: Your main mission is ahead of the host's."
                            : p[0] == ERR_LEVELCAP ? "Blocked: A Pokémon in your party or boxes exceeds the level cap."
                            : p[0] == ERR_STARS ? "Blocked: Your Galaxy Star Rank is higher than the host's."
                            : p[0] == ERR_LOCKED ? "Host is updating lobby settings — try again shortly."
                            : p[0] == ERR_INVALID_SAVE ? "Blocked: Save / Pokémon integrity check failed."
                            : "Could not join lobby.";
            if (p[0] == ERR_BANNED) g.banned_alert = true;
            set_status(why, true);
            crypto_wipe(g.guest_sk, 32);
            crypto_wipe(g.pending_password, sizeof g.pending_password);
            g.state = NET_STATE_IDLE;
            return;
        }
        if (type == MSG_CHALLENGE && len >= 65) {
            uint8_t nonce[32];
            memcpy(nonce, p + 33, 32);
            derive_session_key(g.guest_session_key, g.guest_sk, p + 1, nonce);
            uint8_t auth[39];
            memset(auth, 0, sizeof auth);
            memcpy(auth, g.pending_lobby_id, 6);
            if (p[0]) password_proof(auth + 7, nonce, g.pending_password);
            crypto_wipe(g.pending_password, sizeof g.pending_password);
            send_pkt(g.direct_sock, &g.host_addr, MSG_JOIN_AUTH, auth, sizeof auth);
            return;
        }
        if (type == MSG_JOIN_OK && len >= 40 + 54) {
            uint8_t ad[7];
            memcpy(ad, g.pending_lobby_id, 6);
            ad[6] = MSG_JOIN_OK;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            if (crypto_aead_unlock(plain, p + 24, g.guest_session_key, p, ad, sizeof ad, p + 40, ct_len) != 0) {
                set_status("Lobby handshake failed.", true);
                g.state = NET_STATE_IDLE;
                return;
            }
            memcpy(g.room_key, plain, 32);
            size_t off = 32;
            if (ct_len >= 32 + 32 + 4 + 12 + 20 + 2) {
                save_join_receipt(g.active.id, plain + off); off += 32;
                g.local_state_seq = get_u32(plain + off); off += 4;
                read_lobby_meta(plain + off); off += 12;
            }
            // Full host name + TID revealed only after password verification succeeded!
            char full_host[16];
            memcpy(full_host, plain + off, 15);
            full_host[15] = 0;
            snprintf(g.active.host_display, sizeof g.active.host_display, "%s", full_host);
            g.active.host_tid = get_u32(plain + off + 16);
            int cnt = plain[off + 20];
            g.active.max_players = plain[off + 21];
            g.player_count = 0;
            off += 22;
            for (int i = 0; i < cnt && i < NET_LOBBY_MAX_PLAYERS && off + 29 <= ct_len; i++) {
                g.players[i].uid = get_u64(plain + off); off += 8;
                g.players[i].tid = get_u32(plain + off); off += 4;
                memcpy(g.players[i].name, plain + off, 15);
                g.players[i].name[15] = 0;
                g.players[i].is_host = plain[off + 16] != 0;
                g.players[i].is_self = (g.players[i].uid == g.instance_id);
                g.player_count++;
                off += 17;
            }
            g.active.current = (uint8_t)g.player_count;
            g.state = NET_STATE_JOINED;
            g.is_host = false;
            g.last_hb_ms = t;
            g.last_hb_sent_ms = t;
            g.chat_count = 0;
            push_chat("", 0, "Joined lobby. Chat is end-to-end encrypted (XChaCha20-Poly1305).", false, true);
            set_status("Joined lobby.", false);
            crypto_wipe(plain, sizeof plain);
            return;
        }
        return;
    }

    if (g.state == NET_STATE_JOINED) {
        if (from->sin_addr.s_addr != g.host_addr.sin_addr.s_addr || from->sin_port != g.host_addr.sin_port) return;
        g.last_hb_ms = t;
        if (type == MSG_HEARTBEAT) {
            if (len >= 4 && get_u32(p) != g.local_state_seq)
                send_pkt(g.direct_sock, &g.host_addr, MSG_SYNC, NULL, 0);
            return;
        }
        if (type == MSG_EXIT) {
            set_status("Host closed the lobby.", false);
            net_lobby_leave();
            return;
        }
        if (type == MSG_KICK) {
            set_status("You were kicked from the lobby.", true);
            net_lobby_leave();
            return;
        }
        if (type == MSG_BAN) {
            g.banned_alert = true;
            set_status("You are banned from this lobby.", true);
            net_lobby_leave();
            return;
        }
        if (type == MSG_HOST_CHG && len >= 40 + 34) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_HOST_CHG;
            uint8_t plain[40];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 34) != 0) return;
            uint32_t new_ip = get_u32(plain);
            uint16_t new_port = get_u16(plain + 4);
            uint64_t new_uid = get_u64(plain + 6);
            uint32_t new_tid = get_u32(plain + 14);
            char new_host[16];
            memcpy(new_host, plain + 18, 15); new_host[15] = 0;
            if (new_ip != 0) g.host_addr.sin_addr.s_addr = new_ip;
            g.host_addr.sin_port = htons(new_port);
            g.active.host_tid = new_tid;
            snprintf(g.active.host_display, sizeof g.active.host_display, "%s", new_host);
            for (int i = 0; i < g.player_count; i++)
                g.players[i].is_host = (g.players[i].uid == new_uid);
            char msg[64];
            snprintf(msg, sizeof msg, "%s is now the host.", new_host);
            push_chat("", 0, msg, false, true);
            set_status(msg, false);
            return;
        }
        if (type == MSG_PROMOTE && len >= 40 + 90) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_PROMOTE;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            bool pok = crypto_aead_unlock(plain, p + 24, g.guest_session_key, p, ad, sizeof ad, p + 40, ct_len) == 0;
            if (!pok) pok = crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) == 0;
            if (!pok) return;
            size_t off = 0;
            memcpy(g.room_key, plain + off, 32); off += 32;
            memcpy(g.active.id, plain + off, 6); g.active.id[6] = 0; off += 6;
            g.active.type = plain[off++];
            g.active.max_players = plain[off++];
            g.active.is_private = plain[off++] != 0;
            memcpy(g.active.name, plain + off, 15); g.active.name[15] = 0; off += 16;
            memcpy(g.host_password, plain + off, 31); g.host_password[31] = 0; off += 32;
            int carry_n = plain[off++];
            memset(g.peers, 0, sizeof g.peers);
            for (int i = 0; i < carry_n && i < NET_LOBBY_MAX_PLAYERS && off + 34 <= ct_len; i++) {
                uint32_t pip = get_u32(plain + off); off += 4;
                uint16_t pport = get_u16(plain + off); off += 2;
                uint64_t puid = get_u64(plain + off); off += 8;
                uint32_t ptid = get_u32(plain + off); off += 4;
                HostPeer *hp = &g.peers[i];
                hp->active = true;
                hp->authed = true;
                hp->uid = puid;
                hp->tid = ptid;
                hp->addr.sin_family = AF_INET;
                hp->addr.sin_addr.s_addr = (pip == 0) ? from->sin_addr.s_addr : pip;
                hp->addr.sin_port = htons(pport);
                memcpy(hp->session_key, g.room_key, 32);
                memcpy(hp->name, plain + off, 15); hp->name[15] = 0; off += 16;
                hp->last_seen_ms = t;
            }
            if (off < ct_len) {
                int bn = plain[off++];
                g.ban_count = 0;
                for (int i = 0; i < bn && i < NET_MAX_BANS && off + 4 <= ct_len; i++) {
                    g.ban_ips[g.ban_count++] = get_u32(plain + off);
                    off += 4;
                }
            }
            g.state = NET_STATE_HOSTING;
            g.is_host = true;
            g.active.locked_for_edit = true;
            g.edit_prompt = true;
            g.active.host_tid = g.self_tid;
            snprintf(g.active.host_display, sizeof g.active.host_display, "%s", g.self_name);
            host_send_state(false);
            host_broadcast_beacon();
            g.last_beacon_ms = t;
            push_chat("", 0, "You are now the host.", false, true);
            set_status("You are now the lobby host.", false);
            crypto_wipe(plain, sizeof plain);
            return;
        }
        if (type == MSG_STATE && len >= 40 + 50) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_STATE;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            bool ok = crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) == 0;
            if (!ok) ok = crypto_aead_unlock(plain, p + 24, g.guest_session_key, p, ad, sizeof ad, p + 40, ct_len) == 0;
            if (!ok) return;
            memcpy(g.room_key, plain, 32);
            size_t off = 32;
            g.local_state_seq = get_u32(plain + off); off += 4;
            read_lobby_meta(plain + off); off += 12;
            int cnt = plain[off++];
            g.active.max_players = plain[off++];
            g.player_count = 0;
            for (int i = 0; i < cnt && i < NET_LOBBY_MAX_PLAYERS && off + 29 <= ct_len; i++) {
                g.players[i].uid = get_u64(plain + off); off += 8;
                g.players[i].tid = get_u32(plain + off); off += 4;
                memcpy(g.players[i].name, plain + off, 15);
                g.players[i].name[15] = 0;
                g.players[i].is_host = plain[off + 16] != 0;
                g.players[i].is_self = (g.players[i].uid == g.instance_id);
                g.player_count++;
                off += 17;
            }
            g.active.current = (uint8_t)g.player_count;
            crypto_wipe(plain, sizeof plain);
            return;
        }
        if (type == MSG_CHAT && len > 40 + 20) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_CHAT;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) != 0) return;
            plain[ct_len] = 0;
            char sender[16], text[NET_LOBBY_CHAT_LEN + 1];
            memcpy(sender, plain, 15); sender[15] = 0;
            uint32_t stid = get_u32(plain + 16);
            if (!g.active.chat_enabled) return;
            sanitize_text((const char *)(plain + 20), text, sizeof text);
            if (!text[0] || chat_validate(text) != NULL) return;
            push_chat(sender, stid, text, stid == g.self_tid && strcmp(sender, g.self_name) == 0, false);
            return;
        }
    }
}

static void recv_loop(net_sock_t s, bool is_bcast) {
    if (s == NET_INVALID_SOCK) return;
    uint8_t buf[NET_MAX_PKT];
    for (int iter = 0; iter < 32; iter++) {
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        int n = recvfrom(s, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
        if (n < 8) break;
        if (get_u32(buf) != NET_MAGIC || buf[4] != NET_PROTO_VER) continue;
        uint8_t type = buf[5];
        uint16_t plen = get_u16(buf + 6);
        if (8 + plen != n) continue;
        if (is_bcast) {
            if (type == MSG_BEACON) handle_beacon(&from, buf + 8, plen);
            else if (type == MSG_REPORT && plen >= 48) {
                char rid[7]; memcpy(rid, buf + 8, 6); rid[6] = 0;
                uint64_t ruid = get_u64(buf + 15);
                uint8_t rsn = buf[23];
                const uint8_t *rcpt = buf + 24;
                if (g.state == NET_STATE_HOSTING && !strcmp(rid, g.active.id)) {
                    uint8_t exp[32];
                    compute_join_receipt(exp, g.host_report_secret, rid, ruid);
                    if (!host_has_joined_uid(ruid) || crypto_verify32(exp, rcpt) != 0) continue;
                }
                record_report(rid, ruid, rsn);
            }
        } else {
            handle_direct_pkt(&from, type, buf + 8, plen);
        }
    }
}

// ------------------------------------------------------------------ public API
bool net_lobby_init(void) {
    if (g.inited) return true;
    memset(&g, 0, sizeof g);
    g.bcast_sock = g.direct_sock = NET_INVALID_SOCK;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        set_status("Networking failed to initialize (Winsock).", true);
        return false;
    }
#endif
    random_bytes((uint8_t *)&g.instance_id, sizeof g.instance_id);

    g.direct_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g.direct_sock != NET_INVALID_SOCK) {
        int yes = 1;
        setsockopt(g.direct_sock, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
        struct sockaddr_in la = {0};
        la.sin_family = AF_INET;
        la.sin_port = 0;
        la.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g.direct_sock, (struct sockaddr *)&la, sizeof la) == 0) {
            socklen_t sl = sizeof la;
            if (getsockname(g.direct_sock, (struct sockaddr *)&la, &sl) == 0)
                g.direct_port = ntohs(la.sin_port);
            set_nonblock(g.direct_sock);
        } else {
            net_close(g.direct_sock);
            g.direct_sock = NET_INVALID_SOCK;
        }
    }

    g.bcast_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g.bcast_sock != NET_INVALID_SOCK) {
        int yes = 1;
        setsockopt(g.bcast_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
        struct sockaddr_in ba = {0};
        ba.sin_family = AF_INET;
        ba.sin_port = htons(NET_LOBBY_PORT);
        ba.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g.bcast_sock, (struct sockaddr *)&ba, sizeof ba) == 0) {
            struct ip_mreq mr = {0};
            inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mr.imr_multiaddr);
            mr.imr_interface.s_addr = htonl(INADDR_ANY);
            setsockopt(g.bcast_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&mr, sizeof mr);
            set_nonblock(g.bcast_sock);
        } else {
            net_close(g.bcast_sock);
            g.bcast_sock = NET_INVALID_SOCK;
        }
    }

    g.inited = (g.direct_sock != NET_INVALID_SOCK);
    return g.inited;
}

bool net_lobby_ready(void) { return g.inited; }

void net_lobby_tick(void) {
    if (!g.inited) return;
    recv_loop(g.bcast_sock, true);
    recv_loop(g.direct_sock, false);

    uint64_t t = now_ms();
    // Expire stale discovered lobbies
    for (int i = 0; i < g.discovered_count;) {
        if (t - g.discovered[i].last_seen_ms > NET_LOBBY_TTL_MS) {
            g.discovered[i] = g.discovered[--g.discovered_count];
        } else i++;
    }

    if (g.state == NET_STATE_HOSTING) {
        if (t - g.last_beacon_ms >= NET_BEACON_MS) {
            g.last_beacon_ms = t;
            host_broadcast_beacon();
        }
        bool changed = false;
        for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
            if (g.peers[i].active && t - g.peers[i].last_seen_ms > NET_PEER_TTL_MS) {
                bool was_authed = g.peers[i].authed;
                char name[16];
                snprintf(name, sizeof name, "%s", g.peers[i].name);
                crypto_wipe(&g.peers[i], sizeof g.peers[i]);
                if (was_authed) {
                    char msg[64];
                    snprintf(msg, sizeof msg, "%s timed out.", name);
                    push_chat("", 0, msg, false, true);
                    changed = true;
                }
            }
        }
        if (changed) host_send_state(true);
    } else if (g.state == NET_STATE_CONNECTING) {
        if (t - g.connect_start_ms > 5000) {
            set_status("Timed out connecting to lobby host.", true);
            crypto_wipe(g.guest_sk, 32);
            crypto_wipe(g.pending_password, sizeof g.pending_password);
            g.state = NET_STATE_IDLE;
        }
    } else if (g.state == NET_STATE_JOINED) {
        if (t - g.last_hb_sent_ms >= NET_HB_MS) {
            g.last_hb_sent_ms = t;
            send_pkt(g.direct_sock, &g.host_addr, MSG_HEARTBEAT, NULL, 0);
        }
        if (t - g.last_hb_ms > NET_PEER_TTL_MS * 2) {
            set_status("Lost connection to lobby host.", true);
            net_lobby_leave();
        }
    }
}

void net_lobby_shutdown(void) {
    if (!g.inited) return;
    if (g.state == NET_STATE_HOSTING || g.state == NET_STATE_JOINED) net_lobby_leave();
    if (g.bcast_sock != NET_INVALID_SOCK) net_close(g.bcast_sock);
    if (g.direct_sock != NET_INVALID_SOCK) net_close(g.direct_sock);
    g.bcast_sock = g.direct_sock = NET_INVALID_SOCK;
    crypto_wipe(g.room_key, sizeof g.room_key);
    crypto_wipe(g.host_password, sizeof g.host_password);
    g.inited = false;
#ifdef _WIN32
    WSACleanup();
#endif
}

int net_lobby_get_lobbies(NetLobbyInfo *out, int cap) {
    int n = g.discovered_count < cap ? g.discovered_count : cap;
    for (int i = 0; i < n; i++) out[i] = g.discovered[i];
    return n;
}

void net_lobby_refresh(void) {
    uint64_t t = now_ms();
    if (g.last_refresh_ms > 0 && t - g.last_refresh_ms < 1800) return;
    g.last_refresh_ms = t;
    g.discovered_count = 0;
    g.refresh_until_ms = t + 1800;
    set_status("Scanning local / virtual LAN for lobbies...", false);
}

bool net_lobby_is_refreshing(void) {
    return g.refresh_until_ms > 0 && now_ms() < g.refresh_until_ms;
}

bool net_lobby_create(const char *lobby_id, const char *name, const char *host_name, uint32_t host_tid,
                      uint8_t type, uint8_t max_players, bool is_private, const char *password,
                      bool free_for_all, uint8_t mission_req, uint8_t level_cap,
                      bool enforce_stars, uint8_t star_req, bool chat_enabled) {
    if (!g.inited && !net_lobby_init()) return false;
    uint64_t t = now_ms();
    if (g.last_create_ms > 0 && t - g.last_create_ms < 5000) {
        set_status("Please wait a moment before creating another lobby.", true);
        return false;
    }
    if (g.state != NET_STATE_IDLE) net_lobby_leave();
    g.last_create_ms = t;

    memset(&g.active, 0, sizeof g.active);
    memset(g.peers, 0, sizeof g.peers);
    g.ban_count = 0;
    g.host_joined_count = 0;
    random_bytes(g.host_report_secret, 32);
    snprintf(g.active.id, sizeof g.active.id, "%.6s", lobby_id ? lobby_id : "");
    sanitize_text(name ? name : "", g.active.name, sizeof g.active.name);
    sanitize_text(host_name && *host_name ? host_name : "Trainer", g.self_name, sizeof g.self_name);
    g.self_tid = host_tid;
    snprintf(g.active.host_display, sizeof g.active.host_display, "%s", g.self_name);
    g.active.host_tid = host_tid;
    g.active.type = type <= 2 ? type : 0;
    g.active.max_players = max_players < 2 ? 2 : (max_players > 5 ? 5 : max_players);
    g.active.is_private = is_private;
    g.active.free_for_all = (g.active.type == 2) ? true : free_for_all;
    g.active.mission_req = (g.active.type == 2 || g.active.free_for_all) ? 0 : mission_req;
    g.active.level_cap = level_cap <= 100 ? level_cap : 0;
    g.active.enforce_stars = enforce_stars;
    g.active.star_req = star_req <= 10 ? star_req : 0;
    g.active.chat_enabled = chat_enabled;
    g.active.locked_for_edit = false;
    g.edit_prompt = false;
    g.active.instance_id = g.instance_id;
    g.active.direct_port = g.direct_port;
    snprintf(g.host_password, sizeof g.host_password, "%s", (is_private && password) ? password : "");

    random_bytes(g.room_key, 32);
    g.state = NET_STATE_HOSTING;
    g.is_host = true;
    g.chat_count = 0;
    host_rebuild_players();
    host_broadcast_beacon();
    g.last_beacon_ms = now_ms();
    push_chat("", 0, "Lobby created. Broadcasting on LAN port 47900 (chat is E2EE).", false, true);
    set_status("Hosting lobby on LAN.", false);
    return true;
}

bool net_lobby_update(const char *name, uint8_t type, uint8_t max_players, bool is_private, const char *password,
                      bool free_for_all, uint8_t mission_req, uint8_t level_cap,
                      bool enforce_stars, uint8_t star_req, bool chat_enabled) {
    if (!net_lobby_is_host()) return false;
    if (name && *name) sanitize_text(name, g.active.name, sizeof g.active.name);
    g.active.type = type <= 2 ? type : 0;
    uint8_t min_max = g.player_count < 2 ? 2 : (uint8_t)g.player_count;
    if (max_players < min_max) max_players = min_max;
    g.active.max_players = max_players > 5 ? 5 : max_players;
    g.active.is_private = is_private;
    if (is_private && password && *password)
        snprintf(g.host_password, sizeof g.host_password, "%s", password);
    else if (!is_private)
        g.host_password[0] = 0;
    g.active.free_for_all = (g.active.type == 2) ? true : free_for_all;
    g.active.mission_req = (g.active.type == 2 || g.active.free_for_all) ? 0 : mission_req;
    g.active.level_cap = level_cap <= 100 ? level_cap : 0;
    g.active.enforce_stars = enforce_stars;
    g.active.star_req = star_req <= 10 ? star_req : 0;
    g.active.chat_enabled = chat_enabled;
    g.active.locked_for_edit = false;
    g.edit_prompt = false;
    host_send_state(false);
    host_broadcast_beacon();
    g.last_beacon_ms = now_ms();
    push_chat("", 0, "Host updated lobby settings.", false, true);
    set_status("Lobby settings updated.", false);
    return true;
}

void net_lobby_cancel_edit(void) {
    if (!net_lobby_is_host()) return;
    g.active.locked_for_edit = false;
    g.edit_prompt = false;
    host_broadcast_beacon();
}

bool net_lobby_take_edit_prompt(void) {
    bool v = g.edit_prompt;
    g.edit_prompt = false;
    return v;
}

bool net_lobby_has_joined(const char *lobby_id) {
    return lobby_id && *lobby_id && get_join_receipt(lobby_id, NULL);
}

bool net_lobby_report(const char *lobby_id, uint8_t reason_idx) {
    if (!lobby_id || !lobby_id[0] || reason_idx >= 5) return false;
    uint8_t rcpt[32];
    if (!get_join_receipt(lobby_id, rcpt)) {
        set_status("You can only report a lobby you have joined.", true);
        return false;
    }
    uint64_t t = now_ms();
    if (g.last_report_ms > 0 && t - g.last_report_ms < 10000) {
        set_status("Please wait before submitting another report.", true);
        return false;
    }
    g.last_report_ms = t;
    record_report(lobby_id, g.instance_id, reason_idx);
    uint8_t rp[48];
    memset(rp, 0, sizeof rp);
    memcpy(rp, lobby_id, 6);
    put_u64(rp + 7, g.instance_id);
    rp[15] = reason_idx;
    memcpy(rp + 16, rcpt, 32);
    struct sockaddr_in bcast = {0};
    bcast.sin_family = AF_INET; bcast.sin_port = htons(NET_LOBBY_PORT); bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_pkt(g.direct_sock, &bcast, MSG_REPORT, rp, sizeof rp);
    struct sockaddr_in mcast = {0};
    mcast.sin_family = AF_INET; mcast.sin_port = htons(NET_LOBBY_PORT); inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mcast.sin_addr);
    send_pkt(g.direct_sock, &mcast, MSG_REPORT, rp, sizeof rp);
    return true;
}

bool net_lobby_join(const NetLobbyInfo *target, const char *player_name, uint32_t player_tid, const char *password,
                    uint8_t mission_num, uint8_t max_pkmn_level, uint8_t star_rank,
                    bool save_valid, const uint8_t *party_check, uint8_t party_check_count) {
    if (!target || (!g.inited && !net_lobby_init())) return false;
    if (!save_valid) {
        set_status("Save / Pokémon integrity check failed.", true);
        return false;
    }
    uint64_t t = now_ms();
    if (g.last_join_ms > 0 && t - g.last_join_ms < 1500) {
        set_status("Please wait a moment before joining again.", true);
        return false;
    }
    g.last_join_ms = t;
    if (g.state != NET_STATE_IDLE) net_lobby_leave();

    g.active = *target;
    sanitize_text(player_name && *player_name ? player_name : "Trainer", g.self_name, sizeof g.self_name);
    g.self_tid = player_tid;
    snprintf(g.pending_lobby_id, sizeof g.pending_lobby_id, "%.6s", target->id);
    snprintf(g.pending_password, sizeof g.pending_password, "%s", password ? password : "");

    memset(&g.host_addr, 0, sizeof g.host_addr);
    g.host_addr.sin_family = AF_INET;
    g.host_addr.sin_addr.s_addr = target->addr_ip;
    g.host_addr.sin_port = htons(target->direct_port);

    random_bytes(g.guest_sk, 32);
    crypto_x25519_public_key(g.guest_pk, g.guest_sk);

    if (party_check_count > 6) party_check_count = 6;
    uint8_t req[72 + 6 * 18];
    memset(req, 0, sizeof req);
    memcpy(req, target->id, 6);
    memcpy(req + 7, g.self_name, strlen(g.self_name) < 15 ? strlen(g.self_name) : 15);
    memcpy(req + 23, g.guest_pk, 32);
    put_u64(req + 55, g.instance_id);
    put_u32(req + 63, player_tid);
    req[67] = mission_num;
    req[68] = max_pkmn_level;
    req[69] = star_rank;
    req[70] = save_valid ? 1 : 0;
    req[71] = party_check_count;
    if (party_check && party_check_count > 0) memcpy(req + 72, party_check, (size_t)party_check_count * 18);

    g.state = NET_STATE_CONNECTING;
    g.connect_start_ms = now_ms();
    send_pkt(g.direct_sock, &g.host_addr, MSG_JOIN_REQ, req, (uint16_t)(72 + (size_t)party_check_count * 18));
    set_status("Connecting to lobby...", false);
    return true;
}

void net_lobby_leave(void) {
    if (g.state == NET_STATE_HOSTING) {
        int next_host = -1;
        for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
            if (g.peers[i].active && g.peers[i].authed) { next_host = i; break; }
        }
        if (next_host >= 0) host_transfer_to_slot(next_host, true);
        for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) crypto_wipe(&g.peers[i], sizeof g.peers[i]);
    } else if (g.state == NET_STATE_JOINED) {
        uint8_t closing = 0;
        send_pkt(g.direct_sock, &g.host_addr, MSG_EXIT, &closing, 1);
    }
    crypto_wipe(g.room_key, sizeof g.room_key);
    crypto_wipe(g.host_password, sizeof g.host_password);
    crypto_wipe(g.pending_password, sizeof g.pending_password);
    crypto_wipe(g.guest_sk, sizeof g.guest_sk);
    g.state = NET_STATE_IDLE;
    g.is_host = false;
    g.player_count = 0;
    g.chat_count = 0;
}

int net_lobby_state(void) { return g.state; }
const NetLobbyInfo *net_lobby_active_info(void) {
    return (g.state == NET_STATE_HOSTING || g.state == NET_STATE_JOINED) ? &g.active : NULL;
}
bool net_lobby_is_host(void) { return g.state == NET_STATE_HOSTING && g.is_host; }

int net_lobby_get_players(NetLobbyPlayer *out, int cap) {
    int n = g.player_count < cap ? g.player_count : cap;
    for (int i = 0; i < n; i++) out[i] = g.players[i];
    return n;
}

static int peer_slot_for_player_idx(int player_idx) {
    int cur = 1; // slot 0 is host
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
        if (!g.peers[i].active || !g.peers[i].authed) continue;
        if (cur == player_idx) return i;
        cur++;
    }
    return -1;
}

bool net_lobby_make_host(int player_idx) {
    if (!net_lobby_is_host() || player_idx <= 0) return false;
    int slot = peer_slot_for_player_idx(player_idx);
    if (slot < 0) return false;
    return host_transfer_to_slot(slot, false);
}

bool net_lobby_kick(int player_idx) {
    if (!net_lobby_is_host() || player_idx <= 0) return false;
    int slot = peer_slot_for_player_idx(player_idx);
    if (slot < 0) return false;
    uint8_t r = 0;
    send_pkt(g.direct_sock, &g.peers[slot].addr, MSG_KICK, &r, 1);
    char msg[64];
    snprintf(msg, sizeof msg, "Kicked %s.", g.peers[slot].name);
    crypto_wipe(&g.peers[slot], sizeof g.peers[slot]);
    push_chat("", 0, msg, false, true);
    host_send_state(true);
    set_status(msg, false);
    return true;
}

bool net_lobby_ban(int player_idx) {
    if (!net_lobby_is_host() || player_idx <= 0) return false;
    int slot = peer_slot_for_player_idx(player_idx);
    if (slot < 0) return false;
    if (g.ban_count < NET_MAX_BANS) g.ban_ips[g.ban_count++] = g.peers[slot].addr.sin_addr.s_addr;
    uint8_t r = 1;
    send_pkt(g.direct_sock, &g.peers[slot].addr, MSG_BAN, &r, 1);
    char msg[64];
    snprintf(msg, sizeof msg, "Banned %s.", g.peers[slot].name);
    crypto_wipe(&g.peers[slot], sizeof g.peers[slot]);
    push_chat("", 0, msg, false, true);
    host_send_state(true);
    set_status(msg, false);
    return true;
}

bool net_lobby_send_chat(const char *text) {
    if (!text || (g.state != NET_STATE_HOSTING && g.state != NET_STATE_JOINED)) return false;
    if (!g.active.chat_enabled) { set_status("Chat is disabled by the host.", true); return false; }
    char clean[NET_LOBBY_CHAT_LEN + 1];
    sanitize_text(text, clean, sizeof clean);
    if (!clean[0]) return false;
    const char *err = chat_validate(clean);
    if (err) { set_status(err, true); return false; }
    uint64_t t = now_ms();
    if (g.chat_send_hist[0] > 0 && t - g.chat_send_hist[0] < 1000) {
        set_status("Slow down (max 2 messages/sec).", true);
        return false;
    }
    g.chat_send_hist[0] = g.chat_send_hist[1];
    g.chat_send_hist[1] = t;
    g.last_chat_send_ms = t;

    if (g.state == NET_STATE_HOSTING) {
        push_chat(g.self_name, g.self_tid, clean, true, false);
        host_relay_chat(g.self_name, g.self_tid, clean, -1);
        return true;
    }

    uint8_t plain[20 + NET_LOBBY_CHAT_LEN + 1];
    memset(plain, 0, sizeof plain);
    snprintf((char *)plain, 16, "%s", g.self_name);
    put_u32(plain + 16, g.self_tid);
    size_t tlen = strlen(clean);
    memcpy(plain + 20, clean, tlen);
    size_t plen = 20 + tlen;

    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_CHAT;
    uint8_t pkt[24 + 16 + sizeof plain];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, plain, plen);
    send_pkt(g.direct_sock, &g.host_addr, MSG_CHAT, pkt, (uint16_t)(40 + plen));
    push_chat(g.self_name, g.self_tid, clean, true, false);
    return true;
}

int net_lobby_get_chat(NetChatMsg *out, int cap) {
    int n = g.chat_count < cap ? g.chat_count : cap;
    for (int i = 0; i < n; i++) out[i] = g.chat[i];
    return n;
}

const char *net_lobby_status(bool *is_error) {
    if (is_error) *is_error = g.status_err;
    return g.status_msg;
}

void net_lobby_clear_status(void) {
    g.status_msg[0] = 0;
    g.status_err = false;
}

bool net_lobby_take_banned_alert(void) {
    bool v = g.banned_alert;
    g.banned_alert = false;
    return v;
}
