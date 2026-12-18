#ifndef SAFETY_ARBITER_H
#define SAFETY_ARBITER_H

/**
 * safety_arbiter.h — "规则主干 vs 端到端模型" 控制命令仲裁（纯逻辑）
 *
 * 从 safety_control_node.cpp 抽出，理由与 imu_protocol / perception_points /
 * pwm_map 相同：节点内的纯逻辑只能靠测试副本覆盖，副本漂移时 CI 不报。抽成 .c 后
 * tests/test_adas_nodes_logic.c 直接编同一份实现。
 *
 * 只用普通 C 结构体 —— 节点私有的 ControlCmd（含 std::string mode）留在节点侧做映射，
 * 这样安全关键路径的数据结构不动，行为逐位一致。
 */

#include <math.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 仲裁输入/输出（只含仲裁关心的字段）。 */
typedef struct {
    double throttle;    /**< [0, 1] */
    double brake;       /**< [0, 1] */
    double steer;       /**< rad，正右负左 */
    int    turn_signal; /**< 0=off, 1=left, 2=right */
    int    hazard;      /**< 0/1 双闪 */
    int    gear;        /**< 档位（透传规则主干） */
} SafetyArbiterCmd;

/** 模型转向偏离规则基线超过该值（rad）→ 拒绝模型转向。 */
#define SAFETY_ARBITER_STEER_ENVELOPE_RAD  0.12
/** 规则制动力超过该值 → 纵向以规则安全制动为准，禁止模型油门。 */
#define SAFETY_ARBITER_RULE_BRAKE_ACTIVE   0.10
/** 规则未制动时，模型油门的上限基准（取 max(rule.throttle, 它)）。 */
#define SAFETY_ARBITER_MODEL_THROTTLE_CAP  0.85
/** 模型命令自评置信度低于该值 → 回退规则主干（"逐步接管"的置信度门）。 */
#define SAFETY_ARBITER_MODEL_CONF_MIN      0.50
/** 规则主干陈旧阈值（us）：距上次 rule cmd >= 该值时模型指令不得裸奔，
 *  出口直接紧急刹（fail-closed）。control 标称 40Hz（25ms），100ms=连丢 4 拍。 */
#define SAFETY_RULE_STALE_US               100000ULL
/** L1 降级限速默认值（m/s）：③ degrade_layer_action 在 L1 时 speed_limit
 *  可能为 0（"不限"哨兵与未写字段同形），⑭ 消费侧以此兜底，禁止 L1 不限速。 */
#define SAFETY_L1_SPEED_LIMIT_MPS          8.0
/** L2 爬行限速默认值（m/s），与 degrade_ladder 的 3.0 口径一致。 */
#define SAFETY_L2_SPEED_LIMIT_MPS          3.0

/** 命令全部数值字段有限（throttle/brake/steer）。NULL → 0。 */
int safety_cmd_is_finite(const SafetyArbiterCmd* cmd);

/* 物理范围契约（⑭ R2）：有限但越界（brake=-1、throttle=2、steer=1e30）
 * 与非有限同罪整帧拒绝——下游 clamp 只是纵深，不是唯一防线。
 * throttle 负值是倒车驱动，合法域 [-1,1]；brake [0,1]；steer ±1 rad
 * （机动上限 0.62，留余量）。 */
#define SAFETY_CMD_THROTTLE_MIN (-1.0)
#define SAFETY_CMD_THROTTLE_MAX 1.0
#define SAFETY_CMD_BRAKE_MIN 0.0
#define SAFETY_CMD_BRAKE_MAX 1.0
#define SAFETY_CMD_STEER_ABS_MAX 1.0
/** 有限且在物理范围内。NULL → 0。 */
int safety_cmd_is_valid(const SafetyArbiterCmd* cmd);

/** 安全参数范围校验：有限且 lo_exclusive < v <= hi_inclusive。
 *  配置里 max_throttle=1e999（Inf）/model_conf_min<=0 这类值不得静默
 *  生效（前者使 clamp 上界失效，后者关掉置信度门），调用方拒绝并保留默认。 */
static inline int safety_param_in_range(double value, double lo_exclusive,
                                        double hi_inclusive) {
    return isfinite(value) && value > lo_exclusive && value <= hi_inclusive;
}

