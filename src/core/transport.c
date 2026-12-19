/**
 * transport.c — 统一传输抽象层实现
 *
 * 路由策略:
 *   AUTO:  同进程→bus, 同机跨进程→SHM IPC, 跨机→TCP
 *   LOCAL: 仅 bus
 *   IPC:   仅 SHM
 *   REMOTE: 仅 TCP
 *
 * 设计: 对每个订阅的 topic，追踪"发布者在哪"，自动选择最优传输方式。
 */

#include "transport.h"
#include "error_codes.h"
#include "logger.h"
#include "serializer.h"  /* A-F4: serializer_lookup_type + serializer_check_compat */
#include "fault_inject.h" /* L3-P2: 故障注入单点收口（见 include/fault_inject.h） */
#include "clock_service.h"
#include <stdlib.h>  /* getenv */
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* ── Topic 路由条目 ──────────────────────────────────────── */

#define TRANSPORT_MAX_TOPICS 128
#define TRANSPORT_DEFAULT_IPC_DEPTH 32u

typedef struct {
    char        topic[MSG_BUS_MAX_TOPIC_LEN];
    RouteType   route;           /**< 当前路由方式 */
    bool        is_publisher;    /**< 本节点是发布者 */
    bool        is_subscriber;   /**< 本节点是订阅者 */

    /* 本地订阅 */
    MessageCallback  local_cb;
    void*            local_user_data;

    /* 预留中订阅数（⑭ R9）：新建条目在 bus 订阅成立前先占槽，
     * >0 表示有订阅正在 bus 上成立途中。条目 topic 为空串表示
     * 预留已释放的空槽，可被 find_or_create_route 复用。 */
    int              pending_subscribes;

    /* IPC 通道（跨进程同机） */
    IpcChannel*      ipc_channel;
    void*            ipc_relay_ctx;  /* IpcRelayCtx*, freed on unsubscribe/destroy */
    bool             ipc_fallback;   /* IPC unavailable, degraded to local bus (visible in stats) */

    /* 远端连接（跨机） */
    bool             remote_bridged;
    int              subscriber_count;    /* 本 topic 订阅登记数 */
    bool             inbound_allow_held;  /* 订阅登记的入站 allow 在册 */
} TopicRoute;

/* ── Transport 内部结构 ──────────────────────────────────── */

struct Transport {
    MessageBus*        bus;
    DiscoveryManager*  discovery;
    TransportPolicy    policy;
    NetworkTransport*  net_transport;    /**< TCP 传输层 */
    bool               running;
    atomic_uint_fast64_t ipc_published;
    atomic_uint_fast64_t ipc_delivered;
    atomic_uint_fast64_t ipc_dropped_incompat;  /* A-F4: schema_hash 双判拒收计数 */

    /* Topic 路由表 */
    TopicRoute         routes[TRANSPORT_MAX_TOPICS];
    int                route_count;
    pthread_mutex_t    mutex;

    /* Fallback IPC retry thread (R3 general): routes that fell
     * back to local bus because the publisher segment was absent
     * at subscribe time are retried periodically until the IPC
     * channel opens; fallback is a visible degraded state
     * (stats), not a permanent silent downgrade. */
    pthread_t          ipc_retry_thread;
    _Atomic int        ipc_retry_running;
};

static void* transport_ipc_retry_fn(void* arg);

/* ── 内部辅助 ────────────────────────────────────────────── */

/* topic 身份域（⑭ R10）：与 message_bus 契约同口径，topic 必须
 * 非空且至多 MSG_BUS_MAX_TOPIC_LEN-1 字节。空 topic 与 route 表
 * 空槽标记（topic[0]=='\0'，R9 预留释放）不可区分，会被下一
 * topic 复用覆盖登记；超长 topic 在 route/bus 里截断存储、却按
 * 全名 strcmp 查找，同一 topic 重复订阅建多条 route 吃满表、
 * publish/unsubscribe/route_type 永远匹配不上，且仅尾部不同的
 * 两个 topic 在 bus 层碰撞误投。transport 全部公开入口在任何
 * 副作用（route 预留、bus 订阅/发布、discovery 广播）之前统一
 * 拒绝，不做截断别名。publish 侧 "*" 是订阅通配符、不是可发布
 * topic，同口径拒绝（①b 契约）。 */
static bool transport_topic_is_valid(const char* topic) {
    if (!topic) return false;
    size_t len = strnlen(topic, MSG_BUS_MAX_TOPIC_LEN);
    return len > 0 && len < MSG_BUS_MAX_TOPIC_LEN;
}

static bool transport_publish_topic_is_valid(const char* topic) {
    return transport_topic_is_valid(topic) && strcmp(topic, "*") != 0;
}

static TopicRoute* find_route(Transport* t, const char* topic) {
    if (!transport_topic_is_valid(topic)) return NULL;
    for (int i = 0; i < t->route_count; i++) {
        if (t->routes[i].topic[0] != '\0' &&
            strcmp(t->routes[i].topic, topic) == 0)
            return &t->routes[i];
    }
    return NULL;
}

