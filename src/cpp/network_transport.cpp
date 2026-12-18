/**
 * network_transport.cpp — 分布式 TCP 传输层 (基于 flowcoro::net)
 */

#include "network_transport.h"
#include "serializer.h"

/* PSK 合法性单源（R8 env/API 共用，R10 提到平台分支
 * 之前供 Windows 桩共用，删双份空白判定）：长度在
 * [MIN,MAX] 且非纯空白——空串（env 在场但未注入）与
 * 16 个空格这类占位值一律拒绝，不静默退回明文。
 * 长度门不保证熵：弱口令可被假服务器收割证明后离线
 * 爆破，部署须用高熵随机串（头文件能力边界）。 */
static bool auth_psk_valid(const char* psk) {
    if (!psk) return false;
    size_t len = strlen(psk);
    if (len < NET_AUTH_PSK_MIN_LEN || len > NET_AUTH_PSK_MAX_LEN)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = psk[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' &&
            c != '\v' && c != '\f')
            return true;
    }
    return false;  /* 纯空白占位 */
}

#if defined(_WIN32)

#include <cstring>
#include <cstdlib>

struct NetworkTransport {
    NetTransportStats stats;
};

extern "C" {

NetworkTransport* net_transport_create(const char* bind_addr, uint16_t port,
                                       MessageBus* bus, DiscoveryManager* dm) {
    (void)bind_addr; (void)port; (void)bus; (void)dm;
    /* R9：env PSK 校验与 POSIX 同口径——在场（含空串/
     * 纯空白，含 \v\f）即校验，非法 create 失败，不因
     * Windows 无 TCP 实现就静默接受误配（start 恒 -1
     * 兜底无数据面风险，但宣称口径须一致）。 */
    const char* psk_env = getenv("FLOW_NET_AUTH_PSK");
    if (psk_env && !auth_psk_valid(psk_env))
        return nullptr;
    return new NetworkTransport{};
}

void net_transport_destroy(NetworkTransport* t) { delete t; }
/* Windows 无 TCP 实现：显式失败，不再假报成功（④ 第一刀）。
 * 调用方据此知道跨机不可用，而不是以为已桥接却永不传数据。 */
int net_transport_start(NetworkTransport* t) { (void)t; return -1; }
void net_transport_stop(NetworkTransport* t) { (void)t; }
int net_transport_bridge_topic(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
int net_transport_unbridge_topic(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
int net_transport_allow_inbound_topic(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
int net_transport_disallow_inbound_topic(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
int net_transport_allow_inbound_subscription(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
int net_transport_disallow_inbound_subscription(NetworkTransport* t, const char* topic) { (void)t; (void)topic; return -1; }
/* Windows 无 TCP 实现：connect 显式失败（R3 恢复桩——R2 的
 * claim/非阻塞 connect 实现误落本分支且引用 POSIX 成员，
 * Windows 必红、POSIX 反而没改；实现已移回 POSIX 分支）。 */
int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port) { (void)t; (void)host; (void)port; return -1; }
int net_transport_set_auth_psk(NetworkTransport* t, const char* psk) { (void)t; (void)psk; return -1; }

int net_transport_disconnect(NetworkTransport* t, const char* host, uint16_t port) { (void)t; (void)host; (void)port; return -1; }
int net_transport_connection_count(NetworkTransport* t) { (void)t; return 0; }
void net_transport_get_stats(NetworkTransport* t, NetTransportStats* stats) {
    if (stats) {
        if (t) *stats = t->stats;
        else std::memset(stats, 0, sizeof(*stats));
    }
}

} /* extern "C" */

#else

#include <flowcoro/net.h>
#include <flowcoro/thread_pool.h>

#include <string>
#include <unordered_set>
#include <cstdlib>
#include <ctime>
#include <chrono>
#include <vector>
#include <unordered_map>
#include <deque>
#include <utility>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <algorithm>
#include <atomic>
#include <thread>
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cerrno>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/random.h>

#include "net_auth.h"

/* ══════════════════════════════════════════════════════════ */
/* 网络帧协议                                                  */
/* ══════════════════════════════════════════════════════════ */

static constexpr size_t kWireHeaderSize = offsetof(Message, data);
static constexpr size_t kRxChunk        = 65536;
static constexpr int    kSockBufBytes   = 256 * 1024;

static_assert(kWireHeaderSize == (size_t)NET_WIRE_HEADER_SIZE,
              "header macro and compile-time offsetof drifted");

static_assert(kWireHeaderSize <= 256,
              "wire header exceeds NET_FRAME_MAX_SIZE slack");
static_assert(kWireHeaderSize < sizeof(Message),
              "compact frames must stay smaller than legacy sizeof(Message)");

struct InboundPub {
    char topic[MSG_BUS_MAX_TOPIC_LEN];
    char sender[MSG_BUS_MAX_SENDER_LEN];
    uint32_t data_size;
    uint32_t type_id;        /* 帧头 schema 身份：校验后保留，不丢弃 */
    uint32_t schema_hash;
    uint8_t  schema_version;
    std::vector<uint8_t> data;
};

static std::string serialize_frame(const Message* msg) {
    if (!msg) return {};
    const void* payload = message_bus_message_data(msg);
    uint32_t data_size = msg->data_size;
    if (!payload) data_size = 0;
    if (data_size > MSG_BUS_MAX_DATA_SIZE) return {};

    uint32_t plen = (uint32_t)(kWireHeaderSize + data_size);
    uint32_t net_len = htonl(plen);

    /* 线上头归一化：topic_idx/shm_ref 是进程内描述符，payload_kind
     * 描述本地存储方式（SHM_REF/LOANED），都不得原样上网——对端
     * 无从解释，入站校验也会拒绝。线上恒为 INLINE 裸负载。 */
    Message wire_head;
    memcpy(&wire_head, msg, kWireHeaderSize);
    wire_head.topic_idx = -1;
    wire_head.payload_kind = MSG_PAYLOAD_INLINE;
    memset(&wire_head.shm_ref, 0, sizeof(wire_head.shm_ref));
    wire_head.data_size = data_size;

    std::string frame;
    frame.reserve(4u + plen);
    frame.append(reinterpret_cast<const char*>(&net_len), 4);
    frame.append(reinterpret_cast<const char*>(&wire_head), kWireHeaderSize);
    if (data_size > 0) {
        frame.append(reinterpret_cast<const char*>(payload), data_size);
    }
    return frame;
}

/* 定长字符串字段必须 NUL 结尾；topic 另要求非空且字符集合法
 * （与本地 topic 命名一致），sender 允许空但须可打印。 */
static bool wire_str_valid(const char* str, size_t cap, bool is_topic) {
    size_t len = 0;
    while (len < cap && str[len] != '\0') {
        unsigned char c = (unsigned char)str[len];
        if (is_topic) {
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '/' || c == '_' ||
                      c == '-' || c == '.';
            if (!ok) return false;
        } else if (c < 0x20 || c == 0x7f) {
            return false;
        }
        len++;
    }
    if (len == cap) return false;              /* 无 NUL 结尾 */
    if (is_topic && len == 0) return false;
    return true;
}

/* 帧头校验（fail-closed）：任何不合规返回 false，调用方计数并
 * 关闭连接。type/schema/endian 不再丢弃——在此校验并保留身份。 */
static bool decode_frame(const uint8_t* data, size_t len, InboundPub* out) {
    if (!data || !out || len < kWireHeaderSize) return false;

    Message head;
    memcpy(&head, data, kWireHeaderSize);

    if (head.data_size > MSG_BUS_MAX_DATA_SIZE) return false;
    const bool compact = (len == kWireHeaderSize + (size_t)head.data_size);
    /* legacy 整结构体帧：data_size 不得越出内联 data[] 容量，
     * 且 data_size 之后必须全零填充——尾随垃圾一律拒绝，
     * 与 discovery 精确长度口径一致（R2）。旧发送方若带未
     * 清零的 data[] 残留会被拒，须升级 compact 或清零。 */
    bool legacy = false;
    if (!compact && len == sizeof(Message) &&
        head.data_size <= MSG_INLINE_MAX_SIZE) {
        legacy = true;
        for (size_t i = kWireHeaderSize + head.data_size; i < len; i++) {
            if (data[i] != 0) { legacy = false; break; }
        }
    }
    if (!legacy && !compact) return false;

    /* 只接受普通发布帧：REQUEST/REPLY 是进程内 RPC 语义，
     * 跨机注入不得借此触发本地服务处理函数。 */
    if (head.type != MSG_TYPE_PUBLISH) return false;
    /* 线上负载恒为裸字节：SHM_REF/LOANED 描述符跨机无意义。 */
    if (head.payload_kind != MSG_PAYLOAD_INLINE) return false;
    /* wire 恒小端（serializer_endian_marker 恒报 LE）：只接受
     * 未标记(0)或 LE 标记，BE/未知标记拒绝而非假装已转换。 */
    if (head.endian_marker != 0 &&
        head.endian_marker != ENDIAN_MARKER_LE) return false;

    if (!wire_str_valid(head.topic, MSG_BUS_MAX_TOPIC_LEN, true))
        return false;
    if (!wire_str_valid(head.sender, MSG_BUS_MAX_SENDER_LEN, false))
        return false;

    /* schema 身份校验：raw 流量 type_id=0 且 hash/version 须为 0
     * （不一致即伪造/错位头）；typed 流量必须本地已注册且
     * schema 兼容，未注册/INCOMPATIBLE 一律拒绝，不再 fail-open。 */
    if (head.type_id == 0) {
        if (head.schema_hash != 0 || head.schema_version != 0)
            return false;
    } else {
        const TypeRegistryEntry* entry =
            serializer_lookup_type(head.type_id);
        if (!entry) return false;
        SchemaCompat compat = serializer_check_compat(
            entry->type_name, head.schema_version, head.schema_hash);
        if (compat == SCHEMA_INCOMPATIBLE || compat == SCHEMA_UNKNOWN)
            return false;
    }

    memcpy(out->topic, head.topic, MSG_BUS_MAX_TOPIC_LEN);
    memcpy(out->sender, head.sender, MSG_BUS_MAX_SENDER_LEN);
    out->data_size = head.data_size;
    out->type_id = head.type_id;
    out->schema_hash = head.schema_hash;
    out->schema_version = head.schema_version;
    const uint8_t* payload = data + kWireHeaderSize;
    out->data.assign(payload, payload + head.data_size);
    return true;
}

/* 返回 false 表示未能置非阻塞：调用方必须关闭该 fd，
 * 否则后续 recv/send/connect 退化为阻塞面（R4 查返回值）。 */
static bool configure_tcp_socket(int fd) {
    int flag = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
    int bufsz = kSockBufBytes;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
    /* TCP keepalive：静默死亡的对端（断电/拔线）由内核
     * 探活判死，recv 报错后回收；出站空闲不误杀靠的是
     * 不做应用层空闲回收，keepalive 只判真死亡。 */
    int keepalive = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive,
               sizeof(keepalive));
#ifdef TCP_KEEPIDLE
    int keepidle = 30, keepintvl = 10, keepcnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle,
               sizeof(keepidle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl,
               sizeof(keepintvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt,
               sizeof(keepcnt));
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/* ══════════════════════════════════════════════════════════ */
/* Bridge subscription (needs to be outside NetworkTransport)  */
/* ══════════════════════════════════════════════════════════ */

struct NetworkTransport;  /* fwd */

struct BridgeSub {
    NetworkTransport* t;
    std::string       topic;
};

static constexpr const char* NET_FORWARD_PREFIX = "@net:";

/* ══════════════════════════════════════════════════════════ */
/* 连接状态                                                    */
/* ══════════════════════════════════════════════════════════ */

struct PeerConn {
    std::string            host;
    uint16_t               port;
    int                    fd;          // -1 = disconnected
    std::atomic<bool>      active;
    std::mutex             write_mutex; // protect concurrent writes
    std::vector<uint8_t>   rx_buffer;
    bool                   outbound = false;      /* 本端主动 connect */
    bool                   auto_managed = false;  /* discovery 自动建连（R5 departed 回收面） */
    /* R6 departed 入站面：入站 peer 源 IP 曾与存活拓扑节点
     * 相同即关联该节点（选举落败方等连入的连接）；节点
     * 离开拓扑后对账关闭。未关联的入站（手动/未知来源）
     * 不被 departed 回收。身份只绑源 IP（临时源端口无法
     * 对账，无认证下同 IP 多节点不可区分，明说边界）。 */
    bool                   discovery_associated = false;
    /* 以下活动时间戳读写全在 peers_mutex 下（bridge 发送、
     * recv drain、dedup 判定同锁），无裸写竞态。 */
    uint64_t               last_recv_ms = 0;      /* monotonic，最近收到字节 */
    uint64_t               last_send_ms = 0;      /* monotonic，最近成功发送（R5 dedup 活跃） */
    uint64_t               connected_since_ms = 0;
    uint64_t               partial_since_ms = 0;  /* 半帧起始，0=无半帧 */
    /* R7 PSK 认证：配了 PSK 的入站 peer 在握手完成前
     * authenticated=false——recv 不投递其帧、bridge 不向
     * 其出站；auth_tx 是待发挑战/证明字节（非阻塞 send
     * 可能部分发送，recv 线程周期 flush，bridge 在其
     * 清空前不出站防帧字节插队进握手流）。出站 peer 在
     * connect_impl 内同步完成握手后才入表，恒 true。 */
    bool                   authenticated = true;
    uint8_t                auth_server_nonce[32] = {};
    /* R12：宽限起点显式记账，不再由 deadline 反推
     * （deadline 语义/预算变化时反推会静默漂移）。
     * 入站 peer 入表时置位；出站恒 0。 */
    uint64_t               accept_ms = 0;
    uint64_t               auth_deadline_ms = 0;
    std::string            auth_tx;
};

static uint64_t monotonic_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ══════════════════════════════════════════════════════════ */
/* PSK 双向挑战-应答（R7 认证第一刀）                          */
/* ══════════════════════════════════════════════════════════ */
/* 线上握手（帧流之前，定长原始字节）：
 *   server -> client: "KNA1" + server_nonce(32)
 *   client -> server: "KNA2" + client_nonce(32) + proof(32)
 *   server -> client: "KNA3" + proof(32)
 * proof = HMAC-SHA256(psk, domain || peer_nonce || own_nonce)，
 * client/server 域分离防反射。只证明持钥：不加密、不逐帧
 * 完整性、discovery 仍未认证（头文件能力边界）。 */
static constexpr size_t kAuthNonceLen = 32;
static constexpr size_t kAuthChallengeLen = 4 + kAuthNonceLen;
static constexpr size_t kAuthResponseLen = 4 + kAuthNonceLen + 32;
static constexpr size_t kAuthProofLen = 4 + 32;

static bool auth_random(uint8_t* out, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = getrandom(out + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += (size_t)n;
    }
    return true;
}

static void auth_proof(const std::string& psk, const char* domain,
                       const uint8_t peer_nonce[kAuthNonceLen],
                       const uint8_t own_nonce[kAuthNonceLen],
                       uint8_t out[32]) {
    std::string msg(domain);
    msg.append((const char*)peer_nonce, kAuthNonceLen);
    msg.append((const char*)own_nonce, kAuthNonceLen);
    kun_net_auth::hmac_sha256(
        (const uint8_t*)psk.data(), psk.size(),
        (const uint8_t*)msg.data(), msg.size(), out);
}

/* 调用方持 peers_mutex。非阻塞 flush 待发握手字节；
 * 返回 false 表示发送硬错误（调用方关闭 peer）。 */
static bool flush_auth_tx(PeerConn* peer) {
    while (!peer->auth_tx.empty()) {
        ssize_t n = send(peer->fd, peer->auth_tx.data(),
                         peer->auth_tx.size(), MSG_NOSIGNAL);
        if (n > 0) {
            peer->auth_tx.erase(0, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;  /* 下周期 recv 线程再 flush */
        return false;
    }
    return true;
}

struct NetworkTransport {
    std::string             bind_addr;
    uint16_t                port;
    MessageBus*             bus;
    DiscoveryManager*       discovery;

    int                     listen_fd;
    std::atomic<bool>       running;
    /* 生命周期状态机（R4）：create=CREATED，start=RUNNING，
     * stop=STOPPED（可再 start），destroy=DESTROYING。
     * 自动建连/手动 connect/桥接出站只在 RUNNING 放行；
     * lifecycle_gen 每次 start/stop/destroy 递增，在途
     * connect 据此中止，不在 stop 后复活连接。 */
    enum class Lifecycle { kCreated, kRunning, kStopped, kDestroying };
    std::atomic<Lifecycle>  lifecycle{Lifecycle::kCreated};
    std::atomic<uint64_t>   lifecycle_gen{0};
    std::mutex              lifecycle_mutex;  /* 串行 start/stop/destroy */

    std::vector<PeerConn*>  peers;
    std::mutex              peers_mutex;

    std::vector<std::string> bridged_topics;  /* 仅出站，不授予入站 */
    /* 入站白名单按所有者分开记账（R3）：显式 API / 订阅意图 /
     * 环境变量三份引用互不抵扣，任一 >0 即放行。R2 共用一个
     * 计数器时 disallow 能扣掉订阅/env 的那一份且不自愈。 */
    struct InboundAllowRefs {
        int explicit_refs = 0;
        int subscription_refs = 0;
        int env_refs = 0;
        int total() const {
            return explicit_refs + subscription_refs + env_refs;
        }
    };
    std::unordered_map<std::string, InboundAllowRefs> inbound_topics;
    std::mutex              bridge_mutex;

    /* discovery 自动建连队列 + 电平对账（R3 入队、R4 对账）：
     * 发现回调只登记期望目标并入队，worker 池执行 connect
     * ——回调不持 cb_mutex 建连。期望目标保留在 auto_targets
     * 直到建连成功/节点离开拓扑/stop：队列满丢弃或 connect
     * 失败都按退避重试，周期拓扑扫描补齐错过的 joined。
     * 多 worker 并行建连，黑洞目标不串行饿死合法目标。 */
    struct AutoConnectTarget {
        std::string host;
        uint16_t    port = 0;
        uint64_t    next_attempt_ms = 0;
        uint32_t    failures = 0;
        bool        queued = false;
        bool        inflight = false;
        /* R5 抖动退避记忆：建连成功不删期望目标，保留
         * failures 直到连接存活满健康窗；短命断开按失败
         * 记账退避，防「连上即断」约 1Hz 重连风暴。 */
        bool        connected = false;
        uint64_t    connected_since_ms = 0;
        bool        departed = false;  /* 已离开拓扑（在途完成时回收） */
    };
    std::deque<std::string> connect_queue;  /* auto_targets 的 key */
    std::unordered_map<std::string, AutoConnectTarget> auto_targets;
    /* R6 退避记忆跨 departed 保留：目标离开拓扑被剪除时
     * failures 不清零，快速 GOODBYE->HELLO 重入恢复计数
     * 且首连不早于 departed 时刻+退避，防拓扑抖动洗掉
     * 抖动记忆。记忆过期（retry 时刻+健康窗）后遗忘，
     * 合法晚重入不被旧退避拖延。持 connect_queue_mutex，
     * 上限同 auto_targets，满时淘汰最早过期者。stop 清空
     * （与 R5 stop 重置退避记忆口径一致）。 */
    struct BackoffMemory {
        uint32_t failures = 0;
        uint64_t retry_not_before_ms = 0;
        uint64_t expires_ms = 0;
    };
    std::unordered_map<std::string, BackoffMemory> backoff_memory;
    /* 存活拓扑 IP 缓存（R6 入站关联）：reconcile 每周期
     * 重建、joined 回调即时加入；accept 只查缓存不拷贝
     * 整张拓扑图（连接洪水下拷贝是大对象放大）。缓存
     * 最多滞后一个对账周期，滞后期间关联的入站 peer
     * 由下轮对账按新鲜存活集判定去留。 */
    std::unordered_set<std::string> discovery_alive_ips;
    std::mutex              discovery_alive_mutex;
    std::mutex              connect_queue_mutex;
    std::condition_variable connect_queue_cv;
    bool                    connect_worker_stop = false;  /* 持 queue 锁 */
    uint64_t                next_reconcile_ms = 0;        /* 持 queue 锁 */
    std::vector<std::thread> connect_threads;

    /* connect claim（R4 共享结果）：首个建连者占位执行，
     * 并发同目标等待同一 claim 并同报成败——旧实现见
     * claim 即返回 0，首个失败时第二调用方假报成功。 */
    struct ConnectClaim {
        bool done = false;
        int  result = -1;
        /* R6：手动 connect 等待者在等待前登记 pin 意图，
         * owner 发布 peer 的同一临界区据此落 pin——只靠
         * 等待者唤醒后补 pin 时，departed 对账可能已在
         * 唤醒前关闭这条 auto peer，手动成功却无连接。
         * 持 peers_mutex 读写。 */
        bool manual_pin = false;
        /* R12 claim 分账：owner 是手动还是自动。手动
         * owner 有独立上限，给自动 worker 预留额度，
         * 手动并发洪水不能占满自动建连。持 peers_mutex。 */
        bool owner_auto = false;
    };
    std::unordered_map<std::string, std::shared_ptr<ConnectClaim>>
        connect_claims;  /* 持 peers_mutex */
    std::condition_variable connect_claim_cv;  /* 配 peers_mutex */
    /* R5 destroy 寿命：已进入 connect_impl 的调用方计数。
     * stop/destroy 等其全部退出才返回/释放对象——旧实现
     * 只等 claim 清空，等待者被唤醒后仍读 stats，destroy
     * 可在其返回前 delete 本对象。契约：destroy 前须停止
     * 新 API 调用进入，已进入者由 destroy 等待退出。 */
    std::mutex              connect_api_mutex;
    std::condition_variable connect_api_cv;
    int                     connect_api_inflight = 0;  /* 持 connect_api_mutex */
    uint64_t                peer_idle_timeout_ms = NET_PEER_IDLE_TIMEOUT_MS;
    /* R7 PSK：空 = 未认证旧口径。set_auth_psk 只在未运行
     * 态改，读方（accept/connect/recv）取快照，auth_mutex
     * 防与 stop 后换钥竞态。 */
    std::string             auth_psk;
    std::mutex              auth_mutex;

    /* Background threads */
    std::thread             accept_thread;
    std::thread             recv_thread;

    /* stats 全 atomic（R4）：多锁域递增 + get_stats 裸拷贝
     * 是数据竞态；计数各自原子，get_stats 逐字段 load。
     * 快照非事务一致（字段间可差一个周期），计数本身不丢。 */
    struct AtomicStats {
        std::atomic<uint64_t> bytes_sent{0};
        std::atomic<uint64_t> bytes_received{0};
        std::atomic<uint64_t> msgs_sent{0};
        std::atomic<uint64_t> msgs_received{0};
        std::atomic<uint64_t> connects{0};
        std::atomic<uint64_t> disconnects{0};
        std::atomic<uint64_t> send_errors{0};
        std::atomic<uint64_t> msgs_rejected_topic{0};
        std::atomic<uint64_t> msgs_rejected_frame{0};
        std::atomic<uint64_t> connections_rejected{0};
        std::atomic<uint64_t> peers_timed_out{0};
        std::atomic<uint64_t> connects_deduped{0};
        std::atomic<uint64_t> connects_queue_dropped{0};
        std::atomic<uint64_t> connects_failed{0};
        std::atomic<uint64_t> connects_dropped_not_running{0};
        std::atomic<uint64_t> connects_departed_closed{0};
        std::atomic<uint64_t> connects_flap_backoffs{0};
        std::atomic<uint64_t> auth_rejected{0};
        std::atomic<uint64_t> auth_timeouts{0};
    };
    AtomicStats             stats;

    /* Bridge subscriptions */
    std::vector<BridgeSub*> subs;
};

static std::string auth_psk_snapshot(NetworkTransport* t) {
    std::lock_guard<std::mutex> lock(t->auth_mutex);
    return t->auth_psk;
}

static void close_peer(NetworkTransport* t, PeerConn* peer);

/* ══════════════════════════════════════════════════════════ */
/* 出站桥接回调                                                */
/* ══════════════════════════════════════════════════════════ */

static void bridge_outbound_cb(const Message* msg, void* user_data) {
    auto* sub = (BridgeSub*)user_data;
    auto* t   = sub->t;
    if (!msg || strncmp(msg->sender, NET_FORWARD_PREFIX,
                        strlen(NET_FORWARD_PREFIX)) == 0) {
        return;
    }

    std::string frame = serialize_frame(msg);
    if (frame.empty()) return;

    std::lock_guard<std::mutex> lock(t->peers_mutex);
    /* 生命周期门（R4）：非 RUNNING 不出站。stop 关 peer 与
     * 此门双保险，stop 返回后 publish 不再外发。 */
    if (t->lifecycle.load() != NetworkTransport::Lifecycle::kRunning)
        return;
    for (auto* peer : t->peers) {
        if (!peer->active || peer->fd < 0) continue;
        /* R7：未完成 PSK 握手的 peer 不接收桥接数据，
         * 握手字节未 flush 完也不出站（防帧插队进握手流）。 */
        if (!peer->authenticated || !peer->auth_tx.empty()) continue;

        std::lock_guard<std::mutex> wlock(peer->write_mutex);
        size_t sent = 0;
        while (sent < frame.size()) {
            ssize_t n = send(peer->fd, frame.data() + sent,
                             frame.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { peer->fd, POLLOUT, 0 };
                if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLOUT))
                    continue;
            }
            t->stats.send_errors++;
            close_peer(t, peer);
            break;
        }
        if (sent == frame.size()) {
            peer->last_send_ms = monotonic_ms();
            t->stats.bytes_sent += (uint64_t)sent;
            t->stats.msgs_sent++;
        }
    }
}

/* ══════════════════════════════════════════════════════════ */
/* 入站接收线程                                                */
/* ══════════════════════════════════════════════════════════ */

static void close_peer(NetworkTransport* t, PeerConn* peer) {
    if (!peer) return;
    if (peer->fd >= 0) {
        close(peer->fd);
        peer->fd = -1;
    }
    if (peer->active.exchange(false)) {
        t->stats.disconnects++;
    }
}

/* 入站白名单判定（方向分离，R2）：只认显式 allow/订阅意图
 * 登记的 inbound_topics，出站 bridged_topics 不授予入站权。
 * 总线 remap 后的最终投递 topic 同样须在白名单内——remap
 * 不能把已授权 topic 改道成未授权（含敏感）topic。 */
static bool inbound_topic_allowed(NetworkTransport* t, const char* topic) {
    char resolved[MSG_BUS_MAX_TOPIC_LEN];
    message_bus_resolve_topic(t->bus, topic, resolved);
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    auto it = t->inbound_topics.find(topic);
    if (it == t->inbound_topics.end() || it->second.total() <= 0)
        return false;
    if (strcmp(resolved, topic) != 0) {
        auto rit = t->inbound_topics.find(resolved);
        if (rit == t->inbound_topics.end() || rit->second.total() <= 0)
            return false;
    }
    return true;
}

/* 单 peer 单周期有界 drain：帧数/字节预算耗尽即返回，余下数据
 * 留在 socket/rx_buffer 下周期再处理。调用方持 peers_mutex，
 * 预算保证合法帧洪水也不能无界持锁饿死出站/accept。 */
static void drain_peer(NetworkTransport* t, PeerConn* peer,
                       uint8_t* buf, size_t buf_sz,
                       std::vector<InboundPub>& inbound) {
    size_t frames = 0;
    size_t bytes = 0;
    for (;;) {
        /* R7 未认证入站：先消费定长握手应答，验不过计数
         * 关连接，其任何帧都不进投递面。应答未到齐则
         * 落到下方 recv 继续攒（auth_deadline 在 recv
         * 线程超时面兜底，不无限占槽）。 */
        if (!peer->authenticated) {
            if (peer->rx_buffer.size() < kAuthResponseLen) {
                /* fall through to recv below */
            } else {
                const uint8_t* resp = peer->rx_buffer.data();
                std::string psk = auth_psk_snapshot(t);
                uint8_t expect[32];
                auth_proof(psk, "kun-net-auth-v1/client",
                           peer->auth_server_nonce, resp + 4, expect);
                bool ok = !psk.empty() &&
                    std::memcmp(resp, "KNA2", 4) == 0 &&
                    kun_net_auth::ct_equal(resp + 4 + kAuthNonceLen,
                                           expect, 32);
                if (!ok) {
                    printf("[net_transport] auth rejected peer %s:%u\n",
                           peer->host.c_str(), peer->port);
                    t->stats.auth_rejected++;
                    close_peer(t, peer);
                    return;
                }
                uint8_t client_nonce[kAuthNonceLen];
                std::memcpy(client_nonce, resp + 4, kAuthNonceLen);
                peer->rx_buffer.erase(
                    peer->rx_buffer.begin(),
                    peer->rx_buffer.begin() +
                        (std::ptrdiff_t)kAuthResponseLen);
                peer->authenticated = true;
                peer->auth_deadline_ms = 0;
                uint8_t proof[32];
                auth_proof(psk, "kun-net-auth-v1/server",
                           client_nonce, peer->auth_server_nonce,
                           proof);
                peer->auth_tx.append("KNA3", 4);
                peer->auth_tx.append((const char*)proof, 32);
                if (!flush_auth_tx(peer)) {
                    close_peer(t, peer);
                    return;
                }
                continue;  /* 余下字节按正常帧流处理 */
            }
        }
        /* 先处理已缓冲的完整帧 */
        size_t consumed = 0;
        while (peer->authenticated &&
               peer->rx_buffer.size() - consumed >= 4) {
            if (frames >= NET_DRAIN_MAX_FRAMES_PER_CYCLE ||
                bytes >= NET_DRAIN_MAX_BYTES_PER_CYCLE)
                break;
            uint32_t net_len = 0;
            memcpy(&net_len, peer->rx_buffer.data() + consumed, 4);
            uint32_t payload = ntohl(net_len);
            if (payload < kWireHeaderSize ||
                payload > kWireHeaderSize + MSG_BUS_MAX_DATA_SIZE) {
                t->stats.msgs_rejected_frame++;
                close_peer(t, peer);
                return;
            }
            size_t frame_size = 4u + (size_t)payload;
            if (peer->rx_buffer.size() - consumed < frame_size) break;

            InboundPub msg;
            if (!decode_frame(peer->rx_buffer.data() + consumed + 4,
                              payload, &msg)) {
                t->stats.msgs_rejected_frame++;
                close_peer(t, peer);
                return;
            }
            t->stats.bytes_received += (uint64_t)frame_size;
            t->stats.msgs_received++;
            inbound.push_back(std::move(msg));
            consumed += frame_size;
            frames++;
            bytes += frame_size;
        }
        if (consumed > 0) {
            peer->rx_buffer.erase(peer->rx_buffer.begin(),
                                  peer->rx_buffer.begin() + (std::ptrdiff_t)consumed);
        }
        if (frames >= NET_DRAIN_MAX_FRAMES_PER_CYCLE ||
            bytes >= NET_DRAIN_MAX_BYTES_PER_CYCLE)
            return;
        /* 缓冲里还有完整帧未处理（预算外）时不该再 recv 囤积；
         * 上面循环已处理到只剩半帧或预算耗尽，此处只剩半帧。 */
        if (peer->rx_buffer.size() > NET_FRAME_MAX_SIZE + kRxChunk) {
            /* 半帧囤积超上限：协议违规，断连防内存占用 */
            t->stats.msgs_rejected_frame++;
            close_peer(t, peer);
            return;
        }

        ssize_t n = recv(peer->fd, buf, buf_sz, MSG_DONTWAIT);
        if (n > 0) peer->last_recv_ms = monotonic_ms();
        if (n == 0) {
            printf("[net_transport] peer %s:%u disconnected\n",
                   peer->host.c_str(), peer->port);
            /* R10 入站 EOF 分账对齐：握手未完成就断开
             * （读挑战后直接走人）与出站 EOF/坏 magic
             * 同计 auth_rejected，监控面看得到未认证探
             * 测；已认证 peer 正常断开不计。 */
            if (!peer->authenticated)
                t->stats.auth_rejected++;
            close_peer(t, peer);
            return;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (!peer->authenticated)
                t->stats.auth_rejected++;
            close_peer(t, peer);
            return;
        }
        peer->rx_buffer.insert(peer->rx_buffer.end(), buf, buf + n);
    }
}

static void recv_thread_fn(NetworkTransport* t) {
    uint8_t buf[kRxChunk];

    while (t->running) {
        /* Messages received this cycle, published AFTER releasing peers_mutex.
         * Publishing under the lock is unsafe: message_bus delivery can re-enter
         * the transport (e.g. bridge_outbound_cb also locks peers_mutex), which
         * would self-deadlock and permanently starve every other peers_mutex
         * user (accept, outbound bridge, and connection_count used by the
         * monitor/state-file writer). */
        std::vector<InboundPub> inbound;

        {
            /* Drain under the lock (non-blocking recv). Never hold this lock
             * across a waiting poll — outbound send needs it to put bytes on
             * the wire. Idle wait happens after unlock. */
            std::lock_guard<std::mutex> lock(t->peers_mutex);
            uint64_t now_ms = monotonic_ms();
            uint64_t partial_timeout = t->peer_idle_timeout_ms / 6;
            if (partial_timeout == 0) partial_timeout = 1;
            for (auto* peer : t->peers) {
                if (!peer->active || peer->fd < 0) continue;
                /* 空闲/半帧超时回收（R2+R4）：慢速半帧占满
                 * 连接上限时合法对端被永久拒绝，须主动回收。
                 * 空闲只回收**入站** peer：出站对端可能只收
                 * 不发（纯接收节点），空闲不等于死亡；但半帧
                 * 停滞对出站同样回收——旧实现出站整段豁免，
                 * 半帧停滞的出站 peer 永久占槽且 dedup 还对
                 * 它报成功。静默死亡判死仍归重连刀。 */
                bool has_partial = !peer->rx_buffer.empty();
                if (has_partial && peer->partial_since_ms == 0)
                    peer->partial_since_ms = now_ms;
                if (!has_partial) peer->partial_since_ms = 0;
                if (!peer->auth_tx.empty() &&
                    !flush_auth_tx(peer)) {
                    close_peer(t, peer);
                    continue;
                }
                if (!peer->authenticated &&
                    peer->auth_deadline_ms != 0 &&
                    now_ms > peer->auth_deadline_ms) {
                    printf("[net_transport] auth timeout peer %s:%u\n",
                           peer->host.c_str(), peer->port);
                    /* R8 分账：超时计 auth_timeouts，不与
                     * 证明验不过的 auth_rejected 混记。 */
                    t->stats.auth_timeouts++;
                    t->stats.peers_timed_out++;
                    close_peer(t, peer);
                    continue;
                }
                bool idle_dead = !peer->outbound &&
                    peer->last_recv_ms != 0 &&
                    now_ms - peer->last_recv_ms > t->peer_idle_timeout_ms;
                bool partial_dead = has_partial &&
                    now_ms - peer->partial_since_ms > partial_timeout;
                if (idle_dead || partial_dead) {
                    printf("[net_transport] peer %s:%u timed out (%s)\n",
                           peer->host.c_str(), peer->port,
                           partial_dead ? "partial frame" : "idle");
                    /* R11 分账：未认证 peer 半帧/空闲停滞
                     * 先于 auth deadline 被回收（partial
                     * 超时配置短于握手预算形态）同属握手
                     * 超时，计 auth_timeouts，不让监控面
                     * 只看到 peers_timed_out（R10 可靠性席
                     * G2）。出站 peer 恒已认证不误计。 */
                    if (!peer->authenticated)
                        t->stats.auth_timeouts++;
                    t->stats.peers_timed_out++;
                    close_peer(t, peer);
                    continue;
                }
                drain_peer(t, peer, buf, sizeof(buf), inbound);
                if (!peer->rx_buffer.empty() &&
                    peer->partial_since_ms == 0)
                    peer->partial_since_ms = monotonic_ms();
                if (peer->rx_buffer.empty())
                    peer->partial_since_ms = 0;
            }
        }

        for (const auto& msg : inbound) {
            /* 入站白名单门：未桥接/未显式允许的 topic、以及
             * 未显式授权的敏感 topic，一律拒绝并计数，
             * 不 publish 到本地总线（连接保留，合法 topic
             * 不受牵连）。 */
            if (!inbound_topic_allowed(t, msg.topic)) {
                std::lock_guard<std::mutex> lock(t->peers_mutex);
                t->stats.msgs_rejected_topic++;
                continue;
            }
            char sender[MSG_BUS_MAX_SENDER_LEN];
            snprintf(sender, sizeof(sender), "%s%s",
                     NET_FORWARD_PREFIX, msg.sender);
            const void* payload =
                msg.data.empty() ? nullptr : msg.data.data();
            /* typed 身份保真（R2）：校验过的 type_id 以 typed
             * publish 投递，下游可据 type_id/schema 双判，
             * 不再降为 raw 丢身份。sender 仍是未认证自报值，
             * @net: 前缀只标来源类别不证明身份。 */
            if (msg.type_id != 0) {
                const TypeRegistryEntry* entry =
                    serializer_lookup_type(msg.type_id);
                if (entry) {
                    message_bus_publish_typed(t->bus, msg.topic, sender,
                                              entry->type_name, payload,
                                              msg.data_size);
                    continue;
                }
            }
            message_bus_publish(t->bus, msg.topic, sender, payload,
                                msg.data_size);
        }

        if (inbound.empty())
            usleep(200);
    }
}

/* ══════════════════════════════════════════════════════════ */
/* Accept 线程                                                 */
/* ══════════════════════════════════════════════════════════ */

/* 调用方持 peers_mutex。回收已断开 peer（旧实现只增不减，
 * 断开的 PeerConn 永久占位），返回当前活跃连接数。 */
static int reap_and_count_active(NetworkTransport* t) {
    int active = 0;
    for (auto it = t->peers.begin(); it != t->peers.end();) {
        PeerConn* peer = *it;
        if (!peer->active) {
            if (peer->fd >= 0) close(peer->fd);
            delete peer;
            it = t->peers.erase(it);
        } else {
            active++;
            ++it;
        }
    }
    return active;
}

/* 未认证入站谓词单源（R10）：accept 预计数、出站预检、
 * 淘汰三处共用，谓词加条件只改这里不分叉。调用方持
 * peers_mutex。 */
static bool is_unauth_inbound(const PeerConn* peer) {
    return peer->active && !peer->outbound &&
           !peer->authenticated;
}
static int count_unauth_locked(NetworkTransport* t) {
    int unauth = 0;
    for (auto* peer : t->peers)
        if (is_unauth_inbound(peer)) unauth++;
    return unauth;
}

/* 调用方持 peers_mutex。淘汰宽限外最新未认证入站者
 * （R8 子上限 / R9 总上限让位共用单源）：淘汰计
 * connections_rejected，返回是否真淘汰。R10 公平性
 * 方向修正：旧口径淘汰最旧者，慢合法握手（跨机 RTT/
 * 调度延迟，应答稍慢）永远最旧、洪水连接永远年轻，
 * 合法者先到时第 16 条洪水触发淘汰恰好先踢合法者
 * （两席亲跑实锤）；改淘汰最新者后洪水后来者踢自己
 * 人，先到的合法握手不被后到洪水挤掉。R11 宽限修
 * 正另一半形态：合法者后到时一度是最新者，下一条
 * churn 连接确定性淘汰它（R10 两席亲跑实锤）——accept
 * 后 NET_AUTH_EVICT_GRACE_MS 内不可淘汰，候选取宽限
 * 外最新者；无可淘汰者时返回 false，调用方拒绝新连
 * 接（子上限硬顶）。重试保证边界（R12 收窄）：被拒
 * 者不入表不刷新表龄；洪水任一宽限窗新准入少于子
 * 上限（持续 churn <16/s）时表内必然出现可淘汰者/
 * 空槽，合法重试连入且握手宽限内完成即免疫。持续
 * churn 准入率达到阈值可维持全表宽限内并抢占老化
 * 槽，仍可饿死重试；超宽限慢合法者与静默洪水不可
 * 区分，仍可被淘汰。不宣称根除。
 * close_peer 在上方已定义。 */
static bool evict_newest_unauth_locked(NetworkTransport* t) {
    uint64_t now_ms = monotonic_ms();
    PeerConn* newest = nullptr;
    for (auto* peer : t->peers) {
        if (!is_unauth_inbound(peer)) continue;
        /* 宽限起点只认显式 accept_ms（R12），不由
         * deadline 反推。accept_ms=0 是不变量破坏，
         * fail-safe 按宽限内处理不误淘汰。 */
        if (peer->accept_ms == 0 ||
            now_ms - peer->accept_ms < NET_AUTH_EVICT_GRACE_MS)
            continue;
        /* 宽限外最大 accept_ms 者最新；同毫秒 tie 取表
         * 内靠后者（push_back 顺序）。 */
        if (!newest || peer->accept_ms >= newest->accept_ms)
            newest = peer;
    }
    if (!newest) return false;
    t->stats.connections_rejected++;
    close_peer(t, newest);
    return true;
}

/* 入站源 IP 是否与存活拓扑节点相同（R6 departed 入站
 * 关联判定）：查缓存集，不看选举结果——选举落败方等
 * 连入时对端不在期望集，但其入站连接仍应在 departed
 * 时回收。调用方不持 peers_mutex。 */
static bool discovery_ip_alive(NetworkTransport* t,
                               const std::string& host) {
    if (!t->discovery) return false;
    std::lock_guard<std::mutex> lock(t->discovery_alive_mutex);
    return t->discovery_alive_ips.count(host) > 0;
}

static void accept_thread_fn(NetworkTransport* t) {
    while (t->running) {
        int listen_fd = t->listen_fd;
        if (listen_fd < 0) break;

        struct pollfd pfd = { listen_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 10);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            if (errno == EBADF) break;
            continue;
        }

        std::string peer_host = inet_ntoa(client_addr.sin_addr);
        uint16_t peer_port = ntohs(client_addr.sin_port);
        bool associated = discovery_ip_alive(t, peer_host);
        {
            std::lock_guard<std::mutex> lock(t->peers_mutex);
            /* R8 未认证子上限 + 淘汰，R9 顺序修正，R10
             * 淘汰最新，R11 淘汰宽限（公平性见 helper
             * 注释）：淘汰判定必须排在总上限检查之前——
             * R8 先查总上限，16 已认证 + 16 未认证混合占
             * 满 32 时新合法连接在总上限处直接被拒、淘汰
             * 根本不执行，攻击者滚动维持 16 条未认证即可
             * 确定性饿死合法新节点（两席亲跑实锤）。现口
             * 径：未认证达子上限、或总表满且存在未认证
             * peer 时，先淘汰宽限外最新未认证给新连接让
             * 位，再查总上限。无可淘汰者（未认证全在宽
             * 限内）时拒绝新连接、子上限硬顶。重试保证
             * 仅限洪水准入率低于子上限/宽限且合法握手
             * 宽限内完成（R12，见 helper/头文件）；持续
             * 高速 churn 仍可饿死。淘汰与拒绝均计
             * connections_rejected。 */
            int active = reap_and_count_active(t);
            std::string accept_psk = auth_psk_snapshot(t);
            if (!accept_psk.empty()) {
                int unauth = count_unauth_locked(t);
                if (unauth >= NET_MAX_UNAUTH_CONNECTIONS ||
                    (active >= NET_MAX_CONNECTIONS && unauth > 0)) {
                    if (evict_newest_unauth_locked(t)) {
                        active--;
                    } else {
                        t->stats.connections_rejected++;
                        close(client_fd);
                        continue;
                    }
                }
            }
            /* 连接上限：超限立即关闭并计数，不给洪水留无界 fd/
             * 内存占用。NET_MAX_CONNECTIONS 此前是死常量。 */
            if (active >= NET_MAX_CONNECTIONS) {
                t->stats.connections_rejected++;
                close(client_fd);
                continue;
            }
            /* TCP_NODELAY + larger sockbuf + non-blocking */
            if (!configure_tcp_socket(client_fd)) {
                t->stats.connections_rejected++;
                close(client_fd);
                continue;
            }
            auto* peer = new PeerConn();
            peer->host   = peer_host;
            peer->port   = peer_port;
            peer->fd     = client_fd;
            peer->active = true;
            peer->outbound = false;
            peer->discovery_associated = associated;
            peer->accept_ms = monotonic_ms();
            peer->last_recv_ms = peer->accept_ms;
            /* R7：配了 PSK 即发挑战并置未认证，握手完成前
             * 不投递/不出站（drain/bridge 双门）。随机源
             * 失败 fail-closed 关连接，不发可预测 nonce。 */
            if (!accept_psk.empty()) {
                if (!auth_random(peer->auth_server_nonce,
                                 kAuthNonceLen)) {
                    t->stats.auth_rejected++;
                    close(client_fd);
                    delete peer;
                    continue;
                }
                peer->authenticated = false;
                peer->auth_deadline_ms =
                    peer->accept_ms + NET_AUTH_TIMEOUT_MS;
                peer->auth_tx.append("KNA1", 4);
                peer->auth_tx.append(
                    (const char*)peer->auth_server_nonce,
                    kAuthNonceLen);
                if (!flush_auth_tx(peer)) {
                    /* 发送硬错误不是证明验不过，不计
                     * auth_rejected（R9 口径对齐）。 */
                    close(client_fd);
                    delete peer;
                    continue;
                }
            }
            peer->rx_buffer.reserve(kRxChunk);
            t->peers.push_back(peer);
            t->stats.connects++;
            printf("[net_transport] accepted connection from %s:%u (active=%d)\n",
                   peer_host.c_str(), peer_port,
                   reap_and_count_active(t));
        }
    }
}

/* ══════════════════════════════════════════════════════════ */
/* Discovery 集成                                              */
/* ══════════════════════════════════════════════════════════ */

/* 地址类别：HELLO 驱动 connect 不得指向 loopback 全段、
 * link-local、组播、广播、保留段（R2，旧只挡 127.0.0.1）。 */
static bool addr_class_blocked(uint32_t ip_host) {
    uint32_t a = ip_host >> 24;
    uint32_t b = (ip_host >> 16) & 0xFF;
    if (a == 0 || a == 127) return true;              /* 0/8, 127/8 */
    if (a == 169 && b == 254) return true;            /* link-local */
    if (a >= 224) return true;                        /* 组播/保留 */
    if (ip_host == 0xFFFFFFFFu) return true;          /* 广播 */
    return false;
}


/* 自动建连：期望目标登记 + 有界队列 + worker 池 + 电平对账
 * （R3 入队异步，R4 绑生命周期与重试）。
 * - 非 RUNNING 入队直接丢弃并计数：create 后 start 前的
 *   joined 靠 start 扫拓扑补，stop 后 joined 不建连。
 * - 队列满只丢本次入队，期望目标保留在 auto_targets，
 *   退避到期或周期对账时重新入队，不永久丢失。
 * - connect 失败按 NET_RECONNECT_BASE_MS 起指数退避、
 *   NET_RECONNECT_MAX_MS 封顶重试；成功清除期望目标，
 *   之后 peer 断开由周期对账重新发现。
 * - 周期对账扫描 discovery 拓扑（电平触发），同时剪除
 *   已离开拓扑的期望目标，防伪造目标无界堆积。 */
static int connect_impl(NetworkTransport* t, const char* host,
                        uint16_t port, uint64_t timeout_ms,
                        bool auto_managed);

static constexpr size_t kConnectQueueMax = 128;
static constexpr size_t kAutoTargetsMax = 128;
static constexpr int    kConnectWorkers = 8;
/* connect_impl 内部结果：本地准入拒绝（claim/连接表
 * 上限、无可淘汰者）与对端/网络失败分账（R12）。
 * 自动 worker 见此不增 failures 指数退避、短间隔重
 * 试；公开 API 映射为 -1。 */
static constexpr int    kConnectLocalAdmission = -2;
static constexpr uint64_t kReconcileIntervalMs = 1000;
/* 连接存活满此窗才清 failures 退避记忆（R5）。 */
static constexpr uint64_t kAutoHealthyMs = 10000;

static std::string connect_key(const char* host, uint16_t port) {
    return std::string(host) + ":" + std::to_string(port);
}

static uint64_t reconnect_backoff_ms(uint32_t failures) {
    uint64_t delay = NET_RECONNECT_BASE_MS;
    for (uint32_t i = 1; i < failures && delay < NET_RECONNECT_MAX_MS; i++)
        delay = std::min<uint64_t>(delay * 2, NET_RECONNECT_MAX_MS);
    return delay;
}

/* 调用方持 connect_queue_mutex。departed 剪除目标时保存
 * 退避记忆（R6）；存活满健康窗的连接 failures 视为已清，
 * 不保存。短命连接经 departed 离开同样按一次 flap 记账
 * （R7，架构 G1）：首次建连即成功（failures=0）、存活
 * 未满健康窗就 GOODBYE 的目标旧实现不留任何记忆，
 * GOODBYE->HELLO 可按对账节奏约 1Hz 重连，绕过 R5
 * flap 退避。departed 与短命断开同口径 failures+1。 */
static void remember_backoff_locked(
        NetworkTransport* t, const std::string& key,
        const NetworkTransport::AutoConnectTarget& target,
        uint64_t now) {
    uint32_t failures = target.failures;
    if (target.connected) {
        uint64_t uptime = now >= target.connected_since_ms
            ? now - target.connected_since_ms : 0;
        if (uptime >= kAutoHealthyMs) {
            failures = 0;
        } else {
            failures++;
            t->stats.connects_flap_backoffs++;
            printf("[net_transport] auto-connect %s departed "
                   "after %llums (< healthy window), flap "
                   "backoff recorded\n", key.c_str(),
                   (unsigned long long)uptime);
        }
    }
    if (failures == 0) return;
    for (auto it = t->backoff_memory.begin();
         it != t->backoff_memory.end();) {
        if (now > it->second.expires_ms)
            it = t->backoff_memory.erase(it);
        else
            ++it;
    }
    if (!t->backoff_memory.count(key) &&
        t->backoff_memory.size() >= kAutoTargetsMax) {
        auto oldest = t->backoff_memory.begin();
        for (auto it = t->backoff_memory.begin();
             it != t->backoff_memory.end(); ++it) {
            if (it->second.expires_ms < oldest->second.expires_ms)
                oldest = it;
        }
        t->backoff_memory.erase(oldest);
    }
    uint64_t retry = std::max(
        target.next_attempt_ms, now + reconnect_backoff_ms(failures));
    auto& mem = t->backoff_memory[key];
    mem.failures = std::max(mem.failures, failures);
    mem.retry_not_before_ms =
        std::max(mem.retry_not_before_ms, retry);
    mem.expires_ms = mem.retry_not_before_ms + kAutoHealthyMs;
}

/* 调用方持 connect_queue_mutex。新建期望目标时恢复未过期
 * 的退避记忆：failures 计数延续，首连不早于记忆的
 * retry 时刻（已过则立即）。恢复后记忆条目删除，目标
 * 再次 departed 时重新保存。 */
static void restore_backoff_locked(
        NetworkTransport* t, const std::string& key,
        NetworkTransport::AutoConnectTarget& target, uint64_t now) {
    auto it = t->backoff_memory.find(key);
    if (it == t->backoff_memory.end()) return;
    if (now <= it->second.expires_ms) {
        target.failures = std::max(target.failures,
                                   it->second.failures);
        target.next_attempt_ms = std::max(
            target.next_attempt_ms, it->second.retry_not_before_ms);
    }
    t->backoff_memory.erase(it);
}

/* 调用方持 connect_queue_mutex。尝试把期望目标入队；
 * 已排队/在途/退避未到期不重复入队。返回是否新入队。 */
static bool queue_auto_target_locked(NetworkTransport* t,
                                     const std::string& key,
                                     bool count_drop) {
    auto it = t->auto_targets.find(key);
    if (it == t->auto_targets.end()) return false;
    auto& target = it->second;
    if (target.queued || target.inflight || target.connected ||
        target.departed)
        return false;
    if (target.next_attempt_ms > monotonic_ms()) return false;
    if (t->connect_queue.size() >= kConnectQueueMax) {
        if (count_drop) {
            t->stats.connects_queue_dropped++;
            printf("[net_transport] auto-connect queue full, "
                   "deferring %s (kept for reconcile retry)\n",
                   key.c_str());
        }
        /* 目标保留，稍后对账重试；不刷满队列丢弃计数。 */
        target.next_attempt_ms = monotonic_ms() + kReconcileIntervalMs;
        return false;
    }
    target.queued = true;
    t->connect_queue.push_back(key);
    return true;
}

static void enqueue_connect(NetworkTransport* t, const char* host,
                            uint16_t port) {
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        if (t->connect_worker_stop ||
            t->lifecycle.load() != NetworkTransport::Lifecycle::kRunning) {
            t->stats.connects_dropped_not_running++;
            return;
        }
        std::string key = connect_key(host, port);
        auto it = t->auto_targets.find(key);
        if (it == t->auto_targets.end()) {
            if (t->auto_targets.size() >= kAutoTargetsMax) {
                t->stats.connects_queue_dropped++;
                printf("[net_transport] auto-connect targets full, "
                       "dropping %s (reconcile will retry)\n",
                       key.c_str());
                return;
            }
            auto& target = t->auto_targets[key];
            target.host = host;
            target.port = port;
            target.next_attempt_ms = 0;
            restore_backoff_locked(t, key, target, monotonic_ms());
        } else {
            /* 重新 joined 复活（R6）：queued/inflight/connected
             * 去重返回前同样清 departed——在途期间离开又快速
             * 重入时，worker 完成不得再按 departed 回收刚
             * 连上的 peer（旧实现靠下轮对账重连自愈，注释
             * 宣称与机制差一格）。 */
            it->second.departed = false;
            if (it->second.queued || it->second.inflight ||
                it->second.connected) {
                t->stats.connects_deduped++;
                return;
            }
        }
        queued = queue_auto_target_locked(t, key, true);
    }
    if (queued) t->connect_queue_cv.notify_one();
}

/* 节点是否应由本端主动建连；是则填 host/port。
 * joined 回调与周期对账共用同一口径，不维护两套选举。 */
static bool discovered_target(NetworkTransport* t, const NodeInfo* node,
                              std::string* host_out, uint16_t* port_out) {
    if (!node->alive || node->ipv4_address == 0) return false;
    if (t->discovery &&
        discovery_my_name(t->discovery) &&
        strcmp(discovery_my_name(t->discovery), node->name) == 0 &&
        discovery_my_pid(t->discovery) == node->pid)
        return false;  /* 不连自己 */

    /* HELLO 驱动 connect 前校验（discovery 无认证，见其信任契约）：
     * - unicast_port=0 表示对端未启用 TCP，不再默认猜 7700 去连；
     * - loopback/link-local/组播/保留/广播地址不连，防伪造
     *   HELLO 驱动 SSRF 式连接（单播内网地址仍可被伪造指向，
     *   这是无认证发现的已知边界，靠入站白名单兜底）。 */
    if (node->unicast_port == 0) return false;
    if (addr_class_blocked(ntohl(node->ipv4_address))) return false;

    /* 双向建连选举（R2）：(name,pid,port) 较小一方发起，
     * 较大一方等对方连入，避免双连接双投递。双方同代码
     * 同口径计算，结果一致；手动双向 connect 不在此列。 */
    if (t->discovery) {
        const char* my_name = discovery_my_name(t->discovery);
        int cmp = my_name ? strcmp(my_name, node->name) : 0;
        if (cmp == 0) {
            uint32_t my_pid = discovery_my_pid(t->discovery);
            if (my_pid != node->pid)
                cmp = my_pid < node->pid ? -1 : 1;
        }
        if (cmp == 0 && t->port != node->unicast_port)
            cmp = t->port < node->unicast_port ? -1 : 1;
        if (cmp > 0) return false;  /* 对方发起，本端等连入 */
    }

    struct in_addr a;
    a.s_addr = node->ipv4_address;
    char host[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &a, host, sizeof(host))) return false;
    *host_out = host;
    *port_out = node->unicast_port;
    return true;
}

static bool has_active_outbound(NetworkTransport* t, const std::string& host,
                                uint16_t port) {
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    for (auto* peer : t->peers) {
        if (peer->active && peer->outbound &&
            peer->host == host && peer->port == port)
            return true;
    }
    return false;
}

/* 电平对账：拓扑里存活且应由本端发起、但尚无出站连接的
 * 节点，全部登记为期望目标并在到期时入队；已离开拓扑的
 * 期望目标剪除。joined 丢失、队列满丢弃、connect 失败、
 * peer 后来断开，都靠这条路径恢复，不依赖边沿事件。 */
static void reconcile_auto_connect(NetworkTransport* t) {
    if (!t->discovery ||
        t->lifecycle.load() != NetworkTransport::Lifecycle::kRunning)
        return;
    TopologyGraph* g = new TopologyGraph();
    if (discovery_copy_topology(t->discovery, g) != 0) {
        delete g;
        return;
    }
    std::unordered_map<std::string, std::pair<std::string, uint16_t>> desired;
    /* 存活拓扑 IP 集（R6 departed 入站面）：不看选举，
     * 选举落败方等连入的对端也在集内，其入站 peer
     * 关联后在 departed 时回收。自身不算。 */
    std::unordered_set<std::string> alive_ips;
    {
        const char* my_name = discovery_my_name(t->discovery);
        uint32_t my_pid = discovery_my_pid(t->discovery);
        for (uint32_t i = 0; i < g->node_count; i++) {
            const NodeInfo& node = g->nodes[i];
            if (!node.alive || node.ipv4_address == 0) continue;
            if (my_name && strcmp(my_name, node.name) == 0 &&
                my_pid == node.pid)
                continue;
            struct in_addr a;
            a.s_addr = node.ipv4_address;
            char buf[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &a, buf, sizeof(buf)))
                alive_ips.insert(buf);
        }
    }
    {
        std::lock_guard<std::mutex> lock(t->discovery_alive_mutex);
        t->discovery_alive_ips = alive_ips;
    }
    for (uint32_t i = 0; i < g->node_count; i++) {
        std::string host;
        uint16_t port = 0;
        if (discovered_target(t, &g->nodes[i], &host, &port))
            desired[connect_key(host.c_str(), port)] = {host, port};
    }
    delete g;

    /* 先在 peers 锁下查已连接（不与 queue 锁嵌套，避免
     * 锁序环），竞态由 connect claim 兜底。期望集身份
     * = host:port（R5 明说）：同址同端口被另一节点接管
     * 视为同一目标，无认证下身份不可证，与 discovery
     * 的 name+pid+IP+port 绑定口径不同。 */
    std::unordered_map<std::string, bool> has_peer;
    for (const auto& kv : desired)
        has_peer[kv.first] =
            has_active_outbound(t, kv.second.first, kv.second.second);

    bool queued_any = false;
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        if (t->connect_worker_stop ||
            t->lifecycle.load() != NetworkTransport::Lifecycle::kRunning)
            return;
        uint64_t now = monotonic_ms();
        /* 剪除离开拓扑的期望目标（在途的标记 departed，
         * 完成时回收其连接，R5）；已连接目标同样剪除，
         * 其 peer 在下方 departed 回收面关闭。 */
        for (auto it = t->auto_targets.begin();
             it != t->auto_targets.end();) {
            if (!desired.count(it->first)) {
                if (it->second.inflight) {
                    it->second.departed = true;
                    ++it;
                    continue;
                }
                if (it->second.queued) {
                    auto& q = t->connect_queue;
                    q.erase(std::remove(q.begin(), q.end(), it->first),
                            q.end());
                }
                remember_backoff_locked(t, it->first, it->second,
                                        now);
                it = t->auto_targets.erase(it);
            } else {
                it->second.departed = false;
                ++it;
            }
        }
        for (const auto& kv : desired) {
            auto it = t->auto_targets.find(kv.first);
            if (has_peer[kv.first]) {
                /* 已连接不占队列；期望目标保留退避记忆，
                 * 存活满健康窗清 failures。手动连接的 peer
                 * 不建期望目标（手动 pin 不被对账回收）。 */
                if (it != t->auto_targets.end()) {
                    if (!it->second.connected) {
                        it->second.connected = true;
                        it->second.connected_since_ms = now;
                    } else if (now - it->second.connected_since_ms >=
                               kAutoHealthyMs) {
                        it->second.failures = 0;
                    }
                }
                continue;
            }
            if (it == t->auto_targets.end()) {
                if (t->auto_targets.size() >= kAutoTargetsMax) {
                    t->stats.connects_queue_dropped++;
                    continue;
                }
                auto& target = t->auto_targets[kv.first];
                target.host = kv.second.first;
                target.port = kv.second.second;
                target.next_attempt_ms = 0;
                restore_backoff_locked(t, kv.first, target, now);
                it = t->auto_targets.find(kv.first);
            } else if (it->second.connected) {
                /* 连接已断开：短命断开按失败记账退避
                 * （抖动记忆，R5），存活满健康窗则立即
                 * 重连。旧实现成功即删目标，连上即断的
                 * 对端造成约 1Hz 无限重连。 */
                uint64_t uptime =
                    now - it->second.connected_since_ms;
                it->second.connected = false;
                if (uptime >= kAutoHealthyMs) {
                    it->second.failures = 0;
                    it->second.next_attempt_ms = 0;
                } else {
                    it->second.failures++;
                    it->second.next_attempt_ms =
                        now + reconnect_backoff_ms(it->second.failures);
                    t->stats.connects_flap_backoffs++;
                    printf("[net_transport] auto-connect %s flapped "
                           "after %llums, backoff to %llums\n",
                           kv.first.c_str(),
                           (unsigned long long)uptime,
                           (unsigned long long)reconnect_backoff_ms(
                               it->second.failures));
                }
            }
            queued_any |= queue_auto_target_locked(t, kv.first, false);
        }
    }

    /* departed 回收（R5 出站 + R6 入站）：已离开拓扑的
     * 自动建连 peer 关闭，桥接不再向 departed 节点发送。
     * 只关 auto_managed 出站 peer，手动 connect 的连接
     * 不受对账影响（手动 pin）。在途建连完成时另行回收。
     * 入站面（R6）：源 IP 与存活拓扑节点相同的入站 peer
     * 标记关联（accept 时已判一次，对账再补——连接先于
     * HELLO 到达时靠这里关联）；关联 peer 的源 IP 不再
     * 在存活集时关闭并计数，持续发帧也不能无限期保留
     * 注入/接收面。未关联入站（手动/未知来源）不回收。
     * 边界明说：入站身份只绑源 IP，同 IP 另一存活节点
     * 在场时不关闭（无认证下不可区分），手动 pin 只
     * 覆盖本端主动 connect 的出站连接。 */
    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        for (auto* peer : t->peers) {
            if (!peer->active) continue;
            if (peer->outbound) {
                if (peer->auto_managed &&
                    !desired.count(connect_key(peer->host.c_str(),
                                               peer->port))) {
                    printf("[net_transport] closing departed auto "
                           "peer %s:%u\n", peer->host.c_str(),
                           peer->port);
                    t->stats.connects_departed_closed++;
                    close_peer(t, peer);
                }
            } else if (alive_ips.count(peer->host)) {
                peer->discovery_associated = true;
            } else if (peer->discovery_associated) {
                printf("[net_transport] closing departed inbound "
                       "peer %s:%u\n", peer->host.c_str(),
                       peer->port);
                t->stats.connects_departed_closed++;
                close_peer(t, peer);
            }
        }
    }
    if (queued_any) t->connect_queue_cv.notify_all();
}

