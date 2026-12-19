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
 *     v2（配 FLOW_NET_AUTH_PSK 时）尾部再加
 *      [boot_id(8B BE)|seq(8B BE)|HMAC-SHA256(32B)]
 *
 * 消息类型：HELLO(0)/HEARTBEAT(1)/GOODBYE(2)/QUERY(3)
 * 心跳间隔 2s，超时 10s 标记死亡
 *
 * ── 信任契约（④ 第一刀 + R2 + R13 签名）──────────────
 * 两种口径，create 时由环境变量定死、运行期不换
 * （env 须在 discovery_create 与 net_transport_create
 * 之前设置好，两对象各读一次，事后改 env 不生效）：
 * (a) 未配 FLOW_NET_AUTH_PSK：v1 未签名。CRC32 只防
 * 随机损坏、不是认证，同组播域内任何人都能伪造
 * beacon；本层靠严格校验 + 绑定收窄伪造面（精确长度、
 * 版本/类型/caps 校验、name/topic 强制 NUL 结尾、源
 * IP 以 recvaddr 为准、GOODBYE name+pid+源 IP+
 * unicast_port 四绑定、存活节点身份绑定、HELLO/QUERY
 * per-source 限速、自动 connect 前地址类别校验）。
 * 攻击者仍可伪造 HELLO 冒充新节点污染拓扑、触发对其
 * 自报单播 ip:port 的连接尝试。
 * (b) 配了 FLOW_NET_AUTH_PSK（与 TCP 数据面同钥、
 * 域分离子钥 HMAC(PSK,"kun-disc-auth-v1/key")，用户
 * 2026-12-19 拍板 env-only）：发 v2 签名 beacon
 * （尾部 boot_id 代际有序标识——墙钟毫秒高位 + 随
 * 机低位，重启后严格大于上一代——+ seq 单调 +
 * HMAC 覆盖域串与整包），只收 v2——伪造
 * HELLO/GOODBYE/QUERY、篡改任一字段、错钥签名一
 * 律拒绝计数（discovery_auth_rejected_packets）。
 * 防重放按 (name,pid) 记当前 boot 最大 seq、已见
 * 最大 boot 代际序 + 最近 8 个旧 boot 墓碑（每座
 * 带该代已见最大 seq）：同 boot seq 不增拒绝；boot
 * 大于已见最大代际为新代接受；boot 更旧者在当前
 * 代活跃期（节点超时窗内有拓扑接受包）一律拒绝
 * ——捕获的旧代包流逐包翻不回拓扑、旧代 GOODBYE
 * 杀不了当前代。当前代静默超过节点超时窗后才允
 * 许旧代切换（墙钟回拨/同毫秒重启使新代 boot 更
 * 小的恢复路径），且已见最大代际不回退，最新代
 * 回来即翻回、旧代随即再被拒，乒乓至多每静默
 * 窗一次。活跃/保留期时钟与代际切换只在拓扑接
 * 受该包后提交：身份冲突/拓扑满被拒、未匹配
 * GOODBYE、QUERY 只消费 seq，不刷新时钟、不切换
 * 代际——捕获冲突包流续不了活跃窗、未来代冲突
 * 包锁不死当前代。验签不过的包不进缓存（防未来
 * seq 毒化），拒绝计数
 * discovery_replay_rejected_packets。缓存至多 128
 * 身份，淘汰只选非存活且保留期时钟已满 120s 的
 * 最旧身份；保留期时钟只在拓扑接受包时刷新，拓
 * 扑外身份持续刷新包延长不了——洪水填满缓存不能
 * 立刻淘汰受害者再重放其古包，持续刷新也堵不住
 * 新身份准入超过保留期（自首次入缓存/最后拓扑
 * 接受起算）。新身份准入公平：末 16 槽为保留份
 * 额，只给来源（recvaddr）已占 48 个以下身份的
 * HELLO/HEARTBEAT 新身份；超份额来源的新身份被
 * 拒登记等待后按心跳重试、即使排到等待队列最老
 * 也不得占用空保留槽，QUERY/GOODBYE 新身份不占
 * 用保留槽，单来源洪水填不满缓存。保留区未满时
 * 超份额最老等待者有淘汰终局：不占空保留槽，改
 * 淘汰已满保留期的非存活身份准入（占用数不变、
 * 保留份额不减），等待不依赖缓存先被填满；无可
 * 淘汰者时继续靠心跳等待——拓扑至多 64 个存活
 * 身份而保留区下界 112，非存活身份的保留期时钟
 * 不被拓扑外刷新延长，身份不轮换复活刷新时钟时
 * 至多保留期量级出现可淘汰者。取舍明说：同一来
 * 源合法节点超过份额且总身份进入保留区时，其新
 * 节点会被拒并登记等待，靠淘汰终局或缓存满后等
 * 待 FIFO 准入，不保证空保留槽可用、准入可能延
 * 迟保留期量级。缓存满时可
 * 淘汰槽按 HELLO/HEARTBEAT 等待
 * 队列 FIFO 分配（等待靠心跳刷新、15s 无尝试过
 * 期、单来源至多 8 个等待者），错峰轮换新身份不
 * 得插队抢占等待中的合法新节点，合法等待者至多
 * 等到下一个可淘汰槽；无可淘汰者时新身份包拒绝
 * 计数、已知身份不受影响。多来源伪造源 IP 轮换
 * /预填等待队列不在保护内（签名不绑源 IP、同钥
 * 不分身份）。地平线有限：
 * 身份保留期后被淘汰或接收方重启后首见古包仍可
 * 能被当新包（幽灵靠节点超时自愈）；不宣称根除
 * 超地平线重放。env 在场（含空串/
 * 纯空白/超界）即校验，非法 discovery_create 直接
 * 失败 fail-closed，不静默退回未签名。
 * 混部即分区（明说）：配钥节点拒 v1、未配钥节点拒
 * v2，双方互不可见——升级必须全队同升同配钥，无
 * 静默兼容开关。经 net_transport_set_auth_psk API
 * 配钥而 env 未设的部署，discovery 仍是未签名口径
 * (a)（env-only 的已知面）：要 discovery 与数据面
 * 同口径必须改走 env。
 * 签名边界：证明持钥者著述了 name/pid/port/topics，
 * 不证明源 IP 归属（源 IP 仍以 recvaddr 为准、身份
 * 绑定继续分工），同钥不区分节点身份，活中继（实时
 * 转发新鲜 beacon）不在保护内，弱 PSK 可离线爆破
 * 须用高熵随机串。name+pid 须全队唯一：同名同 pid
 * 的两个活实例不同 boot 会互斥（后到代际使先到代际
 * 进墓碑），属身份配置错误。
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

/**
 * 创建发现管理器。失败返回 NULL（内存/socket 失败，
 * 或 FLOW_NET_AUTH_PSK 在场但非法时 fail-closed）：
 * 调用方必须检查并贯穿失败（退出/报错），不得带
 * NULL 继续启动——那等于配钥意图下静默无发现运行。
 */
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

/** 广播本节点提供的 topic。线程安全（⑯ R12）：满额判定与追加
 * 同在 topo_mutex 临界区内，并发抢最后一槽恰一个成功、其余
 * 返回 ERR_INVALID_PARAM，总数恒 <= DISC_MAX_TOPICS_PER_NODE。 */
int discovery_advertise(DiscoveryManager* dm, const char* topic,
                        uint32_t type_id, uint8_t capabilities,
                        double freq_hz);

/** 取消广播 topic */
int discovery_unadvertise(DiscoveryManager* dm, const char* topic);

/** 本节点已广播的同名 topic 条目数（⑯ R11）：advertise 前后
 * 计数差才是真实新增——满额时 advertise 失败新增 0 条，
 * 调用方不得按「打算新增」记账，cleanup 会误删既有条目。
 * dm/topic 空返回 -1。 */
int discovery_count_advertised(DiscoveryManager* dm, const char* topic);

/** 按 topic+type_id+frequency_hz 精确撤销最后一条匹配条目
 * （⑯ R11）：同名条目可多条（transport 内部一条 freq=0 +
 * 节点显式一条带频率），按名删首条会删掉更早的既有条目；
 * 本世新增的在尾部，删最后一条匹配才绑真实新增。
 * 删到返回 0，无匹配返回 -1。 */
int discovery_unadvertise_matching(DiscoveryManager* dm, const char* topic,
                                   uint32_t type_id, double frequency_hz);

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

/** 累计因混部版本（配钥收 v1/未配钥收 v2）或 HMAC
 *  验不过被拒绝的 beacon 数（同时计入 rejected 总数） */
uint64_t discovery_auth_rejected_packets(const DiscoveryManager* dm);

/** 累计因防重放（同 boot seq 不增/旧 boot 重放）被
 *  拒绝的 beacon 数（同时计入 rejected 总数） */
uint64_t discovery_replay_rejected_packets(const DiscoveryManager* dm);

/** 本节点名（create 后不变，指针生命周期同 dm） */
const char* discovery_my_name(const DiscoveryManager* dm);

/** 本节点 pid */
uint32_t discovery_my_pid(const DiscoveryManager* dm);

/**
 * IPC channel creation counters: cumulative created vs degraded
 * (open failed after retry). Degradation is stats-visible, not
 * only logged. Either out pointer may be NULL.
 */
void discovery_ipc_stats(DiscoveryManager* dm, int* created, int* degraded);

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
