/**
 * behavior_planner_node.cpp — 行为规划节点 (FlowCoro 协程版)
 *
 * 从 planning_node 中拆出独立的行为决策层。职责：
 *   - 消费感知语义输出（perception/obstacles, perception/lanes）
 *   - 运行行为状态机（巡航/跟车/变道/停车/让行）
 *   - 发布 planning/behavior 指令，下游 planning_node 据此生成轨迹
 *
 * 架构意义：行为规划与轨迹规划解耦。行为规划看的是"前方 3s 的语义场景"，
 * 轨迹规划看的是"接下来 2s 的路径形状"。两者频率可以不同，也可以独立
 * 做降级（行为规划退化→保持当前车道巡航，轨迹规划退化→直道恒速）。
 *
 * 输入: perception/obstacles, fusion/localization, road/geometry
 * 输出: planning/behavior
 *
 * NodePlugin 接口，编译为 libbehavior_planner_node.so。
 */
#include "node_plugin.h"
#include "topic_registry.h"
#include "coroutine_task.h"
#include "adas_msgs_gen.h"
#include "road_geometry.h"
#include "traffic_light.h"
#include "state_machine.h"
#include "param_registry.h"
#include "behavior_gap_eval.h"
#include "behavior_uturn_approach.h"
#include "behavior_route_goal.h"
#include "perception_fusion_core.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "clock_service.h"
#include "degrade_ladder.h"   /* L3-P2 看门狗 */
#include "planning_coordinates.h"
#include "route_join_policy.h"
#include "construction_zones.h"
#include "road_speed_policy.h"
#include "accel_lane_policy.h"
#include "merge_back_policy.h"
#include "json_int_policy.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <cstdlib>
#include <unistd.h>

namespace {

/* ── 行为状态机状态/事件 ID ───────────────────────────── */
/* 使用 SM_EVENT_USER_BASE+ 区域，避免与内置事件冲突 */

enum BehState {
    BEH_ST_CRUISE       = 200,
    BEH_ST_FOLLOW       = 201,
    BEH_ST_LEFT_CHANGE  = 202,
    BEH_ST_RIGHT_CHANGE = 203,
    BEH_ST_STOP         = 204,
    BEH_ST_YIELD        = 205,
    BEH_ST_EMERGENCY    = 206,
    BEH_ST_U_TURN       = 207,
};

enum BehEvent {
    BEH_EV_BLOCKED        = 200,  /* 本车道有前车且暂无变道条件 */
    BEH_EV_LOST_LEAD      = 201,  /* 前车消失或间距充足 */
    BEH_EV_OVERTAKE_LEFT  = 202,  /* 条件满足→向左变道 */
    BEH_EV_OVERTAKE_RIGHT = 203,  /* 条件满足→向右变道 */
    BEH_EV_COMPLETED      = 204,  /* 变道完成 */
    BEH_EV_TIMEOUT        = 205,  /* 变道超时回退 */
    BEH_EV_UTURN_TRIGGER  = 206,  /* 到达路端 → 开始掉头 */
    BEH_EV_STOP_LINE      = 207,  /* 前方停止线 → 停车让行 */
    BEH_EV_STOP_DONE      = 208,  /* 停稳并保持后放行 */
};

/* ── 行为状态机转移表 ───────────────────────────────── */
static const TransitionRule BEH_TRANSITIONS[] = {
    /* 巡航 → 跟车 */
    { BEH_ST_CRUISE, BEH_EV_BLOCKED,        BEH_ST_FOLLOW,       "CRUISE + BLOCKED -> FOLLOW",       false },
    /* 巡航 → 变道（有变道条件时直接跳巡航→变道） */
    { BEH_ST_CRUISE, BEH_EV_OVERTAKE_LEFT,  BEH_ST_LEFT_CHANGE,  "CRUISE + OVERTAKE_LEFT -> LEFT",   false },
    { BEH_ST_CRUISE, BEH_EV_OVERTAKE_RIGHT, BEH_ST_RIGHT_CHANGE, "CRUISE + OVERTAKE_RIGHT -> RIGHT", false },
    /* 停止线（stop sign / 让行线）：优先于变道，停稳保持后放行 */
    { BEH_ST_CRUISE, BEH_EV_STOP_LINE,      BEH_ST_STOP,         "CRUISE + STOP_LINE -> STOP",       false },
    /* 跟车 → 巡航（前车消失） */
    { BEH_ST_FOLLOW, BEH_EV_LOST_LEAD,      BEH_ST_CRUISE,       "FOLLOW + LOST_LEAD -> CRUISE",     false },
    /* 跟车 → 变道 */
    { BEH_ST_FOLLOW, BEH_EV_OVERTAKE_LEFT,  BEH_ST_LEFT_CHANGE,  "FOLLOW + OVERTAKE_LEFT -> LEFT",   false },
    { BEH_ST_FOLLOW, BEH_EV_OVERTAKE_RIGHT, BEH_ST_RIGHT_CHANGE, "FOLLOW + OVERTAKE_RIGHT -> RIGHT", false },
    { BEH_ST_FOLLOW, BEH_EV_STOP_LINE,      BEH_ST_STOP,         "FOLLOW + STOP_LINE -> STOP",       false },
    /* 变道 → 巡航（完成或超时回退） */
    { BEH_ST_LEFT_CHANGE,  BEH_EV_COMPLETED, BEH_ST_CRUISE,      "LEFT + COMPLETED -> CRUISE",       false },
    { BEH_ST_LEFT_CHANGE,  BEH_EV_TIMEOUT,   BEH_ST_CRUISE,      "LEFT + TIMEOUT -> CRUISE",         false },
    { BEH_ST_RIGHT_CHANGE, BEH_EV_COMPLETED, BEH_ST_CRUISE,      "RIGHT + COMPLETED -> CRUISE",      false },
    { BEH_ST_RIGHT_CHANGE, BEH_EV_TIMEOUT,   BEH_ST_CRUISE,      "RIGHT + TIMEOUT -> CRUISE",        false },
    /* 巡航 → 掉头（到达路端） */
    { BEH_ST_CRUISE, BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "CRUISE + UTURN_TRIGGER -> U_TURN", false },
    /* 跟停/停车/让行 → 掉头：路端是硬约束。旧实现只有 CRUISE 能触发掉头，
     * 前车堵在路端 → FOLLOW blocked 卡死 → 永不掉头 → 撞"墙"（2026-08-03
     * 实测：best_gap=2.9 lead=0 FOLLOW v=0 卡死在路端）。 */
    { BEH_ST_FOLLOW, BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "FOLLOW + UTURN_TRIGGER -> U_TURN", false },
    { BEH_ST_STOP,   BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "STOP + UTURN_TRIGGER -> U_TURN",   false },
    { BEH_ST_STOP,   BEH_EV_STOP_DONE,     BEH_ST_CRUISE, "STOP + STOP_DONE -> CRUISE",       false },
    { BEH_ST_YIELD,  BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "YIELD + UTURN_TRIGGER -> U_TURN",  false },
    /* 变道中 → 掉头：掉头触发计算对"任何状态生效"且优先级最高（抢占 ev），
     * 但旧表缺这两行 → 路端触发区内一旦在变道（如朝施工区变道超车），
     * UTURN_TRIGGER 每帧发出、每帧被拒，TIMEOUT 分支被抢占永不可达 →
     * RIGHT_CHANGE 卡死 59s+ 直到撞墙（2026-08-03 实测）。 */
    { BEH_ST_LEFT_CHANGE,  BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "LEFT + UTURN_TRIGGER -> U_TURN",  false },
    { BEH_ST_RIGHT_CHANGE, BEH_EV_UTURN_TRIGGER, BEH_ST_U_TURN, "RIGHT + UTURN_TRIGGER -> U_TURN", false },
    /* 掉头 → 巡航（完成或超时） */
    { BEH_ST_U_TURN, BEH_EV_COMPLETED, BEH_ST_CRUISE, "U_TURN + COMPLETED -> CRUISE", false },
    { BEH_ST_U_TURN, BEH_EV_TIMEOUT,   BEH_ST_CRUISE, "U_TURN + TIMEOUT -> CRUISE",   false },
    TRANSITION_TABLE_END,
};

/* ── 节点本地状态 ───────────────────────────────────────────── */

#define BEH_MAX_OBS 128
/* TL_CACHE_MAX 来自 traffic_light.h（共享红绿灯解析），不在此重复定义 */

struct BehaviorContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* 发布帧计数 */
    uint32_t seq{0};

    /* ego 状态（从 fusion/localization 或 vehicle/state JSON 解析）。
     * vehicle/state 是 flowsim 真值，优先级高于 fusion/localization（EKF 估计）。
     * 当 vehicle/state 近期到达（<200ms）时，on_fusion 不覆盖 ego 状态，
     * 避免 EKF 发散时用错误值覆盖真值。 */
    double ego_x{0}, ego_y{0}, ego_z{0}, ego_v{0}, ego_heading{0};
    double prev_ego_lane_d{0.0};  /* 上一 tick 横向坐标（变道完成横向速度门） */
    double ego_lat_vel{0.0};      /* 滤波横向速度 m/s（d 坐标系） */
    bool   has_prev_ego_lane_d{false};
    volatile int has_fusion{0};
    uint64_t last_fusion_us{0};
    uint64_t last_vstate_us{0};

    /* 障碍物缓存（从 perception/obstacles 反序列化，世界坐标） */
    double obs_x[BEH_MAX_OBS]{}, obs_y[BEH_MAX_OBS]{}, obs_z[BEH_MAX_OBS]{};
    double obs_vx[BEH_MAX_OBS]{}, obs_vy[BEH_MAX_OBS]{};
    double obs_height[BEH_MAX_OBS]{}, obs_heading[BEH_MAX_OBS]{};
    int8_t obs_lane_id[BEH_MAX_OBS]{};
    uint8_t obs_type[BEH_MAX_OBS]{};
    uint32_t obs_id[BEH_MAX_OBS]{};
    int obs_count{0};
    volatile int has_obs{0};
    uint64_t last_tracked_obs_us{0};

    /* raw 障碍缓存（on_raw_obstacles 每帧填充，世界坐标）。
     * 用途：掉头触发点缩短时合并 raw+tracked。on_tracked_objects 会整体覆盖
     * obs_*，一旦 tracker 把静止施工区丢掉（轨迹容量 KTRACKER_MAX_TRACKS=32、
     * 覆盖丢失），施工区就从 obs_* 消失 → uturn_ref_x 不再缩短 → 撞施工。
     * raw 是 perception/obstacles 直连、每帧无条件刷新，施工区恒在，故缩短点
     * 必须把 raw 静止障碍也纳入。 */
    double raw_obs_x[BEH_MAX_OBS]{}, raw_obs_y[BEH_MAX_OBS]{}, raw_obs_z[BEH_MAX_OBS]{};
    double raw_obs_vx[BEH_MAX_OBS]{}, raw_obs_vy[BEH_MAX_OBS]{};
    int raw_obs_count{0};

    /* P1: perception/traversability 连续可通行走廊摘要 */
    bool trav_valid{false};
    bool trav_blocked{false};
    double trav_corridor_left_y{0.0};
    double trav_corridor_right_y{0.0};
    double trav_corridor_width_m{0.0};
    double trav_nearest_obs_x{-1.0};
    uint64_t trav_last_us{0};
    TrafficLightCache tl_cache{};
    ClockLockstepSlot lockstep{-1, 0};

    /* 施工区权威几何（scene/frame）：掉头触发点缩短的第三路事实源。
     * 感知/ tracker 都丢墙时，仍能按施工前缘提前触发，避免开进施工区再掉头。 */
    static constexpr int kMaxCz = 8;
    double cz_x[kMaxCz]{}, cz_y[kMaxCz]{}, cz_len[kMaxCz]{}, cz_wid[kMaxCz]{};
    int cz_count{0};
    volatile int has_parking_destination{0}; /* scene/frame 含启用态 parking_goal 或非空 parking_slots 时置 1，抑制路端掉头 */

    /* 道路几何（从 road/geometry JSON 解析） */
    int    lane_count{2};
    double lane_width{3.5};
    int    road_oneway{0};  /* 1=单向（全部车道同向），0=双向（跨中心线=对向） */
    int    road_id{-1};     /* flowsim 当前 road_id；route 目标只在本路段生效 */
    int    enable_uturn{1}; /* 0=关闭路端自动掉头（路口/环岛/泊车） */
    /* 停止线（road/geometry.stop_lines）：场景显式声明时在停止线前停车。
     * 1 车道单向路也支持；横向匹配用 lane_width 半宽 + 1m 容差。 */
    static constexpr int BEH_MAX_STOP_LINES = 8;
    int    stop_line_count{0};
    double stop_x[BEH_MAX_STOP_LINES]{};
    double stop_y[BEH_MAX_STOP_LINES]{};
    double stop_heading[BEH_MAX_STOP_LINES]{};
    double stop_hold_s{0};  /* 停稳保持计时（STOP 状态内累计） */
    double stop_line_hold_x{0}, stop_line_hold_y{0}; /* 已触发停止线的锁存坐标 */
    double stop_line_done_x{1e9}, stop_line_done_y{1e9}; /* 已完成保持的线，避免再触发 */
    int    stop_line_active{0};
    int    prev_lane_count{0};
    int    prev_road_oneway{0};
    int    lane_model_road_id{-1};     /* 车道索引锁存对应的 road_id / 车道数：
                                        * 换路段/换车道模型才允许索引重基线，
                                        * 同路段内绝不因参考线投影跳变而跨多道 */
    int    lane_model_lane_count{-1};
    int    upcoming_own_lanes{-1};      /* 前方缩减后的本向车道数（-1=前视窗内确认无缩减，
                                         * 0=缩减后无幸存车道；仅 topology 已知时可信） */
    double dist_to_lane_drop_m{-1.0};   /* 距前方车道缩减起点的距离 (m) */
    volatile int has_road_geometry{0};
    /* 门输入新鲜度（monotonic 墙钟到达戳，不用 sim 时钟：flowsim
     * 停发时 sim 时钟冻结，age 永不增长，判死失效——与 ⑪ 感知
     * 心跳同一口径）。geometry 由 flowsim 每 30 cycle（0.5s 名义）
     * 重发，ref_path 每 cycle 发；超龄后启发式外移/归位
     * fail-closed，显式变道（route/转弯/lane_drop 并线）不受影响。 */
    uint64_t geometry_last_wall_us{0};
    bool geometry_has_topology{false};  /* 最近 geometry 帧 upcoming/dist 字段齐全 */
    uint64_t ref_last_wall_us{0};

    /* 导航路线目标车道（navigation/path route_step lane_change）。
     * 由 behavior 拥有变道意图，planning 只跟随 Behavior 指令。 */
    int    route_lane_goal{-1};
    int    route_lane_goal_road{-1};

    /* 红绿灯缓存（road/traffic_lights 解析走 traffic_light.h 的共享
     * traffic_lights_parse()，此处只存消费视图，TL_CACHE_MAX 即该头
     * 定义的 16）。归位（超车后切回内侧道）前要确认目标车道前方没有
     * 红灯，否则切回去立刻停在灯前——2026-07-31 实跑：RIGHT 超车后
     * CRUISE 归位回 lane2，距 x=350 红灯仅 ~15m，当场刹停。 */
    double tl_x[TL_CACHE_MAX]{}, tl_y[TL_CACHE_MAX]{};
    double tl_lane_offset[TL_CACHE_MAX]{};
    int    tl_state[TL_CACHE_MAX]{};  /* 0=green 1=flashing 2=yellow 3=red */
    int    tl_has_left_arrow[TL_CACHE_MAX]{};
    int    tl_left_state[TL_CACHE_MAX]{};
    double tl_approach_heading[TL_CACHE_MAX]{};
    int    tl_has_approach_heading[TL_CACHE_MAX]{};
    int    tl_count{0};
    volatile int has_traffic_lights{0};

    /* 行进方向：flowsim road/ref_path.reverse（掉头返程=1）。ref_path 会按
     * 行进方向反序，因此纵向前后使用 heading 投影，横向 Frenet d/车道索引
     * 则天然保持“右侧半幅”为后半区，禁止再按 on_return 二次翻转。 */
    volatile int on_return{0};
    static constexpr int kMaxRefPoints = 128;
    double ref_x[kMaxRefPoints]{};
    double ref_y[kMaxRefPoints]{};
    double ref_s[kMaxRefPoints]{};
    int ref_road_id[kMaxRefPoints]{};
    int ref_lane_count[kMaxRefPoints]{};
    int ref_oneway[kMaxRefPoints]{};
    double ref_lane_width[kMaxRefPoints]{};
    double ref_shift_d[kMaxRefPoints]{}; /* 参考线平移在该点左法向上的分量（同 planning） */
    int ref_count{0};
    int tick_road_id{-1};   /* 当前 tick 生效的 road_id（来自 ref_path 逐点拓扑，
                             * 无拓扑时回退 road/geometry）；route 目标绑定它 */

    /* 进入 U_TURN 时的行进方向（on_return 快照）：掉头完成判定按进入方向
     * 对齐目标 heading —— 去程掉头（进入时朝 +x）目标 |h|≈π，返程掉头
     * （进入时朝 -x）目标 |h|≈0。旧实现恒用「当前 on_return && |h|≈π」，
     * 二次掉头触发瞬间 h≈π、on_return=1 → 掉头还没执行就假 COMPLETED →
     * ego 继续朝 -x 冲出道路（2026-08-04 实测 y=22.4 路外）。 */
    volatile int uturn_entry_on_return{0};

    /* ── 行为状态机状态 ── */
    int    state{0};        /* BehaviorCommand enum (镜像 sm.current) */
    double state_timer{0};  /* 当前状态持续秒数 */
    double cooldown{0};     /* 变道冷却秒数 */
    double uturn_cooldown{0}; /* 掉头重触发冷却，不得阻塞正常变道 */

    /* 框架反射式状态机 */
    ReflectiveStateMachine sm{};

    /* 当前所在车道（由 committed_lane_idx 跟踪） */
    int committed_lane_idx{0};

    /* 变道目标 */
    int    target_lane_idx{-1};
    double target_speed{10.0};      /* 当前目标速度（FOLLOW会降低，CRUISE应恢复） */
    double cfg_cruise_speed{15.0};  /* 巡航速度基准（无道路限速时的回退；有限速时被该路限速盖过） */
    double posted_speed_mps{0.0};   /* flowsim 当前道路限速，0 = 还没收到 */
    int    speed_camera{0};         /* 当前道路有测速摄像头 */
    double ahead_kappa{0.0};        /* 前方约 40m 最大曲率（宽容口径，速度帽用） */
    double curve_speed_cap{36.0};   /* 距离感知曲率帽（刹车剖面，80m horizon） */
    double ahead_kappa_strict{0.0}; /* 同上严格口径（归位门用）：参考线不可信时 NaN */
    /* 归位拓扑门状态：turn-ahead 上一帧值与出弯时刻（sim 时钟域，
     * 与车辆运动同域；旧实现按 tick 递减 0.05 冒充秒，execute
     * 周期漂移/sim 变速时 3s 不是 3s）。turn-ahead 在 fillet 内
     * 就释放（车头转过约 70°），释放后 3s 内禁启发式归位
     * （merge_back_policy.h）。turn-ahead 抖动再置位会重新起算
     * 冷却，保守方向。 */
    bool prev_turn_ahead{false};
    bool has_turn_end{false};
    uint64_t turn_end_sim_us{0};
    /* 最近一次非空决策 reason（供 behavior/state 观测，区分归位
     * 变道与接缝 committed 翻转）；last_reason_seq 为其帧号。 */
    char last_reason[128]{};
    uint64_t last_reason_seq{0};
    /* 本帧门状态快照（behavior/state 发布用） */
    bool dbg_left_turn_ahead{false};
    bool dbg_right_turn_ahead{false};
    int dbg_merge_back_block{0};
    bool dbg_accel_drop_zone{false};
    bool dbg_topology_known{false};
    bool dbg_ref_fresh{false};
    double dbg_turn_end_cooldown_s{0.0};
    /* 门归因计数（累计帧数，behavior/state 发布 + 周期日志）：
     * 区分「哪道门挡了多少帧」，场景转绿不能靠推断归因。 */
    uint64_t cnt_merge_back_block[5]{};   /* 按 MergeBackBlock 枚举下标，
                                           * 只数归位候选帧（gate_schema=2） */
    uint64_t cnt_merge_back_candidate{0}; /* 候选帧总数 = 上五行之和 */
    uint64_t cnt_accel_drop_zone{0};      /* 只数 accel holding 帧 */
    uint64_t cnt_topology_unknown{0};     /* 只数 accel holding 帧 */
    uint64_t cnt_adj_outward_blocked{0};
    uint64_t cnt_topology_invalid{0};     /* geometry 拓扑值域损坏帧 */
    uint32_t follow_obs_id{0};
    /* ACC 前车横向迟滞锁存：曾以标准容差被认作本车道前车的 id，
     * 后续帧用更宽容差继续跟踪。跨线加塞车停在车道线上时横向距
     * 车道中心 ~1.97m，刚好越过 1.95m 标准容差 → 前车每帧"消失"，
     * ego 以巡航全速贴近到 gap 13.9m（npc_cutin 2026-12-20）。
     * 邻道车从未进过标准容差，不受宽容差影响（DBSCAN 质心偏移
     * 2.1~2.5m 的邻道车不会被误认，锁存只认已确认的前车）。 */
    uint32_t lead_latch_id{0};

