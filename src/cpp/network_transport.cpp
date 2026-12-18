/**
 * network_transport.cpp — 分布式 TCP 传输层 (基于 flowcoro::net)
 */

#include "network_transport.h"
#include "serializer.h"

#if defined(_WIN32)

#include <cstring>

struct NetworkTransport {
    NetTransportStats stats;
};

extern "C" {

NetworkTransport* net_transport_create(const char* bind_addr, uint16_t port,
                                       MessageBus* bus, DiscoveryManager* dm) {
    (void)bind_addr; (void)port; (void)bus; (void)dm;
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
#include <vector>
#include <unordered_map>
#include <deque>
#include <utility>
#include <condition_variable>
#include <mutex>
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

static void configure_tcp_socket(int fd) {
    int flag = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
    int bufsz = kSockBufBytes;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
    fcntl(fd, F_SETFL, O_NONBLOCK);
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
    uint64_t               last_recv_ms = 0;      /* monotonic，最近收到字节 */
    uint64_t               partial_since_ms = 0;  /* 半帧起始，0=无半帧 */
};

static uint64_t monotonic_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

struct NetworkTransport {
    std::string             bind_addr;
    uint16_t                port;
    MessageBus*             bus;
    DiscoveryManager*       discovery;

    int                     listen_fd;
    std::atomic<bool>       running;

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

    /* discovery 自动建连队列（R3）：发现回调只入队，worker
     * 线程执行 connect——回调不持 cb_mutex 建连，黑洞地址
     * 的 2s 超时不堵注销/后续拓扑回调。 */
    std::deque<std::pair<std::string, uint16_t>> connect_queue;
    std::mutex              connect_queue_mutex;
    std::condition_variable connect_queue_cv;
    bool                    connect_worker_stop = false;
    std::thread             connect_thread;

    /* connect claim：检查与建连之间占位，并发同目标只建一条 */
    std::unordered_set<std::string> connect_claims;  /* 持 peers_mutex */
    uint64_t                peer_idle_timeout_ms = NET_PEER_IDLE_TIMEOUT_MS;

    /* Background threads */
    std::thread             accept_thread;
    std::thread             recv_thread;

    NetTransportStats       stats;

    /* Bridge subscriptions */
    std::vector<BridgeSub*> subs;
};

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
    for (auto* peer : t->peers) {
        if (!peer->active || peer->fd < 0) continue;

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
        /* 先处理已缓冲的完整帧 */
        size_t consumed = 0;
        while (peer->rx_buffer.size() - consumed >= 4) {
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
            close_peer(t, peer);
            return;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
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
                /* 空闲/半帧超时回收（R2）：慢速半帧占满连接
                 * 上限时合法对端被永久拒绝，须主动回收。
                 * 只回收入站 peer：出站 peer 对端可能只收不发
                 * （纯接收节点），空闲不等于死亡，判死归重连刀。 */
                if (peer->outbound) {
                    drain_peer(t, peer, buf, sizeof(buf), inbound);
                    continue;
                }
                bool has_partial = !peer->rx_buffer.empty();
                if (has_partial && peer->partial_since_ms == 0)
                    peer->partial_since_ms = now_ms;
                if (!has_partial) peer->partial_since_ms = 0;
                bool idle_dead = peer->last_recv_ms != 0 &&
                    now_ms - peer->last_recv_ms > t->peer_idle_timeout_ms;
                bool partial_dead = has_partial &&
                    now_ms - peer->partial_since_ms > partial_timeout;
                if (idle_dead || partial_dead) {
                    printf("[net_transport] peer %s:%u timed out (%s)\n",
                           peer->host.c_str(), peer->port,
                           partial_dead ? "partial frame" : "idle");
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
        {
            std::lock_guard<std::mutex> lock(t->peers_mutex);
            /* 连接上限：超限立即关闭并计数，不给洪水留无界 fd/
             * 内存占用。NET_MAX_CONNECTIONS 此前是死常量。 */
            if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS) {
                t->stats.connections_rejected++;
                close(client_fd);
                continue;
            }
            /* TCP_NODELAY + larger sockbuf + non-blocking */
            configure_tcp_socket(client_fd);
            auto* peer = new PeerConn();
            peer->host   = peer_host;
            peer->port   = peer_port;
            peer->fd     = client_fd;
            peer->active = true;
            peer->outbound = false;
            peer->last_recv_ms = monotonic_ms();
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


/* 自动建连入队（R3）：发现回调上下文只做校验+入队，
 * connect 的阻塞面（非阻塞+2s 超时）移到 worker 线程，
 * 不再持 discovery cb_mutex 建连。队列有界、重复目标去重。 */
static constexpr size_t kConnectQueueMax = 128;

static void enqueue_connect(NetworkTransport* t, const char* host,
                            uint16_t port) {
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        if (t->connect_worker_stop) return;
        for (const auto& q : t->connect_queue) {
            if (q.first == host && q.second == port) {
                t->stats.connects_deduped++;
                return;
            }
        }
        if (t->connect_queue.size() >= kConnectQueueMax) {
            t->stats.connects_queue_dropped++;
            printf("[net_transport] auto-connect queue full, "
                   "dropping %s:%u\n", host, port);
            return;
        }
        t->connect_queue.emplace_back(host, port);
    }
    t->connect_queue_cv.notify_one();
}

static void connect_worker_fn(NetworkTransport* t) {
    for (;;) {
        std::pair<std::string, uint16_t> target;
        {
            std::unique_lock<std::mutex> lock(t->connect_queue_mutex);
            t->connect_queue_cv.wait(lock, [t] {
                return t->connect_worker_stop ||
                       !t->connect_queue.empty();
            });
            if (t->connect_worker_stop) return;
            target = t->connect_queue.front();
            t->connect_queue.pop_front();
        }
        net_transport_connect(t, target.first.c_str(), target.second);
    }
}

static void maybe_connect_discovered(NetworkTransport* t,
                                     const NodeInfo* node) {
    if (!node->alive || node->ipv4_address == 0) return;
    if (t->discovery &&
        discovery_my_name(t->discovery) &&
        strcmp(discovery_my_name(t->discovery), node->name) == 0 &&
        discovery_my_pid(t->discovery) == node->pid)
        return;  /* 不连自己 */

    /* HELLO 驱动 connect 前校验（discovery 无认证，见其信任契约）：
     * - unicast_port=0 表示对端未启用 TCP，不再默认猜 7700 去连；
     * - loopback/link-local/组播/保留/广播地址不连，防伪造
     *   HELLO 驱动 SSRF 式连接（单播内网地址仍可被伪造指向，
     *   这是无认证发现的已知边界，靠入站白名单兜底）。 */
    if (node->unicast_port == 0) return;
    if (addr_class_blocked(ntohl(node->ipv4_address))) return;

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
        if (cmp > 0) return;  /* 对方发起，本端等连入 */
    }

    struct in_addr a;
    a.s_addr = node->ipv4_address;
    char host[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &a, host, sizeof(host))) return;

    printf("[net_transport] discovered %s \u2192 auto-connect %s:%u\n",
           node->name, host, node->unicast_port);
    enqueue_connect(t, host, node->unicast_port);
}

static void discovery_cb(const TopologyGraph* graph, const NodeInfo* node,
                         bool joined, void* user_data) {
    (void)graph;
    auto* t = (NetworkTransport*)user_data;
    if (!joined) return;
    maybe_connect_discovered(t, node);
}

/* ══════════════════════════════════════════════════════════ */
/* 公开 API                                                    */
/* ══════════════════════════════════════════════════════════ */

extern "C" {

NetworkTransport* net_transport_create(const char* bind_addr, uint16_t port,
                                       MessageBus* bus, DiscoveryManager* dm) {
    if (!bus) return nullptr;
    /* 默认 bind 收紧为 loopback：跨机暴露必须显式传地址。
     * 非法地址在 create 期拒绝，不等 bind 时变成 INADDR_NONE。 */
    const char* addr = bind_addr ? bind_addr : "127.0.0.1";
    struct in_addr parsed;
    if (inet_pton(AF_INET, addr, &parsed) != 1) return nullptr;
    auto* t = new NetworkTransport{}; /* value-init: POD/atomic 置零，非平凡成员默认构造 */
    t->bind_addr  = addr;
    t->port       = port ? port : NET_DEFAULT_PORT;
    t->bus        = bus;
    t->discovery  = dm;
    t->listen_fd  = -1;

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
                       "explicitly allows unauthenticated remote inbound "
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

    /* 自动建连 worker 先于回调登记启动：回调入队必有人消费 */
    t->connect_thread = std::thread(connect_worker_fn, t);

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
    /* 停自动建连 worker：注销回调后无新入队；worker 若正在
     * connect 最多等其 2s 超时，join 后 peers 才统一清理，
     * 不与 connect 的 peers 写入竞态。 */
    {
        std::lock_guard<std::mutex> lock(t->connect_queue_mutex);
        t->connect_worker_stop = true;
        t->connect_queue.clear();
    }
    t->connect_queue_cv.notify_one();
    if (t->connect_thread.joinable()) t->connect_thread.join();
    if (t->running) net_transport_stop(t);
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
    if (!t || t->running) return -1;

    t->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (t->listen_fd < 0) return -1;

    int reuse = 1;
    setsockopt(t->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    fcntl(t->listen_fd, F_SETFL, O_NONBLOCK);

    struct sockaddr_in addr = {};
    addr.sin_family      = AF_INET;
    if (inet_pton(AF_INET, t->bind_addr.c_str(), &addr.sin_addr) != 1) {
        close(t->listen_fd);
        t->listen_fd = -1;
        return -1;
    }
    addr.sin_port        = htons(t->port);

    if (bind(t->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(t->listen_fd);
        t->listen_fd = -1;
        return -1;
    }
    if (listen(t->listen_fd, 32) < 0) {
        close(t->listen_fd);
        t->listen_fd = -1;
        return -1;
    }

    t->running = true;
    t->accept_thread = std::thread(accept_thread_fn, t);
    t->recv_thread   = std::thread(recv_thread_fn, t);

    printf("[net_transport] listening on %s:%u\n", t->bind_addr.c_str(), t->port);

    /* 启动时扫一遍已有拓扑：本端是选举发起方而对端早已
     * 在线（joined 已错过）时也能建连（R2）。 */
    if (t->discovery) {
        TopologyGraph* g = new TopologyGraph();
        if (discovery_copy_topology(t->discovery, g) == 0) {
            for (uint32_t i = 0; i < g->node_count; i++)
                maybe_connect_discovered(t, &g->nodes[i]);
        }
        delete g;
    }
    return 0;
}

void net_transport_stop(NetworkTransport* t) {
    if (!t || !t->running) return;
    t->running = false;
    if (t->listen_fd >= 0) { close(t->listen_fd); t->listen_fd = -1; }
    if (t->accept_thread.joinable()) t->accept_thread.join();
    if (t->recv_thread.joinable())   t->recv_thread.join();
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
    if (net_topic_is_sensitive(topic))
        printf("[net_transport] WARNING: explicitly allowing "
               "unauthenticated remote inbound sensitive topic '%s'\n",
               topic);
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

int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port) {
    if (!t || !host || port == 0) return -1;

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    /* inet_pton 严格校验：旧 inet_addr 把非法地址变 255.255.255.255 */
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) return -1;
    addr.sin_port = htons(port);

    std::string claim_key = std::string(host) + ":" + std::to_string(port);
    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        /* 去重 + claim（R3 落 POSIX）：已有活跃出站连接或另一
         * 线程正在建连同目标，视为已连接；claim 占位消除
         * 检查与建连之间的竞态窗口。入站 peer（对方连入的
         * 临时端口）不算已连接目标。 */
        for (auto* peer : t->peers) {
            if (peer->active && peer->outbound &&
                peer->host == host && peer->port == port) {
                t->stats.connects_deduped++;
                return 0;
            }
        }
        if (t->connect_claims.count(claim_key)) {
            t->stats.connects_deduped++;
            return 0;
        }
        if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS) {
            t->stats.connections_rejected++;
            return -1;
        }
        t->connect_claims.insert(claim_key);
    }
    auto release_claim = [&]() {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        t->connect_claims.erase(claim_key);
    };

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { release_claim(); return -1; }

    /* 非阻塞 connect + 2s 超时（R3 落 POSIX）：伪造 HELLO
     * 指向黑洞地址不得把建连线程挂到 OS 超时。 */
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        release_claim();
        return -1;
    }
    if (rc < 0) {
        struct pollfd pfd = { fd, POLLOUT, 0 };
        int pr;
        do { pr = poll(&pfd, 1, NET_CONNECT_TIMEOUT_MS); }
        while (pr < 0 && errno == EINTR);
        int err = 0;
        socklen_t err_len = sizeof(err);
        if (pr <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) < 0 ||
            err != 0) {
            close(fd);
            release_claim();
            return -1;
        }
    }

    configure_tcp_socket(fd);

    auto* peer = new PeerConn();
    peer->host   = host;
    peer->port   = port;
    peer->fd     = fd;
    peer->active = true;
    /* 出站标记（R3 落 POSIX）：recv 线程只回收**入站** peer
     * 的空闲/半帧；出站对端只收不发不算死亡。last_recv
     * 初始化使半帧/空闲口径从建连时刻起算。 */
    peer->outbound = true;
    peer->last_recv_ms = monotonic_ms();
    peer->rx_buffer.reserve(kRxChunk);

    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        t->connect_claims.erase(claim_key);
        if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS) {
            t->stats.connections_rejected++;
            close(fd);
            delete peer;
            return -1;
        }
        t->peers.push_back(peer);
        t->stats.connects++;
    }
    return 0;
}

int net_transport_disconnect(NetworkTransport* t, const char* host, uint16_t port) {
    if (!t) return -1;
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    for (auto* p : t->peers) {
        if (p->host == host && p->port == port) {
            p->active = false;
            if (p->fd >= 0) { close(p->fd); p->fd = -1; }
            t->stats.disconnects++;
            return 0;
        }
    }
    return -1;
}

int net_transport_connection_count(NetworkTransport* t) {
    if (!t) return 0;
    int n = 0;
    std::lock_guard<std::mutex> lock(t->peers_mutex);
    for (auto* p : t->peers) if (p->active) n++;
    return n;
}

void net_transport_get_stats(NetworkTransport* t, NetTransportStats* stats) {
    if (t && stats) *stats = t->stats;
}

} /* extern "C" */

#endif /* _WIN32 */
