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
 *     时判死必须继续走，FAST_TIME 下阈值语义不得被压缩。tick / 恢复 /
 *     心跳 / set_level_at 共用同一时基守卫（见 DEGRADE_TIMEBASE_SKEW_MS）：
 *     过去的 now（倒退超过容忍窗）拒绝恢复、忽略 tick，绝不把全员年龄
 *     clamp 成 0 判健康；未来的 now 超前容忍窗拒绝恢复并计数打日志。
 *     离谱未来只锚真实 monotonic 墙钟判定（now > 真实墙钟 + 容忍窗），
 *     不看守卫参考——参考可被 +容忍窗步进渐进棘轮毒化（FAST_TIME 仿真
 *     时钟小步加速正是此形态），锚墙钟后棘轮上限被钉死在墙钟+容忍窗，
 *     且守卫参考本身永不超过真实墙钟，真实 tick 不会被毒化参考判倒退。
 *     合成时间轴（测试/回放）远小于真实墙钟，不触发离谱判定；要跑
 *     超前于墙钟的合成轴必须显式登记，不得靠参考自证。未来心跳离谱
 *     时钳制，容忍窗内未来心跳年龄为负按不新鲜处理。tick 倒退、过去
 *     心跳被忽略同样计数出声（degrade_timebase_reject_count）。
 *   - 恢复分权：降级按来源（reason）独立记账，谁触发谁的恢复条件满足
 *     才清。心跳类 reason（*_TO / HEARTBEAT）可由 supervisor 在全员
 *     心跳健康持续 DEGRADE_RECOVERY_HEALTHY_MS 后自动恢复（仅 L1/L2）；
 *     collision / localization / large_cte / manual 永远不被心跳健康
 *     一刀切清掉，只能由触发方在条件消失后 degrade_recover_reason()，
 *     或车辆停稳满 DEGRADE_STALL_RECOVERY_MS 后 degrade_recover_stalled()
 *     （仅 collision 与心跳类可走停稳路径，且停稳恢复一律要求全员
 *     心跳新鲜、与活跃 reason 类别无关——死节点在场时 collision 也不
 *     清，清不清不取决于 tick 是否恰好跑过把死节点记成心跳类账；
 *     localization/manual/large_cte 停稳也不清；supervisor 心跳表为空
 *     时停稳恢复一律拒绝——没人上报的系统不许靠停稳清降级，collision
 *     只能走触发方 recover_reason）。L3 不走 supervisor 自动恢复，必须
 *     停稳门禁或触发方显式恢复。自动恢复的"持续健康"必须有观测密度
 *     支撑：tick 间隔超过稀疏门时健康窗重新计时，稀疏 tick 只比首尾
 *     时间戳不算持续观测；健康窗内还须至少
 *     DEGRADE_RECOVERY_MIN_OBSERVATIONS 次健康 tick 观测——0.2Hz 这类
 *     周期长于恢复窗的配置下，首尾两个 tick 跨度再长也只是两次观测，
 *     不许靠端点时间戳自动恢复（观测数攒够才恢复，fail-safe 延迟）。
 *     计数观测还须分布：相邻计数观测间隔至少
 *     DEGRADE_RECOVERY_MIN_OBS_INTERVAL_MS，窗首簇集攒数 + 窗尾单个
 *     端点不算持续观测（R6：密度是分布不是个数）。健康跨度达到
 *     DEGRADE_RECOVERY_HEALTHY_MS 即满足时长（>=，1Hz tick 在
 *     0/1000/2000/3000ms 四次观测满窗恢复，有效窗就是名义窗）。
 *     健康观测还须在场证明（R8）：至少一名节点已上报、期望节点无
 *     未上报条目（含启动宽限内与作用域未证明）、已上报心跳全部
 *     新鲜——宽限只免判死、不证明在场，全队零心跳不等于全员健康，
 *     自动恢复与停稳门禁同一语义；无在场证明的 tick 不累计健康窗。
 *     稀疏门相对声明周期判定——monitor 必须用
 *     degrade_supervisor_declare_tick_period_ms() 声明自己的 tick 周期，
 *     有效门 = max(DEGRADE_TICK_MAX_GAP_MS, 2×声明周期)；未声明时门
 *     为 DEGRADE_TICK_MAX_GAP_MS（500ms），1Hz tick 的 embedded 模式
 *     若不声明，每 tick 都重置健康窗、自动恢复永不触发（R3 活性回归）。
 *     声明是单所有者：已有声明时异值重声明被拒绝（返回 -1、原声明
 *     保留），同值重声明幂等。所有权是身份不是值（R6）：
 *     degrade_supervisor_claim_tick_period_ms() 返回 owner token，
 *     只有持 token 者 release 才释放自己那一份（同值多 claim 引用
 *     计数）；被拒的双 monitor cleanup 无 token、清不掉在跑一方的
 *     声明。旧 declare(<=0) 无身份清除只清旧式声明，存在 token
 *     claim 时拒绝（返回 -1）。
 *     "全员新鲜"覆盖已注册节点 + 期望节点注册表（R6 第二块）：
 *     degrade_supervisor_expect_node() 登记的节点从未上报心跳也
 *     可见——启动宽限 DEGRADE_EXPECTED_STARTUP_GRACE_MS 后按同一
 *     超时/失联阈值判死，停稳门禁同样按不新鲜拒绝。期望清单由
 *     pipeline 配置（monitor 参数 expected_heartbeat_nodes）给出，
 *     不写死在代码里（各 pipeline 在场节点不同）。作用域明说：
 *     supervisor 表是同进程状态，期望缺席只在本进程已收到过任一
 *     心跳（证明心跳生产者与 supervisor 同进程）后才计数判死——
 *     multi 进程模式下 monitor 进程表恒空，不许把跨进程不可见
 *     误判成全队缺席（多进程可见性仍是登记项）；全队从未上报
 *     任一心跳的极端形态因此仍不可见，不冒充已闭环。未配置期望
 *     清单时从未启动的节点仍不可见，monitor init 须出声。
 *   - 没有无条件 clear API：旧 degrade_clear() 会清零心跳表让死节点
 *     永不超时、且任意调用方能清掉任意来源的降级，已删除。
 *   - 恢复分权是接口级强制、不是调用方自觉：心跳类 reason 禁止走
 *     degrade_recover_reason()（直接拒绝），只能 supervisor 心跳健康
 *     自动恢复（L1/L2）或停稳门禁（新鲜度校验）清；非心跳类只能触发方
 *     degrade_recover_reason() 或停稳门禁（仅 collision）。信任边界：
 *     本 API 是同进程接口、无调用方身份认证，进程内任意代码都能调用；
 *     分权防的是"清错对象/绕过新鲜度门禁"，不防同进程恶意代码。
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
#define DEGRADE_REASON_HEARTBEAT    9   /**< safety_control 数据超时（DEGRADE_HB_LOST_MS）视为全线失联 */
#define DEGRADE_REASON_NODE_TO     10   /**< 通用节点心跳超时（无专属原因码的节点，不再错报 control） */
#define DEGRADE_REASON_MAX         10   /**< 原因码上界（内部记账数组尺寸） */

