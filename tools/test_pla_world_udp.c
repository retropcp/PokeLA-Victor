// Standalone loopback test for the lobby's world datagrams. No discovery, account,
// game files or external connections. Compile with monocypher.c and -lws2_32 on Windows.
#include "../runtime/net_lobby.c"
#include <assert.h>

void net_voice_set_send_fn(NetVoiceSendFn fn) { (void)fn; }
void net_voice_tick(void) {}
void net_voice_stop(void) {}
void net_voice_on_packet(uint64_t uid, const uint8_t *data, uint16_t len) {
    (void)uid; (void)data; (void)len;
    assert(false);
}

static net_sock_t loopback(struct sockaddr_in *addr) {
    net_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(s != NET_INVALID_SOCK);
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof *addr;
    assert(bind(s, (struct sockaddr *)addr, n) == 0);
    assert(getsockname(s, (struct sockaddr *)addr, &n) == 0);
    set_nonblock(s);
    return s;
}

static void select_side(bool host, net_sock_t sock) {
    g.state = host ? NET_STATE_HOSTING : NET_STATE_JOINED;
    g.instance_id = host ? 1 : 2;
    g.direct_sock = sock;
}

static void burst(bool host, net_sock_t src, net_sock_t dst) {
    static const int sizes[] = {636, 101, 121};
    uint8_t data[3][NET_WORLD_MAX] = {{'P','2'}, {'O','1'}, {'S','1'}};
    select_side(host, src);
    for (int i = 0; i < 3; i++) {
        data[i][sizes[i]-1] = 42 + i;
        assert(net_lobby_send_world(i, data[i], sizes[i]));
    }
    select_side(!host, dst);
    uint8_t buf[NET_WORLD_MAX];
    uint64_t sender;
    int count = 0;
    for (uint64_t start = now_ms(); now_ms() - start < 1000 && count < 3;) {
        recv_loop(dst, false);
        int n = net_lobby_recv_world(&sender, buf, sizeof buf);
        if (!n) continue;
        assert(sender == (host ? 1 : 2));
        assert(n == sizes[count] && memcmp(buf, data[count], n) == 0);
        count++;
    }
    assert(count == 3);
    assert(net_lobby_recv_world(&sender, buf, sizeof buf) == 0);
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    net_sock_t host = loopback(&g.host_addr);
    net_sock_t guest = loopback(&g.peers[0].addr);
    g.peers[0].uid = 2;
    g.peers[0].active = g.peers[0].authed = true;
    g.players[0].uid = 1;
    g.players[0].is_host = true;
    g.player_count = 1;
    memcpy(g.active.id, "TEST01", 6);
    random_bytes(g.room_key, sizeof g.room_key);
    burst(true, host, guest);
    burst(false, guest, host);
    uint8_t data[] = {'P','2'};
    g.active.type = 2;
    assert(!net_lobby_send_world(0, data, sizeof data));
    world_queue_push(2, data, sizeof data);
    world_queue_reset();
    assert(net_lobby_recv_world(NULL, data, sizeof data) == 0);
    net_close(host);
    net_close(guest);
#ifdef _WIN32
    WSACleanup();
#endif
    puts("PLA world UDP loopback passed");
}
