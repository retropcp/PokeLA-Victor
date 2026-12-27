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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_lobby.h"
#include "net_voice.h"
#include "../third_party/monocypher/monocypher.h"

#define NET_MAGIC          0x4C564C50u /* "PLVL" LE */
#define NET_SAVE_MAGIC     0x53564C50u /* "PLVS" LE (TCP frame header) */
#define NET_PKMS_MAGIC     0x50564C50u /* "PLVP" LE (compact PA8 snapshot) */
#define NET_PA8_PARTY_SZ   0x178u
#define NET_PA8_BOX_SZ     0x168u
#define NET_MAX_SNAP_BYTES (8u + 6u * NET_PA8_PARTY_SZ + 960u * NET_PA8_BOX_SZ)
#define NET_PLA_SAVE_SIZE  1289478u    /* exact byte size of PLA save_0/main */
#define NET_PROTO_VER      1
#define NET_MAX_PKT     4096
#define NET_MAX_SAVE_RX 8
#define NET_BEACON_MS   1500
#define NET_HB_MS        1200
#define NET_PEER_TTL_MS  4500
#define NET_HOST_DEAD_MS 4500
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
    MSG_SYNC      = 16,
    MSG_REVERIFY_OK = 17,
    MSG_DM_KEY_REQ  = 18,
    MSG_DM_KEY      = 19,
    MSG_DM          = 20,
    MSG_DM_REG      = 21,
    MSG_HOST_CLAIM  = 22,
    MSG_REJOIN      = 23,
    MSG_VOICE       = 24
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
    bool auth_pending;
    bool save_verified;
    bool mic_muted;
    uint64_t uid;
    uint32_t tid;
    char name[16];
    uint8_t client_pk[32];
    uint8_t host_sk[32];
    uint8_t host_pk[32];
    uint8_t dm_pk[32];
    bool has_dm_pk;
    uint8_t auth_nonce[32];
    uint8_t session_key[32];
    uint64_t last_seen_ms;
    uint64_t last_chat_ms;
} HostPeer;

typedef struct {
    net_sock_t sock;
    bool active;
    uint8_t hdr[40];      // "PLVS"(4) + size u32(4) + auth_nonce(32)
    size_t hdr_got;
    uint32_t total;
    uint32_t got;
    uint8_t *buf;
    uint32_t peer_ip;
    uint64_t start_ms;
} PendingSaveRx;

typedef struct {
    bool active;
    uint64_t peer_uid;
    char peer_name[16];
    bool has_pk;
    uint8_t peer_pk[32];
    int unread;
    NetChatMsg msgs[NET_LOBBY_MAX_CHAT];
    int msg_count;
    bool has_pending_tx;
    char pending_tx[NET_LOBBY_CHAT_LEN + 1];
    bool has_pending_rx;
    uint8_t pending_rx[NET_MAX_PKT];
    uint16_t pending_rx_len;
    uint64_t last_rx_ms;
} DmConv;

static struct {
    bool inited;
    net_sock_t bcast_sock;
    net_sock_t direct_sock;
    net_sock_t save_tcp_sock;
    uint16_t direct_port;
    uint16_t save_tcp_port;
    uint64_t instance_id;
    NetSaveVerifierFn verify_fn;
    char self_save_path[1024];
    PendingSaveRx save_rx[NET_MAX_SAVE_RX];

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
    uint8_t guest_auth_nonce[32];
    uint16_t host_save_tcp_port;
    volatile int reverify_state;          // 0=idle, 1=waiting, 2=host OK, -1=failed
    volatile int reverify_upload_failed;
    uint64_t reverify_start_ms;
    uint8_t reverify_hash[32];
    uint32_t save_tmp_seq;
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
    uint64_t host_joined_uids[128];
    int host_joined_count;
    struct { char id[7]; uint8_t receipt[32]; } joined_history[32];
    int joined_history_count;

    // P2P deduplicated reports (lobby_id, reporter_uid) -> reason (capped at 5 per lobby)
    struct { char id[7]; uint64_t uid; uint8_t reason; } reports[256];
    int report_entry_count;
    // Per-instance record of lobbies we already reported (enforced even after lobby hits 5+ reports)
    char self_reported[64][7];
    int self_reported_count;

    // Snapshot of players (both host & guest)
    NetLobbyPlayer players[NET_LOBBY_MAX_PLAYERS];
    int player_count;

    // Decrypted chat history
    NetChatMsg chat[NET_LOBBY_MAX_CHAT];
    int chat_count;
    uint32_t chat_seq;

    // Per-lobby X25519 DM identity, open DM tabs, and local player block list
    uint8_t self_dm_sk[32];
    uint8_t self_dm_pk[32];
    DmConv dms[NET_LOBBY_MAX_DM_TABS];
    uint64_t blocked_uids[NET_LOBBY_MAX_PLAYERS];
    int blocked_count;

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

static void sanitize_alnum(const char *in, char *out, size_t max_chars) {
    size_t i = 0, j = 0;
    while (in[i] && j < max_chars) {
        unsigned char c = (unsigned char)in[i++];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            out[j++] = (char)c;
    }
    out[j] = 0;
}

static int utf8_count_chars(const char *s) {
    int count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0) != 0x80) count++;
        p++;
    }
    return count;
}

static void utf8_truncate_chars(char *s, int max_chars) {
    if (!s || max_chars <= 0) { if (s) s[0] = 0; return; }
    int count = 0;
    unsigned char *p = (unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0) != 0x80) {
            if (count == max_chars) { *p = 0; return; }
            count++;
        }
        p++;
    }
}

static void push_chat(const char *sender, uint32_t sender_tid, const char *text, bool is_self, bool is_system) {
    if (g.chat_count == NET_LOBBY_MAX_CHAT) {
        memmove(&g.chat[0], &g.chat[1], sizeof(NetChatMsg) * (NET_LOBBY_MAX_CHAT - 1));
        g.chat_count--;
    }
    NetChatMsg *m = &g.chat[g.chat_count++];
    sanitize_text(sender ? sender : "", m->sender, sizeof m->sender);
    m->sender_tid = sender_tid;
    sanitize_text(text ? text : "", m->text, sizeof m->text);
    if (!is_system) utf8_truncate_chars(m->text, NET_LOBBY_CHAT_MAX_CHARS);
    m->is_self = is_self;
    m->is_system = is_system;
    g.chat_seq++;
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

static uint8_t max_players_cap(uint8_t type) {
    return (type == 2) ? (uint8_t)NET_LOBBY_MAX_PLAYERS : 5u;
}

static bool is_sender_blocked(const char *sender, uint32_t tid) {
    if (!sender || !sender[0]) return false;
    for (int i = 0; i < g.player_count; i++) {
        if (!g.players[i].is_self && g.players[i].tid == tid && strcmp(g.players[i].name, sender) == 0)
            return net_lobby_is_blocked(g.players[i].uid);
    }
    return false;
}

static int find_peer_by_uid(uint64_t uid) {
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
        if (g.peers[i].active && g.peers[i].authed && g.peers[i].uid == uid) return i;
    return -1;
}

static void derive_dm_key(uint8_t out[32], const uint8_t my_sk[32], const uint8_t other_pk[32],
                          uint64_t uid_a, uint64_t uid_b) {
    uint8_t shared[32];
    crypto_x25519(shared, my_sk, other_pk);
    uint64_t lo = uid_a < uid_b ? uid_a : uid_b;
    uint64_t hi = uid_a < uid_b ? uid_b : uid_a;
    uint8_t ids[16];
    put_u64(ids, lo);
    put_u64(ids + 8, hi);
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 32);
    crypto_blake2b_update(&ctx, shared, 32);
    crypto_blake2b_update(&ctx, ids, sizeof ids);
    crypto_blake2b_final(&ctx, out);
    crypto_wipe(shared, sizeof shared);
}

static DmConv *dm_find(uint64_t uid) {
    for (int i = 0; i < NET_LOBBY_MAX_DM_TABS; i++)
        if (g.dms[i].active && g.dms[i].peer_uid == uid) return &g.dms[i];
    return NULL;
}

static void dm_lookup_name(uint64_t uid, char out[16]) {
    for (int i = 0; i < g.player_count; i++) {
        if (g.players[i].uid == uid) { sanitize_text(g.players[i].name, out, 16); return; }
    }
    snprintf(out, 16, "Trainer");
}

static DmConv *dm_find_or_create(uint64_t uid, const char *name) {
    DmConv *d = dm_find(uid);
    if (d) {
        if (name && name[0]) sanitize_text(name, d->peer_name, sizeof d->peer_name);
        return d;
    }
    int slot = -1;
    for (int i = 0; i < NET_LOBBY_MAX_DM_TABS; i++)
        if (!g.dms[i].active) { slot = i; break; }
    if (slot < 0) slot = 0;
    d = &g.dms[slot];
    crypto_wipe(d, sizeof *d);
    d->active = true;
    d->peer_uid = uid;
    if (name && name[0]) sanitize_text(name, d->peer_name, sizeof d->peer_name);
    else dm_lookup_name(uid, d->peer_name);
    if (!d->peer_name[0]) snprintf(d->peer_name, sizeof d->peer_name, "Trainer");
    return d;
}

static void dm_push_msg(DmConv *d, const char *sender, uint32_t tid, const char *text, bool is_self) {
    if (!d) return;
    if (d->msg_count == NET_LOBBY_MAX_CHAT) {
        memmove(&d->msgs[0], &d->msgs[1], sizeof(NetChatMsg) * (NET_LOBBY_MAX_CHAT - 1));
        d->msg_count--;
    }
    NetChatMsg *m = &d->msgs[d->msg_count++];
    sanitize_text(sender ? sender : "", m->sender, sizeof m->sender);
    m->sender_tid = tid;
    sanitize_text(text ? text : "", m->text, sizeof m->text);
    utf8_truncate_chars(m->text, NET_LOBBY_CHAT_MAX_CHARS);
    m->is_self = is_self;
    m->is_system = false;
    if (!is_self) d->unread++;
}