static TopicRoute* find_or_create_route(Transport* t, const char* topic) {
    if (!transport_topic_is_valid(topic)) return NULL;
    TopicRoute* r = find_route(t, topic);
    if (r) return r;
    /* 复用预留释放留下的空槽（⑭ R9），不让失败订阅永久吃容量。 */
    for (int i = 0; i < t->route_count; i++) {
        if (t->routes[i].topic[0] == '\0') {
            r = &t->routes[i];
            memset(r, 0, sizeof(*r));
            snprintf(r->topic, MSG_BUS_MAX_TOPIC_LEN, "%s", topic);
            return r;
        }
    }
    if (t->route_count >= TRANSPORT_MAX_TOPICS) {
        LOG_ERROR("transport", "route table full (%d); dropping topic '%s'",
                  TRANSPORT_MAX_TOPICS, topic);
        return NULL;
    }
    r = &t->routes[t->route_count++];
    memset(r, 0, sizeof(*r));
    snprintf(r->topic, MSG_BUS_MAX_TOPIC_LEN, "%s", topic);
    return r;
}

/* 释放一次订阅预留（调用方持 t->mutex）。预留归零且条目从未
 * 成立（无订阅者/发布者/IPC 通道登记）时整槽清成空槽待复用；
 * 已成立条目原样保留——并发同 topic 另一订阅已成功或 advertise
 * 已登记时，失败者不得把别人的条目拆掉。 */
static void release_route_reservation(TopicRoute* r) {
    if (r->pending_subscribes > 0) r->pending_subscribes--;
    if (r->pending_subscribes == 0 && !r->is_subscriber &&
        !r->is_publisher && !r->ipc_channel && !r->local_cb) {
        memset(r, 0, sizeof(*r));
    }
}

/* IPC capacity is set by the publisher.  Use the topic's configured depth
 * when available so the cross-process ring has the same backpressure window
 * as the local bus; preserve the historical depth of 32 when QoS is absent. */
static uint32_t ipc_depth_for_topic(Transport* t, const char* topic) {
    TopicStats stats;
    if (message_bus_get_topic_stats(t->bus, topic, &stats) == 0 &&
        stats.qos.depth > 0)
        return stats.qos.depth;
    return TRANSPORT_DEFAULT_IPC_DEPTH;
}

/**
 * 根据 discovery 拓扑判断发布者在哪，选择最优路由。
 */
/* ── IPC 通道名称（topic 中 '/' 替换为 '_'）─────────────── */
static void topic_to_ipc_name(const char* topic, char* out, size_t out_sz) {
    snprintf(out, out_sz, "flow_%s", topic);
    for (char* p = out; *p; p++) {
        if (*p == '/' || *p == ' ') *p = '_';
    }
}

static RouteType determine_route(Transport* t, const char* topic) {
    if (t->policy == TRANSPORT_LOCAL)  return ROUTE_LOCAL;
    if (t->policy == TRANSPORT_IPC)    return ROUTE_IPC;
    if (t->policy == TRANSPORT_REMOTE) return ROUTE_REMOTE;

    /* AUTO: 查询 discovery 拓扑 */
    if (!t->discovery) return ROUTE_LOCAL;

    TopologyGraph g;
    if (discovery_copy_topology(t->discovery, &g) != 0) return ROUTE_LOCAL;

    /* 查找发布此 topic 的其他节点 */
    bool has_remote = false;
    for (uint32_t i = 0; i < g.node_count; i++) {
        const NodeInfo* n = &g.nodes[i];
        if (!n->alive) continue;
        for (uint32_t j = 0; j < n->topic_count; j++) {
            if (strcmp(n->topics[j].topic, topic) == 0 &&
                (n->topics[j].capabilities & CAP_PUBLISHER)) {
                /* 检查是否远程 */
                uint32_t ip_host = ntohl(n->ipv4_address);
                if (ip_host != 0 && (ip_host >> 24) != 127) {
                    has_remote = true;
                }
            }
        }
    }

    return has_remote ? ROUTE_REMOTE : ROUTE_LOCAL;
}

/* ── 发布回调（用于 IPC 和 TCP 转发）─────────────────────── */

/* 本地总线发布总是执行，IPC/TCP 转发按需 */

/* ══════════════════════════════════════════════════════════ */
/* 公开 API                                                    */
/* ══════════════════════════════════════════════════════════ */

