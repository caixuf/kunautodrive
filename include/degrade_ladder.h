#ifndef DEGRADE_LADDER_H
#define DEGRADE_LADDER_H

/**
 * @file degrade_ladder.h
 * @brief 降级阶梯 — L0 全功能 → L1 降级 → L2 MRM → L3 立即停
 *
 * 三层消费（§11.2）：
 *   1. Supervisor — 监控节点健康，自动定级递进
 *   2. 各层策略接口 — degrade_layer_action() 告知当前层该做什么
 *   3. 原因码上报 — 谁触发了降级、为什么
 *
 * 使用方式：
 *   // Supervisor 端（monitor_node 或独立线程）：
 *   degrade_supervisor_record_heartbeat("planning_node", now_ms);
 *   degrade_supervisor_record_heartbeat("control_node", now_ms);
 *   degrade_supervisor_tick(now_ms);  // 检查超时
 *
 * 契约（③ 是健康/降级判死的单一权威，2026-12-18 第一刀钉死）：
 *   - 判死阈值只在本头文件定义一处（DEGRADE_HB_* / DEGRADE_RECOVERY_*），
 *     其它模块不得再写第二套数字。⑦ monitor 只负责周期调用 tick 并导出
 *     快照，不自设判死阈值；dashboard 的 cache stale 是展示新鲜度、不是
 *     判死。① IPC 的 5s 消息新鲜度门管"数据是否陈旧"，与本模块的
 *     "节点是否活着"正交，两者不互相替代。
 *   - 时基：所有 now_ms 必须是 monotonic 墙钟毫秒
 *     （clock_now_monotonic_wall_us()/1000），不得传仿真时钟——仿真暂停
 *     时判死必须继续走，FAST_TIME 下阈值语义不得被压缩。tick 收到倒退
 *     的 now_ms 直接忽略（防时基误接把全员判健康）。
 *   - 恢复分权：降级按来源（reason）独立记账，谁触发谁的恢复条件满足
 *     才清。心跳类 reason（*_TO / HEARTBEAT）可由 supervisor 在全员
 *     心跳健康持续 DEGRADE_RECOVERY_HEALTHY_MS 后自动恢复（仅 L1/L2）；
 *     collision / localization / large_cte / manual 永远不被心跳健康
 *     一刀切清掉，只能由触发方在条件消失后 degrade_recover_reason()，
 *     或车辆停稳满 DEGRADE_STALL_RECOVERY_MS 后 degrade_recover_stalled()
 *     （仅 collision 与心跳类可走停稳路径，且心跳类要求全员心跳新鲜；
 *     localization/manual/large_cte 停稳也不清）。L3 不走 supervisor
 *     自动恢复，必须停稳门禁或触发方显式恢复。
 *   - 没有无条件 clear API：旧 degrade_clear() 会清零心跳表让死节点
 *     永不超时、且任意调用方能清掉任意来源的降级，已删除。
 *
 *   // 消费者端（control_node / planning_node）：
 *   DegradeAction action = degrade_layer_action("control_node");
 *   if (action.disable_lane_change) { ... }
 *   if (action.speed_limit > 0) { target_speed = min(target_speed, action.speed_limit); }
 *   if (action.mrm_stop) { target_speed = 0; }
 *   if (action.immediate_stop) { emergency_brake(); }
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ══════════════════════════════════════════════════════════ */
/*  降级等级                                                     */
/* ══════════════════════════════════════════════════════════ */

#define DEGRADE_L0       0   /**< 全功能 */
#define DEGRADE_L1       1   /**< 降级：禁变道、限速、加大安全余量 */
#define DEGRADE_L2       2   /**< MRM：车道内减速停车 */
#define DEGRADE_L3       3   /**< 立即停 */

/* ══════════════════════════════════════════════════════════ */
/*  降级原因码                                                    */
/* ══════════════════════════════════════════════════════════ */

#define DEGRADE_REASON_NONE         0   /**< 无降级 */
#define DEGRADE_REASON_PLANNING_TO  1   /**< 规划节点超时 */
#define DEGRADE_REASON_CONTROL_TO   2   /**< 控制节点超时 */
#define DEGRADE_REASON_FUSION_TO    3   /**< 融合节点超时 */
#define DEGRADE_REASON_SENSOR_TO    4   /**< 传感器节点超时 */
#define DEGRADE_REASON_LARGE_CTE    5   /**< 横向误差持续超标 */
#define DEGRADE_REASON_COLLISION    6   /**< 碰撞风险 */
#define DEGRADE_REASON_LOCALIZATION 7   /**< 定位发散 */
#define DEGRADE_REASON_MANUAL       8   /**< 手动触发 */
#define DEGRADE_REASON_HEARTBEAT    9   /**< safety_control 数据超时 >1s 视为全线失联 */
#define DEGRADE_REASON_MAX          9   /**< 原因码上界（内部记账数组尺寸） */