static void dm_send_encrypted(DmConv *d, const char *clean) {
    if (!d || !d->has_pk || !clean || !clean[0]) return;
    uint8_t dm_key[32];
    derive_dm_key(dm_key, g.self_dm_sk, d->peer_pk, g.instance_id, d->peer_uid);
    uint8_t plain[20 + NET_LOBBY_CHAT_LEN + 1];
    memset(plain, 0, sizeof plain);
    snprintf((char *)plain, 16, "%s", g.self_name);
    put_u32(plain + 16, g.self_tid);
    size_t tlen = strlen(clean);
    if (tlen > NET_LOBBY_CHAT_LEN) tlen = NET_LOBBY_CHAT_LEN;
    memcpy(plain + 20, clean, tlen);
    size_t plen = 20 + tlen;

    uint8_t ad[23];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_DM;
    put_u64(ad + 7, g.instance_id);
    put_u64(ad + 15, d->peer_uid);

    uint8_t pkt[16 + 24 + 16 + sizeof plain];
    put_u64(pkt, g.instance_id);
    put_u64(pkt + 8, d->peer_uid);
    random_bytes(pkt + 16, 24);
    crypto_aead_lock(pkt + 56, pkt + 40, dm_key, pkt + 16, ad, sizeof ad, plain, plen);
    crypto_wipe(dm_key, sizeof dm_key);

    if (g.state == NET_STATE_HOSTING) {
        int slot = find_peer_by_uid(d->peer_uid);
        if (slot >= 0) send_pkt(g.direct_sock, &g.peers[slot].addr, MSG_DM, pkt, (uint16_t)(56 + plen));
    } else if (g.state == NET_STATE_JOINED) {
        send_pkt(g.direct_sock, &g.host_addr, MSG_DM, pkt, (uint16_t)(56 + plen));
    }
    dm_push_msg(d, g.self_name, g.self_tid, clean, true);
}

static void guest_req_dm_key(uint64_t target_uid) {
    if (g.state != NET_STATE_JOINED) return;
    uint8_t plain[8];
    put_u64(plain, target_uid);
    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_DM_KEY_REQ;
    uint8_t pkt[24 + 16 + 8];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, plain, sizeof plain);
    send_pkt(g.direct_sock, &g.host_addr, MSG_DM_KEY_REQ, pkt, sizeof pkt);
}

static void guest_send_dm_reg(void) {
    if (g.state != NET_STATE_JOINED) return;
    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_DM_REG;
    uint8_t pkt[24 + 16 + 32];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, g.self_dm_pk, 32);
    send_pkt(g.direct_sock, &g.host_addr, MSG_DM_REG, pkt, sizeof pkt);
}

static void host_broadcast_claim(void) {
    if (g.state != NET_STATE_HOSTING) return;
    uint8_t plain[6 + 8 + 2 + 4 + 16];
    memset(plain, 0, sizeof plain);
    memcpy(plain, g.active.id, 6);
    put_u64(plain + 6, g.instance_id);
    put_u16(plain + 14, g.direct_port);
    put_u32(plain + 16, g.self_tid);
    snprintf((char *)(plain + 20), 16, "%s", g.self_name);
    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_HOST_CLAIM;
    uint8_t pkt[24 + 16 + sizeof plain];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, plain, sizeof plain);
    struct sockaddr_in bcast = {0};
    bcast.sin_family = AF_INET; bcast.sin_port = htons(NET_LOBBY_PORT); bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    struct sockaddr_in mcast = {0};
    mcast.sin_family = AF_INET; mcast.sin_port = htons(NET_LOBBY_PORT); inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mcast.sin_addr);
    for (int r = 0; r < 2; r++) {
        send_pkt(g.direct_sock, &bcast, MSG_HOST_CLAIM, pkt, sizeof pkt);
        send_pkt(g.direct_sock, &mcast, MSG_HOST_CLAIM, pkt, sizeof pkt);
    }
}

static void guest_send_rejoin(void) {
    if (g.state != NET_STATE_JOINED) return;
    uint8_t plain[8 + 4 + 16 + 32];
    memset(plain, 0, sizeof plain);
    put_u64(plain, g.instance_id);
    put_u32(plain + 8, g.self_tid);
    snprintf((char *)(plain + 12), 16, "%s", g.self_name);
    memcpy(plain + 28, g.self_dm_pk, 32);
    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_REJOIN;
    uint8_t pkt[24 + 16 + sizeof plain];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, g.room_key, pkt, ad, sizeof ad, plain, sizeof plain);
    send_pkt(g.direct_sock, &g.host_addr, MSG_REJOIN, pkt, sizeof pkt);
}

static const char *chat_validate(const char *s);

static void dm_unlock_and_store(DmConv *d, const uint8_t *p, uint16_t len) {
    if (!d || !d->has_pk || len <= 56 + 20) return;
    uint64_t src_uid = get_u64(p);
    uint64_t dst_uid = get_u64(p + 8);
    if (dst_uid != g.instance_id || src_uid != d->peer_uid) return;
    uint64_t t = now_ms();
    if (d->last_rx_ms > 0 && t - d->last_rx_ms < NET_CHAT_RATE_MS) return;
    d->last_rx_ms = t;

    uint8_t dm_key[32];
    derive_dm_key(dm_key, g.self_dm_sk, d->peer_pk, src_uid, dst_uid);
    uint8_t ad[23];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_DM;
    put_u64(ad + 7, src_uid);
    put_u64(ad + 15, dst_uid);
    uint8_t plain[NET_MAX_PKT];
    size_t ct_len = len - 56;
    if (ct_len >= sizeof plain) { crypto_wipe(dm_key, sizeof dm_key); return; }
    int bad = crypto_aead_unlock(plain, p + 40, dm_key, p + 16, ad, sizeof ad, p + 56, ct_len);
    crypto_wipe(dm_key, sizeof dm_key);
    if (bad != 0) return;
    plain[ct_len] = 0;
    char raw_sender[16], sender[16], text[NET_LOBBY_CHAT_LEN + 1];
    memcpy(raw_sender, plain, 15); raw_sender[15] = 0;
    sanitize_text(raw_sender, sender, sizeof sender);
    if (sender[0]) sanitize_text(sender, d->peer_name, sizeof d->peer_name);
    uint32_t stid = get_u32(plain + 16);
    sanitize_text((const char *)(plain + 20), text, sizeof text);
    utf8_truncate_chars(text, NET_LOBBY_CHAT_MAX_CHARS);
    if (!text[0] || chat_validate(text) != NULL) return;
    dm_push_msg(d, d->peer_name, stid, text, false);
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
    g.players[g.player_count].mic_muted = false;
    g.player_count++;
    for (int i = 0; i < NET_LOBBY_MAX_PLAYERS && g.player_count < g.active.max_players; i++) {
        if (!g.peers[i].active || !g.peers[i].authed) continue;
        g.players[g.player_count].uid = g.peers[i].uid;
        g.players[g.player_count].tid = g.peers[i].tid;
        snprintf(g.players[g.player_count].name, 16, "%s", g.peers[i].name);
        g.players[g.player_count].is_host = false;
        g.players[g.player_count].is_self = false;
        g.players[g.player_count].mic_muted = g.peers[i].mic_muted;
        g.player_count++;
    }
    g.active.current = (uint8_t)g.player_count;
}

static bool host_is_banned(uint32_t ip) {
    for (int i = 0; i < g.ban_count; i++)
        if (g.ban_ips[i] == ip) return true;
    return false;
}

static void apply_reports_to_lobby(NetLobbyInfo *info);

static void host_broadcast_beacon(void) {
    apply_reports_to_lobby(&g.active);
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
    p[64] = g.active.report_count > 5 ? 5 : (uint8_t)g.active.report_count;
    for (int i = 0; i < 5; i++) p[65 + i] = g.active.report_reasons[i];
    p[70] = (g.active.type != 2 && g.active.mic_enabled) ? 1 : 0;

    struct sockaddr_in bcast = {0};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(NET_LOBBY_PORT);
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_pkt(g.direct_sock, &bcast, MSG_BEACON, p, 71);

    struct sockaddr_in mcast = {0};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(NET_LOBBY_PORT);
    inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mcast.sin_addr);
    send_pkt(g.direct_sock, &mcast, MSG_BEACON, p, 71);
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
    out[11] = (g.active.type != 2 && g.active.mic_enabled) ? 1 : 0;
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
    g.active.mic_enabled = (g.active.type != 2) && (in[11] != 0);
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
        plain[off + 16] = (uint8_t)((g.players[i].is_host ? 1 : 0) | (g.players[i].mic_muted ? 2 : 0));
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
    if (utf8_count_chars(s) > NET_LOBBY_CHAT_MAX_CHARS) return "Max 100 characters per message.";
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
    char raw_id[7], raw_name[16], raw_host[16];
    memcpy(raw_id, p + 10, 6); raw_id[6] = 0;
    memcpy(raw_name, p + 17, 15); raw_name[15] = 0;
    memcpy(raw_host, p + 37, 15); raw_host[15] = 0;
    sanitize_alnum(raw_id, info.id, 6);
    if (strlen(info.id) != 6) return;
    sanitize_text(raw_name, info.name, sizeof info.name);
    sanitize_text(raw_host, info.host_display, sizeof info.host_display);
    info.type = p[33] <= 2 ? p[33] : 0;
    info.current = p[34];
    uint8_t mcap = max_players_cap(info.type);
    info.max_players = p[35] < 2 ? 2 : (p[35] > mcap ? mcap : p[35]);
    info.is_private = p[36] != 0;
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
    info.mic_enabled = (info.type != 2 && len >= 71) ? (p[70] != 0) : false;
    apply_reports_to_lobby(&info);
    if (len >= 70) {
        uint16_t b_cnt = p[64] > 5 ? 5 : p[64];
        if (b_cnt > info.report_count) info.report_count = b_cnt;
        for (int i = 0; i < 5; i++) {
            if (p[65 + i] > info.report_reasons[i])
                info.report_reasons[i] = p[65 + i] > 5 ? 5 : p[65 + i];
        }
    }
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