static void connect_worker_fn(NetworkTransport* t) {
    for (;;) {
        std::string key;
        std::string host;
        uint16_t port = 0;
        bool do_reconcile = false;
        {
            std::unique_lock<std::mutex> lock(t->connect_queue_mutex);
            for (;;) {
                if (t->connect_worker_stop) return;
                bool running =
                    t->lifecycle.load() ==
                    NetworkTransport::Lifecycle::kRunning;
                if (running) {
                    uint64_t now = monotonic_ms();
                    /* 到期重试目标重新入队（退避到期）。 */
                    for (auto& kv : t->auto_targets) {
                        if (!kv.second.queued && !kv.second.inflight &&
                            kv.second.next_attempt_ms <= now)
                            queue_auto_target_locked(t, kv.first, false);
                    }
                    if (!t->connect_queue.empty()) {
                        key = t->connect_queue.front();
                        t->connect_queue.pop_front();
                        auto it = t->auto_targets.find(key);
                        if (it != t->auto_targets.end()) {
                            if (it->second.departed) {
                                /* 出队前已离开拓扑：不建连，
                                 * 退避记忆跨 departed 保留。 */
                                remember_backoff_locked(
                                    t, key, it->second,
                                    monotonic_ms());
                                t->auto_targets.erase(it);
                            } else {
                                it->second.queued = false;
                                it->second.inflight = true;
                                host = it->second.host;
                                port = it->second.port;
                            }
                        }
                        break;
                    }
                    if (t->discovery && now >= t->next_reconcile_ms) {
                        /* 只让一个 worker 认领本轮对账。 */
                        t->next_reconcile_ms = now + kReconcileIntervalMs;
                        do_reconcile = true;
                        break;
                    }
                }
                /* 定时醒来处理退避到期/对账周期；start/stop/
                 * destroy/enqueue 另有 notify 立即唤醒。 */
                t->connect_queue_cv.wait_for(
                    lock, std::chrono::milliseconds(200));
            }
        }
        if (do_reconcile) {
            reconcile_auto_connect(t);
            continue;
        }
        if (host.empty()) continue;  /* 目标已被剪除 */
        /* 自动建连短超时：黑洞洪水不长期占 worker，
         * 失败靠退避重试；手动 connect 仍 2s。 */
        int rc = connect_impl(t, host.c_str(), port, 500, true);
        bool close_departed = false;
        {
            std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
            auto it = t->auto_targets.find(key);
            if (it != t->auto_targets.end()) {
                it->second.inflight = false;
                if (rc == 0 && it->second.departed) {
                    /* 在途期间离开拓扑：刚连上即回收（R5），
                     * 不留 departed peer 长期发送；退避
                     * 记忆跨 departed 保留（R6）。 */
                    close_departed = true;
                    /* 刚连上即 departed 回收 = 存活 0ms 的
                     * 短命连接，同样 flap 记账（R7）。 */
                    it->second.connected = true;
                    it->second.connected_since_ms = monotonic_ms();
                    remember_backoff_locked(t, key, it->second,
                                            monotonic_ms());
                    t->auto_targets.erase(it);
                } else if (rc == 0) {
                    /* 已连上：保留期望目标与 failures 退避
                     * 记忆（R5），存活满健康窗由对账清零；
                     * 短命断开由对账按失败记账。 */
                    it->second.connected = true;
                    it->second.connected_since_ms = monotonic_ms();
                } else if (rc == kConnectLocalAdmission &&
                           t->lifecycle.load() ==
                               NetworkTransport::Lifecycle::kRunning) {
                    /* 本地准入拒绝不是目标失败（R12）：
                     * claim/连接表容量是本机瞬时状态，
                     * 不增 failures、不进指数退避，200ms
                     * 后重试；旧口径手动 claim 占满或表满
                     * 一次即可把自动目标退避污染到 30s。 */
                    it->second.connected = false;
                    it->second.next_attempt_ms =
                        monotonic_ms() + 200;
                } else if (t->lifecycle.load() ==
                           NetworkTransport::Lifecycle::kRunning) {
                    it->second.connected = false;
                    it->second.failures++;
                    it->second.next_attempt_ms =
                        monotonic_ms() +
                        reconnect_backoff_ms(it->second.failures);
                }
            }
        }
        if (close_departed) {
            std::lock_guard<std::mutex> lock(t->peers_mutex);
            for (auto* peer : t->peers) {
                if (peer->active && peer->outbound &&
                    peer->auto_managed && peer->host == host &&
                    peer->port == port) {
                    t->stats.connects_departed_closed++;
                    close_peer(t, peer);
                }
            }
        }
    }
}

