/**
 * test_network_transport.cpp — NetworkTransport integration + boundary tests.
 *
 * Regression: decode/drain used sizeof(Message) as the frame limit after
 * Message.data shrank to 4 KB, so any >4 KB bus payload killed the peer.
 *
 * ④ 第一刀负例：入站白名单/敏感 topic/帧头校验/连接上限，
 * 以及 discovery beacon 严格解析与 GOODBYE 绑定（伪造踢不掉节点）。
 */
#include "network_transport.h"
#include "message_bus.h"
#include "discovery_internal.h"
#include "serializer.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

static std::atomic<int> g_received{0};
static std::atomic<int> g_bad{0};
static std::atomic<int> g_raw_received{0};
static std::atomic<int> g_control_received{0};
static std::atomic<int> g_unbridged_received{0};

static void on_large(const Message* msg, void* user_data) {
    (void)user_data;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!msg || !data || msg->data_size != 10000) {
        g_bad.fetch_add(1);
        return;
    }
    for (uint32_t i = 0; i < msg->data_size; ++i) {
        if (data[i] != (uint8_t)('A' + (i % 26))) {
            g_bad.fetch_add(1);
            return;
        }
    }
    g_received.fetch_add(1);
}

static void count_cb(const Message* msg, void* user_data) {
    (void)msg;
    ((std::atomic<int>*)user_data)->fetch_add(1);
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); return 20; } \
} while (0)

static bool wait_until(const std::atomic<int>& v, int target, int ms) {
    for (int i = 0; i < ms / 10; ++i) {
        if (v.load() >= target) return true;
        usleep(10000);
    }
    return v.load() >= target;
}

static bool wait_stats(NetworkTransport* t, uint64_t NetTransportStats::*field,
                       uint64_t target, int ms) {
    for (int i = 0; i < ms / 10; ++i) {
        NetTransportStats st{};
        net_transport_get_stats(t, &st);
        if (st.*field >= target) return true;
        usleep(10000);
    }
    return false;
}

/* ── raw TCP 帧注入 ─────────────────────────────────────── */

static int raw_connect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* 构造一帧：Message 固定头 + payload，mutate 可篡改头字段 */
template <typename Mutate>
static std::string build_frame(const char* topic, const char* payload,
                               Mutate mutate) {
    Message head{};
    std::snprintf(head.topic, sizeof(head.topic), "%s", topic);
    std::snprintf(head.sender, sizeof(head.sender), "%s", "raw_attacker");
    head.type = MSG_TYPE_PUBLISH;
    head.data_size = (uint32_t)std::strlen(payload);
    head.endian_marker = ENDIAN_MARKER_LE;
    head.payload_kind = MSG_PAYLOAD_INLINE;
    mutate(head);
    uint32_t plen = (uint32_t)(offsetof(Message, data) + head.data_size);
    uint32_t net_len = htonl(plen);
    std::string frame;
    frame.append((const char*)&net_len, 4);
    frame.append((const char*)&head, offsetof(Message, data));
    frame.append(payload, head.data_size);
    return frame;
}