/* ── 时基口径（⑭ R2 对账，与 ① monitor / ③ degrade 同向）──────────
 * 到达新鲜度（rule 陈旧、机动证据、车辆状态、mrm 心跳）一律按
 * CLOCK_MONOTONIC 墙钟到达时刻计，不用仿真逻辑时钟：sim 暂停/冻结时
 * 逻辑时钟停走，陈旧永远不触发正是旧假成功形态。阈值本身不变。
 * 例外：degrade supervisor 心跳表在本分支仍是逻辑时钟口径（③ 分支
 * 已切 monotonic），合并时以 ③ 为准，⑭ 的停稳恢复门只读其 age。 */
#define SAFETY_STATE_FRESH_US 500000ULL   /**< fusion 状态新鲜窗（墙钟） */
#define SAFETY_MRM_FRESH_US 1000000ULL    /**< tor mrm_request 心跳新鲜窗（20Hz 发布） */
/** supervisor 心跳新鲜上限（ms）：③ 判死口径 500ms 超时 + 150ms 确认去抖。
 *  ⑭ 停稳恢复门读 age 时用此具名值，禁止再手抄 650；合并 ③ 时迁到
 *  degrade_ladder 单源（本分支不改 ③ 文件，避免合并冲突面扩大）。 */
#define SAFETY_HEARTBEAT_FRESH_MAX_AGE_MS 650LL
/** 看门狗启动宽限（us）：safety 先于 control/fusion 就绪时，首帧 rule
 *  到达前状态未知（无法证明停稳）不得在 2s 超时点直接升 L3 把启动抖动
 *  放大成 MRM/OFF 锁存链。量化依据：四份 pipeline 里 safety_control 均排
 *  在 control 之后（dlopen stagger 5ms、multi 300ms/节点，safety 与
 *  control 相邻差一拍），tor 自身 startup_grace_s=2.0；5s 覆盖负载抖动
 *  且有界——宽限内仍无首帧，超时照常升 L3（control 真缺席不放行）。
 *  新鲜状态已证明运动中（|speed|>0.5）时不享宽限，立即按超时判。 */
#define SAFETY_STARTUP_GRACE_US 5000000ULL
/** 日志限频间隔（us）：恢复被门挡住等持续状态不得每控制周期刷屏。 */
#define SAFETY_LOG_RATE_LIMIT_US 5000000ULL

/** 启动宽限是否生效：首帧未到 + 宽限窗内 + 未证明运动中。
 *  口径（⑭ R4 明说）：宽限随每次 run() 重启重武装，不只是首次启动；
 *  重启时若 fusion 已死、车辆实际运动但状态不新鲜，L3 最多被抑制
 *  5s——但宽限窗内有周期制动 hold（见下），出口不静默、车辆被刹住，
 *  不是放行窗口。新鲜状态证明运动中则根本不享宽限。 */
static inline int safety_startup_grace_active(unsigned long long now_us,
                                              unsigned long long run_start_us,
                                              int ever_received_rule,
                                              int state_fresh, double speed) {
    if (ever_received_rule || run_start_us == 0 || now_us < run_start_us)
        return 0;
    if (now_us - run_start_us >= SAFETY_STARTUP_GRACE_US) return 0;
    /* 新鲜状态证明运动中：不是启动歧义，超时立即判，不享宽限 */
    if (state_fresh && isfinite(speed) && fabs(speed) > 0.5) return 0;
    return 1;
}

/** 宽限窗周期制动间隔（us），与 MRM 停驶周期强制同节拍。 */
#define SAFETY_STARTUP_GRACE_BRAKE_INTERVAL_US 100000ULL
/** 宽限窗内是否到期下发制动 hold（⑭ R4）：宽限只抑制 L3 升级，
 *  不得连出口一起静默——control 从启动就缺席且无 model 帧时，旧实现
 *  最长 5s 无任何指令（旧口径 2s），执行器保持上一帧/默认状态不可知。
 *  首帧 rule 陈旧阈值（100ms）后开始、每 100ms 一帧全刹 hold，直到
 *  首帧到达或宽限到期（到期走看门狗 L3+紧急刹）。接管/MRM 停驶的
 *  周期强制由调用方另行处理，本判定只管宽限本身。 */
