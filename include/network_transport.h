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
 * ── 入站信任契约（④ 第一刀 + R2，2026-12-18）────────────
 * 跨机默认不信任入站。未配置 PSK 时 TCP 对端无认证；配置
 * PSK（FLOW_NET_AUTH_PSK 或 net_transport_set_auth_psk）后，
 * 建连先做双向 HMAC-SHA256 挑战-应答（R7），未通过的
 * peer 不投递入站帧、也不接收桥接出站。无论是否认证，
 * 入站帧还必须同时过三道门才 publish 到本地总线：
 *   1. 帧头校验：type 必须为 PUBLISH、payload_kind 必须为 INLINE、
 *      endian_marker 只接受 0/本地序、topic/sender 必须 NUL 结尾且
 *      字符合法、type_id/schema 不丢弃——已注册类型做 schema 兼容
 *      判定，INCOMPATIBLE 或未注册 type_id 一律拒绝（fail-closed，
 *      raw 流量用 type_id=0）。typed 帧入站后以 typed publish
 *      保 type_id 身份投递，不降为 raw。残余风险明说：schema_hash
 *      对嵌套结构/枚举布局变更可能不变，兼容判定不是布局证明，
 *      混部升级仍须靠版本纪律（hash 覆盖面登记后续刀）。
 *      legacy 整结构体帧只接受零填充尾随（data_size 之后全零），
 *      带垃圾尾随的 legacy 帧拒绝；新发送方一律 compact。
 *   2. topic 白名单（方向分离）：出站桥接（bridge_topic）不授予
 *      入站权——advertise 一个 topic 不等于开放同名跨机注入。
 *      入站只认显式 allow_inbound_topic / 环境变量
 *      FLOW_NET_ALLOW_INBOUND_TOPICS（逗号分隔，create 时逐条
 *      日志明示）/ transport_subscribe 的非敏感订阅意图。
 *      allow 按所有者分开记账（R3）：显式 API、订阅意图、
 *      环境变量三份引用互不抵扣——disallow 只撤销显式引用，
 *      退订只回收订阅引用，环境变量授权不被 disallow 静默
 *      撤销；任一所有者引用 >0 即放行。多次 allow 须多次
 *      disallow 才撤销该所有者的引用。
 *      总线 remap 后的最终投递 topic 同样须在白名单内，
 *      remap 不能把白名单 topic 改道成未授权 topic。
 *   3. 敏感 topic：含 control/cmd 段的 topic 默认拒绝跨机注入；
 *      transport_subscribe 订阅敏感 topic 不自动放行（本地订阅
 *      不是跨机授权），只能经显式 allow API 或环境变量开启，
 *      且启动日志明示该注入面已打开（未配 PSK 时即未认证
 *      注入面；配了 PSK 也只证明持钥，不区分节点身份）。
 * 拒绝一律计数（NetTransportStats.msgs_rejected_*），不静默。
 * 连接面：上限 32、per-peer 半帧超时回收（默认半帧 10s；
 * 入站另有空闲超时默认 60s，FLOW_NET_PEER_IDLE_TIMEOUT_MS
 * 可调；出站 peer 对端只收不发不算死亡，不被空闲回收，
 * 但半帧停滞同样回收）、connect 非阻塞带 2s 超时；并发
 * 同目标 claim 去重时等待者与首个建连同报成败，绝不假报
 * 成功（R4）。discovery 自动建连由 (name,pid,port) 较小
 * 一方发起、经内部队列异步执行（发现回调不持锁建连，
 * 黑洞地址不堵回调/注销），避免双向双连接（手动双向
 * connect 仍是两条连接，已知限制）；joined 边沿之外另有
 * 电平对账：运行期周期扫描拓扑，队列满丢弃/connect 失败
 * 的存活目标按指数退避（NET_RECONNECT_BASE_MS 起、
 * NET_RECONNECT_MAX_MS 封顶）重试，不因一次丢失永久不连。
 * 生命周期（R4）：create 后为未启动态，discovery joined
 * 不建连、手动 connect 拒绝、桥接不出站；start 后才建连/
 * 出站（启动时扫拓扑补连）；stop 清自动建连队列、拒绝
 * 新 connect、关闭全部 peer 并停止出站，stop 返回后不再
 * 建连/发送；stop 后可再次 start，靠拓扑对账重连。
 * 对账语义（R5）：期望集 = 拓扑中应由本端发起的节点，
 * 身份只绑 host:port——同址同端口被另一节点接管视为
 * 同一目标（无认证下身份不可证，与 discovery 的
 * name+pid+IP+port 绑定口径不同，明说不混淆）。节点
 * 离开拓扑后其自动建连 peer 被对账关闭（在途建连完成
 * 时回收），桥接不再向 departed 节点发送；手动 connect
 * 的连接是手动 pin，不被对账回收——手动成功三条路径
 * （新建/dedup/并发 claim 等待者）都 pin，pin 无解除
 * API，只能 disconnect/stop 后重连恢复自动管理（R6）。
 * 入站面（R6）：源 IP 与存活拓扑节点相同的入站 peer
 * 关联该节点（选举落败方等连入的连接），节点 departed
 * 后对账关闭并计数，持续发帧不能无限期保留；未关联
 * 入站（手动/未知来源）不被 departed 回收。入站身份
 * 只绑源 IP（临时源端口无法对账），同 IP 另一存活
 * 节点在场时不关闭，无认证下不可区分；节点 left 时
 * 补标记会把同 IP 的手动入站一并关联回收——手动 pin
 * 只覆盖出站连接，入站无 pin 语义（R8 明说）。
 * 建连成功保留
 * 退避记忆：连接存活满 10s 健康窗才清 failures，短命
 * 断开（连上即断）按失败记账指数退避，不形成约 1Hz
 * 重连风暴；退避记忆跨 departed 保留（R6），快速
 * GOODBYE->HELLO 重入恢复 failures 且首连不早于
 * departed 时刻+退避，记忆过期后遗忘，stop 清空。手动 connect 去重绑收发活跃：已有连接无活动
 * 超过活跃窗（空闲超时的 1/6，默认 10s）时关闭重连
 * 据实返回成败，不对静默死亡 peer 假报成功；代价是
 * 健康但长期空闲的连接被手动 connect 回收重建。自动
 * 对账不 churn 空闲连接，静默死亡由 keepalive 判死
 * （约 60s）后对账重连，此窗口为最终口径。
 * 认证能力边界（R7 第一刀 + R8 收窄）：PSK 双向挑战-
 * 应答只证明对端在建连时刻持有同一预共享密钥——防不
 * 知钥者在线冒充与未认证注入，nonce 防握手重放。它不
 * 加密、不做逐帧完整性，握手后链路窃听/劫持不在保护
 * 内；挑战-应答无信道绑定，中继不在保护内。discovery
 * 签名（R13，env-only 同钥域分离）封死伪造 HELLO
 * 诱导建连这一前置：env 配钥时伪造/重放 beacon 被
 * 拒、不触发 connect；但只经 API 配钥而 env 未设时
 * discovery 仍未签名，伪造 HELLO 仍可诱导本端连向
 * 攻击者并中继握手拿到数据面，活中继（实时转发新鲜
 * 签名 beacon + 握手）同样不在保护内，根除须 TLS/
 * 信道绑定（登记后续）。客户端先发证明，假服务器可收割
 * (nonce,HMAC) 离线爆破弱 PSK，故 PSK 必须是高熵随机
 * 串：长度门只防误配截断/占位（纯空白另行拒绝），
 * 不保证熵。同 PSK 的节点之间不区分身份。混部口径：
 * 双方必须同配同一 PSK；只配一侧时连接被拒绝/关闭，
 * 不降级明文。env 在场（含空串——compose/systemd 变量
 * 未注入的典型形态）即按已配置校验，非法时 create
 * 直接失败，绝不静默退回明文（R8）。
 * 未认证入站子上限（R8+R9）：配了 PSK 时握手未完成
 * 的入站至多占 NET_MAX_UNAUTH_CONNECTIONS 个连接槽；
 * 子上限满、或总表满且存在未认证 peer 时，淘汰最新
 * 未认证 peer 给新连接让位（淘汰判定排在总上限检查
 * 之前，R9 修混合占用饿死：已认证与未认证各占一半
 * 满表时合法新连接靠淘汰连入；本端出站连接发布时
 * 同口径让位）。合法对端握手前同样未认证，直接拒绝
 * 新连接救不了它。淘汰最新而非最旧（R10）：慢合法
 * 握手永远最旧、洪水永远年轻，淘汰最旧恰好先踢先
 * 到的合法者；淘汰最新让洪水后来者踢自己人。合法
 * 者后到时一度是最新者，下一条 churn 曾可确定性淘
 * 汰它（R10 两席亲跑实锤），R11 加淘汰宽限：入表
 * 后 NET_AUTH_EVICT_GRACE_MS（握手预算一半）内不可
 * 淘汰，候选取宽限外最新者；无可淘汰者（全表宽限
 * 内）时新连接拒绝、子上限硬顶，靠退避重试。重试
 * 保证的边界（R12 收窄，旧「必胜」只对静止洪水成
 * 立）：被拒连接不入表、不刷新表龄；若洪水在任一
 * 宽限窗内的新准入少于子上限（持续 churn 准入率
 * < NET_MAX_UNAUTH_CONNECTIONS/宽限，默认 <16/s），
 * 表内必然出现宽限外可淘汰者或空槽，合法重试在宽
 * 限量级内连入，且其握手须在宽限内完成才免疫淘汰。
 * 持续 churn 准入率达到/超过该阈值时，攻击者可让
 * 全表长期停在宽限内并抢占每个老化槽，合法重试仍
 * 可被饿死；超宽限慢握手同样可被淘汰。无 per-source
 * 公平性/身份区分时不宣称根除。代价明说：宽限内新
 * 连接可能被拒（旧口径淘汰最新必接纳），手动 connect
 * 须重试。出站预检放行不预留连接槽：总表满含未认
 * 证时并发 connect 各自先握手、发布时逐个淘汰/拒
 * 绝；但在途 claim 分账预留（R12）：不同目标 claim
 * 总上限 NET_MAX_CONNECTIONS，手动 owner 至多占
 * NET_MAX_CONNECTIONS-8 个，给 8 个自动 worker 留额
 * 度，手动洪水不能占满自动建连。claim 上限、本地
 * 连接表满/无可淘汰者属于本地准入拒绝：计
 * connections_rejected，不污染自动目标 failures 指数
 * 退避（短间隔重试）；手动调用仍据实返回 -1。淘汰
 * 同计 connections_rejected。
 * connection_count 只数已认
 * 证（可投递/可出站）连接，未认证 peer 不冒充已连接。
 * 未配 PSK 时信任模型不变：白名单只限制「能注入哪些
 * topic」，不证明对端身份；同局域网攻击者仍可连上监听
 * 端口注入白名单内 topic、洪水占满连接上限。bind 默认
 * 收紧为 127.0.0.1，跨机部署必须显式传网卡地址或
 * "0.0.0.0" 并自行承担该暴露面。
 */