static bool send_all(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = send(fd, data.data() + sent, data.size() - sent,
                         MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

/* 服务器关连接后 recv 应返回 0（或错误） */
static bool conn_closed_by_server(int fd) {
    char buf[16];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    return n <= 0;
}

/* ── discovery beacon 构造（镜像线上格式）───────────────── */

static uint32_t test_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    return ~crc;
}

struct BeaconOpts {
    uint8_t ver = 1;
    uint8_t type = 0;              /* HELLO */
    const char* name = "peer1";
    uint32_t pid = 4242;
    uint8_t caps = CAP_PUBLISHER;
    std::vector<std::string> topics = {"sensor/lidar"};
    uint16_t port = 7700;
    bool topic_no_nul = false;
    bool name_no_nul = false;
    bool freq_nan = false;
    uint16_t tcount_override = 0;  /* 0 = 用 topics.size() */
};

static std::vector<uint8_t> build_beacon(const BeaconOpts& o) {
    std::vector<uint8_t> buf;
    auto append = [&](const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        buf.insert(buf.end(), b, b + n);
    };
    uint32_t magic = 0x43524944u;
    append(&magic, 4);
    buf.push_back(o.ver);
    buf.push_back(o.type);
    char name[DISC_NODE_NAME_LEN] = {};
    if (o.name_no_nul) std::memset(name, 'n', sizeof(name));
    else std::snprintf(name, sizeof(name), "%s", o.name);
    append(name, sizeof(name));
    append(&o.pid, 4);
    buf.push_back(o.caps);
    uint16_t tcount = o.tcount_override
        ? o.tcount_override : (uint16_t)o.topics.size();
    append(&tcount, 2);
    for (const auto& t : o.topics) {
        TopicAdvert ta{};
        if (o.topic_no_nul) std::memset(ta.topic, 't', sizeof(ta.topic));
        else std::snprintf(ta.topic, sizeof(ta.topic), "%s", t.c_str());
        ta.type_id = 0;
        ta.capabilities = CAP_PUBLISHER;
        ta.frequency_hz = o.freq_nan ? NAN : 10.0;
        append(&ta, sizeof(ta));
    }
    uint32_t ip = 0;
    append(&ip, 4);
    uint16_t wire_port = htons(o.port);
    append(&wire_port, 2);
    uint32_t crc = test_crc32(buf.data() + 4, buf.size() - 4);
    append(&crc, 4);
    return buf;
}

static std::atomic<int> g_joined{0};
static std::atomic<int> g_left{0};
static void topo_cb(const TopologyGraph*, const NodeInfo*, bool joined,
                    void*) {
    if (joined) g_joined.fetch_add(1);
    else g_left.fetch_add(1);
}

static bool peer_alive(DiscoveryManager* dm, const char* name) {
    TopologyGraph g;
    if (discovery_copy_topology(dm, &g) != 0) return false;
    for (uint32_t i = 0; i < g.node_count; i++)
        if (std::strcmp(g.nodes[i].name, name) == 0) return g.nodes[i].alive;
    return false;
}

int main(void) {
    MessageBus* bus_a = message_bus_create("net_test_a");
    MessageBus* bus_b = message_bus_create("net_test_b");
    if (!bus_a || !bus_b) return 1;

    NetworkTransport* a = net_transport_create("127.0.0.1", 17800, bus_a, nullptr);
    NetworkTransport* b = net_transport_create("127.0.0.1", 17801, bus_b, nullptr);
    if (!a || !b) return 2;

    /* 非法 bind 地址在 create 期拒绝；NULL 默认 loopback */
    CHECK(net_transport_create("999.1.1.1", 17802, bus_b, nullptr) == nullptr,
          "invalid bind addr accepted");
    CHECK(net_transport_create("127.0.0.1", 17802, nullptr, nullptr) == nullptr,
          "null bus accepted");

    if (net_transport_bridge_topic(a, "net/large") != 0) return 3;
    if (net_transport_allow_inbound_topic(b, "net/large") != 0) return 3;
    if (net_transport_allow_inbound_topic(b, "net/raw") != 0) return 3;
    /* control/cmd 即使桥接出站也不自动获得入站权 */
    if (net_transport_bridge_topic(b, "control/cmd") != 0) return 3;
    message_bus_subscribe(bus_b, "net/large", on_large, nullptr);
    message_bus_subscribe(bus_b, "net/raw", count_cb, &g_raw_received);
    message_bus_subscribe(bus_b, "control/cmd", count_cb, &g_control_received);
    message_bus_subscribe(bus_b, "sensor/unbridged", count_cb,
                          &g_unbridged_received);

    if (net_transport_start(a) != 0 || net_transport_start(b) != 0) return 4;
    if (net_transport_connect(a, "127.0.0.1", 17801) != 0) return 5;
    /* 重复 connect 去重：仍只有一条连接 */
    CHECK(net_transport_connect(a, "127.0.0.1", 17801) == 0,
          "duplicate connect not deduped");
    CHECK(net_transport_connect(a, "not-an-ip", 17801) != 0,
          "invalid connect host accepted");

    for (int i = 0; i < 200 && net_transport_connection_count(a) <= 0; ++i)
        usleep(10000);
    if (net_transport_connection_count(a) != 1) {
        std::fprintf(stderr, "expected exactly 1 TCP connection, got %d\n",
                     net_transport_connection_count(a));
        return 6;
    }

    /* 原回归：>4KB 白名单 topic 正常往返 */
    uint8_t* payload = (uint8_t*)malloc(10000);
    if (!payload) return 7;
    for (uint32_t i = 0; i < 10000; ++i) payload[i] = (uint8_t)('A' + (i % 26));
    int rc = message_bus_publish(bus_a, "net/large", "net_test", payload, 10000);
    free(payload);
    if (rc != 0) return 8;
    CHECK(wait_until(g_received, 1, 3000), "large payload not received");
    CHECK(g_bad.load() == 0, "large payload corrupted");

    /* ── 负例 1：任意 topic 注入被拒（未桥接 + 敏感）────── */
    int raw = raw_connect(17801);
    CHECK(raw >= 0, "raw connect failed");
    CHECK(send_all(raw, build_frame("sensor/unbridged", "x",
                                    [](Message&) {})),
          "raw send unbridged failed");
    CHECK(send_all(raw, build_frame("control/cmd", "evil",
                                    [](Message&) {})),
          "raw send control failed");
    CHECK(wait_stats(b, &NetTransportStats::msgs_rejected_topic, 2, 2000),
          "unbridged/sensitive injection not rejected+counted");
    usleep(200000);
    CHECK(g_unbridged_received.load() == 0, "unbridged topic injected!");
    CHECK(g_control_received.load() == 0, "control/cmd injected!");

    /* 白名单 topic 经 raw 连接正常投递（连接未被牵连关闭） */
    CHECK(send_all(raw, build_frame("net/raw", "hello", [](Message&) {})),
          "raw send whitelisted failed");
    CHECK(wait_until(g_raw_received, 1, 2000),
          "whitelisted raw frame not delivered");

    /* 敏感 topic 显式 allow 后放行 */
    CHECK(net_transport_allow_inbound_topic(b, "control/cmd") == 0,
          "allow control/cmd failed");
    CHECK(send_all(raw, build_frame("control/cmd", "ok", [](Message&) {})),
          "raw send allowed control failed");
    CHECK(wait_until(g_control_received, 1, 2000),
          "explicitly allowed control/cmd not delivered");
    close(raw);

    /* ── 负例 2：畸形帧头拒绝计数 + 断连 ────────────────── */
    NetTransportStats st0{};
    net_transport_get_stats(b, &st0);
    uint64_t frame_rejects = st0.msgs_rejected_frame;
    auto expect_frame_reject = [&](const std::string& frame,
                                   const char* what) -> bool {
        int fd = raw_connect(17801);
        if (fd < 0 || !send_all(fd, frame)) return false;
        bool closed = conn_closed_by_server(fd);
        close(fd);
        frame_rejects++;
        if (!wait_stats(b, &NetTransportStats::msgs_rejected_frame,
                        frame_rejects, 2000)) {
            std::fprintf(stderr, "FAIL: %s not counted\n", what);
            return false;
        }
        if (!closed) {
            std::fprintf(stderr, "FAIL: %s connection not closed\n", what);
            return false;
        }
        return true;
    };

    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) { h.endian_marker = 0x21; }),
              "BE endian marker"), "endian reject failed");
    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) {
                              h.payload_kind = MSG_PAYLOAD_SHM_REF;
                          }),
              "SHM_REF payload_kind"), "payload_kind reject failed");
    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) { h.type = MSG_TYPE_REQUEST; }),
              "REQUEST type"), "type reject failed");
    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) {
                              std::memset(h.topic, 'a', sizeof(h.topic));
                          }),
              "topic without NUL"), "topic NUL reject failed");
    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) { h.type_id = 0xDEADBEEF; }),
              "unregistered type_id"), "type_id reject failed");
    /* 超长帧长前缀 */
    {
        std::string frame;
        uint32_t net_len = htonl(0x00FFFFFFu);
        frame.append((const char*)&net_len, 4);
        frame.append(64, 'x');
        CHECK(expect_frame_reject(frame, "oversize frame length"),
              "oversize reject failed");
    }
    usleep(200000);
    CHECK(g_raw_received.load() == 1, "malformed frame delivered!");

    /* ── schema 兼容判定：注册类型 hash 不符拒绝、相符放行 ── */
    TypeRegistryEntry entry{};
    entry.type_id = 0xABCD1234u;
    entry.schema_version = 1;
    entry.struct_size = 4;
    std::snprintf(entry.type_name, sizeof(entry.type_name), "%s",
                  "NetBoundaryTest");
    entry.schema_hash = 0x11111111u;
    CHECK(serializer_register_type(&entry) == 0, "register type failed");
    CHECK(expect_frame_reject(
              build_frame("net/raw", "x",
                          [](Message& h) {
                              h.type_id = 0xABCD1234u;
                              h.schema_version = 1;
                              h.schema_hash = 0x22222222u;
                          }),
              "incompatible schema_hash"), "schema reject failed");
    raw = raw_connect(17801);
    CHECK(raw >= 0, "raw reconnect failed");
    CHECK(send_all(raw, build_frame("net/raw", "typed",
                                    [](Message& h) {
                                        h.type_id = 0xABCD1234u;
                                        h.schema_version = 1;
                                        h.schema_hash = 0x11111111u;
                                    })),
          "typed frame send failed");
    CHECK(wait_until(g_raw_received, 2, 2000),
          "compatible typed frame not delivered");
    close(raw);

    /* ── 负例 3：连接上限 ────────────────────────────────── */
    {
        std::vector<int> flood;
        for (int i = 0; i < NET_MAX_CONNECTIONS + 8; i++) {
            int fd = raw_connect(17801);
            if (fd >= 0) flood.push_back(fd);
        }
        CHECK(wait_stats(b, &NetTransportStats::connections_rejected, 1,
                         3000),
              "connection limit not enforced");
        usleep(300000);
        int count = net_transport_connection_count(b);
        CHECK(count <= NET_MAX_CONNECTIONS,
              "active connections exceed limit");
        for (int fd : flood) close(fd);
    }

    net_transport_stop(a);
    net_transport_stop(b);
    net_transport_destroy(a);
    net_transport_destroy(b);
    message_bus_destroy(bus_a);
    message_bus_destroy(bus_b);

    /* ── discovery 负例 ──────────────────────────────────── */
    DiscoveryManager* dm = discovery_create("net_boundary_test",
                                           CAP_PUBLISHER);
    CHECK(dm != nullptr, "discovery_create failed");
    discovery_set_change_callback(dm, topo_cb, nullptr);

    /* advertise 容量：32 个全收，第 33 个显式失败 */
    for (int i = 0; i < DISC_MAX_TOPICS_PER_NODE; i++) {
        char topic[64];
        std::snprintf(topic, sizeof(topic), "sensor/t%d", i);
        CHECK(discovery_advertise(dm, topic, 0, CAP_PUBLISHER, 1.0) == 0,
              "advertise within capacity failed");
    }
    CHECK(discovery_advertise(dm, "sensor/overflow", 0, CAP_PUBLISHER,
                              1.0) != 0,
          "advertise beyond capacity not rejected");

    struct sockaddr_in from{};
    from.sin_family = AF_INET;
    from.sin_port = htons(5500);
    inet_pton(AF_INET, "10.0.0.5", &from.sin_addr);

    /* 合法 HELLO 入拓扑，源 IP 以 recvaddr 为准 */
    auto hello = build_beacon(BeaconOpts{});
    discovery_handle_packet(dm, hello.data(), hello.size(), &from);
    CHECK(peer_alive(dm, "peer1"), "valid HELLO not in topology");
    CHECK(g_joined.load() == 1, "joined callback not fired once");
    /* HEARTBEAT 同节点不重复 joined */
    BeaconOpts hb; hb.type = 1;
    auto hb_pkt = build_beacon(hb);
    discovery_handle_packet(dm, hb_pkt.data(), hb_pkt.size(), &from);
    CHECK(g_joined.load() == 1, "heartbeat re-fired joined");

    /* 畸形包解析拒绝：截断（旧越界读 6 字节）、尾随、版本、
     * 类型、tcount 超限、topic/name 无 NUL、freq NaN */
    uint8_t mt; NodeInfo node;
    CHECK(discovery_deserialize_beacon(hello.data(), hello.size() - 6,
                                       &mt, &node) != 0,
          "truncated beacon (len-6) accepted");
    CHECK(discovery_deserialize_beacon(hello.data(), hello.size() - 1,
                                       &mt, &node) != 0,
          "truncated beacon (len-1) accepted");
    {
        auto trailing = hello;
        trailing.push_back(0);
        CHECK(discovery_deserialize_beacon(trailing.data(), trailing.size(),
                                           &mt, &node) != 0,
              "trailing-byte beacon accepted");
    }
    BeaconOpts bad;
    bad.ver = 2;
    auto pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0, "bad version accepted");
    bad = BeaconOpts{}; bad.type = 9;
    pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0, "bad type accepted");
    bad = BeaconOpts{}; bad.tcount_override = 33;
    pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0, "tcount 33 accepted");
    bad = BeaconOpts{}; bad.topic_no_nul = true;
    pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0,
          "topic without NUL accepted");
    bad = BeaconOpts{}; bad.name_no_nul = true;
    pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0,
          "name without NUL accepted");
    bad = BeaconOpts{}; bad.freq_nan = true;
    pkt = build_beacon(bad);
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) != 0, "NaN freq accepted");

    /* 32 topic beacon 容量算术：全量可解析 */
    BeaconOpts many;
    many.name = "peer_many";
    many.pid = 777;
    many.topics.clear();
    for (int i = 0; i < DISC_MAX_TOPICS_PER_NODE; i++) {
        char topic[64];
        std::snprintf(topic, sizeof(topic), "sensor/m%d", i);
        many.topics.emplace_back(topic);
    }
    pkt = build_beacon(many);
    CHECK(pkt.size() <= DISC_BEACON_MAX_SIZE, "32-topic beacon too big");
    CHECK(discovery_deserialize_beacon(pkt.data(), pkt.size(), &mt,
                                       &node) == 0 &&
          node.topic_count == DISC_MAX_TOPICS_PER_NODE,
          "32-topic beacon rejected");

    /* 伪造 GOODBYE 踢不掉：错 pid、错源 IP 都拒绝 */
    uint64_t rejected0 = discovery_rejected_packets(dm);
    BeaconOpts bye; bye.type = 2; bye.pid = 9999;
    pkt = build_beacon(bye);
    discovery_handle_packet(dm, pkt.data(), pkt.size(), &from);
    CHECK(peer_alive(dm, "peer1"), "forged GOODBYE (wrong pid) kicked peer");
    bye.pid = 4242;
    pkt = build_beacon(bye);
    struct sockaddr_in from_evil = from;
    inet_pton(AF_INET, "10.0.0.99", &from_evil.sin_addr);
    discovery_handle_packet(dm, pkt.data(), pkt.size(), &from_evil);
    CHECK(peer_alive(dm, "peer1"),
          "forged GOODBYE (wrong source IP) kicked peer");
    CHECK(discovery_rejected_packets(dm) >= rejected0 + 2,
          "forged GOODBYE not counted");
    /* 真 GOODBYE（name+pid+源 IP 全对）生效 */
    discovery_handle_packet(dm, pkt.data(), pkt.size(), &from);
    CHECK(!peer_alive(dm, "peer1"), "genuine GOODBYE ignored");
    CHECK(g_left.load() == 1, "left callback not fired");
    /* HEARTBEAT 使死节点复活并补触发 joined */
    discovery_handle_packet(dm, hb_pkt.data(), hb_pkt.size(), &from);
    CHECK(peer_alive(dm, "peer1"), "heartbeat did not revive peer");
    CHECK(g_joined.load() == 2, "revive did not fire joined");

    discovery_destroy(dm);

    std::printf("network transport boundary tests: PASS\n");
    return 0;
}