static void free_save_rx(PendingSaveRx *rx) {
    if (rx->sock != NET_INVALID_SOCK) net_close(rx->sock);
    rx->sock = NET_INVALID_SOCK;
    if (rx->buf) free(rx->buf);
    rx->buf = NULL;
    rx->active = false;
    rx->hdr_got = 0;
    rx->total = rx->got = 0;
}

typedef struct {
    struct sockaddr_in host_addr;
    uint16_t tcp_port;
    uint8_t nonce[32];
    char save_path[1024];
    uint8_t *pre_buf;
    uint32_t pre_sz;
    bool is_reverify;
} SaveUploadJob;

static bool tcp_send_all(net_sock_t s, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = (int)send(s, (const char *)(buf + sent), (int)(len - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static uint32_t snap_xs_adv(uint32_t s) { s ^= s << 2; s ^= s >> 15; s ^= s << 13; return s; }
typedef struct { uint32_t s; int c; } SnapXs;
static void snap_xs_init(SnapXs *x, uint32_t key) {
    x->s = key; x->c = 0;
    for (uint32_t k = key; k; k &= k - 1) x->s = snap_xs_adv(x->s);
}
static uint8_t snap_xs_next(SnapXs *x) {
    uint8_t r = (uint8_t)(x->s >> (x->c * 8));
    if (x->c == 3) { x->s = snap_xs_adv(x->s); x->c = 0; } else x->c++;
    return r;
}
static uint32_t snap_xs_next32(SnapXs *x) {
    uint32_t v = snap_xs_next(x);
    v |= (uint32_t)snap_xs_next(x) << 8;
    v |= (uint32_t)snap_xs_next(x) << 16;
    return v | ((uint32_t)snap_xs_next(x) << 24);
}

static bool slot_is_occupied(const uint8_t *slot) {
    // When EC==0, LCG step 1 is 0x6073 (>>16 == 0) and block shuffle sv==0, so Species u16 sits at 0x08 raw!
    // Checking Species!=0 too catches hacked Pokémon with EC==0 (like save_01 slot 5!) while skipping empty boxes.
    return get_u32(slot) != 0 || get_u16(slot + 0x08) != 0;
}

// Extract ONLY non-empty PA8 slots (KParty + occupied KBox) into a compact PLVP snapshot.
// Typical size: ~1.9 KB (early game) to ~348 KB (completely full 960 pastures) — never sends the full save file!
static uint8_t *build_pkms_snapshot(const char *save_path, uint32_t *out_len) {
    *out_len = 0;
    FILE *f = fopen(save_path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != (long)NET_PLA_SAVE_SIZE) { fclose(f); return NULL; }
    uint8_t *p = (uint8_t *)malloc((size_t)sz);
    if (!p || fread(p, 1, (size_t)sz, f) != (size_t)sz) { if (p) free(p); fclose(f); return NULL; }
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
    size_t n = (size_t)sz - 32;
    for (size_t i = 0; i < n; i++) p[i] ^= pad[i % 0x7F];

    uint8_t *party_buf = NULL; uint8_t party_cnt = 0;
    uint8_t *box_buf = NULL; uint16_t box_cnt = 0;
    for (size_t o = 0; o + 5 <= n;) {
        uint32_t key = get_u32(p + o); o += 4;
        SnapXs x; snap_xs_init(&x, key);
        uint8_t t = p[o++] ^ snap_xs_next(&x);
        if (t == 1 || t == 2) continue;
        uint64_t bsz = 0;
        if (t == 4) { if (o + 4 > n) break; bsz = get_u32(p + o) ^ snap_xs_next32(&x); o += 4; }
        else if (t == 5) {
            if (o + 5 > n) break;
            uint32_t cnt = get_u32(p + o) ^ snap_xs_next32(&x);
            uint8_t sub = p[o + 4] ^ snap_xs_next(&x); o += 5;
            if (sub >= 18 || !width[sub]) break;
            bsz = (uint64_t)cnt * (uint64_t)width[sub];
        } else if (t < 18 && width[t]) bsz = (uint64_t)width[t];
        else break;
        if (o + bsz > n) break;

        if (key == 0x2985FE5Du && bsz > 6u * NET_PA8_PARTY_SZ) {
            uint8_t *d = (uint8_t *)malloc((size_t)bsz);
            if (d) {
                for (size_t i = 0; i < (size_t)bsz; i++) d[i] = p[o + i] ^ snap_xs_next(&x);
                // Scan ALL 6 party slots (never trust PartyCount byte alone — catches hidden hacked slot #6!)
                party_buf = (uint8_t *)malloc(6u * NET_PA8_PARTY_SZ);
                if (party_buf) {
                    for (uint8_t si = 0; si < 6u; si++) {
                        const uint8_t *slot = d + si * NET_PA8_PARTY_SZ;
                        if (slot_is_occupied(slot)) memcpy(party_buf + (party_cnt++) * NET_PA8_PARTY_SZ, slot, NET_PA8_PARTY_SZ);
                    }
                }
                free(d);
            }
        } else if (key == 0x47E1CEABu && bsz >= 960u * NET_PA8_BOX_SZ) {
            uint8_t *d = (uint8_t *)malloc((size_t)bsz);
            if (d) {
                for (size_t i = 0; i < (size_t)bsz; i++) d[i] = p[o + i] ^ snap_xs_next(&x);
                box_buf = (uint8_t *)malloc(960u * NET_PA8_BOX_SZ);
                if (box_buf) {
                    for (uint16_t si = 0; si < 960u; si++) {
                        const uint8_t *slot = d + si * NET_PA8_BOX_SZ;
                        if (slot_is_occupied(slot)) memcpy(box_buf + (box_cnt++) * NET_PA8_BOX_SZ, slot, NET_PA8_BOX_SZ);
                    }
                }
                free(d);
            }
        }
        o += (size_t)bsz;
    }
    free(p);

    uint32_t total = 8u + (uint32_t)party_cnt * NET_PA8_PARTY_SZ + (uint32_t)box_cnt * NET_PA8_BOX_SZ;
    uint8_t *snap = (uint8_t *)malloc(total);
    if (snap) {
        put_u32(snap, NET_PKMS_MAGIC);
        snap[4] = 1;
        snap[5] = party_cnt;
        put_u16(snap + 6, box_cnt);
        size_t pos = 8;
        if (party_cnt > 0 && party_buf) { memcpy(snap + pos, party_buf, party_cnt * NET_PA8_PARTY_SZ); pos += party_cnt * NET_PA8_PARTY_SZ; }
        if (box_cnt > 0 && box_buf) { memcpy(snap + pos, box_buf, box_cnt * NET_PA8_BOX_SZ); }
        *out_len = total;
    }
    if (party_buf) free(party_buf);
    if (box_buf) free(box_buf);
    return snap;
}

static void *save_upload_thread(void *arg) {
    SaveUploadJob *job = (SaveUploadJob *)arg;
    uint32_t sz = job->pre_sz;
    uint8_t *data = job->pre_buf ? job->pre_buf : build_pkms_snapshot(job->save_path, &sz);
    bool ok = false;
    if (data && sz >= 8 && sz <= NET_MAX_SNAP_BYTES) {
        net_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s != NET_INVALID_SOCK) {
            struct sockaddr_in dst = job->host_addr;
            dst.sin_port = htons(job->tcp_port);
            if (connect(s, (struct sockaddr *)&dst, sizeof dst) == 0) {
                uint8_t hdr[40];
                put_u32(hdr, NET_SAVE_MAGIC);
                put_u32(hdr + 4, sz);
                memcpy(hdr + 8, job->nonce, 32);
                if (tcp_send_all(s, hdr, sizeof hdr) && tcp_send_all(s, data, sz))
                    ok = true;
            }
            net_close(s);
        }
    }
    if (!ok && job->is_reverify) g.reverify_upload_failed = 1;
    if (data) free(data);
    free(job);
    return NULL;
}

static void host_broadcast_system(const char *msg, int exclude_slot) {
    push_chat("", 0, msg, false, true);
    host_relay_chat("", 0, msg, exclude_slot);
}

static void host_complete_join(int slot) {
    HostPeer *hp = &g.peers[slot];
    if (!hp->active || hp->authed || !hp->auth_pending) return;
    if (g.verify_fn && !hp->save_verified) return;
    hp->authed = true;
    hp->auth_pending = false;
    host_add_joined_uid(hp->uid);
    uint8_t rcpt[32];
    compute_join_receipt(rcpt, g.host_report_secret, g.active.id, hp->uid);
    host_rebuild_players();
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
        plain[off + 16] = (uint8_t)((g.players[i].is_host ? 1 : 0) | (g.players[i].mic_muted ? 2 : 0));
        off += 17;
    }
    uint8_t ad[7];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_JOIN_OK;
    uint8_t pkt[24 + 16 + sizeof plain];
    random_bytes(pkt, 24);
    crypto_aead_lock(pkt + 40, pkt + 24, hp->session_key, pkt, ad, sizeof ad, plain, off);
    send_pkt(g.direct_sock, &hp->addr, MSG_JOIN_OK, pkt, (uint16_t)(40 + off));
    crypto_wipe(plain, sizeof plain);
    char jmsg[64];
    snprintf(jmsg, sizeof jmsg, "%s joined the lobby.", hp->name);
    host_broadcast_system(jmsg, slot);
    host_send_state(false);
}

static void tick_save_tcp(void) {
    if (g.state != NET_STATE_HOSTING || g.save_tcp_sock == NET_INVALID_SOCK) return;
    uint64_t t = now_ms();
    // Accept new non-blocking TCP uploads
    for (;;) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        net_sock_t cs = accept(g.save_tcp_sock, (struct sockaddr *)&ca, &cl);
        if (cs == NET_INVALID_SOCK) break;
        // Only accept TCP snapshot uploads from IPs with an active peer (joining OR Play re-verify)
        bool ip_allowed = false;
        for (int p = 0; p < NET_LOBBY_MAX_PLAYERS; p++) {
            if (g.peers[p].active && g.peers[p].addr.sin_addr.s_addr == ca.sin_addr.s_addr) {
                ip_allowed = true; break;
            }
        }
        if (!ip_allowed) { net_close(cs); continue; }
        int free_i = -1;
        for (int i = 0; i < NET_MAX_SAVE_RX; i++)
            if (!g.save_rx[i].active) { free_i = i; break; }
        if (free_i < 0) { net_close(cs); continue; }
        set_nonblock(cs);
        PendingSaveRx *rx = &g.save_rx[free_i];
        memset(rx, 0, sizeof *rx);
        rx->sock = cs;
        rx->active = true;
        rx->peer_ip = ca.sin_addr.s_addr;
        rx->start_ms = t;
    }
    // Drain active TCP uploads
    for (int i = 0; i < NET_MAX_SAVE_RX; i++) {
        PendingSaveRx *rx = &g.save_rx[i];
        if (!rx->active) continue;
        if (t - rx->start_ms > NET_PEER_TTL_MS) { free_save_rx(rx); continue; }
        if (rx->hdr_got < sizeof rx->hdr) {
            int n = (int)recv(rx->sock, (char *)(rx->hdr + rx->hdr_got), (int)(sizeof rx->hdr - rx->hdr_got), 0);
            if (n > 0) rx->hdr_got += (size_t)n;
            else if (n == 0) { free_save_rx(rx); continue; }
            if (rx->hdr_got == sizeof rx->hdr) {
                uint32_t magic = get_u32(rx->hdr);
                uint32_t sz = get_u32(rx->hdr + 4);
                // Enforce compact PLVP snapshot bounds before allocating memory
                if (magic != NET_SAVE_MAGIC || sz < 8u || sz > NET_MAX_SNAP_BYTES) { free_save_rx(rx); continue; }
                rx->total = sz;
                rx->buf = (uint8_t *)malloc(sz);
                if (!rx->buf) { free_save_rx(rx); continue; }
            }
        }
        if (rx->buf && rx->got < rx->total) {
            for (int iter = 0; iter < 8 && rx->got < rx->total; iter++) {
                uint32_t rem = rx->total - rx->got;
                if (rem > 65536u) rem = 65536u;
                int n = (int)recv(rx->sock, (char *)(rx->buf + rx->got), (int)rem, 0);
                if (n > 0) rx->got += (uint32_t)n;
                else if (n == 0) { free_save_rx(rx); break; }
                else break;
            }
        }
        if (!rx->active || !rx->buf || rx->got < rx->total) continue;
        // Match upload to exact peer by BOTH source IP and auth_nonce (initial JOIN or Play-button re-verify)
        int match = -1;
        for (int p = 0; p < NET_LOBBY_MAX_PLAYERS; p++) {
            if (g.peers[p].active &&
                g.peers[p].addr.sin_addr.s_addr == rx->peer_ip &&
                crypto_verify32(g.peers[p].auth_nonce, rx->hdr + 8) == 0) {
                match = p; break;
            }
        }
        if (match >= 0) {
            bool was_authed = g.peers[match].authed;
            // Strict PLVP binary snapshot schema check in memory before touching disk (zero malware surface!)
            bool hdr_ok = rx->total >= 8u && get_u32(rx->buf) == NET_PKMS_MAGIC && rx->buf[4] == 1;
            uint8_t p_cnt = hdr_ok ? rx->buf[5] : 0;
            uint16_t b_cnt = hdr_ok ? get_u16(rx->buf + 6) : 0;
            uint32_t expected = 8u + (uint32_t)p_cnt * NET_PA8_PARTY_SZ + (uint32_t)b_cnt * NET_PA8_BOX_SZ;
            if (!hdr_ok || p_cnt > 6 || b_cnt > 960 || rx->total != expected) {
                uint8_t e = ERR_INVALID_SAVE;
                send_pkt(g.direct_sock, &g.peers[match].addr, was_authed ? MSG_KICK : MSG_JOIN_ERR, &e, 1);
                if (was_authed) {
                    char rmsg[96];
                    snprintf(rmsg, sizeof rmsg, "%s was removed (invalid save data).", g.peers[match].name);
                    crypto_wipe(&g.peers[match], sizeof g.peers[match]);
                    host_broadcast_system(rmsg, -1);
                    host_send_state(true);
                } else crypto_wipe(&g.peers[match], sizeof g.peers[match]);
                free_save_rx(rx);
                continue;
            }
            char tmp_path[160];
            char err_buf[160] = "";
            uint32_t rnd = 0;
            random_bytes((uint8_t *)&rnd, sizeof rnd);
            g.save_tmp_seq++;
#ifdef _WIN32
            char tdir[MAX_PATH];
            DWORD dn = GetTempPathA(sizeof tdir, tdir);
            snprintf(tmp_path, sizeof tmp_path, "%splvl_pkms_%08x_%08x.bin", dn > 0 ? tdir : "", (unsigned)g.save_tmp_seq, (unsigned)rnd);
#else
            snprintf(tmp_path, sizeof tmp_path, "/tmp/plvl_pkms_%08x_%08x.bin", (unsigned)g.save_tmp_seq, (unsigned)rnd);
#endif
            bool ok = false;
            FILE *tf = fopen(tmp_path, "wb");
            if (tf) {
                if (fwrite(rx->buf, 1, rx->total, tf) == rx->total) {
                    fclose(tf);
                    ok = g.verify_fn ? g.verify_fn(tmp_path, g.active.level_cap, true, err_buf) : true;
                } else fclose(tf);
                remove(tmp_path);
            }
            if (ok) {
                if (!was_authed) {
                    g.peers[match].save_verified = true;
                    host_complete_join(match);
                } else {
                    // Send AEAD-authenticated OK containing BLAKE2b hash of the exact verified snapshot
                    uint8_t snap_hash[32];
                    crypto_blake2b(snap_hash, 32, rx->buf, rx->total);
                    uint8_t ad[7];
                    memcpy(ad, g.active.id, 6);
                    ad[6] = MSG_REVERIFY_OK;
                    uint8_t ack[24 + 16 + 32];
                    random_bytes(ack, 24);
                    crypto_aead_lock(ack + 40, ack + 24, g.room_key, ack, ad, sizeof ad, snap_hash, 32);
                    send_pkt(g.direct_sock, &g.peers[match].addr, MSG_REVERIFY_OK, ack, sizeof ack);
                }
            } else {
                uint8_t e = (strncmp(err_buf, "Over level cap", 14) == 0) ? ERR_LEVELCAP : ERR_INVALID_SAVE;
                send_pkt(g.direct_sock, &g.peers[match].addr, was_authed ? MSG_KICK : MSG_JOIN_ERR, &e, 1);
                if (was_authed) {
                    char rmsg[96];
                    snprintf(rmsg, sizeof rmsg, "%s was removed (save changed / failed verification).", g.peers[match].name);
                    crypto_wipe(&g.peers[match], sizeof g.peers[match]);
                    host_broadcast_system(rmsg, -1);
                    host_send_state(true);
                } else crypto_wipe(&g.peers[match], sizeof g.peers[match]);
            }
        }
        free_save_rx(rx);
    }
}