#include "message_bus.h"
#include "discovery.h"
#include "net_auth_c.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DEFAULT_PORT       7700
#define NET_MAX_CONNECTIONS    32
#define NET_RECONNECT_BASE_MS  500
#define NET_RECONNECT_MAX_MS   30000
#define NET_FRAME_MAX_SIZE     (MSG_BUS_MAX_DATA_SIZE + 256)
/* per-peer 超时回收：半帧囤积/空闲连接不得永久占满连接上限。
 * FLOW_NET_PEER_IDLE_TIMEOUT_MS 环境变量可覆盖空闲超时（测试用），
 * 半帧超时取其 1/6（默认 60s/10s）。 */
#define NET_PEER_IDLE_TIMEOUT_MS    60000
#define NET_CONNECT_TIMEOUT_MS      2000
/* PSK 认证（R7/R8）：长度下限防误配截断/占位（纯空白
 * 另行拒绝；不保证熵，PSK 须为高熵随机串），上限防环
 * 境变量误塞大文件。握手预算独立于 TCP connect 超时：
 * 自动建连 TCP 只给 500ms，握手仍给足 NET_AUTH_TIMEOUT_MS，
 * 慢链路不被误判认证失败；握手超时计 auth_timeouts，
 * 与非超时握手失败的 auth_rejected 分账（lifecycle 中
 * 止不计任一账）。未认证入站子上限为总上限一半，满
 * 时淘汰最新未认证 peer 让位。 */
