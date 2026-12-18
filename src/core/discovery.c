/**
 * discovery.c — UDP 组播服务发现实现 (FlowEngine Phase 3)
 */

#include "discovery.h"
#include "discovery_internal.h"
#include "ipc_channel.h"
#include "error_codes.h"
#include "clock_service.h"
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#include <math.h>

/* ── 协议常量 ─────────────────────────────────────────────── */

#define DISC_MAGIC      0x43524944u  /* "DISC" in LE */
#define DISC_VERSION    1
#define DISC_MSG_HELLO      0
#define DISC_MSG_HEARTBEAT  1
#define DISC_MSG_GOODBYE    2
#define DISC_MSG_QUERY      3

/* ── 简易 CRC32 ──────────────────────────────────────────── */

static uint32_t crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    return ~crc;
}

/* ══════════════════════════════════════════════════════════ */
/* 内部结构                                                   */
/* ══════════════════════════════════════════════════════════ */

struct DiscoveryManager {
    /* 本节点信息 */
    char     my_name[DISC_NODE_NAME_LEN];
    uint32_t my_pid;
    uint8_t  my_capabilities;
    TopicAdvert my_topics[DISC_MAX_TOPICS_PER_NODE];
    uint32_t my_topic_count;
    uint16_t unicast_port;       /* 业务 TCP Transport 监听端口，0 = 未启用 */

    /* 拓扑 */
    TopologyGraph topology;
    pthread_mutex_t topo_mutex;

    /* 网络 */
    int      sock_fd;
    struct sockaddr_in mcast_addr;
    bool     running;
    pthread_mutex_t stop_mutex;   /**< 配合 stop_cv 实现可取消等待 */
    pthread_cond_t  stop_cv;     /**< beacon 线程可取消等待的条件变量 */

    /* 线程 */
    pthread_t beacon_thread;
    pthread_t recv_thread;
    /* 组播加入单独走这条线程。IP_ADD_MEMBERSHIP 要拿 rtnl_lock；
     * WSL2 上一旦有 ss/ip 卡在 rtnetlink_rcv_msg，调用线程会进 D 状态
     * 再也不返回，demo.sh 的 flow_launcher 就停在 discovery_create，
     * 一个节点都加载不了。加入最多少等 300ms，没完成也继续启动。 */
    pthread_t mcast_thread;
    int       mcast_thread_live;
    atomic_int mcast_done;

    atomic_uint_fast64_t rejected_packets;  /* 畸形/不合规 beacon 拒绝计数 */
    atomic_uint_fast64_t rate_limited_packets; /* HELLO/QUERY 限速丢弃 */

    /* 回调：cb_mutex 串行化 set 与 invoke，destroy 注销后
     * 保证无回调在跑（防 transport 回调 UAF，R2） */
    TopologyChangeCallback change_cb;
    void*                  change_user_data;
    pthread_mutex_t         cb_mutex;

    /* per-source 回复限速表（HELLO/QUERY 反射面，R2） */
    struct {
        uint32_t ip;
        uint64_t window_start_ms;
        int      hello_replies;
        int      query_replies;
    } rate_table[64];
    pthread_mutex_t rate_mutex;
};

/* monotonic 毫秒（限速窗口用，不受仿真时钟影响） */
static uint64_t disc_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)ts.tv_nsec / 1000000ULL;
}

#define DISC_REPLY_RATE_LIMIT_PER_SEC 5

/* per-source 限速：同一源 IP 每秒 HELLO/QUERY 回复各至多
 * 5 次，超限丢弃并计数（防反射放大/printf 洪水，R2）。 */
static bool disc_reply_rate_ok(DiscoveryManager* dm, uint32_t src_ip,
                               bool is_query) {
    uint64_t now = disc_monotonic_ms();
    bool ok = false;
    pthread_mutex_lock(&dm->rate_mutex);
    int slot = -1, empty = -1, oldest = 0;
    for (int i = 0; i < 64; i++) {
        if (dm->rate_table[i].ip == src_ip) { slot = i; break; }
        if (dm->rate_table[i].ip == 0 && empty < 0) empty = i;
        if (dm->rate_table[i].window_start_ms <
            dm->rate_table[oldest].window_start_ms) oldest = i;
    }
    if (slot < 0) {
        slot = empty >= 0 ? empty : oldest;
        dm->rate_table[slot].ip = src_ip;
        dm->rate_table[slot].window_start_ms = now;
        dm->rate_table[slot].hello_replies = 0;
        dm->rate_table[slot].query_replies = 0;
    }
    if (now - dm->rate_table[slot].window_start_ms >= 1000) {
        dm->rate_table[slot].window_start_ms = now;
        dm->rate_table[slot].hello_replies = 0;
        dm->rate_table[slot].query_replies = 0;
    }
    int* count = is_query ? &dm->rate_table[slot].query_replies
                          : &dm->rate_table[slot].hello_replies;
    if (*count < DISC_REPLY_RATE_LIMIT_PER_SEC) {
        (*count)++;
        ok = true;
    }
    pthread_mutex_unlock(&dm->rate_mutex);
    if (!ok) atomic_fetch_add(&dm->rate_limited_packets, 1);
    return ok;
}