/* ══════════════════════════════════════════════════════════ */
/*  判死/恢复阈值（单一权威，只许在这里改数字）                     */
/* ══════════════════════════════════════════════════════════ */

#define DEGRADE_HB_TIMEOUT_MS        500   /**< 心跳年龄超此值进入超时确认窗 */
#define DEGRADE_HB_CONFIRM_MS        150   /**< 超时再持续此久才确认（去抖） */
#define DEGRADE_HB_LOST_MS           2000  /**< 心跳年龄超此值判失联 */
#define DEGRADE_RECOVERY_HEALTHY_MS  3000  /**< 全员心跳健康持续此久才自动恢复心跳类 L1/L2 */
#define DEGRADE_STALL_RECOVERY_MS    3000  /**< 车辆停稳持续此久才允许停稳恢复（MRM 完成） */
#define DEGRADE_TIMEBASE_SKEW_MS     1000  /**< 时基守卫容忍窗：now 与守卫参考相差超此值判时基误接 */
#define DEGRADE_RAW_CMD_TIMEOUT_MS   DEGRADE_HB_LOST_MS /**< safety raw_cmd 超时与失联阈值同源（2s） */
#define DEGRADE_TICK_MAX_GAP_MS      DEGRADE_HB_TIMEOUT_MS /**< 稀疏门下限：tick 间隔超有效门健康窗重置（有效门见 declare_tick_period） */
#define DEGRADE_TICK_PERIOD_MAX_MS   DEGRADE_RECOVERY_HEALTHY_MS /**< 声明周期上限：周期长于恢复窗时"持续观测"无从谈起，声明再大也按此封顶（门=2×上限仍覆盖 0.2Hz） */
#define DEGRADE_RECOVERY_MIN_OBSERVATIONS 4 /**< 自动恢复健康窗内最少计数健康 tick 观测次数：1Hz tick 在 0/1000/2000/3000ms 四次观测满窗；0.2Hz 首尾两 tick 跨 5s 也只有 2 次，不算持续观测 */
#define DEGRADE_RECOVERY_MIN_OBS_INTERVAL_MS (DEGRADE_RECOVERY_HEALTHY_MS / (DEGRADE_RECOVERY_MIN_OBSERVATIONS - 1) / 2) /**< 相邻计数观测最小间隔（500ms）：窗首簇集攒数不算分布，250ms 稠密 tick 每隔一次计数、1Hz/0.2Hz 每次都计数 */
#define DEGRADE_EXPECTED_STARTUP_GRACE_MS 5000 /**< 期望节点启动宽限：登记后此窗内未上报不判死（节点启动先后），宽限后按 DEGRADE_HB_TIMEOUT_MS/LOST_MS 同阈值判超时/失联 */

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
    volatile int64_t projection_seq;         /**< 投影序号：奇数=写入中，偶数=稳定（防撕裂读） */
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