/* ══════════════════════════════════════════════════════════ */
/*  判死/恢复阈值（单一权威，只许在这里改数字）                     */
/* ══════════════════════════════════════════════════════════ */

#define DEGRADE_HB_TIMEOUT_MS        500   /**< 心跳年龄超此值进入超时确认窗 */
#define DEGRADE_HB_CONFIRM_MS        150   /**< 超时再持续此久才确认（去抖） */
#define DEGRADE_HB_LOST_MS           2000  /**< 心跳年龄超此值判失联 */
#define DEGRADE_RECOVERY_HEALTHY_MS  3000  /**< 全员心跳健康持续此久才自动恢复心跳类 L1/L2 */
#define DEGRADE_STALL_RECOVERY_MS    3000  /**< 车辆停稳持续此久才允许停稳恢复（MRM 完成） */

/* ══════════════════════════════════════════════════════════ */
/*  降级状态（全局共享）                                          */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    volatile int32_t degrade_level;          /**< 当前降级等级 0-3 */
    volatile int32_t degrade_reason;         /**< 降级原因码 */
    volatile int64_t degrade_timestamp_ms;   /**< 降级时间戳 (ms) */
    /* L1 参数 */
    volatile int32_t l1_disable_lane_change; /**< 禁变道 */
    volatile double  l1_speed_limit;         /**< 速度限制 (m/s), 0=不限 */
    volatile double  l1_safety_margin;       /**< 安全余量倍率 */
} DegradeState;

/* ══════════════════════════════════════════════════════════ */
/*  各层消费输出                                                  */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    bool disable_lane_change;   /**< 禁变道 */
    bool mrm_stop;              /**< MRM 减速停车 */
    bool immediate_stop;        /**< 立即紧急停 */
    double speed_limit;         /**< 速度限制 (m/s), 0=不限 */
    double safety_margin;       /**< 安全余量倍率 (>=1.0) */
    int    degrade_level;       /**< 当前等级（调试用） */
    int    degrade_reason;      /**< 原因码 */
} DegradeAction;

/* ══════════════════════════════════════════════════════════ */
/*  全局状态 API                                                  */
/* ══════════════════════════════════════════════════════════ */

DegradeState* degrade_global_state(void);

/**
 * 按来源记账升级：同一 reason 只升不降，不同 reason 独立记账，当前
 * 等级 = 所有活跃 reason 的最高等级。低等级的新 reason 不会把已有
 * 高等级覆写掉，高等级 reason 被恢复后等级回落到次高活跃 reason。
 * 时间戳由 monotonic 墙钟填写。
 */
void degrade_set_level(int level, int reason);

/**
 * 与 degrade_set_level() 相同，但调用方提供 monotonic 墙钟毫秒，供
 * supervisor 和可复现的故障注入测试写入可审计的 transition 时间。
 */
void degrade_set_level_at(int level, int reason, int64_t now_ms);

/** 该 reason 是否心跳类（节点超时/失联，可被心跳健康自动恢复）。 */
bool degrade_reason_is_heartbeat_class(int reason);

/**
 * 触发方显式恢复：只清掉指定 reason 的记账，其它来源的降级不受影响。
 * 调用方必须已确认该 reason 的触发条件消失（如 fusion 定位恢复可信）。
 * @return 该 reason 原本活跃且已被清掉返回 true，否则 false。
 */
bool degrade_recover_reason(int reason, int64_t now_ms);

/**
 * 停稳恢复（MRM 完成门禁）：调用方（control）确认车辆已停稳持续
 * DEGRADE_STALL_RECOVERY_MS 后调用。门禁规则：
 *   - 活跃 reason 含 localization / manual / large_cte → 拒绝（false），
 *     这些必须由触发方 degrade_recover_reason()，停稳不证明条件消失；
 *   - 心跳类 reason 要求全部已注册节点心跳新鲜（年龄 <=
 *     DEGRADE_HB_TIMEOUT_MS），有死节点则拒绝——停稳不清死节点；
 *   - collision 在停稳后可清（MRM 已完成；风险若仍在，safety_control
 *     会重新升级）。
 * 全部通过才清掉所有活跃 reason。
 * @return 已恢复到 L0 返回 true，被门禁拒绝返回 false。
 */