Transport* transport_create(MessageBus* bus, DiscoveryManager* discovery,
                            TransportPolicy policy) {
    Transport* t = (Transport*)calloc(1, sizeof(Transport));
    if (!t) return NULL;

    t->bus       = bus;
    t->discovery = discovery;
    t->policy    = policy;
    atomic_init(&t->ipc_published, 0);
    atomic_init(&t->ipc_delivered, 0);
    atomic_init(&t->ipc_dropped_incompat, 0);
    atomic_init(&t->ipc_retry_running, 1);
    pthread_mutex_init(&t->mutex, NULL);
    if (pthread_create(&t->ipc_retry_thread, NULL,
                       transport_ipc_retry_fn, t) != 0) {
        atomic_store(&t->ipc_retry_running, 0);
        LOG_WARN("transport", "IPC fallback retry thread failed to start; "
                              "fallback routes will not self-heal");
    }

    if (!discovery && policy != TRANSPORT_LOCAL) {
        /* 声明与行为对齐（R2）：discovery=NULL 时不创建 TCP
         * 传输层、不打开入站监听。旧实现日志称回退 LOCAL，
         * 实际 net_transport 照常 listen 接受入站。AUTO 退化
         * 纯本地，REMOTE 在 start 显式失败。 */
        LOG_WARN("transport",
                 "policy=%d but discovery=NULL: no TCP transport, "
                 "no inbound listen (AUTO=local only, REMOTE=start fails)",
                 (int)policy);
    }

    /* 如果是 REMOTE 或 AUTO 模式且有 discovery，创建 TCP 传输层。
     * bind 默认收紧 loopback（④ 入站契约）：跨机部署显式设置
     * FLOW_NET_BIND_ADDR=<网卡IP|0.0.0.0>，不再默认全网卡暴露
     * 无认证 TCP 入站面。 */
    if (discovery &&
        (policy == TRANSPORT_REMOTE || policy == TRANSPORT_AUTO)) {
        const char* bind_addr = getenv("FLOW_NET_BIND_ADDR");
        t->net_transport = net_transport_create(
            (bind_addr && bind_addr[0]) ? bind_addr : "127.0.0.1",
            0, bus, discovery);
        if (!t->net_transport) {
            LOG_ERROR("transport",
                      "net_transport_create failed (bind=%s); "
                      "transport_start will fail explicitly",
                      bind_addr ? bind_addr : "127.0.0.1");
        }
    }

    LOG_INFO("transport", "created (policy=%d, bus=%p, discovery=%p)",
             (int)policy, (void*)bus, (void*)discovery);
    return t;
}

void transport_destroy(Transport* t) {
    if (!t) return;
    if (t->running) transport_stop(t);
    /* Stop the fallback retry thread before closing channels so
     * it cannot adopt a fresh channel into a dying transport. */
    if (atomic_exchange(&t->ipc_retry_running, 0) != 0)
        pthread_join(t->ipc_retry_thread, NULL);

    /* 关闭所有 IPC 通道 */
    for (int i = 0; i < t->route_count; i++) {
        if (t->routes[i].ipc_channel) {
            ipc_channel_close(t->routes[i].ipc_channel);
        }
        free(t->routes[i].ipc_relay_ctx);
        t->routes[i].ipc_relay_ctx = NULL;
    }

    if (t->net_transport) {
        net_transport_destroy(t->net_transport);
    }

    pthread_mutex_destroy(&t->mutex);
    free(t);
    LOG_INFO("transport", "destroyed");
}

int transport_start(Transport* t) {
    if (!t || t->running) return ERR_INVALID_PARAM;

    /* 启动 TCP 传输层：失败显式返回，不再吞掉恒报成功。
     * REMOTE/AUTO 策略下 net_transport 缺失（创建失败/平台
     * 不支持）同样是启动失败，不是静默降级。 */
    if (t->policy == TRANSPORT_REMOTE || t->policy == TRANSPORT_AUTO) {
        if (!t->net_transport) {
            if (t->policy == TRANSPORT_AUTO && !t->discovery) {
                LOG_WARN("transport",
                         "AUTO without discovery: starting local-only, "
                         "TCP inbound not listening");
            } else {
                LOG_ERROR("transport",
                          "policy=%d requires TCP transport but it is unavailable",
                          (int)t->policy);
                return ERR_IO;
            }
        } else {
        if (net_transport_start(t->net_transport) != 0) {
            LOG_ERROR("transport", "net_transport_start failed");
            return ERR_IO;
        }
        }
    }
    t->running = true;

    /* 自动创建 IPC 通道（根据 discovery 拓扑） */
    if (t->discovery && (t->policy == TRANSPORT_AUTO || t->policy == TRANSPORT_IPC)) {
        int created = discovery_create_ipc_channels(t->discovery, 32);
        LOG_INFO("transport", "auto-created %d IPC channels", created);
    }

    LOG_INFO("transport", "started (routes=%d)", t->route_count);
    return 0;
}

void transport_stop(Transport* t) {
    if (!t || !t->running) return;
    t->running = false;

    if (t->net_transport) {
        net_transport_stop(t->net_transport);
    }
    LOG_INFO("transport", "stopped");
}

