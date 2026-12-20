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
#include "transport.h"
#include "../src/cpp/net_auth.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <functional>
#include <utility>
#include <exception>
#include <thread>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>

static std::atomic<int> g_received{0};
static std::atomic<int> g_bad{0};
static std::atomic<int> g_raw_received{0};
static std::atomic<int> g_control_received{0};
static std::atomic<int> g_unbridged_received{0};
static std::atomic<int> g_typed_id_seen{0};
static std::atomic<int> g_graph_is_copy{0};
static DiscoveryManager* g_dm_for_cb = nullptr;

static void on_raw(const Message* msg, void* user_data) {
    if (msg && msg->type_id != 0)
        g_typed_id_seen.store((int)msg->type_id);
    ((std::atomic<int>*)user_data)->fetch_add(1);
}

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

/* 伪造退订负例用：与 count_cb 不同的回调身份 */
static void count_cb_other(const Message* msg, void* user_data) {
    (void)msg;
    ((std::atomic<int>*)user_data)->fetch_add(1);
}

/* ── CHECK 失败显式传播到进程退出码 ─────────────────────────
 * 旧口径：CHECK 失败直接 return 20 跳出 main，跳过全部清理
 * （transport/bus/线程泄漏进 exit，ASAN/LSan 下退出码被泄漏
 * 报告改写），且日志只有 msg、无文件行号与条件，上层分不清
 * 是哪条检查失败、还是进程崩溃。
 * 新口径：CHECK 失败打 file:line:cond:msg 后抛 CheckFailure，
 * 由 main 统一捕获并以约定码退出。全部段落的长命资源
 * （transport/bus/discovery/socket/线程/env）在创建后立即挂
 * RAII ScopeGuard：正常路径在原手动清理点 guard.run()（顺序
 * 与原手动清理一致），CHECK 抛异常或 setup 提前 return 时
 * 栈展开按声明逆序自动清理，不泄漏、不重复销毁，joinable
 * 线程也不会析构 terminate。退出码约定：0=PASS，
 * 1..8=setup 失败（见 run_network_tests），20=CHECK 失败，
 * 21=未捕获 std::exception，22=未知异常；崩溃仍是信号终止，
 * 与上述可区分。 */
struct CheckFailure {
    int exit_code;
};