bool degrade_recover_stalled(int64_t now_ms);

/* ══════════════════════════════════════════════════════════ */
/*  各层消费 API — 输入 degrade_level，输出该层该做什么           */
/* ══════════════════════════════════════════════════════════ */

/**
 * 根据当前降级等级，输出该层应采取的动作。
 * 各节点独立调用，不阻塞。
 */
DegradeAction degrade_layer_action(void);

/* ══════════════════════════════════════════════════════════ */
/*  Supervisor API — 健康监控 + 自动递进                          */
/* ══════════════════════════════════════════════════════════ */

/* supervisor 最大监控节点数。
 * 为什么从 16 提到 32：默认 pipeline.json 是 **19 个节点**，而 watchdog 覆盖
 * 范围正在从 3 个（control/fusion/planning）扩到全部安全相关节点。16 会让
 * 第 17 个起的心跳**静默丢弃**（旧实现是 `return` 不报错），恰好又是本仓库
 * 反复出现的"最贵的失败形态"。取 32 与 HEALTH_MAX_NODES 对齐。 */
#define DEGRADE_MAX_NODES 32   /**< supervisor 最大监控节点数 */
#define DEGRADE_NODE_NAME_LEN 32

/**
 * 记录某节点的心跳。
 * @param node_name 节点名称，如 "planning_node"
 */
void degrade_supervisor_record_heartbeat(const char* node_name,
                                          int64_t now_ms);

/**
 * Supervisor 滴答：检查所有节点超时，自动递进等级。
 * 建议 20Hz 调用（与 control 同频）。
 *
 * 超时策略（阈值见 DEGRADE_HB_*，单一权威）：
 *   - 单节点超时确认 → L1
 *   - 单节点失联 → L2
 *   - 多节点同时超时确认 → L2
 *   - 多节点同时失联 → L3
 * 自动恢复：全员心跳健康持续 DEGRADE_RECOVERY_HEALTHY_MS 后，只清
 * 心跳类 L1/L2 记账；非心跳类与 L3 不在此清（见文件头恢复分权）。
 *
 * @param now_ms monotonic 墙钟毫秒；倒退的 now_ms 被忽略
 */
void degrade_supervisor_tick(int64_t now_ms);

/**
 * 获取 supervisor 监控摘要（调试输出）。
 */
int degrade_supervisor_summary(char* buf, int buf_size);

/**
 * 降级原因码 → 稳定字符串（"planning_timeout" / "heartbeat_lost" / "none" …）。
 *
 * 为什么需要：原因码此前只在 degrade_supervisor_summary() 里被转成**人类可读**
 * 文本，评估器/CI 无从按名字断言"哪一类故障走了哪条降级路径"。这里是唯一
 * 事实源，PEM 与拓扑 JSON 都复用它（勿在别处再写第二份 switch）。
 */
const char* degrade_reason_name(int reason);

/**
 * 单个受监控节点的健康快照（供 monitor 导出到拓扑 JSON）。
 */
typedef struct {
    char    name[DEGRADE_NODE_NAME_LEN];
    int64_t last_heartbeat_ms;   /**< 上次心跳 (ms)，0 = 未注册 */
    int64_t age_ms;              /**< now - last_heartbeat_ms，未注册为 -1 */
    bool    timed_out;           /**< 已确认超时（>500ms 且再持续 150ms）*/
    bool    lost;                /**< 失联（age > 2000ms）*/
} DegradeNodeHealth;

/**
 * 拷贝受监控节点健康表。
 * @param out      输出数组（可为 NULL，仅取数量）
 * @param max      数组容量
 * @param now_ms   当前时间 (ms)，用于计算 age_ms
 * @return 写入的条目数（<= max）
 */
int degrade_supervisor_node_health(DegradeNodeHealth* out, int max, int64_t now_ms);

/**
 * 受监控节点总数（与 degrade_supervisor_node_health 的返回语义一致）。
 */
int degrade_supervisor_node_count(void);

#ifdef __cplusplus
}
#endif

#endif /* DEGRADE_LADDER_H */