int transport_advertise(Transport* t, const char* topic, uint32_t type_id) {
    if (!t || !transport_publish_topic_is_valid(topic))
        return ERR_INVALID_PARAM;

    pthread_mutex_lock(&t->mutex);
    TopicRoute* r = find_or_create_route(t, topic);
    if (!r) { pthread_mutex_unlock(&t->mutex); return ERR_INVALID_PARAM; }
    r->is_publisher = true;
    r->route = determine_route(t, topic);

    /* IPC policy: create publisher channel so cross-process subscribers can read */
    if (t->policy == TRANSPORT_IPC && !r->ipc_channel) {
        char ch_name[256];
        topic_to_ipc_name(topic, ch_name, sizeof(ch_name));
        uint32_t depth = ipc_depth_for_topic(t, topic);
        r->ipc_channel = ipc_channel_open(ch_name, IPC_ROLE_PUBLISHER, depth);
        if (r->ipc_channel) {
            r->route = ROUTE_IPC;
        } else {
            LOG_ERROR("transport", "failed to create IPC channel '%s' (depth=%u)",
                      ch_name, depth);
            pthread_mutex_unlock(&t->mutex);
            return ERR_IO;
        }
    }
    pthread_mutex_unlock(&t->mutex);

    /* Advertise via discovery */
    if (t->discovery) {
        discovery_advertise(t->discovery, topic, type_id, CAP_PUBLISHER, 0);
    }

    /* A publisher owns the outbound TCP bridge. AUTO cannot know whether a
     * remote subscriber will appear after this advertisement, so bridge its
     * advertised topics too; receivers still deliver only to local subscribers. */
    if (t->net_transport &&
        (t->policy == TRANSPORT_REMOTE || t->policy == TRANSPORT_AUTO) &&
        !r->remote_bridged) {
        if (net_transport_bridge_topic(t->net_transport, topic) == 0)
            r->remote_bridged = true;
    }

    LOG_INFO("transport", "advertise '%s' (route=%d, type_id=0x%08x)",
             topic, (int)r->route, type_id);
    return 0;
}

int transport_publish(Transport* t, const char* topic,
                      const void* data, uint32_t size) {
    if (!t || !transport_publish_topic_is_valid(topic))
        return ERR_INVALID_PARAM;

    /* ── L3-P2 故障注入（单点收口）─────────────────────────────
     * 全仓每个节点的发布都经由本函数（含 publish_loaned 的转发路径），
     * 故此处一处判定即覆盖全部 topic，无需逐节点埋点。
     * 未启用注入时 fault_inject_should_drop 只做一次 bool 读即返回。 */
    if (fault_inject_should_drop(topic, clock_now_us())) {
        return ERR_OK;   /* 静默丢弃：对发布方而言"发布成功"，故障由下游超时暴露 */
    }

    /* Always publish to local bus first */
    int ret = message_bus_publish(t->bus, topic, "transport", data, size);

    /* If we have an IPC publisher channel, also push to shared memory */
    int route_ret = 0;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (strcmp(t->routes[i].topic, topic) == 0) {
            if (t->routes[i].ipc_channel && t->routes[i].is_publisher) {
                route_ret = ipc_channel_publish(t->routes[i].ipc_channel, topic,
                                                "transport", data, size);
                if (route_ret == 0)
                    atomic_fetch_add(&t->ipc_published, 1);
            }
            break;
        }
    }
    pthread_mutex_unlock(&t->mutex);

    return ret != 0 ? ret : route_ret;
}

int transport_publish_loaned(Transport* t, const char* topic,
                             void* data, uint32_t size,
                             void (*release_fn)(void*, void*),
                             void* release_user_data) {
    /* 身份域拒绝不释放借用缓冲：失败时所有权仍归调用方（头文件契约）。 */
    if (!t || !transport_publish_topic_is_valid(topic) || !data ||
        size == 0 || !release_fn)
        return ERR_INVALID_PARAM;

    /* L3-P2：注入判定必须**早于**此处的 ROUTE_LOCAL 快路径 —— 后者直接走
     * message_bus_publish_loaned，不经过 transport_publish，会绕过注入点。
     * 丢弃时仍要调用 release_fn 归还借用缓冲，否则调用方的缓冲池泄漏。 */
    if (fault_inject_should_drop(topic, clock_now_us())) {
        release_fn(data, release_user_data);
        return ERR_OK;
    }

    if (transport_route_type(t, topic) == ROUTE_LOCAL) {
        return message_bus_publish_loaned(t->bus, topic, "transport", data, size,
                                          release_fn, release_user_data);
    }

    int ret = transport_publish(t, topic, data, size);
    if (ret == 0) release_fn(data, release_user_data);
    return ret;
}

int transport_loan_begin(Transport* t, uint32_t size, TransportLoan* out_loan) {
    if (!t || !t->bus || !out_loan || size == 0) return ERR_INVALID_PARAM;
    memset(out_loan, 0, sizeof(*out_loan));
    int rc = message_bus_loan_begin(t->bus, size, &out_loan->ref, &out_loan->ptr);
    if (rc != 0) return rc;
    out_loan->capacity = size;
    out_loan->valid = true;
    return 0;
}