static void maybe_connect_discovered(NetworkTransport* t,
                                     const NodeInfo* node) {
    std::string host;
    uint16_t port = 0;
    if (!discovered_target(t, node, &host, &port)) return;
    printf("[net_transport] discovered %s \u2192 auto-connect %s:%u\n",
           node->name, host.c_str(), port);
    enqueue_connect(t, host.c_str(), port);
}

/* 把同源 IP 的现存入站 peer 标记 discovery 关联（R7，
 * 可靠性 G1）：关联采样点从 accept/对账两点扩到
 * joined/left 回调——入站先于 HELLO 连入、节点在一个
 * 对账周期内 joined 又 departed 的，旧实现永远打不上
 * 关联，departed 后持续发帧可无限期保留。joined 时
 * 标记、left 时再补标记（accept 与 joined 竞态漏标的
 * 由 left 兜底），对账按存活集判定关闭。 */
static void associate_inbound_from_ip(NetworkTransport* t,
                                      const char* ip) {
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    for (auto* peer : t->peers) {
        if (peer->active && !peer->outbound && peer->host == ip)
            peer->discovery_associated = true;
    }
}

static void discovery_cb(const TopologyGraph* graph, const NodeInfo* node,
                         bool joined, void* user_data) {
    (void)graph;
    auto* t = (NetworkTransport*)user_data;
    if (!node || node->ipv4_address == 0) return;
    /* 自身不算存活对端（与对账 alive_ips 口径一致）：
     * 不入缓存、不关联本机 IP 的入站。 */
    if (t->discovery && discovery_my_name(t->discovery) &&
        strcmp(discovery_my_name(t->discovery), node->name) == 0 &&
        discovery_my_pid(t->discovery) == node->pid)
        return;
    struct in_addr a;
    a.s_addr = node->ipv4_address;
    char buf[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &a, buf, sizeof(buf))) return;
    if (!joined) {
        /* left 补关联（R7）：同 IP 现存入站打上关联，
         * 下轮对账在存活集无此 IP 时关闭；同 IP 另一
         * 存活节点在场时对账不关（边界不变）。缓存
         * 不在此删除，由对账重建纠正。 */
        associate_inbound_from_ip(t, buf);
        return;
    }
    /* joined 即时加入存活 IP 缓存（R6）+ 关联先于 HELLO
     * 连入的入站 peer（R7），不等下轮对账。 */
    {
        std::lock_guard<std::mutex> lock(t->discovery_alive_mutex);
        t->discovery_alive_ips.insert(buf);
    }
    associate_inbound_from_ip(t, buf);
    maybe_connect_discovered(t, node);
}

