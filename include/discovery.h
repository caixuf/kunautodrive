#ifndef DISCOVERY_H
#define DISCOVERY_H

/**
 * @file discovery.h
 * @brief UDP 组播服务发现与拓扑管理 (FlowEngine Phase 3)
 *
 * 协议：
 *   组播地址 239.255.0.100:5500，消息格式：
 *     [magic:DISC(4B)|ver(1B)|type(1B)|name(64B)|pid(4B)|caps(1B)|
 *      topic_count(2B)|topics(N)|ipv4(4B)|port(2B)|crc32(4B)]
 *
 * 消息类型：HELLO(0)/HEARTBEAT(1)/GOODBYE(2)/QUERY(3)
 * 心跳间隔 2s，超时 10s 标记死亡
 *
 * ── 信任契约（④ 第一刀 + R2，2026-12-18）────────────────
 * CRC32 只防随机损坏、不是认证：同组播域内任何人都能伪造
 * beacon。本层靠严格校验 + 绑定收窄伪造面：精确长度、版本/
 * 类型/caps 校验、name/topic 强制 NUL 结尾、源 IP 以 recvaddr
 * 为准、GOODBYE 必须 name+pid+源 IP+unicast_port 四者与拓扑记录一致才
 * 踢人、存活节点身份绑定（同 name+pid 异源 IP 的 HELLO/
 * HEARTBEAT 拒绝并计数，不覆盖已有记录的 IP/端口；节点
 * 死亡/超时后才接受新 IP 复活，合法换 IP 最迟等超时窗口）、
 * HELLO/QUERY 回复 per-source 限速（防反射放大与 printf 洪水）、
 * HELLO 驱动自动 connect 前校验端口与地址类别（0/8、127/8、
 * 169.254/16、组播/广播不连）。
 * 边界明说：攻击者仍可伪造 HELLO 冒充新节点污染拓扑、触发
 * 对其自报单播 ip:port 的连接尝试；配了 TCP PSK 时伪造
 * HELLO 还可诱导本端连向攻击者并中继挑战-应答握手到真
 * 服务器，从而拿到数据面（无信道绑定，R8 收窄宣称）。
 * 真正的身份认证（beacon 签名/令牌）不在本刀：R8 已做
 * 设计评估（v2 尾部 HMAC+boot_id/seq 防重放、密钥耦
 * 合、混部分区口径，见 fix-net 报告 R8 节；R9 修订防
 * 重放缓存口径：每节点记最近 N 个 boot_id 墓碑，跨代
 * 整包重放不得当新 boot 接受），实现登记后续，待拍板
 * 密钥耦合与混部口径后一轮落地。
 * 判死口径与 ① heartbeat / ③ 健康对账：本层只管拓扑存活
 * （DISC_NODE_TIMEOUT_MS），不另设业务判死阈值。
 * 回调契约：graph 参数是拓扑副本（仅回调期间有效，不得保存
 * 指针），changed_node 同为副本；回调在内部锁下串行执行，
 * 回调内不得调用 discovery_set_change_callback/discovery_destroy。
 *
 * 典型用法：
 *   DiscoveryManager* dm = discovery_create("perception_node", CAP_PUBLISHER);
 *   discovery_advertise(dm, "sensor/lidar", LIDARFRAME_TYPE_ID, CAP_PUBLISHER, 10.0);
 *   discovery_start(dm);
 *   // ... 其他节点自动发现 ...
 *   const TopologyGraph* g = discovery_get_topology(dm);
 *   char* json = discovery_export_json(dm);  // 可视化
 *   discovery_stop(dm);
 *   discovery_destroy(dm);
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 常量 ────────────────────────────────────────────────── */

#define DISC_MAX_NODES            64
#define DISC_MAX_TOPICS_PER_NODE  32
#define DISC_NODE_NAME_LEN        64
#define DISC_TOPIC_NAME_LEN       64
#define DISC_MULTICAST_GROUP      "239.255.0.100"
#define DISC_MULTICAST_PORT       5500
#define DISC_DEFAULT_UNICAST_PORT 0
#define DISC_HEARTBEAT_MS         2000
#define DISC_NODE_TIMEOUT_MS      10000
/* beacon 容量算术：头尾 87B + 32 topic × sizeof(TopicAdvert)=80B
 * = 2647B > 旧值 2048，旧 serialize 静默截断 topic 却照写
 * tcount，>24 topic 的节点静默不可发现。现按 32 topic 全量
 * 定容 4096；旧版对端 recv 缓冲 2048 收到 >24 topic 的 beacon
 * 会截断并被精确长度校验拒绝（fail-closed，不产生幽灵节点）。 */
#define DISC_BEACON_MAX_SIZE      4096

/* ── 能力标志 ─────────────────────────────────────────────── */

typedef enum {
    CAP_PUBLISHER   = 1 << 0,
    CAP_SUBSCRIBER  = 1 << 1,
    CAP_SERVICE     = 1 << 2,   /**< Req/Reply service */
    CAP_FUSION      = 1 << 3,   /**< Sensor fusion node */
} NodeCapability;

