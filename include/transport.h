#ifndef TRANSPORT_H
#define TRANSPORT_H

/**
 * @file transport.h
 * @brief 统一传输抽象层 — 透明路由进程内/跨进程/跨机通信
 *
 * 设计目标：用户不需要知道数据在哪——同进程用 bus，跨进程用 SHM IPC，
 * 跨机器用 TCP，全部自动选择。
 *
 * 用法：
 *   Transport* t = transport_create(bus, discovery, TRANSPORT_AUTO);
 *   transport_advertise(t, "sensor/lidar", LIDARFRAME_TYPE_ID);
 *   transport_publish(t, "sensor/lidar", &frame, sizeof(frame));
 *   transport_subscribe(t, "sensor/lidar", on_lidar, NULL);
 *   transport_start(t);
 *
 * 底层自动：
 *   - 同进程 → message_bus 直接传递（零开销）
 *   - 同机不同进程 → SHM IPC 通道（零拷贝共享内存）
 *   - 不同机器 → TCP network_transport（自动建连 + 断线重连）
 */

#include "message_bus.h"
#include "discovery.h"
#include "ipc_channel.h"
#include "network_transport.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 策略 ────────────────────────────────────────────────── */

typedef enum {
    TRANSPORT_AUTO   = 0,  /**< 自动选择最优（默认） */
    TRANSPORT_LOCAL  = 1,  /**< 仅进程内总线 */
    TRANSPORT_IPC    = 2,  /**< 仅同机 IPC */
    TRANSPORT_REMOTE = 3,  /**< 仅跨机 TCP */
} TransportPolicy;

/* ── 路由条目（内部追踪每条 topic 的路由方式）──────────────── */

typedef enum {
    ROUTE_LOCAL,     /**< 同进程总线 */
    ROUTE_IPC,       /**< 共享内存 IPC */
    ROUTE_REMOTE,    /**< TCP 网络 */
} RouteType;

/* ── 不透明句柄 ──────────────────────────────────────────── */

typedef struct Transport Transport;

/* ══════════════════════════════════════════════════════════ */
/* 生命周期                                                    */
/* ══════════════════════════════════════════════════════════ */

/**
 * 创建统一传输层。
 * @param bus        本地消息总线
 * @param discovery  发现管理器（AUTO/REMOTE 模式需要；
 *                   discovery=NULL 时 AUTO 退化为纯本地且不打开
 *                   TCP 入站监听，REMOTE 启动显式失败）
 * @param policy     路由策略
 */
Transport* transport_create(MessageBus* bus, DiscoveryManager* discovery,
                            TransportPolicy policy);

/** 销毁传输层，释放所有 IPC/TCP 通道 */
void transport_destroy(Transport* t);

/** 启动传输层（创建后台线程 + 通道管理） */
int transport_start(Transport* t);

/** 停止传输层 */
void transport_stop(Transport* t);

/* ══════════════════════════════════════════════════════════ */
/* 发布/订阅 — 与 message_bus 接口完全一致                    */
/* ══════════════════════════════════════════════════════════ */

/**
 * 广播本节点提供此 topic（供 discovery 使用）。
 * @param type_id  消息类型 ID（0=未知）
 */
int transport_advertise(Transport* t, const char* topic,
                        uint32_t type_id);

/**
 * 发布消息（自动路由到所有订阅者）。
 * AUTO 模式下：本地订阅者走 bus，远端订阅者自动走 IPC/TCP。
 */
int transport_publish(Transport* t, const char* topic,
                      const void* data, uint32_t size);

/**
 * 发布异步借用 buffer。LOCAL 路由零拷贝入队；IPC/REMOTE 路由完成同步复制后释放。
 * 成功后所有权转移，失败时调用者仍持有 buffer。
 */
int transport_publish_loaned(Transport* t, const char* topic,
                             void* data, uint32_t size,
                             void (*release_fn)(void*, void*),
                             void* release_user_data);