    /* 超车参数 */
    double min_overtake_gap_base{25.0};
    /* 前车速度低于此值视为"已停住"→ 绕行价值恒真（见 worthwhile 处注释）。
     * 取 0.5 m/s：明显低于任何正常行驶速度，又不至于把跟停时的速度噪声
     * （ego 跟停后 lead 报 0.0）判成"在动"。 */
    double min_overtake_lead_moving_mps{0.5};
    double min_overtake_gap_cap{90.0};
    double min_overtake_gap_speed_mult{2.0};

    /* ── ACC 常量时距（CTG）跟车律参数 ────────────────────────
     * 期望间距 desired_gap = acc_standoff + acc_time_headway * ego_v
     * 目标速度 v_target    = lead_speed + acc_k_gap * (gap - desired_gap)
     *
     * 原实现 `new_target_speed = lead_speed` 是纯速度跟随，**间距开环**：
     * 从 12 m/s 减到前车的 7 m/s 需要时间，这期间 ego 一直在接近；到达
     * 同速时 gap 已被吃掉一大截，随后冻结在那个偶然值，没有任何项把它
     * 推回安全距离。前车再轻微减速就追尾 —— min_forward_gap 在 -0.69m
     * 和 4.66m 之间随机漂移正是这个开环的表现，撞不撞取决于运气。
     *
     * CTG 律的关键性质：gap < desired 时 v_target **低于**前车速度，
     * 主动拉开距离；稳态收敛到 gap == desired_gap，是闭环的。 */
    double acc_standoff{5.0};       /* 静止安全余量 (m) */
    double acc_time_headway{1.5};   /* 时距 (s)，与 safety_control 的 1.3 留余量 */
    double acc_k_gap{0.4};          /* 间距误差增益 (1/s) */
    double acc_gap_err_clamp{8.0};  /* 间距误差对目标速度的修正上限 (m/s)，
                                     * 防止远距离时目标速度被抬到超速 */

    /* ── 变道/跟车决策阈值（全部可热调） ── */
    double blocked_range_mult{3.5};     /* blocked 检测距离 = max(min_m, desired_gap * mult)
                                         * 8.0 时 15m/s 下 blocked_range≈220m——前车还在
                                         * 119m 外就判定"堵车"并变道（实测启动 2s 即变道，
                                         * 之后长期滞留外侧道错过红绿灯）。3.5 时 ≈96m，
                                         * 配合 min_gap≈41m，变道发生在合理接近窗口。 */
    double blocked_range_min{30.0};     /* blocked 检测最小距离 (m) */
    double follow_hysteresis{1.3};      /* FOLLOW→CRUISE 退出滞环倍数（进入紧退出松） */
    double lane_change_timeout_s{8.0};  /* 变道超时 (s)，超时回退 CRUISE */
    double lane_change_cooldown_s{3.0}; /* 变道完成冷却 (s) */
    double lane_change_cooldown_timeout_s{5.0}; /* 变道超时后冷却 (s) */
    double lc_gap_mult{1.5};            /* 目标车道前车间距阈值 = min_gap * mult */
    double rear_safe_min_m{15.0};       /* 后向安全最小距离 (m) */
    double rear_safe_time_s{3.0};       /* 后向安全时距 (s) */
    double same_lane_tol_offset{0.6};   /* 车道归属横向容差偏移 (m)，半车道宽 + offset */

    /* ── 掉头触发参数 ── */
    double uturn_approach_dist_m{120.0};  /* 距路端此距离触发掉头 (m)，含刹车距离。
                                           * 60m 不够：ref_path_end_x 是 ego 前方 100m
                                           * 动态采样点，触发条件在未封顶时永不满足，
                                           * 实际触发点 = 路端封顶后 -60m → 车 20 m/s
                                           * 只给 60m 刹车（需 ~21m 减到 8）+ 施工占位
                                           * → 冲到施工面前才触发 → 卡死（2026-08-03
                                           * 实测触发点 2950，施工前缘 2970）。
                                           * 120m：触发提前 → 减速从容 → 施工前完成。 */
    double uturn_max_trigger_speed{5.0};  /* 掉头触发速度上限 (m/s)：高于此先减速
                                           * 再触发。2026-08-04 多把方向重构配套：
                                           * 旧值 8.0 实测进入速度 7.9 vs 轨迹假设 3.5
                                           * → 弧偏离 1.4m → 出沿 2.1m；收紧到 5.0
                                           * 让弧段实际速度≈设计 3.5（扫参验证 init_speed
                                           * 3.5-8.0 角点均 ≤6.7，5.0 留更大执行余量） */
    double uturn_timeout_s{40.0};         /* 掉头超时 (s)：倒车腾挪+多把方向需 20-30s，超时回退 CRUISE */
    double ref_path_end_x{1e9};           /* 参考路径终点 x（从 road/ref_path 解析，1e9=未初始化） */
    double road_end_x{1e9};               /* 路端 x（flowsim 权威 route 总长，掉头触发固定参考） */

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct behavior_Wrapper* task_wrapper{nullptr};

    /* 调试计数：每 50 帧打印一次全景状态 */
    int dbg_count{0};
};

BehaviorContext g;

/* ── 状态机 guard ── */
static bool beh_guard(void* task, StateId from, EventId event, StateId to) {
    (void)task; (void)from; (void)event; (void)to;
    /* 所有转移都已在事件选择阶段验证条件，guard 仅作最终安全检查 */
    return true;
}

/* ── 状态 → BehaviorCommand 枚举 ── */
static int beh_state_to_cmd(StateId s) {
    if (s == BEH_ST_FOLLOW)       return BEH_FOLLOW;
    if (s == BEH_ST_LEFT_CHANGE)  return BEH_LEFT_CHANGE;
    if (s == BEH_ST_RIGHT_CHANGE) return BEH_RIGHT_CHANGE;
    if (s == BEH_ST_STOP)         return BEH_STOP;
    if (s == BEH_ST_YIELD)        return BEH_YIELD;
    if (s == BEH_ST_EMERGENCY)    return BEH_EMERGENCY;
    if (s == BEH_ST_U_TURN)       return BEH_U_TURN;
    return BEH_CRUISE;
}

/* ── StateId → 可读名称（框架 statem_state_name 不识自定义 ID） ── */
static const char* beh_state_str(StateId s) {
    switch (s) {
        case BEH_ST_CRUISE:       return "CRUISE";
        case BEH_ST_FOLLOW:       return "FOLLOW";
        case BEH_ST_LEFT_CHANGE:  return "LEFT_CHANGE";
        case BEH_ST_RIGHT_CHANGE: return "RIGHT_CHANGE";
        case BEH_ST_STOP:         return "STOP";
        case BEH_ST_YIELD:        return "YIELD";
        case BEH_ST_EMERGENCY:    return "EMERGENCY";
        case BEH_ST_U_TURN:       return "U_TURN";
        default:                  return "?";
    }
}

/* ── EventId → 可读名称（框架 statem_event_name 不识自定义 ID） ── */
static const char* beh_event_str(EventId ev) {
    switch (ev) {
        case BEH_EV_BLOCKED:        return "BLOCKED";
        case BEH_EV_LOST_LEAD:      return "LOST_LEAD";
        case BEH_EV_OVERTAKE_LEFT:  return "OVERTAKE_LEFT";
        case BEH_EV_OVERTAKE_RIGHT: return "OVERTAKE_RIGHT";
        case BEH_EV_COMPLETED:      return "COMPLETED";
        case BEH_EV_TIMEOUT:        return "TIMEOUT";
        case BEH_EV_UTURN_TRIGGER:  return "UTURN_TRIGGER";
        case BEH_EV_STOP_LINE:      return "STOP_LINE";
        case BEH_EV_STOP_DONE:      return "STOP_DONE";
        default:                    return "?";
    }
}

/* ── debug hook ── */
static void beh_debug_hook(void* task, StateId from, EventId event,
                           StateId to, const char* rule_desc, bool accepted) {
    (void)task; (void)from; (void)event; (void)to;
    if (accepted && rule_desc) {
        LOG_INFO("behavior", "[BEH] %s", rule_desc);
    }
}

/* ── fusion/localization 订阅 ────────────────────────────── */

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* vehicle/state 近期到达时不覆盖：它是 flowsim 真值，优先于 EKF 估计。
     * EKF 发散时会发布错误的 ego_y/v（如 y=0.01 v=20.94），若覆盖 vehicle/state
     * 的正确值（y=-1.75 v=15.1），会导致车道判定错误 → find_lead 找错车道
     * → 漏检正前方前车 → 不减速 → 追尾。 */
    uint64_t now = clock_now_us();
    bool vstate_recent = (g.last_vstate_us != 0 && now - g.last_vstate_us < 200000ULL);
    if (!vstate_recent) {
        cJSON* j;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "x")) && cJSON_IsNumber(j))
            g.ego_x = j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "y")) && cJSON_IsNumber(j))
            g.ego_y = j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
            g.ego_z = j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "v")) && cJSON_IsNumber(j))
            g.ego_v = j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "heading")) && cJSON_IsNumber(j))
            g.ego_heading = j->valuedouble;
    }
    g.last_fusion_us = now;
    g.has_fusion = 1;
    cJSON_Delete(root);
}
/* ── vehicle/state 订阅 ── 用 flowsim 真值覆盖 ego 位置 */
static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "x")) && cJSON_IsNumber(j))
        g.ego_x = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "y")) && cJSON_IsNumber(j))
        g.ego_y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
        g.ego_z = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "spd")) && cJSON_IsNumber(j))
        g.ego_v = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "hdg")) && cJSON_IsNumber(j))
        g.ego_heading = j->valuedouble;
    g.last_vstate_us = clock_now_us();
    g.has_fusion = 1;
    cJSON_Delete(root);
}


/* ── perception/tracked_objects 订阅（JSON，带 tracking） ──
 * 仅当 objects 数组非空时覆盖 obs 缓存；空数组或字段缺失时保留 on_raw_obstacles
 * 填充的 raw 数据作为回退，避免 tracker 偶发空帧清空障碍物导致 FOLLOW 丢失。 */
static void on_tracked_objects(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;

    cJSON* objects = cJSON_GetObjectItemCaseSensitive(root, "objects");
    if (objects && cJSON_IsArray(objects)) {
        int n = cJSON_GetArraySize(objects);
        if (n > 0) {
            int lc = g.has_road_geometry ? g.lane_count : 2;
            double lw = g.has_road_geometry ? g.lane_width : 3.5;
            double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
            if (n > BEH_MAX_OBS) n = BEH_MAX_OBS;
            g.obs_count = 0;

            for (int i = 0; i < n; i++) {
                cJSON* obj = cJSON_GetArrayItem(objects, i);
                if (!obj) continue;
                cJSON* j;

                /* 车体系坐标 */
                double ox = 0.0, oy = 0.0, oz = 0.0, oh = 0.0, ohdg = 0.0;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "x")) && cJSON_IsNumber(j)) ox = j->valuedouble;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "y")) && cJSON_IsNumber(j)) oy = j->valuedouble;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "z")) && cJSON_IsNumber(j)) oz = j->valuedouble;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "height")) && cJSON_IsNumber(j)) oh = j->valuedouble;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "heading")) && cJSON_IsNumber(j)) ohdg = j->valuedouble;

                /* 车体 → 世界 */
                g.obs_x[i] = g.ego_x + ox * ch - oy * sh;
                g.obs_y[i] = g.ego_y + ox * sh + oy * ch;
                g.obs_z[i] = g.ego_z + oz;
                g.obs_height[i] = oh;
                g.obs_heading[i] = g.ego_heading + ohdg;

                /* 速度（车体 → 世界） */
                double vx = 0.0, vy = 0.0;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "vx")) && cJSON_IsNumber(j)) vx = j->valuedouble;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "vy")) && cJSON_IsNumber(j)) vy = j->valuedouble;
                g.obs_vx[i] = vx * ch - vy * sh;
                g.obs_vy[i] = vx * sh + vy * ch;

                /* 类型 */
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "type")) && cJSON_IsString(j)) {
                    const char* t = j->valuestring;
                    if (strcmp(t, "VEHICLE") == 0)   g.obs_type[i] = 1;
                    else if (strcmp(t, "PEDESTRIAN") == 0) g.obs_type[i] = 2;
                    else if (strcmp(t, "CYCLIST") == 0)    g.obs_type[i] = 3;
                    else g.obs_type[i] = 0;
                }

                /* ID */
                g.obs_id[i] = 0;
                if ((j = cJSON_GetObjectItemCaseSensitive(obj, "id")) && cJSON_IsNumber(j))
                    g.obs_id[i] = flowengine::json_u32_or(j->valuedouble, 0);

                /* lane_id：从世界系 y 计算（含单向路 side_offset，与 planning/perception 同源） */
                {
                    const double wy = g.obs_y[i];
                    g.obs_lane_id[i] = (int8_t)lane_idx_from_y(
                        wy, lc, lw, 0.0,
                        lane_group_side_offset(lc, lw, g.road_oneway));
                }
                g.obs_count++;
            }
            g.has_obs = 1;
            g.last_tracked_obs_us = clock_now_monotonic_wall_us();
        }
    }
    cJSON_Delete(root);
}

/* ── perception/obstacles 直连回退（每帧无条件填充 raw 数据） ──
 * 回调顺序保证：perception_node 先发布 raw obstacles → object_tracker 订阅后
 * 发布 tracked_objects。因此 on_raw_obstacles 先执行，on_tracked_objects 后
 * 执行。若 tracker 正常产出 tracked 数据，会在本回调之后覆盖 obs 缓存；若 tracker
 * 停更/未就绪，本回调填充的 raw 数据保持最新。
 *
 * 之前的 if(g.obs_count == 0) 守卫存在致命问题：tracker 第一帧发布后停止产出，
 * g.obs_count 停留在非零值，raw 数据永远无法刷新，障碍物坐标冻结在第一帧。
 * 随着 ego 前进，前车 dx 变为负数（落在后方），best_gap 永远 1e9 → 永不进入
 * FOLLOW，表现为"全速冲向前车直到追尾"。 */
static void on_traversability(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j = nullptr;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "corridor_left_y")) && cJSON_IsNumber(j))
        g.trav_corridor_left_y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "corridor_right_y")) && cJSON_IsNumber(j))
        g.trav_corridor_right_y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "corridor_width_m")) && cJSON_IsNumber(j))
        g.trav_corridor_width_m = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "nearest_obstacle_x")) && cJSON_IsNumber(j))
        g.trav_nearest_obs_x = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "blocked")) && cJSON_IsBool(j))
        g.trav_blocked = cJSON_IsTrue(j);
    g.trav_valid = true;
    g.trav_last_us = clock_now_us();
    cJSON_Delete(root);
}

static void on_raw_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    ObstacleList obs_list;
    if (ObstacleList_deserialize(&obs_list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0)
        return;
    if (obs_list.count == 0) {
        /* 空列表是**合法的感知结果**（视野内无目标），不是"感知还没就绪"。
         * 旧实现直接 return → has_obs 保持 0 → run() 前置守卫
         * `if (!g.has_fusion || !g.has_obs) continue;` 把**整个决策块**（含
         * 路端掉头触发 BEH_EV_UTURN_TRIGGER）一直跳过。
         * 2026-09-23 straight_road 复盘（sensor 编排）：ego 背对路线起步、
         * 视锥内空无一物 → 感知连续 30s 发空列表 → behavior 一帧决策都没做
         * （behavior/state 采样 NA 301/475）→ 无掉头触发 → 车开过路网尽头
         * 冲出路面（评估器 road departure 6.80m）。ground_truth 编排只在
         * curve_road 一类"没有可观测 actor"的场景暴露（该场景 committed
         * 基线里 behavior_state 就是 "NA"）。
         * 修法：空列表 = `obs_count/raw_obs_count 归零 + has_obs=1`，让决策在
         * "无目标"这个真实状态下继续跑。 */
        const bool tracker_fresh = (g.last_tracked_obs_us != 0) &&
            ((clock_now_monotonic_wall_us() - g.last_tracked_obs_us) < 250000ULL);
        if (!tracker_fresh) {
            g.obs_count = 0;
            g.has_obs = 1;
        }
        g.raw_obs_count = 0;
        return;
    }

    int lc = g.has_road_geometry ? g.lane_count : 2;
    double lw = g.has_road_geometry ? g.lane_width : 3.5;
    double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
    int n = obs_list.count < BEH_MAX_OBS ? (int)obs_list.count : BEH_MAX_OBS;
    const bool tracker_fresh = (g.last_tracked_obs_us != 0) &&
        ((clock_now_monotonic_wall_us() - g.last_tracked_obs_us) < 250000ULL);
    if (!tracker_fresh) {
        g.obs_count = 0;
    }
    g.raw_obs_count = 0;
    for (int i = 0; i < n; i++) {
        const Obstacle* o = &obs_list.obstacles[i];
        const double ow = (o->width  > 0.05f) ? (double)o->width  : 0.0;
        const double ol = (o->length > 0.05f) ? (double)o->length : 0.0;
        /* Thin long facility walls are published as "car" by the clusterer;
         * a 7m x 0.35m wall in the lateral band was followed as a lead and
         * froze the ego 7.4m behind it. Real vehicles are >=1.2m wide. */
        if (ow > 0.0 && ow < 0.8 && ol > 2.5) continue;
        /* 车体系 → 世界系（位置和速度都需要旋转） */
        const double wx = g.ego_x + (double)o->x * ch - (double)o->y * sh;
        const double wy = g.ego_y + (double)o->x * sh + (double)o->y * ch;
        const double wz = g.ego_z + (double)o->z;
        const double wvx = (double)o->vx * ch - (double)o->vy * sh;
        const double wvy = (double)o->vx * sh + (double)o->vy * ch;

        /* 同步维护 raw 缓存（世界系）——掉头缩短点合并用，独立于 tracked */
        g.raw_obs_x[i] = wx;
        g.raw_obs_y[i] = wy;
        g.raw_obs_z[i] = wz;
        g.raw_obs_vx[i] = wvx;
        g.raw_obs_vy[i] = wvy;
        g.raw_obs_count++;

        if (tracker_fresh) {
            continue;
        }

        g.obs_x[i] = wx;
        g.obs_y[i] = wy;
        g.obs_z[i] = wz;
        g.obs_height[i] = (double)o->height;
        g.obs_heading[i] = g.ego_heading + (double)o->heading;
        g.obs_vx[i] = wvx;
        g.obs_vy[i] = wvy;
        g.obs_type[i] = (uint8_t)o->type;

        if (i < 3 && g.seq % 100 == 0) {
            LOG_WARN("behavior", "[DBG_OBS] #%d body(x=%.1f y=%.1f vx=%.1f vy=%.1f) "
                     "ego(x=%.1f y=%.1f h=%.3f) world(x=%.1f y=%.1f vx=%.1f) "
                     "type=%d id=%u count=%d",
                     i, (double)o->x, (double)o->y, (double)o->vx, (double)o->vy,
                     g.ego_x, g.ego_y, g.ego_heading,
                     g.obs_x[i], g.obs_y[i], g.obs_vx[i],
                     o->type, o->id, n);
        }
        g.obs_id[i] = o->id;
        /* lane_id（含单向路 side_offset，与 planning/perception 同源） */
        {
            g.obs_lane_id[i] = (int8_t)lane_idx_from_y(
                wy, lc, lw, 0.0, lane_group_side_offset(lc, lw, g.road_oneway));
        }
        g.obs_count++;
    }
    g.has_obs = 1;
}

/* ── road/geometry 订阅 ────────────────────────────────── */