int transport_loan_commit(Transport* t, const char* topic, const char* type_name,
                          TransportLoan* loan, uint32_t actual_size) {
    if (!t || !t->bus || !transport_publish_topic_is_valid(topic) ||
        !loan || !loan->valid ||
        actual_size == 0 || actual_size > loan->capacity) {
        return ERR_INVALID_PARAM;
    }
    if (fault_inject_should_drop(topic, clock_now_us())) {
        /* 注入丢弃是设计内重复路径：必须销账，否则累计 4096 次
         * 丢弃后 loan 注册表永久占满、loan_begin 恒 ERR_OVERFLOW。 */
        message_bus_loan_abort(t->bus, &loan->ref);
        loan->valid = false;
        loan->ptr = NULL;
        return ERR_OK;
    }
    int ret = message_bus_loan_commit(t->bus, topic, "transport", type_name,
                                      &loan->ref, loan->ptr, actual_size);
    int route_ret = 0;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (strcmp(t->routes[i].topic, topic) == 0) {
            if (t->routes[i].ipc_channel && t->routes[i].is_publisher) {
                route_ret = ipc_channel_publish(t->routes[i].ipc_channel, topic,
                                                "transport", loan->ptr, actual_size);
                if (route_ret == 0)
                    atomic_fetch_add(&t->ipc_published, 1);
            }
            break;
        }
    }
    pthread_mutex_unlock(&t->mutex);
    if (ret != 0) {
        /* commit 失败后本层放弃该 loan（valid=false 不再重试）：
         * 销账释放注册表槽位。终态失败 bus 侧已销账，此时 abort
         * 返回 ERR_NOT_FOUND 属预期，忽略。QoS 溢出等高频失败
         * 不销账同样会慢性占满 4096 槽。 */
        message_bus_loan_abort(t->bus, &loan->ref);
    }
    loan->valid = false;
    loan->ptr = NULL;
    return ret != 0 ? ret : route_ret;
}

void transport_loan_abort(Transport* t, TransportLoan* loan) {
    if (!loan) return;
    if (loan->valid && t && t->bus)
        message_bus_loan_abort(t->bus, &loan->ref);
    loan->valid = false;
    loan->ptr = NULL;
}

/* ── IPC → 本地 bus 中继（relay）──────────────────────── */
/* IPC 订阅者方收到消息后，重新发布到本地 bus，这样:
 * 1) choreo 调度触发器正常运作（它监听的是本地 bus）
 * 2) 所有已经通过 message_bus_subscribe 注册的回调自动被调用
 * 因此在 ipc_channel_subscribe 中不需要直接传入用户回调 */
typedef struct {
    MessageBus* bus;
    Transport* transport;
} IpcRelayCtx;

static void ipc_to_bus_relay(const Message* msg, void* user_data) {
    IpcRelayCtx* ctx = (IpcRelayCtx*)user_data;

    /* ── A-F4: schema_hash 双判（incompat 隔离）─────────────────────────
     * IPC 远端推送的 msg 若带 type_id 且本端注册表里能找到同 type_id，
     * 用 serializer_check_compat 按 schema_hash + schema_version 判别。
     * SCHEMA_INCOMPATIBLE → log warn + 跳过投递（不 abort 整条链路）。
     * SCHEMA_COMPATIBLE / IDENTICAL → 放行（旧 wire 仅 version 缺 hash，退化 IDENTICAL）。
     * type_id == 0 → 旧 wire 不做判别，直接放行。 */
    if (msg && msg->type_id != 0) {
        const TypeRegistryEntry* entry = serializer_lookup_type(msg->type_id);
        if (entry) {
            SchemaCompat compat = serializer_check_compat(entry->type_name,
                                                            msg->schema_version,
                                                            msg->schema_hash);
            if (compat == SCHEMA_INCOMPATIBLE) {
                atomic_fetch_add(&ctx->transport->ipc_dropped_incompat, 1);
                LOG_WARN("transport",
                         "ipc_to_bus_relay: drop '%s' (type=%s id=0x%08x): "
                         "their_hash=0x%08x ver=%u vs local hash=0x%08x ver=%u (INCOMPATIBLE)",
                         msg->topic, entry->type_name, msg->type_id,
                         msg->schema_hash, msg->schema_version,
                         entry->schema_hash, entry->schema_version);
                return;
            }
        }
        /* entry == NULL：type_id 在本端未注册（罕见），放行保持兼容 */
    }

    atomic_fetch_add(&ctx->transport->ipc_delivered, 1);
    const void* payload = message_bus_message_data(msg);
    if (!payload && msg->data_size > 0) return;
    message_bus_publish(ctx->bus, msg->topic, msg->sender, payload, msg->data_size);
}

/* Periodic fallback retry: every 500ms, try once per fallback
 * route to open its IPC subscriber channel. Open is done
 * outside t->mutex; adoption is rechecked under the mutex
 * (route may have unsubscribed or been adopted meanwhile). */