void net_lobby_set_save_verifier(NetSaveVerifierFn fn) { g.verify_fn = fn; }
void net_lobby_set_save_path(const char *path) { snprintf(g.self_save_path, sizeof g.self_save_path, "%s", path ? path : ""); }

static void handle_direct_pkt(const struct sockaddr_in *from, uint8_t type, const uint8_t *p, uint16_t len) {
    uint64_t t = now_ms();

    if (g.state == NET_STATE_HOSTING) {
        if (type == MSG_REJOIN && len == 40 + 60) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_REJOIN;
            uint8_t plain[60];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 60) != 0) return;
            uint64_t ruid = get_u64(plain);
            if (ruid == 0 || ruid == g.instance_id || host_is_banned(from->sin_addr.s_addr)) return;
            uint32_t rtid = get_u32(plain + 8);
            char raw_rn[16], rname[16];
            memcpy(raw_rn, plain + 12, 15); raw_rn[15] = 0;
            sanitize_text(raw_rn, rname, sizeof rname);
            if (!rname[0]) snprintf(rname, sizeof rname, "Trainer");
            int slot = find_peer_by_uid(ruid);
            if (slot < 0) slot = find_peer_by_addr(from);
            if (slot < 0) {
                for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
                    if (!g.peers[i].active) { slot = i; break; }
            }
            if (slot < 0) return;
            HostPeer *hp = &g.peers[slot];
            if (!hp->active || hp->uid != ruid) {
                crypto_wipe(hp, sizeof *hp);
                hp->active = true;
                hp->authed = true;
                hp->save_verified = true;
                hp->uid = ruid;
                hp->tid = rtid;
                snprintf(hp->name, sizeof hp->name, "%s", rname);
                memcpy(hp->session_key, g.room_key, 32);
                host_add_joined_uid(ruid);
            }
            hp->addr = *from;
            hp->last_seen_ms = t;
            memcpy(hp->dm_pk, plain + 28, 32);
            hp->has_dm_pk = true;
            host_send_state(false);
            return;
        }
        if (type == MSG_REPORT && len >= 48) {
            char raw_rid[7], rid[7];
            memcpy(raw_rid, p, 6); raw_rid[6] = 0;
            sanitize_alnum(raw_rid, rid, 6);
            if (strlen(rid) == 6 && !strcmp(rid, g.active.id)) {
                uint64_t ruid = get_u64(p + 7);
                uint8_t rsn = p[15];
                const uint8_t *rcpt = p + 16;
                uint8_t exp[32];
                compute_join_receipt(exp, g.host_report_secret, rid, ruid);
                if (host_has_joined_uid(ruid) && crypto_verify32(exp, rcpt) == 0) {
                    record_report(rid, ruid, rsn);
                    apply_reports_to_lobby(&g.active);
                    host_broadcast_beacon();
                }
            }
            return;
        }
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
            if (slot >= 0 && g.peers[slot].authed) {
                // Never allow an unauthenticated JOIN_REQ to wipe/hijack a live peer session
                uint8_t e = ERR_FULL;
                send_pkt(g.direct_sock, from, MSG_JOIN_ERR, &e, 1);
                return;
            }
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
            if (len >= 71) {
                // Reject immediately if client reports invalid save; real enforcement happens host-side over TCP.
                bool j_save_ok = p[70] != 0;
                if (!j_save_ok) {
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
            char raw_jn[16];
            memcpy(raw_jn, p + 7, 15);
            raw_jn[15] = 0;
            sanitize_text(raw_jn, hp->name, sizeof hp->name);
            if (!hp->name[0]) snprintf(hp->name, sizeof hp->name, "Trainer");
            memcpy(hp->client_pk, p + 23, 32);
            hp->uid = get_u64(p + 55);
            hp->tid = get_u32(p + 63);
            if (len >= 72) {
                uint8_t pc_cnt = p[71] > 6 ? 6 : p[71];
                size_t dm_off = 72u + (size_t)pc_cnt * 18u;
                if (len >= dm_off + 32u) {
                    memcpy(hp->dm_pk, p + dm_off, 32);
                    hp->has_dm_pk = true;
                }
            }
            random_bytes(hp->host_sk, 32);
            crypto_x25519_public_key(hp->host_pk, hp->host_sk);
            random_bytes(hp->auth_nonce, 32);
            derive_session_key(hp->session_key, hp->host_sk, hp->client_pk, hp->auth_nonce);

            uint8_t ch[67];
            ch[0] = g.active.is_private ? 1 : 0;
            memcpy(ch + 1, hp->host_pk, 32);
            memcpy(ch + 33, hp->auth_nonce, 32);
            put_u16(ch + 65, g.save_tcp_port);
            send_pkt(g.direct_sock, from, MSG_CHALLENGE, ch, sizeof ch);
            return;
        }
        int slot = find_peer_by_addr(from);
        if (slot < 0) return;
        HostPeer *hp = &g.peers[slot];
        hp->last_seen_ms = t;

        if (type == MSG_JOIN_AUTH && !hp->authed && !hp->auth_pending && len >= 39) {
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
            hp->auth_pending = true;
            host_complete_join(slot);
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
            host_broadcast_system(msg, -1);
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
            if (ct_len >= sizeof plain) return;
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) != 0) return;
            plain[ct_len] = 0;
            char text[NET_LOBBY_CHAT_LEN + 1];
            if (!g.active.chat_enabled) return;
            sanitize_text((const char *)(plain + 20), text, sizeof text);
            utf8_truncate_chars(text, NET_LOBBY_CHAT_MAX_CHARS);
            if (!text[0] || chat_validate(text) != NULL) return;
            if (!net_lobby_is_blocked(hp->uid))
                push_chat(hp->name, hp->tid, text, false, false);
            host_relay_chat(hp->name, hp->tid, text, slot);
            return;
        }
        if (type == MSG_DM_REG && len == 40 + 32) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_DM_REG;
            uint8_t plain[32];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 32) != 0) return;
            memcpy(hp->dm_pk, plain, 32);
            hp->has_dm_pk = true;
            return;
        }
        if (type == MSG_DM_KEY_REQ && len == 40 + 8) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_DM_KEY_REQ;
            uint8_t plain[8];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 8) != 0) return;
            uint64_t target_uid = get_u64(plain);
            uint8_t resp[40];
            put_u64(resp, target_uid);
            bool found = false;
            if (target_uid == g.instance_id) {
                memcpy(resp + 8, g.self_dm_pk, 32);
                found = true;
            } else {
                int ts = find_peer_by_uid(target_uid);
                if (ts >= 0 && g.peers[ts].has_dm_pk) {
                    memcpy(resp + 8, g.peers[ts].dm_pk, 32);
                    found = true;
                }
            }
            if (!found) return;
            uint8_t rad[7];
            memcpy(rad, g.active.id, 6);
            rad[6] = MSG_DM_KEY;
            uint8_t rpkt[24 + 16 + 40];
            random_bytes(rpkt, 24);
            crypto_aead_lock(rpkt + 40, rpkt + 24, g.room_key, rpkt, rad, sizeof rad, resp, sizeof resp);
            send_pkt(g.direct_sock, from, MSG_DM_KEY, rpkt, sizeof rpkt);
            return;
        }
        if (type == MSG_DM && len > 56 + 20) {
            if (!g.active.chat_enabled) return;
            uint64_t src_uid = get_u64(p);
            uint64_t dst_uid = get_u64(p + 8);
            if (src_uid != hp->uid || dst_uid == src_uid) return;
            if (t - hp->last_chat_ms < NET_CHAT_RATE_MS) return;
            hp->last_chat_ms = t;
            if (dst_uid == g.instance_id) {
                if (net_lobby_is_blocked(src_uid) || !hp->has_dm_pk) return;
                DmConv *d = dm_find_or_create(src_uid, hp->name);
                memcpy(d->peer_pk, hp->dm_pk, 32);
                d->has_pk = true;
                dm_unlock_and_store(d, p, len);
            } else {
                // Blind relay: host forwards encrypted bytes verbatim and cannot read peer-to-peer DMs!
                int ds = find_peer_by_uid(dst_uid);
                if (ds >= 0) send_pkt(g.direct_sock, &g.peers[ds].addr, MSG_DM, p, len);
            }
            return;
        }
        if (type == MSG_VOICE && len > 48 && len <= 48 + NET_VOICE_MAX_PKT) {
            if (g.active.type == 2 || !g.active.mic_enabled) return;
            uint64_t src_uid = get_u64(p);
            if (src_uid != hp->uid || hp->mic_muted) return;
            // Relay encrypted voice packet to all other peers (host drop above enforces force-mute for everyone)
            for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
                if (i == slot || !g.peers[i].active || !g.peers[i].authed) continue;
                send_pkt(g.direct_sock, &g.peers[i].addr, MSG_VOICE, p, len);
            }
            if (!net_lobby_is_blocked(src_uid)) {
                uint8_t ad[15];
                memcpy(ad, g.active.id, 6);
                ad[6] = MSG_VOICE;
                put_u64(ad + 7, src_uid);
                uint8_t plain[NET_VOICE_MAX_PKT];
                size_t ct_len = len - 48;
                if (crypto_aead_unlock(plain, p + 32, g.room_key, p + 8, ad, sizeof ad, p + 48, ct_len) == 0)
                    net_voice_on_packet(src_uid, plain, (uint16_t)ct_len);
            }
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
            memcpy(g.guest_auth_nonce, nonce, 32);
            g.host_save_tcp_port = len >= 67 ? get_u16(p + 65) : 0;
            derive_session_key(g.guest_session_key, g.guest_sk, p + 1, nonce);
            // Upload compact PA8-only PLVP snapshot over reliable TCP for host-side verification
            if (g.host_save_tcp_port > 0 && g.self_save_path[0]) {
                SaveUploadJob *job = (SaveUploadJob *)calloc(1, sizeof *job);
                if (job) {
                    job->host_addr = g.host_addr;
                    job->tcp_port = g.host_save_tcp_port;
                    memcpy(job->nonce, nonce, 32);
                    snprintf(job->save_path, sizeof job->save_path, "%s", g.self_save_path);
                    pthread_t tid;
                    if (pthread_create(&tid, NULL, save_upload_thread, job) == 0) pthread_detach(tid);
                    else free(job);
                }
            }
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
            char raw_host[16];
            memcpy(raw_host, plain + off, 15);
            raw_host[15] = 0;
            sanitize_text(raw_host, g.active.host_display, sizeof g.active.host_display);
            g.active.host_tid = get_u32(plain + off + 16);
            int cnt = plain[off + 20];
            g.active.max_players = plain[off + 21];
            g.player_count = 0;
            off += 22;
            for (int i = 0; i < cnt && i < NET_LOBBY_MAX_PLAYERS && off + 29 <= ct_len; i++) {
                g.players[i].uid = get_u64(plain + off); off += 8;
                g.players[i].tid = get_u32(plain + off); off += 4;
                char raw_pn[16];
                memcpy(raw_pn, plain + off, 15);
                raw_pn[15] = 0;
                sanitize_text(raw_pn, g.players[i].name, sizeof g.players[i].name);
                if (!g.players[i].name[0]) snprintf(g.players[i].name, sizeof g.players[i].name, "Trainer");
                g.players[i].is_host = (plain[off + 16] & 1) != 0;
                g.players[i].mic_muted = (plain[off + 16] & 2) != 0;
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
            push_chat("", 0, "Joined lobby. Chat is encrypted.", false, true);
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
            char raw_host[16], new_host[16];
            memcpy(raw_host, plain + 18, 15); raw_host[15] = 0;
            sanitize_text(raw_host, new_host, sizeof new_host);
            if (!new_host[0]) snprintf(new_host, sizeof new_host, "Trainer");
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
            guest_send_dm_reg();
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
            char raw_lname[16];
            memcpy(raw_lname, plain + off, 15); raw_lname[15] = 0; off += 16;
            sanitize_text(raw_lname, g.active.name, sizeof g.active.name);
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
                char raw_pn[16];
                memcpy(raw_pn, plain + off, 15); raw_pn[15] = 0; off += 16;
                sanitize_text(raw_pn, hp->name, sizeof hp->name);
                if (!hp->name[0]) snprintf(hp->name, sizeof hp->name, "Trainer");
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
            random_bytes(g.host_report_secret, sizeof g.host_report_secret);
            g.host_joined_count = 0;
            for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
                if (g.peers[i].active && g.peers[i].authed) host_add_joined_uid(g.peers[i].uid);
            g.active.locked_for_edit = true;
            g.edit_prompt = true;
            g.active.host_tid = g.self_tid;
            snprintf(g.active.host_display, sizeof g.active.host_display, "%s", g.self_name);
            host_send_state(false);
            host_broadcast_claim();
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
                char raw_pn[16];
                memcpy(raw_pn, plain + off, 15);
                raw_pn[15] = 0;
                sanitize_text(raw_pn, g.players[i].name, sizeof g.players[i].name);
                if (!g.players[i].name[0]) snprintf(g.players[i].name, sizeof g.players[i].name, "Trainer");
                g.players[i].is_host = (plain[off + 16] & 1) != 0;
                g.players[i].mic_muted = (plain[off + 16] & 2) != 0;
                g.players[i].is_self = (g.players[i].uid == g.instance_id);
                g.player_count++;
                off += 17;
            }
            g.active.current = (uint8_t)g.player_count;
            crypto_wipe(plain, sizeof plain);
            return;
        }
        if (type == MSG_REVERIFY_OK && len == 40 + 32) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_REVERIFY_OK;
            uint8_t plain[32];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 32) != 0) return;
            if (g.reverify_state == 1 && crypto_verify32(plain, g.reverify_hash) == 0)
                g.reverify_state = 2;
            return;
        }
        if (type == MSG_DM_KEY && len == 40 + 40) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_DM_KEY;
            uint8_t plain[40];
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, 40) != 0) return;
            uint64_t tuid = get_u64(plain);
            if (net_lobby_is_blocked(tuid)) return;
            DmConv *d = dm_find(tuid);
            if (!d) return;
            memcpy(d->peer_pk, plain + 8, 32);
            d->has_pk = true;
            if (d->has_pending_tx) {
                char qtxt[NET_LOBBY_CHAT_LEN + 1];
                snprintf(qtxt, sizeof qtxt, "%s", d->pending_tx);
                d->has_pending_tx = false;
                d->pending_tx[0] = 0;
                if (g.active.chat_enabled) dm_send_encrypted(d, qtxt);
            }
            if (d->has_pending_rx) {
                uint16_t rxlen = d->pending_rx_len;
                d->has_pending_rx = false;
                d->pending_rx_len = 0;
                if (g.active.chat_enabled) dm_unlock_and_store(d, d->pending_rx, rxlen);
            }
            return;
        }
        if (type == MSG_DM && len > 56 + 20) {
            if (!g.active.chat_enabled) return;
            uint64_t src_uid = get_u64(p);
            uint64_t dst_uid = get_u64(p + 8);
            if (dst_uid != g.instance_id || src_uid == g.instance_id) return;
            if (net_lobby_is_blocked(src_uid)) return;
            DmConv *d = dm_find_or_create(src_uid, NULL);
            if (d->has_pk) {
                dm_unlock_and_store(d, p, len);
            } else {
                memcpy(d->pending_rx, p, len < sizeof d->pending_rx ? len : sizeof d->pending_rx);
                d->pending_rx_len = len < sizeof d->pending_rx ? len : (uint16_t)sizeof d->pending_rx;
                d->has_pending_rx = true;
                guest_req_dm_key(src_uid);
            }
            return;
        }
        if (type == MSG_VOICE && len > 48 && len <= 48 + NET_VOICE_MAX_PKT) {
            if (g.active.type == 2 || !g.active.mic_enabled) return;
            uint64_t src_uid = get_u64(p);
            if (src_uid == g.instance_id || net_lobby_is_blocked(src_uid) || net_lobby_is_mic_muted(src_uid)) return;
            uint8_t ad[15];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_VOICE;
            put_u64(ad + 7, src_uid);
            uint8_t plain[NET_VOICE_MAX_PKT];
            size_t ct_len = len - 48;
            if (crypto_aead_unlock(plain, p + 32, g.room_key, p + 8, ad, sizeof ad, p + 48, ct_len) == 0)
                net_voice_on_packet(src_uid, plain, (uint16_t)ct_len);
            return;
        }
        if (type == MSG_CHAT && len > 40 + 20) {
            uint8_t ad[7];
            memcpy(ad, g.active.id, 6);
            ad[6] = MSG_CHAT;
            uint8_t plain[NET_MAX_PKT];
            size_t ct_len = len - 40;
            if (ct_len >= sizeof plain) return;
            if (crypto_aead_unlock(plain, p + 24, g.room_key, p, ad, sizeof ad, p + 40, ct_len) != 0) return;
            plain[ct_len] = 0;
            char raw_sender[16], sender[16], text[NET_LOBBY_CHAT_LEN + 1];
            memcpy(raw_sender, plain, 15); raw_sender[15] = 0;
            sanitize_text(raw_sender, sender, sizeof sender);
            uint32_t stid = get_u32(plain + 16);
            bool is_sys = (sender[0] == 0 && stid == 0);
            if (!is_sys && !g.active.chat_enabled) return;
            if (!is_sys && is_sender_blocked(sender, stid)) return;
            sanitize_text((const char *)(plain + 20), text, sizeof text);
            if (!is_sys) utf8_truncate_chars(text, NET_LOBBY_CHAT_MAX_CHARS);
            if (!text[0]) return;
            if (!is_sys && chat_validate(text) != NULL) return;
            push_chat(sender, stid, text, !is_sys && stid == g.self_tid && strcmp(sender, g.self_name) == 0, is_sys);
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
            else if (type == MSG_HOST_CLAIM && g.state == NET_STATE_JOINED && plen == 40 + 36) {
                uint8_t ad[7];
                memcpy(ad, g.active.id, 6);
                ad[6] = MSG_HOST_CLAIM;
                uint8_t plain[36];
                if (crypto_aead_unlock(plain, buf + 8 + 24, g.room_key, buf + 8, ad, sizeof ad, buf + 8 + 40, 36) != 0) continue;
                if (strncmp((const char *)plain, g.active.id, 6) != 0) continue;
                uint64_t new_uid = get_u64(plain + 6);
                uint16_t new_port = get_u16(plain + 14);
                uint32_t new_tid = get_u32(plain + 16);
                if (new_uid == 0 || new_uid == g.instance_id || new_port == 0) continue;
                char raw_nh[16], new_host[16];
                memcpy(raw_nh, plain + 20, 15); raw_nh[15] = 0;
                sanitize_text(raw_nh, new_host, sizeof new_host);
                if (!new_host[0]) snprintf(new_host, sizeof new_host, "Trainer");
                uint64_t prev_host_uid = 0;
                for (int i = 0; i < g.player_count; i++) if (g.players[i].is_host) prev_host_uid = g.players[i].uid;
                g.host_addr.sin_addr = from.sin_addr;
                g.host_addr.sin_port = htons(new_port);
                g.last_hb_ms = now_ms();
                g.last_hb_sent_ms = g.last_hb_ms;
                g.active.host_tid = new_tid;
                snprintf(g.active.host_display, sizeof g.active.host_display, "%s", new_host);
                memcpy(g.guest_session_key, g.room_key, 32);
                int w = 0;
                for (int i = 0; i < g.player_count; i++) {
                    if (g.players[i].is_host && g.players[i].uid != new_uid) continue;
                    g.players[w] = g.players[i];
                    g.players[w].is_host = (g.players[w].uid == new_uid);
                    w++;
                }
                g.player_count = w;
                g.active.current = (uint8_t)g.player_count;
                guest_send_rejoin();
                if (prev_host_uid != new_uid) {
                    char msg[64];
                    snprintf(msg, sizeof msg, "%s is now the host.", new_host);
                    push_chat("", 0, msg, false, true);
                    set_status(msg, false);
                }
            }
            else if (type == MSG_REPORT && plen >= 48) {
                char raw_rid[7], rid[7];
                memcpy(raw_rid, buf + 8, 6); raw_rid[6] = 0;
                sanitize_alnum(raw_rid, rid, 6);
                if (strlen(rid) != 6) continue;
                uint64_t ruid = get_u64(buf + 15);
                uint8_t rsn = buf[23];
                const uint8_t *rcpt = buf + 24;
                if (g.state == NET_STATE_HOSTING && !strcmp(rid, g.active.id)) {
                    uint8_t exp[32];
                    compute_join_receipt(exp, g.host_report_secret, rid, ruid);
                    if (!host_has_joined_uid(ruid) || crypto_verify32(exp, rcpt) != 0) continue;
                    record_report(rid, ruid, rsn);
                    apply_reports_to_lobby(&g.active);
                    host_broadcast_beacon();
                }
                // Non-host clients intentionally ignore unauthenticated broadcast MSG_REPORT packets:
                // authoritative report counts arrive via the host's verified MSG_BEACON.
            }
        } else {
            handle_direct_pkt(&from, type, buf + 8, plen);
        }
    }
}