static inline int safety_startup_grace_brake_due(unsigned long long now_us,
                                                 unsigned long long run_start_us,
                                                 int ever_received_rule,
                                                 int state_fresh, double speed,
                                                 unsigned long long last_brake_us) {
    if (!safety_startup_grace_active(now_us, run_start_us, ever_received_rule,
                                     state_fresh, speed))
        return 0;
    if (now_us - run_start_us <= SAFETY_RULE_STALE_US) return 0;
    if (last_brake_us == 0 || now_us < last_brake_us) return 1;
    return (now_us - last_brake_us) >= SAFETY_STARTUP_GRACE_BRAKE_INTERVAL_US;
}

/** 限频日志是否到期：last_log_us==0（从未打）或间隔已满；时钟回拨到期。 */
static inline int safety_log_rate_limit_due(unsigned long long now_us,
                                            unsigned long long last_log_us,
                                            unsigned long long interval_us) {
    if (last_log_us == 0 || now_us < last_log_us) return 1;
    return (now_us - last_log_us) >= interval_us;
}
#define SAFETY_MANEUVER_EVIDENCE_US 500000ULL
/** 机动分类口径单源：control 分类器与 safety 证据共用，禁止两处手抄漂移。 */
#define SAFETY_MANEUVER_KAPPA_ABS 0.12
#define SAFETY_MANEUVER_REVERSE_V (-0.05)

/* ── fusion 状态量程契约（⑭ R4）──────────────────────────────────
 * 内容新鲜度不只查有限：x/y/heading=1e308 有限但不可信，照常刷新
 * 新鲜度会让保护面（TTC/gap/停稳证明）建立在垃圾位姿上，与 ⑪⑫
 * 「有限+量程」同口径。界是物理 sanity 界、不是地图范围：x/y 容
 * UTM 量级（东距 ~5e5、北距至 ~9.3e6，界取半个地球周长量级
 * 2e7m，平方不溢出）；z 容地表海拔全域；heading 是 EKF 未 wrap 的
 * 累积航向（多圈累积合法），界取 1e6 rad（1rad/s 持续转 11 天才
 * 够，cos/sin 精度无碍）；v 与 R3 已落地的 [-50,100] 一致。
 * safety 与 control 两个 on_fusion 共用同一份，禁止手抄分叉。 */
#define SAFETY_FUSION_POS_ABS_MAX_M       20000000.0
#define SAFETY_FUSION_Z_MIN_M             (-1000.0)
#define SAFETY_FUSION_Z_MAX_M             10000.0
#define SAFETY_FUSION_SPEED_MIN_MPS       (-50.0)
#define SAFETY_FUSION_SPEED_MAX_MPS       100.0
#define SAFETY_FUSION_HEADING_ABS_MAX_RAD 1000000.0
/** fusion 状态四字段有限且在物理量程内（z 可选，在场时同查）。 */
static inline int safety_fusion_state_in_range(double x, double y,
                                               double v, double heading,
                                               int has_z, double z) {
    if (!isfinite(x) || !isfinite(y) || !isfinite(v) || !isfinite(heading))
        return 0;
    if (fabs(x) > SAFETY_FUSION_POS_ABS_MAX_M ||
        fabs(y) > SAFETY_FUSION_POS_ABS_MAX_M)
        return 0;
    if (v < SAFETY_FUSION_SPEED_MIN_MPS || v > SAFETY_FUSION_SPEED_MAX_MPS)
        return 0;
    if (fabs(heading) > SAFETY_FUSION_HEADING_ABS_MAX_RAD) return 0;
    if (has_z && (!isfinite(z) || z < SAFETY_FUSION_Z_MIN_M ||
                  z > SAFETY_FUSION_Z_MAX_M))
        return 0;
    return 1;
}

/** 到达新鲜度：stamp 为 0（从未到达）或时钟回拨 → 不新鲜。 */
static inline int safety_arrival_is_fresh(unsigned long long now_wall_us,
                                          unsigned long long stamp_wall_us,
                                          unsigned long long window_us) {
    if (stamp_wall_us == 0 || now_wall_us < stamp_wall_us) return 0;
    return (now_wall_us - stamp_wall_us) <= window_us;
}