static void* transport_ipc_retry_fn(void* arg) {
    Transport* t = (Transport*)arg;
    while (atomic_load(&t->ipc_retry_running)) {
        for (int i = 0; i < 10 &&
                        atomic_load(&t->ipc_retry_running); i++)
            usleep(50000);
        if (!atomic_load(&t->ipc_retry_running)) break;

        char topics[TRANSPORT_MAX_TOPICS][MSG_BUS_MAX_TOPIC_LEN];
        int n = 0;
        pthread_mutex_lock(&t->mutex);
        for (int i = 0; i < t->route_count; i++) {
            if (t->routes[i].ipc_fallback && t->routes[i].is_subscriber &&
                !t->routes[i].ipc_channel) {
                snprintf(topics[n], MSG_BUS_MAX_TOPIC_LEN, "%s",
                         t->routes[i].topic);
                n++;
            }
        }
        pthread_mutex_unlock(&t->mutex);

        for (int i = 0; i < n &&
                        atomic_load(&t->ipc_retry_running); i++) {
            char ch_name[256];
            topic_to_ipc_name(topics[i], ch_name, sizeof(ch_name));
            IpcChannel* ipc_ch =
                ipc_channel_open(ch_name, IPC_ROLE_SUBSCRIBER, 32);
            if (!ipc_ch) continue;
            IpcRelayCtx* ctx = (IpcRelayCtx*)malloc(sizeof(IpcRelayCtx));
            if (!ctx) {
                ipc_channel_close(ipc_ch);
                continue;
            }
            ctx->bus = t->bus;
            ctx->transport = t;
            ipc_channel_subscribe(ipc_ch, ipc_to_bus_relay, ctx);
            ipc_channel_start(ipc_ch);

            bool adopted = false;
            pthread_mutex_lock(&t->mutex);
            for (int j = 0; j < t->route_count; j++) {
                if (strcmp(t->routes[j].topic, topics[i]) == 0) {
                    if (t->routes[j].ipc_fallback &&
                        t->routes[j].is_subscriber &&
                        !t->routes[j].ipc_channel) {
                        t->routes[j].ipc_channel = ipc_ch;
                        t->routes[j].ipc_relay_ctx = ctx;
                        t->routes[j].ipc_fallback = false;
                        adopted = true;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&t->mutex);
            if (adopted) {
                LOG_INFO("transport",
                         "IPC channel '%s' recovered from fallback",
                         ch_name);
            } else {
                ipc_channel_close(ipc_ch);
                free(ctx);
            }
        }
    }
    return NULL;
}

int transport_subscribe(Transport* t, const char* topic,
                        MessageCallback callback, void* user_data) {
    if (!t || !transport_topic_is_valid(topic) || !callback)
        return ERR_INVALID_PARAM;

    /* 波6语义合并（④ 入站分账 + ⑭ route 预留）：
     * route 预留先于 bus 订阅（⑭ R9）：route 表满在 bus 前失败、
     * 零投递副作用；bus 失败释放预留。bus 成功后才登记
     * subscriber_count/local_cb 与入站 allow（④：非敏感 topic
     * 订阅即入站意图登记 allow，敏感 topic 不自动放行跨机注入；
     * allow 与 held 在 t->mutex 内同步置位，退订不可能插在中间）。 */
    const bool sensitive = net_topic_is_sensitive(topic);
    const bool want_inbound = t->net_transport &&
        (t->policy == TRANSPORT_REMOTE || t->policy == TRANSPORT_AUTO);
    bool allow_failed = false;

    pthread_mutex_lock(&t->mutex);
    const RouteType route_snapshot = determine_route(t, topic);
    TopicRoute* r = find_or_create_route(t, topic);
    if (!r) {
        pthread_mutex_unlock(&t->mutex);
        LOG_ERROR("transport", "subscribe '%s' failed: route table full",
                  topic);
        return ERR_INVALID_PARAM;
    }
    r->pending_subscribes++;
    pthread_mutex_unlock(&t->mutex);

    /* Subscribe to local bus (always, as fallback)。rc 必须传播
     * （⑭ R7）：订阅表满等失败不得吞掉报启动成功。 */
    const int bus_rc = message_bus_subscribe(t->bus, topic, callback,
                                             user_data);
    if (bus_rc != 0) {
        pthread_mutex_lock(&t->mutex);
        release_route_reservation(r);
        pthread_mutex_unlock(&t->mutex);
        LOG_ERROR("transport", "subscribe '%s' failed on local bus rc=%d",
                  topic, bus_rc);
        return bus_rc;
    }

    pthread_mutex_lock(&t->mutex);
    if (r->pending_subscribes > 0) r->pending_subscribes--;
    r->is_subscriber = true;
    r->subscriber_count++;
    r->local_cb = callback;
    r->local_user_data = user_data;
    r->route = route_snapshot;
    if (want_inbound && !sensitive && !r->inbound_allow_held) {
        if (net_transport_allow_inbound_subscription(
                t->net_transport, topic) == 0) {
            r->inbound_allow_held = true;
        } else {
            allow_failed = true;
        }
    }
    pthread_mutex_unlock(&t->mutex);

    if (want_inbound && sensitive) {
        LOG_WARN("transport",
                 "subscribed sensitive topic '%s': remote inbound "
                 "NOT auto-allowed; call transport_allow_remote_inbound "
                 "or set FLOW_NET_ALLOW_INBOUND_TOPICS to enable",
                 topic);
    } else if (allow_failed) {
        LOG_WARN("transport",
                 "allow inbound '%s' failed; remote frames will be rejected",
                 topic);
    }

    /* For IPC policy/routes, set up IPC subscriber.
     * Slow open done outside lock; result written back under lock. */
    if ((t->policy == TRANSPORT_IPC || route_snapshot == ROUTE_IPC)) {
        char ch_name[256];
        topic_to_ipc_name(topic, ch_name, sizeof(ch_name));
        IpcChannel* ipc_ch = NULL;
        /* Retry up to 20 times (2s) waiting for publisher to create the channel */
        for (int attempt = 0; attempt < 20; attempt++) {
            ipc_ch = ipc_channel_open(ch_name, IPC_ROLE_SUBSCRIBER, 32);
            if (ipc_ch) break;
            usleep(100000); /* 100ms */
        }
        if (ipc_ch) {
            IpcRelayCtx* ctx = (IpcRelayCtx*)malloc(sizeof(IpcRelayCtx));
            if (ctx) {
                ctx->bus = t->bus;
                ctx->transport = t;
                ipc_channel_subscribe(ipc_ch, ipc_to_bus_relay, ctx);
                ipc_channel_start(ipc_ch);
            }
            pthread_mutex_lock(&t->mutex);
            if (!r->ipc_channel) {
                r->ipc_channel = ipc_ch;
                r->ipc_relay_ctx = ctx;
                r->ipc_fallback = false;
            } else {
                /* Another thread raced us and already set the channel */
                pthread_mutex_unlock(&t->mutex);
                ipc_channel_close(ipc_ch);
                free(ctx);
                LOG_INFO("transport", "subscribe '%s' (route=%d)", topic, (int)route_snapshot);
                return 0;
            }
            pthread_mutex_unlock(&t->mutex);
        } else {
            /* Visible degradation, not just a log line: stats expose
             * ipc_fallback_channels / ipc_degraded_channels. */
            pthread_mutex_lock(&t->mutex);
            r->ipc_fallback = true;
            pthread_mutex_unlock(&t->mutex);
            LOG_WARN("transport", "IPC channel '%s' not available, falling back to bus (degraded)",
                     ch_name);
        }
    }

    LOG_INFO("transport", "subscribe '%s' (route=%d)", topic, (int)route_snapshot);
    return 0;
}

/* 退订共同尾（波6语义合并）：bus 确认移除后才递减
 * subscriber_count / 回收订阅 allow（④ R3，伪造/重复退订不
 * 动账）；route 单槽只清本订阅者登记（⑭），计数归零才拆
 * IPC 中继与 is_subscriber，尚有其他订阅者时保留通道与 allow。 */
static int transport_unsubscribe_common(Transport* t, const char* topic,
                                        MessageCallback callback,
                                        void* user_data, bool exact) {
    const int rc = exact
        ? message_bus_unsubscribe_ex(t->bus, topic, callback, user_data)
        : message_bus_unsubscribe(t->bus, topic, callback);
    if (rc != 0) {
        LOG_WARN("transport",
                 "unsubscribe '%s': callback not registered, "
                 "subscriber count and inbound allow unchanged", topic);
        return rc;
    }
    bool reclaim_allow = false;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (strcmp(t->routes[i].topic, topic) != 0) continue;
        TopicRoute* r = &t->routes[i];
        if (r->subscriber_count > 0) r->subscriber_count--;
        const bool own = r->local_cb == callback &&
            (!exact || r->local_user_data == user_data);
        if (r->subscriber_count == 0) {
            r->ipc_fallback = false;
            if (r->ipc_channel) {
                ipc_channel_close(r->ipc_channel);
                r->ipc_channel = NULL;
                free(r->ipc_relay_ctx);
                r->ipc_relay_ctx = NULL;
            }
            r->is_subscriber = false;
            r->local_cb = NULL;
            r->local_user_data = NULL;
            reclaim_allow = r->inbound_allow_held;
            r->inbound_allow_held = false;
        } else if (own) {
            /* 尚有其他订阅者：只清本登记，不拆通道/allow */
            r->local_cb = NULL;
            r->local_user_data = NULL;
        }
        break;
    }
    pthread_mutex_unlock(&t->mutex);
    if (reclaim_allow && t->net_transport)
        net_transport_disallow_inbound_subscription(
            t->net_transport, topic);
    return 0;
}

int transport_unsubscribe_ex(Transport* t, const char* topic,
                             MessageCallback callback, void* user_data) {
    if (!t || !transport_topic_is_valid(topic) || !callback)
        return ERR_INVALID_PARAM;
    /* 精确三元组退订 + 等待在途回调完成：返回后保证没有线程
     * 还会进入该回调，dlclose 才安全（⑭ R7）。 */
    return transport_unsubscribe_common(t, topic, callback, user_data,
                                        true);
}

int transport_unsubscribe(Transport* t, const char* topic,
                          MessageCallback callback) {
    if (!t || !transport_topic_is_valid(topic) || !callback)
        return ERR_INVALID_PARAM;
    /* user_data 取 route 登记值走精确退订；route 未登记本回调时
     * 退回 callback-only 匹配（存量调用方兼容，④ 计数/allow
     * 尾账同样走 common）。 */
    void* user_data = NULL;
    bool registered = false;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (strcmp(t->routes[i].topic, topic) == 0 &&
            t->routes[i].local_cb == callback) {
            user_data = t->routes[i].local_user_data;
            registered = true;
            break;
        }
    }
    pthread_mutex_unlock(&t->mutex);
    return transport_unsubscribe_common(t, topic, callback, user_data,
                                        registered);
}