/** Zero-copy SHM arena loan handle for >4KB variable-length messages. */
typedef struct {
    ShmPayloadRef ref;
    void*         ptr;
    uint32_t      capacity;
    bool          valid;
} TransportLoan;

/** Begin a zero-copy loan in the transport's SHM arena. */
int transport_loan_begin(Transport* t, uint32_t size, TransportLoan* out_loan);

/** Commit and publish a loaned buffer (zero-copy on local bus, relayed to IPC if active). */
int transport_loan_commit(Transport* t, const char* topic, const char* type_name,
                          TransportLoan* loan, uint32_t actual_size);

/** Abort an uncommitted loan. */
void transport_loan_abort(Transport* t, TransportLoan* loan);

/**
 * 订阅 topic（自动发现发布者并建立最优通道）。
 * 回调签名与 message_bus 一致。
 * 跨机入站口径（④ R2）：非敏感 topic 的订阅即入站意图，
 * AUTO/REMOTE 下自动登记入站白名单，退订时回收；敏感 topic
 * （control/cmd 段）订阅不自动放行跨机注入——本地订阅不是
 * 跨机授权，须另行 transport_allow_remote_inbound 显式开启。
 */
int transport_subscribe(Transport* t, const char* topic,
                        MessageCallback callback, void* user_data);

/** 取消订阅（回收该订阅登记的跨机入站白名单）。
 * callback 与登记不符（伪造/重复退订）返回错误且不递减
 * 订阅计数、不回收 allow（R3）。 */
int transport_unsubscribe(Transport* t, const char* topic,
                          MessageCallback callback);

/**
 * 显式允许远端跨机注入此 topic（引用计数）。
 * 敏感 topic 只能经此 API 或环境变量
 * FLOW_NET_ALLOW_INBOUND_TOPICS 开启，开启时日志明示。
 * 无 TCP 传输层（LOCAL/IPC 策略或 discovery=NULL 的 AUTO）
 * 时返回 ERR_IO，不假报成功。
 */
int transport_allow_remote_inbound(Transport* t, const char* topic);

/** 撤销一次显式跨机入站授权（只抵扣显式引用 -1，R3 分账：
 * 订阅意图/环境变量的引用不受影响；无显式引用返回错误） */
int transport_disallow_remote_inbound(Transport* t, const char* topic);

/* ══════════════════════════════════════════════════════════ */
/* 状态查询                                                    */
/* ══════════════════════════════════════════════════════════ */

/** 查询指定 topic 当前使用的路由方式 */
RouteType transport_route_type(Transport* t, const char* topic);

/** 获取当前管理的 IPC 通道数 */
int transport_ipc_channel_count(Transport* t);

/** 获取当前 TCP 连接数 */
int transport_remote_peer_count(Transport* t);

/** 获取传输统计 */
typedef struct {
    uint64_t local_published;    /**< 本地总线发布次数 */
    uint64_t ipc_published;      /**< IPC 通道发布次数 */
    uint64_t remote_published;    /**< TCP 发布次数 */
    uint64_t local_delivered;
    uint64_t ipc_delivered;
    uint64_t remote_delivered;
    uint64_t ipc_dropped;        /**< 本端作为订阅者时, IPC 广播环形缓冲因落后被丢弃的消息累计数 */
    uint64_t ipc_dropped_incompat;  /**< A-F4: schema_hash 双判为 SCHEMA_INCOMPATIBLE 而丢弃 */
    uint64_t ipc_reconnects;        /**< IPC 订阅端重连到新代际段的累计次数 */
    uint32_t ipc_degraded_channels; /**< 当前降级（发布者失效/重连中或 fallback 到 bus）的 IPC 通道数 */
    uint32_t ipc_fallback_channels; /**< IPC 不可用已 fallback 到本地 bus 的通道数（可见降级，不只日志） */
} TransportStats;

void transport_get_stats(Transport* t, TransportStats* stats);

#ifdef __cplusplus
}
#endif

#endif /* TRANSPORT_H */
