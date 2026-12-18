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
#include <vector>
#include <unordered_map>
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
    const bool legacy  = (len == sizeof(Message)) &&
                         (kWireHeaderSize + (size_t)head.data_size <= len);
    const bool compact = (len == kWireHeaderSize + (size_t)head.data_size);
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
};

struct NetworkTransport {
    std::string             bind_addr;
    uint16_t                port;
    MessageBus*             bus;
    DiscoveryManager*       discovery;

    int                     listen_fd;
    std::atomic<bool>       running;

    std::vector<PeerConn*>  peers;
    std::mutex              peers_mutex;

    std::vector<std::string> bridged_topics;
    std::vector<std::string> inbound_topics;  /* 显式入站白名单 */
    std::mutex              bridge_mutex;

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

/* 敏感 topic：任一段为 control/cmd。跨机注入默认拒绝，
 * 必须显式 allow_inbound_topic（见 network_transport.h 契约）。 */
static bool topic_is_sensitive(const char* topic) {
    const char* seg = topic;
    while (true) {
        const char* slash = strchr(seg, '/');
        size_t seg_len = slash ? (size_t)(slash - seg) : strlen(seg);
        if ((seg_len == 7 && strncmp(seg, "control", 7) == 0) ||
            (seg_len == 3 && strncmp(seg, "cmd", 3) == 0))
            return true;
        if (!slash) return false;
        seg = slash + 1;
    }
}

/* 入站白名单判定：显式 allow 恒放行；桥接表仅放行非敏感。 */
static bool inbound_topic_allowed(NetworkTransport* t, const char* topic) {
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    for (const auto& allowed : t->inbound_topics)
        if (allowed == topic) return true;
    if (topic_is_sensitive(topic)) return false;
    for (const auto& bridged : t->bridged_topics)
        if (bridged == topic) return true;
    return false;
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
            for (auto* peer : t->peers) {
                if (!peer->active || peer->fd < 0) continue;
                drain_peer(t, peer, buf, sizeof(buf), inbound);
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
            message_bus_publish(t->bus, msg.topic, sender,
                                msg.data.empty() ? nullptr : msg.data.data(),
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

static void discovery_cb(const TopologyGraph* graph, const NodeInfo* node,
                         bool joined, void* user_data) {
    (void)graph;
    auto* t = (NetworkTransport*)user_data;
    if (!joined || !node->alive || node->ipv4_address == 0) return;

    /* HELLO 驱动 connect 前校验（discovery 无认证，见其信任契约）：
     * - unicast_port=0 表示对端未启用 TCP，不再默认猜 7700 去连；
     * - 组播/保留/广播地址不连，防伪造 HELLO 驱动 SSRF 式连接
     *   到任意内网地址类别（单播内网地址仍可被伪造指向，
     *   这是无认证发现的已知边界，靠入站白名单兜底）。 */
    if (node->unicast_port == 0) return;
    uint32_t ip_host = ntohl(node->ipv4_address);
    uint32_t first_octet = ip_host >> 24;
    if (first_octet == 0 || first_octet >= 224 ||
        ip_host == 0xFFFFFFFFu)
        return;

    struct in_addr a;
    a.s_addr = node->ipv4_address;
    const char* host = inet_ntoa(a);
    if (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "0.0.0.0") == 0) return;

    printf("[net_transport] discovered %s → auto-connect %s:%u\n",
           node->name, host, node->unicast_port);
    net_transport_connect(t, host, node->unicast_port);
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

    if (dm) {
        discovery_set_unicast_port(dm, t->port);
        discovery_set_change_callback(dm, discovery_cb, t);
    }
    return t;
}

void net_transport_destroy(NetworkTransport* t) {
    if (!t) return;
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

int net_transport_allow_inbound_topic(NetworkTransport* t, const char* topic) {
    if (!t || !topic || !topic[0]) return -1;
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    for (const auto& allowed : t->inbound_topics)
        if (allowed == topic) return 0;
    t->inbound_topics.emplace_back(topic);
    return 0;
}

int net_transport_disallow_inbound_topic(NetworkTransport* t, const char* topic) {
    if (!t || !topic) return -1;
    std::lock_guard<std::mutex> lock(t->bridge_mutex);
    for (auto it = t->inbound_topics.begin(); it != t->inbound_topics.end(); ++it) {
        if (*it == topic) {
            t->inbound_topics.erase(it);
            return 0;
        }
    }
    return -1;
}

int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port) {
    if (!t || !host || port == 0) return -1;

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    /* inet_pton 严格校验：旧 inet_addr 把非法地址变 255.255.255.255 */
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) return -1;
    addr.sin_port = htons(port);

    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
        /* 去重：已有同 host:port 活跃连接视为已连接，
         * 防 discovery 双向触发产生双连接双投递。 */
        for (auto* peer : t->peers) {
            if (peer->active && peer->host == host && peer->port == port)
                return 0;
        }
        if (reap_and_count_active(t) >= NET_MAX_CONNECTIONS) {
            t->stats.connections_rejected++;
            return -1;
        }
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    configure_tcp_socket(fd);

    auto* peer = new PeerConn();
    peer->host   = host;
    peer->port   = port;
    peer->fd     = fd;
    peer->active = true;
    peer->rx_buffer.reserve(kRxChunk);

    {
        std::lock_guard<std::mutex> lock(t->peers_mutex);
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
