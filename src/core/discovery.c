/**
 * discovery.c — UDP 组播服务发现实现 (FlowEngine Phase 3)
 */

#include "discovery.h"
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

    /* 回调 */
    TopologyChangeCallback change_cb;
    void*                  change_user_data;
};

/* ══════════════════════════════════════════════════════════ */
/* 序列化/反序列化 Beacon                                      */
/* ══════════════════════════════════════════════════════════ */

static int serialize_beacon(uint8_t* buf, size_t buf_size,
                            uint8_t msg_type, DiscoveryManager* dm) {
    if (buf_size < 64) return ERR_INVALID_PARAM;
    size_t off = 0;

    uint32_t magic = DISC_MAGIC;
    memcpy(buf + off, &magic, 4); off += 4;
    buf[off++] = DISC_VERSION;
    buf[off++] = msg_type;
    memcpy(buf + off, dm->my_name, DISC_NODE_NAME_LEN); off += DISC_NODE_NAME_LEN;
    memcpy(buf + off, &dm->my_pid, 4); off += 4;
    buf[off++] = dm->my_capabilities;

    /* Topic count + topics: snapshot under topo_mutex (⑯ R12).
     * my_topics/my_topic_count are mutated by advertise/unadvertise
     * under topo_mutex; beacon/recv threads serialize concurrently,
     * so an unlocked read races the append/memmove and can emit a
     * torn topic. Snapshot first, serialize from the copy; no caller
     * holds topo_mutex here, and stop_mutex is taken only after the
     * snapshot lock is released (no lock nesting). */
    TopicAdvert topics_snapshot[DISC_MAX_TOPICS_PER_NODE];
    pthread_mutex_lock(&dm->topo_mutex);
    uint32_t topic_count = dm->my_topic_count;
    if (topic_count > DISC_MAX_TOPICS_PER_NODE)
        topic_count = DISC_MAX_TOPICS_PER_NODE;
    memcpy(topics_snapshot, dm->my_topics,
           topic_count * sizeof(TopicAdvert));
    pthread_mutex_unlock(&dm->topo_mutex);

    uint16_t tcount = (uint16_t)topic_count;
    memcpy(buf + off, &tcount, 2); off += 2;
    for (uint16_t i = 0; i < tcount; i++) {
        if (off + sizeof(TopicAdvert) > buf_size) break;
        memcpy(buf + off, &topics_snapshot[i], sizeof(TopicAdvert));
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

static int deserialize_beacon(const uint8_t* buf, size_t len,
                              uint8_t* msg_type, NodeInfo* node) {
    if (len < 55) return ERR_INVALID_PARAM;

    uint32_t magic;
    memcpy(&magic, buf, 4);
    if (magic != DISC_MAGIC) return ERR_INVALID_PARAM;

    size_t off = 4;
    uint8_t ver = buf[off++];
    (void)ver;
    *msg_type = buf[off++];

    memset(node, 0, sizeof(*node));
    memcpy(node->name, buf + off, DISC_NODE_NAME_LEN);
    node->name[DISC_NODE_NAME_LEN - 1] = '\0';
    off += DISC_NODE_NAME_LEN;

    memcpy(&node->pid, buf + off, 4); off += 4;
    node->capabilities = buf[off++];

    if (off + 2 > len) return ERR_INVALID_PARAM;
    uint16_t tcount;
    memcpy(&tcount, buf + off, 2); off += 2;
    if (tcount > DISC_MAX_TOPICS_PER_NODE) tcount = DISC_MAX_TOPICS_PER_NODE;

    /* Validate topic data and CRC fit within packet before copying */
    if (off + tcount * sizeof(TopicAdvert) + 4 > len) return ERR_INVALID_PARAM;

    node->topic_count = tcount;
    for (uint16_t i = 0; i < tcount; i++) {
        memcpy(&node->topics[i], buf + off, sizeof(TopicAdvert));
        off += sizeof(TopicAdvert);
    }

    memcpy(&node->ipv4_address, buf + off, 4); off += 4;
    uint16_t wire_port;
    memcpy(&wire_port, buf + off, 2); off += 2;
    node->unicast_port = ntohs(wire_port);

    /* Verify CRC32 (covers everything after the 4-byte magic) */
    uint32_t received_crc;
    memcpy(&received_crc, buf + off, 4);
    uint32_t computed_crc = crc32(buf + 4, off - 4);
    if (received_crc != computed_crc) {
        /* Corrupt or truncated packet — silently discard to avoid ghost nodes */
        return ERR_INVALID_PARAM;
    }

    node->alive = true;
    return 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 拓扑更新                                                   */
/* ══════════════════════════════════════════════════════════ */

static void topology_update(DiscoveryManager* dm, const NodeInfo* node,
                            bool* is_new) {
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
            return;
        }
        idx = (int)dm->topology.node_count++;
        *is_new = true;
    }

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
}

/* ══════════════════════════════════════════════════════════ */
/* 超时检测                                                   */
/* ══════════════════════════════════════════════════════════ */

static void check_timeouts(DiscoveryManager* dm) {
    uint64_t now = clock_now_us() / 1000ULL;
    pthread_mutex_lock(&dm->topo_mutex);

    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        if (n->alive && (now - n->last_heartbeat_us) > DISC_NODE_TIMEOUT_MS) {
            n->alive = false;
            printf("[discovery:%s] node '%s' (pid=%u) timed out\n",
                   dm->my_name, n->name, n->pid);
            if (dm->change_cb) {
                pthread_mutex_unlock(&dm->topo_mutex);
                dm->change_cb(&dm->topology, n, false, dm->change_user_data);
                pthread_mutex_lock(&dm->topo_mutex);
            }
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);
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

static void* recv_thread_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;
    uint8_t buf[DISC_BEACON_MAX_SIZE];
    struct sockaddr_in from_addr;
    socklen_t from_len = sizeof(from_addr);

    while (dm->running) {
        ssize_t n = recvfrom(dm->sock_fd, buf, sizeof(buf), MSG_DONTWAIT,
                             (struct sockaddr*)&from_addr, &from_len);
        if (n <= 0) {
            usleep(100000); /* 100ms poll */
            continue;
        }

        uint8_t msg_type;
        NodeInfo node;
        if (deserialize_beacon(buf, (size_t)n, &msg_type, &node) != 0) continue;

        /* Skip our own messages */
        if (strcmp(node.name, dm->my_name) == 0 && node.pid == dm->my_pid) continue;

        /* Fill in source IP */
        node.ipv4_address = from_addr.sin_addr.s_addr;

        switch (msg_type) {
            case DISC_MSG_HELLO: {
                bool is_new = false;
                topology_update(dm, &node, &is_new);
                printf("[discovery:%s] discovered '%s' (pid=%u, caps=0x%02x, %u topics)\n",
                       dm->my_name, node.name, node.pid,
                       node.capabilities, node.topic_count);
                if (dm->change_cb)
                    dm->change_cb(&dm->topology, &node, true, dm->change_user_data);

                /* 收到新节点 HELLO 时立即回发心跳信标，使双方瞬间完成双向拓扑发现 */
                int rlen = serialize_beacon(buf, sizeof(buf), DISC_MSG_HEARTBEAT, dm);
                if (rlen > 0) {
                    sendto(dm->sock_fd, buf, (size_t)rlen, 0,
                           (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));
                }
                break;
            }
            case DISC_MSG_HEARTBEAT: {
                bool is_new = false;
                topology_update(dm, &node, &is_new);
                break;
            }
            case DISC_MSG_GOODBYE: {
                pthread_mutex_lock(&dm->topo_mutex);
                for (uint32_t i = 0; i < dm->topology.node_count; i++) {
                    if (strcmp(dm->topology.nodes[i].name, node.name) == 0) {
                        dm->topology.nodes[i].alive = false;
                        printf("[discovery:%s] '%s' left gracefully\n",
                               dm->my_name, node.name);
                        if (dm->change_cb)
                            dm->change_cb(&dm->topology, &node, false, dm->change_user_data);
                        break;
                    }
                }
                pthread_mutex_unlock(&dm->topo_mutex);
                break;
            }
            case DISC_MSG_QUERY: {
                /* Respond with our HELLO to the unicast address */
                int rlen = serialize_beacon(buf, sizeof(buf), DISC_MSG_HELLO, dm);
                if (rlen > 0) {
                    sendto(dm->sock_fd, buf, (size_t)rlen, 0,
                           (const struct sockaddr*)&from_addr, sizeof(from_addr));
                }
                break;
            }
        }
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
    if (!dm || !topic) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&dm->topo_mutex);
    /* Capacity check inside the lock, same critical section as the
     * append (⑯ R12): the check used to run unlocked, so concurrent
     * advertisers racing for the last slot could all pass it and
     * write my_topics[DISC_MAX_TOPICS_PER_NODE] out of bounds,
     * corrupting my_topic_count/topology (segfault reproduced).
     * Exactly one racer wins the last slot; the rest get an error. */
    if (dm->my_topic_count >= DISC_MAX_TOPICS_PER_NODE) {
        pthread_mutex_unlock(&dm->topo_mutex);
        return ERR_INVALID_PARAM;
    }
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

int discovery_count_advertised(DiscoveryManager* dm, const char* topic) {
    if (!dm || !topic) return -1;
    int count = 0;
    pthread_mutex_lock(&dm->topo_mutex);
    for (uint32_t i = 0; i < dm->my_topic_count; i++)
        if (strcmp(dm->my_topics[i].topic, topic) == 0) count++;
    pthread_mutex_unlock(&dm->topo_mutex);
    return count;
}

int discovery_unadvertise_matching(DiscoveryManager* dm, const char* topic,
                                   uint32_t type_id, double frequency_hz) {
    if (!dm || !topic) return -1;
    int rc = -1;
    pthread_mutex_lock(&dm->topo_mutex);
    /* 从尾部找：本世新增条目 append 在尾部，既有同名条目在前，
     * 删最后一条匹配不误删既有声明（⑯ R11）。 */
    for (uint32_t i = dm->my_topic_count; i-- > 0;) {
        if (strcmp(dm->my_topics[i].topic, topic) == 0 &&
            dm->my_topics[i].type_id == type_id &&
            dm->my_topics[i].frequency_hz == frequency_hz) {
            if (i < dm->my_topic_count - 1) {
                memmove(&dm->my_topics[i], &dm->my_topics[i + 1],
                        (dm->my_topic_count - i - 1) * sizeof(TopicAdvert));
            }
            dm->my_topic_count--;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&dm->topo_mutex);
    return rc;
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
    dm->change_cb        = cb;
    dm->change_user_data = user_data;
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