#define NET_AUTH_PSK_MIN_LEN        KUN_NET_AUTH_PSK_MIN_LEN
#define NET_AUTH_PSK_MAX_LEN        KUN_NET_AUTH_PSK_MAX_LEN
#define NET_AUTH_TIMEOUT_MS         2000
#define NET_MAX_UNAUTH_CONNECTIONS  16
/* 未认证淘汰宽限（R11/R12）：accept 后
 * NET_AUTH_EVICT_GRACE_MS 内不可被淘汰，候选取宽限外
 * 最新者；无可淘汰者时新连接拒绝（子上限硬顶）靠退
 * 避重试。重试保证仅在洪水准入率低于子上限/宽限
 * （默认 <16/s）且合法握手宽限内完成时成立；持续高
 * 速 churn 可维持全表宽限内并饿死重试，不宣称根除。
 * 宽限取握手预算一半。 */
#define NET_AUTH_EVICT_GRACE_MS     1000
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

/**
 * 销毁传输层，断开所有连接。
 * 契约（R5）：调用前须停止新的 API 调用进入；已进入
 * net_transport_connect 的调用方（含 claim 等待者）由
 * destroy 等待其全部退出后才释放对象，不在其返回前
 * delete。其他 API 与 destroy 并发仍不在契约内。
 */