/* 回调调用收口（R2）：graph 传堆副本（旧传 &dm->topology
 * 裸指针，锁外回调读到撕裂图），cb_mutex 串行化 set/invoke。
 * 锁序 cb_mutex -> topo_mutex；调用方不得持 topo_mutex。 */
static void disc_invoke_change_cb(DiscoveryManager* dm,
                                  const NodeInfo* changed, bool joined) {
    pthread_mutex_lock(&dm->cb_mutex);
    if (!dm->change_cb) {
        pthread_mutex_unlock(&dm->cb_mutex);
        return;
    }
    TopologyGraph* copy = (TopologyGraph*)malloc(sizeof(TopologyGraph));
    if (!copy) {
        pthread_mutex_unlock(&dm->cb_mutex);
        return;
    }
    pthread_mutex_lock(&dm->topo_mutex);
    memcpy(copy, &dm->topology, sizeof(TopologyGraph));
    pthread_mutex_unlock(&dm->topo_mutex);
    NodeInfo node_copy = *changed;
    dm->change_cb(copy, &node_copy, joined, dm->change_user_data);
    free(copy);
    pthread_mutex_unlock(&dm->cb_mutex);
}

/* ══════════════════════════════════════════════════════════ */
/* 序列化/反序列化 Beacon                                      */
/* ══════════════════════════════════════════════════════════ */

/* beacon 线上固定部分：magic4+ver1+type1+name64+pid4+caps1+tcount2
 * = 77，尾部 ipv4(4)+port(2)+crc(4) = 10。 */
#define DISC_BEACON_FIXED_SIZE 87u
_Static_assert(DISC_BEACON_FIXED_SIZE +
               DISC_MAX_TOPICS_PER_NODE * sizeof(TopicAdvert) <=
               DISC_BEACON_MAX_SIZE,
               "beacon buffer must hold DISC_MAX_TOPICS_PER_NODE topics");

static int serialize_beacon(uint8_t* buf, size_t buf_size,
                            uint8_t msg_type, DiscoveryManager* dm) {
    /* 先在锁内快照 topics：advertise 持 topo_mutex 改 my_topics，
     * 无锁读会撕裂。快照后组包不再持锁。 */
    TopicAdvert topics[DISC_MAX_TOPICS_PER_NODE];
    pthread_mutex_lock(&dm->topo_mutex);
    uint32_t tcount32 = dm->my_topic_count;
    if (tcount32 > DISC_MAX_TOPICS_PER_NODE)
        tcount32 = DISC_MAX_TOPICS_PER_NODE;
    memcpy(topics, dm->my_topics, tcount32 * sizeof(TopicAdvert));
    pthread_mutex_unlock(&dm->topo_mutex);

    /* 容量不够显式失败：旧实现写满截断 topic 却照写 tcount，
     * 接收方按 tcount 校验必拒，节点静默不可发现。 */
    size_t need = DISC_BEACON_FIXED_SIZE + tcount32 * sizeof(TopicAdvert);
    if (buf_size < need) return ERR_OVERFLOW;

    size_t off = 0;
    uint32_t magic = DISC_MAGIC;
    memcpy(buf + off, &magic, 4); off += 4;
    buf[off++] = DISC_VERSION;
    buf[off++] = msg_type;
    memcpy(buf + off, dm->my_name, DISC_NODE_NAME_LEN); off += DISC_NODE_NAME_LEN;
    memcpy(buf + off, &dm->my_pid, 4); off += 4;
    buf[off++] = dm->my_capabilities;

    uint16_t tcount = (uint16_t)tcount32;
    memcpy(buf + off, &tcount, 2); off += 2;
    for (uint16_t i = 0; i < tcount; i++) {
        memcpy(buf + off, &topics[i], sizeof(TopicAdvert));
        off += sizeof(TopicAdvert);
    }

    /* IP + port (placeholder for now) */
    uint32_t ip = 0; /* will be filled by receiver from recvaddr */
    memcpy(buf + off, &ip, 4); off += 4;
    pthread_mutex_lock(&dm->stop_mutex);
    uint16_t port = htons(dm->unicast_port);
    pthread_mutex_unlock(&dm->stop_mutex);
    memcpy(buf + off, &port, 2); off += 2;

    /* CRC32 (over everything except magic) */
    uint32_t crc = crc32(buf + 4, off - 4);
    memcpy(buf + off, &crc, 4); off += 4;

    return (int)off;
}

/* 字符串字段必须在定长内 NUL 结尾、非空（可选）、可打印。
 * 对端可控字节直接进 strcmp/printf/cJSON，不终止即越界读。 */
static bool disc_str_valid(const char* str, size_t cap, bool allow_empty) {
    size_t len = 0;
    while (len < cap && str[len] != '\0') {
        unsigned char c = (unsigned char)str[len];
        if (c < 0x20 || c == 0x7f) return false;
        len++;
    }
    if (len == cap) return false;          /* 无 NUL 结尾 */
    if (len == 0 && !allow_empty) return false;
    return true;
}

#define DISC_CAPS_KNOWN_MASK \
    (CAP_PUBLISHER | CAP_SUBSCRIBER | CAP_SERVICE | CAP_FUSION)

