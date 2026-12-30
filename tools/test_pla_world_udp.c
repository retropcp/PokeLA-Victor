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
    static const int kinds[] = {0, 1, 2, 3, 3, 3, 3, 0, 3, 3, 3, 0, 3};
    static const int sizes[] = {636, 101, 121, 90, 10, 202, 636, 640, 640, 226, 640, 761, NET_WORLD_MAX};
    enum { COUNT = sizeof kinds / sizeof kinds[0] };
    uint8_t data[COUNT][NET_WORLD_MAX] = {{'P','2'}, {'O','1'}, {'S','1'}, {'T','1'}, {'H','1'}, {'B','1'}, {'B','1'},
                                          {'P','2'}, {'B','2'}, {'B','3'}, {'B','3'}, {'P','2'}, {'B','3'}};
    select_side(host, src);
    for (int i = 0; i < COUNT; i++) {
        data[i][sizes[i]-1] = 42 + i;
        assert(net_lobby_send_world(kinds[i], data[i], sizes[i]));
    }
    assert(!net_lobby_send_world(4, data[0], 2));
    select_side(!host, dst);
    uint8_t buf[NET_WORLD_MAX];
    uint64_t sender;
    int count = 0;
    for (uint64_t start = now_ms(); now_ms() - start < 1000 && count < COUNT;) {
        recv_loop(dst, false);
        int n = net_lobby_recv_world(&sender, buf, sizeof buf);
        if (!n) continue;
        assert(sender == (host ? 1 : 2));
        assert(n == sizes[count] && memcmp(buf, data[count], n) == 0);
        count++;
    }
    assert(count == COUNT);
    assert(net_lobby_recv_world(&sender, buf, sizeof buf) == 0);
}

// Exercise the full item IDs in a randomized test pouch, including the
// Feather, Wing and Jet Balls. Keep this below the per-peer packet limit.
static void item_pairs(bool host, net_sock_t src, net_sock_t dst) {
    static const uint16_t ids[] = {
        1710, 1711, 1712, 1713, 1746, 1747, 1748, 1749, 1750,
        155, 158, 1632, 1633, 1634, 1635, 1636, 1684, 1688, 1689,
        1690, 1716, 1717, 1724, 1725, 1726, 1727, 1728
    };
    for (size_t i = 0; i < sizeof ids / sizeof *ids; ++i) {
        uint8_t held[10] = {'H', '1', 0, 0, 1, 0, 42};
        uint8_t thrown[90] = {'T', '1', 0, 0, 0, 0, 42};
        memcpy(held + 2, ids + i, 2);
        memcpy(thrown + 2, ids + i, 2);
        select_side(host, src);
        assert(net_lobby_send_world(3, held, sizeof held));
        assert(net_lobby_send_world(3, thrown, sizeof thrown));
        select_side(!host, dst);
        int count = 0;
        for (uint64_t start = now_ms(); count < 2 && now_ms() - start < 1000;) {
            uint8_t buf[NET_WORLD_MAX];
            uint64_t sender;
            recv_loop(dst, false);
            int n = net_lobby_recv_world(&sender, buf, sizeof buf);
            if (!n) continue;
            assert(sender == (host ? 1 : 2));
            if (!count) assert(n == sizeof held && !memcmp(buf, held, sizeof held));
            else assert(n == sizeof thrown && !memcmp(buf, thrown, sizeof thrown));
            ++count;
        }
        assert(count == 2);
    }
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
    item_pairs(true, host, guest);
    item_pairs(false, guest, host);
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