void net_transport_destroy(NetworkTransport* t);

/**
 * 启动传输层：监听入站、启动接收/accept 线程、扫拓扑补连。
 * 已在运行返回 -1；stop 后可再次 start（靠拓扑对账重连）。
 */
int net_transport_start(NetworkTransport* t);

/**
 * 停止传输层：清自动建连队列与重试状态、拒绝新 connect、
 * 关闭全部 peer、停止桥接出站。返回后不再建连/发送；
 * 在途 connect 被中止并向全部等待者报失败。
 */
void net_transport_stop(NetworkTransport* t);

/**
 * 配置 TCP 数据面 PSK 认证（R7 双向 HMAC-SHA256 挑战-应答）。
 * 只能在未启动（create 后 start 前，或 stop 后）调用；
 * 运行期调用返回 -1，不静默降级/换钥。psk 长度须在
 * [NET_AUTH_PSK_MIN_LEN, NET_AUTH_PSK_MAX_LEN]，NULL/空/
 * 超界返回 -1 且不清除已有配置（无清除 API，防误降级）。
 * 亦可经环境变量 FLOW_NET_AUTH_PSK 在 create 时配置：
 * env 在场（含空串）即按已配置校验，空/纯空白/超界时
 * create 直接失败（fail-closed），不静默退回明文。
 * psk 须为高熵随机串（长度门不保证熵，弱口令可被假
 * 服务器收割证明后离线爆破）。双方须同配同一 PSK；
 * 只配一侧连接被拒，不降级明文。
 * 边界：只证明持钥，不加密、不逐帧完整性、无信道绑定
 * （中继不在保护内）、不区分同钥节点身份。discovery
 * 签名走 env-only 同钥域分离（R13）：env 配钥时
 * discovery 发/收 v2 签名 beacon；只经本 API 配钥而
 * env 未设时 discovery 仍未签名，伪造 HELLO 仍可
 * 触发建连尝试（数据面握手挡注入，中继面见文件头）。
 */
int net_transport_set_auth_psk(NetworkTransport* t, const char* psk);

/* ══════════════════════════════════════════════════════════ */
/* 桥接控制                                                    */
/* ══════════════════════════════════════════════════════════ */

/**
 * 将本地 topic 桥接到所有远端节点（仅出站）。
 * 本地 pub 此 topic → 自动 TCP 转发到所有已连接远端。
 * 桥接不授予入站权：远端同名 topic 注入仍须入站白名单。
 */
int net_transport_bridge_topic(NetworkTransport* t, const char* topic);

/** 取消桥接 */
int net_transport_unbridge_topic(NetworkTransport* t, const char* topic);

/**
 * 显式允许远端向本地注入此 topic（入站白名单，引用计数 +1）。
 * 敏感 topic（control/cmd 段）只有经此显式配置（或环境变量
 * FLOW_NET_ALLOW_INBOUND_TOPICS）才接受跨机注入，开启时日志
 * 明示。非敏感 topic 亦须经此 API 或 transport_subscribe
 * 订阅意图入站，bridge_topic 出站桥接不算数。
 */
int net_transport_allow_inbound_topic(NetworkTransport* t, const char* topic);

/**
 * 撤销一次显式入站白名单登记（显式引用计数 -1）。
 * 只抵扣显式 allow 的引用：订阅意图与环境变量的引用不受
 * 影响；无显式引用时返回 -1，不误扣其他所有者（R3）。
 */
int net_transport_disallow_inbound_topic(NetworkTransport* t, const char* topic);

/**
 * 订阅意图的入站登记（transport_subscribe 专用，R3 分账）：
 * 与显式/环境变量引用分开计数，退订时以同名 disallow 回收
 * 本所有者的一份引用。敏感 topic 经此登记由 net 层直接
 * 拒绝返回 -1（R4 所有者边界自守，不靠调用方把关）：
 * 敏感开启只有显式 allow API / 环境变量两条路。
 */
int net_transport_allow_inbound_subscription(NetworkTransport* t, const char* topic);
int net_transport_disallow_inbound_subscription(NetworkTransport* t, const char* topic);

