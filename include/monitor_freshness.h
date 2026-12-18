#ifndef MONITOR_FRESHNESS_H
#define MONITOR_FRESHNESS_H

#include <math.h>
#include <stdlib.h>

/**
 * @file monitor_freshness.h
 * @brief ⑦ 监控新鲜度/判死阈值单源表（2026-12-18 第一刀）
 *
 * 为什么单独一份表：同一句「数据还活着吗」此前至少五套阈值散在
 * monitor_server.c / flowmond.c / health.c / degrade_ladder.c /
 * ipc_channel.h 里，各自改数互不知情。本表把 ⑦ 自己拥有的阈值
 * 收敛到一处定义，并把与邻居模块的关系写清；邻居的阈值仍由
 * 邻居头文件拥有，本表只引用对账、不复制第二份定义。
 *
 * 权威分工（与 ③ fix-degrade-gate 契约一致）：
 *   - 节点存活/降级判死权威是 ③ degrade supervisor：
 *     DEGRADE_HB_TIMEOUT_MS=500 / CONFIRM=150 / LOST=2000 /
 *     RECOVERY_HEALTHY_MS=3000（include/degrade_ladder.h，③ 分支
 *     落地；本分支基于 ① ba7c7232，合并顺序 ①→⑦，③ 合入后
 *     数值以该头为准）。⑦ 只周期 tick + 导出快照，不自设判死
 *     阈值，更不许用展示新鲜度去清降级。
 *   - health 面判死 5s（src/core/health.c），与 ③ 正交的节点
 *     健康展示口径。
 *   - ① IPC 单条消息新鲜度门 5s
 *     （IPC_CHANNEL_MAX_MESSAGE_AGE_SEC，include/ipc_channel.h），
 *     管数据陈旧；发布者心跳超时 15s
 *     （IPC_CHANNEL_OWNER_HEARTBEAT_TIMEOUT_SEC=3×5s）管存活。
 *   - 本表阈值只管 ⑦ 展示缓存与 readiness：dashboard 快照多旧
 *     标 stale、多旧丢弃、remote stats 多久过期、flowmond 多久
 *     无数据触发 IPC 重连。它们不是节点判死，不得反向驱动 ③。
 *
 * 时基：age 一律 monotonic 墙钟（clock_now_monotonic_wall_us），
 * 生产者时间戳是 realtime 秒（dashboard JSON "timestamp" /
 * StatsPacket.producer_timestamp_sec），注入时换算成 monotonic
 * 锚点后只随墙钟增长，仿真时钟暂停/冻结不影响（① R2 H2）。
 *
 * 生产者信任边界（R2 明说）：dashboard `self` 与 stats
 * `source_name` 都是生产者自报，IPC 通道无生产者身份认证，
 * 信任域 = 同机同 uid 能写 SHM 的进程。⑦ 的 schema/时间戳/
 * 全局单调门只能挡陈旧回放、乱序与畸形负载，挡不住同 uid
 * 进程冒充生产者发新鲜帧；那是部署隔离问题，不在本表假装
 * 解决。dashboard 缓存是单槽、单生产者权威：异 self 帧也
 * 受全局 timestamp 单调约束，旧帧不得盖新帧，新生产者接管
 * 须发更新的帧或等上一帧 stale 后重锚。
 */

/** dashboard 缓存超过此秒数标 stale（容忍短暂 IPC 抖动）。
 *  同时是生产者时间戳最大可接受年龄：注入时生产时刻已老于
 *  此值的快照直接拒收，不刷新 live。 */
#define MONITOR_DASHBOARD_STALE_SEC            15

/** dashboard 缓存超过此秒数丢弃，落回本地兜底视图（标
 *  source=local-fallback, stale=true）。保留旧帧防拓扑闪烁，
 *  但必须带 stale 标记，不得冒充 live。 */
#define MONITOR_DASHBOARD_DROP_SEC             300

/** 生产者时间戳允许的未来偏斜（同机 realtime 时钟误差余量）。
 *  超过此值的未来时间戳拒收，防伪造未来帧把 age 钉在 0。 */
#define MONITOR_PRODUCER_FUTURE_SKEW_SEC       2

/** remote stats 源超过此秒数无新包即过期：summary/SSE 不再
 *  计入，死进程计数不得永远累加。stats 约 10Hz 上报，15s
 *  与 dashboard stale 同口径。 */
#define MONITOR_REMOTE_STATS_STALE_SEC         15

/** remote stats 过期阈值生效值（R4 单源）：flowmond
 * (monitor_server.c) 与 monitor_node 两份过期逻辑共用本函数，
 * 不再一侧读 env、一侧用常量导致同一死源两面过期时刻分叉。
 * env FLOWMOND_REMOTE_STATS_STALE_SEC 覆盖，钳 1..300，非法/
 * 越界/尾随垃圾回默认（配置写错的 WARN 由 monitor_server_create
 * 的 env_sec_clamped 出声，本函数只算值不刷屏）。每次调用现读
 * env：env 是启动配置，两进程同 env 即同阈值；调用方每轮
 * 过期扫描只取一次快照（R5），同轮所有源用同一阈值判过期，
 * 不在循环内逐源现读。 */
static inline double monitor_remote_stats_stale_sec(void) {
    const char* v = getenv("FLOWMOND_REMOTE_STATS_STALE_SEC");
    if (!v || !v[0]) return (double)MONITOR_REMOTE_STATS_STALE_SEC;
    char* end = NULL;
    double d = strtod(v, &end);
    if (end != v) {
        while (*end == ' ' || *end == '\t') end++;
    }
    if (end == v || *end != '\0' || !isfinite(d) || d < 1.0 || d > 300.0)
        return (double)MONITOR_REMOTE_STATS_STALE_SEC;
    return d;
}

/** flowmond IPC 重连判死：dashboard/stats 通道超过此秒数无
 *  新数据，拆订阅重连（发布者重启换段）。与 ① 消息新鲜度门
 *  5s 同值同义：通道静默 5s 即认为对端已换代或已死。 */
#define MONITOR_IPC_RECONNECT_STALE_SEC        5

/** flowmond 文件桥接巡检：IPC dashboard 年龄小于此秒数视为
 *  IPC 正常，文件桥降为低频巡检且不注入，避免双源打架。 */
#define MONITOR_FILE_BRIDGE_IPC_ALIVE_SEC      2

/** health 面节点心跳判 stale 阈值（src/core/health.c 引本表，
 *  不再裸写 5000000）。与 ③ 判死正交：这是展示健康口径。 */
#define MONITOR_HEALTH_STALE_SEC               5

/** health 面最近错误窗口：窗口内有错误报 HEALTH_ERROR。 */
#define MONITOR_HEALTH_ERROR_WINDOW_SEC        5

/** exec 类路由（modelctl/opsctl/incident trace fork+exec Python）
 *  生命周期上界（R3）：子进程超过此秒数未退出即整组 SIGKILL
 *  并回 504，不许挂死脚本永久占 handler 线程+fd。30s 覆盖
 *  opsctl 内部 bag_info 的 20s 子超时；env
 *  FLOWMOND_EXEC_TIMEOUT_SEC 可覆盖（钳 1..120，测试用）。 */
#define MONITOR_EXEC_TIMEOUT_SEC               30

/** exec 并发上限：超限回 503，不排队。防重复请求 fork 耗尽。 */
#define MONITOR_EXEC_MAX_CONCURRENT            4

/** exec 输出上限：超过显式回 502，不静默截断后回 200 冒充
 *  完整 JSON。incident trace 摘要体量大，单独放宽。 */
#define MONITOR_EXEC_MAX_OUTPUT_BYTES          (256 * 1024)
#define MONITOR_INCIDENT_MAX_OUTPUT_BYTES      (4 * 1024 * 1024)

#endif /* MONITOR_FRESHNESS_H */