struct ScopeGuard {
    std::function<void()> fn_;
    bool active_ = true;
    explicit ScopeGuard(std::function<void()> fn) : fn_(std::move(fn)) {}
    ScopeGuard(ScopeGuard&& other) noexcept
        : fn_(std::move(other.fn_)), active_(other.active_) {
        other.active_ = false;
    }
    ScopeGuard& operator=(ScopeGuard&& other) noexcept {
        if (this != &other) {
            run_noexcept();  /* 换绑新资源前先清旧的 */
            fn_ = std::move(other.fn_);
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;
    ~ScopeGuard() { run_noexcept(); }
    /* 正常路径在原手动清理点调用：恰好执行一次 */
    void run() {
        if (active_) {
            active_ = false;
            fn_();
        }
    }
    void run_noexcept() noexcept {
        if (active_) {
            active_ = false;
            try {
                fn_();
            } catch (...) {
                /* 清理失败不掩盖原始 CHECK 失败退出码 */
            }
        }
    }
};

/* destroy 均为 nullptr 安全（实现已核），create 失败也可先挂守卫 */
static ScopeGuard guard_destroy(MessageBus* p) {
    return ScopeGuard([p] { message_bus_destroy(p); });
}
static ScopeGuard guard_destroy(NetworkTransport* p) {
    return ScopeGuard([p] { net_transport_destroy(p); });
}
static ScopeGuard guard_destroy(DiscoveryManager* p) {
    return ScopeGuard([p] { discovery_destroy(p); });
}
static ScopeGuard guard_destroy(Transport* p) {
    return ScopeGuard([p] { transport_destroy(p); });
}
static ScopeGuard guard_close(int fd) {
    return ScopeGuard([fd] { if (fd >= 0) close(fd); });
}
/* 数组须先初始化为 -1：填充中途 CHECK 失败只关已建的 fd */
template <size_t N>
static ScopeGuard guard_close(int (&fds)[N]) {
    return ScopeGuard([&fds] {
        for (int fd : fds) if (fd >= 0) close(fd);
    });
}
static ScopeGuard guard_close(std::vector<int>& fds) {
    return ScopeGuard([&fds] {
        for (int fd : fds) if (fd >= 0) close(fd);
    });
}
static ScopeGuard guard_join(std::thread& th) {
    return ScopeGuard([&th] { if (th.joinable()) th.join(); });
}
static ScopeGuard guard_join(std::vector<std::thread>& ths) {
    return ScopeGuard([&ths] {
        for (auto& th : ths) if (th.joinable()) th.join();
    });
}
static ScopeGuard guard_unsetenv(const char* name) {
    return ScopeGuard([name] { unsetenv(name); });
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s [check: %s]\n", \
                     __FILE__, __LINE__, msg, #cond); \
        std::fflush(stderr); \
        throw CheckFailure{20}; \
    } \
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
    /* R13 签名构造：ver=2 时按线上格式追加
     * boot_id/seq/HMAC。psk 为空则尾部全零（伪造形态）；
     * sign_raw_psk 用 PSK 原文直签（域分离负例）。 */
    const char* psk = nullptr;
    uint64_t boot_id = 0x1122334455667788ULL;
    uint64_t seq = 1;
    bool sign_raw_psk = false;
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
    if (o.ver == 2) {
        auto append_be64 = [&](uint64_t v) {
            for (int i = 7; i >= 0; i--)
                buf.push_back((uint8_t)(v >> (i * 8)));
        };
        append_be64(o.boot_id);
        append_be64(o.seq);
        uint8_t mac[32] = {};
        if (o.psk) {
            uint8_t key[32];
            if (o.sign_raw_psk) {
                std::memset(key, 0, sizeof(key));
                std::memcpy(key, o.psk,
                            std::strlen(o.psk) < sizeof(key)
                                ? std::strlen(o.psk) : sizeof(key));
                kun_net_auth::hmac_sha256(key, std::strlen(o.psk),
                                          buf.data(), buf.size(),
                                          mac);
            } else {
                /* 镜像线上口径：域分离子钥 + 域串前缀 */
                kun_net_auth::hmac_sha256(
                    (const uint8_t*)o.psk, std::strlen(o.psk),
                    (const uint8_t*)"kun-disc-auth-v1/key",
                    sizeof("kun-disc-auth-v1/key") - 1, key);
                std::vector<uint8_t> msg;
                const char* dom = "kun-disc-auth-v1/beacon";
                msg.insert(msg.end(), dom,
                           dom + sizeof("kun-disc-auth-v1/beacon"));
                msg.insert(msg.end(), buf.begin(), buf.end());
                kun_net_auth::hmac_sha256(key, sizeof(key),
                                          msg.data(), msg.size(),
                                          mac);
            }
        }
        append(mac, sizeof(mac));
    }
    return buf;
}

static std::atomic<int> g_joined{0};
static std::atomic<int> g_left{0};
static void topo_cb(const TopologyGraph* graph, const NodeInfo*,
                    bool joined, void*) {
    /* graph 必须是副本，不是内部拓扑裸指针（R2） */
    if (g_dm_for_cb && graph != discovery_get_topology(g_dm_for_cb))
        g_graph_is_copy.fetch_add(1);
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

static int run_network_tests(void) {
    MessageBus* bus_a = message_bus_create("net_test_a");
    ScopeGuard bus_a_guard = guard_destroy(bus_a);
    MessageBus* bus_b = message_bus_create("net_test_b");
    ScopeGuard bus_b_guard = guard_destroy(bus_b);
    if (!bus_a || !bus_b) return 1;

    NetworkTransport* a = net_transport_create("127.0.0.1", 17800, bus_a, nullptr);
    ScopeGuard a_guard = guard_destroy(a);
    NetworkTransport* b = net_transport_create("127.0.0.1", 17801, bus_b, nullptr);
    ScopeGuard b_guard = guard_destroy(b);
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
    message_bus_subscribe(bus_b, "net/raw", on_raw, &g_raw_received);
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
    ScopeGuard raw_guard = guard_close(raw);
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
    raw_guard.run();

    /* ── 负例 2：畸形帧头拒绝计数 + 断连 ────────────────── */
    NetTransportStats st0{};
    net_transport_get_stats(b, &st0);
    uint64_t frame_rejects = st0.msgs_rejected_frame;
    auto expect_frame_reject = [&](const std::string& frame,
                                   const char* what) -> bool {
        int fd = raw_connect(17801);
        ScopeGuard fd_guard = guard_close(fd);
        if (fd < 0 || !send_all(fd, frame)) return false;
        bool closed = conn_closed_by_server(fd);
        fd_guard.run();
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
    raw_guard = guard_close(raw);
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
    /* typed 身份保真：下游看到 type_id，不降 raw（R2） */
    CHECK(g_typed_id_seen.load() == (int)0xABCD1234u,
          "typed identity dropped on inbound publish");
    raw_guard.run();

    /* ── 负例 3：连接上限 ────────────────────────────────── */
    {
        std::vector<int> flood;
        ScopeGuard flood_guard = guard_close(flood);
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
        flood_guard.run();
    }

    net_transport_stop(a);
    net_transport_stop(b);
    a_guard.run();
    b_guard.run();
    bus_a_guard.run();
    bus_b_guard.run();

    /* ── discovery 负例 ──────────────────────────────────── */
    DiscoveryManager* dm = discovery_create("net_boundary_test",
                                           CAP_PUBLISHER);
    ScopeGuard dm_guard([dm] {
        discovery_destroy(dm);
        if (g_dm_for_cb == dm) g_dm_for_cb = nullptr;
    });
    CHECK(dm != nullptr, "discovery_create failed");
    g_dm_for_cb = dm;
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
    bad.ver = 3;  /* R13: v2 是合法签名版，坏版本改 3 */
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
    /* 伪造 GOODBYE 错 unicast_port 同样踢不掉（R4 补绑端口） */
    BeaconOpts bye_port; bye_port.type = 2; bye_port.port = 9998;
    auto bye_port_pkt = build_beacon(bye_port);
    discovery_handle_packet(dm, bye_port_pkt.data(),
                            bye_port_pkt.size(), &from);
    CHECK(peer_alive(dm, "peer1"),
          "forged GOODBYE (wrong port) kicked peer");
    /* 真 GOODBYE（name+pid+源 IP+端口全对）生效 */
    discovery_handle_packet(dm, pkt.data(), pkt.size(), &from);
    CHECK(!peer_alive(dm, "peer1"), "genuine GOODBYE ignored");
    CHECK(g_left.load() == 1, "left callback not fired");
    /* HEARTBEAT 使死节点复活并补触发 joined */
    discovery_handle_packet(dm, hb_pkt.data(), hb_pkt.size(), &from);
    CHECK(peer_alive(dm, "peer1"), "heartbeat did not revive peer");
    CHECK(g_joined.load() == 2, "revive did not fire joined");

    CHECK(g_graph_is_copy.load() >= 1,
          "topology callback graph is not a copy");

    /* ── R2: HELLO 劫持存活节点被拒 ─────────────────────── */
    {
        uint64_t rej0 = discovery_rejected_packets(dm);
        BeaconOpts hijack; hijack.type = 0; hijack.port = 9999;
        auto hpkt = build_beacon(hijack);  /* 同 name+pid */
        struct sockaddr_in from_hijack = from;
        inet_pton(AF_INET, "10.0.0.99", &from_hijack.sin_addr);
        discovery_handle_packet(dm, hpkt.data(), hpkt.size(),
                                &from_hijack);
        TopologyGraph g;
        CHECK(discovery_copy_topology(dm, &g) == 0, "copy topo failed");
        bool ip_kept = false, port_kept = false;
        for (uint32_t i = 0; i < g.node_count; i++) {
            if (std::strcmp(g.nodes[i].name, "peer1") == 0) {
                struct in_addr expect;
                inet_pton(AF_INET, "10.0.0.5", &expect);
                ip_kept = g.nodes[i].ipv4_address == expect.s_addr;
                port_kept = g.nodes[i].unicast_port == 7700;
            }
        }
        CHECK(ip_kept && port_kept,
              "HELLO hijack overwrote alive node ip/port");
        CHECK(discovery_rejected_packets(dm) >= rej0 + 1,
              "HELLO hijack not counted");
        CHECK(peer_alive(dm, "peer1"), "hijack killed peer");
    }

    /* ── R3: 存活期同 IP 异端口变更被拒，死亡复活才接受 ─── */
    {
        uint64_t rej0 = discovery_rejected_packets(dm);
        int joined0 = g_joined.load();
        BeaconOpts portchg; portchg.type = 1; portchg.port = 9999;
        auto ppkt = build_beacon(portchg);  /* 同 name+pid+源 IP */
        discovery_handle_packet(dm, ppkt.data(), ppkt.size(), &from);
        TopologyGraph g;
        CHECK(discovery_copy_topology(dm, &g) == 0, "copy topo failed");
        bool port_kept = false;
        for (uint32_t i = 0; i < g.node_count; i++)
            if (std::strcmp(g.nodes[i].name, "peer1") == 0)
                port_kept = g.nodes[i].unicast_port == 7700;
        CHECK(port_kept, "alive node port overwritten by same-IP beacon");
        CHECK(discovery_rejected_packets(dm) >= rej0 + 1,
              "port change not counted as rejected");
        CHECK(g_joined.load() == joined0, "port change re-fired joined");
        /* 真 GOODBYE 后以新端口复活：接受并更新端口 */
        BeaconOpts bye2; bye2.type = 2;
        auto bpkt = build_beacon(bye2);
        discovery_handle_packet(dm, bpkt.data(), bpkt.size(), &from);
        CHECK(!peer_alive(dm, "peer1"), "genuine GOODBYE ignored (R3)");
        BeaconOpts revive; revive.type = 1; revive.port = 9999;
        auto rpkt = build_beacon(revive);
        discovery_handle_packet(dm, rpkt.data(), rpkt.size(), &from);
        CHECK(peer_alive(dm, "peer1"), "revive with new port rejected");
        CHECK(discovery_copy_topology(dm, &g) == 0, "copy topo failed");
        bool port_new = false;
        for (uint32_t i = 0; i < g.node_count; i++)
            if (std::strcmp(g.nodes[i].name, "peer1") == 0)
                port_new = g.nodes[i].unicast_port == 9999;
        CHECK(port_new, "revived node port not updated");
    }

    /* ── R2: QUERY/HELLO per-source 限速 ─────────────────── */
    {
        uint64_t rl0 = discovery_rate_limited_packets(dm);
        BeaconOpts q; q.type = 3; q.name = "querier"; q.pid = 555;
        auto qpkt = build_beacon(q);
        struct sockaddr_in from_q = from;
        inet_pton(AF_INET, "10.0.0.7", &from_q.sin_addr);
        for (int i = 0; i < 12; i++)
            discovery_handle_packet(dm, qpkt.data(), qpkt.size(), &from_q);
        CHECK(discovery_rate_limited_packets(dm) >= rl0 + 7,
              "QUERY replies not rate limited");
    }

    dm_guard.run();

    /* ── R2: 方向分离 + 引用计数 + remap + legacy ────────── */
    {
        MessageBus* bus_c = message_bus_create("net_test_c");
        ScopeGuard bus_c_guard = guard_destroy(bus_c);
        CHECK(bus_c != nullptr, "bus_c failed");
        NetworkTransport* c =
            net_transport_create("127.0.0.1", 17803, bus_c, nullptr);
        ScopeGuard c_guard = guard_destroy(c);
        CHECK(c != nullptr, "transport c failed");
        std::atomic<int> bridged_rx{0}, remap_rx{0}, ctrl_rx{0};
        /* 只 bridge 出站，不 allow 入站 */
        CHECK(net_transport_bridge_topic(c, "sensor/bridged") == 0,
              "bridge failed");
        message_bus_subscribe(bus_c, "sensor/bridged", count_cb,
                              &bridged_rx);
        message_bus_subscribe(bus_c, "control/cmd", count_cb, &ctrl_rx);
        /* remap: net/src -> control/cmd，只 allow 原 topic */
        CHECK(message_bus_add_remap(bus_c, "net/src", "control/cmd") == 0,
              "add remap failed");
        CHECK(net_transport_allow_inbound_topic(c, "net/src") == 0,
              "allow net/src failed");
        CHECK(net_transport_start(c) == 0, "start c failed");

        int fd = raw_connect(17803);
        ScopeGuard fd_guard = guard_close(fd);
        CHECK(fd >= 0, "raw connect c failed");
        CHECK(send_all(fd, build_frame("sensor/bridged", "x",
                                       [](Message&) {})),
              "send bridged failed");
        CHECK(send_all(fd, build_frame("net/src", "evil",
                                       [](Message&) {})),
              "send remap failed");
        CHECK(wait_stats(c, &NetTransportStats::msgs_rejected_topic, 2,
                         2000),
              "bridge-only/remap injection not rejected");
        usleep(200000);
        CHECK(bridged_rx.load() == 0,
              "outbound bridge granted inbound (direction conflation)");
        CHECK(ctrl_rx.load() == 0, "remap bypassed sensitive gate");

        /* 引用计数：allow 两次、disallow 一次仍放行，再 disallow 拒绝 */
        CHECK(net_transport_allow_inbound_topic(c, "net/ref") == 0, "allow1");
        CHECK(net_transport_allow_inbound_topic(c, "net/ref") == 0, "allow2");
        message_bus_subscribe(bus_c, "net/ref", count_cb, &remap_rx);
        CHECK(net_transport_disallow_inbound_topic(c, "net/ref") == 0,
              "disallow1");
        CHECK(send_all(fd, build_frame("net/ref", "a", [](Message&) {})),
              "send ref a failed");
        CHECK(wait_until(remap_rx, 1, 2000),
              "refcounted allow dropped early");
        CHECK(net_transport_disallow_inbound_topic(c, "net/ref") == 0,
              "disallow2");
        CHECK(send_all(fd, build_frame("net/ref", "b", [](Message&) {})),
              "send ref b failed");
        CHECK(wait_stats(c, &NetTransportStats::msgs_rejected_topic, 3,
                         2000),
              "allow not revoked at refcount zero");
        usleep(200000);
        CHECK(remap_rx.load() == 1, "frame delivered after disallow");

        /* legacy 尾随垃圾拒绝、零填充放行 */
        CHECK(net_transport_allow_inbound_topic(c, "net/legacy") == 0,
              "allow legacy");
        std::atomic<int> legacy_rx{0};
        message_bus_subscribe(bus_c, "net/legacy", count_cb, &legacy_rx);
        auto build_legacy = [](bool garbage) {
            Message head{};
            std::snprintf(head.topic, sizeof(head.topic), "%s",
                          "net/legacy");
            std::snprintf(head.sender, sizeof(head.sender), "%s", "old");
            head.type = MSG_TYPE_PUBLISH;
            head.data_size = 2;
            head.endian_marker = ENDIAN_MARKER_LE;
            head.payload_kind = MSG_PAYLOAD_INLINE;
            std::string frame;
            uint32_t net_len = htonl((uint32_t)sizeof(Message));
            frame.append((const char*)&net_len, 4);
            std::string body(sizeof(Message), '\0');
            std::memcpy(&body[0], &head, offsetof(Message, data));
            body[offsetof(Message, data)] = 'h';
            body[offsetof(Message, data) + 1] = 'i';
            if (garbage) body[sizeof(Message) - 1] = 'X';
            frame += body;
            return frame;
        };
        NetTransportStats lst{};
        net_transport_get_stats(c, &lst);
        int fd2 = raw_connect(17803);
        ScopeGuard fd2_guard = guard_close(fd2);
        CHECK(fd2 >= 0 && send_all(fd2, build_legacy(true)),
              "send legacy garbage failed");
        CHECK(conn_closed_by_server(fd2), "legacy garbage conn not closed");
        fd2_guard.run();
        CHECK(wait_stats(c, &NetTransportStats::msgs_rejected_frame,
                         lst.msgs_rejected_frame + 1, 2000),
              "legacy trailing garbage not rejected");
        CHECK(send_all(fd, build_legacy(false)),
              "send legacy clean failed");
        CHECK(wait_until(legacy_rx, 1, 2000),
              "zero-padded legacy frame not delivered");
        fd_guard.run();
        net_transport_stop(c);
        c_guard.run();
        bus_c_guard.run();
    }

    /* ── R2: 半帧/空闲超时回收 ───────────────────────────── */
    {
        setenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS", "600", 1);
        ScopeGuard env_d_guard =
            guard_unsetenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
        MessageBus* bus_d = message_bus_create("net_test_d");
        ScopeGuard bus_d_guard = guard_destroy(bus_d);
        NetworkTransport* d =
            net_transport_create("127.0.0.1", 17804, bus_d, nullptr);
        ScopeGuard d_guard = guard_destroy(d);
        env_d_guard.run();
        CHECK(d != nullptr && net_transport_start(d) == 0, "start d");
        int fd = raw_connect(17804);
        ScopeGuard fd_guard = guard_close(fd);
        CHECK(fd >= 0, "raw connect d");
        /* 半帧囤积：只发 2 字节长度前缀后沉默 */
        CHECK(send_all(fd, std::string("\x00\x00", 2)), "send half");
        CHECK(wait_stats(d, &NetTransportStats::peers_timed_out, 1, 4000),
              "half-frame peer not timed out");
        CHECK(conn_closed_by_server(fd), "half-frame conn not closed");
        fd_guard.run();
        net_transport_stop(d);
        d_guard.run();
        bus_d_guard.run();
    }

    /* ── R2: 环境开关显式授权敏感 topic ──────────────────── */
    {
        setenv("FLOW_NET_ALLOW_INBOUND_TOPICS", "control/cmd", 1);
        ScopeGuard env_e_guard =
            guard_unsetenv("FLOW_NET_ALLOW_INBOUND_TOPICS");
        MessageBus* bus_e = message_bus_create("net_test_e");
        ScopeGuard bus_e_guard = guard_destroy(bus_e);
        NetworkTransport* e =
            net_transport_create("127.0.0.1", 17805, bus_e, nullptr);
        ScopeGuard e_guard = guard_destroy(e);
        env_e_guard.run();
        CHECK(e != nullptr && net_transport_start(e) == 0, "start e");
        std::atomic<int> ctrl_rx{0};
        message_bus_subscribe(bus_e, "control/cmd", count_cb, &ctrl_rx);
        int fd = raw_connect(17805);
        ScopeGuard fd_guard = guard_close(fd);
        CHECK(fd >= 0 && send_all(fd, build_frame("control/cmd", "ok",
                                                  [](Message&) {})),
              "send env-allowed control failed");
        CHECK(wait_until(ctrl_rx, 1, 2000),
              "env-allowed sensitive topic not delivered");
        /* R3 分账：disallow 只抵扣显式引用，撤销不了 env 授权 */
        CHECK(net_transport_disallow_inbound_topic(e, "control/cmd") != 0,
              "disallow revoked env-owned allow (owner conflation)");
        CHECK(send_all(fd, build_frame("control/cmd", "ok2",
                                       [](Message&) {})),
              "send env-allowed control 2 failed");
        CHECK(wait_until(ctrl_rx, 2, 2000),
              "env allow lost after explicit disallow");
        fd_guard.run();
        net_transport_stop(e);
        e_guard.run();
        bus_e_guard.run();
    }

    /* ── R2: actuator 模式——订阅 control/cmd 不自动放行 ─── */
    {
        MessageBus* bus_f = message_bus_create("net_test_f");
        ScopeGuard bus_f_guard = guard_destroy(bus_f);
        DiscoveryManager* dm_f =
            discovery_create("zzz_actuator_test", CAP_SUBSCRIBER);
        ScopeGuard dm_f_guard = guard_destroy(dm_f);
        CHECK(bus_f && dm_f, "actuator fixtures failed");
        Transport* tr = transport_create(bus_f, dm_f, TRANSPORT_AUTO);
        ScopeGuard tr_guard = guard_destroy(tr);
        CHECK(tr != nullptr, "transport_create AUTO failed");
        std::atomic<int> ctrl_rx{0}, sub_rx{0};
        CHECK(transport_subscribe(tr, "control/cmd", count_cb,
                                  &ctrl_rx) == 0,
              "subscribe control/cmd failed");
        CHECK(transport_subscribe(tr, "net/sub", count_cb, &sub_rx) == 0,
              "subscribe net/sub failed");
        CHECK(transport_start(tr) == 0, "transport_start failed");
        /* AUTO net 监听默认端口 7700 loopback */
        int fd = raw_connect(NET_DEFAULT_PORT);
        ScopeGuard fd_guard = guard_close(fd);
        CHECK(fd >= 0, "raw connect actuator failed");
        CHECK(send_all(fd, build_frame("control/cmd", "evil",
                                       [](Message&) {})),
              "send actuator control failed");
        CHECK(send_all(fd, build_frame("net/sub", "hi",
                                       [](Message&) {})),
              "send net/sub failed");
        CHECK(wait_until(sub_rx, 1, 2000),
              "non-sensitive subscribe inbound not delivered");
        usleep(300000);
        CHECK(ctrl_rx.load() == 0,
              "subscribe auto-allowed sensitive inbound (H1)");
        /* 显式授权后放行，撤销后拒绝 */
        CHECK(transport_allow_remote_inbound(tr, "control/cmd") == 0,
              "explicit allow failed");
        CHECK(send_all(fd, build_frame("control/cmd", "ok",
                                       [](Message&) {})),
              "send allowed control failed");
        CHECK(wait_until(ctrl_rx, 1, 2000),
              "explicitly allowed control not delivered");
        CHECK(transport_disallow_remote_inbound(tr, "control/cmd") == 0,
              "explicit disallow failed");
        CHECK(send_all(fd, build_frame("control/cmd", "evil2",
                                       [](Message&) {})),
              "send disallowed control failed");
        usleep(300000);
        CHECK(ctrl_rx.load() == 1, "control delivered after disallow");
        /* R3 分账：无显式引用时 disallow 拒绝且不扣订阅引用 */
        CHECK(transport_disallow_remote_inbound(tr, "net/sub") != 0,
              "disallow without explicit ref succeeded");
        CHECK(send_all(fd, build_frame("net/sub", "hi1b",
                                       [](Message&) {})),
              "send net/sub after bogus disallow failed");
        CHECK(wait_until(sub_rx, 2, 2000),
              "subscription allow deducted by explicit disallow");
        /* 显式 allow+disallow 后订阅引用仍在 */
        CHECK(transport_allow_remote_inbound(tr, "net/sub") == 0,
              "explicit allow net/sub failed");
        CHECK(transport_disallow_remote_inbound(tr, "net/sub") == 0,
              "explicit disallow net/sub failed");
        CHECK(send_all(fd, build_frame("net/sub", "hi1c",
                                       [](Message&) {})),
              "send net/sub after explicit revoke failed");
        CHECK(wait_until(sub_rx, 3, 2000),
              "subscription allow lost after explicit revoke");
        /* 伪造退订（回调不符）不递减计数、不回收 allow */
        CHECK(transport_unsubscribe(tr, "net/sub", count_cb_other) != 0,
              "fake unsubscribe accepted");
        CHECK(send_all(fd, build_frame("net/sub", "hi1d",
                                       [](Message&) {})),
              "send net/sub after fake unsub failed");
        CHECK(wait_until(sub_rx, 4, 2000),
              "fake unsubscribe reclaimed inbound allow");
        /* 退订回收非敏感 allow */
        CHECK(transport_unsubscribe(tr, "net/sub", count_cb) == 0,
              "unsubscribe failed");
        CHECK(send_all(fd, build_frame("net/sub", "hi2",
                                       [](Message&) {})),
              "send post-unsub failed");
        usleep(300000);
        CHECK(sub_rx.load() == 4, "inbound allow not reclaimed on unsub");
        fd_guard.run();
        transport_stop(tr);
        tr_guard.run();
        dm_f_guard.run();
        bus_f_guard.run();
    }

    /* ── R2: discovery=NULL 不开 TCP 入站 ─────────────────── */
    {
        MessageBus* bus_g = message_bus_create("net_test_g");
        ScopeGuard bus_g_guard = guard_destroy(bus_g);
        Transport* tr_auto =
            transport_create(bus_g, nullptr, TRANSPORT_AUTO);
        ScopeGuard tr_auto_guard = guard_destroy(tr_auto);
        CHECK(tr_auto != nullptr, "AUTO no-discovery create failed");
        CHECK(transport_start(tr_auto) == 0,
              "AUTO no-discovery should start local-only");
        CHECK(transport_remote_peer_count(tr_auto) == 0,
              "AUTO no-discovery has TCP peers");
        CHECK(transport_allow_remote_inbound(tr_auto, "control/cmd") != 0,
              "allow without TCP pretended success");
        transport_stop(tr_auto);
        tr_auto_guard.run();
        Transport* tr_remote =
            transport_create(bus_g, nullptr, TRANSPORT_REMOTE);
        ScopeGuard tr_remote_guard = guard_destroy(tr_remote);
        CHECK(tr_remote != nullptr, "REMOTE no-discovery create failed");
        CHECK(transport_start(tr_remote) != 0,
              "REMOTE no-discovery start pretended success");
        tr_remote_guard.run();
        bus_g_guard.run();
    }

    /* ── R2: discovery 选举 + 地址类别 ────────────────────── */
    {
        /* 本端名 zzz > 对端 aaa：对端发起，本端不 connect */
        MessageBus* bus_h = message_bus_create("net_test_h");
        ScopeGuard bus_h_guard = guard_destroy(bus_h);
        DiscoveryManager* dm_h =
            discovery_create("zzz_self", CAP_SUBSCRIBER);
        ScopeGuard dm_h_guard = guard_destroy(dm_h);
        NetworkTransport* h =
            net_transport_create("127.0.0.1", 17806, bus_h, dm_h);
        ScopeGuard h_guard = guard_destroy(h);
        CHECK(h != nullptr && net_transport_start(h) == 0, "start h");
        BeaconOpts peer; peer.name = "aaa_peer"; peer.pid = 4243;
        peer.port = 17899;
        auto ppkt = build_beacon(peer);
        struct sockaddr_in from_p{};
        from_p.sin_family = AF_INET;
        from_p.sin_port = htons(5500);
        inet_pton(AF_INET, "10.0.0.5", &from_p.sin_addr);
        discovery_handle_packet(dm_h, ppkt.data(), ppkt.size(), &from_p);
        usleep(300000);
        CHECK(net_transport_connection_count(h) == 0,
              "election loser initiated connect");
        /* loopback 全段 / link-local 不连（本端 aaa 本应发起） */
        DiscoveryManager* dm_i =
            discovery_create("aaa_self", CAP_SUBSCRIBER);
        ScopeGuard dm_i_guard = guard_destroy(dm_i);
        MessageBus* bus_i = message_bus_create("net_test_i");
        ScopeGuard bus_i_guard = guard_destroy(bus_i);
        NetworkTransport* ti =
            net_transport_create("127.0.0.1", 17807, bus_i, dm_i);
        ScopeGuard ti_guard = guard_destroy(ti);
        CHECK(ti != nullptr && net_transport_start(ti) == 0, "start i");
        BeaconOpts bad_peer; bad_peer.name = "zzz_peer";
        bad_peer.pid = 4244; bad_peer.port = 17899;
        auto bpkt = build_beacon(bad_peer);
        struct sockaddr_in from_bad = from_p;
        inet_pton(AF_INET, "127.0.0.2", &from_bad.sin_addr);
        discovery_handle_packet(dm_i, bpkt.data(), bpkt.size(), &from_bad);
        BeaconOpts bad2; bad2.name = "zzz_peer2"; bad2.pid = 4245;
        bad2.port = 17899;
        auto bpkt2 = build_beacon(bad2);
        inet_pton(AF_INET, "169.254.1.1", &from_bad.sin_addr);
        discovery_handle_packet(dm_i, bpkt2.data(), bpkt2.size(),
                                &from_bad);
        usleep(300000);
        CHECK(net_transport_connection_count(ti) == 0,
              "loopback/link-local HELLO drove connect");
        /* R3: 合法发现只入队——黑洞目标 connect 在 worker 线程
         * 跑（2s 超时），handle_packet/回调与注销不被堵住 */
        BeaconOpts bh; bh.name = "zzz_blackhole"; bh.pid = 4246;
        bh.port = 17899;
        auto bhpkt = build_beacon(bh);
        struct sockaddr_in from_bh = from_p;
        inet_pton(AF_INET, "10.255.255.1", &from_bh.sin_addr);
        auto t0 = std::chrono::steady_clock::now();
        discovery_handle_packet(dm_i, bhpkt.data(), bhpkt.size(),
                                &from_bh);
        auto cb_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(cb_ms < 1000,
              "discovery callback blocked on blackhole connect");
        t0 = std::chrono::steady_clock::now();
        discovery_set_change_callback(dm_i, nullptr, nullptr);
        auto unreg_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
        CHECK(unreg_ms < 1000,
              "callback unregister blocked by in-flight connect");
        net_transport_stop(h);
        h_guard.run();
        dm_h_guard.run();
        bus_h_guard.run();
        net_transport_stop(ti);
        ti_guard.run();
        dm_i_guard.run();
        bus_i_guard.run();
    }

    /* ── R3: 出站 peer 空闲不误杀 + 黑洞 connect 有界返回 ── */
    {
        setenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS", "600", 1);
        ScopeGuard env_j_guard =
            guard_unsetenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
        MessageBus* bus_j = message_bus_create("net_test_j");
        ScopeGuard bus_j_guard = guard_destroy(bus_j);
        NetworkTransport* j =
            net_transport_create("127.0.0.1", 17808, bus_j, nullptr);
        ScopeGuard j_guard = guard_destroy(j);
        env_j_guard.run();
        CHECK(j != nullptr && net_transport_start(j) == 0, "start j");
        std::atomic<int> out_rx{0};
        CHECK(net_transport_allow_inbound_topic(j, "net/out") == 0,
              "allow net/out");
        message_bus_subscribe(bus_j, "net/out", count_cb, &out_rx);
        /* raw TCP 服务端：接受出站连接，发一帧后沉默 */
        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        ScopeGuard listen_fd_guard = guard_close(listen_fd);
        CHECK(listen_fd >= 0, "raw listen socket failed");
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                   sizeof(reuse));
        struct sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(17809);
        inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                   sizeof(saddr)) == 0 &&
              listen(listen_fd, 4) == 0, "raw listen failed");
        CHECK(net_transport_connect(j, "127.0.0.1", 17809) == 0,
              "outbound connect failed");
        int srv = accept(listen_fd, nullptr, nullptr);
        ScopeGuard srv_guard = guard_close(srv);
        CHECK(srv >= 0, "raw accept failed");
        CHECK(send_all(srv, build_frame("net/out", "one",
                                        [](Message&) {})),
              "server send 1 failed");
        CHECK(wait_until(out_rx, 1, 2000), "outbound peer frame lost");
        /* 沉默远超空闲超时（600ms）：出站 peer 不得被回收 */
        usleep(1500000);
        CHECK(net_transport_connection_count(j) == 1,
              "outbound peer reclaimed by idle timeout");
        NetTransportStats jst{};
        net_transport_get_stats(j, &jst);
        CHECK(jst.peers_timed_out == 0,
              "outbound peer counted as timed out");
        CHECK(send_all(srv, build_frame("net/out", "two",
                                        [](Message&) {})),
              "server send 2 failed");
        CHECK(wait_until(out_rx, 2, 2000),
              "outbound peer unusable after idle period");
        srv_guard.run();
        listen_fd_guard.run();
        /* 黑洞地址 connect 须在超时量级内返回失败，不挂 OS 超时 */
        auto t0 = std::chrono::steady_clock::now();
        int bh_rc = net_transport_connect(j, "10.255.255.1", 17899);
        auto bh_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(bh_rc != 0, "blackhole connect pretended success");
        CHECK(bh_ms < 3500, "blackhole connect not bounded by timeout");
        net_transport_stop(j);
        j_guard.run();
        bus_j_guard.run();
    }

    /* ── R4: claim 共享结果 + 生命周期 + subscription 敏感门 ── */
    {
        MessageBus* bus_k = message_bus_create("net_test_k");
        ScopeGuard bus_k_guard = guard_destroy(bus_k);
        MessageBus* bus_l = message_bus_create("net_test_l");
        ScopeGuard bus_l_guard = guard_destroy(bus_l);
        NetworkTransport* k =
            net_transport_create("127.0.0.1", 17810, bus_k, nullptr);
        ScopeGuard k_guard = guard_destroy(k);
        NetworkTransport* l =
            net_transport_create("127.0.0.1", 17811, bus_l, nullptr);
        ScopeGuard l_guard = guard_destroy(l);
        CHECK(k != nullptr && l != nullptr, "create k/l");
        CHECK(net_transport_bridge_topic(k, "net/r4") == 0, "bridge r4");
        CHECK(net_transport_allow_inbound_topic(l, "net/r4") == 0,
              "allow r4");
        std::atomic<int> r4_rx{0};
        std::atomic<int> r4_control_rx{0};
        message_bus_subscribe(bus_l, "net/r4", count_cb, &r4_rx);
        message_bus_subscribe(bus_l, "control/cmd", count_cb,
                              &r4_control_rx);
        CHECK(net_transport_start(l) == 0, "start l");
        /* 未 start：手动 connect 拒绝，不假报成功 */
        CHECK(net_transport_connect(k, "127.0.0.1", 17811) != 0,
              "connect before start pretended success");
        CHECK(net_transport_start(k) == 0, "start k");
        CHECK(net_transport_connect(k, "127.0.0.1", 17811) == 0,
              "connect k->l failed");
        CHECK(message_bus_publish(bus_k, "net/r4", "net_test",
                                  "one", 3) == 0, "publish r4 one");
        CHECK(wait_until(r4_rx, 1, 2000), "r4 frame not delivered");

        /* 并发同目标黑洞：两调用方都必须报失败（旧 claim
         * 见占位即返回 0，第二调用方假报成功）。 */
        NetTransportStats kst0{};
        net_transport_get_stats(k, &kst0);
        std::atomic<int> bh_rc1{-99}, bh_rc2{-99};
        auto bh_t0 = std::chrono::steady_clock::now();
        std::thread th1([&] {
            bh_rc1 = net_transport_connect(k, "10.255.255.1", 17899);
        });
        ScopeGuard th1_guard = guard_join(th1);
        std::thread th2([&] {
            bh_rc2 = net_transport_connect(k, "10.255.255.1", 17899);
        });
        ScopeGuard th2_guard = guard_join(th2);
        th1_guard.run();
        th2_guard.run();
        auto bh_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - bh_t0).count();
        CHECK(bh_rc1.load() != 0 && bh_rc2.load() != 0,
              "concurrent blackhole connect false success");
        CHECK(bh_ms < 3500, "concurrent blackhole connect unbounded");
        CHECK(net_transport_connection_count(k) == 1,
              "blackhole connect created phantom connection");
        NetTransportStats kst{};
        net_transport_get_stats(k, &kst);
        CHECK(kst.connects_failed >= kst0.connects_failed + 2,
              "connect failures not counted for both callers");

        /* subscription 敏感门下沉：直调 API 拒绝敏感登记，
         * 非敏感订阅登记仍可用，显式 allow 仍可开启。 */
        CHECK(net_transport_allow_inbound_subscription(
                  l, "control/cmd") != 0,
              "subscription allow opened sensitive topic");
        CHECK(net_transport_allow_inbound_subscription(
                  l, "vehicle/cmd/set") != 0,
              "subscription allow opened cmd-segment topic");
        CHECK(net_transport_allow_inbound_subscription(
                  l, "net/subonly") == 0,
              "subscription allow rejected non-sensitive topic");
        CHECK(net_transport_disallow_inbound_subscription(
                  l, "net/subonly") == 0,
              "subscription disallow failed");
        int raw = raw_connect(17811);
        ScopeGuard raw_l_guard = guard_close(raw);
        CHECK(raw >= 0, "raw connect l failed");
        CHECK(send_all(raw, build_frame("control/cmd", "evil",
                                        [](Message&) {})),
              "raw control send failed");
        usleep(300000);
        CHECK(r4_control_rx.load() == 0,
              "sensitive frame delivered via subscription path");
        CHECK(net_transport_allow_inbound_topic(l, "control/cmd") == 0,
              "explicit sensitive allow failed");
        CHECK(send_all(raw, build_frame("control/cmd", "ok",
                                        [](Message&) {})),
              "raw control send 2 failed");
        CHECK(wait_until(r4_control_rx, 1, 2000),
              "explicitly allowed sensitive frame not delivered");
        CHECK(net_transport_disallow_inbound_topic(l, "control/cmd") == 0,
              "explicit sensitive disallow failed");
        raw_l_guard.run();

        /* stop 语义：关 peer、拒手动 connect、桥接不出站 */
        net_transport_stop(k);
        CHECK(net_transport_connection_count(k) == 0,
              "stop kept peers connected");
        CHECK(net_transport_connect(k, "127.0.0.1", 17811) != 0,
              "connect after stop pretended success");
        int rx_before = r4_rx.load();
        message_bus_publish(bus_k, "net/r4", "net_test", "stop", 4);
        usleep(300000);
        CHECK(r4_rx.load() == rx_before,
              "bridge sent after stop");
        /* stop 后可 restart 并重新建连出站 */
        CHECK(net_transport_start(k) == 0, "restart k failed");
        CHECK(net_transport_connect(k, "127.0.0.1", 17811) == 0,
              "connect after restart failed");
        message_bus_publish(bus_k, "net/r4", "net_test", "two", 3);
        CHECK(wait_until(r4_rx, rx_before + 1, 2000),
              "frame after restart not delivered");
        net_transport_stop(k);
        net_transport_stop(l);
        k_guard.run();
        l_guard.run();
        bus_k_guard.run();
        bus_l_guard.run();
    }

