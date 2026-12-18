/**
 * control_node.cpp — PID 纵向/横向控制节点插件 (FlowCoro 协程版)
 *
 * 从 control_node.c 迁移而来，采用 CoroutineTask 协程框架：
 *   - co_await sleep_us(50000) 替代 usleep 20Hz 轮询（可被 stop 取消）
 *   - 保留 on_fusion / on_trajectory 回调（on_ref_path 已移除，自推参考路径已断）
 *   - PID + Stanley 横向控制逻辑原样搬入 run()
 *
 * 采用 CoroutineTask（同步 resume），而非 FlowCoroTask（线程池 resume）：
 * control 是延迟敏感的闭环控制，周期精度直接影响横向稳定性。FlowCoroTask
 * 的线程池 resume 会引入调度抖动，导致 20Hz 周期不一致，prev_steer 低通
 * 滤波时间间隔波动，steer 产生小幅振荡（左摇右晃）。CoroutineTask 同步
 * resume 周期精确，且 PID+Stanley 计算量小（远小于 fusion 的 EKF+序列化），
 * 同步 resume 阻塞总线时间可忽略。与 safety_control 一致。
 *
 * 订阅 fusion/localization, planning/trajectory → 发布 control/raw_cmd
 *
 * NodePlugin 接口，编译为 libcontrol_node.so。
 */

#include "node_plugin.h"
#include "param_registry.h"
#include "state_machine.h"
#include "topic_registry.h"
#include "adas_msgs_gen.h"       /* ControlRaw_serialize, CONTROLRAW_TYPE_ID */
#include "degrade_ladder.h"
#include "safety_arbiter.h"  /* 降级限速单源解析（static inline） */
#include "ltv_mpc.h"
#include "coroutine_task.h"
#include "logger.h"
#include "clock_service.h"
#include "maneuver_tracker.h"      /* 通用机动跟踪器（header-only，替代掉头 5 层 gate） */
#include "trajectory_speed_window.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <vector>

namespace {

/* ── 节点本地状态 ───────────────────────────────────────────── */

/* 横向级联 PD 常量 */
#define MAX_PSI_DES_RAD    0.349   /* 最大期望航向角 ≈ ±20° */
/* 低通滤波新值权重：0.5 = -3dB@1.2Hz (20Hz 采样)。
 * 旧值 0.8 (-3dB@2.8Hz) 高频抑制不足, Stanley 控制器在 cte_term 与 heading_term
 * 互相反向时产生 ~1.6Hz 极限环振荡（左摇右晃）。降到 0.5 增加阻尼, 让 steer
 * 平滑过渡, 牺牲少量相位裕度换取稳定性。yaw_damping 配合抑制高频。 */
#define STEER_FILTER_NEW   0.30    /* 低通滤波新值权重（抑制高频摆头） */
#define STEER_FILTER_PREV  0.70    /* 低通滤波旧值权重 */
/* 出弯阻尼速度调度（2026-11 修「转弯后横向摆」）：heading 阻尼 kd 随车速线性升，
 * kd(v)=clamp(base + slope*(|v|-9), base, max)，base=g.lat_kd_heading（热调）。
 * 低速紧弯要小 kd、高速宽弯要大 kd，固定 kd 高速欠阻尼 → 出弯过冲随速度上升
 * （control_sim 出弯场景实测 kd=1.5：R48@12=0.31m、R50@14=0.59m；调度后 ~0.1-0.2m）。 */
#define LAT_KD_SPEED_SLOPE 0.25
#define LAT_KD_SPEED_REF   9.0
#define LAT_KD_MAX         3.0
/* 轴距 (m)：真车默认 2.7，RC 小车在 pipeline_car.json 里通过 params.wheelbase
 * 覆盖为 0.25-0.4。这个宏只作为 g.wheelbase 的初值，运行时由配置注入。 */
#define CONTROL_WHEELBASE_DEFAULT_M 2.7
/* 控制环周期: 20Hz → 50ms。所有计时器累加步长使用此常量, 与实际循环频率保持一致。 */
#define CONTROL_DT_S       0.05

/* 死锁恢复: 车长时间近乎静止时，给一点前向油门打破静摩擦。 */
#define STUCK_SPEED_MPS     0.5    /* 判定"近乎静止"的速度阈值 */
/* 全域速度死锁: 只要速度持续为0超过此秒数就给小油门。 */
#define SPEED_ZERO_RECOVER_S  5.0  /* 全域速度死锁触发阈值 (秒) */
/* ROAD_GUARD 触发阈值: 距道路中心超过此值强制回正。车道判定已移到 planning，
 * 此阈值仅为安全冗余，保持 control 独立于 lane_width/lane_count 配置。 */
#define ROAD_GUARD_THRESHOLD_M 3.0

/* ── 控制节点状态机定义 ─────────────────────────────────────── */

static const TransitionRule g_ctl_transitions[] = {
    { SM_STATE_INITIALIZED, SM_EVENT_START,             SM_STATE_RUNNING,    "INIT→RUNNING",          false },
    { SM_STATE_RUNNING,     SM_EVENT_STOP,              SM_STATE_STOPPING,   "RUNNING→STOPPING",       false },
    { SM_STATE_STOPPING,    SM_EVENT_DONE,              SM_STATE_STOPPED,    "STOPPING→STOPPED",       false },
    { SM_STATE_RUNNING,     SM_EVENT_ERROR,             SM_STATE_ERROR,      "RUNNING→ERROR",          false },
    { SM_STATE_ERROR,       SM_EVENT_RESTART,           SM_STATE_INITIALIZED,"ERROR→INIT",             false },
    TRANSITION_TABLE_END
};

struct ControlContext {
    Transport*        transport{nullptr};
    /* 已成功订阅数（⑭ R7）：init 部分失败回滚 / cleanup 退订 /
     * re-init 先退旧订以此计数为准，订阅表 kControlSubs 单源。 */
    int subscribed_count{0};
    /* BusQueueBridge 订阅是否成立（⑭ R7/R8）：初值 0，run() 内
     * 桥构造成功才置 1；桥未成立时 fusion/trajectory 唤醒面残缺
     * 或尚不存在，health 必须显形不得报绿。 */
    std::atomic<int> bridge_ok{0};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct control_Wrapper* task_wrapper{nullptr};

    /* PID 状态 */
    double kp{0}, ki{0}, kd{0};
    double integral{0};
    double prev_error{0};
    uint64_t last_ctrl_us{0};        /* 上次控制调度的单调时间戳（40Hz 限速用） */
    /* 横向级联 PD 状态 */
    double lat_kp{0};          /* lateral error → desired heading (rad/m) */
    double lat_kd_heading{0};  /* heading error → steer (阻尼) */
    double yaw_damping{0};     /* yaw_rate → steer 阻尼, 抑制极限环振荡 */
    double ego_heading{0};     /* 从 fusion 获取的航向角 (rad) */
    double ego_yaw_rate{0};    /* 从 fusion 获取的偏航角速度 (rad/s) */
    double prev_steer{0};
    double prev_ref_kappa{0};

    /* ── 真车级横向控制（替代 Stanley 极限环补偿）── */
    double lat_lookahead_gain{0.8};   /* 前视距离系数 (s) */
    double k_v_lat{0.22};             /* 横向速度阻尼增益（自标定最优值，0.2-0.3 推荐区间）*/

    /* A10 横向速度规划 PD 增益（可通过 pipeline.json 热重载） */
    double k_vy{0.35};               /* v_y_des 位置增益：v_y_des = k_vy*lat_error - k_d*v_lat */
    double k_vy_damp{0.6};           /* v_y_des 速度阻尼增益 */

    /* 从 topic 解析的值 */
    double current_speed{0};
    double target_speed{0};
    int    has_target_speed{0};  /* trajectory 回调是否已设置 target_speed */
    std::atomic<int> mrm_active{0};  /* L3-P1：safety/mrm_request.active → 纵向目标 0（车道内停）*/
    std::atomic<int> automation_stop{0}; /* TOR 接管/MRM/OFF：纵向目标 0，自动化真停 */
    double ego_x{0}, ego_y{0}, ego_z{0};
    double road_grade{0.0};
    double lane_d{0};          /* 从 trajectory 解析的横向偏移（Frenet d） */
    double target_path_y{0};   /* 同一前视点的全局 y，避免最近点 rc_y + 前视点 lane_d 混拼 */
    double target_path_x{0};   /* 前视点全局 x（机动控制律横向误差投影用） */
    double target_path_heading{0};
    double target_path_kappa{0};
    double target_road_center_y{0};
    double target_road_center_x{0};
    double road_center_x{0};   /* 当前帧目标道路中心 x（N-S 路横向在 x 轴，2026-08 网格/OSM 兼容） */
    double road_center_y{0};   /* 当前帧目标道路中心 y（来自 trajectory 第一个点，供 fallback 使用） */
    char   driving_mode[32]{}; /* 从 planning 广播的驾驶模式（如 "NOA:READY"），仅用于日志/透传 */
    int8_t beh_command{0};     /* 最新 planning/behavior 指令（BehaviorCommand enum：LEFT_CHANGE=2…），用于转向灯 */
    int8_t gear{GEAR_DRIVE};   /* 当前档位（机动期 = ManeuverTracker 输出镜像；巡航 = DRIVE） */
    bool   gear_pending{false}; /* 换挡待决：想换挡但带速，本帧刹停（tracker 输出镜像） */
    bool   maneuver_mode{false}; /* 机动轨迹（掉头/倒车）：轨迹含倒车点或曲率超巡航转向域。
                                  * 驱动 safety/MPC/label gate（+MANEUVER、ROAD_GUARD 豁免、
                                  * 左转向灯、steer 限幅 0.60）。档位/横向由 ManeuverTracker 负责。 */
    maneuver::ManeuverTracker       mv_tracker;   /* 通用机动跟随器（弧长推进 + 挡位 + 横向） */
    maneuver::ManeuverTrackerParams mv_params;    /* 热重载调参（control.mv_*） */

    /* 回调线程写、execute 线程读的标志与时间戳一律 atomic（⑭ R6）：
     * volatile 不提供同步，plain uint64_t 戳跨线程读写是数据竞争 UB，
     * TSan 必抓；字段值本身仍是普通 double（既有架构），戳的
     * release/acquire 至少保证"戳新鲜 ⇒ 该帧字段已写入"的可见性。 */
    std::atomic<int> has_fusion{0};
    std::atomic<int> has_planning{0};
    std::atomic<uint64_t> last_fusion_us{0};    /* fusion 通道存活戳（合法帧到达时刻）；
                                    * 只证明通道活着，不证明 ego 字段新鲜——
                                    * 字段新鲜度看下面四个采纳戳（⑭ R5） */
    std::atomic<uint64_t> last_pose_us{0};      /* ego_x/y/heading 采纳时刻 */
    std::atomic<uint64_t> last_speed_us{0};     /* current_speed 采纳时刻 */
    std::atomic<uint64_t> last_grade_us{0};     /* road_grade 采纳时刻（可选字段） */
    std::atomic<uint64_t> last_yaw_rate_us{0};  /* ego_yaw_rate 采纳时刻（可选字段） */
    std::atomic<uint64_t> last_vstate_us{0};    /* monotonic timestamp of last vehicle/state message */
    std::atomic<uint64_t> last_planning_us{0};  /* monotonic timestamp of last planning message */

    /* LDW 车道偏离预警 */
    double ldw_threshold{0.5};            /* 横向偏离阈值 (m)，|cte| 超此值发警告 */
    double ldw_min_speed{1.0};            /* LDW 生效最低速度 (m/s)，低于此速不告警（停车/起步不算偏离） */
    double ldw_cooldown{2.0};            /* 告警冷却期 (s)，避免刷屏 */
    double ldw_last_warn_time{0};        /* 上次告警时间 (s) */

    /* 死锁恢复状态 */
    double stuck_timer{0};          /* 近乎静止的累计时间 (秒) */
    double speed_zero_timer{0};     /* 全域速度死锁: 无论 y 位置, 速度持续为0的累计时间 (秒) */
    double mrm_stall_us{0};         /* MRM 停稳累计时长 (us)，停稳 3s 自动恢复降级 */
    uint64_t last_recover_blocked_log_us{0}; /* 恢复被挡日志限频戳（墙钟） */

    uint32_t cycle{0};

    /* 状态机（反射式生命周期跟踪） */
    ReflectiveStateMachine sm{};

    /* 配置参数 */
    double cfg_kp{0}, cfg_ki{0}, cfg_kd{0};
    double cfg_cruise_speed{0};
    double wheelbase{CONTROL_WHEELBASE_DEFAULT_M};  /* 轴距 (m)：真车 2.7，RC 小车 0.25-0.4 */

    /* ego route-following 参考路径：来自 planning/trajectory，on_trajectory
     * 回调将其存为 ref_path。Stanley 横向控制用最近点的 (y, h, kappa) 替代
     * curve_* 单段直线参考，让 ego 能跟随多 edge + fork 路网（如匝道分叉）。
     * 不再独立订阅 road/geometry 或 road/ref_path。 */
    struct RefPt { double x, y, h, kappa, rs, l; };  /* l = Frenet 横向偏移 */
    std::vector<RefPt> ref_path;
    std::atomic<uint64_t> last_ref_path_us{0};
    pthread_mutex_t ref_path_mtx = PTHREAD_MUTEX_INITIALIZER;

    /* NOA Phase 3.4: 弯道曲率前馈权重提升参数。
     * 当道路曲率半径 R ≤ curve_ff_boost_radius_m 时，前馈权重 × curve_ff_boost_factor，
     * 让 Stanley 控制器在急弯（如匝道 R=45m）预先打方向，而非等 CTE 累积后反应。
     * 默认 R≤60m 触发 ×1.5 提升，可经 params 配置覆盖。 */
    double curve_ff_boost_radius_m{60.0};
    double curve_ff_boost_factor{1.5};