/* ── ego 字段级新鲜度（⑭ R5）────────────────────────────────────
 * has_fusion/last_fusion 只证明 fusion 通道活着，不证明 ego 字段
 * 新鲜：速度尖峰窗丢弃、vehicle/state 抑制期、grade/yaw_rate
 * 非法保留旧值时，整帧照常刷通道新鲜度，字段却可长期冻结在旧值
 * 而读数"新鲜"（EKF 持续输出 80m/s 时 current_speed 冻结）。消费
 * 面必须按字段采纳时刻记账：位姿与速度任一陈旧即 ego 状态不可信
 * （fail-closed 清 has_fusion）；grade/yaw_rate 是可选辅助量，陈旧
 * 归零（中性值）而不是继续用旧值做前馈/阻尼。 */
#define SAFETY_EGO_FIELD_FRESH_US 1000000ULL  /**< 位姿/速度字段新鲜窗，与通道超时同口径 */
#define SAFETY_GRADE_FRESH_US     2000000ULL  /**< road_grade 可选字段新鲜窗 */
#define SAFETY_YAW_RATE_FRESH_US  500000ULL   /**< yaw_rate 可选字段新鲜窗（阻尼量，须紧） */
/** 位姿与速度两字段都在新鲜窗内（任一从未采纳/陈旧/回拨 → 0）。 */
static inline int safety_ego_fields_fresh(unsigned long long now_us,
                                          unsigned long long pose_stamp_us,
                                          unsigned long long speed_stamp_us) {
    return safety_arrival_is_fresh(now_us, pose_stamp_us,
                                   SAFETY_EGO_FIELD_FRESH_US) &&
           safety_arrival_is_fresh(now_us, speed_stamp_us,
                                   SAFETY_EGO_FIELD_FRESH_US);
}
/** 可选字段量程：不在场合法（保持旧值但不刷新其字段戳）；
 *  在场必须有限且在 [lo,hi]，否则整帧不可信（调用方整帧拒绝，
 *  不得"非法可选字段静默保留旧值 + 刷通道新鲜度"）。 */
static inline int safety_optional_field_in_range(int present, double value,
                                                 double lo, double hi) {
    if (!present) return 1;
    return isfinite(value) && value >= lo && value <= hi;
}
#define SAFETY_ROAD_GRADE_ABS_MAX 1.0    /**< grade=tan(坡角)，|grade|<=1 即 45° 内 */
#define SAFETY_YAW_RATE_ABS_MAX   10.0   /**< rad/s，车辆偏航物理上限留余量 */
#define SAFETY_WHEELBASE_MAX_M    10.0   /**< 轴距 sanity 上界（真车 2.7、RC 0.25-0.4） */
/** wheelbase 广播值：有限且 (0, SAFETY_WHEELBASE_MAX_M]。
 *  旧 vehicle/state 入口只查 >0，1e308 轴距照常入横向控制律。 */
static inline int safety_wheelbase_in_range(double wheelbase) {
    return safety_param_in_range(wheelbase, 0.0, SAFETY_WHEELBASE_MAX_M);
}

/* ── manual 单写者冲突锁存 + 下游存活（⑭ R5/R6）──────────────
 * R6 起 manual 不再直发 control/cmd，改发 control/raw_cmd 经
 * safety 仲裁出口（manual 管线补 safety_control，出口唯一权威
 * 不再有游戏模式例外）。单写者面随之分两处：
 *   - control/cmd：只有 safety 写（gate 单写者）；
 *   - control/raw_cmd：control 与 manual 二选一（gate 单写者 +
 *     运行层 manual 订阅 control 独有的 control/raw_cmd/text
 *     镜像，观测到 control 在写 raw 即锁存停发让出，覆盖绕过
 *     配置门的动态共存；manual 自己只发 raw 二进制、不发 text，
 *     镜像到达必是 foreign writer）。
 * 锁存单调：control 停发后也不自动恢复 manual 写权，须重启
 * pipeline 重新判定谁是写者，避免两写者振荡交接。
 * 下游存活：manual 订阅 safety 的 control/cmd/text 镜像证明
 * 仲裁出口在场——safety 缺席时 raw 指令无人消费、车不动，
 * manual 不得报健康假装在驾驶。启动宽限内（safety 可能晚于
 * manual 就绪）暂报健康，宽限后无镜像或镜像陈旧即不健康。 */