/* ══════════════════════════════════════════════════════════ */
/* 公开 API                                                    */
/* ══════════════════════════════════════════════════════════ */


static int connect_impl(NetworkTransport* t, const char* host,
                        uint16_t port, uint64_t timeout_ms,
                        bool auto_managed) {
    if (!t || !host || port == 0) return -1;
    /* R5 destroy 寿命：登记在途调用方，stop/destroy 等
     * 全部退出才释放对象（等待者唤醒后读 stats 的窗口
     * 一并覆盖）。 */
    struct ApiGuard {
        NetworkTransport* t;
        explicit ApiGuard(NetworkTransport* t_) : t(t_) {
            std::lock_guard<std::mutex> lock(t->connect_api_mutex);
            t->connect_api_inflight++;
        }
        ~ApiGuard() {
            /* notify 必须在持锁区内（R6 H1）：旧实现解锁后
             * notify，递减与 notify 之间 destroy 可被虚假
             * 唤醒、查到 inflight==0 后 delete 本对象，本
             * 线程随后对已释放的 cv notify——正是 R5 宣称
             * 封死的 UAF 形态只收窄到通知一格。持锁 notify
             * 时等待者重获锁前本线程不再触碰 t。 */
            std::lock_guard<std::mutex> lock(t->connect_api_mutex);
            t->connect_api_inflight--;
            t->connect_api_cv.notify_all();
        }
    } api_guard(t);

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    /* inet_pton 严格校验：旧 inet_addr 把非法地址变 255.255.255.255。
     * host 只接受 IPv4 字面量，不解析 hostname（头文件同口径）。 */
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        t->stats.connects_failed++;
        return -1;
    }
    addr.sin_port = htons(port);

    /* 生命周期门（R4）：未 start / 已 stop 不建连。 */
    if (t->lifecycle.load() != NetworkTransport::Lifecycle::kRunning) {
        t->stats.connects_failed++;
        return -1;
    }
    uint64_t gen = t->lifecycle_gen.load();

    std::string claim_key = connect_key(host, port);
    std::shared_ptr<NetworkTransport::ConnectClaim> claim;
    {
        std::unique_lock<std::mutex> lock(t->peers_mutex);
        /* 已有活跃出站连接且近期有收发活动：报成功。
         * 入站 peer（对方连入的临时端口）不算已连接目标。
         * dedup 绑活跃（R5）：静默死亡 peer（分区/对端
         * 猝死无 RST）只查 active 会假报成功直到 keepalive
         * 判死（约 60s）；无活动超过活跃窗（空闲超时的
         * 1/6，默认 10s）则关闭旧连接真实重连，成败据实
         * 返回。代价明说：手动 connect 是再验证请求，
         * 健康但长期空闲的连接会被回收重建；自动对账
         * 不走此路（has_active_outbound 不 churn 空闲
         * 连接，静默死亡由 keepalive 判死后对账重连）。 */
        uint64_t now_ms = monotonic_ms();
        uint64_t fresh_window = t->peer_idle_timeout_ms / 6;
        if (fresh_window == 0) fresh_window = 1;
        for (auto* peer : t->peers) {
            if (peer->active && peer->outbound &&
                peer->host == host && peer->port == port) {
                uint64_t activity = std::max(
                    peer->connected_since_ms,
                    std::max(peer->last_recv_ms, peer->last_send_ms));
                if (now_ms - activity <= fresh_window) {
                    /* 手动 connect 成功 pin 住连接：之后
                     * departed 对账不回收（手动意图优先）。 */
                    if (!auto_managed) peer->auto_managed = false;
                    t->stats.connects_deduped++;
                    return 0;
                }
                if (auto_managed && !peer->auto_managed) {
                    /* 自动建连不得关闭手动 pin 的静默连接
                     * 再重建成 auto（R6）：手动意图优先，
                     * 期望集已有连接即视为满足。手动 caller
                     * 的再验证重连不受此限。 */
                    t->stats.connects_deduped++;
                    return 0;
                }
                printf("[net_transport] outbound peer %s:%u silent "
                       "%llums > dedup window %llums, reconnecting\n",
                       host, port,
                       (unsigned long long)(now_ms - activity),
                       (unsigned long long)fresh_window);
                close_peer(t, peer);
                break;
            }
        }
        auto it = t->connect_claims.find(claim_key);
        if (it != t->connect_claims.end()) {
            /* claim 共享结果（R4）：等待首个建连完成并
             * 同报成败。旧实现见 claim 即返回 0，首个
             * 随后失败时第二调用方假报成功且永不重试。 */
            claim = it->second;
            /* 手动等待者登记 pin 意图（R6）：owner 发布
             * peer 时同临界区落 pin，不等唤醒后补——
             * departed 对账插不进发布与 pin 之间。 */
            if (!auto_managed) claim->manual_pin = true;
            t->stats.connects_deduped++;
            t->connect_claim_cv.wait(lock, [&claim] { return claim->done; });
            if (claim->result != 0 &&
                !(auto_managed &&
                  claim->result == kConnectLocalAdmission)) {
                /* 自动等待者遇本地准入拒绝不计目标失败
                 * （R12）；手动等待者仍计 connects_failed。 */
                t->stats.connects_failed++;
            } else if (claim->result == 0 && !auto_managed) {
                /* 双保险：owner 已落 pin，这里对仍活跃的
                 * peer 再确认一次（同锁，无竞态）。 */
                for (auto* peer : t->peers) {
                    if (peer->active && peer->outbound &&
                        peer->host == host && peer->port == port)
                        peer->auto_managed = false;
                }
            }
            return claim->result;
        }
        /* R11 在途建连上限 + R12 分账预留：不同目标
         * claim 总数至多 NET_MAX_CONNECTIONS，每 owner
         * 持一 fd，fd 放大有界。手动 owner 至多占
         * NET_MAX_CONNECTIONS-kConnectWorkers 个，给
         * 自动 worker 池留额度——旧口径 32 个手动 claim
         * 可占满、自动建连被拒且 failures 退避被污染。
         * 同目标等待者不新增 claim 不受限。本地准入拒
         * 绝计 connections_rejected；自动不计
         * connects_failed、不进指数退避（worker 分账）。 */
        {
            size_t manual_claims = 0;
            for (const auto& kv : t->connect_claims)
                if (!kv.second->owner_auto) manual_claims++;
            bool claim_full =
                t->connect_claims.size() >=
                    (size_t)NET_MAX_CONNECTIONS ||
                (!auto_managed &&
                 manual_claims >= (size_t)(NET_MAX_CONNECTIONS -
                                           kConnectWorkers));
            if (claim_full) {
                t->stats.connections_rejected++;
                if (!auto_managed) t->stats.connects_failed++;
                return kConnectLocalAdmission;
            }
        }
        /* R9：总表满但含未认证入站时不预先拒绝出站建
         * 连——未认证洪水不该饿死本端主动连接，发布时
         * （握手已证明对端）再淘汰最新未认证让位（见
         * 下方发布复查）。已认证连接真占满才拒绝。 */
        {
            int active = reap_and_count_active(t);
            if (active >= NET_MAX_CONNECTIONS) {
                int unauth = count_unauth_locked(t);
                if (active - unauth >= NET_MAX_CONNECTIONS) {
                    /* 本地表真占满：本地准入拒绝分账，
                     * 自动不污染 failures 退避（R12）。 */
                    t->stats.connections_rejected++;
                    if (!auto_managed) t->stats.connects_failed++;
                    return kConnectLocalAdmission;
                }
            }
        }
        claim = std::make_shared<NetworkTransport::ConnectClaim>();
        claim->owner_auto = auto_managed;
        t->connect_claims[claim_key] = claim;
    }
    /* 所有失败路径统一收尾 claim：等待者同报失败。 */
    auto finish_claim = [&](int result) {
        /* notify 持锁（R6，与 ApiGuard 同口径）：等待者
         * 重获 peers_mutex 前 owner 不再触碰 claim/t，
         * destroy 等 ApiGuard 退出后 delete 无窗口。 */
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        auto it = t->connect_claims.find(claim_key);
        if (it != t->connect_claims.end() && it->second == claim)
            t->connect_claims.erase(it);
        claim->result = result;
        claim->done = true;
        t->connect_claim_cv.notify_all();
        return result;
    };
    auto fail = [&]() {
        t->stats.connects_failed++;
        return finish_claim(-1);
    };

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return fail();

    /* 非阻塞 connect + 2s 超时：伪造 HELLO 指向黑洞地址
     * 不得把建连线程挂到 OS 超时。fcntl 失败即失败，
     * 不退化为阻塞 connect（R4）。poll 分片检查
     * lifecycle：stop/destroy 在途即中止，不复活连接。 */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return fail();
    }
    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return fail();
    }
    if (rc < 0) {
        uint64_t deadline = monotonic_ms() + timeout_ms;
        bool connected = false;
        while (monotonic_ms() < deadline) {
            if (t->lifecycle.load() !=
                    NetworkTransport::Lifecycle::kRunning ||
                t->lifecycle_gen.load() != gen)
                break;
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int slice = (int)std::min<uint64_t>(
                50, deadline - monotonic_ms());
            int pr = poll(&pfd, 1, slice);
            if (pr < 0 && errno == EINTR) continue;
            if (pr < 0) break;
            if (pr == 0) continue;
            int err = 0;
            socklen_t err_len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) == 0 &&
                err == 0)
                connected = true;
            break;
        }
        if (!connected) {
            close(fd);
            return fail();
        }
    }

    if (!configure_tcp_socket(fd)) {
        close(fd);
        return fail();
    }

    /* R7 出站握手（配了 PSK 才做）：同步完成双向挑战-
     * 应答后才入表报成功——对端未配 PSK（无挑战）、
     * PSK 不符（证明验不过）、超时/lifecycle 中止一律
     * 据实失败，不降级明文、不假报已连接。定长读写
     * 只读所需字节，不吞握手后紧跟的帧字节。
     * R8 预算独立：握手 deadline 自握手开始起给足
     * NET_AUTH_TIMEOUT_MS，不与 TCP connect 超时共用
     * ——自动建连 TCP 只给 500ms 时旧口径三段握手同挤
     * 500ms，跨机 RTT 稍高即失败并误记 auth_rejected
     * 进 flap 退避，手动能连自动永远连不上。握手超时
     * 计 auth_timeouts 与证明验不过分账。 */
    {
        std::string psk = auth_psk_snapshot(t);
        if (!psk.empty()) {
            uint64_t deadline =
                monotonic_ms() + NET_AUTH_TIMEOUT_MS;
            bool auth_timed_out = false;
            auto io_exact = [&](uint8_t* buf, size_t len,
                                bool is_send) -> bool {
                size_t done = 0;
                while (done < len) {
                    if (t->lifecycle.load() !=
                            NetworkTransport::Lifecycle::kRunning ||
                        t->lifecycle_gen.load() != gen)
                        return false;
                    uint64_t now = monotonic_ms();
                    if (now >= deadline) {
                        auth_timed_out = true;
                        return false;
                    }
                    struct pollfd pfd = {
                        fd, (short)(is_send ? POLLOUT : POLLIN), 0};
                    int slice = (int)std::min<uint64_t>(
                        50, deadline - now);
                    int pr = poll(&pfd, 1, slice);
                    if (pr < 0 && errno == EINTR) continue;
                    if (pr <= 0) continue;
                    ssize_t n = is_send
                        ? send(fd, buf + done, len - done,
                               MSG_NOSIGNAL)
                        : recv(fd, buf + done, len - done, 0);
                    if (n > 0) { done += (size_t)n; continue; }
                    if (n < 0 && (errno == EINTR ||
                                  errno == EAGAIN ||
                                  errno == EWOULDBLOCK))
                        continue;
                    return false;
                }
                return true;
            };
            uint8_t challenge[kAuthChallengeLen];
            uint8_t client_nonce[kAuthNonceLen];
            bool ok = io_exact(challenge, sizeof(challenge), false) &&
                std::memcmp(challenge, "KNA1", 4) == 0 &&
                auth_random(client_nonce, kAuthNonceLen);
            uint8_t response[kAuthResponseLen];
            if (ok) {
                std::memcpy(response, "KNA2", 4);
                std::memcpy(response + 4, client_nonce,
                            kAuthNonceLen);
                auth_proof(psk, "kun-net-auth-v1/client",
                           challenge + 4, client_nonce,
                           response + 4 + kAuthNonceLen);
                ok = io_exact(response, sizeof(response), true);
            }
            uint8_t proof_msg[kAuthProofLen];
            if (ok) {
                ok = io_exact(proof_msg, sizeof(proof_msg), false) &&
                    std::memcmp(proof_msg, "KNA3", 4) == 0;
            }
            if (ok) {
                uint8_t expect[32];
                auth_proof(psk, "kun-net-auth-v1/server",
                           client_nonce, challenge + 4, expect);
                ok = kun_net_auth::ct_equal(proof_msg + 4, expect,
                                            32);
            }
            if (!ok) {
                /* R9 分账口径：lifecycle 中止（stop/destroy
                 * 期间握手被打断）不计 auth_rejected/
                 * auth_timeouts——那不是对端认证失败，stop
                 * 一次不该给监控面添假「认证被拒」。超时计
                 * auth_timeouts；其余非超时失败（证明验不
                 * 过/对端未配/EOF/坏 magic/随机源失败）计
                 * auth_rejected，头文件同口径。 */
                bool lifecycle_abort =
                    t->lifecycle.load() !=
                        NetworkTransport::Lifecycle::kRunning ||
                    t->lifecycle_gen.load() != gen;
                printf("[net_transport] auth handshake %s "
                       "%s:%u\n",
                       lifecycle_abort ? "aborted"
                       : auth_timed_out ? "timeout" : "failed",
                       host, port);
                if (!lifecycle_abort) {
                    if (auth_timed_out) t->stats.auth_timeouts++;
                    else t->stats.auth_rejected++;
                }
                close(fd);
                return fail();
            }
        }
    }

    auto* peer = new PeerConn();
    peer->host   = host;
    peer->port   = port;
    peer->fd     = fd;
    peer->active = true;
    /* 出站标记：recv 线程只回收**入站** peer 的空闲；
     * 半帧停滞双向回收（R4）。last_recv 初始化使口径
     * 从建连时刻起算。 */
    peer->outbound = true;
    peer->auto_managed = auto_managed;
    peer->connected_since_ms = monotonic_ms();
    peer->last_recv_ms = peer->connected_since_ms;
    peer->rx_buffer.reserve(kRxChunk);

    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        /* 发布前复查生命周期：stop 已发生则不入表，
         * 等待者同报失败，stop 后无连接复活。 */
        if (t->lifecycle.load() !=
                NetworkTransport::Lifecycle::kRunning ||
            t->lifecycle_gen.load() != gen) {
            close(fd);
            delete peer;
            t->stats.connects_failed++;
            auto it = t->connect_claims.find(claim_key);
            if (it != t->connect_claims.end() && it->second == claim)
                t->connect_claims.erase(it);
            claim->result = -1;
            claim->done = true;
            t->connect_claim_cv.notify_all();  /* 持锁 notify（R6） */
            return -1;
        }
        /* R9 发布让位 + R11 宽限：总表满且存在未认证
         * 入站时先淘汰宽限外最新未认证（本连接已完成
         * 握手证明对端，未认证洪水不该把它挤掉）；无
         * 可淘汰者（全在宽限内）或已认证真占满则拒绝：
         * 本地准入拒绝分账（R12），自动短间隔重试且
         * 不增 failures，手动须重试。淘汰计
         * connections_rejected。 */
        if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS)
            evict_newest_unauth_locked(t);
        if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS) {
            t->stats.connections_rejected++;
            close(fd);
            delete peer;
            if (!auto_managed) t->stats.connects_failed++;
            auto it = t->connect_claims.find(claim_key);
            if (it != t->connect_claims.end() && it->second == claim)
                t->connect_claims.erase(it);
            claim->result = kConnectLocalAdmission;
            claim->done = true;
            t->connect_claim_cv.notify_all();  /* 持锁 notify（R6） */
            return kConnectLocalAdmission;
        }
        /* peer 入表与 claim 完成同一临界区：等待者拿到
         * 0 时连接确实已在表内。手动等待者的 pin 意图
         * 在此同临界区落到 peer 上（R6），departed
         * 对账插不进发布与 pin 之间。 */
        if (claim->manual_pin) peer->auto_managed = false;
        t->peers.push_back(peer);
        t->stats.connects++;
        auto it = t->connect_claims.find(claim_key);
        if (it != t->connect_claims.end() && it->second == claim)
            t->connect_claims.erase(it);
        claim->result = 0;
        claim->done = true;
        t->connect_claim_cv.notify_all();  /* 持锁 notify（R6） */
    }
    return 0;
}


