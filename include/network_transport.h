#ifndef NETWORK_TRANSPORT_H
#define NETWORK_TRANSPORT_H

/**
 * @file network_transport.h
 * @brief TCP 网络传输层 — 跨机器消息通信 (FlowEngine 分布式)
 *
 * 协议:
 *   [length: uint32 BE][payload: N bytes]...
 *
 *   v1 compact（当前发送）:
 *     payload = Message 固定头（到 data[] 之前）+ data_size 字节有效负载
 *     N = offsetof(Message, data) + data_size
 *   v0 legacy（仍可接收，便于混部）:
 *     N == sizeof(Message) 时按整结构体解码（含 64KB data[]）
 *   两种 N 不碰撞：compact 的 N 恒小于 sizeof(Message)。
 *
 * 架构:
 *   Node A (local bus) ←→ NetworkTransport ←TCP→ NetworkTransport ←→ (local bus) Node B
 *
 * 与 discovery 集成: 发现新节点 → 自动建立 TCP 连接 → 桥接本地总线
 *
 * 用法:
 *   NetworkTransport* t = net_transport_create("127.0.0.1", 7700, my_bus, my_discovery);
 *   net_transport_bridge_topic(t, "sensor/lidar");     // 本地 → 远端（出站）
 *   net_transport_allow_inbound_topic(t, "sensor/lidar"); // 远端 → 本地（入站白名单）
 *   net_transport_start(t);
 *
 * ── 入站信任契约（④ 第一刀，2026-12-18）──────────────────
 * 跨机默认不信任入站。TCP 对端无认证（无 TLS/令牌），因此入站帧
 * 必须同时过三道门才 publish 到本地总线：
 *   1. 帧头校验：type 必须为 PUBLISH、payload_kind 必须为 INLINE、
 *      endian_marker 只接受 0/本地序、topic/sender 必须 NUL 结尾且
 *      字符合法、type_id/schema 不丢弃——已注册类型做 schema 兼容
 *      判定，INCOMPATIBLE 或未注册 type_id 一律拒绝（fail-closed，
 *      raw 流量用 type_id=0）。
 *   2. topic 白名单：topic 必须在桥接表（bridge_topic）或入站
 *      白名单（allow_inbound_topic）内。
 *   3. 敏感 topic：含 control/cmd 段的 topic 即使已桥接也默认
 *      拒绝跨机注入，必须显式 allow_inbound_topic 才放行。
 * 拒绝一律计数（NetTransportStats.msgs_rejected_*），不静默。
 * 信任模型边界：白名单只限制「能注入哪些 topic」，不证明对端
 * 身份；同局域网攻击者仍可连上监听端口注入白名单内 topic、
 * 洪水占满连接上限。bind 默认收紧为 127.0.0.1，跨机部署必须
 * 显式传网卡地址或 "0.0.0.0" 并自行承担该暴露面。
 */

#include "message_bus.h"
#include "discovery.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DEFAULT_PORT       7700
#define NET_MAX_CONNECTIONS    32
#define NET_RECONNECT_BASE_MS  500
#define NET_RECONNECT_MAX_MS   30000
#define NET_FRAME_MAX_SIZE     (MSG_BUS_MAX_DATA_SIZE + 256)
/* 单 peer 单周期 drain 预算：合法帧洪水不得无界持 peers_mutex。 */
#define NET_DRAIN_MAX_FRAMES_PER_CYCLE 64
#define NET_DRAIN_MAX_BYTES_PER_CYCLE  (512u * 1024u)
/* 线上 compact 头 = Message 到 data[] 之前的固定前缀（不含 64KB data[] / 指针尾）。 */
#define NET_WIRE_HEADER_SIZE   (offsetof(Message, data))

/* ── 不透明句柄 ──────────────────────────────────────────── */

typedef struct NetworkTransport NetworkTransport;

/* ══════════════════════════════════════════════════════════ */
/* 生命周期                                                    */
/* ══════════════════════════════════════════════════════════ */

/**
 * 创建网络传输层。
 * @param bind_addr  监听地址（NULL = "127.0.0.1" 默认收紧；
 *                   "0.0.0.0" = 所有网卡，须显式选择；非法地址返回 NULL）
 * @param port       监听端口（0 = 使用 NET_DEFAULT_PORT）
 * @param bus        本地消息总线（用于桥接）
 * @param dm         发现管理器（用于自动获取远端节点地址，可为 NULL）
 */
NetworkTransport* net_transport_create(const char* bind_addr, uint16_t port,
                                       MessageBus* bus, DiscoveryManager* dm);

/** 销毁传输层，断开所有连接 */
void net_transport_destroy(NetworkTransport* t);

/** 启动传输层（创建监听 socket + 连接线程 + 接收线程） */
int net_transport_start(NetworkTransport* t);

/** 停止传输层 */
void net_transport_stop(NetworkTransport* t);

/* ══════════════════════════════════════════════════════════ */
/* 桥接控制                                                    */
/* ══════════════════════════════════════════════════════════ */

/**
 * 将本地 topic 桥接到所有远端节点。
 * 本地 pub 此 topic → 自动 TCP 转发到所有已连接远端 → 远端 bus pub。
 */
int net_transport_bridge_topic(NetworkTransport* t, const char* topic);

/** 取消桥接 */
int net_transport_unbridge_topic(NetworkTransport* t, const char* topic);

/**
 * 显式允许远端向本地注入此 topic（入站白名单）。
 * 敏感 topic（control/cmd 段）只有经此显式配置才接受跨机注入；
 * 非敏感 topic 桥接（bridge_topic）后亦可入站，但接收方只订阅
 * 不发布时应使用本 API 表达入站意图，而不是假桥接出站。
 */
int net_transport_allow_inbound_topic(NetworkTransport* t, const char* topic);

/** 撤销入站白名单条目（桥接表内的非敏感 topic 仍可入站） */
int net_transport_disallow_inbound_topic(NetworkTransport* t, const char* topic);

/**
 * 手动连接到指定远端节点（discovery 集成时会自动调用）。
 * @param host  远端 IP 或 hostname
 * @param port  远端端口
 * @return 0 成功, -1 失败
 */
int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port);

/** 断开指定远端 */
int net_transport_disconnect(NetworkTransport* t, const char* host, uint16_t port);

/* ══════════════════════════════════════════════════════════ */
/* 状态                                                        */
/* ══════════════════════════════════════════════════════════ */

/** 获取当前连接数 */
int net_transport_connection_count(NetworkTransport* t);

/** 获取传输统计 */
typedef struct {
    uint64_t bytes_sent;
    uint64_t bytes_received;
    uint64_t msgs_sent;
    uint64_t msgs_received;
    uint64_t connects;
    uint64_t disconnects;
    uint64_t send_errors;
    uint64_t msgs_rejected_topic;   /**< 入站 topic 不在白名单/敏感未授权 */
    uint64_t msgs_rejected_frame;   /**< 入站帧头/长度非法（连接随之关闭） */
    uint64_t connections_rejected;  /**< 超 NET_MAX_CONNECTIONS 被拒连接 */
} NetTransportStats;

void net_transport_get_stats(NetworkTransport* t, NetTransportStats* stats);

#ifdef __cplusplus
}
#endif

#endif /* NETWORK_TRANSPORT_H */