    /* ── R4: 自动建连绑生命周期 + 电平对账重试恢复 ────────── */
    {
        /* 自动建连目标不得是 loopback（地址类别门），取本机
         * 首个非 loopback IPv4 作为对端地址，raw 服务端绑
         * 0.0.0.0 同端口。无此类地址时跳过成功恢复段。 */
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            MessageBus* bus_m = message_bus_create("net_test_m");
            ScopeGuard bus_m_guard = guard_destroy(bus_m);
            DiscoveryManager* dm_m =
                discovery_create("aaa_r4", CAP_SUBSCRIBER);
            ScopeGuard dm_m_guard = guard_destroy(dm_m);
            NetworkTransport* m =
                net_transport_create("127.0.0.1", 17812, bus_m, dm_m);
            ScopeGuard m_guard = guard_destroy(m);
            CHECK(m != nullptr, "create m");
            BeaconOpts peer; peer.name = "zzz_r4peer"; peer.pid = 4301;
            peer.port = 17813;
            auto ppkt = build_beacon(peer);
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5501);
            inet_pton(AF_INET, local_ip.c_str(), &from_peer.sin_addr);
            /* create 后 start 前 joined：不建连，丢弃计数 */
            discovery_handle_packet(dm_m, ppkt.data(), ppkt.size(),
                                    &from_peer);
            usleep(300000);
            CHECK(net_transport_connection_count(m) == 0,
                  "auto-connect before start");
            NetTransportStats mst{};
            net_transport_get_stats(m, &mst);
            CHECK(mst.connects_dropped_not_running >= 1,
                  "pre-start auto-connect drop not counted");
            CHECK(mst.connects_failed == 0,
                  "connect attempted before start");
            /* start 后电平对账扫拓扑补连：对端尚无服务，
             * connect 失败计数（证明不是只靠 joined 边沿） */
            CHECK(net_transport_start(m) == 0, "start m");
            CHECK(wait_stats(m, &NetTransportStats::connects_failed,
                             1, 3000),
                  "reconcile did not attempt connect after start");
            CHECK(net_transport_connection_count(m) == 0,
                  "phantom connection to dead peer");
            /* 对端服务起来后，退避重试自动连上（无新 joined） */
            int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
            ScopeGuard listen_fd_guard = guard_close(listen_fd);
            CHECK(listen_fd >= 0, "r4 raw listen socket failed");
            int reuse = 1;
            setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse));
            struct sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(17813);
            saddr.sin_addr.s_addr = INADDR_ANY;
            CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                       sizeof(saddr)) == 0 &&
                  listen(listen_fd, 4) == 0, "r4 raw listen failed");
            bool reconnected = false;
            for (int i = 0; i < 600; i++) {
                if (net_transport_connection_count(m) == 1) {
                    reconnected = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(reconnected,
                  "level reconcile retry never reconnected");
            int srv = accept(listen_fd, nullptr, nullptr);
            ScopeGuard srv_guard = guard_close(srv);
            CHECK(srv >= 0, "r4 raw accept failed");
            /* stop 后新 joined 不建连、不出站 */
            net_transport_stop(m);
            CHECK(net_transport_connection_count(m) == 0,
                  "stop kept auto-connected peer");
            srv_guard.run();
            NetTransportStats mst2{};
            net_transport_get_stats(m, &mst2);
            BeaconOpts peer2; peer2.name = "zzz_r4peer2";
            peer2.pid = 4302; peer2.port = 17813;
            auto p2pkt = build_beacon(peer2);
            discovery_handle_packet(dm_m, p2pkt.data(), p2pkt.size(),
                                    &from_peer);
            usleep(600000);
            CHECK(net_transport_connection_count(m) == 0,
                  "auto-connect after stop");
            NetTransportStats mst3{};
            net_transport_get_stats(m, &mst3);
            CHECK(mst3.connects_dropped_not_running >
                      mst2.connects_dropped_not_running,
                  "post-stop auto-connect drop not counted");
            /* restart 靠拓扑对账重连（无新 joined 边沿） */
            CHECK(net_transport_start(m) == 0, "restart m");
            bool again = false;
            for (int i = 0; i < 400; i++) {
                if (net_transport_connection_count(m) == 1) {
                    again = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(again, "restart reconcile did not reconnect");
            net_transport_stop(m);
            m_guard.run();
            listen_fd_guard.run();
            dm_m_guard.run();
            bus_m_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "reconcile-recovery segment skipped\n");
        }
    }

    /* ── R4: 出站 peer 半帧停滞回收（空闲仍不误杀） ───────── */
    {
        setenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS", "600", 1);
        ScopeGuard env_n_guard =
            guard_unsetenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
        MessageBus* bus_n = message_bus_create("net_test_n");
        ScopeGuard bus_n_guard = guard_destroy(bus_n);
        NetworkTransport* n =
            net_transport_create("127.0.0.1", 17814, bus_n, nullptr);
        ScopeGuard n_guard = guard_destroy(n);
        env_n_guard.run();
        CHECK(n != nullptr && net_transport_start(n) == 0, "start n");
        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        ScopeGuard listen_fd_guard = guard_close(listen_fd);
        CHECK(listen_fd >= 0, "n raw listen socket failed");
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                   sizeof(reuse));
        struct sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(17815);
        inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                   sizeof(saddr)) == 0 &&
              listen(listen_fd, 4) == 0, "n raw listen failed");
        CHECK(net_transport_connect(n, "127.0.0.1", 17815) == 0,
              "n outbound connect failed");
        int srv = accept(listen_fd, nullptr, nullptr);
        ScopeGuard srv_guard = guard_close(srv);
        CHECK(srv >= 0, "n raw accept failed");
        /* 只发 2 字节帧长后停滞：半帧超时（600/6=100ms）回收 */
        const char partial[2] = {0, 0};
        CHECK(send(srv, partial, sizeof(partial), MSG_NOSIGNAL) == 2,
              "partial send failed");
        CHECK(wait_stats(n, &NetTransportStats::peers_timed_out,
                         1, 3000),
              "outbound partial frame never reclaimed");
        CHECK(net_transport_connection_count(n) == 0,
              "outbound partial peer still counted connected");
        srv_guard.run();
        listen_fd_guard.run();
        net_transport_stop(n);
        n_guard.run();
        bus_n_guard.run();
    }

    /* ── R5: dedup 绑活跃 + destroy 等在途 connect 退出 ──── */
    {
        setenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS", "600", 1);
        ScopeGuard env_o_guard =
            guard_unsetenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
        MessageBus* bus_o = message_bus_create("net_test_o");
        ScopeGuard bus_o_guard = guard_destroy(bus_o);
        NetworkTransport* o =
            net_transport_create("127.0.0.1", 17816, bus_o, nullptr);
        ScopeGuard o_guard = guard_destroy(o);
        env_o_guard.run();
        CHECK(o != nullptr && net_transport_start(o) == 0, "start o");
        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        ScopeGuard listen_fd_guard = guard_close(listen_fd);
        CHECK(listen_fd >= 0, "o raw listen socket failed");
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                   sizeof(reuse));
        struct sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(17817);
        inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                   sizeof(saddr)) == 0 &&
              listen(listen_fd, 4) == 0, "o raw listen failed");
        CHECK(net_transport_connect(o, "127.0.0.1", 17817) == 0,
              "o outbound connect failed");
        int srv = accept(listen_fd, nullptr, nullptr);
        ScopeGuard srv_guard = guard_close(srv);
        CHECK(srv >= 0, "o raw accept failed");
        /* 活跃窗内（600/6=100ms）重复 connect 去重报成功 */
        NetTransportStats ost0{};
        net_transport_get_stats(o, &ost0);
        CHECK(net_transport_connect(o, "127.0.0.1", 17817) == 0,
              "fresh dedup connect failed");
        NetTransportStats ost1{};
        net_transport_get_stats(o, &ost1);
        CHECK(ost1.connects_deduped == ost0.connects_deduped + 1,
              "fresh dedup not counted");
        CHECK(net_transport_connection_count(o) == 1,
              "fresh dedup created second connection");
        /* 静默超过活跃窗：旧实现只查 active 假报成功，
         * R5 关闭旧连接真实重连（服务端见第二条连接） */
        usleep(300000);
        CHECK(net_transport_connect(o, "127.0.0.1", 17817) == 0,
              "stale dedup reconnect failed");
        NetTransportStats ost2{};
        net_transport_get_stats(o, &ost2);
        CHECK(ost2.connects_deduped == ost1.connects_deduped,
              "silent peer still deduped as success");
        CHECK(ost2.connects == ost1.connects + 1,
              "silent peer not actually reconnected");
        struct pollfd pfd = { listen_fd, POLLIN, 0 };
        CHECK(poll(&pfd, 1, 2000) > 0, "no second connection accepted");
        int srv2 = accept(listen_fd, nullptr, nullptr);
        ScopeGuard srv2_guard = guard_close(srv2);
        CHECK(srv2 >= 0, "o raw accept 2 failed");
        srv_guard.run();
        srv2_guard.run();
        listen_fd_guard.run();
        net_transport_stop(o);
        o_guard.run();
        bus_o_guard.run();
    }
    {
        /* destroy 与在途 claim owner+waiter 并发：destroy
         * 等全部调用方退出才释放，两调用方都报失败不崩 */
        MessageBus* bus_p = message_bus_create("net_test_p");
        ScopeGuard bus_p_guard = guard_destroy(bus_p);
        NetworkTransport* p =
            net_transport_create("127.0.0.1", 17818, bus_p, nullptr);
        ScopeGuard p_guard = guard_destroy(p);
        CHECK(p != nullptr && net_transport_start(p) == 0, "start p");
        std::atomic<int> rc1{-99}, rc2{-99};
        auto t0 = std::chrono::steady_clock::now();
        std::thread th1([&] {
            rc1 = net_transport_connect(p, "10.255.255.1", 17899);
        });
        ScopeGuard th1_guard = guard_join(th1);
        std::thread th2([&] {
            rc2 = net_transport_connect(p, "10.255.255.1", 17899);
        });
        ScopeGuard th2_guard = guard_join(th2);
        usleep(300000);  /* 确保 owner+waiter 都已进入 */
        p_guard.run();
        th1_guard.run();
        th2_guard.run();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(rc1.load() != 0 && rc2.load() != 0,
              "destroy during connect false success");
        CHECK(ms < 3500, "destroy during connect unbounded");
        bus_p_guard.run();
    }

    /* ── R5: departed 回收 + 抖动退避记忆 ─────────────────── */
    {
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
            ScopeGuard listen_fd_guard = guard_close(listen_fd);
            CHECK(listen_fd >= 0, "r5 raw listen socket failed");
            int reuse = 1;
            setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse));
            struct sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(17821);
            saddr.sin_addr.s_addr = INADDR_ANY;
            CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                       sizeof(saddr)) == 0 &&
                  listen(listen_fd, 8) == 0, "r5 raw listen failed");
            std::atomic<int> accepts{0};
            std::atomic<bool> flap_mode{false};
            std::atomic<bool> srv_stop{false};
            std::atomic<int> held_srv{-1};
            std::thread srv_thread([&] {
                while (!srv_stop.load()) {
                    struct pollfd pfd = { listen_fd, POLLIN, 0 };
                    if (poll(&pfd, 1, 100) <= 0) continue;
                    int c = accept(listen_fd, nullptr, nullptr);
                    if (c < 0) continue;
                    accepts++;
                    if (flap_mode.load()) {
                        close(c);  /* 连上即断 */
                    } else {
                        int old = held_srv.exchange(c);
                        if (old >= 0) close(old);
                    }
                }
            });

            ScopeGuard srv_thread_guard([&] {
                srv_stop.store(true);
                if (srv_thread.joinable()) srv_thread.join();
                int held = held_srv.load();
                if (held >= 0) close(held);
            });
            MessageBus* bus_q = message_bus_create("net_test_q");
            ScopeGuard bus_q_guard = guard_destroy(bus_q);
            DiscoveryManager* dm_q =
                discovery_create("aaa_r5", CAP_SUBSCRIBER);
            ScopeGuard dm_q_guard = guard_destroy(dm_q);
            NetworkTransport* q =
                net_transport_create("127.0.0.1", 17820, bus_q, dm_q);
            ScopeGuard q_guard = guard_destroy(q);
            CHECK(q != nullptr && net_transport_start(q) == 0,
                  "start q");
            BeaconOpts peer; peer.name = "zzz_r5peer";
            peer.pid = 4303; peer.port = 17821;
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5502);
            inet_pton(AF_INET, local_ip.c_str(), &from_peer.sin_addr);
            auto hello = build_beacon(peer);
            discovery_handle_packet(dm_q, hello.data(), hello.size(),
                                    &from_peer);
            CHECK(wait_until(accepts, 1, 4000),
                  "r5 auto-connect never accepted");
            CHECK(net_transport_connection_count(q) == 1,
                  "r5 auto peer not connected");
            /* 真 GOODBYE 离开拓扑：对账回收 auto peer，
             * 不再向 departed 节点保留连接/发送 */
            BeaconOpts bye = peer; bye.type = 2;
            auto bye_pkt = build_beacon(bye);
            discovery_handle_packet(dm_q, bye_pkt.data(),
                                    bye_pkt.size(), &from_peer);
            bool departed_closed = false;
            for (int i = 0; i < 400; i++) {
                if (net_transport_connection_count(q) == 0) {
                    departed_closed = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(departed_closed,
                  "departed auto peer never reclaimed");
            CHECK(wait_stats(q,
                             &NetTransportStats::connects_departed_closed,
                             1, 1000),
                  "departed close not counted");
            /* R7 flap departed 记账：首次建连即成功
             * （failures=0）短命 departed 旧实现不留记忆，
             * 立即 HELLO 可约 1Hz 重连。现按一次 flap
             * 记账：计数 +1 且重入首连被退避延迟。 */
            CHECK(wait_stats(q,
                             &NetTransportStats::connects_flap_backoffs,
                             1, 1000),
                  "r7 short-lived departed not flap-accounted");
            {
                auto rejoin_t0 = std::chrono::steady_clock::now();
                discovery_handle_packet(dm_q, hello.data(),
                                        hello.size(), &from_peer);
                bool rejoined = false;
                long long rejoin_ms = 0;
                for (int i = 0; i < 400; i++) {
                    if (accepts.load() > 1) {
                        rejoined = true;
                        rejoin_ms =
                            std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() -
                                rejoin_t0).count();
                        break;
                    }
                    usleep(10000);
                }
                CHECK(rejoined, "r7 rejoin never connected");
                CHECK(rejoin_ms >= 250,
                      "r7 departed flap backoff not delaying rejoin");
            }
            /* 再次 GOODBYE：departed 后不重连（原口径） */
            discovery_handle_packet(dm_q, bye_pkt.data(),
                                    bye_pkt.size(), &from_peer);
            bool departed2 = false;
            for (int i = 0; i < 400; i++) {
                if (net_transport_connection_count(q) == 0) {
                    departed2 = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(departed2, "r7 second departed not reclaimed");
            usleep(1500000);
            CHECK(accepts.load() == 2,
                  "reconnected to departed peer");
            /* 抖动：复活后连上即断，退避记忆记账，
             * 不形成无退避重连风暴 */
            flap_mode = true;
            NetTransportStats flap_st{};
            net_transport_get_stats(q, &flap_st);
            discovery_handle_packet(dm_q, hello.data(), hello.size(),
                                    &from_peer);
            CHECK(wait_stats(q,
                             &NetTransportStats::connects_flap_backoffs,
                             flap_st.connects_flap_backoffs + 2, 8000),
                  "flap backoff memory never engaged");
            int accepts_at_backoff = accepts.load();
            usleep(1500000);
            CHECK(accepts.load() <= accepts_at_backoff + 1,
                  "flap reconnect storm despite backoff memory");
            /* R6 退避记忆跨 departed：抖动 failures>=2 后
             * GOODBYE 剪除目标，立即 HELLO 重入不得洗掉
             * 退避——首连不早于 departed+退避（>=1000ms，
             * 断言下限 700ms 留负载裕量；无记忆时约立即
             * 连上），且最终仍能连上（记忆不永久拒绝）。 */
            flap_mode = false;
            bool held_conn = false;
            for (int i = 0; i < 800; i++) {
                if (net_transport_connection_count(q) == 1) {
                    held_conn = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(held_conn, "r6 held conn before departed");
            discovery_handle_packet(dm_q, bye_pkt.data(),
                                    bye_pkt.size(), &from_peer);
            bool pruned = false;
            for (int i = 0; i < 400; i++) {
                if (net_transport_connection_count(q) == 0) {
                    pruned = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(pruned, "r6 departed prune before rejoin");
            int accepts_before_rejoin = accepts.load();
            auto rejoin_t0 = std::chrono::steady_clock::now();
            discovery_handle_packet(dm_q, hello.data(), hello.size(),
                                    &from_peer);
            bool rejoined = false;
            long long rejoin_ms = 0;
            /* 窗口须覆盖合法退避全程：抖动段 failures 已攒到
             * 4（backoff 4000ms），departed 短命记账再 +1，
             * 记忆 retry = departed + reconnect_backoff_ms(5)
             * = +8000ms，再加对账周期 1000ms 才入队建连。
             * 旧窗口 800*10ms 与 8000ms 退避贴线，CI run
             * 50608326233 对账相位不利即误报 never connected。
             * 判据不变（>=700ms 延迟且最终连上），窗口给
             * 15s 覆盖 8000+1000+建连裕量。 */
            for (int i = 0; i < 1500; i++) {
                if (accepts.load() > accepts_before_rejoin) {
                    rejoined = true;
                    rejoin_ms =
                        std::chrono::duration_cast<
                            std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() -
                            rejoin_t0).count();
                    break;
                }
                usleep(10000);
            }
            std::printf("[test] r6 rejoin_ms=%lld\n", rejoin_ms);
            CHECK(rejoined, "r6 rejoin after departed never connected");
            CHECK(rejoin_ms >= 700,
                  "r6 backoff memory washed by departed/rejoin");
            net_transport_stop(q);
            q_guard.run();
            srv_thread_guard.run();
            listen_fd_guard.run();
            dm_q_guard.run();
            bus_q_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "departed/flap segment skipped\n");
        }
    }

    /* ── R6: 手动 pin + departed 入站回收 ─────────────────── */
    {
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            auto raw_connect_ip = [](const std::string& ip,
                                     uint16_t port) {
                int fd = socket(AF_INET, SOCK_STREAM, 0);
                if (fd < 0) return -1;
                struct sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(port);
                inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
                if (connect(fd, (struct sockaddr*)&addr,
                            sizeof(addr)) < 0) {
                    close(fd);
                    return -1;
                }
                return fd;
            };

            /* 手动 pin：auto 连接被手动 connect dedup pin 后，
             * GOODBYE departed 对账不回收。 */
            int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
            ScopeGuard listen_fd_guard = guard_close(listen_fd);
            CHECK(listen_fd >= 0, "r6 raw listen socket failed");
            int reuse = 1;
            setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse));
            struct sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(17831);
            saddr.sin_addr.s_addr = INADDR_ANY;
            CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                       sizeof(saddr)) == 0 &&
                  listen(listen_fd, 8) == 0, "r6 raw listen failed");
            std::atomic<int> accepts{0};
            std::atomic<bool> srv_stop{false};
            std::atomic<int> held_srv{-1};
            std::thread srv_thread([&] {
                while (!srv_stop.load()) {
                    struct pollfd pfd = { listen_fd, POLLIN, 0 };
                    if (poll(&pfd, 1, 100) <= 0) continue;
                    int c = accept(listen_fd, nullptr, nullptr);
                    if (c < 0) continue;
                    accepts++;
                    int old = held_srv.exchange(c);
                    if (old >= 0) close(old);
                }
            });
            ScopeGuard srv_thread_guard([&] {
                srv_stop.store(true);
                if (srv_thread.joinable()) srv_thread.join();
                int held = held_srv.load();
                if (held >= 0) close(held);
            });
            MessageBus* bus_r = message_bus_create("net_test_r");
            ScopeGuard bus_r_guard = guard_destroy(bus_r);
            DiscoveryManager* dm_r =
                discovery_create("aaa_r6", CAP_SUBSCRIBER);
            ScopeGuard dm_r_guard = guard_destroy(dm_r);
            NetworkTransport* r =
                net_transport_create("127.0.0.1", 17830, bus_r, dm_r);
            ScopeGuard r_guard = guard_destroy(r);
            CHECK(r != nullptr && net_transport_start(r) == 0,
                  "start r");
            BeaconOpts peer; peer.name = "zzz_r6peer";
            peer.pid = 4305; peer.port = 17831;
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5503);
            inet_pton(AF_INET, local_ip.c_str(), &from_peer.sin_addr);
            auto hello = build_beacon(peer);
            discovery_handle_packet(dm_r, hello.data(), hello.size(),
                                    &from_peer);
            CHECK(wait_until(accepts, 1, 4000),
                  "r6 auto-connect never accepted");
            CHECK(net_transport_connect(r, local_ip.c_str(),
                                        17831) == 0,
                  "r6 manual dedup connect failed");
            BeaconOpts bye = peer; bye.type = 2;
            auto bye_pkt = build_beacon(bye);
            discovery_handle_packet(dm_r, bye_pkt.data(),
                                    bye_pkt.size(), &from_peer);
            usleep(2500000);  /* 跨至少两轮对账 */
            CHECK(net_transport_connection_count(r) == 1,
                  "r6 manual pin reclaimed by departed reconcile");
            CHECK(accepts.load() == 1,
                  "r6 pin segment reconnected unexpectedly");
            CHECK(net_transport_disconnect(r, local_ip.c_str(),
                                           17831) == 0,
                  "r6 manual disconnect failed");
            net_transport_stop(r);
            r_guard.run();
            srv_thread_guard.run();
            listen_fd_guard.run();
            dm_r_guard.run();
            bus_r_guard.run();

            /* departed 入站：选举落败方（zzz）等连入，
             * 源 IP 与存活节点相同的入站关联后在 GOODBYE
             * 后被对账关闭；未知来源（127.0.0.1）入站保留。 */
            MessageBus* bus_s = message_bus_create("net_test_s");
            ScopeGuard bus_s_guard = guard_destroy(bus_s);
            DiscoveryManager* dm_s =
                discovery_create("zzz_r6self", CAP_SUBSCRIBER);
            ScopeGuard dm_s_guard = guard_destroy(dm_s);
            NetworkTransport* t2 =
                net_transport_create("0.0.0.0", 17840, bus_s, dm_s);
            ScopeGuard t2_guard = guard_destroy(t2);
            CHECK(t2 != nullptr && net_transport_start(t2) == 0,
                  "start t2");
            BeaconOpts peer2; peer2.name = "aaa_r6peer";
            peer2.pid = 4306; peer2.port = 17841;
            auto hello2 = build_beacon(peer2);
            discovery_handle_packet(dm_s, hello2.data(),
                                    hello2.size(), &from_peer);
            int assoc_fd = raw_connect_ip(local_ip, 17840);
            ScopeGuard assoc_fd_guard = guard_close(assoc_fd);
            CHECK(assoc_fd >= 0, "r6 associated inbound connect");
            int unknown_fd = raw_connect_ip("127.0.0.1", 17840);
            ScopeGuard unknown_fd_guard = guard_close(unknown_fd);
            CHECK(unknown_fd >= 0, "r6 unknown inbound connect");
            bool two_conns = false;
            for (int i = 0; i < 200; i++) {
                if (net_transport_connection_count(t2) == 2) {
                    two_conns = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(two_conns, "r6 inbound conns not accepted");
            BeaconOpts bye2 = peer2; bye2.type = 2;
            auto bye2_pkt = build_beacon(bye2);
            discovery_handle_packet(dm_s, bye2_pkt.data(),
                                    bye2_pkt.size(), &from_peer);
            bool assoc_closed = false;
            for (int i = 0; i < 500; i++) {
                struct pollfd pfd = { assoc_fd, POLLIN, 0 };
                if (poll(&pfd, 1, 10) > 0 &&
                    (pfd.revents & (POLLHUP | POLLERR))) {
                    assoc_closed = true;
                    break;
                }
                char c;
                ssize_t n = recv(assoc_fd, &c, 1, MSG_DONTWAIT);
                if (n == 0) {
                    assoc_closed = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(assoc_closed,
                  "r6 departed inbound peer never reclaimed");
            CHECK(wait_stats(
                      t2, &NetTransportStats::connects_departed_closed,
                      1, 1000),
                  "r6 departed inbound close not counted");
            bool one_left = false;
            for (int i = 0; i < 200; i++) {
                if (net_transport_connection_count(t2) == 1) {
                    one_left = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(one_left,
                  "r6 unknown inbound wrongly reclaimed");
            struct pollfd upfd = { unknown_fd, POLLIN, 0 };
            int upr = poll(&upfd, 1, 300);
            CHECK(upr == 0 ||
                      !(upfd.revents & (POLLHUP | POLLERR)),
                  "r6 unknown inbound closed by server");
            assoc_fd_guard.run();
            unknown_fd_guard.run();
            net_transport_stop(t2);
            t2_guard.run();
            dm_s_guard.run();
            bus_s_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "r6 pin/inbound segment skipped\n");
        }
    }

    /* ── R7: 入站关联时序残窗 ────────────────────────────── */
    {
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            /* 入站先于 HELLO 连入，节点在同一对账周期内
             * joined 又 departed：旧实现关联永远打不上，
             * 连接无限期保留（可靠性席探针 3/3）。 */
            MessageBus* bus_u = message_bus_create("net_test_u");
            ScopeGuard bus_u_guard = guard_destroy(bus_u);
            DiscoveryManager* dm_u =
                discovery_create("zzz_r7self", CAP_SUBSCRIBER);
            ScopeGuard dm_u_guard = guard_destroy(dm_u);
            NetworkTransport* u =
                net_transport_create("0.0.0.0", 17860, bus_u, dm_u);
            ScopeGuard u_guard = guard_destroy(u);
            CHECK(u != nullptr && net_transport_start(u) == 0,
                  "start u");
            auto raw_connect_ip = [](const std::string& ip,
                                     uint16_t port) {
                int fd = socket(AF_INET, SOCK_STREAM, 0);
                if (fd < 0) return -1;
                struct sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(port);
                inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
                if (connect(fd, (struct sockaddr*)&addr,
                            sizeof(addr)) < 0) {
                    close(fd);
                    return -1;
                }
                return fd;
            };
            int early_fd = raw_connect_ip(local_ip, 17860);
            ScopeGuard early_fd_guard = guard_close(early_fd);
            CHECK(early_fd >= 0, "r7 early inbound connect");
            int unknown_fd = raw_connect_ip("127.0.0.1", 17860);
            ScopeGuard unknown_fd_guard = guard_close(unknown_fd);
            CHECK(unknown_fd >= 0, "r7 unknown inbound connect");
            bool two_conns = false;
            for (int i = 0; i < 200; i++) {
                if (net_transport_connection_count(u) == 2) {
                    two_conns = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(two_conns, "r7 inbound conns not accepted");
            BeaconOpts peer; peer.name = "aaa_r7peer";
            peer.pid = 4307; peer.port = 17861;
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5504);
            inet_pton(AF_INET, local_ip.c_str(), &from_peer.sin_addr);
            auto hello = build_beacon(peer);
            BeaconOpts bye = peer; bye.type = 2;
            auto bye_pkt = build_beacon(bye);
            /* HELLO+GOODBYE 同窗口，不等对账周期 */
            discovery_handle_packet(dm_u, hello.data(), hello.size(),
                                    &from_peer);
            discovery_handle_packet(dm_u, bye_pkt.data(),
                                    bye_pkt.size(), &from_peer);
            bool early_closed = false;
            for (int i = 0; i < 500; i++) {
                struct pollfd pfd = { early_fd, POLLIN, 0 };
                if (poll(&pfd, 1, 10) > 0 &&
                    (pfd.revents & (POLLHUP | POLLERR))) {
                    early_closed = true;
                    break;
                }
                char c;
                ssize_t n = recv(early_fd, &c, 1, MSG_DONTWAIT);
                if (n == 0) { early_closed = true; break; }
                usleep(10000);
            }
            CHECK(early_closed,
                  "r7 early inbound retained after departed");
            CHECK(wait_stats(
                      u, &NetTransportStats::connects_departed_closed,
                      1, 1000),
                  "r7 early inbound close not counted");
            bool one_left = false;
            for (int i = 0; i < 200; i++) {
                if (net_transport_connection_count(u) == 1) {
                    one_left = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(one_left, "r7 unknown inbound wrongly reclaimed");
            early_fd_guard.run();
            unknown_fd_guard.run();
            net_transport_stop(u);
            u_guard.run();
            dm_u_guard.run();
            bus_u_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "r7 inbound timing segment skipped\n");
        }
    }

    /* ── R7: PSK 双向挑战-应答 ───────────────────────────── */
    {
        /* 标准向量背书（FIPS 180-4 / RFC 4231），非自产自验 */
        uint8_t digest[32];
        kun_net_auth::sha256((const uint8_t*)"abc", 3, digest);
        const uint8_t sha_abc[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
            0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
            0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
        CHECK(std::memcmp(digest, sha_abc, 32) == 0,
              "sha256 abc vector mismatch");
        uint8_t hkey[20];
        std::memset(hkey, 0x0b, sizeof(hkey));
        kun_net_auth::hmac_sha256(hkey, 20,
                                  (const uint8_t*)"Hi There", 8,
                                  digest);
        const uint8_t hmac_tc1[32] = {
            0xb0,0x34,0x4c,0x61,0xd8,0xdb,0x38,0x53,
            0x5c,0xa8,0xaf,0xce,0xaf,0x0b,0xf1,0x2b,
            0x88,0x1d,0xc2,0x00,0xc9,0x83,0x3d,0xa7,
            0x26,0xe9,0x37,0x6c,0x2e,0x32,0xcf,0xf7};
        CHECK(std::memcmp(digest, hmac_tc1, 32) == 0,
              "hmac-sha256 RFC4231 case1 mismatch");

        const char* kPsk = "r7-test-psk-0123456789abcdef";
        std::atomic<int> auth_received{0};
        MessageBus* bus_v = message_bus_create("net_test_v");
        ScopeGuard bus_v_guard = guard_destroy(bus_v);
        MessageBus* bus_w = message_bus_create("net_test_w");
        ScopeGuard bus_w_guard = guard_destroy(bus_w);
        /* env 非法值 fail-closed：create 失败不退回明文。
         * R8：空串（变量未注入的典型形态）与纯空白占位
         * 同样拒绝——旧口径空串当未设置，明文帧直接投递
         * 且无日志。拒绝后合法 env 仍可 create（下方 v）。 */
        setenv("FLOW_NET_AUTH_PSK", "", 1);
        ScopeGuard env_vw_guard = guard_unsetenv("FLOW_NET_AUTH_PSK");
        CHECK(net_transport_create("127.0.0.1", 17870, bus_v,
                                   nullptr) == nullptr,
              "empty env psk silently downgraded to plaintext");
        setenv("FLOW_NET_AUTH_PSK", "                ", 1);
        CHECK(net_transport_create("127.0.0.1", 17870, bus_v,
                                   nullptr) == nullptr,
              "blank env psk accepted");
        /* R9：\v/\f 也是空白占位（旧判定漏这两格，
         * 16 个 \v/\f 交替被当真 PSK 接受） */
        setenv("FLOW_NET_AUTH_PSK",
               "\v\f\v\f\v\f\v\f\v\f\v\f\v\f\v\f", 1);
        CHECK(net_transport_create("127.0.0.1", 17870, bus_v,
                                   nullptr) == nullptr,
              "vt/ff blank env psk accepted");
        setenv("FLOW_NET_AUTH_PSK", "short", 1);
        CHECK(net_transport_create("127.0.0.1", 17870, bus_v,
                                   nullptr) == nullptr,
              "invalid env psk silently downgraded");
        /* env 合法值在 create 时启用（v 走 env，w 走 API） */
        setenv("FLOW_NET_AUTH_PSK", kPsk, 1);
        NetworkTransport* v =
            net_transport_create("127.0.0.1", 17870, bus_v, nullptr);
        ScopeGuard v_guard = guard_destroy(v);
        env_vw_guard.run();
        NetworkTransport* w =
            net_transport_create("127.0.0.1", 17871, bus_w, nullptr);
        ScopeGuard w_guard = guard_destroy(w);
        CHECK(v != nullptr && w != nullptr, "create v/w");
        /* 弱/空 PSK 拒绝且不清除；运行期换钥拒绝（下方） */
        CHECK(net_transport_set_auth_psk(w, "short") != 0,
              "short psk accepted");
        CHECK(net_transport_set_auth_psk(w, nullptr) != 0,
              "null psk accepted");
        CHECK(net_transport_set_auth_psk(
                  w, "                ") != 0,
              "blank psk accepted via API");
        CHECK(net_transport_set_auth_psk(
                  w, "\v\f\v\f\v\f\v\f\v\f\v\f\v\f\v\f") != 0,
              "vt/ff blank psk accepted via API");
        CHECK(net_transport_set_auth_psk(w, kPsk) == 0,
              "set psk w failed");
        CHECK(net_transport_bridge_topic(v, "net/auth") == 0,
              "bridge auth topic");
        CHECK(net_transport_allow_inbound_topic(w, "net/auth") == 0,
              "allow auth topic");
        message_bus_subscribe(bus_w, "net/auth", count_cb,
                              &auth_received);
        CHECK(net_transport_start(v) == 0 &&
              net_transport_start(w) == 0, "start v/w");
        CHECK(net_transport_set_auth_psk(v, kPsk) != 0,
              "runtime psk change accepted");
        /* 同钥：握手后正常投递 */
        CHECK(net_transport_connect(v, "127.0.0.1", 17871) == 0,
              "same-psk connect failed");
        CHECK(message_bus_publish(bus_v, "net/auth", "net_test",
                                  "secret", 6) == 0,
              "auth publish failed");
        CHECK(wait_until(auth_received, 1, 3000),
              "same-psk frame not delivered");

        /* raw 未认证注入：收到挑战后直接发帧冒充应答，
         * 被拒关连接、零投递、计数。 */
        int raw = raw_connect(17871);
        ScopeGuard raw_auth_guard = guard_close(raw);
        CHECK(raw >= 0, "auth raw connect failed");
        char challenge[36];
        ssize_t cn = recv(raw, challenge, sizeof(challenge), 0);
        CHECK(cn == 36 && std::memcmp(challenge, "KNA1", 4) == 0,
              "auth challenge not received");
        CHECK(send_all(raw, build_frame("net/auth", "evil",
                                        [](Message&) {})),
              "auth raw frame send failed");
        CHECK(conn_closed_by_server(raw),
              "unauthenticated raw conn not closed");
        raw_auth_guard.run();
        usleep(200000);
        CHECK(auth_received.load() == 1,
              "unauthenticated frame delivered");
        CHECK(wait_stats(w, &NetTransportStats::auth_rejected,
                         1, 2000),
              "auth reject not counted");

        /* R8 未认证洪水子上限 + 淘汰（R10 改最新，R11
         * 宽限）：20 条未认证连接至多同时占
         * NET_MAX_UNAUTH_CONNECTIONS 槽；宽限内无可淘
         * 汰者时后来者被拒（子上限硬顶，R11），洪水老
         * 化出宽限后合法同钥客户端靠淘汰宽限外最新者
         * 连入（静止洪水形态；动态 churn 边界见 R12 段）；
         * 未认证 peer 不计入 connection_count。 */
        {
            NetTransportStats w_before{};
            net_transport_get_stats(w, &w_before);
            int flood_fds[20];
            for (int& fd : flood_fds) fd = -1;
            ScopeGuard flood_fds_guard = guard_close(flood_fds);
            int challenges = 0;
            for (int i = 0; i < 20; i++) {
                flood_fds[i] = raw_connect(17871);
                CHECK(flood_fds[i] >= 0, "flood connect failed");
                char buf[36];
                ssize_t n = recv(flood_fds[i], buf, sizeof(buf), 0);
                if (n == 36 && std::memcmp(buf, "KNA1", 4) == 0)
                    challenges++;
            }
            CHECK(challenges == NET_MAX_UNAUTH_CONNECTIONS,
                  "unauth subcap not hard within grace");
            CHECK(net_transport_connection_count(w) == 1,
                  "unauth peers counted as connected");
            MessageBus* bus_z = message_bus_create("net_test_z");
            ScopeGuard bus_z_guard = guard_destroy(bus_z);
            NetworkTransport* z = net_transport_create(
                "127.0.0.1", 17874, bus_z, nullptr);
            ScopeGuard z_guard = guard_destroy(z);
            CHECK(z != nullptr, "create z");
            CHECK(net_transport_set_auth_psk(z, kPsk) == 0,
                  "set psk z failed");
            CHECK(net_transport_start(z) == 0, "start z");
            /* 洪水全在宽限内时合法 connect 被拒（硬顶），
             * 老化出宽限后重试靠淘汰连入。 */
            CHECK(net_transport_connect(z, "127.0.0.1", 17871) != 0,
                  "legit admitted over unauth subcap in grace");
            usleep((NET_AUTH_EVICT_GRACE_MS + 200) * 1000);
            CHECK(net_transport_connect(z, "127.0.0.1", 17871) == 0,
                  "legit client starved by unauth flood");
            CHECK(net_transport_connection_count(w) == 2,
                  "legit inbound not counted after auth");
            NetTransportStats w_after{};
            net_transport_get_stats(w, &w_after);
            CHECK(w_after.connections_rejected >=
                      w_before.connections_rejected + 5,
                  "unauth evictions not counted as rejected");
            flood_fds_guard.run();
            net_transport_stop(z);
            z_guard.run();
            bus_z_guard.run();
        }

        /* R9 混合满表饿死（两席亲跑实锤）：16 已认证 +
         * 16 未认证占满 32 时，旧顺序先查总上限直接拒
         * 绝合法新连接、淘汰根本不执行，滚动维持未认
         * 证洪水即可确定性饿死。现淘汰判定排在总上限
         * 之前，合法新连接靠淘汰最新未认证连入。此时 w
         * 已有 2 条已认证入站（v、z 已停——z 停后其入
         * 站随对端关闭回收，故先等计数落回 1 再补 15
         * 条 raw 认证入站凑 16）。 */
        {
            for (int i = 0; i < 200 &&
                        net_transport_connection_count(w) != 1; i++)
                usleep(10000);
            CHECK(net_transport_connection_count(w) == 1,
                  "mixed-occupancy baseline not settled");
            int auth_fds[15];
            for (int& fd : auth_fds) fd = -1;
            ScopeGuard auth_fds_guard = guard_close(auth_fds);
            for (int i = 0; i < 15; i++) {
                int fd = raw_connect(17871);
                auth_fds[i] = fd;  /* 先登记，CHECK 失败也关得掉 */
                CHECK(fd >= 0, "raw auth connect failed");
                uint8_t challenge[36];
                ssize_t cn = recv(fd, challenge,
                                  sizeof(challenge), 0);
                CHECK(cn == 36 &&
                      std::memcmp(challenge, "KNA1", 4) == 0,
                      "raw auth challenge missing");
                uint8_t client_nonce[32];
                for (int j = 0; j < 32; j++)
                    client_nonce[j] = (uint8_t)(i * 32 + j + 1);
                std::string msg = "kun-net-auth-v1/client";
                msg.append((const char*)challenge + 4, 32);
                msg.append((const char*)client_nonce, 32);
                uint8_t proof[32];
                kun_net_auth::hmac_sha256(
                    (const uint8_t*)kPsk, std::strlen(kPsk),
                    (const uint8_t*)msg.data(), msg.size(),
                    proof);
                std::string resp = "KNA2";
                resp.append((const char*)client_nonce, 32);
                resp.append((const char*)proof, 32);
                CHECK(send_all(fd, resp), "raw auth resp failed");
                uint8_t kna3[36];
                ssize_t pn = recv(fd, kna3, sizeof(kna3), 0);
                CHECK(pn == 36 &&
                      std::memcmp(kna3, "KNA3", 4) == 0,
                      "raw auth not accepted");
            }
            CHECK(net_transport_connection_count(w) == 16,
                  "mixed-occupancy auth count != 16");
            int flood2[16];
            for (int& fd : flood2) fd = -1;
            ScopeGuard flood2_guard = guard_close(flood2);
            for (int i = 0; i < 16; i++) {
                flood2[i] = raw_connect(17871);
                CHECK(flood2[i] >= 0, "mixed flood connect failed");
                char buf[36];
                CHECK(recv(flood2[i], buf, sizeof(buf), 0) == 36,
                      "mixed flood challenge missing");
            }
            /* 32 槽满：16 已认证 + 16 未认证 */
            NetTransportStats w_before{};
            net_transport_get_stats(w, &w_before);
            MessageBus* bus_z2 = message_bus_create("net_test_z2");
            ScopeGuard bus_z2_guard = guard_destroy(bus_z2);
            NetworkTransport* z2 = net_transport_create(
                "127.0.0.1", 17875, bus_z2, nullptr);
            ScopeGuard z2_guard = guard_destroy(z2);
            CHECK(z2 != nullptr, "create z2");
            CHECK(net_transport_set_auth_psk(z2, kPsk) == 0,
                  "set psk z2 failed");
            CHECK(net_transport_start(z2) == 0, "start z2");
            /* R11 宽限：洪水老化出宽限后合法靠淘汰连入
             * （宽限内无可淘汰者时拒绝，见 R8 段）。 */
            usleep((NET_AUTH_EVICT_GRACE_MS + 200) * 1000);
            CHECK(net_transport_connect(z2, "127.0.0.1", 17871) == 0,
                  "legit client starved by mixed occupancy");
            CHECK(net_transport_connection_count(w) == 17,
                  "mixed-occupancy legit inbound not counted");
            NetTransportStats w_after{};
            net_transport_get_stats(w, &w_after);
            CHECK(w_after.connections_rejected >=
                      w_before.connections_rejected + 1,
                  "mixed-occupancy eviction not counted");
            auth_fds_guard.run();
            flood2_guard.run();
            net_transport_stop(z2);
            z2_guard.run();
            bus_z2_guard.run();
        }

        /* R10 淘汰公平 + 入站 EOF 分账：慢合法握手先到
         * （应答延迟约 800ms，跨机 RTT/调度形态），随后
         * 16 条未认证洪水触发子上限淘汰——旧口径淘汰最
         * 旧者恰好先踢合法者（两席亲跑实锤），现淘汰最
         * 新者，洪水后来者踢自己人，合法者应答后仍完
         * 成握手。入站读挑战后直接断开（EOF）计
         * auth_rejected，与出站 EOF/坏 magic 同口径。 */
        {
            for (int i = 0; i < 200 &&
                        net_transport_connection_count(w) != 1; i++)
                usleep(10000);
            CHECK(net_transport_connection_count(w) == 1,
                  "r10 baseline not settled");
            int slow_legit = raw_connect(17871);
            ScopeGuard slow_legit_guard = guard_close(slow_legit);
            CHECK(slow_legit >= 0, "slow legit connect failed");
            uint8_t challenge[36];
            CHECK(recv(slow_legit, challenge,
                       sizeof(challenge), 0) == 36 &&
                  std::memcmp(challenge, "KNA1", 4) == 0,
                  "slow legit challenge missing");
            int flood3[16];
            for (int& fd : flood3) fd = -1;
            ScopeGuard flood3_guard = guard_close(flood3);
            int flood3_challenges = 0;
            for (int i = 0; i < 16; i++) {
                flood3[i] = raw_connect(17871);
                CHECK(flood3[i] >= 0, "r10 flood connect failed");
                char buf[36];
                if (recv(flood3[i], buf, sizeof(buf), 0) == 36)
                    flood3_challenges++;
            }
            /* 合法者占 1 未认证槽，洪水前 15 条入表凑满
             * 子上限，第 16 条宽限内无可淘汰者被拒。 */
            CHECK(flood3_challenges == 15,
                  "r10 flood subcap/grace mismatch");
            usleep(800000);  /* 慢应答：仍在 2s 握手预算内 */
            uint8_t client_nonce[32];
            for (int j = 0; j < 32; j++)
                client_nonce[j] = (uint8_t)(j + 7);
            std::string msg = "kun-net-auth-v1/client";
            msg.append((const char*)challenge + 4, 32);
            msg.append((const char*)client_nonce, 32);
            uint8_t proof[32];
            kun_net_auth::hmac_sha256(
                (const uint8_t*)kPsk, std::strlen(kPsk),
                (const uint8_t*)msg.data(), msg.size(), proof);
            std::string resp = "KNA2";
            resp.append((const char*)client_nonce, 32);
            resp.append((const char*)proof, 32);
            CHECK(send_all(slow_legit, resp),
                  "slow legit resp send failed (evicted?)");
            uint8_t kna3[36];
            struct timeval tv{3, 0};
            setsockopt(slow_legit, SOL_SOCKET, SO_RCVTIMEO,
                       &tv, sizeof(tv));
            ssize_t pn = recv(slow_legit, kna3, sizeof(kna3), 0);
            CHECK(pn == 36 &&
                  std::memcmp(kna3, "KNA3", 4) == 0,
                  "slow legit evicted by later flood");
            CHECK(net_transport_connection_count(w) == 2,
                  "slow legit not counted after auth");
            flood3_guard.run();
            slow_legit_guard.run();
            /* 等洪水 EOF 计数落账再取基线，防假阳性 */
            usleep(500000);
            /* 入站 EOF：读挑战后直接断开计 auth_rejected */
            NetTransportStats w_before{};
            net_transport_get_stats(w, &w_before);
            int eof_fd = raw_connect(17871);
            ScopeGuard eof_fd_guard = guard_close(eof_fd);
            CHECK(eof_fd >= 0, "eof probe connect failed");
            char buf[36];
            CHECK(recv(eof_fd, buf, sizeof(buf), 0) == 36,
                  "eof probe challenge missing");
            eof_fd_guard.run();
            CHECK(wait_stats(w, &NetTransportStats::auth_rejected,
                             w_before.auth_rejected + 1, 2000),
                  "inbound EOF not counted as auth_rejected");
        }

        /* R11 淘汰宽限：合法者后到（洪水预先占位且已
         * 老化出宽限），其后 churn 连接曾确定性淘汰最
         * 新的合法者（R10 两席亲跑实锤）；现合法者宽限
         * 内不可淘汰，churn 淘汰宽限外洪水，合法者应
         * 答延迟约 700ms 仍完成握手。 */
        {
            for (int i = 0; i < 200 &&
                        net_transport_connection_count(w) != 1; i++)
                usleep(10000);
            CHECK(net_transport_connection_count(w) == 1,
                  "r11 baseline not settled");
            usleep(300000);  /* 等上一段未认证残留回收 */
            int flood4[15];
            for (int& fd : flood4) fd = -1;
            ScopeGuard flood4_guard = guard_close(flood4);
            for (int i = 0; i < 15; i++) {
                flood4[i] = raw_connect(17871);
                CHECK(flood4[i] >= 0, "r11 flood connect failed");
                char buf[36];
                CHECK(recv(flood4[i], buf, sizeof(buf), 0) == 36,
                      "r11 flood challenge missing");
            }
            /* 洪水老化出宽限（仍在 2s 握手预算内） */
            usleep((NET_AUTH_EVICT_GRACE_MS + 100) * 1000);
            NetTransportStats w_before{};
            net_transport_get_stats(w, &w_before);
            int late_legit = raw_connect(17871);
            ScopeGuard late_legit_guard = guard_close(late_legit);
            CHECK(late_legit >= 0, "late legit connect failed");
            uint8_t challenge[36];
            CHECK(recv(late_legit, challenge,
                       sizeof(challenge), 0) == 36 &&
                  std::memcmp(challenge, "KNA1", 4) == 0,
                  "late legit challenge missing");
            int churn[3];
            for (int& fd : churn) fd = -1;
            ScopeGuard churn_fds_guard = guard_close(churn);
            for (int i = 0; i < 3; i++) {
                churn[i] = raw_connect(17871);
                CHECK(churn[i] >= 0, "churn connect failed");
                char buf[36];
                CHECK(recv(churn[i], buf, sizeof(buf), 0) == 36,
                      "churn challenge missing (no eviction?)");
            }
            usleep(700000);  /* 慢应答：宽限内完成 */
            uint8_t client_nonce[32];
            for (int j = 0; j < 32; j++)
                client_nonce[j] = (uint8_t)(j + 11);
            std::string msg = "kun-net-auth-v1/client";
            msg.append((const char*)challenge + 4, 32);
            msg.append((const char*)client_nonce, 32);
            uint8_t proof[32];
            kun_net_auth::hmac_sha256(
                (const uint8_t*)kPsk, std::strlen(kPsk),
                (const uint8_t*)msg.data(), msg.size(), proof);
            std::string resp = "KNA2";
            resp.append((const char*)client_nonce, 32);
            resp.append((const char*)proof, 32);
            CHECK(send_all(late_legit, resp),
                  "late legit resp send failed (evicted?)");
            uint8_t kna3[36];
            struct timeval tv{3, 0};
            setsockopt(late_legit, SOL_SOCKET, SO_RCVTIMEO,
                       &tv, sizeof(tv));
            ssize_t pn = recv(late_legit, kna3, sizeof(kna3), 0);
            CHECK(pn == 36 &&
                  std::memcmp(kna3, "KNA3", 4) == 0,
                  "late legit evicted by churn in grace");
            CHECK(net_transport_connection_count(w) == 2,
                  "late legit not counted after auth");
            NetTransportStats w_after{};
            net_transport_get_stats(w, &w_after);
            CHECK(w_after.connections_rejected >=
                      w_before.connections_rejected + 3,
                  "churn evictions not counted");
            flood4_guard.run();
            churn_fds_guard.run();
            late_legit_guard.run();
            usleep(500000);  /* EOF/超时计数落账 */
        }

        /* R12 动态 churn 边界：洪水不是静止的，churn
         * 每 200ms 尝试新连接（准入率约 5/s，低于
         * 子上限/宽限=16/s 阈值），合法客户端每 250ms
         * 重试。旧「重试必胜」证明只覆盖静止洪水；本段
         * 验有界 churn 下老化槽持续出现、合法重试在
         * churn 仍活跃时连入。持续 churn 准入率达到
         * 16/s 可维持全表宽限内，仍可饿死（头文件明说，
         * 不在本段宣称根除）。 */
        {
            for (int i = 0; i < 200 &&
                        net_transport_connection_count(w) != 1; i++)
                usleep(10000);
            CHECK(net_transport_connection_count(w) == 1,
                  "r12 churn baseline not settled");
            usleep(300000);
            int flood5[NET_MAX_UNAUTH_CONNECTIONS];
            for (int& fd : flood5) fd = -1;
            ScopeGuard flood5_guard = guard_close(flood5);
            for (int i = 0; i < NET_MAX_UNAUTH_CONNECTIONS; i++) {
                flood5[i] = raw_connect(17871);
                CHECK(flood5[i] >= 0, "r12 flood connect failed");
                char buf[36];
                CHECK(recv(flood5[i], buf, sizeof(buf), 0) == 36,
                      "r12 flood challenge missing");
            }
            MessageBus* bus_z3 = message_bus_create("net_test_z3");
            ScopeGuard bus_z3_guard = guard_destroy(bus_z3);
            NetworkTransport* z3 = net_transport_create(
                "127.0.0.1", 17876, bus_z3, nullptr);
            ScopeGuard z3_guard = guard_destroy(z3);
            CHECK(z3 != nullptr, "create z3");
            CHECK(net_transport_set_auth_psk(z3, kPsk) == 0,
                  "set psk z3 failed");
            CHECK(net_transport_start(z3) == 0, "start z3");
            std::atomic<bool> churn_stop{false};
            std::atomic<int> churn_attempts{0};
            std::atomic<int> churn_admitted{0};
            std::thread churn([&]() {
                std::vector<int> held;
                while (!churn_stop.load()) {
                    churn_attempts++;
                    int fd = raw_connect(17871);
                    if (fd >= 0) {
                        struct timeval tv{0, 300000};
                        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                                   &tv, sizeof(tv));
                        char buf[36];
                        if (recv(fd, buf, sizeof(buf), 0) == 36) {
                            churn_admitted++;
                            held.push_back(fd);
                        } else {
                            close(fd);
                        }
                    }
                    usleep(200000);
                }
                for (int fd : held) close(fd);
            });
            ScopeGuard churn_guard([&] {
                churn_stop.store(true);
                if (churn.joinable()) churn.join();
            });
            auto churn_t0 = std::chrono::steady_clock::now();
            int legit_attempts = 0;
            bool legit_ok = false;
            while (std::chrono::duration_cast<
                       std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() -
                       churn_t0).count() < 5000) {
                legit_attempts++;
                if (net_transport_connect(
                        z3, "127.0.0.1", 17871) == 0) {
                    legit_ok = true;
                    break;
                }
                usleep(250000);
            }
            auto churn_elapsed = std::chrono::duration_cast<
                std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - churn_t0).count();
            churn_guard.run();
            CHECK(legit_ok,
                  "legit retry starved by bounded churn");
            CHECK(legit_attempts >= 2,
                  "r12 legit did not need retry");
            CHECK(churn_attempts.load() >= 5,
                  "r12 churn was not actually dynamic");
            CHECK(churn_elapsed >= 700,
                  "r12 legit admitted before flood aged");
            CHECK(net_transport_connection_count(w) == 2,
                  "r12 legit inbound not counted");
            flood5_guard.run();
            net_transport_stop(z3);
            z3_guard.run();
            bus_z3_guard.run();
            usleep(500000);
        }

        /* R8 入站握手超时分账：读挑战后不回话，deadline
         * 到期被关，计 auth_timeouts 不计 auth_rejected。 */
        {
            NetTransportStats w_before{};
            net_transport_get_stats(w, &w_before);
            int slow = raw_connect(17871);
            ScopeGuard slow_guard = guard_close(slow);
            CHECK(slow >= 0, "slow auth connect failed");
            char buf[36];
            CHECK(recv(slow, buf, sizeof(buf), 0) == 36,
                  "slow auth challenge not received");
            struct timeval tv{5, 0};
            setsockopt(slow, SOL_SOCKET, SO_RCVTIMEO, &tv,
                       sizeof(tv));
            auto t0 = std::chrono::steady_clock::now();
            char c;
            ssize_t n = recv(slow, &c, 1, 0);
            auto elapsed = std::chrono::duration_cast<
                std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            CHECK(n <= 0, "unauth conn not closed at deadline");
            CHECK(elapsed >= 1500,
                  "unauth conn closed before auth deadline");
            slow_guard.run();
            CHECK(wait_stats(w, &NetTransportStats::auth_timeouts,
                             w_before.auth_timeouts + 1, 2000),
                  "inbound auth timeout not counted separately");
            NetTransportStats w_after{};
            net_transport_get_stats(w, &w_after);
            CHECK(w_after.auth_rejected == w_before.auth_rejected,
                  "auth timeout misaccounted as rejected");
        }

        /* 错钥客户端：connect 据实失败 */
        MessageBus* bus_x = message_bus_create("net_test_x");
        ScopeGuard bus_x_guard = guard_destroy(bus_x);
        NetworkTransport* x =
            net_transport_create("127.0.0.1", 17872, bus_x, nullptr);
        ScopeGuard x_guard = guard_destroy(x);
        CHECK(x != nullptr, "create x");
        CHECK(net_transport_set_auth_psk(
                  x, "wrong-psk-0123456789abcdef00") == 0,
              "set wrong psk failed");
        CHECK(net_transport_start(x) == 0, "start x");
        CHECK(net_transport_connect(x, "127.0.0.1", 17871) != 0,
              "wrong-psk connect false success");
        usleep(200000);
        CHECK(auth_received.load() == 1,
              "wrong-psk frame delivered");

        /* 单侧配置：auth 客户端连明文服务器不降级 */
        MessageBus* bus_y = message_bus_create("net_test_y");
        ScopeGuard bus_y_guard = guard_destroy(bus_y);
        NetworkTransport* y =
            net_transport_create("127.0.0.1", 17873, bus_y, nullptr);
        ScopeGuard y_guard = guard_destroy(y);
        CHECK(y != nullptr && net_transport_start(y) == 0,
              "start y");
        CHECK(net_transport_connect(x, "127.0.0.1", 17873) != 0,
              "auth client downgraded to plaintext server");

        net_transport_stop(x);
        x_guard.run();
        net_transport_stop(y);
        y_guard.run();
        net_transport_stop(v);
        net_transport_stop(w);
        v_guard.run();
        w_guard.run();
        bus_v_guard.run();
        bus_w_guard.run();
        bus_x_guard.run();
        bus_y_guard.run();
    }

    /* ── R8: 握手预算独立于 connect 超时 + 超时分账 ─────── */
    {
        const char* kPsk = "r7-test-psk-0123456789abcdef";
        /* 出站握手超时：假服务器 accept 后不发挑战，
         * connect 在 NET_AUTH_TIMEOUT_MS 后据实失败，
         * 计 auth_timeouts 不计 auth_rejected。 */
        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        ScopeGuard listen_fd_guard = guard_close(listen_fd);
        CHECK(listen_fd >= 0, "r8 listen socket failed");
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                   sizeof(reuse));
        struct sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(17882);
        inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                   sizeof(saddr)) == 0 &&
              listen(listen_fd, 4) == 0, "r8 listen failed");
        std::atomic<bool> srv_stop{false};
        std::thread srv([&]() {
            struct pollfd pfd = { listen_fd, POLLIN, 0 };
            if (poll(&pfd, 1, 5000) <= 0) return;
            int c = accept(listen_fd, nullptr, nullptr);
            if (c < 0) return;
            while (!srv_stop.load()) usleep(10000);
            close(c);
        });
        ScopeGuard srv_guard([&] {
            srv_stop.store(true);
            if (srv.joinable()) srv.join();
        });
        MessageBus* bus_r8 = message_bus_create("net_test_r8");
        ScopeGuard bus_r8_guard = guard_destroy(bus_r8);
        NetworkTransport* r8 = net_transport_create(
            "127.0.0.1", 17883, bus_r8, nullptr);
        ScopeGuard r8_guard = guard_destroy(r8);
        CHECK(r8 != nullptr, "create r8");
        CHECK(net_transport_set_auth_psk(r8, kPsk) == 0,
              "set psk r8 failed");
        CHECK(net_transport_start(r8) == 0, "start r8");
        auto t0 = std::chrono::steady_clock::now();
        CHECK(net_transport_connect(r8, "127.0.0.1", 17882) != 0,
              "silent-server auth connect false success");
        auto elapsed = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(elapsed >= 1800 && elapsed < 4000,
              "outbound auth timeout off budget");
        NetTransportStats r8st{};
        net_transport_get_stats(r8, &r8st);
        CHECK(r8st.auth_timeouts == 1 && r8st.auth_rejected == 0,
              "outbound auth timeout misaccounted");
        srv_guard.run();
        listen_fd_guard.run();
        net_transport_stop(r8);
        r8_guard.run();
        bus_r8_guard.run();
    }
    {
        /* 自动建连慢握手：服务器延迟 800ms 才发挑战
         * （> 自动 TCP 预算 500ms、< 握手预算 2s），
         * 自动建连仍须成功——旧口径 TCP+握手共用 500ms
         * 必失败并误记 auth_rejected 进退避。 */
        const char* kPsk = "r7-test-psk-0123456789abcdef";
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
            ScopeGuard listen_fd_guard = guard_close(listen_fd);
            CHECK(listen_fd >= 0, "r8 auto listen socket failed");
            int reuse = 1;
            setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR,
                       &reuse, sizeof(reuse));
            struct sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(17880);
            saddr.sin_addr.s_addr = INADDR_ANY;
            CHECK(bind(listen_fd, (struct sockaddr*)&saddr,
                       sizeof(saddr)) == 0 &&
                  listen(listen_fd, 4) == 0,
                  "r8 auto listen failed");
            std::atomic<bool> srv_ok{false};
            std::thread srv([&]() {
                struct pollfd pfd = { listen_fd, POLLIN, 0 };
                if (poll(&pfd, 1, 8000) <= 0) return;
                int c = accept(listen_fd, nullptr, nullptr);
                if (c < 0) return;
                struct timeval tv{5, 0};
                setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv,
                           sizeof(tv));
                usleep(800000);  /* 慢挑战：超自动 TCP 预算 */
                uint8_t server_nonce[32];
                std::memset(server_nonce, 0x42,
                            sizeof(server_nonce));
                std::string challenge("KNA1", 4);
                challenge.append((const char*)server_nonce, 32);
                if (!send_all(c, challenge)) { close(c); return; }
                uint8_t resp[68];
                size_t got = 0;
                while (got < sizeof(resp)) {
                    ssize_t n = recv(c, resp + got,
                                     sizeof(resp) - got, 0);
                    if (n <= 0) { close(c); return; }
                    got += (size_t)n;
                }
                if (std::memcmp(resp, "KNA2", 4) != 0) {
                    close(c);
                    return;
                }
                std::string msg("kun-net-auth-v1/server");
                msg.append((const char*)resp + 4, 32);
                msg.append((const char*)server_nonce, 32);
                uint8_t proof[32];
                kun_net_auth::hmac_sha256(
                    (const uint8_t*)kPsk, std::strlen(kPsk),
                    (const uint8_t*)msg.data(), msg.size(),
                    proof);
                std::string proof_msg("KNA3", 4);
                proof_msg.append((const char*)proof, 32);
                if (!send_all(c, proof_msg)) { close(c); return; }
                srv_ok.store(true);
                char sink[256];
                while (recv(c, sink, sizeof(sink), 0) > 0) {}
                close(c);
            });
            ScopeGuard srv_guard = guard_join(srv);
            MessageBus* bus_a = message_bus_create("net_test_r8a");
            ScopeGuard bus_r8a_guard = guard_destroy(bus_a);
            DiscoveryManager* dm_a =
                discovery_create("aaa_r8auto", CAP_SUBSCRIBER);
            ScopeGuard dm_a_guard = guard_destroy(dm_a);
            NetworkTransport* a = net_transport_create(
                "127.0.0.1", 17881, bus_a, dm_a);
            ScopeGuard a_r8_guard = guard_destroy(a);
            CHECK(a != nullptr, "create r8 auto");
            CHECK(net_transport_set_auth_psk(a, kPsk) == 0,
                  "set psk r8 auto failed");
            CHECK(net_transport_start(a) == 0, "start r8 auto");
            BeaconOpts peer; peer.name = "zzz_r8peer";
            peer.pid = 4308; peer.port = 17880;
            auto ppkt = build_beacon(peer);
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5505);
            inet_pton(AF_INET, local_ip.c_str(),
                      &from_peer.sin_addr);
            discovery_handle_packet(dm_a, ppkt.data(),
                                    ppkt.size(), &from_peer);
            bool connected = false;
            for (int i = 0; i < 600; i++) {
                if (net_transport_connection_count(a) == 1) {
                    connected = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(connected,
                  "auto-connect slow handshake failed (budget)");
            CHECK(srv_ok.load(), "r8 auto server handshake bad");
            NetTransportStats ast{};
            net_transport_get_stats(a, &ast);
            CHECK(ast.auth_rejected == 0 &&
                      ast.auth_timeouts == 0,
                  "slow-but-valid handshake misaccounted");
            net_transport_stop(a);
            a_r8_guard.run();
            srv_guard.run();
            listen_fd_guard.run();
            dm_a_guard.run();
            bus_r8a_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "r8 auto slow-handshake segment skipped\n");
        }
    }

    /* ── R11: 未认证半帧停滞分账 + 在途建连上限 ───────── */
    {
        const char* kPsk = "r7-test-psk-0123456789abcdef";
        /* partial 超时（idle/6=100ms）短于握手预算：
         * 未认证 peer 发半截应答停滞被回收，计
         * auth_timeouts 不计 auth_rejected。 */
        setenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS", "600", 1);
        ScopeGuard env_r11p_guard =
            guard_unsetenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
        MessageBus* bus_p = message_bus_create("net_test_r11p");
        ScopeGuard bus_r11p_guard = guard_destroy(bus_p);
        NetworkTransport* p = net_transport_create(
            "127.0.0.1", 17884, bus_p, nullptr);
        ScopeGuard p_r11_guard = guard_destroy(p);
        env_r11p_guard.run();
        CHECK(p != nullptr, "create r11 partial");
        CHECK(net_transport_set_auth_psk(p, kPsk) == 0,
              "set psk r11 partial failed");
        CHECK(net_transport_start(p) == 0, "start r11 partial");
        int raw = raw_connect(17884);
        ScopeGuard raw_r11_guard = guard_close(raw);
        CHECK(raw >= 0, "r11 partial connect failed");
        char buf[36];
        CHECK(recv(raw, buf, sizeof(buf), 0) == 36,
              "r11 partial challenge missing");
        CHECK(send_all(raw, std::string("KNA2partial!", 12)),
              "r11 partial send failed");
        struct timeval tv{3, 0};
        setsockopt(raw, SOL_SOCKET, SO_RCVTIMEO, &tv,
                   sizeof(tv));
        auto t0 = std::chrono::steady_clock::now();
        char c;
        ssize_t n = recv(raw, &c, 1, 0);
        auto elapsed = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(n <= 0, "unauth partial conn not closed");
        CHECK(elapsed < 1500,
              "unauth partial not closed before auth deadline");
        raw_r11_guard.run();
        CHECK(wait_stats(p, &NetTransportStats::auth_timeouts,
                         1, 2000),
              "unauth partial stall not counted auth_timeouts");
        NetTransportStats pst{};
        net_transport_get_stats(p, &pst);
        CHECK(pst.auth_rejected == 0,
              "unauth partial stall misaccounted as rejected");
        net_transport_stop(p);
        p_r11_guard.run();
        bus_r11p_guard.run();
    }
    {
        /* R11 在途建连上限 + R12 分账预留/精确断言：
         * 手动 owner 至多占 24 个 claim（给 8 个自动
         * worker 留额度），超额 16 个立即本地准入拒绝；
         * 占满手动额度时自动建连仍靠预留额度连入，
         * 不被手动洪水占满。旧负例只断言 rejected>=1，
         * 证明不了上限数值、拒绝是否立即、自动是否饿死。 */
        const char* kPsk = "r7-test-psk-0123456789abcdef";
        int listeners[40];
        for (int& fd : listeners) fd = -1;
        ScopeGuard listeners_guard = guard_close(listeners);
        for (int i = 0; i < 40; i++) {
            listeners[i] = socket(AF_INET, SOCK_STREAM, 0);
            CHECK(listeners[i] >= 0, "claim-cap listen socket");
            int reuse = 1;
            setsockopt(listeners[i], SOL_SOCKET, SO_REUSEADDR,
                       &reuse, sizeof(reuse));
            struct sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons((uint16_t)(19100 + i));
            inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
            CHECK(bind(listeners[i],
                       (struct sockaddr*)&saddr,
                       sizeof(saddr)) == 0 &&
                  listen(listeners[i], 4) == 0,
                  "claim-cap listen failed");
        }
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        MessageBus* bus_c = message_bus_create("net_test_r11c");
        ScopeGuard bus_r11c_guard = guard_destroy(bus_c);
        DiscoveryManager* dm_c =
            discovery_create("aaa_r12claim", CAP_SUBSCRIBER);
        ScopeGuard dm_c_guard = guard_destroy(dm_c);
        NetworkTransport* ct = net_transport_create(
            "127.0.0.1", 17885, bus_c, dm_c);
        ScopeGuard ct_guard = guard_destroy(ct);
        CHECK(ct != nullptr, "create claim-cap");
        CHECK(net_transport_set_auth_psk(ct, kPsk) == 0,
              "set psk claim-cap failed");
        CHECK(net_transport_start(ct) == 0, "start claim-cap");
        NetTransportStats c_before{};
        net_transport_get_stats(ct, &c_before);

        constexpr int kManualClaimCap =
            NET_MAX_CONNECTIONS - 8;  /* 8 = 自动 worker 数 */
        std::atomic<int> manual_done{0};
        std::atomic<int> manual_failures{0};
        std::atomic<long long> manual_min_ms{1000000};
        std::vector<std::thread> manual_threads;
        ScopeGuard manual_threads_guard = guard_join(manual_threads);
        auto manual_t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kManualClaimCap; i++) {
            manual_threads.emplace_back([&, i]() {
                auto t0 = std::chrono::steady_clock::now();
                int rc = net_transport_connect(
                    ct, "127.0.0.1", (uint16_t)(19100 + i));
                auto ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                long long prev = manual_min_ms.load();
                while (ms < prev &&
                       !manual_min_ms.compare_exchange_weak(
                           prev, ms)) {}
                if (rc != 0) manual_failures++;
                manual_done++;
            });
        }
        /* 等 24 条手动 TCP 全到监听队列：claim 在 socket
         * connect 前已占位，此时手动额度确定占满，不靠
         * sleep 猜线程调度。 */
        for (int i = 0; i < kManualClaimCap; i++) {
            struct pollfd pfd = { listeners[i], POLLIN, 0 };
            CHECK(poll(&pfd, 1, 3000) > 0 &&
                      (pfd.revents & POLLIN),
                  "manual claim connection not established");
        }
        CHECK(manual_done.load() == 0,
              "silent manual claims finished early");

        std::atomic<int> excess_failures{0};
        std::atomic<long long> excess_max_ms{0};
        std::vector<std::thread> excess_threads;
        ScopeGuard excess_threads_guard = guard_join(excess_threads);
        for (int i = kManualClaimCap; i < 40; i++) {
            excess_threads.emplace_back([&, i]() {
                auto t0 = std::chrono::steady_clock::now();
                int rc = net_transport_connect(
                    ct, "127.0.0.1", (uint16_t)(19100 + i));
                auto ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                long long prev = excess_max_ms.load();
                while (ms > prev &&
                       !excess_max_ms.compare_exchange_weak(
                           prev, ms)) {}
                if (rc != 0) excess_failures++;
            });
        }
        excess_threads_guard.run();
        CHECK(excess_failures.load() == 40 - kManualClaimCap,
              "excess manual claims not all rejected");
        CHECK(excess_max_ms.load() < 1000,
              "excess manual claims not rejected immediately");
        CHECK(manual_done.load() == 0,
              "manual claims released before excess check");
        NetTransportStats c_mid{};
        net_transport_get_stats(ct, &c_mid);
        CHECK(c_mid.connections_rejected ==
                  c_before.connections_rejected +
                      (40 - kManualClaimCap),
              "claim-cap rejected count not exact");
        CHECK(c_mid.connects_failed ==
                  c_before.connects_failed +
                      (40 - kManualClaimCap),
              "manual local-admission failure count not exact");

        /* 自动预留：手动额度占满时，discovery 自动建连
         * 仍须连入合法同钥对端，且不新增拒绝/失败计数。 */
        MessageBus* bus_srv = nullptr;
        /* 条件创建：按引用捕获，赋值后 CHECK 失败也销毁得到 */
        ScopeGuard bus_srv_guard(
            [&bus_srv] { message_bus_destroy(bus_srv); });
        NetworkTransport* srv = nullptr;
        ScopeGuard srv_guard(
            [&srv] { net_transport_destroy(srv); });
        if (!local_ip.empty()) {
            bus_srv = message_bus_create("net_test_r12srv");
            srv = net_transport_create(
                local_ip.c_str(), 17887, bus_srv, nullptr);
            CHECK(srv != nullptr, "create claim reserve server");
            CHECK(net_transport_set_auth_psk(srv, kPsk) == 0,
                  "set psk claim reserve server failed");
            CHECK(net_transport_start(srv) == 0,
                  "start claim reserve server");
            BeaconOpts peer;
            peer.name = "zzz_r12peer";
            peer.pid = 4312;
            peer.port = 17887;
            auto ppkt = build_beacon(peer);
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5505);
            inet_pton(AF_INET, local_ip.c_str(),
                      &from_peer.sin_addr);
            discovery_handle_packet(dm_c, ppkt.data(),
                                    ppkt.size(), &from_peer);
            bool auto_connected = false;
            for (int i = 0; i < 100; i++) {
                if (net_transport_connection_count(ct) == 1) {
                    auto_connected = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(auto_connected,
                  "auto-connect starved by manual claims");
            CHECK(manual_done.load() == 0,
                  "auto-connect only succeeded after manual release");
            NetTransportStats c_auto{};
            net_transport_get_stats(ct, &c_auto);
            CHECK(c_auto.connections_rejected ==
                      c_mid.connections_rejected,
                  "auto reserve connect was rejected");
            CHECK(c_auto.connects_failed ==
                      c_mid.connects_failed,
                  "auto reserve connect polluted failure count");
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "claim reserve segment skipped\n");
        }

        manual_threads_guard.run();
        auto elapsed = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - manual_t0).count();
        CHECK(manual_failures.load() == kManualClaimCap,
              "admitted manual silent connects not all failed");
        CHECK(manual_min_ms.load() >= 1500,
              "admitted manual claims did not wait handshake");
        CHECK(elapsed < 4000, "claim-cap segment too slow");
        NetTransportStats c_after{};
        net_transport_get_stats(ct, &c_after);
        CHECK(c_after.connections_rejected ==
                  c_before.connections_rejected +
                      (40 - kManualClaimCap),
              "final claim-cap rejected count not exact");
        CHECK(c_after.connects_failed ==
                  c_before.connects_failed + 40,
              "final claim-cap failure count not exact");
        if (srv) {
            CHECK(net_transport_connection_count(ct) == 1,
                  "auto reserve connection lost");
            net_transport_stop(srv);
            srv_guard.run();
            bus_srv_guard.run();
        }
        listeners_guard.run();
        net_transport_stop(ct);
        ct_guard.run();
        dm_c_guard.run();
        bus_r11c_guard.run();
    }

    /* R12 本地准入不污染自动退避：连接表被 32 条手动
     * 连接占满时，自动目标每次尝试都是本地准入拒绝，
     * 不得增 failures 进指数退避、不得计 connects_failed；
     * 释放一个槽后自动建连须在短间隔重试内连入（旧
     * 口径 failures 累积后退避可达秒级以上）。 */
    {
        std::string local_ip;
        struct ifaddrs* ifs = nullptr;
        if (getifaddrs(&ifs) == 0) {
            for (auto* ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr ||
                    ifa->ifa_addr->sa_family != AF_INET ||
                    (ifa->ifa_flags & IFF_LOOPBACK))
                    continue;
                char buf[INET_ADDRSTRLEN] = {};
                auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, buf,
                              sizeof(buf))) {
                    local_ip = buf;
                    break;
                }
            }
            freeifaddrs(ifs);
        }
        if (!local_ip.empty()) {
            int listeners[NET_MAX_CONNECTIONS];
            for (int& fd : listeners) fd = -1;
            ScopeGuard listeners_guard = guard_close(listeners);
            for (int i = 0; i < NET_MAX_CONNECTIONS; i++) {
                listeners[i] = socket(AF_INET, SOCK_STREAM, 0);
                CHECK(listeners[i] >= 0,
                      "local-admission listen socket");
                int reuse = 1;
                setsockopt(listeners[i], SOL_SOCKET,
                           SO_REUSEADDR, &reuse, sizeof(reuse));
                struct sockaddr_in saddr{};
                saddr.sin_family = AF_INET;
                saddr.sin_port =
                    htons((uint16_t)(19200 + i));
                inet_pton(AF_INET, "127.0.0.1",
                          &saddr.sin_addr);
                CHECK(bind(listeners[i],
                           (struct sockaddr*)&saddr,
                           sizeof(saddr)) == 0 &&
                      listen(listeners[i], 4) == 0,
                      "local-admission listen failed");
            }
            MessageBus* bus_a = message_bus_create(
                "net_test_r12local");
            ScopeGuard bus_r12_guard = guard_destroy(bus_a);
            DiscoveryManager* dm_a = discovery_create(
                "aaa_r12local", CAP_SUBSCRIBER);
            ScopeGuard dm_a_guard = guard_destroy(dm_a);
            NetworkTransport* a = net_transport_create(
                "127.0.0.1", 17889, bus_a, dm_a);
            ScopeGuard a_r12_guard = guard_destroy(a);
            CHECK(a != nullptr, "create local-admission");
            CHECK(net_transport_start(a) == 0,
                  "start local-admission");
            for (int i = 0; i < NET_MAX_CONNECTIONS; i++) {
                CHECK(net_transport_connect(
                          a, "127.0.0.1",
                          (uint16_t)(19200 + i)) == 0,
                      "fill peer table manual connect failed");
            }
            CHECK(net_transport_connection_count(a) ==
                      NET_MAX_CONNECTIONS,
                  "peer table not full for local-admission");

            MessageBus* bus_srv = message_bus_create(
                "net_test_r12localsrv");
            ScopeGuard bus_srv_guard = guard_destroy(bus_srv);
            NetworkTransport* srv = net_transport_create(
                local_ip.c_str(), 17888, bus_srv, nullptr);
            ScopeGuard srv_guard = guard_destroy(srv);
            CHECK(srv != nullptr,
                  "create local-admission server");
            CHECK(net_transport_start(srv) == 0,
                  "start local-admission server");
            NetTransportStats a_before{};
            net_transport_get_stats(a, &a_before);
            BeaconOpts peer;
            peer.name = "zzz_r12localpeer";
            peer.pid = 4313;
            peer.port = 17888;
            auto ppkt = build_beacon(peer);
            struct sockaddr_in from_peer{};
            from_peer.sin_family = AF_INET;
            from_peer.sin_port = htons(5505);
            inet_pton(AF_INET, local_ip.c_str(),
                      &from_peer.sin_addr);
            discovery_handle_packet(dm_a, ppkt.data(),
                                    ppkt.size(), &from_peer);
            usleep(900000);
            NetTransportStats a_blocked{};
            net_transport_get_stats(a, &a_blocked);
            CHECK(a_blocked.connections_rejected >=
                      a_before.connections_rejected + 2,
                  "auto local-admission retries not happening");
            CHECK(a_blocked.connects_failed ==
                      a_before.connects_failed,
                  "auto local-admission polluted connects_failed");
            CHECK(net_transport_connection_count(a) ==
                      NET_MAX_CONNECTIONS,
                  "auto connected despite full peer table");

            auto free_t0 = std::chrono::steady_clock::now();
            CHECK(net_transport_disconnect(
                      a, "127.0.0.1", 19200) == 0,
                  "free one peer slot failed");
            bool auto_connected = false;
            while (std::chrono::duration_cast<
                       std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() -
                       free_t0).count() < 3000) {
                if (net_transport_connection_count(a) ==
                        NET_MAX_CONNECTIONS) {
                    auto_connected = true;
                    break;
                }
                usleep(10000);
            }
            auto free_elapsed = std::chrono::duration_cast<
                std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - free_t0).count();
            CHECK(auto_connected,
                  "auto did not connect after slot freed");
            CHECK(free_elapsed < 700,
                  "auto local-admission backoff polluted");
            NetTransportStats a_after{};
            net_transport_get_stats(a, &a_after);
            CHECK(a_after.connects_failed ==
                      a_before.connects_failed,
                  "auto local-admission failure count changed");
            net_transport_stop(srv);
            srv_guard.run();
            bus_srv_guard.run();
            listeners_guard.run();
            net_transport_stop(a);
            a_r12_guard.run();
            dm_a_guard.run();
            bus_r12_guard.run();
        } else {
            std::printf("[test] no non-loopback IPv4, "
                        "local-admission segment skipped\n");
        }
    }

    /* ── R13: discovery beacon 签名（env-only 同钥域分离）── */
    {
        const char* kDiscPsk = "r13-disc-psk-0123456789abcdef";
        const char* kWrongPsk = "r13-wrong-psk-0123456789abcde";
        /* env 非法 fail-closed，拒绝后合法仍可 create */
        setenv("FLOW_NET_AUTH_PSK", "", 1);
        ScopeGuard env_r13_guard = guard_unsetenv("FLOW_NET_AUTH_PSK");
        CHECK(discovery_create("r13_bad", CAP_PUBLISHER) == nullptr,
              "empty env psk discovery silently unsigned");
        setenv("FLOW_NET_AUTH_PSK",
               "\v\f\v\f\v\f\v\f\v\f\v\f\v\f\v\f", 1);
        CHECK(discovery_create("r13_bad", CAP_PUBLISHER) == nullptr,
              "blank env psk discovery accepted");
        setenv("FLOW_NET_AUTH_PSK", "short", 1);
        CHECK(discovery_create("r13_bad", CAP_PUBLISHER) == nullptr,
              "short env psk discovery accepted");
        setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
        DiscoveryManager* dm_k =
            discovery_create("r13_keyed", CAP_SUBSCRIBER);
        ScopeGuard dm_k_guard = guard_destroy(dm_k);
        env_r13_guard.run();
        CHECK(dm_k != nullptr, "keyed discovery_create failed");
        struct sockaddr_in from_k{};
        from_k.sin_family = AF_INET;
        from_k.sin_port = htons(5500);
        inet_pton(AF_INET, "10.0.0.21", &from_k.sin_addr);
        auto signed_opts = [&](uint8_t type, uint64_t seq) {
            BeaconOpts o;
            o.ver = 2; o.type = type; o.name = "r13_peer";
            o.pid = 7311; o.port = 7799; o.psk = kDiscPsk;
            o.seq = seq;
            return o;
        };
        /* 混部降级：配钥节点拒 v1 未签名 HELLO */
        {
            BeaconOpts o; o.name = "r13_peer"; o.pid = 7311;
            o.port = 7799;
            auto pkt = build_beacon(o);
            uint64_t a0 = discovery_auth_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, pkt.data(), pkt.size(),
                                    &from_k);
            CHECK(!peer_alive(dm_k, "r13_peer"),
                  "keyed discovery accepted unsigned v1 hello");
            CHECK(discovery_auth_rejected_packets(dm_k) == a0 + 1,
                  "v1 downgrade not counted as auth reject");
        }
        /* 合法签名 HELLO 入拓扑；整包重放与陈旧 seq 拒绝 */
        auto hello10 = build_beacon(signed_opts(0, 10));
        discovery_handle_packet(dm_k, hello10.data(),
                                hello10.size(), &from_k);
        CHECK(peer_alive(dm_k, "r13_peer"),
              "signed hello not discovered");
        {
            uint64_t r0 = discovery_replay_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, hello10.data(),
                                    hello10.size(), &from_k);
            auto stale = build_beacon(signed_opts(1, 9));
            discovery_handle_packet(dm_k, stale.data(),
                                    stale.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 2,
                  "replay/stale seq not rejected");
            CHECK(peer_alive(dm_k, "r13_peer"),
                  "peer died on replay reject");
        }
        /* 伪造：篡改端口（HMAC 不符）/错钥/原文直签，
         * 且未来 seq 伪造包不毒化缓存，合法同 seq 照过 */
        {
            uint64_t a0 = discovery_auth_rejected_packets(dm_k);
            auto forged = build_beacon(signed_opts(1, 11));
            forged[forged.size() - 48 - 6] ^= 0x01; /* port 字节 */
            /* 重算 CRC 使包过结构层，专测 HMAC 拒绝 */
            {
                size_t crc_off = forged.size() - 48 - 4;
                uint32_t crc = test_crc32(forged.data() + 4,
                                          crc_off - 4);
                std::memcpy(forged.data() + crc_off, &crc, 4);
            }
            discovery_handle_packet(dm_k, forged.data(),
                                    forged.size(), &from_k);
            BeaconOpts wrong = signed_opts(1, 11);
            wrong.psk = kWrongPsk;
            auto wpkt = build_beacon(wrong);
            discovery_handle_packet(dm_k, wpkt.data(), wpkt.size(),
                                    &from_k);
            BeaconOpts raw = signed_opts(1, 11);
            raw.sign_raw_psk = true;
            auto rpkt = build_beacon(raw);
            discovery_handle_packet(dm_k, rpkt.data(), rpkt.size(),
                                    &from_k);
            BeaconOpts zero = signed_opts(1, 0);
            auto zpkt = build_beacon(zero);
            discovery_handle_packet(dm_k, zpkt.data(), zpkt.size(),
                                    &from_k);
            CHECK(discovery_auth_rejected_packets(dm_k) >= a0 + 3,
                  "forged/wrong-key/raw-psk beacons not rejected");
            auto legit11 = build_beacon(signed_opts(1, 11));
            uint64_t r0 = discovery_replay_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, legit11.data(),
                                    legit11.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0,
                  "forged future-seq poisoned replay cache");
            CHECK(peer_alive(dm_k, "r13_peer"),
                  "legit seq after forgery not accepted");
        }
        /* 签名 GOODBYE 生效；重放 GOODBYE 与重放旧 HELLO
         * 都不能复活/再踢 */
        auto bye13 = build_beacon(signed_opts(2, 13));
        discovery_handle_packet(dm_k, bye13.data(), bye13.size(),
                                &from_k);
        CHECK(!peer_alive(dm_k, "r13_peer"),
              "signed goodbye did not remove peer");
        {
            uint64_t r0 = discovery_replay_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, bye13.data(),
                                    bye13.size(), &from_k);
            discovery_handle_packet(dm_k, hello10.data(),
                                    hello10.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 2,
                  "goodbye/hello replay not rejected");
            CHECK(!peer_alive(dm_k, "r13_peer"),
                  "replayed hello revived peer");
        }
        /* 新 boot 代际（代际序更大）接受；旧 boot 在
         * 当前代活跃期一律拒绝，seq 超过已见最大
         * （99>13，捕获包流形态）也不翻回（R15 收
         * 翻回无阻尼）；新代心跳照常，旧包再重放
         * 仍拒绝 */
        {
            BeaconOpts o = signed_opts(0, 1);
            o.boot_id = 0x99aabbccddeeff00ULL;
            auto pkt = build_beacon(o);
            discovery_handle_packet(dm_k, pkt.data(), pkt.size(),
                                    &from_k);
            CHECK(peer_alive(dm_k, "r13_peer"),
                  "new boot generation not accepted");
            auto old_boot = build_beacon(signed_opts(1, 99));
            uint64_t r0 = discovery_replay_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, old_boot.data(),
                                    old_boot.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 1,
                  "old generation flipped back while current active");
            CHECK(peer_alive(dm_k, "r13_peer"),
                  "peer died on old generation reject");
            BeaconOpts hb = signed_opts(1, 2);
            hb.boot_id = 0x99aabbccddeeff00ULL;
            auto hbpkt = build_beacon(hb);
            discovery_handle_packet(dm_k, hbpkt.data(),
                                    hbpkt.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 1,
                  "current generation locked out after old-gen reject");
            discovery_handle_packet(dm_k, old_boot.data(),
                                    old_boot.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 2,
                  "same ancient packet replayed twice accepted");
        }
        /* QUERY 签名+防重放：重放不二次回复（计数面） */
        {
            BeaconOpts q;
            q.ver = 2; q.type = 3; q.name = "r13_querier";
            q.pid = 7312; q.psk = kDiscPsk; q.seq = 5;
            auto qpkt = build_beacon(q);
            uint64_t r0 = discovery_replay_rejected_packets(dm_k);
            discovery_handle_packet(dm_k, qpkt.data(), qpkt.size(),
                                    &from_k);
            discovery_handle_packet(dm_k, qpkt.data(), qpkt.size(),
                                    &from_k);
            CHECK(discovery_replay_rejected_packets(dm_k) == r0 + 1,
                  "query replay not rejected");
        }
        /* 32-topic 签名包容量与结构解析 */
        {
            BeaconOpts many;
            many.ver = 2; many.name = "r13_many"; many.pid = 7313;
            many.psk = kDiscPsk; many.seq = 1;
            many.topics.clear();
            for (int i = 0; i < 32; i++)
                many.topics.push_back("topic/" + std::to_string(i));
            auto pkt = build_beacon(many);
            CHECK(pkt.size() <= DISC_BEACON_MAX_SIZE,
                  "32-topic signed beacon too big");
            uint8_t mt; NodeInfo node; DiscoveryBeaconAuth au;
            CHECK(discovery_deserialize_beacon_ex(
                      pkt.data(), pkt.size(), &mt, &node, &au) == 0 &&
                  au.version == 2 && au.seq == 1,
                  "32-topic signed beacon rejected");
            discovery_handle_packet(dm_k, pkt.data(), pkt.size(),
                                    &from_k);
            CHECK(peer_alive(dm_k, "r13_many"),
                  "32-topic signed hello not discovered");
            auto trunc = pkt;
            trunc.pop_back();
            CHECK(discovery_deserialize_beacon_ex(
                      trunc.data(), trunc.size(), &mt, &node,
                      &au) != 0,
                  "truncated signed beacon accepted");
        }
        /* ── R14/R15: 墓碑溢出古代拒绝 + 缓存淘汰封堵 ── */
        {
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r14_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r14 =
                discovery_create("r14_keyed", CAP_SUBSCRIBER);
            ScopeGuard dm_r14_guard = guard_destroy(dm_r14);
            env_dm_r14_guard.run();
            CHECK(dm_r14 != nullptr, "r14 discovery_create failed");
            auto gen_opts = [&](uint64_t boot, uint64_t seq) {
                BeaconOpts o;
                o.ver = 2; o.type = 1; o.name = "r14_peer";
                o.pid = 7411; o.port = 7797; o.psk = kDiscPsk;
                o.boot_id = boot; o.seq = seq;
                return o;
            };
            /* 代际 churn 溢出墓碑：boot A seq10 后连换
             * 9 代（B1..B9 各 seq1，代际序递增），A 的
             * 墓碑被覆盖。R15：A 的 boot 小于已见最大
             * 代际，当前代活跃期重放 A 原包直接拒绝，
             * 不再有回滚抖动；B9 下一心跳照常，A 原包
             * 第二次重放仍拒绝 */
            auto pkt_a = build_beacon(gen_opts(0xa000ULL, 10));
            discovery_handle_packet(dm_r14, pkt_a.data(),
                                    pkt_a.size(), &from_k);
            for (uint64_t g = 1; g <= 9; g++) {
                auto pkt = build_beacon(
                    gen_opts(0xb000ULL + g, 1));
                discovery_handle_packet(dm_r14, pkt.data(),
                                        pkt.size(), &from_k);
            }
            CHECK(peer_alive(dm_r14, "r14_peer"),
                  "r14 peer not alive after generation churn");
            uint64_t r0 = discovery_replay_rejected_packets(dm_r14);
            discovery_handle_packet(dm_r14, pkt_a.data(),
                                    pkt_a.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r14) == r0 + 1,
                  "tombstone-overflow ancient packet flipped back");
            auto pkt_b9 = build_beacon(gen_opts(0xb009ULL, 2));
            discovery_handle_packet(dm_r14, pkt_b9.data(),
                                    pkt_b9.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r14) == r0 + 1,
                  "current generation locked out after ancient reject");
            CHECK(peer_alive(dm_r14, "r14_peer"),
                  "r14 peer died after ancient reject");
            discovery_handle_packet(dm_r14, pkt_a.data(),
                                    pkt_a.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r14) ==
                      r0 + 2,
                  "ancient packet accepted twice after recovery");
            dm_r14_guard.run();
        }
        {
            /* 缓存淘汰加速 + 保留期刷新（R14/R15，R16
             * 准入公平下多来源填满）：受害者先入缓存，
             * 4 个来源各 32 个洪水身份填满 128，第 129
             * 个新身份在保留期内无可淘汰者被拒绝登记
             * 等待，受害者不被淘汰——古包重放仍拒绝、
             * 合法新包照常。时钟老化 119s 后洪水全量
             * 刷新 seq2（拓扑外刷新不延长保留期），新
             * 身份重试仍拒；再老化 2s 后保留期满，等待
             * 者重试准入（淘汰拓扑外洪水身份），受害者
             * 仍在缓存、古包重放仍拒绝。 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_e_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_e =
                discovery_create("r14_evict", CAP_SUBSCRIBER);
            ScopeGuard dm_e_guard = guard_destroy(dm_e);
            env_dm_e_guard.run();
            CHECK(dm_e != nullptr, "r14 evict create failed");
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq) {
                BeaconOpts o;
                o.ver = 2; o.type = 0; o.name = name.c_str();
                o.pid = pid; o.port = 7796; o.psk = kDiscPsk;
                o.boot_id = 0xc000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto victim = build_beacon(
                id_opts("r14_victim", 7500, 5));
            discovery_handle_packet(dm_e, victim.data(),
                                    victim.size(), &from_k);
            /* 受害者占 1 槽，洪水 127 个分 4 来源填满 */
            for (int i = 0; i < 127; i++) {
                std::string nm = "r14_flood_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 7600 + (uint32_t)i, 1));
                char ip[32];
                std::snprintf(ip, sizeof(ip), "10.0.%d.7",
                              1 + i / 32);
                auto from_f = from_ip(ip);
                discovery_handle_packet(dm_e, pkt.data(),
                                        pkt.size(), &from_f);
            }
            auto from_extra = from_ip("10.0.9.9");
            uint64_t r0 = discovery_replay_rejected_packets(dm_e);
            auto extra = build_beacon(
                id_opts("r14_extra", 7900, 1));
            discovery_handle_packet(dm_e, extra.data(),
                                    extra.size(), &from_extra);
            CHECK(discovery_replay_rejected_packets(dm_e) ==
                      r0 + 1,
                  "129th identity admitted by evicting "
                  "young victim (eviction acceleration)");
            discovery_handle_packet(dm_e, victim.data(),
                                    victim.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_e) ==
                      r0 + 2,
                  "victim ancient packet accepted after flood");
            auto victim6 = build_beacon(
                id_opts("r14_victim", 7500, 6));
            discovery_handle_packet(dm_e, victim6.data(),
                                    victim6.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_e) ==
                      r0 + 2,
                  "known identity blocked by flood-filled cache");
            discovery_test_age_replay_cache(dm_e, 119000);
            for (int i = 0; i < 127; i++) {
                std::string nm = "r14_flood_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 7600 + (uint32_t)i, 2));
                char ip[32];
                std::snprintf(ip, sizeof(ip), "10.0.%d.7",
                              1 + i / 32);
                auto from_f = from_ip(ip);
                discovery_handle_packet(dm_e, pkt.data(),
                                        pkt.size(), &from_f);
            }
            auto victim7 = build_beacon(
                id_opts("r14_victim", 7500, 7));
            discovery_handle_packet(dm_e, victim7.data(),
                                    victim7.size(), &from_k);
            uint64_t r1 = discovery_replay_rejected_packets(dm_e);
            auto extra2 = build_beacon(
                id_opts("r14_extra", 7900, 2));
            discovery_handle_packet(dm_e, extra2.data(),
                                    extra2.size(), &from_extra);
            CHECK(discovery_replay_rejected_packets(dm_e) == r1 + 1,
                  "new identity admitted before retention expiry");
            discovery_test_age_replay_cache(dm_e, 2000);
            auto extra3 = build_beacon(
                id_opts("r14_extra", 7900, 3));
            discovery_handle_packet(dm_e, extra3.data(),
                                    extra3.size(), &from_extra);
            CHECK(discovery_replay_rejected_packets(dm_e) == r1 + 1,
                  "flood refresh extended retention, waiter "
                  "still blocked after expiry");
            discovery_handle_packet(dm_e, victim.data(),
                                    victim.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_e) == r1 + 2,
                  "victim evicted instead of flood identity");
            dm_e_guard.run();
        }

        /* ── R15: 捕获包流翻回阻尼 + 旧代 GOODBYE ── */
        {
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r15_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r15 =
                discovery_create("r15_keyed", CAP_SUBSCRIBER);
            ScopeGuard dm_r15_guard = guard_destroy(dm_r15);
            env_dm_r15_guard.run();
            CHECK(dm_r15 != nullptr, "r15 discovery_create failed");
            auto gen_opts = [&](uint64_t boot, uint64_t seq,
                                uint8_t type, const char* topic) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = "r15_peer";
                o.pid = 7511; o.port = 7795; o.psk = kDiscPsk;
                o.boot_id = boot; o.seq = seq;
                o.topics = {topic};
                return o;
            };
            auto peer_topic_is = [&](const char* topic) {
                TopologyGraph g;
                if (discovery_copy_topology(dm_r15, &g) != 0)
                    return false;
                for (uint32_t i = 0; i < g.node_count; i++) {
                    if (std::strcmp(g.nodes[i].name,
                                    "r15_peer") == 0)
                        return g.nodes[i].alive &&
                               g.nodes[i].topic_count == 1 &&
                               std::strcmp(
                                   g.nodes[i].topics[0].topic,
                                   topic) == 0;
                }
                return false;
            };
            /* gen1 seq1..5（old/topic）后 gen2 seq1..3
             * （new/topic）；捕获未见尾流 gen1 seq6/7/8
             * 与合法 gen2 seq4/5/6 交替重放：旧代全拒
             * 绝、拓扑恒停 new/topic，不乒乓 */
            for (uint64_t seq = 1; seq <= 5; seq++) {
                auto pkt = build_beacon(
                    gen_opts(0xd001ULL, seq, 1, "old/topic"));
                discovery_handle_packet(dm_r15, pkt.data(),
                                        pkt.size(), &from_k);
            }
            for (uint64_t seq = 1; seq <= 3; seq++) {
                auto pkt = build_beacon(
                    gen_opts(0xd002ULL, seq, 1, "new/topic"));
                discovery_handle_packet(dm_r15, pkt.data(),
                                        pkt.size(), &from_k);
            }
            CHECK(peer_topic_is("new/topic"),
                  "r15 peer not on new generation topic");
            uint64_t r0 = discovery_replay_rejected_packets(dm_r15);
            for (uint64_t k = 0; k < 3; k++) {
                auto old_pkt = build_beacon(gen_opts(
                    0xd001ULL, 6 + k, 1, "old/topic"));
                discovery_handle_packet(dm_r15, old_pkt.data(),
                                        old_pkt.size(), &from_k);
                CHECK(discovery_replay_rejected_packets(dm_r15) ==
                          r0 + k + 1,
                      "captured old-generation stream flipped back");
                CHECK(peer_topic_is("new/topic"),
                      "topology rolled back to old generation");
                auto new_pkt = build_beacon(gen_opts(
                    0xd002ULL, 4 + k, 1, "new/topic"));
                discovery_handle_packet(dm_r15, new_pkt.data(),
                                        new_pkt.size(), &from_k);
                CHECK(discovery_replay_rejected_packets(dm_r15) ==
                          r0 + k + 1,
                      "legitimate current generation rejected");
            }
            /* 旧代 GOODBYE 流杀不了当前代 */
            for (uint64_t k = 0; k < 2; k++) {
                auto bye = build_beacon(gen_opts(
                    0xd001ULL, 11 + k, 2, "old/topic"));
                uint64_t rb =
                    discovery_replay_rejected_packets(dm_r15);
                discovery_handle_packet(dm_r15, bye.data(),
                                        bye.size(), &from_k);
                CHECK(discovery_replay_rejected_packets(dm_r15) ==
                          rb + 1,
                      "old-generation goodbye accepted");
                CHECK(peer_topic_is("new/topic"),
                      "old-generation goodbye killed current peer");
                auto hb = build_beacon(gen_opts(
                    0xd002ULL, 7 + k, 1, "new/topic"));
                discovery_handle_packet(dm_r15, hb.data(),
                                        hb.size(), &from_k);
            }
            /* 静默窗恢复：当前代静默超节点超时窗后旧代
             * 可切换（墙钟回拨恢复路径），最新代回来
             * 即翻回，旧代随即再被拒——乒乓有界 */
            discovery_test_age_replay_cache(dm_r15, 11000);
            uint64_t rs = discovery_replay_rejected_packets(dm_r15);
            auto old9 = build_beacon(
                gen_opts(0xd001ULL, 13, 1, "old/topic"));
            discovery_handle_packet(dm_r15, old9.data(),
                                    old9.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r15) == rs,
                  "old generation switch after silence rejected");
            CHECK(peer_topic_is("old/topic"),
                  "silence-window switch did not take effect");
            auto new9 = build_beacon(
                gen_opts(0xd002ULL, 9, 1, "new/topic"));
            discovery_handle_packet(dm_r15, new9.data(),
                                    new9.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r15) == rs,
                  "newest generation flip-back after silence rejected");
            CHECK(peer_topic_is("new/topic"),
                  "newest generation did not flip back");
            auto old10 = build_beacon(
                gen_opts(0xd001ULL, 14, 1, "old/topic"));
            discovery_handle_packet(dm_r15, old10.data(),
                                    old10.size(), &from_k);
            CHECK(discovery_replay_rejected_packets(dm_r15) == rs + 1,
                  "old generation flipped again after newest return");
            dm_r15_guard.run();
        }

        /* ── R16: 冲突包不刷新活跃时钟/不切换代际 ── */
        {
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_c16_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_c16 =
                discovery_create("r16_conflict", CAP_SUBSCRIBER);
            ScopeGuard dm_c16_guard = guard_destroy(dm_c16);
            env_dm_c16_guard.run();
            CHECK(dm_c16 != nullptr, "r16 conflict create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto from_legit = from_ip("10.0.0.31");
            auto from_foreign = from_ip("10.0.0.99");
            auto gen_opts = [&](uint64_t boot, uint64_t seq,
                                uint8_t type, uint16_t port) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = "r16_peer";
                o.pid = 7611; o.port = port; o.psk = kDiscPsk;
                o.boot_id = boot; o.seq = seq;
                return o;
            };
            /* gen1 入拓扑后 gen2 切换；老化 11s 静默窗
             * 已过，异源 IP 重放捕获的 gen2 当前代包
             * （身份冲突被拓扑拒绝）三轮：seq 照常消耗
             * （同包再重放拒绝），但活跃时钟不刷新，
             * 合法旧代恢复包仍可切换，不被捕获流推迟 */
            for (uint64_t seq = 1; seq <= 3; seq++) {
                auto pkt = build_beacon(
                    gen_opts(0xe001ULL, seq, 1, 7794));
                discovery_handle_packet(dm_c16, pkt.data(),
                                        pkt.size(), &from_legit);
            }
            for (uint64_t seq = 1; seq <= 3; seq++) {
                auto pkt = build_beacon(
                    gen_opts(0xe002ULL, seq, 1, 7794));
                discovery_handle_packet(dm_c16, pkt.data(),
                                        pkt.size(), &from_legit);
            }
            CHECK(peer_alive(dm_c16, "r16_peer"),
                  "r16 peer not alive on gen2");
            discovery_test_age_replay_cache(dm_c16, 11000);
            uint64_t rc0 =
                discovery_replay_rejected_packets(dm_c16);
            for (uint64_t k = 0; k < 3; k++) {
                auto conflict = build_beacon(
                    gen_opts(0xe002ULL, 10 + k, 1, 7794));
                discovery_handle_packet(dm_c16, conflict.data(),
                                        conflict.size(),
                                        &from_foreign);
                /* 同包再重放：seq 已消耗，必被拒绝 */
                discovery_handle_packet(dm_c16, conflict.data(),
                                        conflict.size(),
                                        &from_foreign);
            }
            CHECK(discovery_replay_rejected_packets(dm_c16) ==
                      rc0 + 3,
                  "conflict packet seq not consumed");
            auto recover = build_beacon(
                gen_opts(0xe001ULL, 4, 1, 7794));
            discovery_handle_packet(dm_c16, recover.data(),
                                    recover.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_c16) ==
                      rc0 + 3,
                  "conflict stream refreshed activity clock, "
                  "silence-window recovery postponed");
            CHECK(peer_alive(dm_c16, "r16_peer"),
                  "r16 peer died on recovery switch");
            /* 未来代冲突包不切换代际：gen3 异端口包被
             * 拓扑拒绝后，合法当前代（gen1 恢复代）心
             * 跳照常，不被锁死；gen3 同包重放拒绝；
             * gen3 以正确端口下一 seq 到达则拓扑接受
             * 并切换 */
            auto future_conflict = build_beacon(
                gen_opts(0xe003ULL, 1, 1, 7793));
            discovery_handle_packet(dm_c16, future_conflict.data(),
                                    future_conflict.size(),
                                    &from_legit);
            uint64_t rc1 =
                discovery_replay_rejected_packets(dm_c16);
            auto legit_hb = build_beacon(
                gen_opts(0xe001ULL, 5, 1, 7794));
            discovery_handle_packet(dm_c16, legit_hb.data(),
                                    legit_hb.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_c16) == rc1,
                  "future-gen conflict packet locked out "
                  "current generation");
            discovery_handle_packet(dm_c16, future_conflict.data(),
                                    future_conflict.size(),
                                    &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_c16) ==
                      rc1 + 1,
                  "future-gen conflict packet replay accepted");
            auto future_ok = build_beacon(
                gen_opts(0xe003ULL, 2, 1, 7794));
            discovery_handle_packet(dm_c16, future_ok.data(),
                                    future_ok.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_c16) ==
                      rc1 + 1,
                  "future generation not accepted after "
                  "topology-acceptable packet");
            CHECK(peer_alive(dm_c16, "r16_peer"),
                  "r16 peer died on future generation switch");
            /* QUERY 不刷新活跃时钟：老化静默窗后捕获
             * QUERY 当前代包到达，旧代恢复仍可切换 */
            discovery_test_age_replay_cache(dm_c16, 11000);
            auto query = build_beacon(
                gen_opts(0xe003ULL, 10, 3, 7794));
            discovery_handle_packet(dm_c16, query.data(),
                                    query.size(), &from_legit);
            uint64_t rc2 =
                discovery_replay_rejected_packets(dm_c16);
            auto recover2 = build_beacon(
                gen_opts(0xe001ULL, 6, 1, 7794));
            discovery_handle_packet(dm_c16, recover2.data(),
                                    recover2.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_c16) == rc2,
                  "query packet refreshed activity clock");
            dm_c16_guard.run();
        }

        /* ── R16: 准入保留份额 + 等待队列 FIFO ── */
        {
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_fair_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_fair =
                discovery_create("r16_fair", CAP_SUBSCRIBER);
            ScopeGuard dm_fair_guard = guard_destroy(dm_fair);
            env_dm_fair_guard.run();
            CHECK(dm_fair != nullptr, "r16 fair create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq,
                               uint8_t type) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = name.c_str();
                o.pid = pid; o.port = 7792; o.psk = kDiscPsk;
                o.boot_id = 0xf000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_flood = from_ip("10.0.1.7");
            auto from_legit = from_ip("10.0.9.9");
            /* 单来源洪水 127 个 QUERY 身份：非保留区
             * 填满后保留份额拒绝其继续占用，合法新来
             * 源 HELLO 仍可准入保留槽并入拓扑；洪水来
             * 源轮换新身份仍被保留份额拒绝 */
            auto victim = build_beacon(
                id_opts("r16_victim", 7700, 5, 0));
            discovery_handle_packet(dm_fair, victim.data(),
                                    victim.size(), &from_flood);
            for (int i = 0; i < 127; i++) {
                std::string nm = "r16_flood_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 7800 + (uint32_t)i, 1, 3));
                discovery_handle_packet(dm_fair, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            uint64_t rf0 =
                discovery_replay_rejected_packets(dm_fair);
            auto legit = build_beacon(
                id_opts("r16_legit", 7990, 1, 0));
            discovery_handle_packet(dm_fair, legit.data(),
                                    legit.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_fair) == rf0,
                  "legit new source blocked by single-source "
                  "flood (reserve share broken)");
            CHECK(peer_alive(dm_fair, "r16_legit"),
                  "legit reserve-admitted peer not in topology");
            auto rotation = build_beacon(
                id_opts("r16_rotation", 7991, 1, 0));
            discovery_handle_packet(dm_fair, rotation.data(),
                                    rotation.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_fair) ==
                      rf0 + 1,
                  "over-share source occupied reserve slot");
            discovery_handle_packet(dm_fair, victim.data(),
                                    victim.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_fair) ==
                      rf0 + 2,
                  "victim ancient packet accepted after flood");
            dm_fair_guard.run();
        }
        {
            /* 等待队列 FIFO：多来源填满 128 后合法新
             * 节点先登记等待，轮换新身份后登记；保留
             * 期满出现可淘汰槽时轮换者重试不得插队，
             * 合法等待者先准入，轮换者随后按序准入 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_q_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_q =
                discovery_create("r16_queue", CAP_SUBSCRIBER);
            ScopeGuard dm_q_guard = guard_destroy(dm_q);
            env_dm_q_guard.run();
            CHECK(dm_q != nullptr, "r16 queue create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq) {
                BeaconOpts o;
                o.ver = 2; o.type = 0; o.name = name.c_str();
                o.pid = pid; o.port = 7791; o.psk = kDiscPsk;
                o.boot_id = 0x10000ULL + pid; o.seq = seq;
                return o;
            };
            for (int i = 0; i < 128; i++) {
                std::string nm = "r16_fill_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 8100 + (uint32_t)i, 1));
                char ip[32];
                std::snprintf(ip, sizeof(ip), "10.0.%d.7",
                              1 + i / 32);
                auto from_f = from_ip(ip);
                discovery_handle_packet(dm_q, pkt.data(),
                                        pkt.size(), &from_f);
            }
            auto from_legit = from_ip("10.0.9.9");
            auto from_rot = from_ip("10.0.1.7");
            uint64_t rq0 = discovery_replay_rejected_packets(dm_q);
            auto legit1 = build_beacon(
                id_opts("r16_waiter", 8300, 1));
            discovery_handle_packet(dm_q, legit1.data(),
                                    legit1.size(), &from_legit);
            auto rot1 = build_beacon(
                id_opts("r16_rotator", 8301, 1));
            discovery_handle_packet(dm_q, rot1.data(),
                                    rot1.size(), &from_rot);
            CHECK(discovery_replay_rejected_packets(dm_q) ==
                      rq0 + 2,
                  "full-cache new identities not rejected");
            /* 等待期间同包重放不得刷新等待/准入 */
            discovery_handle_packet(dm_q, legit1.data(),
                                    legit1.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_q) ==
                      rq0 + 3,
                  "pending waiter same-packet replay accepted");
            discovery_test_age_replay_cache(dm_q, 121000);
            auto rot2 = build_beacon(
                id_opts("r16_rotator", 8301, 2));
            discovery_handle_packet(dm_q, rot2.data(),
                                    rot2.size(), &from_rot);
            CHECK(discovery_replay_rejected_packets(dm_q) ==
                      rq0 + 4,
                  "rotation identity jumped pending queue");
            auto legit2 = build_beacon(
                id_opts("r16_waiter", 8300, 2));
            discovery_handle_packet(dm_q, legit2.data(),
                                    legit2.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_q) ==
                      rq0 + 4,
                  "oldest waiter not admitted at evictable slot");
            auto rot3 = build_beacon(
                id_opts("r16_rotator", 8301, 3));
            discovery_handle_packet(dm_q, rot3.data(),
                                    rot3.size(), &from_rot);
            CHECK(discovery_replay_rejected_packets(dm_q) ==
                      rq0 + 4,
                  "next waiter not admitted in FIFO order");
            dm_q_guard.run();
        }

        /* ── R17: 保留份额不得被等待重试绕过 ── */
        {
            /* 单来源 HELLO 洪水逐身份重试（可靠性席
             * R16 逃逸形态）：前 112 个占非保留区，
             * 第 113..128 个 seq1 被保留份额拒绝登记
             * 等待，seq2 按心跳节奏重试仍须拒绝——
             * 等待队列最老者例外只适用于缓存满淘汰
             * 槽，不得占用空保留槽。合法新来源随即
             * 准入保留槽（拓扑 64 上限已满，只断言
             * 防重放准入计数，不冒充入拓扑）。 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r17_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r17 =
                discovery_create("r17_flood", CAP_SUBSCRIBER);
            ScopeGuard dm_r17_guard = guard_destroy(dm_r17);
            env_dm_r17_guard.run();
            CHECK(dm_r17 != nullptr, "r17 flood create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq,
                               uint8_t type) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = name.c_str();
                o.pid = pid; o.port = 7790; o.psk = kDiscPsk;
                o.boot_id = 0x20000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_flood = from_ip("10.0.1.7");
            auto from_legit = from_ip("10.0.9.9");
            uint64_t r0 =
                discovery_replay_rejected_packets(dm_r17);
            for (int i = 0; i < 128; i++) {
                std::string nm = "r17_flood_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 8400 + (uint32_t)i, 1, 0));
                discovery_handle_packet(dm_r17, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            CHECK(discovery_replay_rejected_packets(dm_r17) ==
                      r0 + 16,
                  "single-source HELLO flood admitted past "
                  "non-reserve area");
            for (int i = 112; i < 128; i++) {
                std::string nm = "r17_flood_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 8400 + (uint32_t)i, 2, 0));
                discovery_handle_packet(dm_r17, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            CHECK(discovery_replay_rejected_packets(dm_r17) ==
                      r0 + 32,
                  "over-share waiter retry occupied reserve "
                  "slot (oldest-waiter exception bypass)");
            auto legit = build_beacon(
                id_opts("r17_legit", 8601, 1, 0));
            discovery_handle_packet(dm_r17, legit.data(),
                                    legit.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_r17) ==
                      r0 + 32,
                  "legit new source blocked after HELLO "
                  "flood retry (reserve share broken)");
            auto extra1 = build_beacon(
                id_opts("r17_extra", 8602, 1, 0));
            discovery_handle_packet(dm_r17, extra1.data(),
                                    extra1.size(), &from_flood);
            auto extra2 = build_beacon(
                id_opts("r17_extra", 8602, 2, 0));
            discovery_handle_packet(dm_r17, extra2.data(),
                                    extra2.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r17) ==
                      r0 + 34,
                  "over-share rotation identity occupied "
                  "reserve slot on retry");
            auto legit2 = build_beacon(
                id_opts("r17_legit", 8601, 2, 0));
            discovery_handle_packet(dm_r17, legit2.data(),
                                    legit2.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_r17) ==
                      r0 + 34,
                  "reserve-admitted legit identity not "
                  "retained as known identity");
            dm_r17_guard.run();
        }
        {
            /* QUERY/GOODBYE 新身份不占用保留槽：非
             * 保留区填满后，新来源 QUERY/GOODBYE 被
             * 拒，同身份 HELLO 仍准入保留槽入拓扑 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r17q_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r17q =
                discovery_create("r17_query", CAP_SUBSCRIBER);
            ScopeGuard dm_r17q_guard = guard_destroy(dm_r17q);
            env_dm_r17q_guard.run();
            CHECK(dm_r17q != nullptr, "r17 query create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq,
                               uint8_t type) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = name.c_str();
                o.pid = pid; o.port = 7789; o.psk = kDiscPsk;
                o.boot_id = 0x30000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_flood = from_ip("10.0.1.7");
            auto from_fresh = from_ip("10.0.9.9");
            for (int i = 0; i < 112; i++) {
                std::string nm = "r17_fill_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 8700 + (uint32_t)i, 1, 3));
                discovery_handle_packet(dm_r17q, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            uint64_t rq0 =
                discovery_replay_rejected_packets(dm_r17q);
            auto query = build_beacon(
                id_opts("r17_fresh", 8900, 1, 3));
            discovery_handle_packet(dm_r17q, query.data(),
                                    query.size(), &from_fresh);
            auto goodbye = build_beacon(
                id_opts("r17_fresh", 8900, 2, 2));
            discovery_handle_packet(dm_r17q, goodbye.data(),
                                    goodbye.size(), &from_fresh);
            CHECK(discovery_replay_rejected_packets(dm_r17q) ==
                      rq0 + 2,
                  "QUERY/GOODBYE new identity occupied "
                  "reserve slot");
            auto hello = build_beacon(
                id_opts("r17_fresh", 8900, 3, 0));
            discovery_handle_packet(dm_r17q, hello.data(),
                                    hello.size(), &from_fresh);
            CHECK(discovery_replay_rejected_packets(dm_r17q) ==
                      rq0 + 2,
                  "fresh HELLO blocked from reserve slot");
            CHECK(peer_alive(dm_r17q, "r17_fresh"),
                  "reserve-admitted fresh peer not in "
                  "topology");
            dm_r17q_guard.run();
        }

        /* ── R18: 保留区未满等待终局 ── */
        {
            /* 超份额等待者不占空保留槽，但缓存未满
             * 时也不能无终局：已满保留期的非存活身份
             * 可淘汰时，最老等待者淘汰其一准入，占用
             * 数不变、空保留槽仍留给份额内新来源。无
             * 可淘汰者（保留期未满）时重试仍拒绝。 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r18_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r18 =
                discovery_create("r18_terminal",
                                 CAP_SUBSCRIBER);
            ScopeGuard dm_r18_guard = guard_destroy(dm_r18);
            env_dm_r18_guard.run();
            CHECK(dm_r18 != nullptr,
                  "r18 terminal create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq,
                               uint8_t type) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = name.c_str();
                o.pid = pid; o.port = 7788; o.psk = kDiscPsk;
                o.boot_id = 0x40000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_flood = from_ip("10.0.1.7");
            auto from_legit = from_ip("10.0.9.9");
            /* 单来源 QUERY 身份填满非保留区 112，拓
             * 扑为空（QUERY 不入拓扑），保留槽全空 */
            for (int i = 0; i < 112; i++) {
                std::string nm = "r18_fill_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 9000 + (uint32_t)i, 1, 3));
                discovery_handle_packet(dm_r18, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            uint64_t r0 =
                discovery_replay_rejected_packets(dm_r18);
            /* 超份额等待者 A 先登记、B 后登记；保留
             * 期未满无可淘汰者时 A 重试仍拒绝（不占
             * 空保留槽） */
            auto wait_a1 = build_beacon(
                id_opts("r18_waiter_a", 9201, 1, 0));
            discovery_handle_packet(dm_r18, wait_a1.data(),
                                    wait_a1.size(), &from_flood);
            auto wait_b1 = build_beacon(
                id_opts("r18_waiter_b", 9202, 1, 0));
            discovery_handle_packet(dm_r18, wait_b1.data(),
                                    wait_b1.size(), &from_flood);
            auto wait_a2 = build_beacon(
                id_opts("r18_waiter_a", 9201, 2, 0));
            discovery_handle_packet(dm_r18, wait_a2.data(),
                                    wait_a2.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 3,
                  "over-share waiter took empty reserve "
                  "slot before any evictable identity");
            /* 保留期满后 B 先重试不得借淘汰插队，A
             * 以最老等待者淘汰终局准入并入拓扑；随
             * 后 B 按序淘汰准入 */
            discovery_test_age_replay_cache(dm_r18, 121000);
            auto wait_b2 = build_beacon(
                id_opts("r18_waiter_b", 9202, 2, 0));
            discovery_handle_packet(dm_r18, wait_b2.data(),
                                    wait_b2.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 4,
                  "non-oldest waiter jumped queue via "
                  "reserve-area eviction");
            auto wait_a3 = build_beacon(
                id_opts("r18_waiter_a", 9201, 3, 0));
            discovery_handle_packet(dm_r18, wait_a3.data(),
                                    wait_a3.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 4,
                  "oldest waiter had no terminal admission "
                  "while reserve area not full");
            CHECK(peer_alive(dm_r18, "r18_waiter_a"),
                  "eviction-admitted waiter not in topology");
            auto wait_b3 = build_beacon(
                id_opts("r18_waiter_b", 9202, 3, 0));
            discovery_handle_packet(dm_r18, wait_b3.data(),
                                    wait_b3.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 4,
                  "next waiter not admitted in FIFO order "
                  "via eviction terminal");
            CHECK(peer_alive(dm_r18, "r18_waiter_b"),
                  "second eviction-admitted waiter not in "
                  "topology");
            /* 淘汰准入占用数不变：份额内新来源仍可
             * 占用空保留槽入拓扑 */
            auto legit = build_beacon(
                id_opts("r18_legit", 9203, 1, 0));
            discovery_handle_packet(dm_r18, legit.data(),
                                    legit.size(), &from_legit);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 4,
                  "legit new source lost reserve slot to "
                  "eviction-terminal waiter");
            CHECK(peer_alive(dm_r18, "r18_legit"),
                  "reserve-admitted legit peer not in "
                  "topology after waiter terminal");
            /* 被淘汰的 fill_0 已不在缓存：其 seq2 以
             * 新身份 QUERY 到达须按保留区拒绝（若仍
             * 在缓存，已知身份 seq2 应通过） */
            auto evicted = build_beacon(
                id_opts("r18_fill_0", 9000, 2, 3));
            discovery_handle_packet(dm_r18, evicted.data(),
                                    evicted.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18) ==
                      r0 + 5,
                  "waiter terminal did not evict expired "
                  "identity (took empty reserve slot?)");
            dm_r18_guard.run();
        }
        {
            /* QUERY 不走淘汰终局：等待者已登记且可
             * 淘汰身份存在时，QUERY 包仍拒绝且不消
             * 耗等待名额，随后 HELLO 淘汰准入 */
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_dm_r18q_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* dm_r18q =
                discovery_create("r18_query_terminal",
                                 CAP_SUBSCRIBER);
            ScopeGuard dm_r18q_guard = guard_destroy(dm_r18q);
            env_dm_r18q_guard.run();
            CHECK(dm_r18q != nullptr,
                  "r18 query terminal create failed");
            auto from_ip = [](const char* ip) {
                struct sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(5500);
                inet_pton(AF_INET, ip, &a.sin_addr);
                return a;
            };
            auto id_opts = [&](const std::string& name,
                               uint32_t pid, uint64_t seq,
                               uint8_t type) {
                BeaconOpts o;
                o.ver = 2; o.type = type; o.name = name.c_str();
                o.pid = pid; o.port = 7787; o.psk = kDiscPsk;
                o.boot_id = 0x50000ULL + pid; o.seq = seq;
                return o;
            };
            auto from_flood = from_ip("10.0.1.7");
            for (int i = 0; i < 112; i++) {
                std::string nm = "r18q_fill_" +
                                 std::to_string(i);
                auto pkt = build_beacon(
                    id_opts(nm, 9300 + (uint32_t)i, 1, 3));
                discovery_handle_packet(dm_r18q, pkt.data(),
                                        pkt.size(), &from_flood);
            }
            uint64_t rq0 =
                discovery_replay_rejected_packets(dm_r18q);
            auto wait1 = build_beacon(
                id_opts("r18q_waiter", 9501, 1, 0));
            discovery_handle_packet(dm_r18q, wait1.data(),
                                    wait1.size(), &from_flood);
            discovery_test_age_replay_cache(dm_r18q, 121000);
            auto query = build_beacon(
                id_opts("r18q_waiter", 9501, 2, 3));
            discovery_handle_packet(dm_r18q, query.data(),
                                    query.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18q) ==
                      rq0 + 2,
                  "QUERY packet used eviction terminal");
            auto wait3 = build_beacon(
                id_opts("r18q_waiter", 9501, 3, 0));
            discovery_handle_packet(dm_r18q, wait3.data(),
                                    wait3.size(), &from_flood);
            CHECK(discovery_replay_rejected_packets(dm_r18q) ==
                      rq0 + 2,
                  "waiter lost terminal admission after "
                  "QUERY rejection");
            CHECK(peer_alive(dm_r18q, "r18q_waiter"),
                  "query-terminal waiter not in topology");
            dm_r18q_guard.run();
        }

        dm_k_guard.run();

        /* 未配钥节点拒 v2（混部另一侧），v1 照常 */
        {
            DiscoveryManager* dm_u =
                discovery_create("r13_unkeyed", CAP_SUBSCRIBER);
            ScopeGuard dm_u_guard = guard_destroy(dm_u);
            CHECK(dm_u != nullptr, "unkeyed discovery_create failed");
            auto pkt = build_beacon(signed_opts(0, 1));
            discovery_handle_packet(dm_u, pkt.data(), pkt.size(),
                                    &from_k);
            CHECK(!peer_alive(dm_u, "r13_peer"),
                  "unkeyed discovery accepted signed v2 hello");
            CHECK(discovery_auth_rejected_packets(dm_u) >= 1,
                  "v2-to-unkeyed not counted");
            BeaconOpts o; o.name = "r13_peer"; o.pid = 7311;
            o.port = 7799;
            auto v1 = build_beacon(o);
            discovery_handle_packet(dm_u, v1.data(), v1.size(),
                                    &from_k);
            CHECK(peer_alive(dm_u, "r13_peer"),
                  "unkeyed v1 hello broken");
            dm_u_guard.run();
        }

        /* 真发送路径：keyed sender serialize 出 v2，
         * keyed receiver handle 接受、重放拒绝、签名
         * GOODBYE 移除；seq 逐包递增 */
        {
            setenv("FLOW_NET_AUTH_PSK", kDiscPsk, 1);
            ScopeGuard env_sender_guard =
                guard_unsetenv("FLOW_NET_AUTH_PSK");
            DiscoveryManager* sender =
                discovery_create("r13_sender", CAP_PUBLISHER);
            ScopeGuard sender_guard = guard_destroy(sender);
            DiscoveryManager* receiver =
                discovery_create("r13_receiver", CAP_SUBSCRIBER);
            ScopeGuard receiver_guard = guard_destroy(receiver);
            env_sender_guard.run();
            CHECK(sender != nullptr && receiver != nullptr,
                  "sender/receiver create failed");
            CHECK(discovery_set_unicast_port(sender, 7798) == 0,
                  "set sender port failed");
            CHECK(discovery_advertise(sender, "sensor/lidar", 0,
                                      CAP_PUBLISHER, 10.0) == 0,
                  "sender advertise failed");
            uint8_t buf[DISC_BEACON_MAX_SIZE];
            int len = discovery_serialize_beacon(sender, 0, buf,
                                                 sizeof(buf));
            CHECK(len > 0 && buf[4] == 2,
                  "keyed sender did not emit v2 beacon");
            uint8_t mt; NodeInfo node; DiscoveryBeaconAuth au;
            CHECK(discovery_deserialize_beacon_ex(
                      buf, (size_t)len, &mt, &node, &au) == 0 &&
                  au.seq == 1 && au.boot_id != 0,
                  "sender beacon auth tail invalid");
            /* boot_id 代际有序：高位为墙钟毫秒（R15），
             * 与当前时刻差在一天内，重启后严格递增 */
            {
                uint64_t now_ms = (uint64_t)std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    std::chrono::system_clock::now()
                        .time_since_epoch()).count();
                uint64_t boot_ms = au.boot_id >> 20;
                CHECK(boot_ms <= now_ms &&
                          now_ms - boot_ms < 86400000ULL,
                      "sender boot_id not epoch-ordered");
            }
            discovery_handle_packet(receiver, buf, (size_t)len,
                                    &from_k);
            CHECK(peer_alive(receiver, "r13_sender"),
                  "receiver rejected real signed hello");
            uint64_t r0 =
                discovery_replay_rejected_packets(receiver);
            discovery_handle_packet(receiver, buf, (size_t)len,
                                    &from_k);
            CHECK(discovery_replay_rejected_packets(receiver) ==
                      r0 + 1,
                  "real signed hello replay accepted");
            int blen = discovery_serialize_beacon(sender, 2, buf,
                                                  sizeof(buf));
            CHECK(blen > 0, "sender goodbye serialize failed");
            CHECK(discovery_deserialize_beacon_ex(
                      buf, (size_t)blen, &mt, &node, &au) == 0 &&
                  au.seq == 2,
                  "sender seq did not increment");
            discovery_handle_packet(receiver, buf, (size_t)blen,
                                    &from_k);
            CHECK(!peer_alive(receiver, "r13_sender"),
                  "real signed goodbye did not remove sender");
            sender_guard.run();
            receiver_guard.run();
        }
    }

    std::printf("network transport boundary tests: PASS\n");
    return 0;
}

int main(void) {
    try {
        /* 清理全走 ScopeGuard 栈展开，main 只定退出码 */
        return run_network_tests();
    } catch (const CheckFailure& f) {
        std::fprintf(stderr,
                     "network transport boundary tests: FAIL "
                     "(check failure, exit %d)\n",
                     f.exit_code);
        return f.exit_code;
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "network transport boundary tests: FAIL "
                     "(uncaught exception: %s, exit 21)\n",
                     e.what());
        return 21;
    } catch (...) {
        std::fprintf(stderr,
                     "network transport boundary tests: FAIL "
                     "(unknown exception, exit 22)\n");
        return 22;
    }
}