static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* item;
    /* 车道模型值域：字段在场 != 值可信。lane_count/lane_width 损坏
     * 时保留旧模型，不让 0/负数/天文数字进 legal 半幅与横向网格。 */
    if ((item = cJSON_GetObjectItem(root, "lane_count")) &&
        cJSON_IsNumber(item) && std::isfinite(item->valuedouble) &&
        item->valuedouble == std::floor(item->valuedouble) &&
        item->valuedouble >= 1.0 && item->valuedouble <= 64.0)
        g.lane_count = (int)item->valuedouble;
    if ((item = cJSON_GetObjectItem(root, "lane_width")) &&
        cJSON_IsNumber(item) && std::isfinite(item->valuedouble) &&
        item->valuedouble > 0.5 && item->valuedouble <= 10.0)
        g.lane_width = item->valuedouble;
    /* oneway/road_id 量程先行（json_int_policy.h）：旧口径
     * valueint/(int)valuedouble 先强转后查值域，1e308 在检查
     * 前已是 UB，2.9 截断成合法值。损坏值保留旧模型。 */
    if ((item = cJSON_GetObjectItem(root, "oneway"))) {
        int ow = 0;
        if (cJSON_IsBool(item)) g.road_oneway = cJSON_IsTrue(item) ? 1 : 0;
        else if (cJSON_IsNumber(item) &&
                 flowengine::json_int_in_range(item->valuedouble, 0, 1, ow))
            g.road_oneway = ow;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "road_id");
    if (cJSON_IsNumber(item)) {
        int rid = 0;
        if (flowengine::json_int_in_range(item->valuedouble, -1, 1000000, rid))
            g.road_id = rid;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "enable_uturn");
    if (cJSON_IsBool(item)) g.enable_uturn = cJSON_IsTrue(item) ? 1 : 0;
    else if (cJSON_IsNumber(item)) g.enable_uturn = item->valuedouble != 0.0 ? 1 : 0;
    cJSON* jsl = cJSON_GetObjectItemCaseSensitive(root, "stop_lines");
    g.stop_line_count = 0;
    if (cJSON_IsArray(jsl)) {
        cJSON* js = nullptr;
        cJSON_ArrayForEach(js, jsl) {
            if (g.stop_line_count >= BehaviorContext::BEH_MAX_STOP_LINES) break;
            if (!cJSON_IsObject(js)) continue;
            cJSON* jx = cJSON_GetObjectItemCaseSensitive(js, "x");
            cJSON* jy = cJSON_GetObjectItemCaseSensitive(js, "y");
            if (!cJSON_IsNumber(jx)) continue;
            const int k = g.stop_line_count++;
            g.stop_x[k] = jx->valuedouble;
            g.stop_y[k] = cJSON_IsNumber(jy) ? jy->valuedouble : 0.0;
            cJSON* jh = cJSON_GetObjectItemCaseSensitive(js, "heading");
            g.stop_heading[k] = cJSON_IsNumber(jh) ? jh->valuedouble : 0.0;
        }
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "speed_limit");
    if (cJSON_IsNumber(item) && item->valuedouble > 0.5) g.posted_speed_mps = item->valuedouble;
    item = cJSON_GetObjectItemCaseSensitive(root, "speed_camera");
    if (cJSON_IsBool(item)) g.speed_camera = cJSON_IsTrue(item) ? 1 : 0;
    else if (cJSON_IsNumber(item)) g.speed_camera = item->valuedouble != 0.0 ? 1 : 0;
    /* 拓扑字段缺失 != 确认无缩减，字段在场 != 值可信：字段不齐或
     * 值域损坏（upcoming=999/2.9、dist=1e308、-1 不成对，见
     * accel_topology_values_valid）时 geometry_has_topology 置
     * false，门按未知处理（fail-closed），不把缺失/损坏洗成 -1
     * 确认无缩减。损坏帧计数显形，旧值保留但不可信。 */
    cJSON* j_upcoming = cJSON_GetObjectItem(root, "upcoming_own_lanes");
    cJSON* j_drop_dist = cJSON_GetObjectItem(root, "dist_to_lane_drop_m");
    const bool topology_fields_present =
        cJSON_IsNumber(j_upcoming) && cJSON_IsNumber(j_drop_dist);
    g.geometry_has_topology = topology_fields_present &&
        flowengine::accel_topology_values_valid(j_upcoming->valuedouble,
                                                j_drop_dist->valuedouble);
    if (g.geometry_has_topology) {
        g.upcoming_own_lanes = (int)j_upcoming->valuedouble;
        g.dist_to_lane_drop_m = j_drop_dist->valuedouble;
    } else if (topology_fields_present) {
        g.cnt_topology_invalid++;
    }
    g.geometry_last_wall_us = clock_now_monotonic_wall_us();
    g.has_road_geometry = 1;
    cJSON_Delete(root);
}

/* ── road/traffic_lights 订阅 — 缓存红绿灯位置/状态，供归位决策 ──
 * JSON 解析统一走 traffic_light.h 的 traffic_lights_parse()（共享），
 * 本节点只把缓存拷进自己的 tl_* 消费视图。 */
static void on_traffic_lights(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    TrafficLightCache c;
    traffic_lights_parse((const char*)((const uint8_t*)message_bus_message_data(msg)), &c);
    g.tl_cache = c;
    g.tl_count = c.count;
    g.has_traffic_lights = c.valid;
    for (int i = 0; i < c.count; i++) {
        g.tl_x[i]                    = c.x[i];
        g.tl_y[i]                    = c.y[i];
        g.tl_lane_offset[i]          = c.lane_offset[i];
        g.tl_state[i]                = c.state[i];
        g.tl_has_left_arrow[i]       = c.has_left_arrow[i];
        g.tl_left_state[i]           = c.left_state[i];
        g.tl_approach_heading[i]     = c.approach_heading[i];
        g.tl_has_approach_heading[i] = c.has_approach_heading[i];
    }
}

/* ── road/ref_path 订阅 — 消费 flowsim 权威行进方向标志 reverse ──
 * reverse=true（掉头返程）时，本节点切纯车道保持，抑制所有变道决策。
 * 同时解析最后一个点的 x 坐标作为路端参考，用于掉头触发判定。 */
static void on_ref_path(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* jr = cJSON_GetObjectItemCaseSensitive(root, "reverse");
    if (cJSON_IsBool(jr)) g.on_return = cJSON_IsTrue(jr) ? 1 : 0;
    /* 路端位置（flowsim 权威，route 总长）：掉头触发固定参考，替代
     * 采样末点封顶检测（低速起步误判 → 启动即掉头逆行，2026-08-03） */
    cJSON* jend = cJSON_GetObjectItemCaseSensitive(root, "road_end_x");
    if (cJSON_IsNumber(jend) && jend->valuedouble > 1.0) {
        g.road_end_x = jend->valuedouble;
    }
    /* 解析参考路径终点 x：路端判定用 */
    cJSON* pts = cJSON_GetObjectItemCaseSensitive(root, "points");
    if (cJSON_IsArray(pts)) {
        int n = cJSON_GetArraySize(pts);
        int out_n = 0;
        bool ref_points_valid = true;
        double raw_x[BehaviorContext::kMaxRefPoints]{};
        double raw_y[BehaviorContext::kMaxRefPoints]{};
        /* 先解析到本地、整帧有效才提交：坏帧不得覆盖旧参考线
         * 数组后只扣新鲜度戳（旧线已被污染、戳却说它陈旧）。 */
        int raw_road_id[BehaviorContext::kMaxRefPoints]{};
        int raw_lane_count[BehaviorContext::kMaxRefPoints]{};
        int raw_oneway[BehaviorContext::kMaxRefPoints]{};
        double raw_lane_width[BehaviorContext::kMaxRefPoints]{};
        double raw_shift_d[BehaviorContext::kMaxRefPoints]{};
        for (int i = 0; i < n && out_n < BehaviorContext::kMaxRefPoints; i++) {
            cJSON* point = cJSON_GetArrayItem(pts, i);
            cJSON* jx = point ? cJSON_GetObjectItemCaseSensitive(point, "x") : nullptr;
            cJSON* jy = point ? cJSON_GetObjectItemCaseSensitive(point, "y") : nullptr;
            if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
                !std::isfinite(jx->valuedouble) ||
                !std::isfinite(jy->valuedouble)) {
                /* 非有限点整帧不可信：跳点拼接会造出假折线，
                 * 且旧口径照样刷新新鲜度给坏参考线续命。 */
                ref_points_valid = false;
                continue;
            }
            raw_x[out_n] = jx->valuedouble;
            raw_y[out_n] = jy->valuedouble;
            cJSON* jr = point ? cJSON_GetObjectItemCaseSensitive(point, "road_id") : nullptr;
            cJSON* jlc = point ? cJSON_GetObjectItemCaseSensitive(point, "lane_count") : nullptr;
            cJSON* jow = point ? cJSON_GetObjectItemCaseSensitive(point, "oneway") : nullptr;
            cJSON* jlw = point ? cJSON_GetObjectItemCaseSensitive(point, "lane_width") : nullptr;
            /* 逐点整数字段量程先行：lane_count=1e308 旧口径在
             * ref_topology_at 值域检查前已强转 UB。损坏值落哨兵
             * （road_id=-1/lane_count=0/oneway=0），消费层按拓扑
             * 不可用处理，不洗成合法路段。 */
            raw_road_id[out_n] = cJSON_IsNumber(jr)
                ? flowengine::json_int_or(jr->valuedouble, -1, 1000000, -1) : -1;
            raw_lane_count[out_n] = cJSON_IsNumber(jlc)
                ? flowengine::json_int_or(jlc->valuedouble, 1, 64, 0) : 0;
            raw_oneway[out_n] = cJSON_IsBool(jow)
                ? (cJSON_IsTrue(jow) ? 1 : 0)
                : (cJSON_IsNumber(jow)
                       ? flowengine::json_int_or(jow->valuedouble, 0, 1, 0)
                       : 0);
            raw_lane_width[out_n] = cJSON_IsNumber(jlw) ? jlw->valuedouble : 0.0;
            out_n++;
        }
        /* 与 planning 同一步：把 beside-join 的参考线台阶平移掉并记录 shift_d。
         * 否则 projection 会落到跨路段跳变的斜线段上得到假 d（2→8 接缝实测
         * ego_d 从 -1.7 跳到 -0.4，lane 被误判为 4）。 */
        if (ref_points_valid && out_n >= 2) {
            flowengine::align_ref_path_step(raw_x, raw_y, out_n, g.ego_x, g.ego_y,
                                            /*taper_far_side=*/false,
                                            /*force_far_side=*/g.on_return != 0,
                                            raw_shift_d);
            double accum_s = 0.0;
            for (int i = 0; i < out_n; ++i) {
                g.ref_x[i] = raw_x[i];
                g.ref_y[i] = raw_y[i];
                g.ref_road_id[i] = raw_road_id[i];
                g.ref_lane_count[i] = raw_lane_count[i];
                g.ref_oneway[i] = raw_oneway[i];
                g.ref_lane_width[i] = raw_lane_width[i];
                g.ref_shift_d[i] = raw_shift_d[i];
                if (i > 0) accum_s += std::hypot(raw_x[i] - raw_x[i - 1], raw_y[i] - raw_y[i - 1]);
                g.ref_s[i] = accum_s;
            }
            g.ref_count = out_n;
            /* 只有可用参考线（>=2 有限点）才刷新新鲜度戳；空数组/
             * 单点/含非有限点的帧不给旧参考线续命，超龄后归位门
             * 按陈旧 fail-closed。覆盖长度是否够 horizon 由严格
             * kappa 的覆盖门另行判定。 */
            g.ref_last_wall_us = clock_now_monotonic_wall_us();
        }
        if (n > 0) {
            cJSON* last = cJSON_GetArrayItem(pts, n - 1);
            if (last) {
                cJSON* jx = cJSON_GetObjectItemCaseSensitive(last, "x");
                if (cJSON_IsNumber(jx)) g.ref_path_end_x = jx->valuedouble;
                /* 封顶检测已废弃（2026-08-03）：低速起步误判 → 启动即掉头。
                 * 路端判定改用 flowsim 权威 road_end_x 字段（见触发处）。 */
            }
        }
    }
    cJSON_Delete(root);
}

static bool project_to_ref(double x, double y, planning_coord::Projection& out) {
    return planning_coord::project_to_path(
        x, y, g.ref_x, g.ref_y, g.ref_s, g.ref_count, out);
}

/* 取 ref_path 上弧长 s 处点的逐点车道拓扑（road_id/lane_count/oneway/lane_width）。
 * 与 planning 的 map_ref_topology_index 同口径：ego 的横向车道网格必须跟它所
 * 投影到的参考点所属路段一致；否则在接缝处（edge4 2 车道中心 y237.75 接
 * edge5 8 车道中心 y250）会拿旧路的 ego_d 配新路的 lane_count，把车误判成
 * lane4 再触发一串右变道。 */
static bool ref_topology_at(double s, int* out_road_id, int* out_lane_count,
                            int* out_oneway, double* out_lane_width,
                            double* out_shift_d = nullptr) {
    if (g.ref_count <= 0) return false;
    int best = 0;
    double best_d = 1e18;
    for (int i = 0; i < g.ref_count; ++i) {
        const double d = std::fabs(g.ref_s[i] - s);
        /* 对齐接缝会在同一 ref_s 留下「旧路段末点+新路段首点」两个点；
         * 平局取后者（新路段），否则公路模型会逐帧在 r4/lc2 与 r5/lc8 间翻。 */
        if (d < best_d - 1e-9 || (std::fabs(d - best_d) <= 1e-9 && i > best)) {
            best_d = d;
            best = i;
        }
    }
    if (g.ref_lane_count[best] <= 0 || g.ref_lane_count[best] > 64 ||
        !(g.ref_lane_width[best] >= 1.0) || g.ref_lane_width[best] > 10.0)
        return false;
    if (out_road_id) *out_road_id = g.ref_road_id[best];
    if (out_lane_count) *out_lane_count = g.ref_lane_count[best];
    if (out_oneway) *out_oneway = g.ref_oneway[best] ? 1 : 0;
    if (out_lane_width) *out_lane_width = g.ref_lane_width[best];
    if (out_shift_d) *out_shift_d = g.ref_shift_d[best];
    return true;
}

/* ── navigation/path 订阅 — 路线目标车道 ─────────────────────
 * 以前 planning 直接消费 route_step 改横向目标，behavior 仍显示 CRUISE/
 * LEFT_CHANGE。现在 behavior 接管「路线要求变道」的离散意图，planning 只
 * 跟随 planning/behavior。branch/merge/u_turn 不在这里做同路段变道。 */
static void on_navigation_path(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(jtype) || !jtype->valuestring ||
        strcmp(jtype->valuestring, "route_step") != 0) {
        cJSON_Delete(root);
        return;
    }
    cJSON* jstep = cJSON_GetObjectItemCaseSensitive(root, "step_type");
    cJSON* jlane = cJSON_GetObjectItemCaseSensitive(root, "target_lane");
    const bool is_lane_change =
        !cJSON_IsString(jstep) || !jstep->valuestring ||
        strcmp(jstep->valuestring, "lane_change") == 0;
    if (is_lane_change && cJSON_IsNumber(jlane)) {
        /* 量程先行：1e308 强转 UB、2.9 截断成 lane2 均拒，
         * 损坏目标按无目标（-1）处理。 */
        const int lane = flowengine::json_int_or(jlane->valuedouble, -1, 64, -1);
        g.route_lane_goal = (lane >= 0) ? lane : -1;
        const int eff_road = (g.tick_road_id >= 0) ? g.tick_road_id : g.road_id;
        g.route_lane_goal_road = (lane >= 0 && (g.has_road_geometry || g.tick_road_id >= 0))
                                     ? eff_road : -1;
        LOG_INFO("behavior", "route lane goal -> %d (road=%d, lanes=%d, oneway=%d)",
                 g.route_lane_goal, g.road_id, g.lane_count, g.road_oneway);
    } else {
        /* branch_select / merge / u_turn：由 ref_path/planning 专项路径处理，
         * 不叠加同路段变道。 */
        g.route_lane_goal = -1;
        g.route_lane_goal_road = -1;
    }
    cJSON_Delete(root);
}

static bool projection_near_road(double x, double y,
                                 const planning_coord::Projection& projection,
                                 int lane_count, double lane_width) {
    const double residual = std::hypot(
        x - projection.ref_x, y - projection.ref_y);
    return residual <= lane_count * lane_width * 0.5 + 2.0;
}

/* scene/frame：缓存施工区权威几何（掉头触发点缩短，不依赖感知）。 */
static void on_scene_frame(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    g.cz_count = construction_zones_parse_from_scene_root(
        root, g.cz_x, g.cz_y, g.cz_len, g.cz_wid, g.kMaxCz);
    bool pg_enabled = false;
    cJSON* jpg = cJSON_GetObjectItemCaseSensitive(root, "parking_goal");
    if (jpg && cJSON_IsObject(jpg)) {
        cJSON* je = cJSON_GetObjectItemCaseSensitive(jpg, "enabled");
        pg_enabled = (!je || !cJSON_IsBool(je) || cJSON_IsTrue(je));
    }
    cJSON* jslots = cJSON_GetObjectItemCaseSensitive(root, "parking_slots");
    const bool has_slots = cJSON_IsArray(jslots) && (cJSON_GetArraySize(jslots) > 0);
    g.has_parking_destination = (pg_enabled || has_slots) ? 1 : 0;
    cJSON_Delete(root);
}

/* 当前行进方向前方 stop_range 内是否有非绿灯？有则不发起变道。 */
static bool carriageway_ahead_stop_light(void) {
    if (!g.has_traffic_lights || g.tl_count <= 0) return false;
    double v = g.ego_v; if (v < 0.0) v = 0.0;
    /* 刹车距离 base = v²/5.2 + 3（舒适减速度 2.6m/s²，与 ST 图停点剖面
     * STG_A_BRAKE_COMFORT 同口径 + 3m 余量），与 planning_node 红灯
     * 虚拟墙注入（brake_dist = v*v/5.2 + 3）同源，此处再加 20m 余量、
     * 下限 60m：进入舒适刹车区就不再发起变道/归位。
     * 若改 base 公式，planning_node.cpp 的红灯墙注入需同步。 */
    double stop_range = v * v / 5.2 + 3.0 + 20.0;
    if (stop_range < 60.0) stop_range = 60.0;
    const double road_half_w = std::max(1, g.lane_count) * g.lane_width * 0.5;
    for (int i = 0; i < g.tl_count; i++) {
        double dx = 0.0;
        double lat_dist = 0.0;
        double path_h = g.ego_heading;
        int is_left = 0;
        planning_coord::Projection ego_projection, light_projection;
        if (project_to_ref(g.ego_x, g.ego_y, ego_projection) &&
            project_to_ref(g.tl_x[i], g.tl_y[i], light_projection)) {
            dx = light_projection.s - ego_projection.s;
            lat_dist = std::hypot(g.tl_x[i] - light_projection.ref_x,
                                  g.tl_y[i] - light_projection.ref_y);
            path_h = light_projection.heading;
            is_left = traffic_light_detect_left_turn_ahead(
                g.ref_x, g.ref_y, g.ref_s, g.ref_count, light_projection.s, 8.0, 48.0);
        } else {
            const double wx = g.tl_x[i] - g.ego_x;
            const double wy = g.tl_y[i] - g.ego_y;
            dx = wx * std::cos(g.ego_heading) + wy * std::sin(g.ego_heading);
            lat_dist = std::fabs(-wx * std::sin(g.ego_heading) + wy * std::cos(g.ego_heading));
        }
        if (!traffic_light_matches_route_tangent(
                g.tl_approach_heading[i], g.tl_has_approach_heading[i],
                g.tl_lane_offset[i], g.on_return, path_h, lat_dist, road_half_w)) {
            continue;
        }
        const int eff_state = traffic_light_effective_state(
            g.tl_state[i], g.tl_has_left_arrow[i], g.tl_left_state[i], is_left);
        if (eff_state == TL_GREEN || eff_state == TL_FLASHING_GREEN) continue;
        if (dx <= 0.0 || dx > stop_range) continue;
        return true;
    }
    return false;
}

/* ── 协程任务 ──────────────────────────────────────────── */

class BehaviorTask : public CoroutineTask {
public:
    BehaviorTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport) {
        transport_ = transport;
    }