    /* LTV MPC 控制器（§10 替代已删除的 mpc_controller + LQR） */
    LtvMpcSolver* ltv_mpc{nullptr};
    int use_ltv_mpc{0};         /* 是否启用 LTV MPC。默认 0 = 巡航走已验证的
                                 * Stanley（2026-08-15 用户裁决：MPC 路径已修复
                                 * 且仿真 6/6，但实车链路未经 demo_evaluator 充分
                                 * 回归前不作为默认）；JSON ltv_mpc_enable=1 显式启用 */
    LtvMpcConfig ltv_mpc_cfg;   /* MPC 配置 */

    };

ControlContext g;

/* 停稳恢复门（⑭ R2 对齐 ③ recover 门禁口径，R3 钉死合并顺序）：
 * 旧实现停稳 3s 无条件 degrade_clear()——不看原因、清心跳表，死节点
 * 也能被清掉，与 ③ 的按来源记账/恢复分权正面冲突。本分支没有 ③ 的
 * degrade_recover_stalled API（③ 文件不在本刀范围），先在调用侧加门。
 *
 * ⚠️ 合并顺序（两席 R2 硬项，不得单独合并宣称对齐完成）：本函数体内
 * 仍是无条件 degrade_clear()（清全部等级+心跳表），collision 原因时
 * 不查心跳表直接全清——在本分支单 reason 模型内自洽，但 ③ 已改按
 * 来源记账。⑭ 必须与 ③ 同批合并（或 ③ 先合），合并时当场以 ③ 的
 * degrade_recover_stalled(now) 替换本函数体，并回归「collision 停稳
 * 不清心跳类降级」；⑭ 先于 ③ 单独合并 = 把 degrade_clear 以"已对齐"
 * 名义带回主线、③ 门禁被绕回，禁止。
 *  - collision 原因：停稳即可恢复（MRM 完成清 collision，③ 同口径）；
 *  - 其余原因：supervisor 表非空且全部节点心跳新鲜（未 timed_out/lost
 *    且 age <= SAFETY_HEARTBEAT_FRESH_MAX_AGE_MS）才许清；死节点在场
 *    时拒绝并保持降级（fail-closed，车保持停稳）。
 * 心跳表时基在本分支是逻辑时钟（③ 已切 monotonic），age 用同一口径读。
 * 多进程模式下本进程表可能只有自己——跨进程可见性是 ③ 登记项。 */
static bool degrade_recover_stalled_gated(int degrade_reason) {
    if (degrade_reason != DEGRADE_REASON_COLLISION) {
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int64_t now_ms = (int64_t)(clock_now_us() / 1000);
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, now_ms);
        if (n <= 0) return false;  /* 空表不新鲜 */
        for (int i = 0; i < n; i++) {
            if (nodes[i].timed_out || nodes[i].lost || nodes[i].age_ms < 0 ||
                nodes[i].age_ms > SAFETY_HEARTBEAT_FRESH_MAX_AGE_MS) {
                return false;
            }
        }
    }
    degrade_clear();
    return true;
}

/* 恢复被门挡住是持续状态：限频打日志（首打 + 每 5s），不得每控制
 * 周期（20Hz）刷屏淹没真故障。恢复成功时清戳，下一段被挡重新首打。 */
static void log_recover_blocked(int level, int reason) {
    const uint64_t now_us = clock_now_monotonic_wall_us();
    if (!safety_log_rate_limit_due(now_us, g.last_recover_blocked_log_us,
                                   SAFETY_LOG_RATE_LIMIT_US)) {
        return;
    }
    g.last_recover_blocked_log_us = now_us;
    LOG_WARN("control",
             "MRM auto-recover(L%d) blocked: heartbeat not all fresh (reason=%d)",
             level, reason);
}

static double steer_limit_for_speed(double speed_mps, double max_lateral_accel_mps2) {
    double speed = speed_mps;
    if (speed < 2.0) speed = 2.0;
    double limit = atan(max_lateral_accel_mps2 * g.wheelbase / (speed * speed));
    if (limit < 0.016) limit = 0.016;
    /* Low-speed urban intersection turns (R~12m -> steer~0.23rad) need up to 0.32rad;
     * highway speeds (>=10m/s) stay capped at 0.16rad. */
    double cap = (speed <= 6.0) ? 0.32 : (speed >= 10.0) ? 0.16
                 : (0.32 - (speed - 6.0) * (0.16 / 4.0));
    if (limit > cap) limit = cap;
    return limit;
}

/* ── 订阅回调 ────────────────────────────────────────────────── */

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    /* cJSON parsing (fusion/localization now publishes cJSON) */
    {
        cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
        if (!root) return;
        /* 内容有效性门（⑭ R4，与 safety on_fusion 同口径单源）：
         * x/y/v/heading 必填、有限且在物理量程内（fusion 三个发布点
         * 均带全四字段），缺字段/越界整帧拒绝且不刷新 has_fusion/
         * last_fusion——旧实现任意可解析 JSON 都刷新鲜度、x/y/heading
         * 只查 IsNumber，1e308 位姿照常入 ego 状态。z 在场时同查。 */
        cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
        cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
        cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "v");
        cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "heading");
        cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, "z");
        cJSON* jgrade = cJSON_GetObjectItemCaseSensitive(root, "grade");
        cJSON* jyaw = cJSON_GetObjectItemCaseSensitive(root, "yaw_rate");
        /* 可选字段在场即同查（⑭ R5）：grade/yaw_rate 类型错或越界
         * 整帧拒绝——旧实现静默保留旧值且照常刷通道新鲜度，字段
         * 陈旧但读数"新鲜"。不在场合法（字段戳不刷新，陈旧归零）。 */
        bool ok = cJSON_IsNumber(jx) && cJSON_IsNumber(jy) &&
                  cJSON_IsNumber(jv) && cJSON_IsNumber(jh) &&
                  (!jz || cJSON_IsNumber(jz)) &&
                  (!jgrade || cJSON_IsNumber(jgrade)) &&
                  (!jyaw || cJSON_IsNumber(jyaw)) &&
                  safety_fusion_state_in_range(
                      jx->valuedouble, jy->valuedouble, jv->valuedouble,
                      jh->valuedouble, jz != nullptr,
                      jz ? jz->valuedouble : 0.0) &&
                  safety_optional_field_in_range(
                      jgrade != nullptr, jgrade ? jgrade->valuedouble : 0.0,
                      -SAFETY_ROAD_GRADE_ABS_MAX, SAFETY_ROAD_GRADE_ABS_MAX) &&
                  safety_optional_field_in_range(
                      jyaw != nullptr, jyaw ? jyaw->valuedouble : 0.0,
                      -SAFETY_YAW_RATE_ABS_MAX, SAFETY_YAW_RATE_ABS_MAX);
        if (!ok) { cJSON_Delete(root); return; }
        /* vehicle/state 近期到达时不覆盖（同 behavior/planning 的修复） */
        uint64_t now = clock_now_us();
        const uint64_t last_vstate_us = g.last_vstate_us.load();
        bool vstate_recent = (last_vstate_us != 0 && now - last_vstate_us < 200000ULL);
        if (!vstate_recent) {
            /* 速度尖峰过滤保留：EKF 偶尔输出 >50 m/s 尖峰，直接使用
             * 会触发 ROAD_GUARD 刹车；量程门内但超此窗只丢速度一帧，
             * 位姿照常更新（control 20Hz，丢失一帧速度无影响）。 */
            /* 速度尖峰丢弃时不刷新速度字段戳：持续尖峰（EKF 恒
             * 输出 80m/s）下 current_speed 冻结，字段戳陈旧后 tick
             * 清 has_fusion fail-closed，不再无限期用冻结速度。 */
            if (jv->valuedouble >= -10.0 && jv->valuedouble <= 50.0) {
                g.current_speed = jv->valuedouble;
                g.last_speed_us.store(now);
            }
            g.ego_x = jx->valuedouble;
            g.ego_y = jy->valuedouble;
            if (jz) g.ego_z = jz->valuedouble;
            if (jgrade) {
                g.road_grade = jgrade->valuedouble;
                g.last_grade_us.store(now);
            }
            g.ego_heading = jh->valuedouble;
            g.last_pose_us.store(now);
            if (jyaw) {
                g.ego_yaw_rate = jyaw->valuedouble;
                g.last_yaw_rate_us.store(now);
            }
        }
        cJSON_Delete(root);
        g.has_fusion.store(1);
        g.last_fusion_us.store(clock_now_us());
    }
}

/* ── vehicle/state 订阅 — 用 flowsim 真值覆盖 ego 位置 ──
 * 内容有效性门与 on_fusion 同口径单源（⑭ R5 收同族入口）：旧实现
 * 任意可解析 JSON（含 {}）即置 has_fusion 并刷 last_vstate——空
 * 消息 >5Hz 可长期压住真 fusion 位姿更新（vstate_recent 抑制），
 * spd/x=1e308 只查 IsNumber 照常入 ego 状态，wheelbase 只查 >0。
 * 现 x/y/spd/hdg 必填（flowsim 广播恒带全四字段，已亲核）、有限
 * 且量程内，z/road_grade/wheelbase 在场同查，任一不合格整帧
 * 拒绝且不刷任何新鲜度戳。 */
static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, "z");
    cJSON* jspd = cJSON_GetObjectItemCaseSensitive(root, "spd");
    cJSON* jhdg = cJSON_GetObjectItemCaseSensitive(root, "hdg");
    cJSON* jgrade = cJSON_GetObjectItemCaseSensitive(root, "road_grade");
    cJSON* jwb = cJSON_GetObjectItemCaseSensitive(root, "wheelbase");
    bool ok = cJSON_IsNumber(jx) && cJSON_IsNumber(jy) &&
              cJSON_IsNumber(jspd) && cJSON_IsNumber(jhdg) &&
              (!jz || cJSON_IsNumber(jz)) &&
              (!jgrade || cJSON_IsNumber(jgrade)) &&
              (!jwb || cJSON_IsNumber(jwb)) &&
              safety_fusion_state_in_range(
                  jx->valuedouble, jy->valuedouble, jspd->valuedouble,
                  jhdg->valuedouble, jz != nullptr,
                  jz ? jz->valuedouble : 0.0) &&
              safety_optional_field_in_range(
                  jgrade != nullptr, jgrade ? jgrade->valuedouble : 0.0,
                  -SAFETY_ROAD_GRADE_ABS_MAX, SAFETY_ROAD_GRADE_ABS_MAX) &&
              (!jwb || safety_wheelbase_in_range(jwb->valuedouble));
    if (!ok) { cJSON_Delete(root); return; }
    const uint64_t now = clock_now_us();
    g.ego_x = jx->valuedouble;
    g.ego_y = jy->valuedouble;
    if (jz) g.ego_z = jz->valuedouble;
    g.current_speed = jspd->valuedouble;
    g.ego_heading = jhdg->valuedouble;
    g.last_pose_us.store(now);
    g.last_speed_us.store(now);
    if (jgrade) {
        g.road_grade = jgrade->valuedouble;
        g.last_grade_us.store(now);
    }
    /* 车参同步：场景 ego 块（单一事实源）→ flowsim 广播 → 此处覆盖。
     * 广播优先于 pipeline params（params.wheelbase 仅在没有广播时生效，
     * 兼容旧 pipeline_car.json RC 小车配置；新配置应写场景 ego 块）。 */
    if (jwb) g.wheelbase = jwb->valuedouble;
    g.last_vstate_us.store(now);
    g.has_fusion.store(1);
    g.last_fusion_us.store(now);
    cJSON_Delete(root);
}

/* planning/behavior 订阅：读 Behavior.command（BehaviorCommand enum），
 * 用于转向灯指令。behavior_planner_node 每 50ms 发布一次类型化消息，
 * 比 behavior/state 监控 JSON（0.5s）响应快、无字符串耦合、无双线程
 * 撕裂读（char 缓冲 strcmp → int8 enum 原子读）。 */