/* 停止核心（调用方持 lifecycle_mutex）：先切状态使新
 * connect/入队/出站全部被门拒绝，再清队列、停监听与
 * 收发线程、等在途 connect 中止收尾（其 poll 分片检查
 * lifecycle，等待者同报失败）、最后关闭全部 peer。
 * 返回后保证不再建连/发送。 */
static void stop_transport_locked(
        NetworkTransport* t,
        NetworkTransport::Lifecycle final_state) {
    t->lifecycle.store(final_state);
    t->lifecycle_gen.fetch_add(1);
    t->running = false;
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        t->connect_queue.clear();
        t->auto_targets.clear();
        t->backoff_memory.clear();  /* stop 重置退避记忆（R5 口径） */
    }
    {
        std::lock_guard<std::mutex> lock(t->discovery_alive_mutex);
        t->discovery_alive_ips.clear();
    }
    t->connect_queue_cv.notify_all();
    if (t->listen_fd >= 0) { close(t->listen_fd); t->listen_fd = -1; }
    if (t->accept_thread.joinable()) t->accept_thread.join();
    if (t->recv_thread.joinable())   t->recv_thread.join();
    {
        std::unique_lock<std::mutex> lock(t->peers_mutex);
        t->connect_claim_cv.wait(lock, [t] {
            return t->connect_claims.empty();
        });
        for (auto* peer : t->peers) close_peer(t, peer);
    }
    /* R5：等已进入 connect_impl 的调用方全部退出——
     * claim 清空只保证 owner 收尾，等待者被唤醒后还要
     * 读 stats 返回，destroy 在此之前 delete 是 UAF。
     * 在途 connect 已被 lifecycle 中止（poll 分片），
     * 等待有界。 */
    {
        std::unique_lock<std::mutex> lock(t->connect_api_mutex);
        t->connect_api_cv.wait(lock, [t] {
            return t->connect_api_inflight == 0;
        });
    }
}