protected:
    Task run() override {
        LOG_INFO("behavior", "FlowCoro behavior planner started (20Hz)");
        /* periodic_tick 绝对网格替代手写自适应 sleep 防漂移（20Hz）：
         * miss 显式计数 + 抖动分位见 NodePeriodic。 */
        NodePeriodic periodic{"behavior", 50000};

        while (!should_stop()) {
            /* L3-P2 看门狗：行为决策层掉线表现为"该变道不变道"这种静默退化，
             * 没有降级信号就无从发现。 */
            degrade_supervisor_record_heartbeat("behavior_planner_node",
                                                (int64_t)(clock_now_monotonic_wall_us() / 1000));
            uint64_t t_start = clock_now_us();

            /* 等待感知数据就绪 */
            if (!g.has_fusion || !g.has_obs) {
                g.seq++;
            if (!clock_lockstep_sync(&g.lockstep, 100)) {
                LOG_ERROR("behavior", "lock-step sync failed — explicit stop, not running unsynchronized");
                break;
            }
                co_await periodic.tick();  /* 未就绪也必须让出，否则忙自旋饿死全管道 */
                continue;
            }

            /* 参数热重载（三处之三）：漏了这步，注册了也改不动，只能重启。 */
            g.cfg_cruise_speed          = param_get_float("behavior.cruise_speed");
            g.ahead_kappa = flowengine::polyline_max_kappa(g.ref_x, g.ref_y, g.ref_count, 40.0);
            /* 归位门用严格口径：参考线不可信时 NaN，门 fail-closed；
             * 速度帽继续用宽容口径，不因 kappa 未知压停 */
            g.ahead_kappa_strict = flowengine::polyline_max_kappa_strict(
                g.ref_x, g.ref_y, g.ref_count, 40.0);
            g.curve_speed_cap = flowengine::polyline_curve_speed_cap(
                g.ref_x, g.ref_y, g.ref_count, 80.0);
            if (g.posted_speed_mps > 0.5) {
                /* 巡航跟当前这条路，不再用管线里的一个 target_speed 跑完全程。
                 * 曲率帽走距离感知刹车剖面，不提前全程爬行。 */
                g.cfg_cruise_speed = std::min(
                    flowengine::command_cap_mps(
                        g.posted_speed_mps, false, g.speed_camera != 0, 0.0),
                    g.curve_speed_cap);
            }
            g.acc_standoff              = param_get_float("behavior.acc_standoff");
            g.acc_time_headway          = param_get_float("behavior.acc_time_headway");
            g.acc_k_gap                 = param_get_float("behavior.acc_k_gap");
            g.acc_gap_err_clamp         = param_get_float("behavior.acc_gap_err_clamp");
            g.blocked_range_mult        = param_get_float("behavior.blocked_range_mult");
            g.blocked_range_min         = param_get_float("behavior.blocked_range_min");
            g.follow_hysteresis         = param_get_float("behavior.follow_hysteresis");
            g.min_overtake_lead_moving_mps =
                param_get_float("behavior.min_overtake_lead_moving_mps");
            g.lane_change_timeout_s     = param_get_float("behavior.lane_change_timeout_s");
            g.lane_change_cooldown_s    = param_get_float("behavior.lane_change_cooldown_s");
            g.lc_gap_mult               = param_get_float("behavior.lc_gap_mult");
            g.rear_safe_min_m           = param_get_float("behavior.rear_safe_min_m");
            g.rear_safe_time_s          = param_get_float("behavior.rear_safe_time_s");
            g.same_lane_tol_offset      = param_get_float("behavior.same_lane_tol_offset");
            g.uturn_approach_dist_m     = param_get_float("behavior.uturn_approach_dist_m");
            g.uturn_max_trigger_speed   = param_get_float("behavior.uturn_max_trigger_speed");
            g.uturn_timeout_s           = param_get_float("behavior.uturn_timeout_s");

            /* 先投影 ego 到 ref_path；横向车道模型优先取投影点所在路段的
             * 逐点拓扑（ref_path points 携带 road_id/lane_count/oneway/width），
             * 避免旧路 ego_d 配新路 lane_count 的跨帧混用。 */
            planning_coord::Projection ego_projection;
            const bool has_ego_projection = project_to_ref(
                g.ego_x, g.ego_y, ego_projection);
            int road_id = g.road_id;
            int road_oneway = g.road_oneway;
            int lc = g.has_road_geometry ? g.lane_count : 2;
            double lw = g.has_road_geometry ? g.lane_width : 3.5;
            double lat_shift = 0.0;
            if (has_ego_projection) {
                int r_rid = -1, r_lc = 0, r_ow = 0;
                double r_lw = 0.0, r_sh = 0.0;
                if (ref_topology_at(ego_projection.s, &r_rid, &r_lc, &r_ow, &r_lw, &r_sh)) {
                    if (r_rid >= 0) road_id = r_rid;
                    if (r_lc >= 1) lc = r_lc;
                    if (r_lw >= 1.0) lw = r_lw;
                    road_oneway = r_ow ? 1 : 0;
                    lat_shift = r_sh;
                }
            }
            if (lc < 1) lc = 2;
            if (lw < 1.0) lw = 3.5;
            g.tick_road_id = road_id;
            /* 单向路车道组整体偏在 -y 侧（见 planning_coordinates.h）；
             * 双向路偏移 0。所有 lane_center_d / nearest_lane 调用共用此偏移，
             * 保证索引↔物理横向位置与 flowsim 车道对齐。 */
            const double side_offset = planning_coord::lane_group_side_offset(
                lc, lw, road_oneway != 0);

            /* ── 状态计时 ── */
            g.state_timer += 0.05;
            if (g.cooldown > 0.0) g.cooldown -= 0.05;
            if (g.uturn_cooldown > 0.0) g.uturn_cooldown -= 0.05;
            /* 出弯冷却锚 sim 时钟（turn_end_sim_us），不在此 tick 递减 */
            if (g.prev_lane_count > 0 && g.prev_lane_count <= 2 && g.prev_road_oneway != 0 &&
                lc >= 4 && !road_oneway) {
                /* 刚从单向出库/匝道汇入双向多车道主路：短暂稳定 1.0s 通过虚线汇入口，同时不耽误后续左转提前并线 */
                if (g.cooldown < 1.0) g.cooldown = 1.0;
            }
            g.prev_lane_count = lc;
            g.prev_road_oneway = road_oneway;

            /* ── 当前车道索引：每帧从 ego_y 重算（变道进行中由变道完成检测接管） ──
             *
             * 关键修复：变道进行中（LEFT_CHANGE/RIGHT_CHANGE），
             * 不能用 ego_y 四舍五入重算 committed_lane_idx——否则：
             *   1. 第810行检测到接近目标车道设 committed_lane_idx=target
             *   2. 下一帧第499行立刻用 ego_y 重算覆盖回去（变道中超调时可能还在两车道之间）
             *   3. 第729行 committed_lane_idx==target_lane_idx 永远不成立 → TIMEOUT
             *
             * 修复：变道进行中先检测"是否已进入目标车道"（阈值取半车道0.875m，比0.15m合理），
             * 若已进入则锁定 committed_lane_idx=target，不再重算；否则用重算值但不锁定。*/
            const double ego_lane_d = has_ego_projection ? ego_projection.d : g.ego_y;
            /* 参考线在 beside-join 处被 align_ref_path_step 平移过 shift_d；
             * 车道网格仍按原路段中心线定义 → 对齐帧 d 转回原帧 d_raw=d+shift。 */
            const double ego_lane_d_raw = ego_lane_d + lat_shift;
            /* 横向速度估计（tick=0.05s，低通防投影抖动）：变道完成判定
             * 不能只看距目标车道 <0.35m——航向 -0.40rad 高速横穿目标线
             * 时距离瞬间达标，behavior 切 CRUISE 后巡航回收无阻尼，
             * 惯性冲出路缘（r157_cut_out nightly 回归 1.4~1.6m）。 */
            if (g.has_prev_ego_lane_d) {
                const double raw_lat_vel =
                    (ego_lane_d_raw - g.prev_ego_lane_d) / 0.05;
                if (std::fabs(raw_lat_vel) < 5.0) {
                    g.ego_lat_vel = 0.7 * g.ego_lat_vel +
                                    0.3 * raw_lat_vel;
                }
            }
            g.prev_ego_lane_d = ego_lane_d_raw;
            g.has_prev_ego_lane_d = true;
            const int recalc_idx = planning_coord::nearest_lane(
                ego_lane_d_raw, lc, lw, !road_oneway, side_offset);
            const bool lane_model_changed =
                (road_id != g.lane_model_road_id) ||
                (lc != g.lane_model_lane_count);
            g.lane_model_road_id = road_id;
            g.lane_model_lane_count = lc;

            StateId cur_sm = statem_current(&g.sm);
            bool in_lane_change = (cur_sm == BEH_ST_LEFT_CHANGE || cur_sm == BEH_ST_RIGHT_CHANGE);
            bool in_uturn = (cur_sm == BEH_ST_U_TURN);
            /* 换路段/换车道数当帧禁止立刻发起启发式变道（加速车道并入/超车/
             * 归位）：接缝处 ego 常还在旧车道中心，新路段的 lane 索引/偏移
             * 与横向目标尚未收敛，立刻按新网格发 LEFT/RIGHT 会被 lane_ref
             * 平滑轨迹反拉，形成来回摆。路线目标（route_step 分支）不受
             * cooldown 限制。 */
            if (lane_model_changed && !in_lane_change && g.cooldown < 1.0) {
                g.cooldown = 1.0;
            }
            if (in_uturn) {
                /* 掉头中：不重算 committed_lane，保持原值。
                 * 掉头期间 ego 会跨过全部车道，重算会导致 committed_lane 剧烈抖动。 */
            } else if (in_lane_change && g.target_lane_idx >= 0) {
                double target_lane_d = planning_coord::lane_center_d(
                    g.target_lane_idx, lc, lw, side_offset);
                double dist_to_target = fabs(ego_lane_d_raw - target_lane_d);
                /* 进入目标车道中心半个车道宽度内(1.75/2≈0.875m)即判定变道完成 */
                if (dist_to_target < lw * 0.3) {
                    g.committed_lane_idx = g.target_lane_idx;
                } else {
                    /* 未进入目标车道：滞回，避免贴线时 committed 每帧翻转，
                     * 前车集合跟着变，巡航/跟车再被打回另一次变道。 */
                    g.committed_lane_idx = planning_coord::hold_lane_index(
                        ego_lane_d_raw, recalc_idx, g.committed_lane_idx,
                        lc, lw, side_offset);
                }
            } else if (lane_model_changed) {
                /* 换路段/换车道数：车道索引空间变了，按新模型重新基线 */
                g.committed_lane_idx = recalc_idx;
            } else if (g.committed_lane_idx >= 0 &&
                       std::abs(recalc_idx - g.committed_lane_idx) > 1) {
                /* 同路段内单 tick 横跨多条车道不可能发生——这是参考线
                 * 投影跨到下一路段中心线（高架 8→2 匝道接缝处中心线偏移
                 * 10m）造成的假跳变。保持锁存索引，别让 7 突然变成 4，
                 * 否则 route 目标把车再往"右"变道，冲出匝道。 */
            } else {
                g.committed_lane_idx = planning_coord::hold_lane_index(
                    ego_lane_d_raw, recalc_idx, g.committed_lane_idx,
                    lc, lw, side_offset);
            }

            int current_idx = g.committed_lane_idx;
            if (current_idx < 0) current_idx = 0;
            const int legal_first =
                planning_coord::first_legal_lane(lc, road_oneway != 0);
            const int legal_last = lc - 1;
            const bool current_legal = road_oneway ||
                (current_idx >= legal_first && current_idx <= legal_last);

            double dist_to_target_lane = 1e9;
            if (g.target_lane_idx >= 0 && g.target_lane_idx < lc) {
                dist_to_target_lane = fabs(
                    ego_lane_d_raw - planning_coord::lane_center_d(
                        g.target_lane_idx, lc, lw, side_offset));
            }

            /* ── 找本车道前车 ──
             * 用横向距离而非车道号精确相等来筛。理由：离散车道号在车道线
             * 附近会抖动，`obs_lane_id[i] != current_idx` 这种精确匹配会让
             * 前车在抖动的一帧里整个消失，ACC 随之被踢出。真实 ACC 用的是
             * 横向距离阈值 —— 它对索引抖动天然免疫，也能正确处理"前车正在
             * 跨线切入本车道"这种索引尚未更新的情形。
             * 阈值取半车道 + 0.2m 余量（3.5m 车道 = 1.95m），足以捕捉跨线切入车，
             * 同时避免邻道车辆因 DBSCAN 近面质心偏移（~2.1~2.5m）被误判为本车道前车。 */
            double lead_lat_tol = lw * 0.5 + 0.2;
            const double lead_latch_lat_tol = lw * 0.5 + 0.75;
            bool lead_latch_seen = false;
            double best_gap = 1e9;
            double lead_speed = g.target_speed;
            uint32_t lead_id = 0;
            /* 前方车检测使用行进方向 ref_path Frenet 坐标。不能拿 ego 当前
             * heading 对百米外目标做直线投影：弯道上对向车会落入本车横向
             * 窗口，被误判为慢前车，继而触发错误 FOLLOW/变道。 */
            {
                const double fwd_x = std::cos(g.ego_heading);
                const double fwd_y = std::sin(g.ego_heading);
                const double current_lane_d =
                    planning_coord::lane_center_d(current_idx, lc, lw, side_offset) - lat_shift;
                /* 单向路车道组整体位于参考线负侧 (side_offset<0)；对称的
                 * |d|<N*w/2 会把外侧两条车道判成路外。用实际车道组跨度：
                 * one-way [side_offset, 0]，双向 [-N*w/2, +N*w/2]。 */
                const bool oneway_band = side_offset < -0.01;
                const double band_min = oneway_band
                    ? side_offset + 0.05 : -lc * lw * 0.5 + 0.05;
                const double band_max = oneway_band
                    ? -0.05 : lc * lw * 0.5 - 0.05;
                for (int i = 0; i < g.obs_count; i++) {
                    const double rx = g.obs_x[i] - g.ego_x;
                    const double ry = g.obs_y[i] - g.ego_y;
                    const double phys_along = rx * fwd_x + ry * fwd_y;
                    /* On a grade the same-deck height difference grows with
                     * distance; a fixed 2.2m window hides a lead at ~37m on a
                     * 6% ramp while ACC needs ~47m. Allow a capped slope term
                     * (2.2 + 2.0m max); 4.2m still separates 4.5m garage decks. */
                    if (!pf_same_elevation_layer_along(g.obs_z[i], g.ego_z, phys_along)) continue;
                    planning_coord::Projection obs_projection;
                    double along;
                    double lat;
                    if (has_ego_projection &&
                        project_to_ref(g.obs_x[i], g.obs_y[i], obs_projection)) {
                        if (!projection_near_road(
                                g.obs_x[i], g.obs_y[i], obs_projection,
                                lc, lw) ||
                            obs_projection.d <= band_min ||
                            obs_projection.d >= band_max) {
                            continue;
                        }
                        along = obs_projection.s - ego_projection.s;
                        lat = std::fabs(obs_projection.d - current_lane_d);
                    } else {
                        along = phys_along;
                        lat = std::fabs(-rx * fwd_y + ry * fwd_x);
                    }
                    const bool is_latched_lead =
                        g.lead_latch_id != 0 && g.obs_id[i] == g.lead_latch_id;
                    if (lat > (is_latched_lead ? lead_latch_lat_tol
                                               : lead_lat_tol)) {
                        continue;
                    }
                    if (!behavior_gap::is_valid_forward_lead(along, phys_along)) {
                        continue;
                    }
                    if (is_latched_lead) lead_latch_seen = true;
                    if (along < best_gap) {
                        best_gap = along;
                        /* 沿车头方向的投影速度（2026-08-04 返程撞车修复）：
                         * obs_vx 是世界系 vx（fusion/perception 回调按
                         * ego heading 从车体系旋转而来）—— 返程（heading≈π）
                         * 同向前车世界 vx=−12 → follow 目标 = 负 + k·gap_err
                         * → clamp 0 → 对 12m/s 正常前车刹停到 0（实测
                         * 停在路中被编舞回收的 NPC 撞上，14:16:33）。
                         * 投影到车头方向后同向前车恒为正（远离），前进/返程
                         * 统一正确；对向车为负 → follow 目标 0 刹停 ✓。 */
                        lead_speed = g.obs_vx[i] * fwd_x + g.obs_vy[i] * fwd_y;
                        lead_id = g.obs_id[i];
                    }
                }
            }

            /* 锁存维护：本帧认到的前车成为/续期锁存；锁存车已不在
             * 前方宽容差内（被超/切出/丢失）则释放，防陈旧 id 误锁。 */
            if (best_gap < 1e8 && lead_id != 0) {
                g.lead_latch_id = lead_id;
            } else if (!lead_latch_seen) {
                g.lead_latch_id = 0;
            }

            /* ── ACC 期望间距 + CTG 跟车目标速度 ──
             * 在 blocked 判定之前算，因为 blocked 现在以 desired_gap 为尺度，
             * 不再用裸 80m 魔法数。 */
            double desired_gap = g.acc_standoff + g.acc_time_headway * g.ego_v;
            double follow_speed = lead_speed;
            /* 跟车只在感知量程内生效（2026-08-04 返程速度退化修复）：旧逻辑
             * 对任意 best_gap 都跟车——掉头后感知跟踪错乱产生 1.8km 外的
             * 幻影"前车"（位置以 100m/s 瞬移，实测返程 x≈1033 幽灵），
             * ACC 追着它把巡航压到 15.2 m/s，目标速度永远达不到。
             * 真实前车全在传感器量程内（≤100m），200m 上限不影响正常跟车，
             * 只挡幻影。 */
            const double kFollowMaxRange = 200.0;
            if (best_gap < 1e8 && best_gap <= kFollowMaxRange) {
                /* best_gap 是中心距，desired_gap 是保险杠距口径
                 * （评估器 min_forward_gap 同式：along-(ego_len+lead_len)/2）。
                 * 旧实现拿中心距直接比 desired，稳态保险杠距只剩
                 * desired-4.6，低速时离 50% FAIL 线仅 ~1.2m 裕量，
                 * 慢 runner 控制滞后一 dip 即破（nightly cbd 2.38m）。
                 * 名义车长 4.6+4.6，与评估器同参。 */
                const double bumper_gap = best_gap - 4.6;
                double gap_err = bumper_gap - desired_gap;
                if (gap_err >  g.acc_gap_err_clamp) gap_err =  g.acc_gap_err_clamp;
                if (gap_err < -g.acc_gap_err_clamp) gap_err = -g.acc_gap_err_clamp;
                follow_speed = lead_speed + g.acc_k_gap * gap_err;
                if (follow_speed < 0.0) follow_speed = 0.0;
                /* 上限用巡航速度基准 cfg_cruise_speed，不用 g.target_speed ——
                 * 后者在 FOLLOW 中已被降低，用它做上限会死锁：
                 * target_speed 降→follow_speed 被压更低→target_speed 再降→…→0 */
                if (follow_speed > g.cfg_cruise_speed) follow_speed = g.cfg_cruise_speed;
            }

            /* ── 超车判定 ──
             * blocked 的语义是"本车道前方有车影响通行"，用 desired_gap 的倍数
             * 表达而非裸 80m：mult× 时距间距在 12 m/s 下约 desired_gap*mult，
             * 会随车速自动伸缩（高速时更早察觉、低速时不误触发）。 */
            double blocked_range = fmax(g.blocked_range_min, desired_gap * g.blocked_range_mult);
            /* A genuinely stopped lead stays "blocking" out to 80m once the ego
             * is already close enough to be in the stop/re-accelerate cycle.
             * The old range exited FOLLOW at ~40m, ego accelerated back to
             * cruise, re-acquired the same stopped car, and repeated the
             * 2.7→9.0→3.1 m/s cycle every ~2s on the garage ramp.
             * Cap it to <45m: at 70m the normal desired-gap range is still
             * below the lead, so the ego keeps cruising instead of crawling
             * for a closed ETC gate 70m away (the gate only lifts inside 35m,
             * so an early crawl stretches the wait to ~14s). */
            if (lead_speed < 0.5 && best_gap < 45.0)
                blocked_range = fmax(blocked_range, 80.0);
            /* 滞环：已在 FOLLOW 时用 hysteresis× 的退出距离，避免前车在阈值附近
             * 徘徊时 BLOCKED/LOST_LEAD 每帧翻转（实测曾 150ms 一次进出，
             * 跟车律因此从未连续作用）。进入紧、退出松。 */
            bool in_follow = (statem_current(&g.sm) == BEH_ST_FOLLOW);
            bool blocked = (best_gap < (in_follow ? blocked_range * g.follow_hysteresis : blocked_range));
            double rel_speed = g.ego_v - lead_speed;
            if (rel_speed < 0.0) rel_speed = 0.0;
            double min_gap = g.min_overtake_gap_base + rel_speed * g.min_overtake_gap_speed_mult;
            if (min_gap > g.min_overtake_gap_cap) min_gap = g.min_overtake_gap_cap;
            /* 2026-08-04：去掉 !g.on_return —— 返程被静止/慢车堵住时必须
             * 允许借道超车（实测 car14 停在返程车道 25s+ 堵死 ego）。
             * 原抑制是掩盖变道评估方向盲（dx>0 硬编码 + 变道进行中 on_return
             * 强制 COMPLETED）的补丁；方向修正后返程变道评估正确，堵车
             * 超车与去程同权。committed_lane 锁定由下方 on_return 分支
             * 独立处理（几何镜像锁定当前车道），不受放开影响。 */
            /* 静止障碍（lead_speed ≈ 0）必须无条件判为"值得绕行"。
             *
             * 原判据 `blocked && best_gap > min_gap` 对**运动**前车成立
             * （逼近过程 best_gap 从大到小穿过阈值），但对**已停在正前方**的
             * 障碍物是死锁：ego 正常跟停在 desired_gap≈5m（实测 7.2m），
             * 而 min_gap base=25m（+ rel_speed×2，跟停时 ego_v≈0.9）→
             * best_gap 永远 < min_gap → worthwhile 恒 false → 永不评估变道
             * → **永久堵死**（实测 R157 cut-out 场景 stagnation 44.6s、
             * lane_change_count=0）。洞察：车越守规矩停得越近，越永远不绕行。
             *
             * 修法：前车速度低于"确实停住"的阈值时，绕行价值不取决于间距
             * （它已经在挡路，且不会再走），改为恒真，让下游的变道安全评估
             * （目标车道 rear/front gap）去决定可不可行 —— 那是正确的守门人。
             * 运动前车仍走原判据，避免低速跟车时误触发无效变道。 */
            const bool lead_stopped = (lead_speed < g.min_overtake_lead_moving_mps);
            bool worthwhile = (!current_legal) || (blocked && (lead_stopped || (best_gap > min_gap)));

            /* ── D: 行为决策 debug 日志（每 10 帧，复盘跟车/追尾过程） ── */
            if (g.seq % 10 == 0) {
                LOG_INFO("behavior",
                    "[BEH] seq=%u best_gap=%.1f lead_speed=%.1f follow_speed=%.1f "
                    "desired_gap=%.1f blocked=%d worthwhile=%d committed_lane=%d "
                    "target_lane=%d rel_speed=%.1f obs=%d state=%s",
                    g.seq, best_gap, lead_speed, follow_speed,
                    desired_gap, (int)blocked, (int)worthwhile, g.committed_lane_idx,
                    g.target_lane_idx, rel_speed, g.obs_count,
                    beh_state_str(statem_current(&g.sm)));
            }

            /* ── 左右车道评估 ──
             * 关键约束：禁止变道到对向车道！
             *
             * 双向道路以 y=0（道路中心）为界，同向车道的 y 与 ego_y 同号，
             * 对向车道 y 与 ego_y 异号。中国靠右行驶（heading=0 朝 +X）：
             *   - lane 2 (y=-1.75)、lane 3 (y=-5.25)：同向（y<0）
             *   - lane 0 (y=+5.25)、lane 1 (y=+1.75)：对向（y>0），禁止变入
             *
             * 之前只检查 current_idx>0 / current_idx<lc-1，导致 lane 2→lane 1
             * 被判定为合法变道，ego 冲入对向车道逆行。 */
            /* ── 左右车道评估（委托 behavior_gap_eval.h 统一计算前后安全与前车 TTC） ── */
            int adj_idx = -1;
            double adj_speed = g.target_speed;

            behavior_gap::GapEvalConfig gap_cfg;
            gap_cfg.ego_x = g.ego_x;
            gap_cfg.ego_y = g.ego_y;
            gap_cfg.ego_v = g.ego_v;
            gap_cfg.ego_heading = g.ego_heading;
            gap_cfg.ego_lane_d = ego_lane_d;
            gap_cfg.target_speed = g.target_speed;
            gap_cfg.min_gap = min_gap;
            gap_cfg.lc_gap_mult = g.lc_gap_mult;
            gap_cfg.rear_safe_min_m = g.rear_safe_min_m;
            gap_cfg.rear_safe_time_s = g.rear_safe_time_s;
            gap_cfg.lat_tol = lw * 0.5 + g.same_lane_tol_offset;
            gap_cfg.ego_z = g.ego_z;
            gap_cfg.obs_z = g.obs_z;
            gap_cfg.road_half_w = lc * lw * 0.5;
            const bool oneway_band = side_offset < -0.01;
            gap_cfg.road_d_min = oneway_band
                ? side_offset + 0.05 : -lc * lw * 0.5 + 0.05;
            gap_cfg.road_d_max = oneway_band
                ? -0.05 : lc * lw * 0.5 - 0.05;

            auto project_obs_d = [&](double ox, double oy, double& out_d) -> bool {
                planning_coord::Projection obs_projection;
                if (project_to_ref(ox, oy, obs_projection) &&
                    projection_near_road(ox, oy, obs_projection, lc, lw) &&
                    obs_projection.d > gap_cfg.road_d_min &&
                    obs_projection.d < gap_cfg.road_d_max) {
                    out_d = obs_projection.d;
                    return true;
                }
                return false;
            };

            behavior_gap::LaneGapResult left_res;
            if (current_idx > 0) {
                int tl = current_idx - 1;
                double tl_y = planning_coord::lane_center_d(tl, lc, lw, side_offset) - lat_shift;
                bool same_side = road_oneway || (tl >= legal_first && tl <= legal_last);
                left_res = behavior_gap::evaluate_target_lane_gap(
                    gap_cfg, tl_y, same_side, has_ego_projection,
                    g.obs_x, g.obs_y, g.obs_vx, g.obs_vy, g.obs_count, project_obs_d);
            }

            behavior_gap::LaneGapResult right_res;
            if (current_idx < lc - 1) {
                int tl = current_idx + 1;
                double tl_y = planning_coord::lane_center_d(tl, lc, lw, side_offset) - lat_shift;
                bool same_side = road_oneway || (tl >= legal_first && tl <= legal_last);
                right_res = behavior_gap::evaluate_target_lane_gap(
                    gap_cfg, tl_y, same_side, has_ego_projection,
                    g.obs_x, g.obs_y, g.obs_vx, g.obs_vy, g.obs_count, project_obs_d);
                if (!right_res.ok && same_side && has_ego_projection &&
                    right_res.rear_safe && right_res.front_ttc_safe) {
                    behavior_gap::CorridorConfig ccfg;
                    ccfg.ego_x = g.ego_x;
                    ccfg.ego_y = g.ego_y;
                    ccfg.ego_z = g.ego_z;
                    ccfg.ego_heading = g.ego_heading;
                    /* One-way: lane group spans [side_offset, 0] (negative d).
                     * Two-way: only the ego's own half of the carriageway. */
                    const bool oneway_corr = side_offset < -0.01;
                    ccfg.road_d_min = oneway_corr
                        ? side_offset : (ego_lane_d >= 0.0 ? 0.0 : -lc * lw * 0.5);
                    ccfg.road_d_max = oneway_corr
                        ? 0.0 : (ego_lane_d >= 0.0 ? lc * lw * 0.5 : 0.0);
                    ccfg.s_lo = 0.0;
                    ccfg.s_hi = std::fmax(20.0, min_gap);
                    ccfg.target_d = tl_y;
                    ccfg.obs_z = g.obs_z;
                    auto project_sd = [&](double ox, double oy, double& os, double& od) -> bool {
                        planning_coord::Projection op;
                        if (project_to_ref(ox, oy, op) &&
                            projection_near_road(ox, oy, op, lc, lw)) {
                            os = op.s - ego_projection.s;
                            od = op.d;
                            return true;
                        }
                        return false;
                    };
                    auto corr = behavior_gap::evaluate_lateral_corridor(
                        ccfg, g.obs_x, g.obs_y, g.obs_count, project_sd);
                    if (corr.target_passable) {
                        right_res.ok = true;
                        right_res.front_gap = std::fmax(right_res.front_gap, ccfg.s_hi);
                    }
                }
            }

            double left_gap = left_res.front_gap;
            double left_lead_v = left_res.front_speed;
            bool left_rear_safe = left_res.rear_safe;
            bool left_same_side = left_res.same_side;
            double right_gap = right_res.front_gap;
            double right_lead_v = right_res.front_speed;
            bool right_rear_safe = right_res.rear_safe;
            bool right_same_side = right_res.same_side;
            bool left_ok  = left_res.ok;
            bool right_ok = right_res.ok;
            /* 双向路保护：合法半幅按行进方向 Frenet 坐标固定，绝不以世界 y
             * 或 on_return 再次翻转。掉头若短暂落在错误半幅，只允许恢复到
             * 最近合法车道，不参与常规 gap 竞选。 */
            if (!road_oneway) {
                if (current_idx - 1 < legal_first || current_idx - 1 > legal_last) {
                    left_ok = false;
                }
                if (current_idx + 1 < legal_first || current_idx + 1 > legal_last) {
                    right_ok = false;
                }
                /* 错误半幅恢复只准朝最近合法车道移动，不参与常规 gap 竞选。 */
                if (!current_legal) {
                    left_ok = current_idx > legal_last;
                    right_ok = current_idx < legal_first;
                    left_gap = right_gap = 1e9;
                    left_rear_safe = right_rear_safe = true;
                }
            }
            bool left_turn_ahead = false;
            bool right_turn_ahead = false;

            /* 导航路线目标：只在本路段有效（road/geometry 的 road_id），
             * 掉头返程/泊车不接管。每次只走相邻一条，完成后再下一帧继续。
             * 必须在 turn-ahead / accel-lane 之类启发式**之前**算出来：
             * 路线目标是硬约束，任何启发式都不得把它需要的方向禁掉
             * （2026-12 实测：高架出口引导变道需要右移 4→7，前方匝道
             * 起始左弯被 turn-ahead 判成「左转路口」→ right_ok=false，
             * 车被困 lane4，到匝道口被参考线硬拽出路面）。 */
            const int route_goal_lane =
                (g.route_lane_goal >= 0 &&
                 (g.route_lane_goal_road < 0 || road_id < 0 ||
                  g.route_lane_goal_road == road_id))
                    ? g.route_lane_goal : -1;
            const bool route_holding =
                route_goal_lane >= 0 && route_goal_lane == current_idx;
            const bool route_needs_right =
                route_goal_lane >= 0 && route_goal_lane > current_idx;
            const bool route_needs_left =
                route_goal_lane >= 0 && route_goal_lane < current_idx;
            /* 某次相邻变道是否朝路线目标走（已在目标道时任何移动都算远离）。 */
            const auto toward_route = [&](int target_lane) {
                return route_goal_lane < 0 ||
                       std::abs(target_lane - route_goal_lane) <
                       std::abs(current_idx - route_goal_lane);
            };

            {
                planning_coord::Projection ep;
                int turn_dir = 0;
                if (current_legal && project_to_ref(g.ego_x, g.ego_y, ep)) {
                    turn_dir = traffic_light_detect_turn_ahead(
                        g.ref_x, g.ref_y, g.ref_s, g.ref_count, ep.s, 6.0, 180.0);
                }
                if (current_legal &&
                    (turn_dir > 0 ||
                     traffic_light_has_left_arrow_ahead(&g.tl_cache, g.ego_x, g.ego_y, g.ego_heading, 180.0))) {
                    /* 接近左转路口（参考线转向或左转箭头灯拓扑）时禁止向右变道驶离左转车道；
                     * 但导航路线要求靠右（出口预定位）时路线优先，不许把车锁死在左车道。 */
                    left_turn_ahead = true;
                    if (!route_needs_right) right_ok = false;
                } else if (current_legal && turn_dir < 0) {
                    /* 接近右转路口时禁止向左变道驶离右转车道 */
                    right_turn_ahead = true;
                    if (!route_needs_left) left_ok = false;
                }
            }

            /* 门输入新鲜度（monotonic 墙钟）：geometry 名义 0.5s 重发、
             * ref_path 名义 60Hz，阈值取 4 倍/60 倍周期容忍负载拉伸；
             * 超龄即未知，启发式外移/归位 fail-closed。显式 lane_drop
             * 并线仍用最后已知拓扑（生产者死亡时并线比不并安全），
             * 不在此列。 */
            const uint64_t now_wall_us = clock_now_monotonic_wall_us();
            const bool geometry_fresh =
                g.geometry_last_wall_us != 0 &&
                g.geometry_last_wall_us <= now_wall_us &&
                now_wall_us - g.geometry_last_wall_us <= 2000000ULL;
            const bool topology_known = geometry_fresh &&
                g.geometry_has_topology;
            const bool ref_fresh =
                g.ref_last_wall_us != 0 &&
                g.ref_last_wall_us <= now_wall_us &&
                now_wall_us - g.ref_last_wall_us <= 1000000ULL;
            /* 拓扑可信单源判定（accel_lane_policy.h assess_topology）：
             * accel/adj/dbg 共用同一结论。upcoming>=own 契约外
             * 形态 trusted=false，三处一致 fail-closed（R3 时
             * accel 钳、adj 放、dbg 报 known）。dbg 字段语义随之
             * 收窄为「可信」而非仅「新鲜且字段齐」；计数定义未变，
             * gate_schema 保持 2。显式 lane_drop 并线仍用最后已知
             * 拓扑（下方 max_legal_after_drop），不在此列。 */
            const flowengine::TopologyAssessment topo =
                flowengine::assess_topology(
                    topology_known, g.upcoming_own_lanes,
                    g.dist_to_lane_drop_m, legal_first, legal_last);
            g.dbg_topology_known = topo.trusted;
            g.dbg_ref_fresh = ref_fresh;

            /* 显式 lane_drop 并线用最后已知拓扑（值域已在解析层
             * 验过、损坏帧不覆盖旧值；geometry 超龄仍用旧值是
             * 明说取舍：生产者死亡时并线比不并安全）。upcoming=0
             * 表示无幸存车道（R5）：max_legal=legal_first-1，
             * 当前车道必在消失集、120m 内触发并线且禁右移，
             * 旧口径 >0 条件把该形态排除、显式并线不触发。 */
            const int max_legal_after_drop = (g.upcoming_own_lanes >= 0)
                ? std::min(legal_last, legal_first + g.upcoming_own_lanes - 1)
                : legal_last;
            const bool lane_drop_ahead = (g.upcoming_own_lanes >= 0) &&
                (g.dist_to_lane_drop_m >= 0.0) &&
                (g.dist_to_lane_drop_m <= 120.0);

            const behavior_route_goal::Decision route_step =
                behavior_route_goal::next_lane(
                    current_idx, route_goal_lane, lc,
                    road_oneway != 0, g.on_return != 0,
                    /* 泊车仲裁在 planning 的 active_scenario 守卫里；这里若用
                     * has_parking_destination（只要配置了终点就为 1）会把整段
                     * 城市/高架路线的出口变道也一起禁掉。 */
                    false);
            const bool route_wants_right =
                route_step.trigger && route_step.lane > current_idx;

            const bool lane_drop_merge_needed =
                current_legal && lane_drop_ahead &&
                (current_idx > max_legal_after_drop) &&
                !route_holding && !route_needs_right;
            if (lane_drop_ahead && (current_idx + 1) > max_legal_after_drop &&
                !route_holding && !route_needs_right) {
                /* 接近前方本向车道缩减区时禁止向右变道驶入即将消失的外侧车道 */
                right_ok = false;
            }

            const bool left_turn_merge_needed =
                current_legal && left_turn_ahead && !route_holding &&
                !route_needs_right && (current_idx > legal_first);
            flowengine::AccelLaneInput accel_in;
            accel_in.lane_count = lc;
            accel_in.oneway = road_oneway != 0;
            accel_in.current_idx = current_idx;
            accel_in.speed_mps = g.ego_v;
            accel_in.cruise_mps = g.cfg_cruise_speed;
            /* Inward is always the lower lane index in the travel-direction
             * reference frame (ref_path is reversed on the return leg). */
            accel_in.inner_lane_empty = left_gap >= 1e8;
            accel_in.inner_lead_mps = left_lead_v;
            accel_in.carriageway_stop_ahead = carriageway_ahead_stop_light();
            accel_in.cooldown_active = g.cooldown > 0.0;
            /* 缩减拓扑喂给 accel 策略：250m 禁区内禁 holding 外移；
             * 拓扑未知（geometry 缺失/超龄）同样禁外移 */
            accel_in.topology_known = topo.trusted;
            accel_in.upcoming_own_lanes = g.upcoming_own_lanes;
            accel_in.dist_to_lane_drop_m = g.dist_to_lane_drop_m;
            const flowengine::AccelLaneDecision accel =
                flowengine::decide_accel_lane(accel_in);
            /* 出弯边沿：turn-ahead true->false 起 3s（sim 时钟域）禁
             * 归位。检测在 fillet 内提前释放，冷却覆盖剩余转弯+出弯
             * 稳定期。 */
            {
                const bool turn_ahead_now = left_turn_ahead || right_turn_ahead;
                if (g.prev_turn_ahead && !turn_ahead_now) {
                    g.has_turn_end = true;
                    g.turn_end_sim_us = clock_now_us();
                }
                g.prev_turn_ahead = turn_ahead_now;
            }
            const double sec_since_turn_end = !g.has_turn_end
                ? 1e9
                : (clock_now_us() >= g.turn_end_sim_us
                       ? (double)(clock_now_us() - g.turn_end_sim_us) / 1e6
                       : 0.0);
            flowengine::MergeBackInput merge_back_in;
            merge_back_in.inputs_fresh = ref_fresh;
            merge_back_in.left_turn_ahead = left_turn_ahead;
            merge_back_in.right_turn_ahead = right_turn_ahead;
            merge_back_in.ahead_kappa = g.ahead_kappa_strict;
            merge_back_in.sec_since_turn_end = sec_since_turn_end;
            const flowengine::MergeBackBlock merge_back_block =
                flowengine::merge_back_block(merge_back_in);
            g.dbg_left_turn_ahead = left_turn_ahead;
            g.dbg_right_turn_ahead = right_turn_ahead;
            g.dbg_merge_back_block = (int)merge_back_block;
            g.dbg_accel_drop_zone = accel.drop_zone;
            g.dbg_turn_end_cooldown_s =
                sec_since_turn_end >= flowengine::kMergeBackTurnEndCooldownS
                    ? 0.0
                    : flowengine::kMergeBackTurnEndCooldownS -
                          sec_since_turn_end;
            /* 门归因计数（gate_schema=2）：只数候选帧。旧口径每帧
             * 记账，allowed 含已在内侧道/单向路/变道中/cooldown
             * 等根本没 contemplated 归位的帧，分布分母虚高、归因
             * 失真。候选 = 归位分支除门本身外的全部前置条件
             * （CRUISE、双向、非返程、左道可用且朝路线、非内侧道、
             * cooldown 结束、无红灯、左道 gap 够、accel 未接管）；
             * 被更高优先级分支（blocked/overtake）抢占的帧仍计
             * 候选——门在那一帧确实评估过，口径明说。accel 两计数
             * 只数 holding 帧（merge_inward 帧禁区与它无关）。 */
            const bool merge_back_candidate =
                statem_current(&g.sm) == BEH_ST_CRUISE &&
                current_legal && !accel.active && !road_oneway &&
                !g.on_return && left_ok &&
                toward_route(current_idx - 1) &&
                current_idx > legal_first && g.cooldown <= 0.0 &&
                !carriageway_ahead_stop_light() &&
                (left_gap >= 1e8 ||
                 left_lead_v >= g.cfg_cruise_speed * 0.7);
            if (merge_back_candidate &&
                (int)merge_back_block >= 0 && (int)merge_back_block < 5) {
                g.cnt_merge_back_candidate++;
                g.cnt_merge_back_block[(int)merge_back_block]++;
            }
            if (accel.holding && accel.drop_zone) g.cnt_accel_drop_zone++;
            if (accel.holding && accel.topology_unknown)
                g.cnt_topology_unknown++;
            if (g.seq > 0 && g.seq % 200 == 0) {
                LOG_INFO("behavior",
                         "[GATE] merge_back candidate=%llu allowed=%llu turn=%llu kappa=%llu "
                         "cooldown=%llu stale=%llu accel_drop_zone=%llu "
                         "topology_unknown=%llu adj_outward_blocked=%llu "
                         "topology_invalid=%llu",
                         (unsigned long long)g.cnt_merge_back_candidate,
                         (unsigned long long)g.cnt_merge_back_block[0],
                         (unsigned long long)g.cnt_merge_back_block[1],
                         (unsigned long long)g.cnt_merge_back_block[2],
                         (unsigned long long)g.cnt_merge_back_block[3],
                         (unsigned long long)g.cnt_merge_back_block[4],
                         (unsigned long long)g.cnt_accel_drop_zone,
                         (unsigned long long)g.cnt_topology_unknown,
                         (unsigned long long)g.cnt_adj_outward_blocked,
                         (unsigned long long)g.cnt_topology_invalid);
            }
            const bool right_turn_merge_needed =
                current_legal && right_turn_ahead && !route_holding &&
                !route_needs_left && (current_idx < legal_last);

            if (left_ok && right_ok) {
                adj_idx = (left_gap >= right_gap) ? current_idx - 1 : current_idx + 1;
                adj_speed = (left_gap >= right_gap) ? left_lead_v : right_lead_v;
            } else if (left_ok) {
                adj_idx = current_idx - 1;
                adj_speed = left_lead_v;
            } else if (right_ok) {
                adj_idx = current_idx + 1;
                adj_speed = right_lead_v;
            }
            /* 超车外移与 accel holding 同一拓扑禁区：旧口径 right_ok
             * 防线只在 dist<=120m 生效，120-300m 窗口 adj 超车仍可
             * 驶入已知将消失的车道；拓扑未知时同样禁启发式外移。
             * 只钳 adj 竞选，不动 right_ok——显式右转并线/路线靠右
             * 不受此门影响（路线例外与 lane_drop 防线一致）。 */
            {
                /* 与 accel 同一 assessment：upcoming>=own 契约外
                 * 时 adj 外移同样禁（旧口径 drop_in_lookahead
                 * 要求 upcoming<own，该形态被判无缩减放行）。 */
                const bool adj_outward_forbidden = current_legal &&
                    !route_holding && !route_needs_right &&
                    flowengine::adj_outward_forbidden_by_topology(
                        topo, current_idx, g.dist_to_lane_drop_m);
                if (adj_idx == current_idx + 1 && adj_outward_forbidden) {
                    g.cnt_adj_outward_blocked++;
                    if (left_ok) {
                        adj_idx = current_idx - 1;
                        adj_speed = left_lead_v;
                    } else {
                        adj_idx = -1;
                    }
                }
            }
            /* 邻道不比本车道强就没必要变道：两侧都停着车时切过去只是
             * 换一条队尾，反而用一次饱和转向换 0 收益。要求目标道前车
             * 更快，或前方空当至少多出一个车身级安全余量。 */
            const double adj_gap = (adj_idx == current_idx - 1) ? left_gap : right_gap;
            const bool adj_better =
                (adj_idx >= 0) &&
                ((adj_speed > lead_speed + 0.5) ||
                 (adj_gap > best_gap + 10.0));
            /* 路线目标存在时，不允许被动超车把车带离目标车道（例如出口在右、
             * 却为了超前车向左并线）。目标道不安全时宁可跟车等待。 */
            const bool adj_toward_route = (adj_idx < 0) || toward_route(adj_idx);

            /* ── 事件计算与状态转移 ──
             * 基于当前条件计算该发什么事件给状态机。
             * 转移规则由 BEH_TRANSITIONS 表 + beh_guard 决定。 */
            EventId ev = SM_EVENT_NONE;
            char reason[128] = "";
            double old_timer = g.state_timer;
            int new_target_lane = g.target_lane_idx;
            double new_target_speed = g.target_speed;
            uint32_t new_follow_id = g.follow_obs_id;

            {
                StateId cur = statem_current(&g.sm);
                /* 内侧道（掉头必须从内侧道发起）与 at_inner_lane：掉头触发块、
                 * CRUISE/FOLLOW/变道分支都要用，故声明在外层决策块（覆盖全部
                 * 分支），不能在 if(cur!=U_TURN) 内声明（作用域覆盖不到下方
                 * CRUISE/FOLLOW/LEFT_CHANGE/RIGHT_CHANGE 分支）。 */
                /* 内侧道：掉头必须从内侧道发起。双向路内侧=本向前进半幅的最内道
                 * （lc/2）；单向路无对向半幅，最内侧真实车道为 idx0。 */
                const int inner_lane = road_oneway ? 0 : (lc / 2);
                const bool at_inner_lane = (current_idx == inner_lane);
                /* ── 掉头触发（优先级最高：路端是硬约束，任何状态生效）──
                 * 前进 trip：ego_x 接近 ref_path 终点 → 掉头到对向车道
                 * 返程 trip：ego_x 接近路起点（x≈0）→ 掉头回前进车道
                 * 旧实现只在 CRUISE 检测：前车堵在路端 → FOLLOW blocked
                 * 卡死永不掉头（2026-08-03 实测撞"墙"）。FOLLOW/STOP/YIELD
                 * 转移已补（见转移表）。速度门槛：>8m/s 先减速再触发，
                 * 避免 64 点轨迹被 Phase 1 刹车截断。 */
                bool uturn_trigger = false;
                /* 掉头减速区激活（2026-08-04）：approach 减速期间抑制 CRUISE
                 * 决策（变道/跟车/恢复巡航），否则 CRUISE 块每帧把 approach
                 * 的 5 m/s 目标覆盖回 20 → 减速形同虚设，实测减速全靠 Frenet
                 * 近距刹停，v=5 恰在障碍前 10m 才达到 → 被迫 Phase 0 倒车。 */
                bool uturn_approach_active = false;
                /* 掉头自然减速目标（2026-08-07 Fix B）：按制动距离自洽，远处
                 * 保持巡航，临近触发点才平滑降到 uturn_max_trigger_speed。
                 * 替代旧实现"进入 360m 减速区就全程封顶 5 m/s"的硬限速。 */
                double uturn_natural_target = 0.0;
                /* 掉头触发逻辑整体基于世界 +x 轴坐标（road_end_x / ego_x /
                 * uturn_ref_x），仅对 E-W 主路（straight_road 掉头场景）成立。
                 * N-S / 网格 / OSM 路上 road_end_x≈ego_x → 起步即误判"在路端"
                 * → 起点触发 U_TURN 逆行（2026-08 网格地图实测：启动即掉头 +
                 * navigation forward/return 振荡）。用 flowsim 参考路径主导方向
                 * 判定：|Δx|>|Δy|（E-W 主导）才启用掉头触发逻辑。 */
                const bool route_ew = (g.ref_count >= 2) &&
                    std::fabs(g.ref_x[g.ref_count - 1] - g.ref_x[0]) >
                    std::fabs(g.ref_y[g.ref_count - 1] - g.ref_y[0]);
                if (g.enable_uturn && cur != BEH_ST_U_TURN && route_ew &&
                    !g.has_parking_destination) {
                    behavior_uturn::UturnApproachInput in;
                    in.ego_x = g.ego_x;
                    in.ego_y = g.ego_y;
                    in.ego_v = g.ego_v;
                    in.road_end_x = g.road_end_x;
                    in.ref_path_end_x = g.ref_path_end_x;
                    in.uturn_approach_dist_m = g.uturn_approach_dist_m;
                    in.uturn_max_trigger_speed = g.uturn_max_trigger_speed;
                    in.cfg_cruise_speed = g.cfg_cruise_speed;
                    in.uturn_cooldown = g.uturn_cooldown;
                    in.on_return = g.on_return;
                    in.at_inner_lane = at_inner_lane;
                    in.obs_x = g.obs_x;
                    in.obs_vx = g.obs_vx;
                    in.obs_vy = g.obs_vy;
                    in.obs_count = g.obs_count;
                    in.raw_obs_x = g.raw_obs_x;
                    in.raw_obs_vx = g.raw_obs_vx;
                    in.raw_obs_vy = g.raw_obs_vy;
                    in.raw_obs_count = g.raw_obs_count;
                    in.cz_x = g.cz_x;
                    in.cz_y = g.cz_y;
                    in.cz_len = g.cz_len;
                    in.cz_wid = g.cz_wid;
                    in.cz_count = g.cz_count;
                    in.ego_z = g.ego_z;
                    in.obs_z = g.obs_z;
                    in.raw_obs_z = g.raw_obs_z;

                    const auto dec = behavior_uturn::evaluate_uturn_approach(in);
                    uturn_trigger = dec.trigger;
                    uturn_approach_active = dec.approach_active;
                    uturn_natural_target = dec.natural_target_speed;
                    if (dec.override_lane_and_speed) {
                        new_target_lane = dec.target_lane;
                        new_target_speed = dec.target_speed;
                        snprintf(reason, sizeof(reason), "%s", dec.reason);
                    }
                }
                /* 停止线距离（沿 ego 航向，横向在车道带内）。0 条线时保持 1e9，
                 * 既有场景行为零变化。 */
                double stop_dist = 1e9;
                int stop_idx = -1;
                if (g.stop_line_count > 0) {
                    const double sch = std::cos(g.ego_heading);
                    const double ssh = std::sin(g.ego_heading);
                    for (int si = 0; si < g.stop_line_count; ++si) {
                        /* 已让行完成的线不再触发（否则 CRUISE 第一帧又 STOP，
                         * 状态机在 STOP/CRUISE 间抖动、车永久卡在线上）。 */
                        if (std::hypot(g.stop_x[si] - g.stop_line_done_x,
                                       g.stop_y[si] - g.stop_line_done_y) < 0.5) continue;
                        const double rx = g.stop_x[si] - g.ego_x;
                        const double ry = g.stop_y[si] - g.ego_y;
                        const double along = rx * sch + ry * ssh;
                        const double lat = -rx * ssh + ry * sch;
                        if (along < -1.5 || along > 45.0) continue;
                        if (std::fabs(lat) > lw * 0.5 + 1.0) continue;
                        if (along < stop_dist) { stop_dist = along; stop_idx = si; }
                    }
                }
                if (uturn_trigger) {
                    ev = BEH_EV_UTURN_TRIGGER;
                    new_target_lane = -1;
                    new_target_speed = g.cfg_cruise_speed;
                    /* 记录进入方向：二次掉头（返程掉头）的完成判定目标
                     * 是 h≈0 而非 h≈π，必须用进入时的 on_return 快照。 */
                    g.uturn_entry_on_return = g.on_return;
                    snprintf(reason, sizeof(reason),
                             "uturn trigger: ego_x=%.1f ref_end=%.1f on_return=%d → U_TURN",
                             g.ego_x, g.ref_path_end_x, g.on_return);
                } else if (cur == BEH_ST_STOP) {
                    /* 停止线让行：目标速度 0。进入时锁存停止线坐标，停稳（<0.6m/s）
                     * 且距线 <6m 时累计 2s 保持；保持完成/超时 → STOP_DONE → CRUISE。
                     * 用锁存坐标而非"最近线"：车可能停在线上或略过线，最近线会消失。 */
                    new_target_lane = -1;
                    new_target_speed = 0.0;
                    double hold_d = 1e9;
                    if (g.stop_line_active) {
                        hold_d = std::hypot(g.stop_line_hold_x - g.ego_x,
                                            g.stop_line_hold_y - g.ego_y);
                    }
                    if (g.ego_v < 0.6 && hold_d < 6.0) {
                        g.stop_hold_s += 0.05;
                    } else if (hold_d >= 6.0) {
                        g.stop_hold_s = 0.0;
                    }
                    if (g.stop_hold_s >= 2.0 || g.state_timer > 10.0) {
                        ev = BEH_EV_STOP_DONE;
                        snprintf(reason, sizeof(reason),
                                 "stop line hold %.1fs done -> CRUISE", g.stop_hold_s);
                        g.stop_hold_s = 0.0;
                        g.stop_line_active = 0;
                        g.stop_line_done_x = g.stop_line_hold_x;
                        g.stop_line_done_y = g.stop_line_hold_y;
                        new_target_speed = g.cfg_cruise_speed;
                    } else {
                        snprintf(reason, sizeof(reason),
                                 "stop line hold %.1fs (dist %.1fm) -> STOP",
                                 g.stop_hold_s, hold_d);
                    }
                } else if ((cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW) &&
                           stop_dist < 18.0) {
                    ev = BEH_EV_STOP_LINE;
                    new_target_lane = -1;
                    new_target_speed = 0.0;
                    g.stop_hold_s = 0.0;
                    if (stop_idx >= 0) {
                        g.stop_line_hold_x = g.stop_x[stop_idx];
                        g.stop_line_hold_y = g.stop_y[stop_idx];
                        g.stop_line_active = 1;
                    }
                    snprintf(reason, sizeof(reason),
                             "stop line ahead %.1fm -> STOP", stop_dist);
                } else if (!current_legal &&
                           (cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW)) {
                    const int recovery_lane = current_idx > legal_last
                                                ? legal_last : legal_first;
                    ev = recovery_lane < current_idx
                           ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                    new_target_lane = recovery_lane;
                    new_target_speed = std::min(g.cfg_cruise_speed,
                                                std::max(3.0, g.ego_v));
                    new_follow_id = 0;
                    snprintf(reason, sizeof(reason),
                             "wrong carriageway lane%d on_return=%d → recover lane%d",
                             current_idx, g.on_return, recovery_lane);
                } else if (lane_drop_merge_needed && !uturn_approach_active &&
                           (left_ok || (left_same_side && left_rear_safe &&
                                        left_res.front_ttc_safe &&
                                        left_gap > fmax(25.0, g.ego_v * 1.5) &&
                                        g.dist_to_lane_drop_m < 80.0)) &&
                           (cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW)) {
                    /* 前方路段发生本向车道缩减：在进入窄路前尽早向内侧车道有序并线，
                     * 避免跨越道路接缝时发生整车宽级的横向阶跃与持续骑线。 */
                    ev = BEH_EV_OVERTAKE_LEFT;
                    new_target_lane = current_idx - 1;
                    new_target_speed = (left_gap >= 1e8)
                        ? g.cfg_cruise_speed
                        : std::min(g.cfg_cruise_speed, std::max(left_lead_v, g.ego_v));
                    new_follow_id = 0;
                    snprintf(reason, sizeof(reason),
                             "lane drop ahead (%.1fm, own=%d): merge lane%d -> lane%d",
                             g.dist_to_lane_drop_m, g.upcoming_own_lanes,
                             current_idx, current_idx - 1);
                } else if (left_turn_merge_needed && !uturn_approach_active && left_ok &&
                           (!carriageway_ahead_stop_light() || g.ego_v >= 1.5) &&
                           (cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW)) {
                    /* 接近左转路口且当前在外侧直行车道：提前向左并入最内侧左转车道 */
                    ev = BEH_EV_OVERTAKE_LEFT;
                    new_target_lane = current_idx - 1;
                    new_target_speed = (left_gap >= 1e8)
                        ? g.cfg_cruise_speed
                        : std::min(g.cfg_cruise_speed, std::max(left_lead_v, g.ego_v));
                    new_follow_id = 0;
                    snprintf(reason, sizeof(reason),
                             "left turn ahead: merge lane%d -> lane%d",
                             current_idx, current_idx - 1);
                } else if (right_turn_merge_needed && !uturn_approach_active && right_ok &&
                           (!carriageway_ahead_stop_light() || g.ego_v >= 1.5) &&
                           (cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW)) {
                    /* 接近右转路口且当前在内侧车道：提前向右并入最外侧右转车道 */
                    ev = BEH_EV_OVERTAKE_RIGHT;
                    new_target_lane = current_idx + 1;
                    new_target_speed = (right_gap >= 1e8)
                        ? g.cfg_cruise_speed
                        : std::min(g.cfg_cruise_speed, std::max(right_lead_v, g.ego_v));
                    new_follow_id = 0;
                    snprintf(reason, sizeof(reason),
                             "right turn ahead: merge lane%d -> lane%d",
                             current_idx, current_idx + 1);
                } else if (route_step.trigger && !uturn_approach_active &&
                           (route_wants_right
                                ? (right_ok && right_rear_safe && right_res.front_ttc_safe)
                                : (left_ok && left_rear_safe && left_res.front_ttc_safe)) &&
                           (cur == BEH_ST_CRUISE || cur == BEH_ST_FOLLOW)) {
                    /* 导航路线要求的车道（出口前靠右/汇入后靠左）：由 behavior
                     * 发起，走既有 RIGHT/LEFT_CHANGE 状态与安全复检。每次只走
                     * 一条，完成后下一帧继续，避免一次跨 3 条车道。 */
                    const double route_gap = route_wants_right ? right_gap : left_gap;
                    const double route_lead_v = route_wants_right ? right_lead_v : left_lead_v;
                    ev = route_wants_right ? BEH_EV_OVERTAKE_RIGHT : BEH_EV_OVERTAKE_LEFT;
                    new_target_lane = route_step.lane;
                    new_target_speed = (route_gap >= 1e8)
                        ? g.cfg_cruise_speed
                        : std::min(g.cfg_cruise_speed, std::max(route_lead_v, g.ego_v));
                    new_follow_id = 0;
                    snprintf(reason, sizeof(reason),
                             "route lane goal %d: lane%d -> lane%d (gap=%.1f safe=%d)",
                             route_goal_lane, current_idx, route_step.lane, route_gap,
                             route_wants_right ? (right_ok && right_rear_safe)
                                               : (left_ok && left_rear_safe));
                } else if (cur == BEH_ST_CRUISE) {
                    if (uturn_approach_active) {
                        if (!at_inner_lane) {
                            /* 掉头 approach 区且在外侧道：先并回内侧道再掉头
                             * （掉头必须从内侧道发起）。归位变道与掉头减速同时
                             * 进行，触发由 at_inner_lane 条件保证只在归位完成后
                             * 发生。2026-08-07：旧实现在 approach 区一律抑制
                             * 归位/变道 → 外侧道逼近施工触发掉头 → 角点越界 +
                             * 前向空间不足 → 撞施工。
                             * 变道前必须确认目标车道安全（left_ok/right_ok），
                             * 避免直接切入相邻车道慢车发生碰撞。 */
                            const bool can_merge = (inner_lane < current_idx) ? left_ok : right_ok;
                            if (can_merge) {
                                ev = (inner_lane < current_idx)
                                         ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                                new_target_lane = inner_lane;
                                new_target_speed = uturn_natural_target;
                                snprintf(reason, sizeof(reason),
                                         "uturn approach: merge lane%d -> lane%d while decel %.1f m/s (x=%.1f)",
                                         current_idx, inner_lane, uturn_natural_target, g.ego_x);
                            } else {
                                new_target_speed = uturn_natural_target;
                                snprintf(reason, sizeof(reason),
                                         "uturn approach: wait safe gap to merge lane%d -> lane%d while decel %.1f m/s (x=%.1f)",
                                         current_idx, inner_lane, uturn_natural_target, g.ego_x);
                            }
                        } else {
                            /* 掉头减速区（已在内侧道）：抑制变道/超车/归位决策，
                             * 只保持自然减速目标（掉头在即，变道无意义） */
                            new_target_speed = uturn_natural_target;
                            snprintf(reason, sizeof(reason),
                                     "uturn approach active: hold %.1f m/s (x=%.1f)",
                                     g.uturn_max_trigger_speed, g.ego_x);
                        }
                    } else if (worthwhile && adj_idx >= 0 && adj_better &&
                        adj_toward_route &&
                        !carriageway_ahead_stop_light()) {
                        ev = (adj_idx < current_idx) ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                        new_target_lane = adj_idx;
                        new_target_speed = std::min(
                            flowengine::command_cap_mps(
                                g.posted_speed_mps > 0.5 ? g.posted_speed_mps : g.cfg_cruise_speed,
                                true, g.speed_camera != 0, 0.0),
                            g.curve_speed_cap);
                        snprintf(reason, sizeof(reason),
                                 "blocked gap=%.1f lead=%.1fm/s → %s lane%d (left_gap=%.1f left_safe=%d right_gap=%.1f right_safe=%d)",
                                 best_gap, lead_speed,
                                 (ev == BEH_EV_OVERTAKE_LEFT) ? "LEFT_CHANGE" : "RIGHT_CHANGE",
                                 adj_idx, left_gap, left_rear_safe, right_gap, right_rear_safe);
                    } else if (g.trav_valid && (t_start - g.trav_last_us < 1000000ULL) &&
                               g.trav_blocked && g.trav_nearest_obs_x > 0.0 &&
                               g.trav_nearest_obs_x < 25.0 && adj_idx >= 0 &&
                               adj_toward_route &&
                               g.cooldown <= 0.0 && !carriageway_ahead_stop_light()) {
                        ev = (adj_idx < current_idx) ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                        new_target_lane = adj_idx;
                        new_target_speed = std::min(
                            flowengine::command_cap_mps(
                                g.posted_speed_mps > 0.5 ? g.posted_speed_mps : g.cfg_cruise_speed,
                                true, g.speed_camera != 0, 0.0),
                            g.curve_speed_cap);
                        snprintf(reason, sizeof(reason),
                                 "traversability blocked (x=%.1fm) → %s lane%d",
                                 g.trav_nearest_obs_x,
                                 (ev == BEH_EV_OVERTAKE_LEFT) ? "LEFT_CHANGE" : "RIGHT_CHANGE",
                                 adj_idx);
                    } else if (blocked) {
                        ev = BEH_EV_BLOCKED;
                        new_target_speed = follow_speed;
                        new_follow_id = lead_id;
                        snprintf(reason, sizeof(reason),
                                 "blocked gap=%.1f/%.1f lead=%.1fm/s → FOLLOW id=%u v=%.1f (no adj lane: left_ok=%d right_ok=%d cooldown=%.1f)",
                                 best_gap, desired_gap, lead_speed, lead_id, follow_speed,
                                 left_ok, right_ok, g.cooldown);
                    } else if (accel.holding) {
                        /* Route the outward move through the same lane-change
                         * event/gates as normal overtaking. This branch used to
                         * only write target_lane_idx, which planning ignores in
                         * CRUISE, so the car never moved. */
                        const bool accel_toward_route =
                            route_goal_lane < 0 ||
                            (std::abs(accel.target_lane - route_goal_lane) <
                             std::abs(current_idx - route_goal_lane));
                        const bool can_change =
                            (accel.target_lane < current_idx)
                                ? (left_ok && left_rear_safe)
                                : (right_ok && right_rear_safe);
                        if (accel.target_lane != current_idx && can_change &&
                            accel_toward_route &&
                            g.cooldown <= 0.0 && !carriageway_ahead_stop_light()) {
                            ev = accel.target_lane < current_idx
                                     ? BEH_EV_OVERTAKE_LEFT
                                     : BEH_EV_OVERTAKE_RIGHT;
                            new_target_lane = accel.target_lane;
                        }
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "viaduct accel lane %d hold(%s) v=%.1f cruise=%.1f",
                                 accel.target_lane, can_change ? "ok" : "blocked",
                                 g.ego_v, g.cfg_cruise_speed);
                    } else if (accel.merge_inward) {
                        const bool can_change =
                            (accel.target_lane < current_idx)
                                ? (left_ok && left_rear_safe)
                                : (right_ok && right_rear_safe);
                        /* 路线目标优先：已在导航要求的出口车道（route_holding）
                         * 或目标道更远时，加速车道「向内侧汇」启发式不得把车
                         * 拉离路线车道（实测高架 lane7 被拉回 lane6 再被路线
                         * 拽回 7，来回拉扯错过匝道）。 */
                        if (can_change && toward_route(accel.target_lane) &&
                            g.cooldown <= 0.0 &&
                            !carriageway_ahead_stop_light()) {
                            ev = accel.target_lane < current_idx
                                     ? BEH_EV_OVERTAKE_LEFT
                                     : BEH_EV_OVERTAKE_RIGHT;
                            new_target_lane = accel.target_lane;
                        }
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "viaduct merge in lane%d -> %d(%s) cruise=%.1f",
                                 current_idx, accel.target_lane,
                                 can_change ? "ok" : "blocked", g.cfg_cruise_speed);
                    } else if (!accel.active && !road_oneway && !g.on_return && left_ok &&
                               merge_back_block == flowengine::MergeBackBlock::kAllowed &&
                               toward_route(current_idx - 1) &&
                               current_idx > planning_coord::first_legal_lane(lc, false) && g.cooldown <= 0.0 &&
                               !carriageway_ahead_stop_light() &&
                               (left_gap >= 1e8 ||
                                left_lead_v >= g.cfg_cruise_speed * 0.7)) {
                        /* 超车完成归位：巡航且未被堵时，若内侧道（idx-1，same_side
                         * 已保证非对向）前方 gap 充足，变回内侧道巡航。
                         * 加"目标车道可用"条件：要么空旷（无前车），要么前车速度
                         * ≥ 0.7×巡航——否则切回去立刻又被慢车堵 → 再变道再归位，
                         * 2026-07-31 用户反馈的"纠结变道"（变过去变回来再变过去
                         * 再超）120s 必现 3 个来回。目标车道慢时留在快车道巡航。
                         * 之前没有归位机制——超车后长期滞留外侧道，而红绿灯
                         * 只管辖 y_lane=-1.75 的内侧道，导致红灯不停车。
                         * 归位用 LEFT_CHANGE 转移，速度恢复巡航基准。
                         *
                         * 2026-07-31：加 carriageway_ahead_stop_light 条件——
                         * 归位前确认本方向前方 60m 内没有红灯/黄灯。否则切回 lane2
                         * 立刻停在灯前（实跑：距 x=350 红灯 ~15m 切回即刹停），
                         * 归位变成无效变道。目标车道有灯时留在外侧道继续巡航。
                         *
                         * 2026-08：仅限双向路（!road_oneway）。本分支的动机是"回到
                         * 红绿灯管辖的内侧道"，是双向路的语义；单向路无对向半幅、
                         * 无此区分，且曾因缺此守卫在 lane_change_traffic 每帧触发
                         * 归位变道、ego 被拽出前进车道（P0 ① 根因之一）。 */
                        ev = BEH_EV_OVERTAKE_LEFT;
                        new_target_lane = current_idx - 1;
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "merge back: outer lane%d -> lane%d (left_gap=%.1f) → LEFT_CHANGE",
                                 current_idx, current_idx - 1, left_gap);
                    } else {
                        /* 正常巡航：恢复到巡航速度基准；若前方即将发生车道缩减但左道暂不可并，
                         * 适当减速留出并线窗口。
                         * 如果从 FOLLOW 退回 CRUISE，target_speed 可能被降低到
                         * 3.8 等，不恢复就会一直低速行驶 + planning 不消费
                         * behavior 的 target_speed（只在 FOLLOW 时消费）。 */
                        new_target_speed = (lane_drop_merge_needed && g.dist_to_lane_drop_m < 65.0)
                            ? std::min(g.cfg_cruise_speed,
                                       g.dist_to_lane_drop_m < 35.0
                                           ? std::max(1.5, g.ego_v * 0.55)
                                           : std::max(3.0, g.ego_v * 0.75))
                            : g.cfg_cruise_speed;
                    }
                } else if (cur == BEH_ST_FOLLOW) {
                    if (!blocked) {
                        ev = BEH_EV_LOST_LEAD;
                        new_follow_id = 0;
                        /* 退出 FOLLOW 时恢复巡航速度，否则 target_speed 残留
                         * FOLLOW 的低值，CRUISE 空窗期 planning 不消费
                         * behavior 速度 → 车速卡在低值不加速。 */
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "lead lost (gap=%.1f > %.1f) → CRUISE", best_gap, blocked_range);
                    } else if (worthwhile && adj_idx >= 0 && adj_better &&
                               adj_toward_route &&
                               !uturn_approach_active && g.cooldown <= 0.0 &&
                               !carriageway_ahead_stop_light()) {
                        ev = (adj_idx < current_idx) ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                        new_target_lane = adj_idx;
                        new_target_speed = std::min(
                            flowengine::command_cap_mps(
                                g.posted_speed_mps > 0.5 ? g.posted_speed_mps : g.cfg_cruise_speed,
                                true, g.speed_camera != 0, 0.0),
                            g.curve_speed_cap);
                        snprintf(reason, sizeof(reason),
                                 "follow blocked gap=%.1f → %s lane%d (left_gap=%.1f right_gap=%.1f)",
                                 best_gap,
                                 (ev == BEH_EV_OVERTAKE_LEFT) ? "LEFT_CHANGE" : "RIGHT_CHANGE",
                                 adj_idx, left_gap, right_gap);
                    } else {
                        /* FOLLOW 稳态：每帧重算 CTG 目标速度。
                         * 这条分支是跟车期间的常驻路径 —— 原来这里也是
                         * `= lead_speed`，所以即使入口帧算对了间距，稳态下
                         * 又退回纯速度跟随，gap 依然无人闭环。 */
                        if (uturn_approach_active) {
                            /* 掉头 approach 区：跟车目标被掉头减速覆盖（2026-08-05）。
                             * 否则 ego 被前车拖着接近路端，触发时前向空间不足 →
                             * Phase 0 倒车腾挪（"掉头直接倒车"，不真实）。approach
                             * 区尽早减速到 uturn_max_trigger_speed，提前触发掉头，
                             * 留足前向空间（≥12m 免倒车）。外侧道时先并回内侧道
                             * （2026-08-07，掉头必须从内侧道发起）。 */
                            if (!at_inner_lane) {
                                const bool can_merge = (inner_lane < current_idx) ? left_ok : right_ok;
                                if (can_merge) {
                                    ev = (inner_lane < current_idx)
                                             ? BEH_EV_OVERTAKE_LEFT : BEH_EV_OVERTAKE_RIGHT;
                                    new_target_lane = inner_lane;
                                    new_target_speed = uturn_natural_target;
                                    snprintf(reason, sizeof(reason),
                                             "uturn approach(follow): merge lane%d -> lane%d while decel %.1f (x=%.1f)",
                                             current_idx, inner_lane, uturn_natural_target, g.ego_x);
                                } else {
                                    new_target_speed = fmin(follow_speed, uturn_natural_target);
                                    new_follow_id = lead_id;
                                }
                            } else {
                                new_target_speed = uturn_natural_target;
                                new_follow_id = 0;
                            }
                        } else {
                            new_target_speed = (lane_drop_merge_needed && g.dist_to_lane_drop_m < 65.0)
                                ? std::min(follow_speed, std::max(3.0, g.ego_v * 0.75))
                                : follow_speed;
                            new_follow_id = lead_id;
                        }
                    }
                } else if (cur == BEH_ST_LEFT_CHANGE || cur == BEH_ST_RIGHT_CHANGE) {
                    /* 变道进行中安全复检：入口帧目标车道有足够 gap，但慢车/
                     * 感知迟到车辆可能在横移过程中出现在目标车道。此时继续
                     * 变道会侧碰（实测 14m/s 下目标车道前车 4m）。只要还没
                     * 被判进目标车道（committed_lane 仍是源车道），目标车道
                     * 不稳就中止回源车道，下一帧按 FOLLOW/CRUISE 重新决策。 */
                    const auto& target_res =
                        (cur == BEH_ST_LEFT_CHANGE) ? left_res : right_res;
                    const bool target_committed =
                        g.target_lane_idx >= 0 &&
                        g.committed_lane_idx == g.target_lane_idx;
                    if (current_legal && !uturn_approach_active && !target_committed &&
                        g.target_lane_idx >= 0 &&
                        behavior_gap::lane_change_target_unsafe(
                            target_res.front_gap, target_res.front_ttc_safe,
                            target_res.rear_safe, g.ego_v)) {
                        ev = BEH_EV_TIMEOUT;
                        new_target_lane = -1;
                        g.cooldown = 0.0;
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "target lane unsafe mid-change (front=%.1fm ttc_ok=%d rear_ok=%d v=%.1f) → abort",
                                 target_res.front_gap, target_res.front_ttc_safe,
                                 target_res.rear_safe, g.ego_v);
                        LOG_WARN("behavior", "%s", reason);
                    } else if (uturn_approach_active && g.target_lane_idx != inner_lane) {
                        /* 掉头 approach 区且正在朝外侧道变道（超车方向错）：
                         * 放弃当前变道回 CRUISE，由 CRUISE 分支发起并回内侧道
                         * 的归位变道。旧实现变道中保持超车速度逼近施工区 → 触发
                         * 太晚（前向空间不足）且在外侧道 → 撞施工（2026-08-07）。
                         * cooldown=0 让归位/掉头立刻可触发。 */
                        ev = BEH_EV_TIMEOUT;
                        new_target_lane = -1;
                        g.cooldown = 0.0;
                        new_target_speed = uturn_natural_target;
                        snprintf(reason, sizeof(reason),
                                 "uturn approach: abort lane change (target=%d != inner=%d) → merge back + decel %.1f",
                                 g.target_lane_idx, inner_lane, uturn_natural_target);
                        LOG_WARN("behavior", "uturn approach abort lane change (target=%d inner=%d)",
                                 g.target_lane_idx, inner_lane);
                    } else if (g.target_lane_idx >= 0 &&
                               dist_to_target_lane < 0.35 &&
                               std::fabs(g.ego_lat_vel) < 0.6) {
                        ev = BEH_EV_COMPLETED;
                        new_target_lane = -1;
                        g.cooldown = g.lane_change_cooldown_s;
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason), "lane change complete → CRUISE (cooldown=%.1fs)", g.lane_change_cooldown_s);
                    } else if (g.state_timer > g.lane_change_timeout_s) {
                        ev = BEH_EV_TIMEOUT;
                        new_target_lane = -1;
                        g.cooldown = g.lane_change_cooldown_timeout_s;
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason), "timeout %.1fs → CRUISE fallback (cooldown=%.1fs)", g.state_timer, g.lane_change_cooldown_timeout_s);
                        LOG_WARN("behavior", "lane change timeout (state=%s, target_lane=%d, current=%d, timer=%.1f)",
                                 statem_state_name(&g.sm, cur), g.target_lane_idx, g.committed_lane_idx, g.state_timer);
                    } else if (uturn_approach_active) {
                        /* approach 区归位变道进行中（target==inner_lane）：
                         * 合并期间同时按掉头减速目标减速，避免以超车速度
                         * 冲近施工区（2026-08-07）。 */
                        new_target_speed = uturn_natural_target;
                        snprintf(reason, sizeof(reason),
                                 "uturn approach merge in progress: decel %.1f m/s (x=%.1f)",
                                 uturn_natural_target, g.ego_x);
                    }
                    /* 变道进行中且未超时：不覆盖 target_speed，保持进入时的超车速度 */
                } else if (cur == BEH_ST_U_TURN) {
                    /* 掉头进行中：等待掉头完成。
                     * 掉头完成判定（2026-08 根治，激活此前不可达的 COMPLETED 转移）：
                     *   flowsim 的 ref_path.reverse（on_return）在车进入对向车道时翻
                     *   true（u_turn_active = lane_id>0），且车头已朝返程方向
                     *   （heading≈±π，Phase 4 对齐收严到 ±0.10 后此条件在完成边缘
                     *   触发）——heading 条件同时防 Phase 3 倒车短暂跨线误判。
                     * 完成后 → CRUISE → planning overtake_state 复位、正常规划器
                     * 接管。旧实现只能 15s 超时退出（COMPLETED 转移是死代码，
                     * 注释声称 planning 会通知但从不回写）。 */
                    double hn = g.ego_heading;
                    while (hn > M_PI) hn -= 2.0 * M_PI;
                    while (hn < -M_PI) hn += 2.0 * M_PI;
                    /* 掉头完成判定：按进入方向对齐目标 heading（2026-08-04
                     * 二次掉头修复）。去程掉头（进入时 on_return=0，朝 +x）
                     * 目标 |h|≈π；返程掉头（进入时 on_return=1，朝 -x）
                     * 目标 |h|≈0。旧实现恒用「当前 on_return && |h|≈π」：
                     * 二次掉头触发瞬间 h≈π、on_return=1 → 掉头还没执行就
                     * 假 COMPLETED → ego 继续朝 -x 冲出道路（实测 y=22.4）。 */
                    const double uturn_target_h =
                        g.uturn_entry_on_return ? 0.0 : M_PI;
                    if (fabs(fabs(hn) - uturn_target_h) < 0.15) {
                        ev = BEH_EV_COMPLETED;
                        new_target_lane = -1;
                        new_target_speed = g.cfg_cruise_speed;
                        /* 完成后同样冷却：防止执行残差（车还没回到车道中心）
                         * 让触发条件再次满足 → 连环掉头（2026-08-03 demo8：
                         * COMPLETED 9s 后重触发，车越跑越偏）。 */
                        g.uturn_cooldown =
                            g.lane_change_cooldown_timeout_s * 6.0;  /* 30s */
                        snprintf(reason, sizeof(reason),
                                 "uturn completed (entry_on_return=%d h=%.2f target=%.2f) → CRUISE",
                                 g.uturn_entry_on_return, g.ego_heading, uturn_target_h);
                        LOG_WARN("behavior", "uturn COMPLETED (h=%.2f) → CRUISE", g.ego_heading);
                    } else if (g.state_timer > g.uturn_timeout_s) {
                        ev = BEH_EV_TIMEOUT;
                        new_target_lane = -1;
                        /* 掉头失败冷却：TIMEOUT 后一段时间内不再触发掉头，
                         * 防止 planning 轨迹/车位置异常时反复进入掉头死循环
                         * （实测 2026-08-03：失败后每帧重触发，卡死 3 分钟）。 */
                        g.uturn_cooldown =
                            g.lane_change_cooldown_timeout_s * 6.0;  /* 30s */
                        new_target_speed = g.cfg_cruise_speed;
                        snprintf(reason, sizeof(reason),
                                 "uturn timeout %.1fs → CRUISE fallback (uturn_cooldown=%.1fs)",
                                 g.state_timer, g.uturn_cooldown);
                        LOG_WARN("behavior",
                                 "uturn timeout (timer=%.1f) → uturn_cooldown=%.1fs",
                                 g.state_timer, g.uturn_cooldown);
                    }
                    /* U_TURN 稳态：不覆盖 target_speed */
                }
            }

            /* 状态机硬门：同车道或越出行进方向合法半幅的“变道”绝不下发。
             * 这是最终一致性保护，防止任一上游候选分支的 stale target 造成
             * LEFT/RIGHT_CHANGE(target==current) 循环或跨入对向物理半幅。 */
            if (ev == BEH_EV_OVERTAKE_LEFT || ev == BEH_EV_OVERTAKE_RIGHT) {
                const bool invalid_target =
                    new_target_lane < legal_first ||
                    new_target_lane > legal_last ||
                    new_target_lane == current_idx;
                if (invalid_target) {
                    LOG_ERROR("behavior",
                              "reject invalid lane change: current=%d target=%d legal=[%d,%d] return=%d",
                              current_idx, new_target_lane, legal_first, legal_last,
                              g.on_return);
                    new_target_lane = -1;
                    if (cur_sm == BEH_ST_CRUISE && blocked) {
                        ev = BEH_EV_BLOCKED;
                        new_target_speed = follow_speed;
                        new_follow_id = lead_id;
                    } else {
                        ev = SM_EVENT_NONE;
                    }
                }
            }

            /* 发送事件到状态机 */
            if (ev != SM_EVENT_NONE) {
                if (statem_send_event(&g.sm, ev, nullptr)) {
                    g.state_timer = 0.0;  /* 转移成功 → 计时归零 */
                    if (ev == BEH_EV_OVERTAKE_LEFT || ev == BEH_EV_OVERTAKE_RIGHT) {
                        /* Lane-change start evidence: which condition armed the
                         * move and what gap the target lane actually had. Neede
                         * to separate a stale decision from a concurrent target-
                         * lane encroachment when a change ends in a collision. */
                        LOG_INFO("behavior",
                                 "[LC-START] %s lane%d -> lane%d v=%.1f pos=(%.1f,%.1f) "
                                 "L(ok=%d gap=%.1f safe=%d) R(ok=%d gap=%.1f safe=%d) reason=%s",
                                 ev == BEH_EV_OVERTAKE_LEFT ? "LEFT" : "RIGHT",
                                 current_idx, new_target_lane, g.ego_v, g.ego_x, g.ego_y,
                                 left_ok, left_gap, left_rear_safe,
                                 right_ok, right_gap, right_rear_safe, reason);
                    }
                } else {
                    /* 被 guard 拒绝：保留原状态，reason 不用 */
                    reason[0] = '\0';
                }
            }

            /* ── P5 修复：变道超时后立即检查前车，避免 1-2 cycle 的 CRUISE 空窗期 ──
             *
             * 问题：LEFT_CHANGE 超时 → CRUISE 的转移在本周期完成，但 CRUISE 分支
             * 的 blocked 检查在上方已跳过（进入分支时 cur 还是 LEFT_CHANGE）。
             * 下一周期（50ms 后）才会检测到前车并转 FOLLOW。这 50ms 空窗期内
             * planning 按 CRUISE 下发 target_speed=15（巡航），control 加速冲向
             * 15 m/s，而前方 NPC 仅 7 m/s → 追尾（min_forward_gap=-4.56m）。
             *
             * 修复：状态机转移后，若新状态为 CRUISE 且当前帧已检测到 blocked
             * （lead 搜索在上方 line 349-362 每周期都跑），立即发 BLOCKED 转
             * FOLLOW，并设 target_speed=lead_speed。同一周期完成 CRUISE→FOLLOW，
             * planning 直接收到 FOLLOW + lead_speed，无空窗期。 */
            if (ev == BEH_EV_TIMEOUT || ev == BEH_EV_COMPLETED) {
                StateId new_st = statem_current(&g.sm);
                if (new_st == BEH_ST_CRUISE && blocked) {
                    if (statem_send_event(&g.sm, BEH_EV_BLOCKED, nullptr)) {
                        new_target_speed = lead_speed;
                        new_follow_id = lead_id;
                        snprintf(reason, sizeof(reason),
                                 "post-timeout blocked gap=%.1f lead=%.1fm/s → FOLLOW id=%u (immediate)",
                                 best_gap, lead_speed, lead_id);
                    }
                }
            }

            if (reason[0] != '\0') {
                snprintf(g.last_reason, sizeof(g.last_reason), "%s", reason);
                g.last_reason_seq = g.seq;
            }
            /* 同步 state 镜像 */
            g.state = beh_state_to_cmd(statem_current(&g.sm));
            /* 应用新速度/车道/跟车目标（状态机转移时计算的新值） */
            if (g.trav_valid && (t_start - g.trav_last_us < 1000000ULL) &&
                !g.trav_blocked && g.trav_corridor_width_m >= 2.2 &&
                g.trav_corridor_width_m < 2.8 &&
                g.trav_nearest_obs_x > 0.0 && g.trav_nearest_obs_x < 25.0) {
                new_target_speed = std::min(new_target_speed, 6.0);
            }
            g.target_speed = new_target_speed;
            g.target_lane_idx = new_target_lane;
            g.follow_obs_id = new_follow_id;
            /* 未发生转移时保持计时递增 */
            if (g.state_timer == 0.0 && old_timer > 0.0) {
                /* statem_send_event 成功时会置 0，静置 */
            } else if (ev == SM_EVENT_NONE) {
                g.state_timer = old_timer;
            }

            /* ── 发布 Behavior ── */
            Behavior beh;
            memset(&beh, 0, sizeof(beh));
            beh.seq = g.seq;
            beh.stamp_us = clock_now_us();
            beh.command = (BehaviorCommand)g.state;
            beh.target_lane_idx = (int8_t)g.target_lane_idx;
            beh.target_speed = (float)g.target_speed;
            beh.follow_obs_id = g.follow_obs_id;

            uint8_t buf[128];
            size_t len = 0;
            if (Behavior_serialize(&beh, buf, &len) == 0 && len > 0) {
                transport_publish(transport_, TOPIC_PLANNING_BEHAVIOR, buf, (uint32_t)len);
            }

            /* ── FOLLOW/变道高频调试日志 + 实时metrics JSON（每 10 帧 ≈ 0.5s） ──
             * metrics JSON (behavior/state) 与日志同步输出，供 quick_verify.py
             * 等工具实时读取，包含跟车/变道全链路关键变量。 */
            if (g.seq % 10 == 0) {
                StateId cur = statem_current(&g.sm);
                if (cur == BEH_ST_FOLLOW || cur == BEH_ST_LEFT_CHANGE || cur == BEH_ST_RIGHT_CHANGE || blocked) {
                    LOG_INFO("behavior",
                             "[BEH-DBG] %s ego_v=%.2f tgt=%.2f best_gap=%.1f lead_v=%.2f "
                             "desired_gap=%.1f follow_v=%.2f blocked=%d worth=%d "
                             "L(ok=%d gap=%.0f safe=%d same=%d) R(ok=%d gap=%.0f safe=%d same=%d) "
                             "adj=%d lane=%d y=%.2f",
                             beh_state_str(cur), g.ego_v, g.target_speed,
                             best_gap, lead_speed,
                             desired_gap, follow_speed,
                             blocked, worthwhile,
                             left_ok, left_gap, left_rear_safe, left_same_side,
                             right_ok, right_gap, right_rear_safe, right_same_side,
                             adj_idx, g.committed_lane_idx, g.ego_y);
                }

                /* 发布 monitor JSON（behavior/state topic，每 0.5s） */
                {
                    uint64_t elapsed_ms = (clock_now_us() - g.sm.entered_at_us) / 1000;
                    cJSON* root = cJSON_CreateObject();
                    cJSON_AddStringToObject(root, "state", beh_state_str(cur));
                    cJSON_AddNumberToObject(root, "committed_lane", g.committed_lane_idx);
                    cJSON_AddNumberToObject(root, "target_lane", g.target_lane_idx);
                    cJSON_AddNumberToObject(root, "speed", g.ego_v);
                    cJSON_AddNumberToObject(root, "target_speed", g.target_speed);
                    cJSON_AddNumberToObject(root, "cooldown", g.cooldown);
                    cJSON_AddNumberToObject(root, "uturn_cooldown",
                                           g.uturn_cooldown);
                    cJSON_AddNumberToObject(root, "state_timer", g.state_timer);
                    cJSON_AddNumberToObject(root, "elapsed_ms", (double)elapsed_ms);
                    cJSON_AddNumberToObject(root, "obs_count", g.obs_count);
                    cJSON_AddNumberToObject(root, "ego_x", g.ego_x);
                    cJSON_AddNumberToObject(root, "ego_y", g.ego_y);
                    cJSON_AddNumberToObject(root, "ego_heading", g.ego_heading);
                    cJSON_AddNumberToObject(root, "lane_count", lc);
                    cJSON_AddNumberToObject(root, "lane_width", lw);
                    cJSON_AddNumberToObject(root, "upcoming_own_lanes", g.upcoming_own_lanes);
                    cJSON_AddNumberToObject(root, "dist_to_lane_drop_m", g.dist_to_lane_drop_m);
                    cJSON_AddNumberToObject(root, "route_lane_goal", g.route_lane_goal);
                    /* 归位 vs 接缝翻转判读：last_reason 有 "merge back"
                     * 才是归位变道；committed 变而无新 reason 是接缝
                     * 重基线。门状态同帧发布。 */
                    cJSON_AddStringToObject(root, "last_reason", g.last_reason);
                    cJSON_AddNumberToObject(root, "last_reason_seq",
                                            (double)g.last_reason_seq);
                    cJSON_AddBoolToObject(root, "left_turn_ahead",
                                          g.dbg_left_turn_ahead);
                    cJSON_AddBoolToObject(root, "right_turn_ahead",
                                          g.dbg_right_turn_ahead);
                    cJSON_AddNumberToObject(root, "ahead_kappa", g.ahead_kappa);
                    /* 严格 kappa 非有限时发 -1（JSON 无 NaN），
                     * merge_back_block=2/4 区分曲率与陈旧 */
                    cJSON_AddNumberToObject(
                        root, "ahead_kappa_strict",
                        std::isfinite(g.ahead_kappa_strict)
                            ? g.ahead_kappa_strict : -1.0);
                    cJSON_AddNumberToObject(root, "turn_end_cooldown_s",
                                            g.dbg_turn_end_cooldown_s);
                    cJSON_AddNumberToObject(root, "merge_back_block",
                                            g.dbg_merge_back_block);
                    cJSON_AddBoolToObject(root, "accel_drop_zone",
                                          g.dbg_accel_drop_zone);
                    /* 门字段 schema 版本：消费方按版本解析，
                     * 不靠 last_reason 字符串匹配判读 */
                    cJSON_AddNumberToObject(root, "gate_schema", 2);
                    cJSON_AddBoolToObject(root, "topology_known",
                                          g.dbg_topology_known);
                    cJSON_AddBoolToObject(root, "ref_fresh",
                                          g.dbg_ref_fresh);
                    /* 门归因累计计数（帧） */
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_allowed",
                        (double)g.cnt_merge_back_block[0]);
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_turn",
                        (double)g.cnt_merge_back_block[1]);
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_kappa",
                        (double)g.cnt_merge_back_block[2]);
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_cooldown",
                        (double)g.cnt_merge_back_block[3]);
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_stale",
                        (double)g.cnt_merge_back_block[4]);
                    cJSON_AddNumberToObject(
                        root, "gate_accel_drop_zone",
                        (double)g.cnt_accel_drop_zone);
                    cJSON_AddNumberToObject(
                        root, "gate_topology_unknown",
                        (double)g.cnt_topology_unknown);
                    cJSON_AddNumberToObject(
                        root, "gate_adj_outward_blocked",
                        (double)g.cnt_adj_outward_blocked);
                    /* schema=2 新增：候选帧分母与拓扑值域损坏帧 */
                    cJSON_AddNumberToObject(
                        root, "gate_merge_back_candidate",
                        (double)g.cnt_merge_back_candidate);
                    cJSON_AddNumberToObject(
                        root, "gate_topology_invalid",
                        (double)g.cnt_topology_invalid);
                    cJSON_AddNumberToObject(root, "route_lane_goal_road", g.route_lane_goal_road);
                    /* 横向目标/本车道中心用「参考线路面中心 + 车道偏移」算：
                     * 旧实现把 road_c 固定成 0，在 y≠0 的匝道/车库（如
                     * b1_exit_slope 中心 y=-10.5）会把 cte 报成 -10.5m 的
                     * 假偏差。ego_lane_d 已是相对参考线的横向偏移，反推路面
                     * 中心后加车道偏移即可，与 lead 筛选/规划同参考系。 */
                    const double ego_ref_y = g.ego_y - ego_lane_d;
                    if (g.target_lane_idx >= 0) {
                        const double tgt_y = ego_ref_y + planning_coord::lane_center_d(
                            g.target_lane_idx, lc, lw, side_offset);
                        cJSON_AddNumberToObject(root, "target_lane_y", tgt_y);
                        cJSON_AddNumberToObject(root, "dist_to_target_lane", fabs(g.ego_y - tgt_y));
                    }
                    const double cur_lane_y = ego_ref_y + planning_coord::lane_center_d(
                        g.committed_lane_idx, lc, lw, side_offset);
                    cJSON_AddNumberToObject(root, "current_lane_y", cur_lane_y);
                    cJSON_AddNumberToObject(root, "cte", g.ego_y - cur_lane_y);
                    /* 跟车关键变量 */
                    cJSON_AddNumberToObject(root, "best_gap", best_gap < 1e8 ? best_gap : -1.0);
                    cJSON_AddNumberToObject(root, "lead_speed", lead_speed);
                    cJSON_AddNumberToObject(root, "desired_gap", desired_gap);
                    cJSON_AddNumberToObject(root, "follow_speed", follow_speed);
                    cJSON_AddBoolToObject(root, "blocked", blocked);
                    cJSON_AddBoolToObject(root, "worthwhile", worthwhile);
                    /* 变道评估 */
                    cJSON_AddNumberToObject(root, "left_gap", left_gap < 1e8 ? left_gap : -1.0);
                    cJSON_AddNumberToObject(root, "right_gap", right_gap < 1e8 ? right_gap : -1.0);
                    cJSON_AddBoolToObject(root, "left_ok", left_ok);
                    cJSON_AddBoolToObject(root, "right_ok", right_ok);
                    cJSON_AddBoolToObject(root, "left_rear_safe", left_rear_safe);
                    cJSON_AddBoolToObject(root, "right_rear_safe", right_rear_safe);
                    cJSON_AddNumberToObject(root, "adj_idx", adj_idx);
                    cJSON_AddNumberToObject(root, "adj_speed", adj_speed);
                    if (g.trav_valid) {
                        cJSON_AddNumberToObject(root, "trav_corridor_width_m", g.trav_corridor_width_m);
                        cJSON_AddNumberToObject(root, "trav_corridor_center_y",
                                                0.5 * (g.trav_corridor_left_y + g.trav_corridor_right_y));
                        cJSON_AddBoolToObject(root, "trav_blocked", g.trav_blocked);
                    }
                    /* 转移历史：最近 3 条（仅在 50 帧时输出，减少带宽） */
                    if (g.seq % 50 == 0) {
                        cJSON* hist = cJSON_CreateArray();
                        uint32_t n = g.sm.history_count > 3 ? 3 : g.sm.history_count;
                        uint32_t start = (g.sm.history_head + SM_HISTORY_DEPTH - g.sm.history_count) % SM_HISTORY_DEPTH;
                        for (uint32_t hi = 0; hi < n; hi++) {
                            uint32_t idx = (start + hi) % SM_HISTORY_DEPTH;
                            const TransitionRecord* rec = &g.sm.history[idx];
                            cJSON* he = cJSON_CreateObject();
                            cJSON_AddStringToObject(he, "from", beh_state_str(rec->from));
                            cJSON_AddStringToObject(he, "to", beh_state_str(rec->to));
                            cJSON_AddNumberToObject(he, "t_us", (double)rec->timestamp_us);
                            cJSON_AddItemToArray(hist, he);
                        }
                        cJSON_AddItemToObject(root, "history", hist);
                    }
                    char* js = cJSON_PrintUnformatted(root);
                    if (js) {
                        transport_publish(transport_, "behavior/state",
                                          (const uint8_t*)js, (uint32_t)strlen(js) + 1);
                        free(js);
                    }
                    cJSON_Delete(root);
                }
            }

            /* ── 周期状态日志（每 50 帧 ≈ 2.5s） ── */
            if (g.seq % 50 == 0) {
                StateId cur = statem_current(&g.sm);
                uint64_t elapsed_ms = (clock_now_us() - g.sm.entered_at_us) / 1000;
                EventId evs[8];
                int ne = statem_allowed_events(&g.sm, evs, 8);
                char ev_buf[128] = "";
                for (int i = 0; i < ne && i < 8; i++) {
                    if (i > 0) strcat(ev_buf, ",");
                    strcat(ev_buf, beh_event_str(evs[i]));
                }
                LOG_INFO("behavior", "[SM] state=%s allowed=[%s] elapsed=%lums obs=%d lane=%d/%d v=%.1f",
                         beh_state_str(cur), ev_buf, (unsigned long)elapsed_ms,
                         g.obs_count, g.committed_lane_idx, lc, g.ego_v);
            }

            g.seq++;
            if (!clock_lockstep_sync(&g.lockstep, 100)) {
                LOG_ERROR("behavior", "lock-step sync failed — explicit stop, not running unsynchronized");
                break;
            }

            /* 绝对网格 tick 维持 20Hz：帧超时 miss 计数 + Skip 跳拍，
             * 不再手写自适应 sleep（迟到不累积、stall 不静默）。 */
            if (should_stop()) break;
            co_await periodic.tick();
        }

        periodic.log_summary();
        LOG_INFO("behavior", "FlowCoro behavior planner stopped (%u frames)", g.seq);
        co_return;
    }

