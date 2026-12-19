#ifndef MONITOR_SERVER_H
#define MONITOR_SERVER_H

#include "message_bus.h"
#include "discovery.h"
#include "stats_bridge.h"
#include "monitor_freshness.h"
#include <stdbool.h>
#include <stdint.h>

/** Seconds without IPC data before the reconnect thread tears down and
 *  re-opens the channel (pipeline restart creates new shm/sem).
 *  单源定义见 monitor_freshness.h，此处保留旧名兼容 flowmond。 */
#define IPC_RECONNECT_STALE_SEC MONITOR_IPC_RECONNECT_STALE_SEC

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MonitorServer MonitorServer;

/** 创建内嵌 HTTP 监控服务器 */
MonitorServer* monitor_server_create(MessageBus* bus, DiscoveryManager* discovery,
                                     int port, const char* html_path);
/** 启动 (后台线程) */
void monitor_server_start(MonitorServer* ms);
/** 停止 */
void monitor_server_stop(MonitorServer* ms);
/** 销毁 */
void monitor_server_destroy(MonitorServer* ms);

/**
 * 注入来自其他进程的远程统计数据（跨进程 IPC bridge）。
 * 线程安全；由 flowmond IPC 接收线程调用。
 * @param ms   MonitorServer 实例
 * @param pkt  从 IPC 通道收到的 StatsPacket
 */
void monitor_server_inject_remote_stats(MonitorServer* ms, const StatsPacket* pkt);

/** Aggregate the latest remote packets for daemon status reporting. */
void monitor_server_get_remote_stats_summary(MonitorServer* ms,
                                             uint32_t* topic_count,
                                             uint64_t* publish_count,
                                             uint64_t* deliver_count,
                                             uint64_t* drop_count);

/**
 * 注入来自其他进程的完整 dashboard JSON（跨进程 IPC dashboard bridge）。
 * 线程安全；由 flowmond IPC 接收线程调用。
 * @param ms   MonitorServer 实例
 * @param json Null-terminated JSON string
 * @param len  Length of json
 */
void monitor_server_inject_dashboard_json(MonitorServer* ms,
                                          const char* json, size_t len);

/**
 * 返回自上次 dashboard JSON 注入以来的秒数。
 * 用于 IPC 重连线程判断 publisher 是否已重启。
 * @return 秒数，若从未注入则返回一个大值。
 */
double monitor_server_dashboard_age_sec(MonitorServer* ms);

/**
 * 返回自上次远程统计注入以来的秒数。
 * @return 秒数，若从未注入则返回一个大值。
 */
double monitor_server_stats_age_sec(MonitorServer* ms);

/**
 * 注入 IPC 订阅端健康（drop 计数/重连次数/降级标记），由
 * flowmond 的 dashboard/stats bridge 周期上报；monitor 在
 * /api/topology 信封与本地兜底视图中显式展示，降级不静默。
 */
void monitor_server_set_ipc_health(MonitorServer* ms, uint64_t drop_count,
                                   uint64_t reconnect_count, bool degraded);

/** ⑦ 新鲜度计数快照：拒收必须可观测，不许只进 stderr。
 *  dashboard 拒收按原因分账（非 JSON / schema / 生产者过旧或
 *  未来偏斜 / 乱序回放），remote stats 拒收与过期单独计数。 */
typedef struct {
    uint64_t dashboard_accepted;
    uint64_t dashboard_rejected_non_json;
    uint64_t dashboard_rejected_schema;
    uint64_t dashboard_rejected_stale_producer;
    uint64_t dashboard_rejected_out_of_order;
    uint64_t remote_accepted;
    uint64_t remote_rejected;
    uint64_t remote_expired;
    uint64_t remote_topic_count_clamped;
} MonitorFreshnessStats;

void monitor_server_get_freshness_stats(MonitorServer* ms,
                                        MonitorFreshnessStats* out);

/**
 * Readiness 判定（与 liveness 分开）：dashboard 快照新鲜
 * （生产时刻年龄 <= 生效 stale 阈值）且快照自报的节点健康
 * 无降级（metrics.degrade.level==0 且 timed_out_count==0 且
 * node_count>0 三字段齐全且 degrade.nodes[] 逐节点证据与
 * 汇总帧内对账一致（长度/计数/active + name 身份判重，
 * R4/R5，矛盾帧 degrade_inconsistent 不 ready）；快照未带
 * degrade / 字段残缺 / node_count==0 一律 degrade_unknown、
 * fail-closed 不 ready，
 * health 面以 degrade_level=-1 等明示未知——生产者省略字段
 * 不许拿到 ready，R3）。monitor_node 活着持续发帧但
 * 节点全死/降级时 not ready——ready 证明的是「数据新鲜且
 * 节点健康」，不只是生产者活着。ipc_degraded 单独暴露、
 * 拉低 status，但不单独否决 readiness（文件桥新鲜数据时
 * IPC 降级是链路问题而非数据问题）。
 * @param dashboard_age_sec 可空，写出当前 dashboard 年龄
 *                           （从未收到写大值）
 * @return true=ready
 */
bool monitor_server_is_ready(MonitorServer* ms, double* dashboard_age_sec);

#ifdef __cplusplus
}
#endif
#endif