/** 直读投影（const：接口级禁止直写绕过记账）。字段仍可能跨代撕裂，
 * 只许单线程测试/调试；生产读者必须走 degrade_snapshot()。 */
const DegradeState* degrade_global_state(void);

/**
 * 一致性快照：与所有写者（set/recover/tick/heartbeat）共用同一把内部
 * mutex，读出的一组投影字段必然同代自洽，多写者交错也不会撕裂。
 * 生产读者必须走 snapshot；直读 degrade_global_state()（const）字段
 * 仍可能撕裂，只许单线程测试/调试用。projection_seq 在锁内递增，仅作代际
 * 标记，不再承担一致性保证。
 */
void degrade_snapshot(DegradeState* out);

/** 时基守卫拒绝/钳制累计次数（可观测性：时基误接必须出声且可数）。 */
int64_t degrade_timebase_reject_count(void);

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
 * 心跳类 reason（*_TO / HEARTBEAT / NODE_TO）禁止走此 API——心跳恢复
 * 必须由 supervisor 健康窗口或停稳新鲜度门禁证明，直接拒绝返回 false。
 * now_ms 过时基守卫：过去/未来超容忍窗拒绝（计数+日志）。
 * @return 该 reason 原本活跃且已被清掉返回 true，否则 false。
 */
bool degrade_recover_reason(int reason, int64_t now_ms);

/**
 * 停稳恢复（MRM 完成门禁）：调用方（control）确认车辆已停稳持续
 * DEGRADE_STALL_RECOVERY_MS 后调用。门禁规则：
 *   - 活跃 reason 含 localization / manual / large_cte → 拒绝（false），
 *     这些必须由触发方 degrade_recover_reason()，停稳不证明条件消失；
 *   - 一律要求全部已注册节点心跳新鲜（年龄 <= DEGRADE_HB_TIMEOUT_MS），
 *     与活跃 reason 类别无关：有死节点则拒绝，collision 也不清——
 *     清不清不取决于 tick 是否恰好跑过把死节点记成心跳类账；
 *   - collision 在停稳后可清（MRM 已完成；风险若仍在，safety_control
 *     会重新升级）。
 * 全部通过才清掉所有活跃 reason。心跳表为空按不新鲜处理（没人上报
 * 不等于全员健康），且空表时停稳恢复一律拒绝（含 collision-only）。
 * now_ms 过时基守卫：过去/未来超容忍窗拒绝。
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
 * @param now_ms monotonic 墙钟毫秒；倒退的 now_ms 被忽略，与真实墙钟
 *        相差离谱的未来 now_ms 判时基误接拒绝（计数+日志）。
 *        契约：monitor 每周期只 tick 一次（PEM 分支与主循环分支互斥，
 *        不是双 tick）；多调用方同 now 重复 tick 无副作用放大，但判死
 *        权威只有一个 supervisor，不要在别处再建第二套 tick 循环。
 */
void degrade_supervisor_tick(int64_t now_ms);

/**
 * 声明 supervisor tick 周期（monitor 初始化时调用一次）。
 *
 * 稀疏门相对声明周期判定：有效门 = max(DEGRADE_TICK_MAX_GAP_MS,
 * 2×min(period_ms, DEGRADE_TICK_PERIOD_MAX_MS))。tick 间隔超过有效门
 * 才重置自动恢复健康窗——正常周期内的 tick 不算稀疏（embedded 1Hz
 * tick 间隔 1000ms > 500ms 下限，不声明则健康窗每 tick 重置、自动
 * 恢复永死）；停摆远超声明周期（如 1Hz 声明下停摆 10s）仍重置，
 * 稀疏冒充持续健康的防护不因声明而失效。
 *
 * 所有权（R5 值锁、R6 身份锁）：声明是单所有者槽。无声明时声明
 * 成功；同值重声明幂等；已有声明时异值重声明被拒绝——任意调用方
 * 不许悄悄放宽稀疏门。生产调用方（monitor）必须走带身份的
 * degrade_supervisor_claim_tick_period_ms() 并在 cleanup 时凭
 * token release；本旧式接口无身份，period_ms <= 0 只清旧式声明，
 * 存在 token claim 时拒绝清除（返回 -1、声明保留）——被拒的双
 * monitor 不许在 cleanup 时清掉在跑一方的声明。当前声明值可经
 * degrade_supervisor_declared_tick_period_ms() 与 summary 导出对账，
 * 不必翻日志。信任边界同恢复分权：同进程接口、无身份认证，防的是
 * 配置漂移/双 monitor 互相覆盖，不防同进程恶意代码（token 可被
 * 同进程代码猜测/窃取，不防恶意，只防无身份误清）。
 *
 * @return 生效后的有效稀疏门（ms），供调用方日志对账；
 *         异值重声明冲突或无身份清除被拒返回 -1（原声明保留）。
 */