static inline int safety_cmd_writer_conflict_next(int latched,
                                                  int foreign_writer_seen) {
    return (latched || foreign_writer_seen) ? 1 : 0;
}
#define SAFETY_MANUAL_DOWNSTREAM_GRACE_US 2000000ULL  /**< 启动宽限 2s */
#define SAFETY_MANUAL_DOWNSTREAM_FRESH_US 1000000ULL  /**< 镜像新鲜窗 1s */
static inline int safety_manual_downstream_healthy(
        unsigned long long now_us, unsigned long long started_us,
        unsigned long long last_mirror_us) {
    if (safety_arrival_is_fresh(now_us, last_mirror_us,
                                SAFETY_MANUAL_DOWNSTREAM_FRESH_US))
        return 1;
    /* 宽限只适用于从未见镜像（last_mirror_us==0，safety 可能晚
     * 就绪）：镜像已见后变陈旧、或未来镜像戳（时钟异常），哪怕
     * 还在启动宽限窗内也不健康——宽限分支不看 last_mirror_us
     * 是 R6 宣称与实现差一格（⑭ R7 两席亲跑）。时钟回拨/未打
     * 启动戳同样不享宽限（fail-closed）。 */
    return last_mirror_us == 0 && started_us != 0 &&
           now_us >= started_us &&
           now_us - started_us <= SAFETY_MANUAL_DOWNSTREAM_GRACE_US;
}

/* bridge 健康口径（⑭ R8）：bridge_ok 初值与 init 复位均为 0，
 * 只有 run() 内 BusQueueBridge 构造成功才置 1，run 退出/cleanup
 * 清 0。旧实现初值/init 均置 1，init 完成到 run 构造桥之间
 * health 报绿但 raw 主输入尚未订阅（绿窗）；未 init/已 cleanup
 * 时 control health 同样报绿。健康 = 任务在场且桥成立，两者
 * 缺一即 -1（fail-closed）。 */
static inline int safety_bridge_health_ok(int task_present, int bridge_ok) {
    return (task_present && bridge_ok) ? 1 : 0;
}

/* 机动证据原子对打包：bool 与时间戳两个 atomic 非原子对，读者可读到
 * 旧 true + 新时间戳把豁免新鲜化。打包进单个 atomic<uint64_t>：
 * (wall_us<<1)|maneuver，wall_us 为 monotonic 微秒（远小于 2^63）。 */
static inline unsigned long long safety_evidence_pack(int maneuver,
                                                      unsigned long long wall_us) {
    return (wall_us << 1) | (maneuver ? 1ULL : 0ULL);
}
static inline int safety_evidence_maneuver(unsigned long long packed) {
    return (int)(packed & 1ULL);
}
static inline unsigned long long safety_evidence_wall_us(unsigned long long packed) {
    return packed >> 1;
}

/* ── raw_cmd 超时看门狗 latch（⑭ R2）──────────────────────────────
 * 旧实现 timeout_action_sent 置位永不复位：合法恢复后第二次超时不再
 * 升 L3/紧急刹（与 ③ 第一刀同族）。状态机：每超时事件只发一次；
 * 合法 rule 帧到达（on_message）或降级已恢复（on_recovered）复位重武装。
 * moving 判据 fail-closed：状态不新鲜/车速非有限 = 无法证明停稳，
 * 按运动中处理（旧实现 has_state=false 或陈旧低速永不超时，双死 fail-open）。
 * 状态新鲜且 |speed|<=0.5 才算停稳不判超时（防红灯停稳 MRM 拉锯）。 */
typedef struct { int action_sent; } SafetyTimeoutWatchdog;
void safety_timeout_watchdog_on_message(SafetyTimeoutWatchdog* wd);
void safety_timeout_watchdog_on_recovered(SafetyTimeoutWatchdog* wd);
/** 本拍是否应发超时动作（发过则 latch，复位前不再发）。 */
int safety_timeout_watchdog_poll(SafetyTimeoutWatchdog* wd,
                                 unsigned long long now_us,
                                 unsigned long long last_msg_us,
                                 int state_fresh, double speed,
                                 unsigned long long timeout_us);