// ------------------------------------------------------------------ public API
bool net_lobby_init(void) {
    if (g.inited) return true;
    NetSaveVerifierFn saved_fn = g.verify_fn;
    char saved_path[1024];
    memcpy(saved_path, g.self_save_path, sizeof saved_path);
    memset(&g, 0, sizeof g);
    g.verify_fn = saved_fn;
    memcpy(g.self_save_path, saved_path, sizeof g.self_save_path);
    g.bcast_sock = g.direct_sock = g.save_tcp_sock = NET_INVALID_SOCK;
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

    g.save_tcp_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g.save_tcp_sock != NET_INVALID_SOCK) {
        int yes = 1;
        setsockopt(g.save_tcp_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
        struct sockaddr_in ta = {0};
        ta.sin_family = AF_INET;
        ta.sin_port = 0;
        ta.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g.save_tcp_sock, (struct sockaddr *)&ta, sizeof ta) == 0 && listen(g.save_tcp_sock, 4) == 0) {
            socklen_t tl = sizeof ta;
            if (getsockname(g.save_tcp_sock, (struct sockaddr *)&ta, &tl) == 0)
                g.save_tcp_port = ntohs(ta.sin_port);
            set_nonblock(g.save_tcp_sock);
        } else {
            net_close(g.save_tcp_sock);
            g.save_tcp_sock = NET_INVALID_SOCK;
        }
    }
    for (int i = 0; i < NET_MAX_SAVE_RX; i++) g.save_rx[i].sock = NET_INVALID_SOCK;

    g.inited = (g.direct_sock != NET_INVALID_SOCK);
    if (g.inited) {
        net_voice_set_send_fn(net_lobby_send_voice);
        static bool s_atexit_set = false;
        if (!s_atexit_set) { atexit(net_lobby_shutdown); s_atexit_set = true; }
    }
    return g.inited;
}