extern "C" {

NetworkTransport* net_transport_create(const char* bind_addr, uint16_t port,
                                       MessageBus* bus, DiscoveryManager* dm) {
    if (!bus) return nullptr;
    /* 默认 bind 收紧为 loopback：跨机暴露必须显式传地址。
     * 非法地址在 create 期拒绝，不等 bind 时变成 INADDR_NONE。 */
    const char* addr = bind_addr ? bind_addr : "127.0.0.1";
    struct in_addr parsed;
    if (inet_pton(AF_INET, addr, &parsed) != 1) return nullptr;
    /* R7/R8 PSK 环境配置：env 在场（含空串——compose/
     * systemd 变量未注入的典型形态）即按已配置校验，
     * 空/纯空白/超界直接 create 失败，绝不静默退回未
     * 认证口径（fail-closed）。旧口径空串当未设置，
     * 明文帧可直接投递且无任何日志。 */
    const char* psk_env = getenv("FLOW_NET_AUTH_PSK");
    if (psk_env && !auth_psk_valid(psk_env)) {
        printf("[net_transport] FLOW_NET_AUTH_PSK present but "
               "invalid (length %zu, need [%d,%d] non-blank), "
               "refusing to start unauthenticated\n",
               strlen(psk_env),
               NET_AUTH_PSK_MIN_LEN, NET_AUTH_PSK_MAX_LEN);
        return nullptr;
    }
    auto* t = new NetworkTransport{}; /* value-init: POD/atomic 置零，非平凡成员默认构造 */
    t->bind_addr  = addr;
    t->port       = port ? port : NET_DEFAULT_PORT;
    t->bus        = bus;
    t->discovery  = dm;
    t->listen_fd  = -1;
    if (psk_env) {
        t->auth_psk = psk_env;
        printf("[net_transport] PSK authentication enabled "
               "(FLOW_NET_AUTH_PSK)\n");
    }

    /* 空闲超时可调（测试/低频部署）：FLOW_NET_PEER_IDLE_TIMEOUT_MS */
    const char* idle_env = getenv("FLOW_NET_PEER_IDLE_TIMEOUT_MS");
    if (idle_env && idle_env[0]) {
        long v = strtol(idle_env, nullptr, 10);
        if (v > 0) t->peer_idle_timeout_ms = (uint64_t)v;
    }

    /* 环境开关显式授权入站 topic（敏感 topic 的部署期开启
     * 路径）：逐条日志明示未认证注入面已打开（R2）。 */
    const char* allow_env = getenv("FLOW_NET_ALLOW_INBOUND_TOPICS");
    if (allow_env && allow_env[0]) {
        std::string list = allow_env;
        size_t pos = 0;
        while (pos <= list.size()) {
            size_t comma = list.find(',', pos);
            std::string topic = list.substr(
                pos, comma == std::string::npos ? std::string::npos
                                                : comma - pos);
            size_t b = topic.find_first_not_of(" \t");
            size_t e = topic.find_last_not_of(" \t");
            if (b != std::string::npos) {
                topic = topic.substr(b, e - b + 1);
                printf("[net_transport] WARNING: FLOW_NET_ALLOW_INBOUND_TOPICS "
                       "explicitly allows remote inbound "
                       "topic '%s'\n", topic.c_str());
                /* 环境变量引用单独记账（R3）：disallow 只抵扣
                 * 显式引用，撤销不了部署期 env 授权。 */
                std::lock_guard<std::mutex> lock(t->bridge_mutex);
                t->inbound_topics[topic].env_refs++;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
    }

    /* 自动建连 worker 池先于回调登记启动：回调入队必有人
     * 消费；非 RUNNING 态 worker 只等待不建连（R4）。 */
    for (int i = 0; i < kConnectWorkers; i++)
        t->connect_threads.emplace_back(connect_worker_fn, t);

    if (dm) {
        discovery_set_unicast_port(dm, t->port);
        discovery_set_change_callback(dm, discovery_cb, t);
    }
    return t;
}

void net_transport_destroy(NetworkTransport* t) {
    if (!t) return;
    /* 先注销 discovery 回调（R2）：set_callback 与回调串行，
     * 返回后保证无回调在跑/将跑，防回调 UAF 本对象。
     * 契约：transport 须先于 discovery 销毁。 */
    if (t->discovery)
        discovery_set_change_callback(t->discovery, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> lifecycle_lock(t->lifecycle_mutex);
        /* 切 DESTROYING 并收尾连接面：在途 connect 中止、
         * 全部 peer 关闭，之后 worker 池退出。 */
        stop_transport_locked(
            t, NetworkTransport::Lifecycle::kDestroying);
        {
            std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
            t->connect_worker_stop = true;
            t->connect_queue.clear();
            t->auto_targets.clear();
            t->backoff_memory.clear();
        }
        t->connect_queue_cv.notify_all();
        for (auto& th : t->connect_threads)
            if (th.joinable()) th.join();
    }
    for (auto* sub : t->subs) {
        message_bus_unsubscribe_ex(t->bus, sub->topic.c_str(),
                                   bridge_outbound_cb, sub);
        delete sub;
    }
    for (auto* p : t->peers) {
        if (p->fd >= 0) close(p->fd);
        delete p;
    }
    delete t;
}

int net_transport_start(NetworkTransport* t) {
    if (!t) return -1;
    std::lock_guard<std::mutex> lifecycle_lock(t->lifecycle_mutex);
    if (t->lifecycle.load() == NetworkTransport::Lifecycle::kRunning ||
        t->lifecycle.load() == NetworkTransport::Lifecycle::kDestroying)
        return -1;

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return -1;

    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int flags = fcntl(listen_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(listen_fd);
        return -1;
    }

    struct sockaddr_in addr = {};
    addr.sin_family      = AF_INET;
    if (inet_pton(AF_INET, t->bind_addr.c_str(), &addr.sin_addr) != 1) {
        close(listen_fd);
        return -1;
    }
    addr.sin_port        = htons(t->port);

    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(listen_fd);
        return -1;
    }
    if (listen(listen_fd, 32) < 0) {
        close(listen_fd);
        return -1;
    }

    t->listen_fd = listen_fd;
    t->lifecycle.store(NetworkTransport::Lifecycle::kRunning);
    t->lifecycle_gen.fetch_add(1);
    t->running = true;
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        t->next_reconcile_ms = 0;
    }
    t->connect_queue_cv.notify_all();
    t->accept_thread = std::thread(accept_thread_fn, t);
    t->recv_thread   = std::thread(recv_thread_fn, t);

    printf("[net_transport] listening on %s:%u\n", t->bind_addr.c_str(), t->port);

    /* 启动时电平对账扫已有拓扑：本端是选举发起方而对端
     * 早已在线（joined 已错过或 start 前被丢弃）时补连；
     * 之后 worker 周期对账持续兜底（R4）。 */
    reconcile_auto_connect(t);
    return 0;
}

void net_transport_stop(NetworkTransport* t) {
    if (!t) return;
    std::lock_guard<std::mutex> lifecycle_lock(t->lifecycle_mutex);
    auto state = t->lifecycle.load();
    if (state == NetworkTransport::Lifecycle::kStopped ||
        state == NetworkTransport::Lifecycle::kDestroying)
        return;
    /* CREATED 态 stop 同样切 STOPPED：之后 joined/手动
     * connect/出站全被门拒绝，直到再次 start。 */
    stop_transport_locked(t, NetworkTransport::Lifecycle::kStopped);
    printf("[net_transport] stopped\n");
}

int net_transport_bridge_topic(NetworkTransport* t, const char* topic) {
    if (!t || !topic) return -1;
    {
        std::lock_guard<std::mutex> lock(t->bridge_mutex);
        for (const auto& bridged : t->bridged_topics) {
            if (bridged == topic) return 0;
        }
    }
    auto* sub = new BridgeSub();
    sub->t = t; sub->topic = topic;
    if (message_bus_subscribe(t->bus, topic, bridge_outbound_cb, sub) != 0) {
        delete sub;
        return -1;
    }
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    t->subs.push_back(sub);
    t->bridged_topics.emplace_back(topic);
    return 0;
}

int net_transport_unbridge_topic(NetworkTransport* t, const char* topic) {
    if (!t || !topic) return -1;
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    for (auto it = t->subs.begin(); it != t->subs.end(); ++it) {
        BridgeSub* sub = *it;
        if (sub->topic == topic) {
            message_bus_unsubscribe_ex(t->bus, topic, bridge_outbound_cb, sub);
            t->subs.erase(it);
            for (auto topic_it = t->bridged_topics.begin();
                 topic_it != t->bridged_topics.end(); ++topic_it) {
                if (*topic_it == topic) {
                    t->bridged_topics.erase(topic_it);
                    break;
                }
            }
            delete sub;
            return 0;
        }
    }
    return -1;
}

/* 入站 allow 所有者（R3 分账）：显式 API 与订阅意图各记各的，
 * disallow 只抵扣同所有者引用，无引用时拒绝不误扣。 */
enum class InboundAllowOwner { kExplicit, kSubscription };

static int allow_inbound_owner(NetworkTransport* t, const char* topic,
                               InboundAllowOwner owner) {
    if (!t || !topic || !topic[0]) return -1;
    if (net_topic_is_sensitive(topic)) {
        /* 所有者边界自守（R4）：订阅意图不得开启敏感
         * topic，net 层直接拒绝，不靠调用方把关；敏感
         * 开启只有显式 API / 环境变量两条路。 */
        if (owner == InboundAllowOwner::kSubscription) {
            printf("[net_transport] WARNING: subscription allow "
                   "rejected for sensitive topic '%s' (explicit "
                   "allow required)\n", topic);
            return -1;
        }
        printf("[net_transport] WARNING: explicitly allowing "
               "remote inbound sensitive topic '%s'\n",
               topic);
    }
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    auto& refs = t->inbound_topics[topic];
    if (owner == InboundAllowOwner::kExplicit) refs.explicit_refs++;
    else refs.subscription_refs++;
    return 0;
}

static int disallow_inbound_owner(NetworkTransport* t, const char* topic,
                                  InboundAllowOwner owner) {
    if (!t || !topic) return -1;
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    auto it = t->inbound_topics.find(topic);
    if (it == t->inbound_topics.end()) return -1;
    int& mine = (owner == InboundAllowOwner::kExplicit)
                    ? it->second.explicit_refs
                    : it->second.subscription_refs;
    if (mine <= 0) return -1;  /* 不误扣其他所有者的引用 */
    mine--;
    if (it->second.total() <= 0) t->inbound_topics.erase(it);
    return 0;
}

int net_transport_allow_inbound_topic(NetworkTransport* t, const char* topic) {
    return allow_inbound_owner(t, topic, InboundAllowOwner::kExplicit);
}

int net_transport_disallow_inbound_topic(NetworkTransport* t, const char* topic) {
    return disallow_inbound_owner(t, topic, InboundAllowOwner::kExplicit);
}

int net_transport_allow_inbound_subscription(NetworkTransport* t, const char* topic) {
    return allow_inbound_owner(t, topic, InboundAllowOwner::kSubscription);
}

int net_transport_disallow_inbound_subscription(NetworkTransport* t, const char* topic) {
    return disallow_inbound_owner(t, topic, InboundAllowOwner::kSubscription);
}

int net_transport_set_auth_psk(NetworkTransport* t, const char* psk) {
    if (!t || !auth_psk_valid(psk))
        return -1;  /* 不清除已有配置，防误降级 */
    std::lock_guard<std::mutex> lifecycle_lock(t->lifecycle_mutex);
    auto state = t->lifecycle.load();
    if (state == NetworkTransport::Lifecycle::kRunning ||
        state == NetworkTransport::Lifecycle::kDestroying)
        return -1;  /* 运行期不换钥/降级 */
    std::lock_guard<std::mutex> lock(t->auth_mutex);
    t->auth_psk = psk;
    printf("[net_transport] PSK authentication enabled\n");
    return 0;
}

int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port) {
    int rc = connect_impl(t, host, port,
                          NET_CONNECT_TIMEOUT_MS, false);
    return rc == 0 ? 0 : -1;  /* 内部本地准入码不外泄 */
}