int64_t degrade_supervisor_declare_tick_period_ms(int64_t period_ms);

/**
 * 带身份声明 tick 周期（monitor init 用）：成功返回非零 owner
 * token（每次 claim 独立 token，同值多 claim 引用计数，全部
 * release 后声明才清除）；已有异值声明或 period_ms <= 0 返回 0。
 * @param gate_out 可为 NULL；成功时写入生效稀疏门（ms）。
 */
uint64_t degrade_supervisor_claim_tick_period_ms(int64_t period_ms,
                                                 int64_t* gate_out);

/**
 * 凭 token 释放自己那一份声明。未知/已释放 token 返回 false 且
 * 不动现有声明——非所有者清不掉别人的声明。
 */
bool degrade_supervisor_release_tick_period_ms(uint64_t owner_token);

/**
 * 登记期望节点（R6 第二块）：该节点应在本进程上报心跳。登记后
 * 从未上报也进入 supervisor 表（seen=false、expected=true），
 * 启动宽限后按超时/失联阈值判死（作用域见文件头：本进程收到过
 * 任一心跳才计数）。同名重复登记幂等且不重置登记时刻（不许靠
 * 重登记续宽限）；已上报节点登记为期望立即生效（后续死亡照常
 * 判）。名字为空/超长、表满返回 false 并出声，不静默漏管。
 * 登记时刻须在时基内：负值、离谱未来、或相对已建立守卫参考
 * 过去超过容忍窗一律拒绝（宽限不被预过期/延长，R8 补过去向；
 * 参考未建立时合成时间轴照常接受）。
 */
bool degrade_supervisor_expect_node(const char* node_name, int64_t now_ms);

/**
 * 带身份登记期望节点（monitor init 用，R7 所有权）：成功返回非零
 * owner token。同名多 claim 引用计数、登记时刻取首次（不续宽限）；
 * 名字非法、登记时刻出时基（含相对已建立参考的过去向，R8）、
 * 表/claim 注册表满返回 0 并出声。
 * 启动宽限内周期 tick 不判死、不预置确认窗（R7：宽限真免判死，
 * 停稳门禁在宽限内仍按不新鲜拒绝，口径不放宽）。
 */
uint64_t degrade_supervisor_claim_expected_node(const char* node_name,
                                                int64_t now_ms);

/**
 * 凭 token 释放自己那一份期望登记。未知/已释放 token、token 与
 * 节点名不符返回 false 且不动现有登记——非所有者摘不掉别人的
 * 期望表（双 monitor cleanup 形态）。全部份额撤销后：未上报条目
 * 整行移除，已上报保留心跳记录只去期望标记。
 */
bool degrade_supervisor_release_expected_node(const char* node_name,
                                              uint64_t owner_token);

/**
 * 撤销旧式无身份期望登记份额：只清 expect_node 登记的那份，
 * token 所有者的份额摘不掉（返回 false 并出声）。无旧式份额
 * 返回 false。生产调用方（monitor）必须走 claim/release。
 */
bool degrade_supervisor_unexpect_node(const char* node_name);

/** 当前声明的 tick 周期（ms），0 = 未声明。 */
int64_t degrade_supervisor_declared_tick_period_ms(void);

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
    int64_t last_heartbeat_ms;   /**< 上次心跳 (ms)，0 = 从未上报 */
    int64_t age_ms;              /**< 已上报：now - last_heartbeat_ms；期望未上报：now - 登记时刻 */
    bool    timed_out;           /**< 已确认超时（>500ms 且再持续 150ms；期望未上报自宽限后计）*/
    bool    lost;                /**< 失联（有效年龄 > 2000ms）*/
    bool    expected;            /**< 已登记为期望节点（R6）*/
    bool    seen;                /**< 是否收到过心跳（false = 期望缺席）*/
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