bool net_lobby_ready(void) { return g.inited; }

void net_lobby_tick(void) {
    if (!g.inited) return;
    recv_loop(g.bcast_sock, true);
    recv_loop(g.direct_sock, false);
    net_voice_tick();

    uint64_t t = now_ms();
    // Expire stale discovered lobbies
    for (int i = 0; i < g.discovered_count;) {
        if (t - g.discovered[i].last_seen_ms > NET_LOBBY_TTL_MS) {
            g.discovered[i] = g.discovered[--g.discovered_count];
        } else i++;
    }

    if (g.state == NET_STATE_HOSTING) {
        tick_save_tcp();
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
        if (t - g.connect_start_ms > 12000) {
            set_status("Timed out connecting or verifying save with host.", true);
            crypto_wipe(g.guest_sk, 32);
            crypto_wipe(g.pending_password, sizeof g.pending_password);
            g.state = NET_STATE_IDLE;
        }
    } else if (g.state == NET_STATE_JOINED) {
        if (g.reverify_state == 1) {
            if (g.reverify_upload_failed) {
                g.reverify_state = -1;
                set_status("Could not send save verification to host.", true);
            } else if (t - g.reverify_start_ms > 10000) {
                g.reverify_state = -1;
                set_status("Timed out waiting for host save verification.", true);
            }
        }
        if (t - g.last_hb_sent_ms >= NET_HB_MS) {
            g.last_hb_sent_ms = t;
            send_pkt(g.direct_sock, &g.host_addr, MSG_HEARTBEAT, NULL, 0);
        }
        // Deterministic failover election when host stops responding (never deletes lobby while >= 1 instance is alive!)
        int my_rank = 0;
        for (int i = 0; i < g.player_count; i++) {
            if (g.players[i].is_host) continue;
            if (g.players[i].uid == g.instance_id) break;
            my_rank++;
        }
        uint64_t dead_after = NET_HOST_DEAD_MS + (uint64_t)my_rank * 1500ull;
        if (t - g.last_hb_ms > dead_after) {
            memset(g.peers, 0, sizeof g.peers);
            g.state = NET_STATE_HOSTING;
            g.is_host = true;
            g.active.host_tid = g.self_tid;
            snprintf(g.active.host_display, sizeof g.active.host_display, "%s", g.self_name);
            g.active.locked_for_edit = true;
            g.edit_prompt = true;
            host_rebuild_players();
            host_broadcast_claim();
            host_broadcast_beacon();
            g.last_beacon_ms = t;
            push_chat("", 0, "Previous host disconnected. You are now the host.", false, true);
            set_status("Previous host disconnected. You are now the host.", false);
        }
    }
}