int transport_allow_remote_inbound(Transport* t, const char* topic) {
    if (!t || !topic) return ERR_INVALID_PARAM;
    if (!t->net_transport) {
        LOG_ERROR("transport",
                  "allow remote inbound '%s': no TCP transport "
                  "(policy/discovery), not pretending success", topic);
        return ERR_IO;
    }
    /* 单一权威（④ R4）：显式引用只记在 net 层一份账，
     * transport 不再镜像计数。 */
    if (net_transport_allow_inbound_topic(t->net_transport, topic) != 0)
        return ERR_IO;
    LOG_WARN("transport",
             "explicitly allowing unauthenticated remote inbound "
             "topic '%s'", topic);
    return 0;
}

int transport_disallow_remote_inbound(Transport* t, const char* topic) {
    if (!t || !topic) return ERR_INVALID_PARAM;
    if (!t->net_transport) return ERR_IO;
    /* 只抵扣 net 层显式引用：无显式引用返回 NOT_FOUND，
     * 不扣订阅意图/env 的那一份（net 层分账保证）。 */
    if (net_transport_disallow_inbound_topic(t->net_transport, topic) != 0) {
        LOG_WARN("transport",
                 "disallow remote inbound '%s': no explicit "
                 "reference to revoke (subscription/env refs "
                 "are not touched)", topic);
        return ERR_NOT_FOUND;
    }
    return 0;
}