private:
    Transport* transport_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 behavior_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(BehaviorTask, behavior)

/* ── NodePlugin 实现 ───────────────────────────────────── */

static const char* s_inputs[]  = {
    TOPIC_FUSION_LOCALIZATION,
    TOPIC_PERCEPTION_TRACKED_OBJECTS,
    TOPIC_PERCEPTION_OBSTACLES,
    TOPIC_VEHICLE_STATE,       /* flowsim 真值，优先于 fusion */
    TOPIC_ROAD_GEOMETRY,
    TOPIC_ROAD_TRAFFIC_LIGHTS,
    TOPIC_ROAD_REF_PATH,       /* reverse / 返程方向 */
    TOPIC_NAVIGATION_PATH,     /* route_step lane_change → 路线目标车道 */
    TOPIC_SCENE_FRAME,         /* 施工区权威几何 */
    nullptr
};
static const char* s_outputs[] = {
    TOPIC_PLANNING_BEHAVIOR,
    nullptr
};

extern NodePlugin s_plugin;

static int behavior_init(MessageBus* bus, Transport* transport,
                          DiscoveryManager* discovery, Scheduler* scheduler,
                          const char* params_json) {
    g.scheduler = scheduler;

    g.ego_x = g.ego_y = g.ego_z = g.ego_v = g.ego_heading = 0.0;
    g.has_fusion = 0;
    g.has_obs = 0;
    g.has_road_geometry = 0;
    g.obs_count = 0;
    g.raw_obs_count = 0;
    g.seq = 0;
    g.state = BEH_CRUISE;
    g.state_timer = 0.0;
    g.cooldown = 0.0;
    g.uturn_cooldown = 0.0;
    g.committed_lane_idx = 0;
    g.target_lane_idx = -1;
    g.target_speed = 10.0;
    g.cfg_cruise_speed = 15.0;  /* 默认巡航速度，可被 config 覆盖 */
    g.follow_obs_id = 0;
    g.lead_latch_id = 0;
    g.lane_count = 2;
    g.lane_width = 3.5;
    g.road_oneway = 0;
    g.road_id = -1;
    g.route_lane_goal = -1;
    g.route_lane_goal_road = -1;
    g.upcoming_own_lanes = -1;
    g.dist_to_lane_drop_m = -1.0;
    g.geometry_last_wall_us = 0;
    g.geometry_has_topology = false;
    g.ref_last_wall_us = 0;
    g.ahead_kappa = 0.0;
    g.ahead_kappa_strict = 0.0;
    g.prev_turn_ahead = false;
    g.has_turn_end = false;
    g.turn_end_sim_us = 0;
    g.last_reason[0] = '\0';
    g.last_reason_seq = 0;
    g.dbg_left_turn_ahead = false;
    g.dbg_right_turn_ahead = false;
    g.dbg_merge_back_block = 0;
    g.dbg_accel_drop_zone = false;
    g.dbg_topology_known = false;
    g.dbg_ref_fresh = false;
    g.dbg_turn_end_cooldown_s = 0.0;
    for (int i = 0; i < 5; i++) g.cnt_merge_back_block[i] = 0;
    g.cnt_merge_back_candidate = 0;
    g.cnt_accel_drop_zone = 0;
    g.cnt_topology_unknown = 0;
    g.cnt_adj_outward_blocked = 0;
    g.cnt_topology_invalid = 0;

    /* 初始化框架状态机 */
    statem_init(&g.sm, BEH_TRANSITIONS, BEH_ST_CRUISE, "behavior");
    g.sm.guard = beh_guard;
    g.sm.debug_hook = beh_debug_hook;
    g.sm.trace_enabled = true;

    g.transport = transport;
    g.discovery = discovery;

    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (p) {
            cJSON* j;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "target_speed")) && cJSON_IsNumber(j)) {
                g.target_speed = j->valuedouble;
                g.cfg_cruise_speed = j->valuedouble;  /* config 设置 target_speed 时同步巡航基准 */
            }
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "min_overtake_gap_base")) && cJSON_IsNumber(j))
                g.min_overtake_gap_base = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "min_overtake_lead_moving_mps")) && cJSON_IsNumber(j))
                g.min_overtake_lead_moving_mps = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "min_overtake_gap_cap")) && cJSON_IsNumber(j))
                g.min_overtake_gap_cap = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "acc_standoff")) && cJSON_IsNumber(j))
                g.acc_standoff = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "acc_time_headway")) && cJSON_IsNumber(j))
                g.acc_time_headway = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "acc_k_gap")) && cJSON_IsNumber(j))
                g.acc_k_gap = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "acc_gap_err_clamp")) && cJSON_IsNumber(j))
                g.acc_gap_err_clamp = j->valuedouble;
            cJSON_Delete(p);
        }
    }

    /* ── 参数注册（默认值用 g.<字段>，即上面解析后的值，不用硬编码字面量，
     *    否则会把 params_json 解析到的值盖掉）。逐帧 param_get_float 重读
     *    见 BehaviorTask::run()，三处都通才能 `flowctl param set` 生效。 */
    param_register_float_hot("behavior.cruise_speed",          g.cfg_cruise_speed,     1.0, 50.0,
                         "巡航目标速度 m/s（速度决策唯一来源，control 不再有 cruise_speed）");
    param_register_float_hot("behavior.acc_standoff",      g.acc_standoff,      0.5, 20.0,
                         "ACC 静止安全余量 (m)");
    param_register_float_hot("behavior.acc_time_headway",  g.acc_time_headway,  0.5, 4.0,
                         "ACC 时距 (s)：desired_gap = standoff + headway*v");
    param_register_float_hot("behavior.acc_k_gap",         g.acc_k_gap,         0.0, 2.0,
                         "ACC 间距误差增益 (1/s)");
    param_register_float_hot("behavior.acc_gap_err_clamp", g.acc_gap_err_clamp, 1.0, 30.0,
                         "ACC 间距误差对目标速度的修正上限 (m/s)");
    param_register_float_hot("behavior.blocked_range_mult",     g.blocked_range_mult,     1.0, 10.0,
                         "blocked 检测距离倍数: max(min_m, desired_gap*mult)");
    param_register_float_hot("behavior.blocked_range_min",      g.blocked_range_min,      5.0, 100.0,
                         "blocked 检测最小距离 (m)");
    param_register_float_hot("behavior.follow_hysteresis",      g.follow_hysteresis,      1.0, 3.0,
                         "FOLLOW→CRUISE 退出滞环倍数（进入紧退出松）");
    param_register_float_hot("behavior.min_overtake_lead_moving_mps",
                         g.min_overtake_lead_moving_mps, 0.0, 5.0,
                         "前车速度低于此值视为已停住→绕行价值恒真（破静止障碍死锁）");
    param_register_float_hot("behavior.lane_change_timeout_s",  g.lane_change_timeout_s,  3.0, 20.0,
                         "变道超时时间 (s)，超时回退 CRUISE");
    param_register_float_hot("behavior.lane_change_cooldown_s", g.lane_change_cooldown_s, 1.0, 10.0,
                         "变道完成后冷却 (s)，期间不变道");
    param_register_float_hot("behavior.lc_gap_mult",            g.lc_gap_mult,            1.0, 5.0,
                         "目标车道前车间距阈值倍数 = min_gap*mult");
    param_register_float_hot("behavior.rear_safe_min_m",        g.rear_safe_min_m,        5.0, 50.0,
                         "后向安全最小距离 (m)");
    param_register_float_hot("behavior.rear_safe_time_s",       g.rear_safe_time_s,       1.0, 8.0,
                         "后向安全时距 (s)：min_rd = max(min_m, rrs*time_s)");
    param_register_float_hot("behavior.same_lane_tol_offset",   g.same_lane_tol_offset,   0.1, 2.0,
                         "车道归属横向容差偏移 (m)：半车道宽+offset");
    param_register_float_hot("behavior.uturn_approach_dist_m",  g.uturn_approach_dist_m,  20.0, 200.0,
                         "掉头触发距离阈值 (m)：ego_x 距路端此距离时触发掉头");
    param_register_float_hot("behavior.uturn_max_trigger_speed", g.uturn_max_trigger_speed, 3.0, 12.0,
                         "掉头触发速度上限 (m/s)：高于此先减速再触发，防 64 点轨迹截断");
    param_register_float_hot("behavior.uturn_timeout_s",        g.uturn_timeout_s,        5.0, 90.0,
                         "掉头超时 (s)：超时回退 CRUISE");

    transport_subscribe(transport, TOPIC_FUSION_LOCALIZATION,         on_fusion,             nullptr);
    transport_subscribe(transport, TOPIC_VEHICLE_STATE, on_vehicle_state, nullptr);
    transport_subscribe(transport, TOPIC_PERCEPTION_TRACKED_OBJECTS,  on_tracked_objects,    nullptr);
    transport_subscribe(transport, TOPIC_PERCEPTION_OBSTACLES,        on_raw_obstacles,      nullptr);
    transport_subscribe(transport, "perception/traversability",       on_traversability,       nullptr);
    transport_subscribe(transport, TOPIC_ROAD_GEOMETRY,               on_road_geometry,      nullptr);
    transport_subscribe(transport, TOPIC_ROAD_TRAFFIC_LIGHTS,         on_traffic_lights,     nullptr);
    transport_subscribe(transport, TOPIC_ROAD_REF_PATH,               on_ref_path,           nullptr);
    transport_subscribe(transport, TOPIC_NAVIGATION_PATH,             on_navigation_path,    nullptr);
    transport_subscribe(transport, TOPIC_SCENE_FRAME,                 on_scene_frame,        nullptr);

    discovery_advertise(discovery, TOPIC_FUSION_LOCALIZATION,       0u, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, TOPIC_PERCEPTION_TRACKED_OBJECTS, 0u, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, TOPIC_PERCEPTION_OBSTACLES,       0x0B5A010Eu, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, "perception/traversability",      0u,          CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, TOPIC_VEHICLE_STATE,             0x1C0E5A7Eu, CAP_SUBSCRIBER,  0);  /* flowsim 真值优先 */
    discovery_advertise(discovery, TOPIC_ROAD_GEOMETRY,             0x80AD5C12u, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, TOPIC_ROAD_TRAFFIC_LIGHTS,       0x7E5C0FFEu, CAP_SUBSCRIBER,  0);  /* 归位决策 */
    discovery_advertise(discovery, TOPIC_ROAD_REF_PATH,             0u, CAP_SUBSCRIBER,  0);          /* reverse/返程 */
    discovery_advertise(discovery, TOPIC_NAVIGATION_PATH,           0u, CAP_SUBSCRIBER,  0);          /* route lane goal */
    discovery_advertise(discovery, TOPIC_SCENE_FRAME,               0x5CE4E011u, CAP_SUBSCRIBER,  0);  /* 施工区权威几何 */
    discovery_advertise(discovery, TOPIC_PLANNING_BEHAVIOR,    BEHAVIOR_TYPE_ID, CAP_PUBLISHER, 20.0);
    discovery_advertise(discovery, "behavior/state",            0u, CAP_PUBLISHER, 0.4);  /* 每 2.5s */

    transport_advertise(transport, TOPIC_PLANNING_BEHAVIOR, BEHAVIOR_TYPE_ID);
    transport_advertise(transport, "behavior/state", 0u);  /* JSON text, no type check */

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "behavior");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = behavior_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("behavior", "behavior_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport);
    if (!clock_lockstep_init(&g.lockstep)) {
        LOG_ERROR("behavior", "lock-step register failed — refusing to run unsynchronized");
        return -1;
    }
    s_plugin.taskbase = behavior_get_base(g.task_wrapper);

    LOG_INFO("behavior", "initialized (FlowCoro, target_speed=%.1f m/s, managed mode)", g.target_speed);
    return 0;
}

static int behavior_start(void) {
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) LOG_WARN("behavior", "node_start_managed failed: %d", rc);
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("behavior", "started (managed mode)");
    return 0;
}

static void behavior_stop(void) {
    clock_lockstep_deinit(&g.lockstep);
    if (g.task_wrapper) {
        behavior_stop(&g.task_wrapper->base);
    }
}

static void behavior_cleanup(void) {
    if (g.task_wrapper) {
        behavior_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    LOG_INFO("behavior", "cleanup done");
}

static int behavior_health(void) { return 0; }

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "behavior_planner",
    "1.0.0",
    "Behavior planner: cruise/follow/lane_change decisions [FlowCoro]",
    s_inputs,
    s_outputs,
    behavior_init,
    behavior_start,
    behavior_stop,
    behavior_cleanup,
    behavior_health,
    nullptr,  /* taskbase: 在 init() 中通过 behavior_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