/* ── TOR/MRM automation_stop 锁存转移（⑭ R2，R3 收紧）──────────────
 * 0=正常 1=接管释放 2=MRM 制动下限 3=OFF 全刹锁存。
 * 锁存只能被显式信号解除：空消息 {}、缺字段、旧版 active=false 都不得
 * 清掉 1/3（旧实现 tor 死后一份空消息即永久解除 OFF 锁存恢复自动驾驶）。
 * automation_stop=false 且 state=ACTIVE 才回 0；旧版 active=false 只清 2。
 * R3：OFF 锁存（3）单调——除 false+ACTIVE 外任何消息（含矛盾的
 * takeover=true、takeover+state=OFF）都不得把 3 降回 1/2 释放全刹；
 * 进入侧 state=OFF 优先于 takeover（矛盾信号取最 restrictive，
 * tor 正常发布二者不会同现）。 */
/* static inline：control 与 safety 两个 .so 共用同一份转移（同
 * safety_degrade_speed_limit 的理由），不依赖链接关系。 */
static inline int safety_automation_stop_next(int current,
                                              int has_stop, int stop_true,
                                              int takeover, int state_off,
                                              int state_active,
                                              int has_active, int active_true) {
    /* OFF 锁存单调：唯一出口 false+ACTIVE，矛盾 takeover 不得降级释放 */
    if (current == 3) {
        return (has_stop && !stop_true && state_active) ? 0 : 3;
    }
    if (has_stop) {
        if (stop_true) {
            if (state_off) return 3;   /* OFF 优先于 takeover（矛盾取最严） */
            if (takeover) return 1;
            return 2;
        }
        return state_active ? 0 : current;
    }
    if (has_active) {
        if (active_true) return (current == 1 || current == 3) ? current : 2;
        return (current == 2) ? 0 : current;
    }
    return current;
}
/** tor 消息形态校验（⑭ R3，R4 收紧）：只有携带 tor 停驶 bool 的
 *  消息才算 tor 心跳、才许刷新 mrm_wall_us。空 {}、垃圾字段、字段
 *  类型错误（active="yes"、automation_stop=1）都不是 tor 流量——旧
 *  实现任何可解析 JSON 都刷心跳，tor 死后空消息以 >1Hz 到达即可把
 *  陈旧升级喂活永不触发，与空消息清锁存同族。
 *  R4：state/takeover 单独在场不再算形态合格。真实 publish_mrm 恒发
 *  active+automation_stop+takeover+state 四字段、旧版恒发 active，
 *  state-only/takeover-only 在生产者契约里不存在；而 tor 的
 *  publish_tor 载荷恰是 state+countdown 形态，一旦误路由到
 *  safety/mrm_request，R3 口径下心跳被永久喂活、陈旧升级永不触发，
 *  正是本门要封的同族。state 只作锁存转移的辅助校验（OFF/ACTIVE
 *  判定），不单独背书心跳。 */
/* 签名只留真正参与判定的两项（⑭ R5 删死参数）：旧签名带
 * has_takeover_bool/state_known 进函数即丢弃，签名暗示二者参与
 * 判定、调用方还每帧白算，与 R4「不单独背书」口径差一格。 */
static inline int safety_mrm_message_is_tor_shaped(int has_active_bool,
                                                   int has_stop_bool) {
    return has_active_bool || has_stop_bool;
}

/** mrm 心跳陈旧（tor 曾发布后死亡）：当前为 0 时升级为 2（MRM 下限）；
 *  已锁存 1/3 保持；从未收到（pipeline 无 tor）不升级。 */
static inline int safety_automation_stop_effective(int current,
                                                   int ever_received, int fresh) {
    if (ever_received && !fresh && current == 0) return 2;
    return current;
}

/** 紧急刹命令：throttle=0、brake=1、steer=0、双闪开。fail-closed 出口统一形态。 */
SafetyArbiterCmd safety_emergency_stop_cmd(int gear);