void net_lobby_shutdown(void) {
    if (!g.inited) return;
    if (g.state == NET_STATE_HOSTING || g.state == NET_STATE_JOINED) net_lobby_leave();
    if (g.bcast_sock != NET_INVALID_SOCK) net_close(g.bcast_sock);
    if (g.direct_sock != NET_INVALID_SOCK) net_close(g.direct_sock);
    if (g.save_tcp_sock != NET_INVALID_SOCK) net_close(g.save_tcp_sock);
    for (int i = 0; i < NET_MAX_SAVE_RX; i++) free_save_rx(&g.save_rx[i]);
    g.bcast_sock = g.direct_sock = g.save_tcp_sock = NET_INVALID_SOCK;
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
                      bool enforce_stars, uint8_t star_req, bool chat_enabled, bool mic_enabled) {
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
    uint8_t mcap = max_players_cap(g.active.type);
    g.active.max_players = max_players < 2 ? 2 : (max_players > mcap ? mcap : max_players);
    g.active.is_private = is_private;
    g.active.free_for_all = (g.active.type == 2) ? true : free_for_all;
    g.active.mission_req = (g.active.type == 2 || g.active.free_for_all) ? 0 : mission_req;
    g.active.level_cap = level_cap <= 100 ? level_cap : 0;
    g.active.enforce_stars = enforce_stars;
    g.active.star_req = star_req <= 10 ? star_req : 0;
    g.active.chat_enabled = chat_enabled;
    g.active.mic_enabled = (g.active.type != 2) && mic_enabled;
    g.active.locked_for_edit = false;
    g.edit_prompt = false;
    g.active.instance_id = g.instance_id;
    g.active.direct_port = g.direct_port;
    snprintf(g.host_password, sizeof g.host_password, "%s", (is_private && password) ? password : "");

    random_bytes(g.room_key, 32);
    random_bytes(g.self_dm_sk, 32);
    crypto_x25519_public_key(g.self_dm_pk, g.self_dm_sk);
    memset(g.dms, 0, sizeof g.dms);
    g.blocked_count = 0;
    g.state = NET_STATE_HOSTING;
    g.is_host = true;
    g.chat_count = 0;
    host_rebuild_players();
    host_broadcast_beacon();
    g.last_beacon_ms = now_ms();
    push_chat("", 0, "Lobby created. Chat is encrypted.", false, true);
    set_status("Hosting lobby on LAN.", false);
    return true;
}

bool net_lobby_update(const char *name, uint8_t type, uint8_t max_players, bool is_private, const char *password,
                      bool free_for_all, uint8_t mission_req, uint8_t level_cap,
                      bool enforce_stars, uint8_t star_req, bool chat_enabled, bool mic_enabled) {
    if (!net_lobby_is_host()) return false;
    if (name && *name) sanitize_text(name, g.active.name, sizeof g.active.name);
    g.active.type = type <= 2 ? type : 0;
    uint8_t min_max = g.player_count < 2 ? 2 : (uint8_t)g.player_count;
    uint8_t mcap = max_players_cap(g.active.type);
    if (mcap < min_max) mcap = min_max;
    if (max_players < min_max) max_players = min_max;
    g.active.max_players = max_players > mcap ? mcap : max_players;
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
    g.active.mic_enabled = (g.active.type != 2) && mic_enabled;
    g.active.locked_for_edit = false;
    g.edit_prompt = false;
    host_send_state(false);
    host_broadcast_beacon();
    g.last_beacon_ms = now_ms();
    char sum[64];
    snprintf(sum, sizeof sum, "%s updated the lobby settings.", g.self_name);
    host_broadcast_system(sum, -1);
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

bool net_lobby_has_reported(const char *lobby_id) {
    if (!lobby_id || !lobby_id[0]) return false;
    for (int i = 0; i < g.self_reported_count; i++) {
        if (!strcmp(g.self_reported[i], lobby_id))
            return true;
    }
    for (int i = 0; i < g.report_entry_count; i++) {
        if (!strcmp(g.reports[i].id, lobby_id) && g.reports[i].uid == g.instance_id)
            return true;
    }
    return false;
}

bool net_lobby_report(const char *lobby_id, uint8_t reason_idx) {
    if (!lobby_id || !lobby_id[0] || reason_idx >= 5) return false;
    if (g.state == NET_STATE_HOSTING && !strcmp(g.active.id, lobby_id)) {
        set_status("You cannot report your own lobby.", true);
        return false;
    }
    uint8_t rcpt[32];
    if (!get_join_receipt(lobby_id, rcpt)) {
        set_status("You can only report a lobby you have joined.", true);
        return false;
    }
    if (net_lobby_has_reported(lobby_id)) {
        set_status("You have already reported this lobby.", true);
        return false;
    }
    uint64_t t = now_ms();
    if (g.last_report_ms > 0 && t - g.last_report_ms < 10000) {
        set_status("Please wait before submitting another report.", true);
        return false;
    }
    g.last_report_ms = t;
    if (g.self_reported_count < 64) {
        snprintf(g.self_reported[g.self_reported_count], 7, "%.6s", lobby_id);
        g.self_reported_count++;
    }
    record_report(lobby_id, g.instance_id, reason_idx);
    uint8_t rp[48];
    memset(rp, 0, sizeof rp);
    memcpy(rp, lobby_id, 6);
    put_u64(rp + 7, g.instance_id);
    rp[15] = reason_idx;
    memcpy(rp + 16, rcpt, 32);
    // Deliver via broadcast, multicast, AND directly to the host so reports never drop on multi-adapter Windows PCs
    struct sockaddr_in bcast = {0};
    bcast.sin_family = AF_INET; bcast.sin_port = htons(NET_LOBBY_PORT); bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_pkt(g.direct_sock, &bcast, MSG_REPORT, rp, sizeof rp);
    struct sockaddr_in mcast = {0};
    mcast.sin_family = AF_INET; mcast.sin_port = htons(NET_LOBBY_PORT); inet_pton(AF_INET, NET_LOBBY_MCAST_GROUP, &mcast.sin_addr);
    send_pkt(g.direct_sock, &mcast, MSG_REPORT, rp, sizeof rp);
    if (g.state == NET_STATE_JOINED && !strcmp(g.active.id, lobby_id)) {
        send_pkt(g.direct_sock, &g.host_addr, MSG_REPORT, rp, sizeof rp);
    } else {
        for (int i = 0; i < g.discovered_count; i++) {
            if (!strcmp(g.discovered[i].id, lobby_id) && g.discovered[i].direct_port > 0) {
                struct sockaddr_in dst = {0};
                dst.sin_family = AF_INET;
                dst.sin_addr.s_addr = g.discovered[i].addr_ip;
                dst.sin_port = htons(g.discovered[i].direct_port);
                send_pkt(g.direct_sock, &dst, MSG_REPORT, rp, sizeof rp);
                break;
            }
        }
    }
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
    random_bytes(g.self_dm_sk, 32);
    crypto_x25519_public_key(g.self_dm_pk, g.self_dm_sk);
    memset(g.dms, 0, sizeof g.dms);
    g.blocked_count = 0;

    if (party_check_count > 6) party_check_count = 6;
    uint8_t req[72 + 6 * 18 + 32];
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
    size_t dm_off = 72u + (size_t)party_check_count * 18u;
    memcpy(req + dm_off, g.self_dm_pk, 32);

    g.state = NET_STATE_CONNECTING;
    g.connect_start_ms = now_ms();
    send_pkt(g.direct_sock, &g.host_addr, MSG_JOIN_REQ, req, (uint16_t)(dm_off + 32u));
    set_status("Connecting to lobby...", false);
    return true;
}

bool net_lobby_reverify_save(const char *save_path) {
    if (g.state != NET_STATE_JOINED) { g.reverify_state = 2; return true; }
    if (g.host_save_tcp_port == 0) {
        g.reverify_state = -1;
        set_status("Host does not have save verification enabled.", true);
        return false;
    }
    const char *sp = (save_path && *save_path) ? save_path : g.self_save_path;
    if (!sp || !sp[0]) {
        g.reverify_state = -1;
        set_status("Save file path missing.", true);
        return false;
    }
    uint32_t sz = 0;
    uint8_t *snap = build_pkms_snapshot(sp, &sz);
    if (!snap || sz < 8 || sz > NET_MAX_SNAP_BYTES) {
        if (snap) free(snap);
        g.reverify_state = -1;
        set_status("Could not read Pokémon snapshot from save file.", true);
        return false;
    }
    crypto_blake2b(g.reverify_hash, 32, snap, sz);
    g.reverify_upload_failed = 0;
    g.reverify_start_ms = now_ms();
    g.reverify_state = 1;

    SaveUploadJob *job = (SaveUploadJob *)calloc(1, sizeof *job);
    if (!job) {
        free(snap);
        g.reverify_state = -1;
        set_status("Out of memory preparing save verification.", true);
        return false;
    }
    job->host_addr = g.host_addr;
    job->tcp_port = g.host_save_tcp_port;
    memcpy(job->nonce, g.guest_auth_nonce, 32);
    snprintf(job->save_path, sizeof job->save_path, "%s", sp);
    job->pre_buf = snap;
    job->pre_sz = sz;
    job->is_reverify = true;
    pthread_t tid;
    if (pthread_create(&tid, NULL, save_upload_thread, job) == 0) {
        pthread_detach(tid);
        return true;
    }
    free(snap);
    free(job);
    g.reverify_state = -1;
    set_status("Could not start save verification upload.", true);
    return false;
}

int net_lobby_reverify_status(void) { return g.reverify_state; }
void net_lobby_clear_reverify(void) { g.reverify_state = 0; g.reverify_upload_failed = 0; }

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
    crypto_wipe(g.self_dm_sk, sizeof g.self_dm_sk);
    memset(g.self_dm_pk, 0, sizeof g.self_dm_pk);
    memset(g.dms, 0, sizeof g.dms);
    g.blocked_count = 0;
    net_voice_stop();
    if (g.reverify_state == 1) g.reverify_state = -1;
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

bool net_lobby_toggle_mic_mute(int player_idx) {
    if (!net_lobby_is_host() || player_idx <= 0) return false;
    int slot = peer_slot_for_player_idx(player_idx);
    if (slot < 0) return false;
    g.peers[slot].mic_muted = !g.peers[slot].mic_muted;
    char msg[80];
    snprintf(msg, sizeof msg, "%s was %s by the host.",
             g.peers[slot].name, g.peers[slot].mic_muted ? "muted" : "unmuted");
    push_chat("", 0, msg, false, true);
    host_relay_chat("", 0, msg, -1);
    host_send_state(false);
    set_status(msg, false);
    return true;
}

bool net_lobby_is_mic_muted(uint64_t uid) {
    if (g.state == NET_STATE_HOSTING) {
        for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++)
            if (g.peers[i].active && g.peers[i].authed && g.peers[i].uid == uid)
                return g.peers[i].mic_muted;
        return false;
    }
    for (int i = 0; i < g.player_count; i++)
        if (g.players[i].uid == uid) return g.players[i].mic_muted;
    return false;
}