int discovery_deserialize_beacon(const uint8_t* buf, size_t len,
                                 uint8_t* msg_type, NodeInfo* node) {
    if (!buf || !msg_type || !node) return ERR_INVALID_PARAM;
    if (len < DISC_BEACON_FIXED_SIZE) return ERR_INVALID_PARAM;

    uint32_t magic;
    memcpy(&magic, buf, 4);
    if (magic != DISC_MAGIC) return ERR_INVALID_PARAM;

    size_t off = 4;
    uint8_t ver = buf[off++];
    if (ver != DISC_VERSION) return ERR_INVALID_PARAM;
    *msg_type = buf[off++];
    if (*msg_type > DISC_MSG_QUERY) return ERR_INVALID_PARAM;

    memset(node, 0, sizeof(*node));
    memcpy(node->name, buf + off, DISC_NODE_NAME_LEN);
    off += DISC_NODE_NAME_LEN;
    if (!disc_str_valid(node->name, DISC_NODE_NAME_LEN, false))
        return ERR_INVALID_PARAM;

    memcpy(&node->pid, buf + off, 4); off += 4;
    if (node->pid == 0) return ERR_INVALID_PARAM;
    node->capabilities = buf[off++];
    if (node->capabilities & ~DISC_CAPS_KNOWN_MASK)
        return ERR_INVALID_PARAM;

    uint16_t tcount;
    memcpy(&tcount, buf + off, 2); off += 2;
    /* 超限直接拒绝，不钳制：钳制会让长度口径与发送方分叉。 */
    if (tcount > DISC_MAX_TOPICS_PER_NODE) return ERR_INVALID_PARAM;

    /* 精确长度：旧校验只预留 CRC 的 4 字节，尾部实际还要读
     * ipv4(4)+port(2)+crc(4)=10，截断包越界读 6 字节。
     * 现在要求整包长度与 tcount 严格自洽，尾随字节也拒绝。 */
    size_t expected = DISC_BEACON_FIXED_SIZE +
                      (size_t)tcount * sizeof(TopicAdvert);
    if (len != expected) return ERR_INVALID_PARAM;

    node->topic_count = tcount;
    for (uint16_t i = 0; i < tcount; i++) {
        memcpy(&node->topics[i], buf + off, sizeof(TopicAdvert));
        off += sizeof(TopicAdvert);
        TopicAdvert* ta = &node->topics[i];
        if (!disc_str_valid(ta->topic, DISC_TOPIC_NAME_LEN, false))
            return ERR_INVALID_PARAM;
        if (ta->capabilities & ~DISC_CAPS_KNOWN_MASK)
            return ERR_INVALID_PARAM;
        if (!isfinite(ta->frequency_hz) || ta->frequency_hz < 0.0)
            return ERR_INVALID_PARAM;
    }

    memcpy(&node->ipv4_address, buf + off, 4); off += 4;
    uint16_t wire_port;
    memcpy(&wire_port, buf + off, 2); off += 2;
    node->unicast_port = ntohs(wire_port);

    /* Verify CRC32 (covers everything after the 4-byte magic).
     * CRC 只防随机损坏，不是认证（见 discovery.h 信任契约）。 */
    uint32_t received_crc;
    memcpy(&received_crc, buf + off, 4);
    uint32_t computed_crc = crc32(buf + 4, off - 4);
    if (received_crc != computed_crc) {
        return ERR_INVALID_PARAM;
    }

    node->alive = true;
    return 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 拓扑更新                                                   */
/* ══════════════════════════════════════════════════════════ */

/* 返回 0 = 已入拓扑；-1 = 拓扑已满未入（调用方不得假报
 * joined）；-2 = 身份冲突（存活节点同 name+pid 异源 IP，
 * 疑似 HELLO 劫持，拒绝覆盖，R2）。
 * is_new = 首次出现；revived = 已知节点由死转活。 */
static int topology_update(DiscoveryManager* dm, const NodeInfo* node,
                           bool* is_new, bool* revived) {
    *is_new = false;
    *revived = false;
    pthread_mutex_lock(&dm->topo_mutex);

    /* Find existing or create new */
    int idx = -1;
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        if (strcmp(dm->topology.nodes[i].name, node->name) == 0 &&
            dm->topology.nodes[i].pid == node->pid) {
            idx = (int)i;
            break;
        }
    }

    if (idx < 0) {
        /* New node */
        if (dm->topology.node_count >= DISC_MAX_NODES) {
            pthread_mutex_unlock(&dm->topo_mutex);
            return -1;
        }
        idx = (int)dm->topology.node_count++;
        *is_new = true;
    } else if (dm->topology.nodes[idx].alive &&
               ((dm->topology.nodes[idx].ipv4_address != 0 &&
                 dm->topology.nodes[idx].ipv4_address != node->ipv4_address) ||
                dm->topology.nodes[idx].unicast_port != node->unicast_port)) {
        /* 身份绑定（R2 IP + R3 端口）：存活节点 IP/unicast_port
         * 不得被同 name+pid 的 beacon 覆盖——旧实现整表覆盖，
         * 伪造 HELLO 即可把已有节点改指向攻击者（同 IP 异
         * 端口同样能改连接目标/给死节点续命），GOODBYE 绑定
         * 反而保护劫持者。合法重启 pid 必变；换 IP/端口
         * 等节点超时/死亡后复活路径接受（最迟
         * DISC_NODE_TIMEOUT_MS）。topics/caps 存活期更新
         * 仍放行（节点运行期 advertise 新 topic 是常态）。 */
        pthread_mutex_unlock(&dm->topo_mutex);
        return -2;
    }

    if (idx >= 0 && !*is_new && !dm->topology.nodes[idx].alive)
        *revived = true;
    dm->topology.nodes[idx] = *node;
    dm->topology.nodes[idx].last_heartbeat_us = clock_now_us() / 1000ULL;

    /* Update relations: mark pub/sub matches between nodes */
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        if (i == (uint32_t)idx) continue;
        /* Check if node i publishes something that node idx subscribes to */
        for (uint32_t ai = 0; ai < dm->topology.nodes[i].topic_count; ai++) {
            for (uint32_t aj = 0; aj < dm->topology.nodes[idx].topic_count; aj++) {
                if (strcmp(dm->topology.nodes[i].topics[ai].topic,
                           dm->topology.nodes[idx].topics[aj].topic) == 0) {
                    if ((dm->topology.nodes[i].topics[ai].capabilities & CAP_PUBLISHER) &&
                        (dm->topology.nodes[idx].topics[aj].capabilities & CAP_SUBSCRIBER)) {
                        dm->topology.relation[i][idx] |= 0x01; /* pub/sub */
                    }
                }
            }
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 超时检测                                                   */
/* ══════════════════════════════════════════════════════════ */

static void check_timeouts(DiscoveryManager* dm) {
    uint64_t now = clock_now_us() / 1000ULL;
    NodeInfo* dead = NULL;
    int dead_count = 0;
    pthread_mutex_lock(&dm->topo_mutex);

    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        if (n->alive && (now - n->last_heartbeat_us) > DISC_NODE_TIMEOUT_MS) {
            n->alive = false;
            printf("[discovery:%s] node '%s' (pid=%u) timed out\n",
                   dm->my_name, n->name, n->pid);
            if (!dead)
                dead = (NodeInfo*)malloc(sizeof(NodeInfo) * DISC_MAX_NODES);
            if (dead) dead[dead_count++] = *n;
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);
    /* 锁外回调（graph 副本，见 disc_invoke_change_cb） */
    for (int i = 0; i < dead_count; i++)
        disc_invoke_change_cb(dm, &dead[i], false);
    free(dead);
}

/* ══════════════════════════════════════════════════════════ */
/* 网络线程                                                   */
/* ══════════════════════════════════════════════════════════ */

static void* beacon_thread_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;
    uint8_t buf[DISC_BEACON_MAX_SIZE];

    /* Send initial HELLO */
    int len = serialize_beacon(buf, sizeof(buf), DISC_MSG_HELLO, dm);
    if (len > 0)
        sendto(dm->sock_fd, buf, (size_t)len, 0,
               (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

    /* 用条件变量定时等待而非 usleep：discovery_stop 发信号后能立即退出。
     * Windows winpthread 上绝对时间 CLOCK 与 cond 时钟偶发不一致时，
     * timedwait 可能永不返回；因此额外用短片 usleep 兜底，并在每片后
     * 复查 running（stop 置 false 后最多约 50ms 退出）。 */
    while (dm->running) {
#if defined(_WIN32)
        for (int w = 0; dm->running && w < DISC_HEARTBEAT_MS; w += 50)
            usleep(50000);
        if (!dm->running) break;
#else
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec
                    + (uint64_t)DISC_HEARTBEAT_MS * 1000000ULL;
        ts.tv_sec  += (time_t)(ns / 1000000000ULL);
        ts.tv_nsec  = (long)(ns % 1000000000ULL);

        pthread_mutex_lock(&dm->stop_mutex);
        int rc = 0;
        while (dm->running && rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&dm->stop_cv, &dm->stop_mutex, &ts);
        pthread_mutex_unlock(&dm->stop_mutex);
        if (!dm->running) break;
#endif

        /* Send HEARTBEAT */
        len = serialize_beacon(buf, sizeof(buf), DISC_MSG_HEARTBEAT, dm);
        if (len > 0)
            sendto(dm->sock_fd, buf, (size_t)len, 0,
                   (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

        /* Check for dead nodes */
        check_timeouts(dm);
    }
    return NULL;
}

void discovery_handle_packet(DiscoveryManager* dm, const uint8_t* buf,
                             size_t len, const struct sockaddr_in* from) {
    uint8_t msg_type;
    NodeInfo node;
    if (discovery_deserialize_beacon(buf, len, &msg_type, &node) != 0) {
        atomic_fetch_add(&dm->rejected_packets, 1);
        return;
    }

    /* Skip our own messages */
    if (strcmp(node.name, dm->my_name) == 0 && node.pid == dm->my_pid) return;

    /* Fill in source IP：以 recvaddr 为准，不信包内字段 */
    node.ipv4_address = from->sin_addr.s_addr;

    uint8_t reply[DISC_BEACON_MAX_SIZE];
    switch (msg_type) {
        case DISC_MSG_HELLO:
        case DISC_MSG_HEARTBEAT: {
            bool is_new = false, revived = false;
            int upd = topology_update(dm, &node, &is_new, &revived);
            if (upd != 0) {
                /* 拓扑已满(-1)/身份冲突劫持(-2)：不入表、不
                 * 触发 joined、不回复、不假报发现，计数（R2） */
                atomic_fetch_add(&dm->rejected_packets, 1);
                return;
            }
            if (msg_type == DISC_MSG_HELLO && (is_new || revived)) {
                /* 只在新发现时打印：重复 HELLO 不刷屏（R2） */
                printf("[discovery:%s] discovered '%s' (pid=%u, caps=0x%02x, %u topics)\n",
                       dm->my_name, node.name, node.pid,
                       node.capabilities, node.topic_count);
            }
            /* 新节点/复活才触发 joined：HEARTBEAT 补触发使错过
             * HELLO 的节点也能被上层感知（自动建连依赖此回调）。 */
            if (is_new || revived)
                disc_invoke_change_cb(dm, &node, true);

            if (msg_type == DISC_MSG_HELLO &&
                disc_reply_rate_ok(dm, node.ipv4_address, false)) {
                /* 收到新节点 HELLO 时立即回发心跳信标，使双方瞬间完成双向拓扑发现 */
                int rlen = serialize_beacon(reply, sizeof(reply),
                                            DISC_MSG_HEARTBEAT, dm);
                if (rlen > 0) {
                    sendto(dm->sock_fd, reply, (size_t)rlen, 0,
                           (const struct sockaddr*)&dm->mcast_addr,
                           sizeof(dm->mcast_addr));
                }
            }
            break;
        }
        case DISC_MSG_GOODBYE: {
            /* 踢人必须 name+pid+源 IP+unicast_port 四者与
             * 拓扑记录一致（R4 补绑端口）：旧实现只比 name，
             * 一包伪造 GOODBYE 踢任意节点。CRC 不是认证，
             * 同 IP 同 pid 同端口的冒充仍在信任边界外
             * （见 discovery.h），但随手伪造已被挡住。 */
            NodeInfo left;
            bool matched = false;
            pthread_mutex_lock(&dm->topo_mutex);
            for (uint32_t i = 0; i < dm->topology.node_count; i++) {
                NodeInfo* n = &dm->topology.nodes[i];
                if (strcmp(n->name, node.name) == 0 &&
                    n->pid == node.pid &&
                    n->ipv4_address == node.ipv4_address &&
                    n->unicast_port == node.unicast_port) {
                    if (n->alive) {
                        n->alive = false;
                        left = *n;
                        matched = true;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&dm->topo_mutex);
            if (matched) {
                printf("[discovery:%s] '%s' left gracefully\n",
                       dm->my_name, left.name);
                disc_invoke_change_cb(dm, &left, false);
            } else {
                atomic_fetch_add(&dm->rejected_packets, 1);
            }
            break;
        }
        case DISC_MSG_QUERY: {
            /* per-source 限速：QUERY 单播回大 beacon 是反射
             * 放大面，超限丢弃计数（R2） */
            if (!disc_reply_rate_ok(dm, node.ipv4_address, true))
                break;
            /* Respond with our HELLO to the unicast address */
            int rlen = serialize_beacon(reply, sizeof(reply),
                                        DISC_MSG_HELLO, dm);
            if (rlen > 0) {
                sendto(dm->sock_fd, reply, (size_t)rlen, 0,
                       (const struct sockaddr*)from, sizeof(*from));
            }
            break;
        }
    }
}

static void* recv_thread_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;
    uint8_t buf[DISC_BEACON_MAX_SIZE];

    while (dm->running) {
        struct sockaddr_in from_addr;
        socklen_t from_len = sizeof(from_addr);
        ssize_t n = recvfrom(dm->sock_fd, buf, sizeof(buf), MSG_DONTWAIT,
                             (struct sockaddr*)&from_addr, &from_len);
        if (n <= 0) {
            usleep(100000); /* 100ms poll */
            continue;
        }
        discovery_handle_packet(dm, buf, (size_t)n, &from_addr);
    }
    return NULL;
}

/* 组播成员加入 + 出口网卡。这些 setsockopt 会进 rtnl，不能堵在调用线程上。 */
static void* mcast_join_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;

    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(DISC_MULTICAST_GROUP);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

    struct ip_mreq mreq_loop;
    mreq_loop.imr_multiaddr.s_addr = inet_addr(DISC_MULTICAST_GROUP);
    mreq_loop.imr_interface.s_addr = inet_addr("127.0.0.1");
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq_loop, sizeof(mreq_loop));

    struct in_addr loop_if;
    loop_if.s_addr = inet_addr("127.0.0.1");
    if (setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_IF, &loop_if, sizeof(loop_if)) < 0) {
        loop_if.s_addr = htonl(INADDR_ANY);
        setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_IF, &loop_if, sizeof(loop_if));
    }

    uint8_t loop = 1;
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    uint8_t ttl = 1;
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    atomic_store(&dm->mcast_done, 1);
    return NULL;
}

/* 等组播线程结束。仍卡在 rtnl 时 detach 并泄漏 dm：线程醒来还会写 mcast_done。
 * 返回 1 表示调用方不得再碰 dm。 */
static int discovery_reap_mcast(DiscoveryManager* dm) {
    if (!dm->mcast_thread_live) return 0;
    for (int i = 0; i < 20 && !atomic_load(&dm->mcast_done); i++)
        usleep(10000);
    if (atomic_load(&dm->mcast_done)) {
        pthread_join(dm->mcast_thread, NULL);
        dm->mcast_thread_live = 0;
        return 0;
    }
    pthread_detach(dm->mcast_thread);
    dm->mcast_thread_live = 0;
    fprintf(stderr,
            "[discovery:%s] multicast join still blocked; leaving manager until process exit\n",
            dm->my_name);
    return 1;
}

/* ══════════════════════════════════════════════════════════ */
/* 公开 API                                                    */
/* ══════════════════════════════════════════════════════════ */

DiscoveryManager* discovery_create(const char* node_name, uint8_t capabilities) {
    DiscoveryManager* dm = (DiscoveryManager*)calloc(1, sizeof(DiscoveryManager));
    if (!dm) return NULL;

    if (node_name) snprintf(dm->my_name, DISC_NODE_NAME_LEN, "%s", node_name);
    else snprintf(dm->my_name, DISC_NODE_NAME_LEN, "node_%d", getpid());
    dm->my_pid = (uint32_t)getpid();
    dm->my_capabilities = capabilities;
    dm->unicast_port = DISC_DEFAULT_UNICAST_PORT;

    pthread_mutex_init(&dm->topo_mutex, NULL);
    pthread_mutex_init(&dm->cb_mutex, NULL);
    pthread_mutex_init(&dm->rate_mutex, NULL);
    pthread_mutex_init(&dm->stop_mutex, NULL);
    pthread_cond_init(&dm->stop_cv, NULL);

    /* Setup UDP multicast socket */
    dm->sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (dm->sock_fd < 0) {
        free(dm);
        return NULL;
    }

    int reuse = 1;
    setsockopt(dm->sock_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    setsockopt(dm->sock_fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif
#if defined(_WIN32)
    u_long nb = 1;
    ioctlsocket((SOCKET)dm->sock_fd, FIONBIO, &nb);
#endif

    /* Bind to multicast port */
    memset(&dm->mcast_addr, 0, sizeof(dm->mcast_addr));
    dm->mcast_addr.sin_family      = AF_INET;
    dm->mcast_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    dm->mcast_addr.sin_port        = htons(DISC_MULTICAST_PORT);
    bind(dm->sock_fd, (struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

    /* Set destination address for sending. Membership itself runs off-thread. */
    dm->mcast_addr.sin_addr.s_addr = inet_addr(DISC_MULTICAST_GROUP);

    atomic_init(&dm->mcast_done, 0);
    atomic_init(&dm->rejected_packets, 0);
    atomic_init(&dm->rate_limited_packets, 0);
    if (pthread_create(&dm->mcast_thread, NULL, mcast_join_fn, dm) == 0) {
        dm->mcast_thread_live = 1;
        for (int i = 0; i < 30 && !atomic_load(&dm->mcast_done); i++)
            usleep(10000);
        if (!atomic_load(&dm->mcast_done)) {
            fprintf(stderr,
                    "[discovery:%s] multicast join blocked (rtnl busy); continuing startup\n",
                    dm->my_name);
        }
    } else {
        mcast_join_fn(dm);
    }

    return dm;
}

void discovery_destroy(DiscoveryManager* dm) {
    if (!dm) return;

    if (discovery_reap_mcast(dm)) return;

    if (dm->running) discovery_stop(dm);

    /* Send GOODBYE */
    uint8_t buf[DISC_BEACON_MAX_SIZE];
    int len = serialize_beacon(buf, sizeof(buf), DISC_MSG_GOODBYE, dm);
    if (len > 0) {
        sendto(dm->sock_fd, buf, (size_t)len, 0,
               (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));
    }

    if (dm->sock_fd >= 0) close(dm->sock_fd);
    pthread_mutex_destroy(&dm->topo_mutex);
    pthread_mutex_destroy(&dm->cb_mutex);
    pthread_mutex_destroy(&dm->rate_mutex);
    pthread_mutex_destroy(&dm->stop_mutex);
    pthread_cond_destroy(&dm->stop_cv);
    free(dm);
}

int discovery_start(DiscoveryManager* dm) {
    if (!dm || dm->running) return ERR_INVALID_PARAM;

    dm->running = true;
    pthread_create(&dm->beacon_thread, NULL, beacon_thread_fn, dm);
    pthread_create(&dm->recv_thread, NULL, recv_thread_fn, dm);

    printf("[discovery:%s] started (group=%s:%d, caps=0x%02x)\n",
           dm->my_name, DISC_MULTICAST_GROUP, DISC_MULTICAST_PORT,
           dm->my_capabilities);
    return 0;
}

int discovery_set_unicast_port(DiscoveryManager* dm, uint16_t port) {
    if (!dm) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&dm->stop_mutex);
    dm->unicast_port = port;
    pthread_mutex_unlock(&dm->stop_mutex);
    return 0;
}

void discovery_stop(DiscoveryManager* dm) {
    if (!dm || !dm->running) return;
    dm->running = false;

    /* 唤醒 beacon 线程：它可能在 pthread_cond_timedwait 中等待最长 2s，
     * 不发信号的话 stop 会被 pthread_join 卡住直到超时。
     * recv 线程用非阻塞 recvfrom + 100ms 轮询，最坏 100ms 退出，可接受。
     * Windows: MSG_DONTWAIT=0 且若 FIONBIO 未生效时 recvfrom 会永久阻塞，
     * 必须先 shutdown 套接字才能让 join 返回。 */
    pthread_mutex_lock(&dm->stop_mutex);
    pthread_cond_broadcast(&dm->stop_cv);
    pthread_mutex_unlock(&dm->stop_mutex);

    if (dm->sock_fd >= 0) {
#if defined(_WIN32)
        shutdown((SOCKET)dm->sock_fd, SD_BOTH);
#else
        shutdown(dm->sock_fd, SHUT_RDWR);
#endif
    }

    pthread_join(dm->beacon_thread, NULL);
    pthread_join(dm->recv_thread, NULL);
    printf("[discovery:%s] stopped\n", dm->my_name);
}

int discovery_advertise(DiscoveryManager* dm, const char* topic,
                        uint32_t type_id, uint8_t capabilities,
                        double freq_hz) {
    if (!dm || !topic || dm->my_topic_count >= DISC_MAX_TOPICS_PER_NODE) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&dm->topo_mutex);
    TopicAdvert* ta = &dm->my_topics[dm->my_topic_count++];
    memset(ta, 0, sizeof(*ta));
    snprintf(ta->topic, DISC_TOPIC_NAME_LEN, "%s", topic);
    ta->type_id      = type_id;
    ta->capabilities = capabilities;
    ta->frequency_hz = freq_hz;
    pthread_mutex_unlock(&dm->topo_mutex);

    return 0;
}

int discovery_unadvertise(DiscoveryManager* dm, const char* topic) {
    if (!dm || !topic) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&dm->topo_mutex);
    for (uint32_t i = 0; i < dm->my_topic_count; i++) {
        if (strcmp(dm->my_topics[i].topic, topic) == 0) {
            /* Shift remaining */
            if (i < dm->my_topic_count - 1) {
                memmove(&dm->my_topics[i], &dm->my_topics[i + 1],
                        (dm->my_topic_count - i - 1) * sizeof(TopicAdvert));
            }
            dm->my_topic_count--;
            break;
        }
    }
    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

const TopologyGraph* discovery_get_topology(DiscoveryManager* dm) {
    return dm ? &dm->topology : NULL;
}

int discovery_copy_topology(const DiscoveryManager* dm, TopologyGraph* out) {
    if (!dm || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&dm->topo_mutex);
    memcpy(out, &dm->topology, sizeof(TopologyGraph));
    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

void discovery_set_change_callback(DiscoveryManager* dm,
                                   TopologyChangeCallback cb, void* user_data) {
    if (!dm) return;
    /* 与 invoke 串行：注销返回后保证无回调在跑（R2） */
    pthread_mutex_lock(&dm->cb_mutex);
    dm->change_cb        = cb;
    dm->change_user_data = user_data;
    pthread_mutex_unlock(&dm->cb_mutex);
}

const char* discovery_my_name(const DiscoveryManager* dm) {
    return dm ? dm->my_name : NULL;
}

uint32_t discovery_my_pid(const DiscoveryManager* dm) {
    return dm ? dm->my_pid : 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 自省 / 导出                                                */
/* ══════════════════════════════════════════════════════════ */

char* discovery_export_json(DiscoveryManager* dm) {
    if (!dm) return strdup("{}");

    pthread_mutex_lock(&dm->topo_mutex);

    cJSON* root = cJSON_CreateObject();
    if (!root) { pthread_mutex_unlock(&dm->topo_mutex); return NULL; }

    cJSON_AddStringToObject(root, "self", dm->my_name);

    cJSON* nodes = cJSON_CreateArray();
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", n->name);
        cJSON_AddNumberToObject(node, "pid", (double)n->pid);
        cJSON_AddBoolToObject(node, "alive", n->alive);
        cJSON_AddNumberToObject(node, "caps", n->capabilities);

        cJSON* topics = cJSON_CreateArray();
        for (uint32_t j = 0; j < n->topic_count; j++) {
            cJSON* topic = cJSON_CreateObject();
            cJSON_AddStringToObject(topic, "topic", n->topics[j].topic);
            char type_id_str[16];
            snprintf(type_id_str, sizeof(type_id_str), "0x%08x", n->topics[j].type_id);
            cJSON_AddStringToObject(topic, "type_id", type_id_str);
            cJSON_AddNumberToObject(topic, "freq", n->topics[j].frequency_hz);
            cJSON_AddNumberToObject(topic, "caps", n->topics[j].capabilities);
            const char* role = "unknown";
            bool is_pub = (n->topics[j].capabilities & CAP_PUBLISHER) != 0;
            bool is_sub = (n->topics[j].capabilities & CAP_SUBSCRIBER) != 0;
            if (is_pub && is_sub) role = "pubsub";
            else if (is_pub) role = "pub";
            else if (is_sub) role = "sub";
            cJSON_AddStringToObject(topic, "role", role);
            cJSON_AddItemToArray(topics, topic);
        }
        cJSON_AddItemToObject(node, "topics", topics);

        cJSON_AddItemToArray(nodes, node);
    }
    cJSON_AddItemToObject(root, "nodes", nodes);

    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    pthread_mutex_unlock(&dm->topo_mutex);
    return out;
}

void discovery_print_graph(DiscoveryManager* dm) {
    if (!dm) return;

    pthread_mutex_lock(&dm->topo_mutex);
    printf("\n[拓扑: %s] %u 节点\n", dm->my_name, dm->topology.node_count);
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        printf("  %s (pid=%u) %s", n->name, n->pid, n->alive ? "●" : "○");
        if (n->topic_count > 0) {
            printf(" topics=[");
            for (uint32_t j = 0; j < n->topic_count && j < 4; j++) {
                const char* cap_str = (n->topics[j].capabilities & CAP_PUBLISHER) ? "pub" : "sub";
                printf("%s/%s", n->topics[j].topic, cap_str);
                if (j < n->topic_count - 1 && j < 3) printf(", ");
            }
            if (n->topic_count > 4) printf(" +%u more", n->topic_count - 4);
            printf("]");
        }
        printf("\n");
    }

    /* Relations */
    bool has_rel = false;
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        for (uint32_t j = 0; j < dm->topology.node_count; j++) {
            if (dm->topology.relation[i][j] != 0) {
                if (!has_rel) { printf("  relations:\n"); has_rel = true; }
                printf("    %s -> %s (pub/sub)\n",
                       dm->topology.nodes[i].name, dm->topology.nodes[j].name);
            }
        }
    }
    printf("\n");
    pthread_mutex_unlock(&dm->topo_mutex);
}

/* ══════════════════════════════════════════════════════════ */
/* 依赖等待 / 自动 IPC                                        */
/* ══════════════════════════════════════════════════════════ */

int discovery_wait_for_deps(DiscoveryManager* dm, const char** deps,
                            int dep_count, uint32_t timeout_ms) {
    if (!dm || !deps || dep_count <= 0) return 0;

    uint64_t deadline = clock_now_us() / 1000ULL + timeout_ms;

    while (clock_now_us() / 1000ULL < deadline) {
        int found = 0;
        pthread_mutex_lock(&dm->topo_mutex);
        for (int d = 0; d < dep_count; d++) {
            for (uint32_t i = 0; i < dm->topology.node_count; i++) {
                if (strcmp(dm->topology.nodes[i].name, deps[d]) == 0 &&
                    dm->topology.nodes[i].alive) {
                    found++;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&dm->topo_mutex);

        if (found >= dep_count) {
            printf("[discovery:%s] all %d dependencies online\n", dm->my_name, dep_count);
            return 0;
        }

        usleep(500000); /* 500ms poll */
    }

    fprintf(stderr, "[discovery:%s] timeout waiting for %d dependencies\n",
            dm->my_name, dep_count);
    return ERR_INVALID_PARAM;
}

int discovery_create_ipc_channels(DiscoveryManager* dm, uint32_t max_depth) {
    if (!dm) return ERR_INVALID_PARAM;
    int created = 0;

    pthread_mutex_lock(&dm->topo_mutex);

    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        for (uint32_t j = 0; j < dm->topology.node_count; j++) {
            if (i == j) continue;
            if (!(dm->topology.relation[i][j] & 0x01)) continue;

            /* Node i publishes to node j — create IPC channel */
            NodeInfo* pub = &dm->topology.nodes[i];
            NodeInfo* sub = &dm->topology.nodes[j];

            /* Find the matching topic */
            for (uint32_t ai = 0; ai < pub->topic_count; ai++) {
                for (uint32_t aj = 0; aj < sub->topic_count; aj++) {
                    if (strcmp(pub->topics[ai].topic, sub->topics[aj].topic) != 0)
                        continue;

                    /* Create channel name: <topic>/<pub>_to_<sub> */
                    char ch_name[256];
                    snprintf(ch_name, sizeof(ch_name), "%s_%s_to_%s",
                             pub->topics[ai].topic, pub->name, sub->name);

                    /* Determine our role: publisher, subscriber, or both */
                    IpcRole role;
                    bool we_are_pub = (strcmp(pub->name, dm->my_name) == 0);
                    bool we_are_sub = (strcmp(sub->name, dm->my_name) == 0);

                    /* Create channel on our side only */
                    if (we_are_pub) {
                        role = IPC_ROLE_PUBLISHER;
                    } else if (we_are_sub) {
                        role = IPC_ROLE_SUBSCRIBER;
                    } else {
                        continue; /* Not our channel to create */
                    }

                    IpcChannel* ch = ipc_channel_open(ch_name, role, (uint32_t)max_depth);
                    if (ch) {
                        printf("[discovery:%s] opened IPC channel '%s' for %s (role=%s)\n",
                               dm->my_name, ch_name, pub->topics[ai].topic,
                               (role == IPC_ROLE_PUBLISHER) ? "pub" : "sub");
                        created++;
                        ipc_channel_start(ch);
                    }
                }
            }
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);

    printf("[discovery:%s] auto-created %d IPC channels\n", dm->my_name, created);
    return created;
}

uint64_t discovery_rejected_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->rejected_packets);
}

uint64_t discovery_rate_limited_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->rate_limited_packets);
}

int discovery_find_publishers(const TopologyGraph* g, const char* topic,
                              const NodeInfo** out, int max) {
    if (!g || !topic || !out || max <= 0) return 0;
    int count = 0;

    for (uint32_t i = 0; i < g->node_count && count < max; i++) {
        const NodeInfo* n = &g->nodes[i];
        if (!n->alive) continue;
        for (uint32_t j = 0; j < n->topic_count; j++) {
            if (strcmp(n->topics[j].topic, topic) == 0 &&
                (n->topics[j].capabilities & CAP_PUBLISHER)) {
                out[count++] = n;
                break;
            }
        }
    }
    return count;
}