int net_transport_disconnect(NetworkTransport* t, const char* host, uint16_t port) {
    if (!t || !host) return -1;
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    for (auto* p : t->peers) {
        if (p->active && p->host == host && p->port == port) {
            close_peer(t, p);  /* disconnects 只在 active 跌落时记一次 */
            return 0;
        }
    }
    return -1;
}

int net_transport_connection_count(NetworkTransport* t) {
    if (!t) return 0;
    int n = 0;
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    /* R8：只数已认证（数据面可用）连接，未完成 PSK
     * 握手的入站 peer 不冒充已连接。未配 PSK 时
     * authenticated 恒 true，口径同旧。 */
    for (auto* p : t->peers)
        if (p->active && p->authenticated) n++;
    return n;
}

void net_transport_get_stats(NetworkTransport* t, NetTransportStats* stats) {
    if (!stats) return;
    if (!t) {
        std::memset(stats, 0, sizeof(*stats));
        return;
    }
    stats->bytes_sent = t->stats.bytes_sent.load();
    stats->bytes_received = t->stats.bytes_received.load();
    stats->msgs_sent = t->stats.msgs_sent.load();
    stats->msgs_received = t->stats.msgs_received.load();
    stats->connects = t->stats.connects.load();
    stats->disconnects = t->stats.disconnects.load();
    stats->send_errors = t->stats.send_errors.load();
    stats->msgs_rejected_topic = t->stats.msgs_rejected_topic.load();
    stats->msgs_rejected_frame = t->stats.msgs_rejected_frame.load();
    stats->connections_rejected = t->stats.connections_rejected.load();
    stats->peers_timed_out = t->stats.peers_timed_out.load();
    stats->connects_deduped = t->stats.connects_deduped.load();
    stats->connects_queue_dropped = t->stats.connects_queue_dropped.load();
    stats->connects_failed = t->stats.connects_failed.load();
    stats->connects_dropped_not_running =
        t->stats.connects_dropped_not_running.load();
    stats->connects_departed_closed =
        t->stats.connects_departed_closed.load();
    stats->connects_flap_backoffs =
        t->stats.connects_flap_backoffs.load();
    stats->auth_rejected = t->stats.auth_rejected.load();
    stats->auth_timeouts = t->stats.auth_timeouts.load();
}

} /* extern "C" */

#endif /* _WIN32 */