bool net_lobby_self_mic_muted(void) {
    if (g.state != NET_STATE_JOINED) return false;
    for (int i = 0; i < g.player_count; i++)
        if (g.players[i].is_self) return g.players[i].mic_muted;
    return false;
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

uint32_t net_lobby_chat_seq(void) { return g.chat_seq; }

bool net_lobby_is_blocked(uint64_t uid) {
    for (int i = 0; i < g.blocked_count; i++)
        if (g.blocked_uids[i] == uid) return true;
    return false;
}

void net_lobby_toggle_block(uint64_t uid, const char *name) {
    if (uid == 0 || uid == g.instance_id) return;
    for (int i = 0; i < g.blocked_count; i++) {
        if (g.blocked_uids[i] == uid) {
            g.blocked_uids[i] = g.blocked_uids[--g.blocked_count];
            char msg[64];
            snprintf(msg, sizeof msg, "Unblocked %s.", (name && *name) ? name : "player");
            set_status(msg, false);
            return;
        }
    }
    if (g.blocked_count < NET_LOBBY_MAX_PLAYERS) g.blocked_uids[g.blocked_count++] = uid;
    net_lobby_close_dm(uid);
    char msg[64];
    snprintf(msg, sizeof msg, "Blocked %s.", (name && *name) ? name : "player");
    set_status(msg, false);
}

bool net_lobby_open_dm(uint64_t peer_uid, const char *peer_name) {
    if (peer_uid == 0 || peer_uid == g.instance_id) return false;
    if (g.state != NET_STATE_HOSTING && g.state != NET_STATE_JOINED) return false;
    if (net_lobby_is_blocked(peer_uid)) {
        set_status("Unblock this player to start a private chat.", true);
        return false;
    }
    DmConv *d = dm_find_or_create(peer_uid, peer_name);
    d->unread = 0;
    if (!d->has_pk) {
        if (g.state == NET_STATE_HOSTING) {
            int slot = find_peer_by_uid(peer_uid);
            if (slot >= 0 && g.peers[slot].has_dm_pk) {
                memcpy(d->peer_pk, g.peers[slot].dm_pk, 32);
                d->has_pk = true;
            }
        } else {
            guest_req_dm_key(peer_uid);
        }
    }
    return true;
}

void net_lobby_close_dm(uint64_t peer_uid) {
    DmConv *d = dm_find(peer_uid);
    if (d) crypto_wipe(d, sizeof *d);
}

void net_lobby_mark_dm_read(uint64_t peer_uid) {
    DmConv *d = dm_find(peer_uid);
    if (d) d->unread = 0;
}

int net_lobby_get_dm_tabs(NetDmTab *out, int cap) {
    int n = 0;
    for (int i = 0; i < NET_LOBBY_MAX_DM_TABS && n < cap; i++) {
        if (!g.dms[i].active) continue;
        out[n].peer_uid = g.dms[i].peer_uid;
        snprintf(out[n].peer_name, sizeof out[n].peer_name, "%s", g.dms[i].peer_name);
        out[n].unread = g.dms[i].unread;
        n++;
    }
    return n;
}

bool net_lobby_send_dm(uint64_t peer_uid, const char *text) {
    if (!text || peer_uid == 0 || peer_uid == g.instance_id) return false;
    if (g.state != NET_STATE_HOSTING && g.state != NET_STATE_JOINED) return false;
    if (!g.active.chat_enabled) { set_status("Chat is disabled by the host.", true); return false; }
    if (net_lobby_is_blocked(peer_uid)) { set_status("You blocked this player.", true); return false; }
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

    DmConv *d = dm_find_or_create(peer_uid, NULL);
    if (!d->has_pk) {
        if (g.state == NET_STATE_HOSTING) {
            int slot = find_peer_by_uid(peer_uid);
            if (slot >= 0 && g.peers[slot].has_dm_pk) {
                memcpy(d->peer_pk, g.peers[slot].dm_pk, 32);
                d->has_pk = true;
            } else {
                set_status("Direct chat key unavailable for this player.", true);
                return false;
            }
        } else {
            snprintf(d->pending_tx, sizeof d->pending_tx, "%s", clean);
            d->has_pending_tx = true;
            guest_req_dm_key(peer_uid);
            return true;
        }
    }
    dm_send_encrypted(d, clean);
    return true;
}

int net_lobby_get_dm_chat(uint64_t peer_uid, NetChatMsg *out, int cap) {
    DmConv *d = dm_find(peer_uid);
    if (!d) return 0;
    int n = d->msg_count < cap ? d->msg_count : cap;
    for (int i = 0; i < n; i++) out[i] = d->msgs[i];
    return n;
}

bool net_lobby_voice_allowed(void) {
    return (g.state == NET_STATE_HOSTING || g.state == NET_STATE_JOINED) &&
           g.active.type != 2 && g.active.mic_enabled && !net_lobby_self_mic_muted();
}

void net_lobby_send_voice(const uint8_t *opus_data, uint16_t len) {
    if (!net_lobby_voice_allowed() || !opus_data || len == 0 || len > NET_VOICE_MAX_PKT) return;
    uint8_t ad[15];
    memcpy(ad, g.active.id, 6);
    ad[6] = MSG_VOICE;
    put_u64(ad + 7, g.instance_id);
    uint8_t pkt[8 + 24 + 16 + NET_VOICE_MAX_PKT];
    put_u64(pkt, g.instance_id);
    random_bytes(pkt + 8, 24);
    crypto_aead_lock(pkt + 48, pkt + 32, g.room_key, pkt + 8, ad, sizeof ad, opus_data, len);
    uint16_t plen = (uint16_t)(48 + len);
    if (g.state == NET_STATE_HOSTING) {
        for (int i = 0; i < NET_LOBBY_MAX_PLAYERS; i++) {
            if (!g.peers[i].active || !g.peers[i].authed) continue;
            send_pkt(g.direct_sock, &g.peers[i].addr, MSG_VOICE, pkt, plen);
        }
    } else {
        send_pkt(g.direct_sock, &g.host_addr, MSG_VOICE, pkt, plen);
    }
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