/* ── Topic 广播 ───────────────────────────────────────────── */

typedef struct {
    char     topic[DISC_TOPIC_NAME_LEN];
    uint32_t type_id;          /**< FNV-1a type ID (0 = unknown) */
    uint8_t  capabilities;     /**< Bitmask of NodeCapability */
    double   frequency_hz;     /**< Expected rate (0 = unknown) */
} TopicAdvert;

/* ── 节点信息 ─────────────────────────────────────────────── */

typedef struct {
    char     name[DISC_NODE_NAME_LEN];
    uint32_t pid;
    uint8_t  capabilities;
    uint32_t topic_count;
    TopicAdvert topics[DISC_MAX_TOPICS_PER_NODE];
    uint64_t last_heartbeat_us;
    bool     alive;
    uint32_t ipv4_address;
    uint16_t unicast_port;
} NodeInfo;

/* ── 拓扑图 ───────────────────────────────────────────────── */

typedef struct {
    uint32_t node_count;
    NodeInfo nodes[DISC_MAX_NODES];
    uint8_t  relation[DISC_MAX_NODES][DISC_MAX_NODES];
    /* relation bits: 0x01=pub/sub match, 0x02=srv/cli match, 0x04=depends */
} TopologyGraph;

/* ── 变更回调 ──────────────────────────────────────────────── */

typedef void (*TopologyChangeCallback)(const TopologyGraph* graph,
                                       const NodeInfo* changed_node,
                                       bool joined,  /* true=joined, false=left/died */
                                       void* user_data);

/* ── DiscoveryManager ────────────────────────────────────── */

typedef struct DiscoveryManager DiscoveryManager;

/** 创建发现管理器 */
DiscoveryManager* discovery_create(const char* node_name, uint8_t capabilities);

/** 销毁（发送 GOODBYE + 清理） */
void discovery_destroy(DiscoveryManager* dm);

/** 启动发现服务（创建 socket + 心跳线程 + 接收线程） */
int discovery_start(DiscoveryManager* dm);

/**
 * 设置本节点对外提供的业务 TCP 端口。
 * 0 表示本节点未启用 TCP Transport；NetworkTransport 创建时会覆盖为
 * 实际监听端口。必须在多播 beacon 发出前设置。
 */
int discovery_set_unicast_port(DiscoveryManager* dm, uint16_t port);

/** 停止发现服务 */
void discovery_stop(DiscoveryManager* dm);

/** 广播本节点提供的 topic */
int discovery_advertise(DiscoveryManager* dm, const char* topic,
                        uint32_t type_id, uint8_t capabilities,
                        double freq_hz);

/** 取消广播 topic */
int discovery_unadvertise(DiscoveryManager* dm, const char* topic);

/** 获取当前拓扑快照（无锁，返回内部指针；多线程不安全） */
const TopologyGraph* discovery_get_topology(DiscoveryManager* dm);

/** 复制当前拓扑到 out（持 topo_mutex，线程安全） */
int discovery_copy_topology(const DiscoveryManager* dm, TopologyGraph* out);

/** 导出拓扑为 JSON（调用者需 free） */
char* discovery_export_json(DiscoveryManager* dm);

/** 打印拓扑到 stdout */
void discovery_print_graph(DiscoveryManager* dm);

/** 注册拓扑变更回调 */
void discovery_set_change_callback(DiscoveryManager* dm,
                                   TopologyChangeCallback cb, void* user_data);

/**
 * 等待依赖节点上线（阻塞 + 超时）。
 * @param deps      依赖节点名数组
 * @param dep_count 依赖数量
 * @param timeout_ms 超时（毫秒）
 * @return 0 = 全部上线, -1 = 超时
 */
int discovery_wait_for_deps(DiscoveryManager* dm, const char** deps,
                            int dep_count, uint32_t timeout_ms);

/**
 * 自动为跨进程的 pub/sub 匹配创建 IPC 通道。
 * @return 创建的通道数, -1 = 失败
 */
int discovery_create_ipc_channels(DiscoveryManager* dm, uint32_t max_depth);

/** 累计被拒绝的畸形/伪造不合规 beacon 数（可观测，不静默） */
uint64_t discovery_rejected_packets(const DiscoveryManager* dm);

/** 累计被 per-source 限速丢弃的 HELLO/QUERY 回复数 */
uint64_t discovery_rate_limited_packets(const DiscoveryManager* dm);

/** 本节点名（create 后不变，指针生命周期同 dm） */
const char* discovery_my_name(const DiscoveryManager* dm);

/** 本节点 pid */
uint32_t discovery_my_pid(const DiscoveryManager* dm);

/**
 * 查找发布指定 topic 的节点。
 * @return 节点数量
 */
int discovery_find_publishers(const TopologyGraph* g, const char* topic,
                              const NodeInfo** out, int max);

#ifdef __cplusplus
}
#endif

#endif /* DISCOVERY_H */