RouteType transport_route_type(Transport* t, const char* topic) {
    if (!t || !transport_topic_is_valid(topic)) return ROUTE_LOCAL;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (strcmp(t->routes[i].topic, topic) == 0) {
            RouteType rt = t->routes[i].route;
            pthread_mutex_unlock(&t->mutex);
            return rt;
        }
    }
    pthread_mutex_unlock(&t->mutex);
    return ROUTE_LOCAL;
}

int transport_ipc_channel_count(Transport* t) {
    if (!t) return 0;
    int count = 0;
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (t->routes[i].ipc_channel) count++;
    }
    pthread_mutex_unlock(&t->mutex);
    return count;
}

int transport_remote_peer_count(Transport* t) {
    if (!t || !t->net_transport) return 0;
    return net_transport_connection_count(t->net_transport);
}

void transport_get_stats(Transport* t, TransportStats* stats) {
    if (!t || !stats) return;
    memset(stats, 0, sizeof(*stats));

    uint64_t pub, del, drop;
    message_bus_get_stats(t->bus, &pub, &del, &drop);
    stats->local_published = pub;
    stats->local_delivered = del;
    stats->ipc_published = atomic_load(&t->ipc_published);
    stats->ipc_delivered = atomic_load(&t->ipc_delivered);
    stats->ipc_dropped_incompat = atomic_load(&t->ipc_dropped_incompat);

    if (t->net_transport) {
        NetTransportStats ns;
        net_transport_get_stats(t->net_transport, &ns);
        stats->remote_published = ns.msgs_sent;
        stats->remote_delivered = ns.msgs_received;
    }

    /* Aggregate per-channel IPC drop counts across all routes owned by this
     * transport. Only subscriber-side IpcChannels track drops (drop-oldest
     * broadcast semantics), so this sums the messages this process lost due
     * to falling behind on any inbound IPC topic. Locks the route table to
     * safely iterate the channel pointers. */
    pthread_mutex_lock(&t->mutex);
    for (int i = 0; i < t->route_count; i++) {
        if (t->routes[i].ipc_fallback) {
            stats->ipc_fallback_channels++;
            stats->ipc_degraded_channels++;
        }
        if (t->routes[i].ipc_channel) {
            IpcChannelHealth health;
            if (ipc_channel_get_health(t->routes[i].ipc_channel, &health) == 0) {
                stats->ipc_dropped += health.drop_count;
                stats->ipc_reconnects += health.reconnect_count;
                if (health.degraded) stats->ipc_degraded_channels++;
            } else {
                stats->ipc_dropped +=
                    ipc_channel_get_drop_count(t->routes[i].ipc_channel);
            }
        }
    }
    pthread_mutex_unlock(&t->mutex);
}
