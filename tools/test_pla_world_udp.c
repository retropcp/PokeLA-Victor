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
    static const int kinds[] = {0, 1, 2, 3, 3, 3, 3, 0, 3, 3, 3, 0, 3, 2, 0, 0, 3, 2, 0};
    static const int sizes[] = {636, 101, 121, 90, 10, 202, 636, 640, 640, 226, 640, 761, NET_WORLD_MAX,
                                2, 418, 539, 11, 2, 1061};
    enum { COUNT = sizeof kinds / sizeof kinds[0] };
    uint8_t data[COUNT][NET_WORLD_MAX] = {{'P','2'}, {'O','1'}, {'S','1'}, {'T','1'}, {'H','1'}, {'B','1'}, {'B','1'},
                                          {'P','2'}, {'B','2'}, {'B','3'}, {'B','3'}, {'P','2'}, {'B','3'},
                                          {'C','1'}, {'P','3'}, {'P','3'}, {'B','4'}, {'C','3'}, {'P','4'}};
    select_side(host, src);
    for (int i = 0; i < COUNT; i++) {
        if (sizes[i] > 2) data[i][sizes[i]-1] = 42 + i;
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

static int packet(net_sock_t sock, uint8_t *buf, struct sockaddr_in *from) {
    socklen_t flen = sizeof *from;
    for (uint64_t start = now_ms(); now_ms() - start < 500;) {
        int n = recvfrom(sock, (char *)buf, NET_MAX_PKT, 0, (struct sockaddr *)from, &flen);
        if (n >= 8) return n;
    }
    assert(false);
    return 0;
}

// Four UDP endpoints. Guest 2 reaches guest 3 directly, while guest 4
// has no published endpoint and must keep receiving the host's relay.
static void direct_routes(net_sock_t host, net_sock_t guest) {
    net_sock_t direct = loopback(&g.peers[1].addr);
    net_sock_t fallback = loopback(&g.peers[2].addr);
    for (int i = 0; i < 3; ++i) {
        HostPeer *hp = &g.peers[i];
        hp->active = hp->authed = true;
        hp->uid = 2+i;
        g.players[i+1].uid = hp->uid;
        if (i == 2) continue;
        g.players[i+1].addr_ip = hp->addr.sin_addr.s_addr;
        g.players[i+1].direct_port = ntohs(hp->addr.sin_port);
    }
    g.player_count = 4;
    g.players[1].is_self = true;
    uint8_t pos[41] = {'P','2'}, buf[NET_MAX_PKT], relay[NET_MAX_PKT];
    struct sockaddr_in src, via;
    // These datagrams must leave both unrelated sockets empty. The
    // position tests below also check their next datagram and source.
    uint8_t view[58] = {'V','2'}, wild[15+42*24] = {'W','2'};
    for (size_t i = 2; i < sizeof wild; ++i) wild[i] = (uint8_t)i;
    select_side(false, guest);
    assert(!net_lobby_send_field(3, wild, sizeof wild));
    assert(net_lobby_send_field(0, view, sizeof view));
    select_side(true, host);
    recv_loop(host, false);
    assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof view && buf[0] == 'V');
    assert(!net_lobby_send_field(88, wild, sizeof wild));
    assert(net_lobby_send_field(2, wild, sizeof wild));
    select_side(false, guest);
    recv_loop(guest, false);
    assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof wild && !memcmp(buf, wild, sizeof wild));
    wild[1] = '3'; // Full off-camera placement batch uses the same private route.
    select_side(true, host);
    assert(net_lobby_send_field(2, wild, sizeof wild));
    select_side(false, guest);
    recv_loop(guest, false);
    assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof wild && !memcmp(buf, wild, sizeof wild));
    for (int i=4; i<=6; i+=2) {
        view[1]=(uint8_t)('0'+i);
        int size=i==4 ? 34 : 54;
        assert(net_lobby_send_field(0,view,size));
        select_side(true,host);
        recv_loop(host,false);
        assert(net_lobby_recv_world(NULL,buf,sizeof buf)==size && !memcmp(buf,view,size));
        wild[1]=i==4 ? '3' : '2';
        size=i==4 ? 57 : 37;
        assert(net_lobby_send_field(2,wild,size));
        select_side(false,guest);
        recv_loop(guest,false);
        assert(net_lobby_recv_world(NULL,buf,sizeof buf)==size && !memcmp(buf,wild,size));
    }
    // A guest sending placement data over the broadcast path has no authority.
    assert(net_lobby_send_world(3, wild, sizeof wild));
    select_side(true, host);
    recv_loop(host, false);
    select_side(false, direct);
    g.instance_id = 3;
    recv_loop(direct, false);
    assert(!net_lobby_recv_world(NULL, buf, sizeof buf));
    for (int step = 0; step < 3; ++step) {
        select_side(false, guest);
        pos[2] = step;
        assert(net_lobby_send_world(0, pos, sizeof pos));
        select_side(true, host);
        recv_loop(host, false);
        assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof pos);
        assert(packet(fallback, buf, &via) == 56 + sizeof pos && via.sin_port == g.host_addr.sin_port);
        assert(packet(direct, buf, &src) == 56 + sizeof pos && src.sin_port == g.peers[0].addr.sin_port);
        if (step == 1) {
            // With the confirmed route there must be no second datagram.
            socklen_t flen = sizeof via;
            assert(recvfrom(direct, (char *)relay, sizeof relay, 0, (struct sockaddr *)&via, &flen) < 0);
            g.peers[1].direct_from[0].until = now_ms(); // simulate timeout
            continue;
        }
        assert(packet(direct, relay, &via) == 56 + sizeof pos && via.sin_port == g.host_addr.sin_port);
        select_side(false, direct);
        g.instance_id = 3;
        if (step == 2) {
            // The route expired. Now let the direct copy win the race.
            g.world_report_ms[1] = 0;
            handle_direct_pkt(&src, buf[5], buf+8, get_u16(buf+6));
            handle_direct_pkt(&via, relay[5], relay+8, get_u16(relay+6));
            assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof pos);
            assert(!net_lobby_recv_world(NULL, buf, sizeof buf));
            select_side(true, host);
            recv_loop(host, false);
            assert(g.peers[1].direct_from[0].until > now_ms());
            break;
        }
        // Deliver the authenticated relay first. A corrupt direct copy
        // must neither confirm the path nor consume another queue entry.
        handle_direct_pkt(&via, relay[5], relay+8, get_u16(relay+6));
        buf[40] ^= 1;
        handle_direct_pkt(&src, buf[5], buf+8, get_u16(buf+6));
        assert(!g.world_report_ms[1]);
        buf[40] ^= 1;
        handle_direct_pkt(&src, buf[5], buf+8, get_u16(buf+6));
        assert(g.world_report_ms[1]);
        assert(net_lobby_recv_world(NULL, buf, sizeof buf) == sizeof pos);
        assert(!net_lobby_recv_world(NULL, buf, sizeof buf));
        select_side(true, host);
        assert(packet(host, buf, &src) == 64 && buf[5] == MSG_WORLD_DIRECT);
        handle_direct_pkt(&src, buf[5], buf+8, 56);
        assert(g.peers[1].direct_from[0].until > now_ms());
        assert(!g.peers[0].direct_from[1].until && !g.peers[2].direct_from[0].until);
        g.peers[1].direct_from[0].until = 0;
        handle_direct_pkt(&src, buf[5], buf+8, 56);
        assert(!g.peers[1].direct_from[0].until); // stale receipt
        g.peers[1].direct_from[0].until = now_ms() + WORLD_RELAY_TIMEOUT_MS;
    }
    // One targeted observation and one effect. Guest 3 receives one
    // direct copy. The host is included only in the first audience.
    for (int step=0; step<2; ++step) {
        select_side(false,guest);
        uint8_t action[54+17]={'A','6'};
        action[0]=step ? 'M' : 'A';
        put_u64(action+54,3);
        put_u64(action+62,step ? 4 : 1);
        action[70]=2;
        assert(!world_for_peer(action,3,3));
        assert(net_lobby_send_world(3,action,sizeof action));
        select_side(true,host);
        recv_loop(host,false);
        assert(net_lobby_recv_world(NULL,buf,sizeof buf)==(step ? 0 : 54));
        assert(packet(direct,buf,&src)==56+sizeof action && src.sin_port==g.peers[0].addr.sin_port);
        select_side(false,direct);
        g.instance_id=3;
        handle_direct_pkt(&src,buf[5],buf+8,get_u16(buf+6));
        assert(net_lobby_recv_world(NULL,buf,sizeof buf)==54 && !memcmp(buf,action,54));
        socklen_t flen=sizeof via;
        assert(recvfrom(direct,(char *)buf,sizeof buf,0,(struct sockaddr *)&via,&flen)<0);
        if (!step) assert(recvfrom(fallback,(char *)buf,sizeof buf,0,(struct sockaddr *)&via,&flen)<0);
        else assert(packet(fallback,buf,&via)==56+sizeof action && via.sin_port==g.host_addr.sin_port);
    }
    // Measure a direct peer and a relay-only peer. Each endpoint shares
    // this test process, so switch the local UID as each socket is pumped.
    select_side(false, guest);
    uint64_t ids[3] = {0};
    publish_world_uids();
    assert(net_lobby_world_uids(ids, 2) == 3 && !ids[0]);
    assert(net_lobby_world_uids(ids, 3) == 3 && ids[0] == 1 && ids[1] == 3 && ids[2] == 4);
    ping_tick(now_ms());
    assert(latency[0].pending && latency[2].pending && latency[3].pending);
    select_side(true, host);
    recv_loop(host, false);
    select_side(false, fallback);
    g.instance_id = 4;
    latency[1].replied = 0; // each simulated recipient has its own echo limiter
    recv_loop(fallback, false);
    select_side(true, host);
    recv_loop(host, false);
    select_side(false, direct);
    g.instance_id = 3;
    latency[1].replied = 0;
    recv_loop(direct, false);
    select_side(false, guest);
    recv_loop(guest, false);
    NetLobbyPlayer roster[4];
    assert(net_lobby_get_players(roster, 4) == 4);
    assert(roster[0].ping_ms >= 0 && roster[2].ping_ms >= 0 && roster[3].ping_ms >= 0);
    assert(!latency[0].pending && !latency[2].pending && !latency[3].pending);
    assert(!latency[2].relay && latency[3].relay);
    g.players[2].uid = 22;
    net_lobby_get_players(roster, 4);
    assert(roster[2].ping_ms == -1);
    world_queue_reset();
    net_lobby_get_players(roster, 4);
    assert(roster[0].ping_ms == -1 && roster[3].ping_ms == -1);
    net_close(direct);
    net_close(fallback);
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
    direct_routes(host, guest);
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