/**
 * 敏感 topic 判定单源（R3）：任一段为 control/cmd。
 * transport.c 与 network_transport.cpp 共用此实现，
 * 不再各维护一份口径。
 */
static inline bool net_topic_is_sensitive(const char* topic) {
    if (!topic) return false;
    const char* seg = topic;
    for (;;) {
        const char* slash = strchr(seg, '/');
        size_t seg_len = slash ? (size_t)(slash - seg) : strlen(seg);
        if ((seg_len == 7 && strncmp(seg, "control", 7) == 0) ||
            (seg_len == 3 && strncmp(seg, "cmd", 3) == 0))
            return true;
        if (!slash) return false;
        seg = slash + 1;
    }
}

/**
 * 手动连接到指定远端节点（discovery 集成时会自动调用）。
 * 仅 RUNNING 态可建连：未 start / 已 stop 返回 -1。
 * 并发同目标只建一条连接，等待者与首个建连同报成败。
 * 已有连接但无收发活动超过活跃窗（默认 10s，见文件头
 * R5 口径）时关闭重连：手动 connect 是再验证请求，
 * 不对静默死亡 peer 假报成功。手动成功 pin 住连接
 * （新建/dedup/claim 等待者三路一致，R6），departed
 * 对账不回收；pin 无解除 API，disconnect/stop 后
 * 重连才恢复自动管理。
 * @param host  远端 IPv4 字面量（不解析 hostname）
 * @param port  远端端口
 * @return 0 成功（连接真实存在）, -1 失败
 */
int net_transport_connect(NetworkTransport* t, const char* host, uint16_t port);

/** 断开指定远端 */
int net_transport_disconnect(NetworkTransport* t, const char* host, uint16_t port);

/* ══════════════════════════════════════════════════════════ */
/* 状态                                                        */
/* ══════════════════════════════════════════════════════════ */

/** 当前已认证连接数（可投递/可出站的数据面连接）。
 * 配了 PSK 时握手未完成的入站 peer 不计入（R8），
 * 健康/监控面不会把未认证连接报成已连接；未配 PSK
 * 时口径同旧（活跃 peer 数）。 */
int net_transport_connection_count(NetworkTransport* t);

/** 获取传输统计 */
typedef struct {
    uint64_t bytes_sent;
    uint64_t bytes_received;
    uint64_t msgs_sent;
    uint64_t msgs_received;
    uint64_t connects;              /**< 已接受入站（含未认证）+ 已建立出站累计 */
    uint64_t disconnects;
    uint64_t send_errors;
    uint64_t msgs_rejected_topic;   /**< 入站 topic 不在白名单/敏感未授权 */
    uint64_t msgs_rejected_frame;   /**< 入站帧头/长度非法（连接随之关闭） */
    uint64_t connections_rejected;  /**< 本地准入拒绝/淘汰：连接表或 claim 上限、无可淘汰未认证者（R12） */
    uint64_t peers_timed_out;       /**< 空闲/半帧超时被回收的 peer */
    uint64_t connects_deduped;      /**< 并发/重复 connect 被 claim/队列去重 */
    uint64_t connects_queue_dropped; /**< 自动建连队列满被丢弃（R3；目标保留待对账重试） */
    uint64_t connects_failed;        /**< connect 失败（含超时/对端拒绝/非运行态/手动本地准入拒绝；自动本地准入拒绝不计、不进退避，R12） */
    uint64_t connects_dropped_not_running; /**< 非运行态自动建连被丢弃（R4） */
    uint64_t connects_departed_closed; /**< 离开拓扑的自动出站/关联入站 peer 被对账回收（R5/R6） */
    uint64_t connects_flap_backoffs;   /**< 短命断开/短命 departed 按失败记账退避次数（R5/R7） */
    uint64_t auth_rejected;            /**< PSK 非超时握手失败数：证明验不过/对端未配/入站或出站 EOF/坏 magic/随机源失败（R7–R10，不含超时、lifecycle 中止与发送硬错误） */
    uint64_t auth_timeouts;            /**< PSK 握手超时被关/失败数：超 NET_AUTH_TIMEOUT_MS，或未认证期半帧/空闲停滞先于 deadline 被回收（R8/R11，与 auth_rejected 分账） */
} NetTransportStats;

void net_transport_get_stats(NetworkTransport* t, NetTransportStats* stats);

#ifdef __cplusplus
}
#endif

#endif /* NETWORK_TRANSPORT_H */