static void on_planning_behavior(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    Behavior beh;
    if (Behavior_deserialize(&beh, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0) return;
    g.beh_command = beh.command;
}

static void on_trajectory(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    Trajectory traj;
    memset(&traj, 0, sizeof(traj));
    if (Trajectory_deserialize(&traj, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0) {
        return;
    }

    uint32_t n_pts = traj.point_count;
    if (n_pts == 0 || n_pts > 64) return;

    /* §5: 退化轨迹检测 — valid==0 时不再抛帧+升 L1，改为构造 park 兜底
     * 轨迹（当前位置 + v=0）让 control 自行匀减速到 0。
     * 旧路径触发 L1 + return 会让 control 节流（safety_control 看到长时间
     * 无 control/cmd 会全刹，planning 失败场景就变成急刹→再启动振荡）。 */
    if (!traj.valid) {
        static int park_warn_throttle = 0;
        if ((park_warn_throttle++ % 50) == 0) {
            LOG_WARN("control",
                     "trajectory valid=0 — using park fallback (ego=%.1f,%.1f v=%.1f)",
                     g.ego_x, g.ego_y, g.current_speed);
        }
        /* 构造 park trajectory：1 个点 = 当前位置 + v=0，控制层会自然减速 */
        memset(&traj, 0, sizeof(traj));
        traj.point_count = 1;
        traj.valid = 1;  /* 标记为 valid 跳过下游 valid 检查 */
        traj.planner_state = 0;
        traj.points[0].t_rel_us = 0;
        traj.points[0].x = (float)g.ego_x;
        traj.points[0].y = (float)g.ego_y;
        traj.points[0].heading = (float)g.ego_heading;
        traj.points[0].kappa = 0.0f;
        traj.points[0].v = 0.0f;
        traj.points[0].a = 0.0f;
        traj.points[0].jerk = 0.0f;
        traj.points[0].z = (float)g.ego_z;
        traj.points[0].grade = (float)g.road_grade;
        traj.points[0].s = 0.0f;
        traj.points[0].l = 0.0f;
        n_pts = 1;
    }
    /* 全零检查：n_pts >= 1 时都查。旧代码只查 n_pts > 1，导致单点
     * (0,0) 轨迹绕过检查 → Stanley 拿到 ref_path=[(0,0)] → 巨大 CTE
     * → 疯狂转向。 */
    {
        int all_zero = 1;
        for (uint32_t i = 0; i < n_pts; i++) {
            if (fabs((double)traj.points[i].x) > 0.001 ||
                fabs((double)traj.points[i].y) > 0.001) {
                all_zero = 0;
                break;
            }
        }
        if (all_zero) {
            LOG_WARN("control", "trajectory all-zero (x/y) — skipping, triggering L1 degrade");
            degrade_set_level(DEGRADE_L1, DEGRADE_REASON_PLANNING_TO);
            return;
        }
    }

    /* ── 机动分类器（留在 control）：这是机动轨迹吗？──
     * whole-trajectory any(v<0) 或 max_kappa>0.12。只决定"是否调用
     * ManeuverTracker"，不再推导 gear —— gear 由 tracker 的 s+exec v 决定，
     * Phase 2 前进段误判倒挡的旧 bug（曾致 y=11.13 出路面）结构上消失。 */
    bool has_reverse = false;
    double max_kappa = 0.0;
    for (uint32_t i = 0; i < n_pts; i++) {
        double k = fabs((double)traj.points[i].kappa);
        if (k > max_kappa) max_kappa = k;
        if ((double)traj.points[i].v < SAFETY_MANEUVER_REVERSE_V) has_reverse = true;
    }
    bool mv = has_reverse || (max_kappa > SAFETY_MANEUVER_KAPPA_ABS);
    if (mv != g.maneuver_mode) {
        LOG_WARN("control", "[MANEUVER] %d->%d has_rev=%d max_kappa=%.3f n_pts=%u",
                 (int)g.maneuver_mode, (int)mv, (int)has_reverse, max_kappa, n_pts);
    }
    if (mv && !g.maneuver_mode) {
        g.mv_tracker.init(traj.points, (int)n_pts, g.wheelbase);
        g.mv_tracker.setParams(g.mv_params);
    } else if (mv) {
        g.mv_tracker.setTrajectory(traj.points, (int)n_pts, g.wheelbase);
        g.mv_tracker.setParams(g.mv_params);
    } else if (g.maneuver_mode) {
        g.gear = GEAR_DRIVE;        /* 机动结束：复位巡航挡位基线 */
        g.gear_pending = false;
    }
    g.maneuver_mode = mv;

    /* 目标速度：巡航 = 轨迹近窗 1.5s 内最小 v（跟随减速/加速意图）；
     * 机动 = ManeuverTracker 每帧刷新（见 tick）。
     * 旧实现取轨迹末点 v：末点在 80m/4s 外，弯后全速值让 PID 弯中还在
     * 加速（陆家嘴实测 v=10.6 过 R=20 弯 → steer_limit_for_speed 按速
     * 限幅到 0.034 ≪ 所需 0.135 → 转向被锁、车直冲路口 → ROAD_GUARD）。
     * 近窗最小 v 把 ST 剖面的弯前减速提前透传到纵向 PID。 */
    if (!mv) {
        g.target_speed = adas_control::cruise_target_speed_in_horizon(
            traj.points, n_pts, g.current_speed);
    }
    g.has_target_speed = 1;

    /* lane_d / target_path_*：巡航 = 0.5s t_rel 前视点（原样保留，向后兼容）；
     * 机动 = tracker 前视点（tracker 横向反馈用的同一几何）。 */
    uint32_t d_idx = 0;
    if (mv) {
        const maneuver::TrackPoint& lp = g.mv_tracker.lookaheadPoint();
        g.lane_d = lp.l;
        g.target_path_y = lp.y;
        g.target_path_x = lp.x;
        g.target_path_heading = lp.heading;
        g.target_path_kappa = lp.kappa;
    } else {
        for (uint32_t i = 0; i < n_pts; i++) {
            if ((double)traj.points[i].t_rel_us >= 500000.0) {  /* 0.5s */
                d_idx = i;
                break;
            }
        }
        if (d_idx >= n_pts) d_idx = n_pts - 1;
        g.lane_d = (double)traj.points[d_idx].l;
        g.target_path_y = (double)traj.points[d_idx].y;
        g.target_path_x = (double)traj.points[d_idx].x;
        g.target_path_heading = (double)traj.points[d_idx].heading;
        g.target_path_kappa = (double)traj.points[d_idx].kappa;
        const uint64_t last_vstate_us = g.last_vstate_us.load();
        if (last_vstate_us == 0 || (clock_now_us() - last_vstate_us) > 500000ULL) {
            g.road_grade = (double)traj.points[d_idx].grade;
            g.last_grade_us.store(clock_now_us());
        }
    }
    g.target_road_center_y = g.target_path_y - g.lane_d * cos(g.target_path_heading);
    /* N-S 路（h=π/2）道路中心横向在 x 轴：target_path_x + l·sin(h)（2026-08 网格/OSM 兼容） */
    g.target_road_center_x = g.target_path_x + g.lane_d * sin(g.target_path_heading);
    if (g.cycle > 900 && g.cycle < 1000) {
        LOG_WARN("control", "[DBG traj] cycle=%d pts=%d v_last=%.2f d_la=%.2f valid=%d",
                 g.cycle, n_pts, (double)traj.points[n_pts - 1].v,
                 (double)traj.points[d_idx].l, traj.valid);
    }

    /* 存储路径点供 Stanley 横向控制使用 */
    pthread_mutex_lock(&g.ref_path_mtx);
    g.ref_path.clear();
    for (uint32_t i = 0; i < n_pts; i++) {
        ControlContext::RefPt rp;
        rp.x = (double)traj.points[i].x;
        rp.y = (double)traj.points[i].y;
        rp.h = (double)traj.points[i].heading;
        rp.kappa = (double)traj.points[i].kappa;
        rp.rs = (double)traj.points[i].s;
        rp.l = (double)traj.points[i].l;
        g.ref_path.push_back(rp);
    }
    pthread_mutex_unlock(&g.ref_path_mtx);

    g.last_ref_path_us.store(clock_now_us());  /* query_ref_at 陈旧检查依赖此时间戳 */
    g.has_planning.store(1);
    g.last_planning_us.store(clock_now_us());
}

/* on_ref_path 已移除：规划层通过 planning/trajectory 下发轨迹，
 * control 不独立订阅 road/ref_path。ref_path 仅由 on_trajectory 回调填充。 */

/**
 * query_ref_at — 查找 ref_path 中离 (ego_x, ego_y) 最近的参考点。
 *
 * 用于 Stanley 横向控制替代 curve_* 单段直线参考：
 *   - 返回该点的 (y, h, kappa) 让 ego 跟随多 edge + fork 路网（如匝道分叉）
 *   - ref_path 为空或陈旧 (>500ms 未更新) → 返回 false，调用方回退 curve_*
 *   - 最近点距离 > 5m（ego 已离开参考路径覆盖范围）→ 返回 false 避免误用
 *
 * 注意：ref_path 是 ego 前方 100m 的离散采样（5m 步长），最近点本身略偏 ego
 * 前方——这对横向控制是合理的（轻微前瞻）。
 */
static bool query_ref_at(double ego_x, double ego_y,
                         double& out_x, double& out_y,
                         double& out_h, double& out_kappa) {
    if (g.ref_path.empty()) return false;
    uint64_t now_us = clock_now_us();
    const uint64_t last_ref_path_us = g.last_ref_path_us.load();
    if (last_ref_path_us == 0 ||
        (now_us > last_ref_path_us &&
         now_us - last_ref_path_us > 500000ULL)) return false;

    pthread_mutex_lock(&g.ref_path_mtx);
    if (g.ref_path.empty()) {
        pthread_mutex_unlock(&g.ref_path_mtx);
        return false;
    }
    double best_d2 = 1e18;
    double best_px = 0.0, best_py = 0.0;
    double best_h = 0.0, best_l = 0.0, best_kappa = 0.0;
    const size_t rn = g.ref_path.size();
    if (rn == 1) {
        const auto& p = g.ref_path[0];
        double dx = p.x - ego_x;
        double dy = p.y - ego_y;
        best_d2 = dx * dx + dy * dy;
        best_px = p.x; best_py = p.y;
        best_h = p.h; best_l = p.l; best_kappa = p.kappa;
    } else {
        for (size_t i = 0; i + 1 < rn; ++i) {
            const auto& p0 = g.ref_path[i];
            const auto& p1 = g.ref_path[i + 1];
            double abx = p1.x - p0.x;
            double aby = p1.y - p0.y;
            double len2 = abx * abx + aby * aby;
            double t = 0.0;
            if (len2 > 1e-9) {
                t = ((ego_x - p0.x) * abx + (ego_y - p0.y) * aby) / len2;
                if (t < 0.0) t = 0.0;
                if (t > 1.0) t = 1.0;
            }
            double px = p0.x + t * abx;
            double py = p0.y + t * aby;
            double dx = px - ego_x;
            double dy = py - ego_y;
            double d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best_px = px;
                best_py = py;
                double dh = p1.h - p0.h;
                while (dh >  M_PI) dh -= 2.0 * M_PI;
                while (dh < -M_PI) dh += 2.0 * M_PI;
                best_h = p0.h + t * dh;
                while (best_h >  M_PI) best_h -= 2.0 * M_PI;
                while (best_h < -M_PI) best_h += 2.0 * M_PI;
                best_l = p0.l + t * (p1.l - p0.l);
                best_kappa = p0.kappa + t * (p1.kappa - p0.kappa);
            }
        }
    }
    if (best_d2 > 25.0 /* >5m, ego 偏离参考 */) {
        pthread_mutex_unlock(&g.ref_path_mtx);
        return false;
    }
    out_x     = best_px + best_l * sin(best_h);
    out_y     = best_py - best_l * cos(best_h);
    out_h     = best_h;
    out_kappa = best_kappa;
    pthread_mutex_unlock(&g.ref_path_mtx);
    return true;
}

/* ── 协程任务 ────────────────────────────────────────────────── */

static ClockLockstepSlot g_lockstep = {-1, 0};

class ControlTask : public CoroutineTask {
public:
    ControlTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport) {
        transport_ = transport;
    }

protected:
    Task run() override {
        /* BusQueueBridge 常驻订阅，替代 select_for 每次循环反复注册/退订 */
        BusQueueBridge ctrl_bridge(bus(),
            {TOPIC_FUSION_LOCALIZATION, TOPIC_PLANNING_TRAJECTORY});
        g.bridge_ok.store(ctrl_bridge.ok() ? 1 : 0);
        if (!ctrl_bridge.ok())
            LOG_ERROR("control",
                      "BusQueueBridge subscribe failed (%d topic(s)); "
                      "fusion/trajectory wakeup surface incomplete",
                      ctrl_bridge.subscribe_failures());
        while (!should_stop()) {
            /* recv_any_for: 等待 fusion 或 planning 消息（消息驱动），
             * 50ms 超时兜底保持 DATA_TIMEOUT fallback 及时性。 */
            clock_lockstep_sync(&g_lockstep, 100);
            (void)co_await ctrl_bridge.recv_any_for(50000);
            if (should_stop()) break;

            /* 40Hz rate limit */
            uint64_t _ctrl_now = clock_now_us();
            if (_ctrl_now - g.last_ctrl_us < 25000) continue;
            g.last_ctrl_us = _ctrl_now;

            g.cycle++;

            /* §11.2: heartbeat 上报 — monitor_node 的 degrade_supervisor_tick 据此检测超时 */
            degrade_supervisor_record_heartbeat("control_node", clock_now_us() / 1000);

            /* 热重载：每帧从 param_registry 重新读取参数，支持 flowctl param set 运行时修改 */
            g.kp = param_get_float("control.pid_kp");
            g.ki = param_get_float("control.pid_ki");
            g.kd = param_get_float("control.pid_kd");
            g.cfg_cruise_speed = param_get_float("control.cruise_speed");
            g.lat_kp           = param_get_float("control.lat_kp");
            g.lat_kd_heading   = param_get_float("control.lat_kd_heading");
            g.yaw_damping      = param_get_float("control.yaw_damping");
            g.lat_lookahead_gain = param_get_float("control.lat_lookahead_gain");
            g.k_v_lat          = param_get_float("control.k_v_lat");
            g.k_vy             = param_get_float("control.k_vy");
            g.k_vy_damp        = param_get_float("control.k_vy_damp");
            /* ManeuverTracker 调参热重载（control.mv_*） */
            g.mv_params.heading_gate_rad = param_get_float("control.mv_heading_gate_rad");
            g.mv_params.diverge_guard_rad= param_get_float("control.mv_diverge_guard_rad");
            g.mv_params.lookahead_m      = param_get_float("control.mv_lookahead_m");
            g.mv_params.speed_scan_m     = param_get_float("control.mv_speed_scan_m");
            g.mv_params.speed_floor_mps  = param_get_float("control.mv_speed_floor_mps");
            g.mv_params.gear_v_threshold = param_get_float("control.mv_gear_v_threshold");
            g.mv_params.gear_pending_speed=param_get_float("control.mv_gear_pending_speed");
            g.mv_params.lat_gain_dh      = param_get_float("control.mv_lat_gain_dh");
            g.mv_params.lat_gain_elat    = param_get_float("control.mv_lat_gain_elat");
            g.mv_params.max_steer        = param_get_float("control.mv_max_steer");
            g.mv_tracker.setParams(g.mv_params);
            /* Reset stale data flags: if no message received for >1000ms, clear flag */
            uint64_t now_us = clock_now_us();
            if (g.has_fusion.load() && now_us - g.last_fusion_us.load() > 1000000ULL) g.has_fusion.store(0);
            /* 字段级新鲜度（⑭ R5）：通道活着 ≠ ego 字段新鲜。位姿/
             * 速度任一字段戳陈旧（速度尖峰持续丢弃、抑制期无真值
             * 续命）即清 has_fusion 走 DATA_TIMEOUT 安全减速，不用
             * 冻结字段继续闭环。可选辅助量陈旧归零（中性值），
             * 不拿旧 grade/yaw_rate 做前馈/阻尼。 */
            if (g.has_fusion.load() &&
                !safety_ego_fields_fresh(now_us, g.last_pose_us.load(),
                                         g.last_speed_us.load()))
                g.has_fusion.store(0);
            if (!safety_arrival_is_fresh(now_us, g.last_grade_us.load(),
                                         SAFETY_GRADE_FRESH_US))
                g.road_grade = 0.0;
            if (!safety_arrival_is_fresh(now_us, g.last_yaw_rate_us.load(),
                                         SAFETY_YAW_RATE_FRESH_US))
                g.ego_yaw_rate = 0.0;
            if (g.has_planning.load() && now_us - g.last_planning_us.load() > 1000000ULL) g.has_planning.store(0);

            /* 数据陈旧时不跳过输出——发布安全减速指令，保持下游流水线畅通 */
            if (!g.has_fusion.load() || !g.has_planning.load()) {
                /* DATA_TIMEOUT fallback: 用最后缓存的 trajectory 路径点做横向保持。
                 * 控制层不做独立车道判定——committed_lane_side 已移到 planning。 */
                double fb_road_cx = 0.0, fb_road_c = 0.0, fb_road_heading = 0.0, fb_kappa_unused = 0.0;
                if (g.has_fusion.load()) {
                    if (!query_ref_at(g.ego_x, g.ego_y, fb_road_cx, fb_road_c, fb_road_heading, fb_kappa_unused)) {
                        /* ref_path 不可用 → 保持当前位置，不自推车道参考 */
                        fb_road_cx = g.ego_x;
                        fb_road_c = g.ego_y;
                        fb_road_heading = g.ego_heading;
                    }
                }
                /* 无 planning 时保持当前车道（road_center + lane_d），非自推目标车道。
                 * fb_road_c 是道路中心（0），lane_d 是上次轨迹的横向偏移（如 -5.25）。
                 * 旧实现用 fb_road_c 做目标 → 车被拉向道路中心而非当前车道。
                 * 横向误差沿参考线法向投影（N-S/E-W 通用，2026-08 网格地图修复）。 */
                double fb_target_y = (g.has_fusion.load() && g.ref_path.size() > 0)
                                     ? fb_road_c + g.lane_d
                                     : g.ego_y;
                if (g.has_fusion.load() && g.ref_path.size() > 0) {
                    g.road_center_y = fb_road_c;
                }
                double fb_nx = -sin(fb_road_heading);
                double fb_ny =  cos(fb_road_heading);
                double fb_tgt_x = fb_road_cx + g.lane_d * fb_nx;
                double fb_tgt_y = fb_road_c + g.lane_d * fb_ny;
                double fb_lat_error = (fb_tgt_x - g.ego_x) * fb_nx +
                                      (fb_tgt_y - g.ego_y) * fb_ny;
                double fb_cte_term  = atan2(g.lat_kp * fb_lat_error, fmax(g.current_speed, 3.0));
                /* fallback heading_term: 同主循环一样加 wrap + junction 守卫 */
                double fb_ref_h_eff = fb_road_heading;
                {
                    double dh = fb_ref_h_eff - g.ego_heading;
                    while (dh >  M_PI) dh -= 2.0 * M_PI;
                    while (dh < -M_PI) dh += 2.0 * M_PI;
                    if (fabs(dh) > 0.5) {
                        fb_ref_h_eff = g.ego_heading;
                    }
                }
                double fb_heading_term = g.lat_kd_heading * (g.ego_heading - fb_ref_h_eff);
                double fb_steer = fb_cte_term - fb_heading_term;
                double fb_steer_limit = steer_limit_for_speed(g.current_speed, 1.4);
                if (fb_steer >  fb_steer_limit) fb_steer =  fb_steer_limit;
                if (fb_steer < -fb_steer_limit) fb_steer = -fb_steer_limit;
                fb_steer = STEER_FILTER_NEW * fb_steer + STEER_FILTER_PREV * g.prev_steer;
                g.prev_steer = fb_steer;

                ControlRaw raw;
                memset(&raw, 0, sizeof(raw));  /* 禁未初始化字段（垃圾 gear 曾可概率触发机动豁免） */
                raw.seq      = g.cycle;
                raw.gear     = GEAR_DRIVE;
                raw.hazard   = true;
                raw.throttle = 0.0f;
                raw.brake    = 0.25f;  /* 温和减速，防止无人加速撞前车 */
                raw.steering = (float)fb_steer;
                raw.speed    = (float)g.current_speed;
                raw.target   = (float)fb_target_y;  /* 跟随 ego 所在车道中心 */
                raw.error    = (float)fb_lat_error;
                raw.confidence = 1.0f;   /* 规则主干：自评满置信 */
                memset(raw.mode, 0, sizeof(raw.mode));
                snprintf(raw.mode, sizeof(raw.mode), "DATA_TIMEOUT");

                uint8_t raw_buf[64];
                size_t  raw_len = sizeof(raw_buf);
                ControlRaw_serialize(&raw, raw_buf, &raw_len);
                /* 无条件发布：与正常路径一致，depth+drop_oldest 兜底而非跳过 */
                transport_publish(transport_, TOPIC_CONTROL_RAW_CMD,
                                  raw_buf, (uint32_t)raw_len);

                char cmd_text[256];
                snprintf(cmd_text, sizeof(cmd_text),
                         "throttle=0.00 brake=0.25 steer=%.4f "
                         "speed=%.1f target=%.1f error=%.1f mode=DATA_TIMEOUT",
                         fb_steer, g.current_speed, fb_target_y, fb_lat_error);
                transport_publish(transport_, TOPIC_CONTROL_RAW_CMD_TEXT,
                                  (const uint8_t*)cmd_text, (uint32_t)strlen(cmd_text) + 1);

                if (g.cycle % 20 == 1) {
                    LOG_WARN("control", "#%d DATA_TIMEOUT — lane-following fallback "
                             "(spd=%.1f, steer=%.4f, target_y=%.2f, err=%.2f)",
                             g.cycle, g.current_speed, fb_steer, fb_target_y, fb_lat_error);
                }

                /* L3-P2 可观测性：本分支上方 `continue`，会**跳过**函数后半段那条
                 * 常规 control/debug 发布 → 降级路径（planning 掉线后的车道保持
                 * fallback）在拓扑 JSON 里完全不可见，评估器只能看到 driver_mode
                 * 停在最后一个正常值。P2 的放行条件是「每类注入故障都有**可观测的**
                 * 降级路径」，故此处补一条最小 debug（只带上本分支实际持有的量，
                 * 不复用常规块——那块的局部量在 fallback 路径上不存在）。
                 * 频率与常规块一致（每 10 帧≈2Hz），避免刷爆总线。 */
                if (g.cycle % 10 == 0) {
                    cJSON* fdbg = cJSON_CreateObject();
                    cJSON_AddNumberToObject(fdbg, "seq", g.cycle);
                    cJSON_AddNumberToObject(fdbg, "ego_x", g.ego_x);
                    cJSON_AddNumberToObject(fdbg, "ego_y", g.ego_y);
                    cJSON_AddNumberToObject(fdbg, "ego_heading", g.ego_heading);
                    cJSON_AddNumberToObject(fdbg, "speed", g.current_speed);
                    cJSON_AddNumberToObject(fdbg, "target_y", fb_target_y);
                    cJSON_AddNumberToObject(fdbg, "lat_error", fb_lat_error);
                    cJSON_AddNumberToObject(fdbg, "steer", fb_steer);
                    cJSON_AddNumberToObject(fdbg, "throttle", 0.0);
                    cJSON_AddNumberToObject(fdbg, "brake", 0.25);
                    cJSON_AddStringToObject(fdbg, "mode", "DATA_TIMEOUT");
                    cJSON_AddBoolToObject(fdbg, "hazard", false);
                    cJSON_AddBoolToObject(fdbg, "mpc_used", false);
                    cJSON_AddNumberToObject(fdbg, "has_planning", 0.0);
                    char* fdbg_s = cJSON_PrintUnformatted(fdbg);
                    transport_publish(transport_, TOPIC_CONTROL_DEBUG,
                                      (const uint8_t*)fdbg_s,
                                      (uint32_t)strlen(fdbg_s) + 1);
                    free(fdbg_s);
                    cJSON_Delete(fdbg);
                }
                continue;
            }

            /* 道路几何参数：仅来自 planning/trajectory 的 ref_path 参考点。
             * 控制层不再独立计算 road_center_y，不做车道判定。
             *
             * 优先用 query_ref_at 返回的**本地**参考（离 ego 最近的轨迹点）：
             * road_c/heading/kappa 都在 ego 当前位置，弯道处 lat_error 才是
             * 真横向误差。旧实现一律覆盖成轨迹 0.5s 前视点（target_path_*）——
             * 前视点在弯道上比 ego 当前位置高 → lat_error 虚高 → 车持续往
             * 弯内侧漂，S 弯里稳态偏出 ~3m（贴着道路中心而非目标车道）。
             * 只有本地查询失败（轨迹稀疏/ego 偏离>5m）才回退前视点。 */
            double ref_road_heading = 0.0;
            double ref_kappa = 0.0;
            double road_cx = g.road_center_x;  /* 默认保持上一帧值 */
            double road_c  = g.road_center_y;
            bool ref_ok = query_ref_at(g.ego_x, g.ego_y,
                                       road_cx, road_c, ref_road_heading, ref_kappa);
            if (!ref_ok) {
                /* ref_path 不可用：回退到轨迹前视点几何，否则 heading/kappa 归零 */
                ref_road_heading = 0.0;
                ref_kappa = 0.0;
                if (g.has_planning.load()) {
                    road_cx = g.target_road_center_x;
                    road_c = g.target_road_center_y;
                    ref_road_heading = g.target_path_heading;
                    ref_kappa = g.target_path_kappa;
                }
            }
            g.road_center_x = road_cx;
            g.road_center_y = road_c;

            /* 车道保持目标：本地道路中心 + 轨迹 lane_d。
             * 控制层不做独立车道判定——committed_lane_side 已移到 planning。
             *
             * 目标用本地 road_c（query_ref_at 最近点），不用轨迹前视点
             * target_path_y：弯道上前视点 y 高于 ego 当前位置，直用会让
             * lat_error 虚高 → 车往弯内侧漂（S 弯稳态偏 ~3m）。本地
             * road_c + lane_d·n̂ 就是 ego 所在弧位处的车道中心。
             *
             * 2026-08-14 方向无关化（网格/OSM 兼容）：旧实现横向误差只投影
             * 到世界 y 轴（lat_err = (target_y - ego_y)·cos(h)），N-S 路
             * （h=π/2）cos=0 → 横向全失效 → ego 横向失控（网格地图实测）。
             * 改为目标点沿参考线左法向 n̂=(-sin h, cos h) 偏移 lane_d，
             * lat_err_n = (target - ego)·n̂ 对任意行进方向自洽。 */
            double ref_nx = -sin(ref_road_heading);
            double ref_ny =  cos(ref_road_heading);
            /* 轨迹点 l = 相对目标车道参考线（lane_ref）的 d_out；query_ref_at
             * 用本地点 l 重建 lane_ref 中心，再叠加 0.5s 前视点的 g.lane_d，
             * 得 target = p_local + (d_out_look - d_out_local)·n̂：既保留前视
             * 收敛（变道/绕行），又不会在道路连接处混淆 map_ref 段偏移。 */
            double target_px = g.road_center_x + g.lane_d * ref_nx;
            double target_py = g.road_center_y + g.lane_d * ref_ny;
            double cruise_lane_y = g.has_planning.load() ? target_py : g.ego_y;
            /* 出路沿恢复：不管有没有 planning，只要横向偏距 >> 道路范围就强制回车道。
             * 出路沿后 Frenet 仍可能输出轨迹（投影到参考线外推），让 has_planning=1，
             * 旧 recovery 不触发。必须无条件拦截。
             * 2026-08-05 去硬编码：旧实现 -1.75 写死"前进车道"，掉头返程（西行）
             * 出路沿时把车拽向对向侧（方向盲）。改为恢复 ego 所在侧的第一条车道
             * （road_center ± 半车道宽），前进/返程自洽。control 刻意不订阅
             * lane_width（保持独立），1.75 = 标准 3.5m 车道半宽。
             * 2026-08-14 横向偏距改用法向投影（N-S/E-W 通用）。 */
            {
                double lat_off = (g.ego_x - g.road_center_x) * ref_nx +
                                 (g.ego_y - g.road_center_y) * ref_ny;
                if (fabs(lat_off) > 15.0) {
                    const double side = (lat_off >= 0.0) ? 1.0 : -1.0;
                    target_px = g.road_center_x + side * 1.75 * ref_nx;
                    target_py = g.road_center_y + side * 1.75 * ref_ny;
                    cruise_lane_y = target_py;
                    g.integral = 0;  /* 出路沿时清零积分，防止恢复后积分饱和 */
                }
            }

            /* ── 死锁恢复: 车长时间近乎静止时，给一点前向油门打破静摩擦 ── */
            if (fabs(g.current_speed) < STUCK_SPEED_MPS) {
                g.stuck_timer += CONTROL_DT_S;
            } else {
                g.stuck_timer = 0.0;
            }

            /* ── 全域速度死锁恢复: 无论 y 位置, 速度持续为0超过阈值就给小油门 ── */
            if (fabs(g.current_speed) < STUCK_SPEED_MPS) {
                g.speed_zero_timer += CONTROL_DT_S;
            } else {
                g.speed_zero_timer = 0.0;
            }

            /* ── 纵向控制：Apollo 原则 —— control 是纯轨迹跟随器 ──
             * 速度唯一来源是 planning 轨迹末点 v（g.target_speed）。
             * control 不做速度决策：没有 cfg_cruise_speed 覆盖、没有 boost、没有 overspeed 降档。
             *
             * 无轨迹时（has_planning=0）acc_target=0 → 匀减速停车。
             * 这里的 has_planning 检查在上方 DATA_TIMEOUT 分支已 continue，
             * 所以走到这里时 has_planning 必为 1。但保险起见仍做检查。 */
            /* ── 机动执行：ManeuverTracker 每帧推进 s + 算 steer/target/gear ──
             * 放在 acc_target 之前：让下方纵向 PID（含 reverse mirror）和 MRM
             * 叠加读到新鲜的 target_speed / gear。tracker 只做跟随，纵向 PID 留在
             * control（复用已验证的 reverse mirror + anti-windup + SHIFT_STOP）。 */
            maneuver::ManeuverResult mv_res;
            if (g.maneuver_mode && g.mv_tracker.hasTrajectory()) {
                mv_res = g.mv_tracker.tick(g.ego_x, g.ego_y, g.ego_heading,
                                           g.current_speed, CONTROL_DT_S);
                g.gear         = (mv_res.gear == -1) ? GEAR_REVERSE : GEAR_DRIVE;
                g.gear_pending = mv_res.gear_pending;
                g.target_speed = mv_res.target_speed;   /* 覆盖 on_trajectory 的巡航末点 */
                g.prev_steer   = mv_res.steer;          /* 平滑机动→巡航 */
                /* 刷新参考几何跟随 s（planning 未必每帧都发新轨迹） */
                const maneuver::TrackPoint& lp = g.mv_tracker.lookaheadPoint();
                g.lane_d = lp.l;
                g.target_path_y = lp.y;
                g.target_path_x = lp.x;
                g.target_path_heading = lp.heading;
                g.target_path_kappa = lp.kappa;
                g.target_road_center_y = g.target_path_y - g.lane_d * std::cos(g.target_path_heading);
                g.target_road_center_x = g.target_path_x + g.lane_d * std::sin(g.target_path_heading);
            }

            double acc_target;
            if (g.has_planning.load() && g.has_target_speed) {
                acc_target = g.target_speed;  /* 纯轨迹跟随 */
            } else {
                acc_target = 0.0;  /* 无轨迹 → 停车 */
            }
            /* L3-P1 MRM（safety/mrm_request）：tor_manager 请求最小风险停车 →
             * 纵向目标强制 0，**保留横向跟随**（沿轨迹车道内减速停车）。
             * 与 degrade_ladder 正交（不碰其单调升级/自动清除语义）。 */
            if (g.mrm_active.load() || g.automation_stop.load()) {
                /* MRM / TOR 接管 / MRM 完成 OFF：纵向目标强制 0。
                 * 接管后自动化不再给油，OFF 后不自动起步（safety 出口同口径锁存）。 */
                acc_target = 0.0;
                g.integral = 0;
            }
            /* 停车指令时清 PID 积分，抗 windup */
            if (acc_target < 0.01 && g.integral > 0) {
                g.integral = 0;
            }

            /* 横向目标：直接使用 trajectory 提供的 lane_d（planning 负责车道决定）。
             * 无变道场景下, cruise_lane_y = road_center_y + lane_d 即为目标车道中心。 */
            double effective_target_y = cruise_lane_y;

            /* §11.2 MRM 前置：降级必须在 PID 之前生效。
             * 职责分明：降级速度上限的唯一权威 = degrade_ladder 的 l1_speed_limit
             * （L2=3.0 爬行 / L3=0 停车）。control 不得自行硬编码"L2→停车"——
             * 那会把瞬时心跳抖动（WSL 过载 500ms）放大成永久趴窝。
             *
             * 自动恢复：L2/L3 均支持 3s 停稳后清降级。L2 原只限速不恢复，
             * 导致碰撞后 safety_control 设 L2 → 车卡在 0 永不解锁
             * （2026-08-03 事故链：冷启动碰撞 → L2 → 永久 MRM）。 */
            {
                /* 降级单源：只读 ③ degrade_layer_action，不再裸读全局字段
                 * （旧双消费路径与 safety 出口分叉，L1 限速两边都不落地）。 */
                const DegradeAction degrade_action = degrade_layer_action();
                const double degrade_limit = safety_degrade_speed_limit(
                    degrade_action.degrade_level, degrade_action.speed_limit);
                bool stalled = (fabs(g.current_speed) < 0.5);
                if (degrade_action.degrade_level >= DEGRADE_L3) {
                    g.target_speed = 0.0;
                    acc_target = 0.0;
                    g.integral = 0;
                    if (stalled) {
                        g.mrm_stall_us += CONTROL_DT_S * 1e6;
                        if (g.mrm_stall_us > 3000000.0) {
                            if (degrade_recover_stalled_gated(
                                    degrade_action.degrade_reason)) {
                                g.mrm_stall_us = 0;
                                g.integral = 0;
                                g.last_recover_blocked_log_us = 0;
                                LOG_WARN("control",
                                         "MRM auto-recover(L3): stalled 3s at spd=%.1f — degrade cleared",
                                         g.current_speed);
                            } else {
                                /* 死节点在场：保持降级与停稳计时，恢复后重试 */
                                log_recover_blocked(3, degrade_action.degrade_reason);
                            }
                        }
                    } else {
                        g.mrm_stall_us = 0;
                    }
                } else if (degrade_action.degrade_level >= DEGRADE_L2) {
                    if (acc_target > degrade_limit) acc_target = degrade_limit;   /* 爬行，不停车 */
                    /* L2 自动恢复：停稳 3s 后清降级。与 L3 同理——
                     * 碰撞后 safety_control 设 L2，车已停但降级永不解锁。 */
                    if (stalled) {
                        g.mrm_stall_us += CONTROL_DT_S * 1e6;
                        if (g.mrm_stall_us > 3000000.0) {
                            if (degrade_recover_stalled_gated(
                                    degrade_action.degrade_reason)) {
                                g.mrm_stall_us = 0;
                                g.integral = 0;
                                g.last_recover_blocked_log_us = 0;
                                LOG_WARN("control",
                                         "MRM auto-recover(L2): stalled 3s at spd=%.1f — degrade cleared",
                                         g.current_speed);
                            } else {
                                log_recover_blocked(2, degrade_action.degrade_reason);
                            }
                        }
                    } else {
                        g.mrm_stall_us = 0;
                    }
                } else if (degrade_action.degrade_level >= DEGRADE_L1) {
                    /* L1 限速落地：action.speed_limit 为 0 哨兵时由
                     * safety_degrade_speed_limit 兜底，禁止降级不限速。 */
                    if (acc_target > degrade_limit) acc_target = degrade_limit;
                    g.mrm_stall_us = 0;
                } else {
                    g.mrm_stall_us = 0;
                }
            }

            /* ── target 加速限幅（2026-08-05，planning 重生后）──
             * ST 图每 0.5s 重规划 + behavior 状态切换会让 target_speed 突跳
             * （实测 Δ17-20 m/s），PID 直接追 → 油门/刹车突变 → 车一顿一顿。
             * 不对称限幅：正向(加速)限 2 m/s²（平滑起步，防冲），负向(减速)
             * 不限（红灯/障碍的急刹是安全必需，不能平滑掉）。
             * g.target_slew_v 跨帧保持，仅限 planning 轨迹目标（acc_target）。 */
            {
                static double target_slew_v = 0.0;   /* 上一帧平滑后的目标 */
                static int    target_slew_init = 0;
                if (!target_slew_init) {
                    target_slew_v = acc_target;
                    target_slew_init = 1;
                }
                double dv = acc_target - target_slew_v;
                const double MAX_ACCEL = 2.0;        /* m/s² 正向限幅 */
                if (dv > MAX_ACCEL * CONTROL_DT_S)
                    dv = MAX_ACCEL * CONTROL_DT_S;
                /* 负向不限（急刹必需） */
                target_slew_v += dv;
                acc_target = target_slew_v;
            }

            double error = acc_target - g.current_speed;
            double lat_error = effective_target_y - g.ego_y;
            /* 横向误差沿参考线左法向投影：n̂=(−sinθ,cosθ)。
             * 旧实现只取世界 y 差分量（lat_error·cosθ），N-S 路（θ=π/2）
             * cosθ=0 → 横向全失效 → ego 横向失控（2026-08 网格地图实测）。
             * 现用完整目标点 (target_px,target_py) 投影到 n̂，对任意行进方向
             * 自洽；E-W（θ=0）与返程（θ=π）退化为旧值，零回归。
             * Stanley/MPC/psi_des 全链假设"正误差=左打舵"在法向框架下成立。 */
            double lat_err_n = (target_px - g.ego_x) * ref_nx +
                               (target_py - g.ego_y) * ref_ny;
            if (g.cycle % 100 == 0 || fabs(lat_error) > 0.5) {
                LOG_WARN("control", "[DBG_LAT] cyc=%d lane_d=%.2f rc_y=%.2f tgt_y=%.2f ego_y=%.2f lat_err=%.2f spd=%.1f gear=%d",
                         g.cycle, g.lane_d, g.road_center_y, effective_target_y, g.ego_y,
                         lat_error, g.current_speed, (int)g.gear);
            }
            double throttle = 0, brake = 0, steer = 0;
            const char* mode = "NONE";

            /* PID 纵向 — 倒车时镜像速度符号，让 PID 始终在正域工作。
             * 倒车：target=-3.0, current=-1.0 → pid_target=3.0, pid_current=1.0
             * → error=2.0 → output>0 → throttle=+ → 最后取反为负油门。 */
            double pid_target = acc_target;
            double pid_current = g.current_speed;
            bool is_reverse = (g.gear == GEAR_REVERSE);
            if (is_reverse) {
                pid_target = -acc_target;
                pid_current = -g.current_speed;
            }
            double pid_error = pid_target - pid_current;

            g.integral += pid_error * 0.05;
            if (g.integral > 500)  g.integral = 500;
            if (g.integral < -200) g.integral = -200;

            double derivative = (pid_error - g.prev_error) / 0.05;
            double output = g.kp * pid_error + g.ki * g.integral + g.kd * derivative;

            if (output > 0) {
                throttle = output / 5000.0;
                if (throttle > 1.0) throttle = 1.0;
                brake = 0;
                mode = (fabs(acc_target) <= 0.05 && fabs(g.current_speed) < 0.15)
                    ? "HOLD" : (is_reverse ? "REV_ACCEL" : "ACCEL");
            } else {
                throttle = 0;
                brake = (-output) / 8000.0;
                if (brake > 1.0) brake = 1.0;
                mode = is_reverse ? "REV_BRAKE" : "BRAKE";
            }
            /* 倒车：油门取反（flowsim physics 用负油门触发倒车） */
            if (is_reverse) throttle = -throttle;

            /* 机动换挡刹停：gear_pending = 带速想换挡（掉头 Phase 2→3 D→R
             * 交界）。巡航 PID 是减速工况标定的，对 2.4m/s 只给 0.23 brake
             * （decel≈1.2m/s²，需 1.9s/2.3m），车还没停就冲过倒车段、最近点
             * 跳到 Phase 4 正向 → gear 翻回 D → 加速冲出路面（2026-08-03
             * 实测 y=8.5）。换挡必须物理刹停，直接给全刹——这就是掉头
             * 三把方向的"停"字。 */
            if (g.maneuver_mode && g.gear_pending) {
                throttle = 0.0;
                brake = 1.0;
                mode = "SHIFT_STOP";
                g.integral = 0;  /* 全刹时清积分，防换挡后残余积分反向推车 */
            } else if (fabs(acc_target) <= 0.02 && fabs(g.current_speed) < 0.15) {
                /* 精确驻车保持（PRECISION_HOLD）或坡道驻停：制动力锁止零溜车 */
                throttle = 0.0;
                brake = 0.65;
                mode = "HOLD";
                g.integral = 0.0;
            } else if (g.gear == GEAR_DRIVE && g.road_grade > 0.01) {
                /* 上坡坡度前馈补偿重力分量 + 抑制防溜车 */
                double grade_ff = std::min(0.28, std::max(0.0, 0.55 * std::sin(g.road_grade)));
                if (g.current_speed < 0.0 && acc_target > 0.02) {
                    brake = 0.0;
                    throttle = std::max(throttle, std::max(0.22, grade_ff));
                    g.integral = std::max(g.integral, 0.0);
                } else if (acc_target > 0.05 && throttle > 0.0) {
                    throttle = std::min(1.0, throttle + grade_ff);
                }
            }

            /* Anti-windup：error 从正翻负时（加速→减速切换），积分饱和是追尾主因。
             * 加速阶段积分可累积到 +500（I=50×+500=+25000），此时减速指令 P=800×(-8)=-6400，
             * 总量 +18600 → 油门全开撞上去。
             * 修复：error 翻负且 |error|>2 时直接清零正积分；正常饱和时慢速泄放。 */
            if (pid_error < -2.0 && g.integral > 0) {
                g.integral = 0;  /* 从加速切到减速，残余正积分是催命符，立刻清零 */
            } else {
                if (g.integral > 0 && throttle >= 1.0 && pid_error > 0)
                    g.integral -= pid_error * 0.05;
                if (g.integral > 0 && brake >= 1.0 && pid_error < 0)
                    g.integral += pid_error * 0.05;
            }
            /* 2026-08-05 掉头卡死修复（负积分对称清除）：Phase 1 刹停到 0 时
             * error<0 使积分转负，目标翻正（驻停/慢转 target>0）后负积分残留把车
             * 钉在原地 —— 掉头返程实测 spd=0 target=0.5 brk=0.13 卡死 30s timeout。
             * 机动模式下车近停且 target 为正时清负积分，让车能起步继续轨迹。 */
            if (g.maneuver_mode && g.integral < 0 &&
                pid_error > 0.2 && fabs(g.current_speed) < 1.0) {
                g.integral = 0;
            }
            g.prev_error = pid_error;

            /* ── LTV MPC 横向控制 ──
             * 机动模式（掉头/倒车）跳过：MPC 线性化假设小转角误差动力学，
             * 满舵弧 + 倒挡在其模型域外，直接走 Stanley + kappa 前馈。 */
            bool mpc_used = false;
            if (g.use_ltv_mpc && !g.maneuver_mode && g.has_planning.load() && g.ref_path.size() > 1) {
                if (!g.ltv_mpc) {
                    g.ltv_mpc = ltv_mpc_create(&g.ltv_mpc_cfg);
                }
                if (g.ltv_mpc) {
                    /* 校准 + 热重载：把 MPC 配置钉到车辆实际转向包络与 40Hz
                     * 控制周期，避免模型/执行器脱节导致的过激或抖动。
                     *  - max_steer 按当前车速经 steer_limit_for_speed(1.4) 取巡航
                     *    包络（与 Stanley 回退同口径），MPC 才不会误以为有超出
                     *    执行器权限的舵量（此前硬编码 0.35，是真实权限的 2~8 倍）。
                     *  - dt 取 40Hz 控制周期；horizon/权重由 param_registry 注入。 */
                    int mh = (int)param_get_float("control.mpc_horizon");
                    if (mh > LTV_MPC_MAX_HORIZON) mh = LTV_MPC_MAX_HORIZON;
                    if (mh < 1) mh = 1;
                    double e_y = -lat_err_n;
                    /* 机动自适应转向包络（2026-08-15 仿真标定）：大横向误差
                     * （变道/避障）用 2.4 m/s²（与 ROAD_GUARD 同档），巡航小误差
                     * 用 1.4 m/s² 舒适包络。统一 1.4 在 12m/s 只给 0.026rad，
                     * 变道最小可行时间贴边 + 增量式控制慢半拍 → 饱和摇摆
                     * （control_sim obstacle 场景复现：y 超调 ±2m 甩到对向车道）。 */
                    const double lat_env = (fabs(e_y) > 0.5) ? 2.4 : 1.4;
                    g.ltv_mpc_cfg.dt         = param_get_float("control.mpc_dt");
                    g.ltv_mpc_cfg.horizon    = mh;
                    g.ltv_mpc_cfg.max_steer  = steer_limit_for_speed(fabs(g.current_speed), lat_env);
                    g.ltv_mpc_cfg.max_dsteer = param_get_float("control.mpc_max_dsteer");
                    g.ltv_mpc_cfg.q_y        = param_get_float("control.ltv_q_y");
                    g.ltv_mpc_cfg.q_psi      = param_get_float("control.ltv_q_psi");
                    g.ltv_mpc_cfg.q_delta    = param_get_float("control.mpc_q_delta");
                    g.ltv_mpc_cfg.r_ddelta   = param_get_float("control.ltv_r_ddelta");
                    g.ltv_mpc_cfg.qf_y       = param_get_float("control.mpc_qf_y");
                    g.ltv_mpc_cfg.qf_psi     = param_get_float("control.mpc_qf_psi");
                    ltv_mpc_update_config(g.ltv_mpc, &g.ltv_mpc_cfg);
                    double heading_error = g.ego_heading - ref_road_heading;
                    while (heading_error >  M_PI) heading_error -= 2.0 * M_PI;
                    while (heading_error < -M_PI) heading_error += 2.0 * M_PI;
                    /* e_psi 约定 = ego_heading − ref_heading（左为正），与求解器
                     * 模型 ė_y=v·e_psi 自洽；旧代码取反（ref−ego）导致航向反馈
                     * 变正反馈，MPC 一启用就来回甩（2026-08-15 定位）。 */
                    double e_psi = heading_error;
                    ltv_mpc_set_state(g.ltv_mpc, e_y, e_psi, g.prev_steer, g.current_speed);
                    double v_ref[LTV_MPC_MAX_HORIZON];
                    double kappa_ref[LTV_MPC_MAX_HORIZON];
                    int n_ref = (int)g.ref_path.size() < LTV_MPC_MAX_HORIZON ?
                                 (int)g.ref_path.size() : LTV_MPC_MAX_HORIZON;
                    for (int i = 0; i < n_ref; i++) {
                        v_ref[i] = g.target_speed;
                        kappa_ref[i] = g.ref_path[i].kappa;
                    }
                    ltv_mpc_set_reference(g.ltv_mpc, v_ref, kappa_ref, n_ref);
                    double mpc_steer_delta = 0.0;  /* 转向速率 (rad/s) */
                    int rc = ltv_mpc_solve(g.ltv_mpc, &mpc_steer_delta);
                    if (rc == LTV_MPC_OK) {
                        /* mpc_steer_delta 是转向速率(rad/s)，须按步长积分得到本周期
                         * 转角增量（修复：此前漏乘 dt，每帧舵量被放大 ~20×）。 */
                        steer = g.prev_steer + mpc_steer_delta * g.ltv_mpc_cfg.dt;
                        /* 与 Stanley 回退同口径：输出转角钉到自适应转向包络 */
                        double mpc_limit = steer_limit_for_speed(fabs(g.current_speed), lat_env);
                        if (steer >  mpc_limit) steer =  mpc_limit;
                        if (steer < -mpc_limit) steer = -mpc_limit;
                        g.prev_steer = steer;
                        mpc_used = true;
                    }
                }
            }

            /* ── Stanley 横向控制（LTV MPC 未启用或求解失败时回退）── */
            if (!mpc_used && g.maneuver_mode) {
                /* ── 机动横向：ManeuverTracker.tick() 已在 acc_target 前算好 ──
                 * 几何跟踪（kappa 前馈 + 车体系 e_lat/dh 反馈，倒挡反号）
                 * 与 ±0.60 限幅都在 tracker 内部。这里只取结果跳过巡航 Stanley。 */
                steer = mv_res.steer;
                g.prev_steer = steer;
                if (!g.gear_pending && strcmp(mode, "HOLD") != 0) {
                    mode = "MANEUVER";
                }
                mpc_used = true;
            }
            if (!mpc_used && fabs(acc_target) <= 0.02 && fabs(g.current_speed) < 0.12 &&
                fabs(ref_kappa) < 0.02) {
                /* 静止精确驻车保持（PRECISION_HOLD 等）：回正方向盘至 0° */
                double ds = -g.prev_steer;
                if (ds >  0.06) ds =  0.06;
                if (ds < -0.06) ds = -0.06;
                steer = g.prev_steer + ds;
                if (fabs(steer) < 0.005) steer = 0.0;
                g.prev_steer = steer;
                mpc_used = true;
            }
            if (!mpc_used) {
                steer = 0.0;
                {
                    /* 倒车时用绝对值做横向控制：速度符号翻转会导致
                     * v_lat_actual 和 cte_term 符号反转，steer 反向。 */
                    double abs_speed = fabs(g.current_speed);
                    double speed_eff = fmax(abs_speed, 3.0);
                    double v_lat_actual = abs_speed *
                        sin(g.ego_heading - ref_road_heading);
                    /* v_y_des = k_vy * e_lat - k_vy_damp * v_lat（参考系左法向，巡航模式） */
                    double v_y_des = g.k_vy * lat_err_n - g.k_vy_damp * v_lat_actual;
                    double psi_des = ref_road_heading;
                    {
                        double vy_ratio = v_y_des / speed_eff;
                        if (vy_ratio > 0.5) vy_ratio = 0.5;
                        if (vy_ratio < -0.5) vy_ratio = -0.5;
                        psi_des = ref_road_heading + asin(vy_ratio);
                    }
                    double delta_ff = atan(g.wheelbase * v_y_des /
                                            (speed_eff * speed_eff + 1e-6));
                    /* heading_term 跟踪 ψ_des（clamp 防大角度突变） */
                    double ref_h_eff = psi_des;
                    {
                        double dh = ref_h_eff - g.ego_heading;
                        while (dh >  M_PI) dh -= 2.0 * M_PI;
                        while (dh < -M_PI) dh += 2.0 * M_PI;
                        if (fabs(dh) > 0.5) ref_h_eff = g.ego_heading;
                    }
                    double cte_term     = atan2(g.lat_kp * lat_err_n, speed_eff);
                    double heading_term;
                    {
                        /* wrap：返程 heading 在 ±π 边界抖动时，ego_h=3.1 与
                         * ref_h_eff=-3.1 等价，裸差 6.2 会打满舵。 */
                        double dh_t = g.ego_heading - ref_h_eff;
                        while (dh_t >  M_PI) dh_t -= 2.0 * M_PI;
                        while (dh_t < -M_PI) dh_t += 2.0 * M_PI;
                        /* 速度调度阻尼：kd 随车速升，压高速出弯过冲（见 LAT_KD_SPEED_* 注释） */
                        double kd = g.lat_kd_heading;
                        if (LAT_KD_SPEED_SLOPE > 0.0) {
                            kd = g.lat_kd_heading + LAT_KD_SPEED_SLOPE * (abs_speed - LAT_KD_SPEED_REF);
                            if (kd > LAT_KD_MAX) kd = LAT_KD_MAX;
                            if (kd < g.lat_kd_heading) kd = g.lat_kd_heading;
                        }
                        heading_term = kd * dh_t;
                    }
                    double yaw_damp_term = g.yaw_damping * g.ego_yaw_rate;
                    double kappa = 0.50 * ref_kappa + 0.50 * g.prev_ref_kappa;
                    g.prev_ref_kappa = kappa;
                    double ff_weight = 1.0;
                    if (fabs(kappa) > 1e-9 && g.curve_ff_boost_radius_m > 1.0) {
                        double R = 1.0 / fabs(kappa);
                        if (R <= g.curve_ff_boost_radius_m) {
                            double t = (g.curve_ff_boost_radius_m - R) /
                                       fmax(15.0, g.curve_ff_boost_radius_m - 20.0);
                            if (t > 1.0) t = 1.0;
                            if (t < 0.0) t = 0.0;
                            ff_weight = 1.0 + (g.curve_ff_boost_factor - 1.0) * t;
                        }
                    }
                    double ff_term = g.wheelbase * kappa * ff_weight;

                    steer = cte_term - heading_term - yaw_damp_term + ff_term + delta_ff;
                    /* 机动模式放开限幅到满舵 0.60rad：巡航限幅 0.16rad 的转弯
                     * 半径 ≥16.7m，无法执行规划的掉头弧（0.45rad，R≈5.6m）。
                     * flowsim 物理层看到 |steer|>0.28 会同步 steer_override。 */
                    /* 巡航横向加速度权限 1.4→4.0（2026-08-15 陆家嘴实测）：
                     * ST 规划允许 a_lat≤4.25 (5×0.85 安全系数)，控制只准 1.4
                     * → v=7.9 过 R=20 弯时限幅 0.061 ≪ 所需 0.135，转向被锁
                     * 车直冲叉路。4.0 与规划预算对齐；直道上该限幅不约束
                     * 微小修正（所需 a_lat≪1），不影响舒适性。 */
                    double steer_limit = g.maneuver_mode
                        ? 0.60 : steer_limit_for_speed(abs_speed, 4.0);
                    if (steer >  steer_limit) steer =  steer_limit;
                    if (steer < -steer_limit) steer = -steer_limit;
                    steer = STEER_FILTER_NEW * steer + (1.0 - STEER_FILTER_NEW) * g.prev_steer;
                    if (!g.maneuver_mode) {
                        const double max_dsteer = 0.035; /* 40Hz 下限制 ~1.4 rad/s，防摆头 */
                        double ds = steer - g.prev_steer;
                        if (ds >  max_dsteer) steer = g.prev_steer + max_dsteer;
                        if (ds < -max_dsteer) steer = g.prev_steer - max_dsteer;
                    }
                    if (fabs(steer) < 0.005) steer = 0.0;
                    g.prev_steer = steer;
                }
            }

            /* §11.2 降级阶梯（MRM 目标已在前置块处理，此处仅标记模式） */
            {
                if (degrade_layer_action().degrade_level >= DEGRADE_L2) {
                    mode = g.maneuver_mode ? "MRM+MANEUVER" : "MRM";
                }
                /* L1: 禁变道——planning 的 overtake_state 会被忽略，control 只巡航 */

                /* §n: Req/Reply — 每 ~5s 查询一次 safety 状态（非阻塞同步请求） */
                if (g.cycle % 100 == 1) {
                    Message reply;
                    memset(&reply, 0, sizeof(reply));
                    int rc = message_bus_request(bus(), "safety/status", "control_node",
                                                 nullptr, 0, &reply, 100);
                    if (rc == 0 && reply.data_size > 0) {
                        LOG_DEBUG("control", "safety/status: %.*s",
                                  (int)reply.data_size, (const char*)reply.data);
                    }
                }
            }

            /* ── Safety overrides ── */

            /* 目标车道中心 = 道路中心 + 横向偏移在世界系的投影。
             * lane_d 是 trajectory 前视点的 Frenet 横向 offset（参考线法向），
             * 映射到世界 y 需乘 cos(ref_road_heading)：前进(h=0) → +lane_d；
             * 掉头返程(h=π) → -lane_d。与第 313 行 road_c 的推导
             * (target_path_y - lane_d*cos(h)) 互逆，返程时符号自洽——否则
             * target_lane_center 落到对侧车道、y_from_target 虚高 >3m 误触
             * ROAD_GUARD，把在正确车道正常行驶的 ego 强行限速打转。 */
            double target_lane_center = road_c + g.lane_d * cos(ref_road_heading);

            /* 接近路沿增强拉回：偏离目标车道中心 >4.5 时限制 steer 幅度，
             * 避免大 steer 冲出路沿。旧实现用 |ego_y - road_c|，对 4 车道
             * 外车道（y=±5.25）永远 >4.5 → steer 被永久限幅。 */
            double y_from_target = fabs(g.ego_y - target_lane_center);
            if (y_from_target > 4.5 && !g.maneuver_mode) {
                const double near_edge_limit = 0.165;
                if (steer >  near_edge_limit) steer =  near_edge_limit;
                if (steer < -near_edge_limit) steer = -near_edge_limit;
                g.prev_steer = steer;
            }

            /* 超速保护已移除：planning 负责不超速（command_speed ≤ cfg_max_speed），
             * safety_control 层有 TTC 限幅。control 是纯轨迹跟随器，不做速度决策。
             * 原超速限幅用 cfg_cruise_speed 做阈值，但 control 不应有自己的巡航速度。 */

            /* 全域速度死锁恢复 */
            if (g.speed_zero_timer > SPEED_ZERO_RECOVER_S &&
                y_from_target <= ROAD_GUARD_THRESHOLD_M &&
                g.has_planning.load() && g.target_speed > 1.0) {
                throttle = 0.15;
                brake    = 0.0;
                mode     = "SPEED_ZERO_RECOVERY";
                g.speed_zero_timer = 0.0;
                LOG_WARN("control", ">>> SPEED_ZERO RECOVERY: throttle bump at y=%.2f (ego@(%.1f,%.1f)) tgt=%.1f",
                         g.ego_y, g.ego_x, g.ego_y, g.target_speed);
            }

            /* ROAD_GUARD：车辆偏离目标车道中心过远时强制回正。
             * road_c 现在是道路中心 y（不含横向偏移），目标车道中心 = road_c + lane_d。
             * 旧实现检查 |ego_y - road_c|，对 4 车道外车道（y=±5.25）永远触发。
             * 机动期豁免：掉头本来就要横穿整条路，y_from_target 必然 >3m，
             * 不豁免则 ROAD_GUARD 抢走执行权（钳 steer=0.16 + 乱设油门），
             * 掉头永不完成（2026-08-03 demo6 实测车被拽出路面到 y=-11）。 */
            /* 分叉/急弯时目标车道中心会随 route 快速横移（fork 实测 ego 在
             * 支路入口横向落后 3.7m，旧 3.0m 阈值直接 ROAD_GUARD 刹车 →
             * 车停在 gore 上）。转向/分叉窗口放宽到 4.5m（仍在 7m 半幅路面
             * 内），直线仍用 3.0m 安全冗余。 */
            const double guard_threshold =
                (std::fabs(ref_road_heading) > 0.15) ? 4.5
                                                     : ROAD_GUARD_THRESHOLD_M;
            if (y_from_target > guard_threshold && !g.maneuver_mode) {
                double steer_limit = steer_limit_for_speed(fabs(g.current_speed), 2.4);
                /* 用参考系投影误差 lat_err_n：正误差=左打对前进/返程都成立。
                 * 旧实现用世界系 lat_error，假设车头恒朝 +x，掉头返程时打反
                 * → 车持续北漂出路面越漂越远（2026-08-03 demo11：y 23→33）。 */
                steer = (lat_err_n > 0.0) ? steer_limit : -steer_limit;
                if (fabs(g.current_speed) < 2.5) {
                    throttle = 0.18;
                    brake = 0.0;
                    g.speed_zero_timer = 0.0;
                } else {
                    throttle = 0.0;
                    if (brake < 0.65) brake = 0.65;
                }
                g.prev_steer = steer;
                mode = "ROAD_GUARD";
            }

            /* 转向灯 / 双闪指令 */
            uint8_t turn_signal = 0;
            bool    hazard      = false;
            /* 变道打灯：LEFT_CHANGE/RIGHT_CHANGE → 左/右转向灯。
             * （原实现 turn_signal 恒 0，变道不打灯——2026-07-31 用户反馈。
             * 命令取自 planning/behavior 类型化消息的 command enum。）
             * 掉头机动（maneuver_mode）：第一把左转 → 左灯（用户规范
             * "左转向灯+方向盘接近打死第一把，然后倒车调整"），全程保持。 */
            if (g.maneuver_mode) {
                turn_signal = 1;  /* 左灯（掉头） */
            } else if (g.beh_command == BEH_LEFT_CHANGE) {
                turn_signal = 1;  /* 左灯 */
            } else if (g.beh_command == BEH_RIGHT_CHANGE) {
                turn_signal = 2;  /* 右灯 */
            }
            /* 紧急制动时开双闪（ROAD_GUARD / collision recovery） */
            if (strcmp(mode, "ROAD_GUARD") == 0 && brake > 0.6) {
                hazard = true;
            }

            /* ── 发布控制指令 (二进制序列化 ControlRaw) ── */
            /* 出口有限守卫：NaN 毒化锁存（integral/prev_steer 等）时
             * 不把非有限指令发给 safety，收敛为紧急刹并清积分。 */
            if (!isfinite(throttle) || !isfinite(brake) || !isfinite(steer) ||
                !isfinite(g.current_speed) || !isfinite(acc_target)) {
                throttle = 0.0;
                brake = 1.0;
                steer = 0.0;
                g.integral = 0;
                g.prev_steer = 0.0;
                mode = "NONFINITE+SAFE";
            }
            ControlRaw raw;
            memset(&raw, 0, sizeof(raw));
            raw.seq      = g.cycle;
            raw.throttle = (float)throttle;
            raw.brake    = (float)brake;
            raw.steering = (float)steer;
            raw.speed    = (float)g.current_speed;
            raw.target   = (float)acc_target;
            raw.error    = (float)error;
            raw.cte      = (float)lat_error;
            raw.turn_signal = turn_signal;
            raw.hazard   = hazard;
            raw.gear     = g.gear;
            raw.confidence = 1.0f;   /* 规则主干：自评满置信 */
            memset(raw.mode, 0, sizeof(raw.mode));
            /* MANEUVER 标签仅作可观测标记，不再是 safety 豁免授权：
             * 豁免改由 safety 独立订阅 planning 轨迹分类判定，
             * 被审查指令不得自授豁免。 */
            snprintf(raw.mode, sizeof(raw.mode) - 1, "%s%s",
                     mode,
                     (g.maneuver_mode && strcmp(mode, "MANEUVER") != 0) ? "+MANEUVER" : "");

            uint8_t raw_buf[64];
            size_t  raw_len = sizeof(raw_buf);
            ControlRaw_serialize(&raw, raw_buf, &raw_len);
            /* 无条件发布：QoS depth+drop_oldest 兜底，确保最新指令必达。
             * 原反压跳过（topic_is_full 时丢弃本帧）配合 control/raw_cmd 的
             * depth=1 QoS，会在 dispatch 瞬时抖动时持续跳过 → safety 收不到
             * raw_cmd → 1s 超时 L3 → MRM 永久停车（2026-07-31 断流事故）。 */
            transport_publish(transport_, TOPIC_CONTROL_RAW_CMD,
                              raw_buf, (uint32_t)raw_len);

            /* Also publish text format for backward compat (monitor/logging) */
            char cmd_text[256];
            snprintf(cmd_text, sizeof(cmd_text),
                     "throttle=%.2f brake=%.2f steer=%.4f "
                     "speed=%.1f target=%.1f error=%.1f mode=%s "
                     "turn_signal=%d hazard=%d gear=%d",
                     throttle, brake, steer,
                     g.current_speed, acc_target, error, mode,
                     (int)turn_signal, (int)hazard, (int)g.gear);
            transport_publish(transport_, TOPIC_CONTROL_RAW_CMD_TEXT,
                              (const uint8_t*)cmd_text, (uint32_t)strlen(cmd_text) + 1);

            /* 发布 CTE（横向误差）供 LDW/监控/数据记录用 */
            {
                cJSON* cte_root = cJSON_CreateObject();
                cJSON_AddNumberToObject(cte_root, "cte", lat_error);
                cJSON_AddNumberToObject(cte_root, "speed", g.current_speed);
                cJSON_AddNumberToObject(cte_root, "seq", g.cycle);
                char* cte_s = cJSON_PrintUnformatted(cte_root);
                transport_publish(transport_, TOPIC_CONTROL_CTE,
                                  (const uint8_t*)cte_s, (uint32_t)strlen(cte_s) + 1);
                free(cte_s);
                cJSON_Delete(cte_root);
            }

            /* 发布 control/debug（全链路横向调试，每10帧一次≈2Hz） */
            if (g.cycle % 10 == 0) {
                cJSON* dbg = cJSON_CreateObject();
                cJSON_AddNumberToObject(dbg, "seq", g.cycle);
                cJSON_AddNumberToObject(dbg, "ego_x", g.ego_x);
                cJSON_AddNumberToObject(dbg, "ego_y", g.ego_y);
                cJSON_AddNumberToObject(dbg, "ego_heading", g.ego_heading);
                cJSON_AddNumberToObject(dbg, "speed", g.current_speed);
                cJSON_AddNumberToObject(dbg, "target_speed", acc_target);
                cJSON_AddNumberToObject(dbg, "lane_d", g.lane_d);
                cJSON_AddNumberToObject(dbg, "road_center_y", g.road_center_y);
                cJSON_AddNumberToObject(dbg, "road_center_x", g.road_center_x);
                cJSON_AddNumberToObject(dbg, "target_y", effective_target_y);
                cJSON_AddNumberToObject(dbg, "lat_error", lat_error);
                cJSON_AddNumberToObject(dbg, "steer", steer);
                cJSON_AddNumberToObject(dbg, "throttle", throttle);
                cJSON_AddNumberToObject(dbg, "brake", brake);
                cJSON_AddStringToObject(dbg, "mode", mode);
                cJSON_AddBoolToObject(dbg, "hazard", hazard);
                cJSON_AddBoolToObject(dbg, "mpc_used", mpc_used);
                cJSON_AddNumberToObject(dbg, "ref_road_heading", ref_road_heading);
                cJSON_AddNumberToObject(dbg, "y_from_target", y_from_target);
                cJSON_AddNumberToObject(dbg, "has_planning", g.has_planning.load() ? 1.0 : 0.0);
                double lookahead_dist = fmax(5.0, g.current_speed * g.lat_lookahead_gain);
                cJSON_AddNumberToObject(dbg, "lookahead_dist", lookahead_dist);
                char* dbg_s = cJSON_PrintUnformatted(dbg);
                transport_publish(transport_, TOPIC_CONTROL_DEBUG,
                                  (const uint8_t*)dbg_s, (uint32_t)strlen(dbg_s) + 1);
                free(dbg_s);
                cJSON_Delete(dbg);
            }

            /* LDW 车道偏离预警：|cte| 超阈值且速度足够高时告警（带冷却期防刷屏） */
            if (g.current_speed > g.ldw_min_speed && fabs(lat_error) > g.ldw_threshold) {
                double now_s = (double)clock_now_us() * 1e-6;
                if (now_s - g.ldw_last_warn_time > g.ldw_cooldown) {
                    g.ldw_last_warn_time = now_s;
                    const char* side = lat_error > 0 ? "left" : "right";
                    LOG_WARN("control", "LDW: lane departure! cte=%.3fm (threshold=%.3fm) speed=%.1f side=%s",
                             lat_error, g.ldw_threshold, g.current_speed, side);
                    cJSON* ldw_root = cJSON_CreateObject();
                    cJSON_AddNumberToObject(ldw_root, "warn", 1);
                    cJSON_AddNumberToObject(ldw_root, "cte", lat_error);
                    cJSON_AddNumberToObject(ldw_root, "threshold", g.ldw_threshold);
                    cJSON_AddStringToObject(ldw_root, "side", side);
                    char* ldw_s = cJSON_PrintUnformatted(ldw_root);
                    transport_publish(transport_, TOPIC_CONTROL_LDW,
                                      (const uint8_t*)ldw_s, (uint32_t)strlen(ldw_s) + 1);
                    free(ldw_s);
                    cJSON_Delete(ldw_root);
                }
            }

            g.prev_error = error;

            if (g.cycle % 20 == 1) {
                uint64_t _lat_now = clock_now_us();
                const uint64_t _last_plan_us = g.last_planning_us.load();
                const uint64_t _last_fusion_us = g.last_fusion_us.load();
                uint64_t _plan_lat = (_last_plan_us > 0) ? (_lat_now - _last_plan_us) : 0;
                uint64_t _fusion_lat = (_last_fusion_us > 0) ? (_lat_now - _last_fusion_us) : 0;
                LOG_INFO("control", "#%d spd=%.1f→%.1f err=%.1f thr=%.2f brk=%.2f st=%.4f d=%.2f target_y=%.2f %s lat(plan=%lums fusion=%lums)",
                         g.cycle, g.current_speed, g.target_speed,
                         error, throttle, brake, steer, g.lane_d, effective_target_y, mode,
                         (unsigned long)(_plan_lat / 1000), (unsigned long)(_fusion_lat / 1000));
            }
        }

        g.bridge_ok.store(0);  /* R8：run 退出桥即销毁，health 不得残留绿 */
        LOG_INFO("control", "stopped (%u cycles, final speed=%.1f m/s)",
                 g.cycle, g.current_speed);
        statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
        statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
        LOG_INFO("control", "state machine: %s", statem_state_name(&g.sm, g.sm.current));
    }

private:
    Transport* transport_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 control_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(ControlTask, control)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

/* L3-P1：tor_manager 的 MRM 请求（最小风险停车）。active=true → 纵向目标 0。 */
static void on_mrm_request(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* a = cJSON_GetObjectItemCaseSensitive(root, "active");
    cJSON* stop = cJSON_GetObjectItemCaseSensitive(root, "automation_stop");
    cJSON* tk = cJSON_GetObjectItemCaseSensitive(root, "takeover");
    cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
    /* tor 形态门（⑭ R3，R4 收紧，与 safety 同口径）：空 {}/垃圾/类型
     * 错误不是 tor 流量，state/takeover 单独在场也不算，整帧忽略，
     * 不动 mrm_active/锁存。 */
    if (!safety_mrm_message_is_tor_shaped(
            cJSON_IsBool(a), cJSON_IsBool(stop))) {
        cJSON_Delete(root);
        return;
    }
    if (cJSON_IsBool(a)) g.mrm_active.store(cJSON_IsTrue(a) ? 1 : 0);
    /* 与 safety 同口径锁存转移（纯逻辑单源）：空消息/缺字段不得解除
     * 停驶，解除只认 automation_stop=false + state=ACTIVE。control 只
     * 消费"是否停驶"，但状态机必须与 safety 一致，否则两边分叉。 */
    g.automation_stop.store(safety_automation_stop_next(
        g.automation_stop.load(),
        cJSON_IsBool(stop), cJSON_IsBool(stop) && cJSON_IsTrue(stop),
        cJSON_IsBool(tk) && cJSON_IsTrue(tk),
        cJSON_IsString(st) && strcmp(st->valuestring, "OFF") == 0,
        cJSON_IsString(st) && strcmp(st->valuestring, "ACTIVE") == 0,
        cJSON_IsBool(a), g.mrm_active.load() != 0));
    cJSON_Delete(root);
}

static const char* s_inputs[]  = { TOPIC_FUSION_LOCALIZATION, TOPIC_VEHICLE_STATE, TOPIC_PLANNING_TRAJECTORY, TOPIC_PLANNING_BEHAVIOR, TOPIC_SAFETY_MRM, nullptr };
/* control/raw_cmd/text 是 control 独有文本镜像（manual 冲突检测
 * 唯一证据）：R7 前实发未声明，gate 看不见、镜像被改掉 manual
 * 冲突检测静默死亡。声明入册 + gate 单写者（与 safety 的
 * control/cmd/text 同口径）。 */
static const char* s_outputs[] = { TOPIC_CONTROL_RAW_CMD,
                                   TOPIC_CONTROL_RAW_CMD_TEXT, nullptr };

/* 订阅表单源（⑭ R7）：init 顺序订阅、部分失败回滚、cleanup
 * 退订、re-init 退旧订共用同一张表。launcher 对 init 失败节点
 * 随即 dlclose，残留回调指向已卸载 .so 是合并阻断级。 */
static const struct { const char* topic; MessageCallback cb; } kControlSubs[] = {
    { TOPIC_FUSION_LOCALIZATION, on_fusion },
    { TOPIC_VEHICLE_STATE,       on_vehicle_state },
    { TOPIC_PLANNING_TRAJECTORY, on_trajectory },
    { TOPIC_PLANNING_BEHAVIOR,   on_planning_behavior },
    { TOPIC_SAFETY_MRM,          on_mrm_request },
};
static constexpr int kControlSubCount =
    (int)(sizeof(kControlSubs) / sizeof(kControlSubs[0]));

static void control_unsubscribe_all() {
    while (g.subscribed_count > 0) {
        g.subscribed_count--;
        if (g.transport)
            transport_unsubscribe_ex(g.transport,
                                     kControlSubs[g.subscribed_count].topic,
                                     kControlSubs[g.subscribed_count].cb,
                                     nullptr);
    }
}

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾 */

static int control_init(MessageBus* bus, Transport* transport,
                        DiscoveryManager* discovery, Scheduler* scheduler,
                        const char* params_json) {
    /* re-init：先退旧订（用旧 transport），不得双份订阅叠加。 */
    if (g.subscribed_count > 0) control_unsubscribe_all();
    /* 清零并重新初始化 */
    g.transport    = transport;
    g.discovery    = discovery;
    g.scheduler    = scheduler;

    g.kp = g.ki = g.kd = 0.0;
    g.integral = 0.0;
    g.prev_error = 0.0;
    g.lat_kp = 0.0;
    g.lat_kd_heading = 0.0;
    g.ego_heading = 0.0;
    g.prev_steer = 0.0;

    g.current_speed = 0.0;
    g.target_speed = 0.0;
    g.ego_x = g.ego_y = 0.0;
    g.lane_d = 0.0;
    g.target_path_y = 0.0;
    g.target_path_heading = 0.0;
    g.target_path_kappa = 0.0;
    g.target_road_center_y = 0.0;
    g.target_road_center_x = 0.0;
    g.road_center_x = 0.0;
    g.road_center_y = 0.0;
    g.driving_mode[0] = '\0';

    g.has_fusion.store(0);
    g.has_planning.store(0);
    g.last_fusion_us.store(0);
    g.last_pose_us.store(0);
    g.last_speed_us.store(0);
    g.last_grade_us.store(0);
    g.last_yaw_rate_us.store(0);
    g.last_vstate_us.store(0);
    g.last_planning_us.store(0);
    /* R7 补齐重置清单：ref_path 戳 / MRM 锁存 / bridge 状态
     * re-init 不得残留上一世的值。 */
    g.last_ref_path_us.store(0);
    g.mrm_active.store(0);
    g.automation_stop.store(0);
    g.bridge_ok.store(0);  /* R8：桥在 run() 构造，init 不得预置绿 */
    g.last_ctrl_us = 0;

    g.stuck_timer = 0.0;
    g.speed_zero_timer = 0.0;

    g.cycle = 0;

    /* NOA Phase 3.4: 弯道前馈权重提升默认参数 */
    g.curve_ff_boost_radius_m = 60.0;
    g.curve_ff_boost_factor   = 1.5;

    /* 默认 PID 参数 */
    g.cfg_kp = 800.0; g.cfg_ki = 50.0; g.cfg_kd = 100.0;
    g.cfg_cruise_speed = 12.0;
    g.wheelbase = CONTROL_WHEELBASE_DEFAULT_M;
    g.kp = g.cfg_kp; g.ki = g.cfg_ki; g.kd = g.cfg_kd;
    g.lat_kp          = 0.5;   /* lateral error → desired heading (rad/m), 与 sim 内置一致 */
    g.lat_kd_heading  = 2.0;   /* heading error → steer, 阻尼增益 */
    g.yaw_damping     = 0.28;  /* yaw_rate → steer 阻尼（自标定最优值）*/
    g.lat_lookahead_gain = 0.8;  /* 前视距离 = max(5m, speed*0.8s)，Apollo 标准 */
    g.k_v_lat          = 0.22;   /* 横向速度阻尼增益（自标定最优值）*/
    g.k_vy             = 0.35;   /* v_y_des 位置增益（止血保守值，原 0.7） */
    g.k_vy_damp        = 0.6;    /* v_y_des 速度阻尼增益 */
    /* A-2 修复：先解析 JSON 配置（pipeline_car.json 等通过 params_json 传入），
     * 把 JSON 中的值刷入 g.* 字段；随后 param_register_* 用这些（可能被 JSON
     * 覆盖过的）值作为代码默认值注册。若 bootstrap 已把同名参数预加载进
     * registry，param_register 不会覆盖其 current_value（见 param_registry.c A-1）。
     * 不使用 param_set_float 回写 JSON 值——那会在参数尚未注册（无 min/max 元信息）
     * 时引入脆弱的范围校验失败。 */
    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (p) {
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(p, "pid_kp");
            if (cJSON_IsNumber(j)) g.cfg_kp = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "pid_ki");
            if (cJSON_IsNumber(j)) g.cfg_ki = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "pid_kd");
            if (cJSON_IsNumber(j)) g.cfg_kd = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "target_speed");
            if (cJSON_IsNumber(j)) g.cfg_cruise_speed = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "lat_kp");
            if (cJSON_IsNumber(j)) g.lat_kp = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "lat_kd_heading");
            if (cJSON_IsNumber(j)) g.lat_kd_heading = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "yaw_damping");
            if (cJSON_IsNumber(j)) g.yaw_damping = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "lat_lookahead_gain");
            if (cJSON_IsNumber(j)) g.lat_lookahead_gain = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "k_v_lat");
            if (cJSON_IsNumber(j)) g.k_v_lat = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "k_vy");
            if (cJSON_IsNumber(j)) g.k_vy = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "k_vy_damp");
            if (cJSON_IsNumber(j)) g.k_vy_damp = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "wheelbase");
            if (cJSON_IsNumber(j)) g.wheelbase = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ldw_threshold");
            if (cJSON_IsNumber(j)) g.ldw_threshold = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ldw_min_speed");
            if (cJSON_IsNumber(j)) g.ldw_min_speed = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ldw_cooldown");
            if (cJSON_IsNumber(j)) g.ldw_cooldown = j->valuedouble;
            /* NOA Phase 3.4: 弯道前馈权重提升参数 */
            j = cJSON_GetObjectItemCaseSensitive(p, "curve_ff_boost_radius_m");
            if (cJSON_IsNumber(j)) g.curve_ff_boost_radius_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "curve_ff_boost_factor");
            if (cJSON_IsNumber(j)) g.curve_ff_boost_factor = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ltv_mpc_enable");
            if (cJSON_IsNumber(j)) g.use_ltv_mpc = (j->valuedouble > 0.5) ? 1 : 0;
            j = cJSON_GetObjectItemCaseSensitive(p, "ltv_q_y");
            if (cJSON_IsNumber(j)) g.ltv_mpc_cfg.q_y = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ltv_q_psi");
            if (cJSON_IsNumber(j)) g.ltv_mpc_cfg.q_psi = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ltv_r_ddelta");
            if (cJSON_IsNumber(j)) g.ltv_mpc_cfg.r_ddelta = j->valuedouble;
            
            cJSON_Delete(p);
            g.kp = g.cfg_kp; g.ki = g.cfg_ki; g.kd = g.cfg_kd;
        }
    }

    /* 注册参数到 param_registry (类型安全，可运行时热重载)。
     * 注意：此时 g.* 已被 JSON 覆盖（若 JSON 提供了对应字段），故注册的代码默认值
     * 就是 JSON 值；若 registry 中已存在同名参数（bootstrap 预加载），register
     * 不会覆盖其 current_value，仅刷新 min/max/desc。 */
    param_register_float("control.pid_kp", g.cfg_kp, 0.0, 5000.0, "PID proportional gain");
    param_register_float("control.pid_ki", g.cfg_ki, 0.0, 1000.0, "PID integral gain");
    param_register_float("control.pid_kd", g.cfg_kd, 0.0, 2000.0, "PID derivative gain");
    param_register_float("control.cruise_speed", g.cfg_cruise_speed, 1.0, 50.0, "Target cruise speed m/s");
    param_register_float("control.lat_kp", g.lat_kp, 0.0, 2.0, "Lateral P gain");
    param_register_float("control.lat_kd_heading", g.lat_kd_heading, 0.0, 5.0, "Heading damping gain");
    param_register_float("control.yaw_damping", g.yaw_damping, 0.0, 2.0, "Yaw rate damping gain (suppress limit-cycle oscillation)");
    param_register_float("control.lat_lookahead_gain", g.lat_lookahead_gain, 0.1, 3.0, "Lookahead time gain (s): lookahead=max(5m, speed*gain), Apollo-style target trajectory");
    param_register_float("control.k_v_lat", g.k_v_lat, 0.0, 2.0, "LQR-style lateral velocity damping gain (anti-overshoot, replaces yaw_damping patch)");
    param_register_float("control.k_vy", g.k_vy, 0.0, 2.0, "v_y_des position gain: v_y_des = k_vy*lat_error - k_vy_damp*v_lat");
    param_register_float("control.k_vy_damp", g.k_vy_damp, 0.0, 2.0, "v_y_des velocity damping gain (D term of lateral PD)");
    /* ManeuverTracker 通用机动跟随器调参（默认值 = Python 原型字面量） */
    param_register_float("control.mv_heading_gate_rad",  g.mv_params.heading_gate_rad,  0.0, 3.14, "Maneuver D/R boundary heading gate (rad)");
    param_register_float("control.mv_diverge_guard_rad", g.mv_params.diverge_guard_rad, 0.0, 3.14, "Maneuver exec/car heading diverge guard (rad)");
    param_register_float("control.mv_lookahead_m",       g.mv_params.lookahead_m,        0.5, 8.0,  "Maneuver lateral lookahead arc (m)");
    param_register_float("control.mv_speed_scan_m",      g.mv_params.speed_scan_m,       1.0, 20.0, "Maneuver target-speed min|v| scan window (m)");
    param_register_float("control.mv_speed_floor_mps",   g.mv_params.speed_floor_mps,    0.5, 5.0,  "Maneuver target-speed floor (m/s)");
    param_register_float("control.mv_gear_v_threshold",  g.mv_params.gear_v_threshold,   0.1, 1.0,  "Maneuver gear-intent |v| threshold");
    param_register_float("control.mv_gear_pending_speed",g.mv_params.gear_pending_speed, 0.1, 3.0,  "Maneuver gear-change brake speed threshold");
    param_register_float("control.mv_lat_gain_dh",       g.mv_params.lat_gain_dh,        0.0, 3.0,  "Maneuver heading-error feedback gain");
    param_register_float("control.mv_lat_gain_elat",     g.mv_params.lat_gain_elat,      0.0, 2.0,  "Maneuver body-frame lateral-error gain");
    param_register_float("control.mv_max_steer",         g.mv_params.max_steer,          0.1, 0.8,  "Maneuver max steer (rad)");

    /* LTV MPC 横向控制器调参（默认启用；全部支持 flowctl param set 热重载）。
     * 用字面默认值注册（不用 g.ltv_mpc_cfg.*）：registry 在此刻 g.ltv_mpc_cfg
     * 仍为 0 初始化（init 的 default_config 在更后面才调用），若用 g.* 会注册
     * 成 0 导致默认失效。run() 每帧按 registry 值重新装配 MPC 配置。 */
    param_register_float("control.mpc_dt",          0.025,  0.005, 0.1,   "LTV MPC 离散步长 (s)，应≈控制周期 40Hz=0.025");
    param_register_float("control.mpc_horizon",     60.0,   5.0,   (double)LTV_MPC_MAX_HORIZON, "LTV MPC 预测步数");
    param_register_float("control.mpc_max_dsteer",  0.5,    0.05,  3.0,   "LTV MPC 最大转向速率 (rad/s)");
    param_register_float("control.mpc_q_delta",     1.0,    0.0,   20.0,  "LTV MPC 转角状态权重 (抑制大转角)");
    param_register_float("control.mpc_qf_y",        20.0,   0.0,   100.0, "LTV MPC 终端横向误差权重");
    param_register_float("control.mpc_qf_psi",      160.0,  0.0,   400.0, "LTV MPC 终端航向误差权重");
    param_register_float("control.ltv_q_y",         10.0,   0.0,   100.0, "LTV MPC 横向误差权重");
    param_register_float("control.ltv_q_psi",       80.0,   0.0,   400.0, "LTV MPC 航向误差权重");
    param_register_float("control.ltv_r_ddelta",    1.0,    0.0,   20.0,  "LTV MPC 转向速率权重 (平顺性)");

    /* 运行时从 param_registry 读取 (支持 flowctl param set 热重载)。
     * 全新初始化时此值等于上方注册的默认值（即 JSON 值或代码默认值）；
     * 若 registry 已被 bootstrap 预加载，此处取到的是预加载值。 */
    g.kp = param_get_float("control.pid_kp");
    g.ki = param_get_float("control.pid_ki");
    g.kd = param_get_float("control.pid_kd");
    g.cfg_cruise_speed = param_get_float("control.cruise_speed");
    g.lat_kp           = param_get_float("control.lat_kp");
    g.lat_kd_heading   = param_get_float("control.lat_kd_heading");
    g.yaw_damping      = param_get_float("control.yaw_damping");
    g.lat_lookahead_gain = param_get_float("control.lat_lookahead_gain");
    g.k_v_lat          = param_get_float("control.k_v_lat");
    g.k_vy             = param_get_float("control.k_vy");
    g.k_vy_damp        = param_get_float("control.k_vy_damp");

    /* 初始化反射式状态机 */
    statem_init(&g.sm, g_ctl_transitions, SM_STATE_INITIALIZED, "control");
    statem_send_event(&g.sm, SM_EVENT_START, nullptr);  /* INITIALIZED → RUNNING */

    /* 订阅：只订阅 fusion/localization 和 planning/trajectory。
     * road/geometry 和 road/ref_path 不再独立于 planning 订阅。 */

    /* 订阅/广播 rc 全查（⑭ R6）：任一关键订阅失败 = 输入面残缺，
     * init 直接失败，不得带病启动后靠 DATA_TIMEOUT 假装在控制。 */
    for (int i = 0; i < kControlSubCount; i++) {
        if (transport_subscribe(transport, kControlSubs[i].topic,
                                kControlSubs[i].cb, nullptr) != 0) {
            LOG_ERROR("control", "subscribe %s failed; refusing to start",
                      kControlSubs[i].topic);
            control_unsubscribe_all();  /* 回滚已成功的前序订阅 */
            return -1;
        }
        g.subscribed_count++;
    }
    {
        const struct { const char* topic; uint32_t type_id; } kAdv[] = {
            { TOPIC_CONTROL_RAW_CMD,      CONTROLRAW_TYPE_ID },
            { TOPIC_CONTROL_RAW_CMD_TEXT, 0u },
            { TOPIC_CONTROL_DEBUG,        0u },
            { TOPIC_CONTROL_CTE,          0u },
            { TOPIC_CONTROL_LDW,          0u },
        };
        for (const auto& a : kAdv) {
            if (transport_advertise(transport, a.topic, a.type_id) != 0) {
                LOG_ERROR("control", "advertise %s failed; refusing to start",
                          a.topic);
                control_unsubscribe_all();
                return -1;
            }
        }
    }
    /* discovery 拓扑声明 best-effort（dlopen 单进程共享容量 32，
     * 后启动节点可能已满）：失败 WARN 显形，不作致命门。 */
    if (discovery_advertise(discovery, TOPIC_FUSION_LOCALIZATION, 0xF0ED10C0u,
                            CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, TOPIC_PLANNING_TRAJECTORY, 0x3A7B1C2Du,
                            CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, TOPIC_PLANNING_BEHAVIOR, 0u,
                            CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, TOPIC_CONTROL_RAW_CMD, CONTROLRAW_TYPE_ID,
                            CAP_PUBLISHER, 100.0) != 0 ||
        discovery_advertise(discovery, TOPIC_CONTROL_DEBUG, 0u,
                            CAP_PUBLISHER, 2.0) != 0)
        LOG_WARN("control", "discovery advertise failed (topology declaration only)");

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "control");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = control_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("control", "control_create failed");
        control_unsubscribe_all();
        return -1;
    }
    g.task_wrapper->impl->set_params(transport);
    clock_lockstep_init(&g_lockstep);
    s_plugin.taskbase = control_get_base(g.task_wrapper);

    /* LTV MPC 初始化
     * 注意：此处只设初值。run() 每帧会按 param_registry 重新装配配置
     * （dt/horizon/max_steer/权重），故不要在此硬编码会覆盖 JSON 的开关——
     * use_ltv_mpc 默认 0（Stanley，用户 2026-08-15 裁决），JSON
     * ltv_mpc_enable=1 在 set_params 阶段显式启用；这里绝不能再清零
     * （旧代码 g.use_ltv_mpc=0 会静默吞掉 JSON 启用意图）。 */
    g.ltv_mpc_cfg = ltv_mpc_default_config();
    g.ltv_mpc_cfg.wheelbase = g.wheelbase;
    g.ltv_mpc_cfg.horizon = 60;   /* 运行时节由 control.mpc_horizon 覆盖 */
    g.ltv_mpc_cfg.dt = 0.025;     /* 运行时节由 control.mpc_dt 覆盖（40Hz） */

    LOG_INFO("control", "initialized (FlowCoro, PID: kp=%.0f ki=%.0f kd=%.0f)",
             g.kp, g.ki, g.kd);
    return 0;
}

static int control_start(void) {
    if (!g.task_wrapper) return -1;
    /* 托管模式：注册到调度器 + 派生工作线程 + 设置 choreo trigger */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("control", "node_start_managed failed: %d", rc);
    }
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("control", "started (managed mode)");
    return 0;
}

static void control_stop(void) {
    if (g.task_wrapper) {
        control_stop(&g.task_wrapper->base);
    }
}

static void control_cleanup(void) {
    if (g.task_wrapper) {
        control_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    /* 退订并等待在途回调完成（⑭ R7）：cleanup 后 dlclose 安全。 */
    control_unsubscribe_all();
    g.bridge_ok.store(0);
    s_plugin.taskbase = nullptr;
    statem_cleanup(&g.sm);
    LOG_INFO("control", "cleanup done");
}

static int control_health(void) {
    return safety_bridge_health_ok(g.task_wrapper != nullptr,
                                   g.bridge_ok.load()) ? 0 : -1;
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "control",
    "1.0.0",
    "PID longitudinal controller + ACC [FlowCoro]",
    s_inputs,
    s_outputs,
    control_init,
    control_start,
    control_stop,
    control_cleanup,
    control_health,
    nullptr,  /* taskbase: 在 init() 中通过 control_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }