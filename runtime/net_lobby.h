#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_LOBBY_PORT        47900
#define NET_LOBBY_MCAST_GROUP "239.255.47.90"
#define NET_LOBBY_MAX_LIST    64
#define NET_LOBBY_MAX_PLAYERS 100
#define NET_LOBBY_MAX_CHAT    64
#define NET_LOBBY_MAX_DM_TABS 16
#define NET_LOBBY_CHAT_MAX_CHARS 100
#define NET_LOBBY_CHAT_LEN    400

typedef struct {
    char id[7];           // unique 6-char alphanumeric ID
    char name[16];        // 5..15 chars
    char host_display[16];// pre-censored by host when is_private != 0
    uint32_t host_tid;    // 6-digit Trainer ID (0 in beacon when is_private != 0)
    uint8_t type;         // 0=Casual, 1=PvP, 2=Trade
    uint8_t current;      // 1..max
    uint8_t max_players;  // 2..5
    bool is_private;
    bool free_for_all;    // allow any main mission when true
    uint8_t mission_req;  // 0=FFA/any, 1..27=max allowed main mission
    uint8_t level_cap;    // 0=none, 1..100=max allowed Pokémon level (party + boxes)
    bool enforce_stars;   // reject joiners with star rank > star_req (ON by default)
    uint8_t star_req;     // host's Galaxy Star Rank (0..10)
    bool chat_enabled;    // allow chat messages when true (ON by default)
    bool mic_enabled;     // allow push-to-talk voice chat when true (OFF by default; ALWAYS false for Trade!)
    bool locked_for_edit; // true while newly promoted host reviews/edits settings
    uint16_t report_count;// unique verified reports (capped at 5; 5 means 5+)
    uint8_t report_reasons[5]; // count per report reason category (5 options, no Other)
    uint32_t addr_ip;     // host IPv4 (network byte order)
    uint16_t direct_port; // host direct UDP port (host byte order)
    uint8_t host_pk[32];  // host identity X25519 public key (pinned from the beacon; CHALLENGE must match)
    bool has_host_pk;
    uint64_t instance_id;
    uint64_t last_seen_ms;
} NetLobbyInfo;

typedef struct {
    uint64_t uid;         // unique per running instance (fixes same-name self confusion)
    char name[16];        // in-game Trainer Name
    uint32_t tid;         // 6-digit in-game Trainer ID
    bool is_host;
    bool is_self;
    bool mic_muted;       // force-muted (mic-banned) by host until unmuted
    uint32_t addr_ip;     // direct UDP endpoint as observed by the host (0 for the host's own entry / unknown)
    uint16_t direct_port; // host byte order; enables direct peer-to-peer DMs without host relay
    int ping_ms;          // local RTT estimate, -1 while unavailable
} NetLobbyPlayer;

typedef struct {
    char sender[16];
    uint32_t sender_tid;
    char text[NET_LOBBY_CHAT_LEN + 1];
    bool is_self;
    bool is_system;
} NetChatMsg;

typedef struct {
    uint64_t peer_uid;
    char peer_name[16];
    int unread;
} NetDmTab;

enum {
    NET_STATE_IDLE = 0,
    NET_STATE_CONNECTING = 1,
    NET_STATE_HOSTING = 2,
    NET_STATE_JOINED = 3
};

// Lifecycle (non-blocking; call net_lobby_tick() each frame from UI thread).
typedef bool (*NetSaveVerifierFn)(const char *path, uint8_t max_level_cap, bool is_snapshot, char err_out[160]);
void net_lobby_set_save_verifier(NetSaveVerifierFn fn);
void net_lobby_set_save_path(const char *path);
bool net_lobby_reverify_save(const char *save_path);
int  net_lobby_reverify_status(void); // 0=idle, 1=waiting for host OK, 2=host OK, -1=failed
void net_lobby_clear_reverify(void);
bool net_lobby_init(void);
void net_lobby_tick(void);
void net_lobby_shutdown(void);
bool net_lobby_ready(void);

// Discovery
int  net_lobby_get_lobbies(NetLobbyInfo *out, int cap);
void net_lobby_refresh(void);
bool net_lobby_is_refreshing(void);

// Hosting / joining / leaving
bool net_lobby_create(const char *lobby_id, const char *name, const char *host_name, uint32_t host_tid,
                      uint8_t type, uint8_t max_players, bool is_private, const char *password,
                      bool free_for_all, uint8_t mission_req, uint8_t level_cap,
                      bool enforce_stars, uint8_t star_req, bool chat_enabled, bool mic_enabled);
bool net_lobby_update(const char *name, uint8_t type, uint8_t max_players, bool is_private, const char *password,
                      bool free_for_all, uint8_t mission_req, uint8_t level_cap,
                      bool enforce_stars, uint8_t star_req, bool chat_enabled, bool mic_enabled);
void net_lobby_cancel_edit(void);
bool net_lobby_take_edit_prompt(void);
bool net_lobby_join(const NetLobbyInfo *target, const char *player_name, uint32_t player_tid, const char *password,
                    uint8_t mission_num, uint8_t max_pkmn_level, uint8_t star_rank,
                    bool save_valid, const uint8_t *party_check, uint8_t party_check_count);
bool net_lobby_has_joined(const char *lobby_id);
bool net_lobby_has_reported(const char *lobby_id);
bool net_lobby_report(const char *lobby_id, uint8_t reason_idx);
void net_lobby_leave(void);

// Active lobby queries
int  net_lobby_state(void);
const NetLobbyInfo *net_lobby_active_info(void);   // NULL unless HOSTING or JOINED
bool net_lobby_is_host(void);
int  net_lobby_get_players(NetLobbyPlayer *out, int cap);
// Returns the total peer count. Writes IDs only if the complete list fits.
int  net_lobby_world_uids(uint64_t *out, int cap);
bool net_lobby_make_host(int player_idx);
bool net_lobby_toggle_mic_mute(int player_idx);
bool net_lobby_is_mic_muted(uint64_t uid);
bool net_lobby_self_mic_muted(void);
bool net_lobby_kick(int player_idx);
bool net_lobby_ban(int player_idx);

// Encrypted chat (X25519 + XChaCha20-Poly1305 via Monocypher)
bool net_lobby_send_chat(const char *text);
int  net_lobby_get_chat(NetChatMsg *out, int cap);
uint32_t net_lobby_chat_seq(void);

// Per-player blocking (ignores public & private chat from blocked UID locally)
bool net_lobby_is_blocked(uint64_t uid);
void net_lobby_toggle_block(uint64_t uid, const char *name);

// Private 1-on-1 E2EE direct messages (host relays blindly, cannot read peer DMs)
bool net_lobby_open_dm(uint64_t peer_uid, const char *peer_name);
void net_lobby_close_dm(uint64_t peer_uid);
void net_lobby_mark_dm_read(uint64_t peer_uid);
int  net_lobby_get_dm_tabs(NetDmTab *out, int cap);
bool net_lobby_send_dm(uint64_t peer_uid, const char *text);
int  net_lobby_get_dm_chat(uint64_t peer_uid, NetChatMsg *out, int cap);

#define NET_WORLD_MAX 1144  // 1200-byte UDP payload including 8-byte header and 48-byte envelope
// Field sync kinds: 0 position, 1 outfit, 2 action/capability, 3 throw/party.
// Peers send directly to published endpoints. Relay until direct delivery is confirmed.
// V2 camera to host (recipient 0), W2 motion and W3 placements to one authenticated guest.
bool net_lobby_send_field(uint64_t recipient, const uint8_t *data, int len);
bool net_lobby_send_world(int kind, const uint8_t *data, int len);
int  net_lobby_self_gender(void);  // (-1 unknown, else 0/1 from KMyStatus in the last snapshot build)
int  net_lobby_recv_world(uint64_t *from, uint8_t *buf, int cap);

// Push-to-talk encrypted voice (libopus + SDL3; strictly disabled in Trade lobbies and when mic_enabled is false)
bool net_lobby_voice_allowed(void);
void net_lobby_send_voice(const uint8_t *opus_data, uint16_t len);

// Latest status notification / ban alert (consumed/read by UI)
const char *net_lobby_status(bool *is_error);
void net_lobby_clear_status(void);
bool net_lobby_take_banned_alert(void);

// CSPRNG 6-char lobby ID (out must hold 7 bytes); shared by the launcher and in-game Online tabs.
void net_lobby_new_id(char out[7]);

// Testing-only override: skips ONLY the snapshot trailer TID/name match when LARECOMP_TEMP_RANDOM_TEST_ID is 1.
void net_lobby_set_skip_trailer_id_check(bool skip);

#ifdef __cplusplus
}
#endif