/**
 * 规则主干是否陈旧：从未收到（last_rule_us==0）或 now-last >= SAFETY_RULE_STALE_US。
 * now < last（时钟回拨/时基误接）同样判陈旧——不可判定即 fail-closed。
 */
int safety_rule_is_stale(unsigned long long now_us, unsigned long long last_rule_us);

/**
 * 降级限速单源解析：输入 ③ degrade_layer_action 的 (level, speed_limit)，
 * 输出 ⑭ 实际执行的速度上限（m/s）；-1 = 不限（仅 L0）。
 * L1 时 action 给 0/非有限 → SAFETY_L1_SPEED_LIMIT_MPS 兜底，禁止"降级不限速"；
 * L2 同理兜底爬行速；L3 → 0。未知等级按 L3 处理（fail-closed）。
 */
/* static inline：control_node 与 safety_control 两个 .so 共用同一份解析，
 * 不依赖链接关系（safety_arbiter.c 只编进 safety_control 与单测）。 */
static inline double safety_degrade_speed_limit(int degrade_level,
                                                double action_speed_limit) {
    switch (degrade_level) {
    case 0:
        return -1.0;
    case 1:
        return (action_speed_limit > 0.0 && action_speed_limit < 1e9)
                   ? action_speed_limit
                   : SAFETY_L1_SPEED_LIMIT_MPS;
    case 2:
        return (action_speed_limit > 0.0 && action_speed_limit < 1e9)
                   ? action_speed_limit
                   : SAFETY_L2_SPEED_LIMIT_MPS;
    default:
        return 0.0; /* L3 与未知等级：停 */
    }
}

/**
 * 仲裁规则主干与模型命令。
 *
 *   1) 无新鲜模型 或 系统降级 → 原样返回 rule_cmd（不算干预）
 *   2) 转向：|model.steer − rule.steer| > 0.12 → 用规则转向并标记干预；否则采纳模型
 *   3) 纵向：brake 恒取 max(rule.brake, model.brake)（模型不得取消规则制动，
 *            轻刹 0.04 也不行）；rule.brake > 0.10 → throttle 归零、标记干预；
 *            0 < rule.brake <= 0.10 → throttle 不得超过 rule.throttle；
 *            rule 未制动 → throttle = min(model.throttle, max(rule.throttle, 0.85))
 *   4) 灯光/档位：转向灯规则优先、双闪取或、档位透传规则
 *
 * @param rule_cmd         规则主干命令（NULL 或任一字段非有限 → 紧急刹、标记干预；
 *                         模型任一字段非有限 → 整帧拒绝回退规则、标记干预）
 * @param model_cmd        模型命令（NULL 视为无新鲜模型）
 * @param has_fresh_model  模型是否新鲜
 * @param is_degraded      系统是否降级
 * @param out_intervened   输出：是否发生干预（可为 NULL）
 * @return                 仲裁后的命令
 */
SafetyArbiterCmd safety_arbiter_apply(const SafetyArbiterCmd* rule_cmd,
                                      const SafetyArbiterCmd* model_cmd,
                                      int has_fresh_model,
                                      int is_degraded,
                                      int* out_intervened);

/**
 * 带置信度门的仲裁（方向四"逐步接管"）。
 *
 * 在 safety_arbiter_apply 的三条规则之前先判：
 *   model_conf < conf_min（或 NaN）→ 直接返回规则命令并标记干预。
 * 规则主干本身无置信度概念，传 1.0；模型用 inference 的 pred_conf。
 * conf_min == 0 表示关闭置信度门（仅旧入口 safety_arbiter_apply 用）；
 * conf_min 非有限、<0 或 >1 视为配置不可信，整帧回退规则（不得静默
 * 关门——负值与 NaN 同罪，配置层已拒 <=0，仲裁层口径须一致）。
 */
SafetyArbiterCmd safety_arbiter_apply_ex(const SafetyArbiterCmd* rule_cmd,
                                         const SafetyArbiterCmd* model_cmd,
                                         int has_fresh_model,
                                         int is_degraded,
                                         double model_conf,
                                         double conf_min,
                                         int* out_intervened);

#ifdef __cplusplus
}
#endif

#endif /* SAFETY_ARBITER_H */
