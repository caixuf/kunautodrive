/**
 * planning_node.cpp — Frenet 轨迹规划节点插件 (FlowCoro 协程版)
 *
 * 从 planning_node.c 迁移而来，采用 CoroutineTask 协程框架：
 *   - co_await sleep_us(50000) 替代 usleep 20Hz 轮询（可被 stop 取消）
 *   - 保留 on_fusion / on_vehicle_state / on_road_geometry 持久回调
 *   - 驾驶模式状态机 + 路线变道 + Frenet 规划逻辑原样搬入 run()
 *
 * 订阅 fusion/localization → 发布 planning/trajectory
 *
 * NodePlugin 接口，编译为 libplanning_node.so。
 *
 * 采用 CoroutineTask（线程池 resume）：节点做重计算（Frenet 轨迹规划），同步 resume 会阻塞
 * 消息总线分发线程导致 drops，故改用线程池 resume。
 * flowcoro 核心库为 header-only（INTERFACE），子项目已 include 其头文件目录，
 * 故只需 FLOWCORO_INTEGRATION 定义 + -fcoroutines，无需额外链接 flowcoro 库。
 */
#include "node_plugin.h"
#include "topic_registry.h"
#include "state_machine.h"
#include "scenario_loader.h"
#include "road_geometry.h"
#include "traffic_light.h"
#include "adas_msgs_gen.h"   /* ObstacleList_deserialize */
#include "piecewise_jerk_qp.h"
#include <cmath>  /* std::isfinite（smooth 失败降级判定） */
#include "planning_speed_smooth.h"
#include "planning_tl_stop.h"
#include "road_speed_policy.h"
#include "trajectory_validity.h"
#include "frenet_failure_policy.h"
#include "json_int_policy.h"

#include "coroutine_task.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "clock_service.h"
#include "planning_coordinates.h"
#include "traj_safety.h"   /* W3 诊断：轨迹扫掠碰撞检查（Frenet 点测漏检薄障碍） */
#include "degrade_ladder.h"
#include "param_registry.h"
#include <cjson/cJSON.h>
#include <cmath>
#include <atomic>

#include "construction_zones.h"
#include "planning_ttc_candidate.h"   /* D2-06: TTC follow lead 候选选择 helper */
#include "planning_model_assist.h"    /* 方向四：模型 → planning 软建议（默认关闭） */
#include "planning_diffusion.h"       /* 大升级③：Diffusion 小规划器（默认关闭，规则兜底） */
#include "perception_fusion_core.h"
#include "route_join_policy.h"
#ifdef HAVE_FRENET
#include "frenet_bridge.h"
#include "st_graph.h"   /* ST 图 + DP 速度规划（planning 重生 M1，替代线性斜坡+override 堆） */
#else
#ifndef STG_A_LAT_MAX
#define STG_A_LAT_MAX 5.0  /* fallback constant when st_graph.h unavailable */
#endif
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

#include "planning_framework/scenario_manager.h"
#include "planning_framework/lane_follow_scenario.h"
#include "planning_framework/emergency_stop_scenario.h"
#include "planning_framework/valet_parking_scenario.h"
#include "planning_framework/commute_mission.h"
#include "planning_framework/park_out_scenario.h"
#include "planning_uturn.h"

namespace {

/* ── 节点本地状态 ───────────────────────────────────────────── */

struct PlanningContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* 反射式状态机：跟踪生命周期 */
    ReflectiveStateMachine sm{};

    /* 驾驶模式状态机（NA/ACC/CP/NP/NOA）：系统级功能仲裁, 由感知/定位/
     * 路况条件驱动升降级, 是 NOA 相对 LCC 的核心能力入口。 */
    ReflectiveStateMachine mode_sm{};
    uint64_t mode_last_check_us{0};
    uint64_t last_fusion_us{0};      /* fusion 消息到达的单调时间戳（模式降级用） */
    uint64_t last_plan_us{0};        /* 上次规划调度的单调时间戳（20Hz 限速用） */
    int      highway_ready{0};       /* ego_v 持续高于阈值一段时间 -> 视为高速工况 */
    double   highway_speed_timer{0.0};

    /* 导航状态（由 navigation_node 发布 navigation/path 驱动） */
    int               route_count{0};       /* 导航总步骤数（来自 route_status） */
    int               route_next_idx{0};    /* 下一条待触发步骤索引（来自 route_status/route_step） */
    int               current_road_id{-1};  /* road/geometry 的 road_id（原子车道模型） */
    int               ref_road_id{-1};      /* road/ref_path 的 road_id（参考线起点所在路段） */
    volatile int      has_navigation{0};
    uint64_t          last_nav_us{0};
    /* 当前路线要求的目标车道索引。
     * 语义：-1=无目标（保持当前车道），0..N-1=目标车道索引（0=最左, N-1=最右）。
     * 旧约定（{-1=左, 0=无, +1=右}）已废弃，但 scenario JSON 中的旧值仍可通过
     * route_step_target_lane_to_idx() 兼容映射。 */
    int               route_target_lane{-1};
    double            route_target_speed{-1.0};/* 当前路线步骤要求的目标速度（-1 = 未设置/无改变，0 = 停车） */
    /* NOA Phase 3.2/3.3: 当前路线步骤类型 + branch_select 选中的 connecting_road id。
     * - route_type 持续下发到 control/monitor，供下游区分普通变道/分支选路/汇入。
     * - current_branch_id 用于 branch_select 后参考路径切换的几何参考（fallback 模式
     *   下无 esmini，仅作日志/可视化标识；HAVE_FRENET 模式下未来用于切换参考路径）。 */
    RouteStepType     route_type{ROUTE_LANE_CHANGE};
    int               current_branch_id{-1};

    /* NOA Phase 6 merge 闭环：从 scene/frame entities 采样主线来车，算前后 gap
     * 决策并入时机。entities 是世界坐标无 segment_id，用"前方同向行驶 + 主路 y 范围"
     * 近似筛选主线车辆。
     *
     * merge_state: 0=未在 merge, 1=等待 gap(跟车巡航), 2=gap 充足已下发并入
     * merge_gap_front/rear: 主路前后最近同向车的纵向间距(m)，1e9 表示无车
     * merge_min_gap: 触发并入所需最小前 gap(m)，默认 4s 时距对应距离
     * merge_hold_lane: gap 不足时暂保持的车道（不把 route_target_lane 下发给 control） */
    int    merge_state{0};
    double merge_gap_front{1e9};
    double merge_gap_rear{1e9};
    double merge_min_gap{30.0};
    int    merge_hold_lane{-1};  /* N 车道模型：-1=无, 0..N-1=暂存的目标车道 idx */
    volatile int has_scene_frame{0};

    /* Frenet 规划器 */
#ifdef HAVE_FRENET
    FrenetHandle* frenet{nullptr};
#else
    void*         frenet{nullptr};  /* unused stub */
#endif
    int           plan_count{0};
    uint64_t      ref_smooth_fallback_frames{0};  /* ⑮R2/R3: pjqp_smooth_2d 失败帧数（含降级发布与跳过发布），进 planning/debug */
    double        target_speed{0.0};

    /* 从 fusion/localization 或 vehicle/state 解析的最新状态。
     * vehicle/state（flowsim 真值）优先于 fusion/localization（EKF 估计），
     * 当 vehicle/state 近期到达时 on_fusion 不覆盖，避免 EKF 发散污染 ego 状态。 */
    double ego_x{0}, ego_y{0}, ego_z{0}, ego_v{0}, ego_heading{0}, ego_steer{0}, road_grade{0};
    /* 车参单一事实源 = 场景 ego 块（flowsim 随 vehicle/state 广播，on_vehicle_state 同步）。
     * 旧硬编码 2.8 与 physics 2.7 差 3.7% 导致掉头轨迹漂移（2026-08 修复）。 */
    double wheelbase{2.7};
    int    ego_lane_id{0};   /* 当前车道 ID（负=前进车道，正=对向车道，取自 vehicle/state）*/
    int    ref_path_update_pending{0}; /* 1=亟需在下一主循环 tick 更新参考路径（车道方向变化）*/
    volatile int has_fusion{0};
    uint64_t last_vstate_us{0};

    /* 从 vehicle/state 解析的障碍物位置（世界坐标） */
    /* 容量与 perception 发布的 ObstacleList.obstacles[128] 对齐（adas_msgs_gen.h
     * 生成的 ObstacleList.h 中 obstacles[128]）。直接用编译期常量避免运行时切片越界。 */
    static constexpr int kMaxObs = 128;
    double obs_x[kMaxObs]{}, obs_y[kMaxObs]{}, obs_z[kMaxObs]{};
    double obs_vx[kMaxObs]{}, obs_vy[kMaxObs]{};
    double obs_length[kMaxObs]{}, obs_width[kMaxObs]{};  /* Phase 3: +vy */
    double obs_height[kMaxObs]{}, obs_heading[kMaxObs]{};
    int8_t obs_lane_id[kMaxObs]{};  /* 感知计算的车道归属（从 perception/obstacles 提取） */
    uint8_t obs_type[kMaxObs]{};    /* 障碍物类型：OBJ_TYPE_VEHICLE / PEDESTRIAN / CYCLIST */
    float   obs_confidence[kMaxObs]{}; /* 置信度 */
    bool    obs_lane_match_hint[kMaxObs]{}; /* fusion 给的 obs_lane_match_hint (D2-06 消费；D2-07 fusion 写入) */
    /* 本帧感知障碍物的**权威个数**（= 最近一条 perception/obstacles 的 count）。
     * 只有前 obs_count 个槽位是有效障碍物；其余槽位被清零，坐标 (0,0) 只在
     * 数学上成立、**不代表"世界原点有个障碍物"**。
     * 2026-09-23 straight_road 复盘（两模式都实测到）：
     *   TTC follow: gap=20.0 (src=percept) -> 3.7 m/s (was 20.0)
     *   TTC follow: gap=19.7 (src=percept) -> 3.7 m/s (was 20.0) ... gap 递减
     * ego 起点 x=20 朝 -x，遍历全量槽位的 TTC 循环把未用槽的 (0,0) 当成"前方
     * 20m 的静止障碍物"→ 起步被压到 3.7 m/s 直到越过原点。（同一条 (0,0) 也进
     * 窄路会车/Frenet 注入/ST 图；forward_space 里那条 (0,0) 豁免说明作者知道
     * 零槽无效，但只在一处打了补丁——一个文件两套有效性语义。）
     * 所有消费 obs_* 的循环都必须用 obs_count 作上界（真值侧同 idiom：
     * truth_obs_count）。 */
    int obs_count{0};

    /* 真值障碍物缓存（vehicle/state 的 oidN/oxN/oyN/ovN，flowsim 上帝视角）。
     * 仅用于 TTC 安全兜底——感知链（perception/obstacles）漏检/停更时，
     * 本车道前车物理 gap 仍有依据可限速。主决策（变道/跟车）仍走感知链。 */
    static constexpr int kMaxTruthObs = 64;
    double truth_obs_x[kMaxTruthObs]{}, truth_obs_y[kMaxTruthObs]{};
    double truth_obs_vx[kMaxTruthObs]{};
    double truth_obs_len[kMaxTruthObs]{}, truth_obs_wid[kMaxTruthObs]{};
    double truth_obs_h[kMaxTruthObs]{};
    double truth_obs_z[kMaxTruthObs]{}, truth_obs_hdg[kMaxTruthObs]{};
    uint8_t truth_obs_is_facility[kMaxTruthObs]{};
    int    truth_obs_count{0};
    volatile int has_vstate{0};

    /* 配置参数 */
    double cfg_target_speed{15.0};
    double cfg_max_speed{20.0};
    double cfg_max_accel{4.0};
    double cfg_ref_path_length{5000.0};
    /* 车道边约束（2026-10-08 压线自锁修复）：发布轨迹的横向偏移必须让车身
     * 留在本车道内。safe_band = lane_width/2 - ego_half_width - guard，
     * guard 是车身与车道线之间保留的余量（0.20m）。 */
    double cfg_lane_edge_guard_m{0.20};
    double cfg_ego_half_width_m{1.00};
    /* 方向四：模型 → planning 软建议。默认 gain=0（关闭，零行为变化）。 */
    double cfg_model_assist_gain{0.0};
    double cfg_model_assist_min_conf{PLANNING_MODEL_ASSIST_CONF_MIN};
    /* 大升级③：Diffusion 小规划器混合增益。默认 0（关闭，零行为变化），
     * 打开后对 Frenet/ST 规则轨迹做锚定截断扩散精修，规则兜底硬边界
     * 见 planning_diffusion.h（偏离钳/速度比钳/端点不变/不可行回退）。 */
    double cfg_diffusion_gain{0.0};
    uint64_t diffusion_used_frames{0};
    uint64_t diffusion_fallback_frames{0};
    double assist_speed{0.0};
    double assist_confidence{0.0};
    uint64_t assist_last_us{0};
    double        ref_path_start_x{0.0};
    double        map_ref_x[128]{};
    double        map_ref_y[128]{};
    double        map_ref_s[128]{};
    double        map_ref_kappa[128]{};
    /* Per-point lane topology（ref_path 逐点携带）。map_ref_* 是规划侧
     * Catmull-Rom 加密后的点；拓扑取所在原始路段的 road_id/lane_count/
     * oneway/lane_width，用于跨路段/分叉时选对车道模型与参考线法向。 */
    int           map_ref_road_id[128]{};
    int           map_ref_lane_count[128]{};
    int           map_ref_oneway[128]{};
    double        map_ref_lane_width[128]{};
    int           map_ref_count{0};
    uint64_t      last_map_ref_us{0};
    int           on_return{0};
    /* route 终点停车（2026-08-15 陆家嘴）：ref_path 首点的 route_s + route
     * 总长 → 终点在 ST 视界内时注入 stop_s，DP 自动刹停在终点前 5m。
     * 旧行为：ref_path 到终点截断，车按巡航速度冲出 route 走廊 ~24m 后
     * 被 ROAD_GUARD 拽停。behavior 已下发 U-turn 时跳过（掉头轨迹接管）。 */
    double        route_total_s{-1.0};   /* road_end_x（route 累计长度） */
    double        map_ref_rs0{-1.0};     /* ref_path 首点的 route_s */
    double        map_ref_shift_d[128]{}; /* align_ref_path_step 对每个点施加的
                                           * 参考线平移在其左法向上的分量：
                                           * 该点坐标系 = 原路段中心线 + shift_d；
                                           * 车道中心偏移须减去它才不双计 */
    double        lane_ref_off[128]{};   /* lane_ref 点相对 map_ref 的横向偏移
                                          * （已含逐点拓扑 + shift 校正），供输出
                                          * points[].l 与控制层重建道路中心 */
    int           lane_model_road_id{-1};  /* 横向车道模型当前锁存的 road_id / 车道数 */
    int           lane_model_lane_count{-1};
    int           last_ref_topo_idx{-1};   /* 本 tick ego 投影点的 map_ref 拓扑索引（lane_ref 锚点） */
    bool          lane_anchor_taper{false}; /* 换路段时 lane_ref 从 ego 当前横向位置平滑收敛 */
    double        lane_anchor_taper_from{0.0};

    /* W1 目标车道中心参考线（lane_ref）：map_ref（道路中心线）每点沿法向平移
     * target_lane_offset 得到。Frenet 参考线用它，使 FOT 坐标系中 d=0 = 目标车道
     * 中心，恢复 kd>0 后代价函数自行权衡"贴车道中心 vs 避障"。
     * lane_ref_s 与 map_ref_s 相同（平行平移弧长不变）。 */
    double        lane_ref_x[128]{};
    double        lane_ref_y[128]{};
    double        lane_ref_s[128]{};
    double        lane_ref_kappa[128]{};
    int           lane_ref_count{0};

    double cfg_highway_speed_mps{13.0}; /* CP->NP 升级所需的持续速度阈值 (m/s) */

    /* 道路几何（可选弯道，来自场景文件 "road"；全零 = 直道，行为不变） */
    double curve_start_x{0};
    double curve_length_m{0};
    double curve_offset_m{0};
    int    lane_count{2};       /* 从 road/geometry 订阅获取 */
    double lane_width{3.5};     /* 从 road/geometry 订阅获取 */
    double road_speed_limit{20.0}; /* FlowSim 当前道路限速 */
    bool   speed_camera{false};    /* 当前道路有测速摄像头 */
    double ahead_kappa{0.0};       /* 前方约 40m 最大曲率 */
    int    road_oneway{0};   /* 道路单双向（road/geometry oneway 字段，W1 需要：单向路
                              * 全部车道都是本向，nearest_lane 不得强制右半幅） */

    /* D2-06: 车道级定位权威匹配（localization/lane_match 订阅） */
    struct {
        bool     valid{false};
        uint64_t llt_id{0};
        double   llt_s{0.0};
        double   llt_offset{0.0};
        double   llt_heading_err_rad{0.0};
        double   curvature{0.0};
        double   lane_width{3.5};
        uint64_t left_lanelet_id{0};
        uint64_t right_lanelet_id{0};
        uint32_t flags{0};
        int      road_id{0};
        int      lane_id{0};
        int      match_road_id{-1}; /* llt_id/llt_offset 权威所属路段（route
                                     * override+迟滞之后）；-1=旧生产者未带 */
        int      match_lane_id{0};
        uint64_t last_us{0};
    } lane_match;

    /* 变道圆弧曲率（固定方向盘 = 固定 kappa，2026-08）：
     * 变道轨迹生成时计算，回填后填给轨迹点，control kappa 前馈用 */
    double lane_change_kappa{0.0};
    int    lane_change_kappa_active{0};

    /* 红绿灯状态缓存（从 road/traffic_lights topic 获取，flowsim_node 发布）。
     * 解析统一走 include/traffic_light.h 的 traffic_lights_parse()（TL_CACHE_MAX
     * 即该头定义的 16），此处只存消费视图。
     * 缓存前方最近的红/黄灯，用于在 Frenet 障碍物数组中注入虚拟停止线墙。
     * 红灯/黄灯时注入一面跨车道宽度的静止"墙"，绿灯时不注入——
     * safety_control 现有的 TTC/brake 逻辑直接对虚拟墙生效，无需改安全层。 */
    double tl_x[TL_CACHE_MAX];         /* 停止线世界 x */
    double tl_y[TL_CACHE_MAX];         /* 停止线世界 y */
    double tl_lane_offset[TL_CACHE_MAX]; /* 前向参考系管辖半幅 */
    int    tl_state[TL_CACHE_MAX];     /* 主/直行 TrafficLightState */
    int    tl_has_left_arrow[TL_CACHE_MAX];
    int    tl_left_state[TL_CACHE_MAX];
    double tl_approach_heading[TL_CACHE_MAX];
    int    tl_has_approach_heading[TL_CACHE_MAX];
    double tl_remain_s[TL_CACHE_MAX];      /* 距相位切换剩余秒（黄灯判定输入） */
    double tl_left_remain_s[TL_CACHE_MAX];
    int    tl_count{0};
    volatile int has_traffic_lights{0};
    double environment_speed_factor{1.0};

    int tid{0};  /* scheduler task id */

    /* M2: 运动预测切入目标缓存 (来自 prediction/tracks) */
    struct PredCutinTarget {
        int object_id;
        double along;
        double lat;
        double rel_v;
        double prob_cutin;
        double t_enter;
    };
    PredCutinTarget pred_cutin_targets[16];
    int             pred_cutin_count{0};
    uint64_t        pred_cutin_rx_wall_us{0};  /* prediction/tracks 到达墙钟 */
    pthread_mutex_t pred_mutex;

    /* §9 轨迹拼接：上帧轨迹缓存 */
    /* W3 诊断：发布轨迹的扫掠碰撞命中计数（handoff §4.4 W3，详见 traj_safety.h）
     * 障碍物数组是块内局部变量，发布点看不到，故在喂 Frenet 时留一份副本。
     * 注意：这里是**当前**位置，不含 Frenet 内部的 2s 外推 —— 静态障碍（红灯虚拟墙、
     * 施工区）语义与 Frenet 完全一致，运动障碍差一个外推（那是 W4 的范畴）。 */
    double   frenet_obs_x[128], frenet_obs_y[128], frenet_obs_w[128], frenet_obs_l[128];
    double   frenet_obs_vx[128], frenet_obs_vy[128];
    int      frenet_obs_n;
    uint32_t traj_swept_hits;
    uint32_t traj_swept_hit_frames;
    uint32_t traj_swept_check_frames;   /* 真正执行过检查的帧数（区分"没检查"和"检查了没命中"） */
    uint32_t traj_swept_static_hits;    /* 只统计"静态 + 目标车道 + 近距"过滤后的命中 */
    uint32_t traj_swept_reject_frames;  /* 过滤后仍命中 → traj.valid=0 的帧数 */
    uint32_t traj_swept_dynamic_frames;      /* 有动态候选且执行检查的帧数（诊断） */
    uint32_t traj_swept_dynamic_hits;        /* 动态 + 目标车道 + 2s 视界过滤后的命中次数 */
    uint32_t traj_swept_dynamic_close_frames;/* 命中段落在 2s 内的帧数 */
    uint32_t traj_swept_dynamic_reject_frames;/* 动态命中 → traj.valid=0 的帧数 */
    Trajectory prev_traj;           /* 上帧发布的轨迹 */
    uint64_t prev_traj_stamp_us;    /* 上帧轨迹发布时间戳 */
    int stitch_skip_count;          /* 连续性跳过次数统计（>5%→FAIL） */
    int stitch_total_count;

    /* ── 被动超车变道状态（P1 替代 control 中被删除的 lc_state）。
     * 规划层自己决策变道时机，通过 trajectory 输出偏移，控制层只跟轨迹。
     * 状态机已拆到 behavior_planner_node，此处只消费 Behavior 指令。 */
    int    overtake_state{0};       /* 0=巡航, 1=左变道, 2=右变道（缓存 behavior.command） */
    double target_lane_offset{0.0}; /* 当前目标车道偏移 (m, 相对于道路中心) */
    int    committed_lane_idx{-1}; /* 巡航车道滞回锁存；-1 = 尚未采纳。变道中写入目标车道 */
    /* committed 翻转观测：区分归位变道（翻转时 beh_cmd=LEFT_CHANGE）
     * 与接缝重基线翻转（beh_cmd=CRUISE 且无 behavior reason）。 */
    int    prev_committed_lane_idx{-999};
    uint32_t committed_lane_changes{0};
    uint32_t committed_lane_last_change_seq{0};
    int    committed_lane_change_beh_cmd{-1};
    /* Frenet 失败/恢复状态机（frenet_failure_policy.h）：锚点/
     * 连续与累计失败/恢复观察计数/封顶值，execute 线程独占。
     * health 由另一线程读降级标志，走 atomic 镜像（旧口径
     * plain bool 跨线程读写是数据竞争）。 */
    flowengine::FrenetFailureTracker frenet_tracker{};
    std::atomic<bool> frenet_degraded_health{false};
    Behavior current_behavior{};    /* 最新 behavior 指令 */
    volatile int has_behavior{0};

    /* P1: perception/traversability 连续可通行走廊（车道内微调 Nudge） */
    bool     trav_valid{false};
    bool     trav_blocked{false};
    double   trav_corridor_center_y{0.0};
    double   trav_corridor_width_m{0.0};
    double   trav_nearest_obs_x{-1.0};
    uint64_t trav_last_us{0};

    /* UTurn 轨迹缓存：避免每帧重新生成 64 点轨迹（含 LOG 轰炸 + 前向积分）。
     * 首次进入 U-turn 状态时生成一次，后续帧复用。当 ego 偏离首点 > 2m 时重新生成。 */
    TrajectoryPoint uturn_cache[64];
    int    uturn_cache_n{0};
    double uturn_cache_ego_x{0.0}, uturn_cache_ego_y{0.0};  /* 生成时的 ego 位置 */

    /* 施工区（scene/frame 权威几何，可通行域硬约束）。
     * 旧实现掉头只认路沿 |y| + 感知前向静止障碍：感知丢墙 / 横向 |dy|<3 漏检时
     * forward_space 虚高 → 满舵弧扫进施工区。这里直接消费 flowsim 透传的
     * construction_zones，不依赖感知链路。 */
    static constexpr int kMaxCz = 8;
    double cz_x[kMaxCz]{};
    double cz_y[kMaxCz]{};
    double cz_len[kMaxCz]{};
    double cz_wid[kMaxCz]{};
    int    cz_count{0};

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct planning_Wrapper* task_wrapper{nullptr};

    /* Milestone M3: Scenario-Stage-Task 决策规划框架与开放空间泊车 */
    flowengine::planning::ScenarioManager       scenario_manager;
    flowengine::planning::LaneFollowScenario    lane_follow_scenario;
    flowengine::planning::EmergencyStopScenario emergency_stop_scenario;
    flowengine::planning::ParkOutScenario       park_out_scenario;
    flowengine::planning::ValetParkingScenario  valet_parking_scenario;
    flowengine::planning::ParkingGoal           parking_goal;
    flowengine::planning::ParkOutGoal           park_out;
    std::array<flowengine::planning::ParkingGoal, flowengine::planning::FrameContext::kMaxParkingSlots> parking_slots{};
    size_t                                      parking_slot_count{0};
    int                                         selected_slot_index{-1};
    flowengine::planning::ParkingGoal           active_parking_goal{};
    flowengine::planning::CommuteMission       commute;
    flowengine::planning::CommutePhase         commute_logged{flowengine::planning::CommutePhase::Outbound};
    bool                                        commute_return{false};
    static constexpr int kMaxSceneVeh = 64;
    double scene_veh_x[kMaxSceneVeh]{}, scene_veh_y[kMaxSceneVeh]{}, scene_veh_z[kMaxSceneVeh]{};
    double scene_veh_h[kMaxSceneVeh]{}, scene_veh_vx[kMaxSceneVeh]{}, scene_veh_vy[kMaxSceneVeh]{};
    double scene_veh_len[kMaxSceneVeh]{}, scene_veh_wid[kMaxSceneVeh]{};
    int    scene_veh_count{0};
    std::string active_scenario_name{"LANE_FOLLOW"};
    std::string active_stage_name{"CRUISE"};
};

PlanningContext g;

/* 障碍物过滤与传递给 Frenet 规划器的空间范围 */
#define OBS_MIN_DX_M      (-10.0)   /* 忽略已经落后 ego 超过此距离的障碍物 */
#define OBS_MAX_DX_M      120.0     /* 忽略前方超过此距离的障碍物 */
#define OBS_MAX_ABS_Y_M     6.0     /* 忽略横向距离超出道路范围的障碍物 */
#define OBSTACLE_WIDTH_M    2.0     /* 默认障碍物宽度 (m) */
#define OBSTACLE_LENGTH_M   4.6     /* 默认障碍物长度 (m) */

/* 驾驶模式仲裁常量 */
#define MODE_CHECK_INTERVAL_US   1000000ULL  /* 每 1s 检查一次模式升降级条件 */
#define FUSION_STALE_TIMEOUT_US  1500000ULL  /* 定位超过此时长未更新 -> 判定条件丢失 */
#define HIGHWAY_SPEED_HOLD_S     3.0          /* 速度需持续高于阈值这么久才算"高速工况" */

/**
 * 驾驶模式转移守卫：把真实感知/定位/路况条件接到状态机上，
 * 而不是无条件放行——这是把"演示用状态机"变成"真正的模式仲裁器"的关键。
 *
 *   NA  -> ACC : 定位与车辆状态均已上线
 *   ACC -> CP  : 定位持续有效（车道居中所需的姿态/位置可信）
 *   CP  -> NP  : 达到并保持高速工况（导航加速辅助的 ODD 之一）
 *   NP  -> NOA : navigation/path 已上线（等效 HD 地图/路线规划可用）
 * 其余转移（降级/故障/退出）默认放行。
 */
static bool mode_transition_guard(void* task, StateId from, EventId event, StateId to) {
    (void)task; (void)from;
    StateId to_mode = SM_MODE_OF(to);
    if (event == SM_EVT_CONDITIONS_MET) {
        return g.has_fusion && g.has_vstate;
    }
    if (event == SM_EVT_MODE_UPGRADE) {
        switch (to_mode) {
            case SM_MODE_CP:  return g.has_fusion != 0;
            case SM_MODE_NP:
                /* 导航链路在线时放行 NP（路线步骤本身定义驾驶策略，
                 * 不应被 highway_ready 卡住——城市段也有路线指令如减速/
                 * 过红绿灯/匝道汇入）。导航未上线时仍保持高速工况守卫。 */
                if (g.has_navigation) return true;
                return g.highway_ready != 0;
            case SM_MODE_NOA: return g.has_navigation != 0;
            default: return true;
        }
    }
    return true;
}

/** 每个控制周期尝试驱动模式向上一级演进（受 guard 约束，条件不满足时静默保持）。 */
static void try_mode_progress(void) {
    StateId cur  = statem_current(&g.mode_sm);
    StateId mode = SM_MODE_OF(cur);
    EventId ev   = (mode == SM_MODE_NA) ? SM_EVT_CONDITIONS_MET : SM_EVT_MODE_UPGRADE;

    if (statem_send_event(&g.mode_sm, ev, NULL)) {
        char buf[32];
        statem_format_hierarchical(statem_current(&g.mode_sm), buf, sizeof(buf));
        LOG_INFO("planning", "driving mode -> %s", buf);
    }
}

/** 定位/车辆状态长时间未更新 -> 条件丢失，模式退回 NA（安全兜底）。 */
static void check_mode_downgrade(uint64_t now_us) {
    if (SM_MODE_OF(statem_current(&g.mode_sm)) == SM_MODE_NA) return;
    if (g.last_fusion_us != 0 && now_us - g.last_fusion_us > FUSION_STALE_TIMEOUT_US) {
        if (statem_send_event(&g.mode_sm, SM_EVT_CONDITIONS_LOST, NULL)) {
            LOG_WARN("planning", "fusion stale (%.1fs) -> driving mode downgraded to NA",
                     (double)(now_us - g.last_fusion_us) / 1e6);
        }
    }
}

static bool has_fresh_map_ref(void) {
    return g.map_ref_count >= 2 && g.last_map_ref_us != 0 &&
           clock_now_us() - g.last_map_ref_us < 500000ULL;
}

/** 按弧长找 ref_path 上最近点的 per-point lane topology 索引。 */
static int map_ref_topology_index(double s, int n_lanes, double lane_w,
                                  int *out_lane_count, int *out_oneway,
                                  double *out_lane_width) {
    if (g.map_ref_count <= 0) return -1;
    int best = 0;
    double best_d = 1e18;
    for (int i = 0; i < g.map_ref_count; i++) {
        const double d = std::fabs(g.map_ref_s[i] - s);
        /* 接缝对齐会产生同 s 的旧/新路段重复点，平局取后者（新路段） */
        if (d < best_d - 1e-9 || (std::fabs(d - best_d) <= 1e-9 && i > best)) {
            best_d = d;
            best = i;
        }
    }
    const int lc = g.map_ref_lane_count[best];
    const double lw = g.map_ref_lane_width[best];
    if (out_lane_count) *out_lane_count = (lc > 0) ? lc : n_lanes;
    if (out_oneway) *out_oneway = g.map_ref_oneway[best];
    if (out_lane_width) *out_lane_width = (lw > 1.0) ? lw : lane_w;
    return best;
}

static bool project_to_reference_path(double x, double y,
                                      double& out_s, double& out_d,
                                      double* out_ref_x = nullptr,
                                      double* out_ref_y = nullptr,
                                      double* out_heading = nullptr) {
    if (!has_fresh_map_ref()) return false;

    planning_coord::Projection projection;
    if (!planning_coord::project_to_path(
            x, y, g.map_ref_x, g.map_ref_y, g.map_ref_s,
            g.map_ref_count, projection)) return false;
    out_s = projection.s;
    out_d = projection.d;
    if (out_ref_x) *out_ref_x = projection.ref_x;
    if (out_ref_y) *out_ref_y = projection.ref_y;
    if (out_heading) *out_heading = projection.heading;
    return true;
}

/* W1: 构建目标车道中心参考线（lane_ref）= map_ref 每点法向平移 target_lane_offset。
 * Frenet 规划器使用 lane_ref，使 d=0 即目标车道中心；kd>0 时 FOT 自行权衡
 * "贴车道中心 vs 避障"，planning 不再硬覆盖 d_out。
 * 无新鲜 map_ref 时 lane_ref_count 置 0，调用方回退到 map_ref/直线参考线逻辑。 */

/* 按 lane_ref 弧长 s 插值该点的 map_ref 横向偏移（points[].l 与控制层
 * 重建道路中心用）。lane_ref 不可用时回退 target_lane_offset。 */
static double lane_ref_offset_at_s(double s, double fallback_offset) {
    if (g.lane_ref_count < 2) return fallback_offset;
    int idx = 0;
    while (idx + 1 < g.lane_ref_count && g.lane_ref_s[idx + 1] < s) idx++;
    if (idx >= g.lane_ref_count - 1) idx = g.lane_ref_count - 2;
    const double s0 = g.lane_ref_s[idx], s1 = g.lane_ref_s[idx + 1];
    const double frac = (s1 > s0) ? std::max(0.0, std::min(1.0, (s - s0) / (s1 - s0))) : 0.0;
    return g.lane_ref_off[idx] + frac * (g.lane_ref_off[idx + 1] - g.lane_ref_off[idx]);
}

/* W1: 构建目标车道中心参考线（lane_ref）。
 *
 * 旧实现把整条 map_ref 统一平移一个当前车道偏移。接缝两侧路段的车道数 /
 * 参考线偏移不同（高架 8 车道中心 y=250 ↔ 匝道 2 车道中心 y=199.66，且
 * align_ref_path_step 已把远侧参考线平移过），统一偏移会把远侧车道中心
 * 整体错位 10m；自车过缝时 target 一帧跳 10m，轨迹/控制随之左右摇摆。
 *
 * 新实现逐点用自己的 lane 拓扑计算偏移：以 ego 投影点的目标车道为锚，
 * 沿 map_ref 向前/向后传播；换路段/换车道数时在新路段的合法车道里选
 * 世界坐标离上一目标车道中心最近的一条（等价于沿物理车道连续），并把
 * align_ref_path_step 的参考线平移量扣掉（lane_ref_off = lane_center_d -
 * map_ref_shift_d）。这样 lane_ref 在 2→8 / 8→2 接缝处只保留真实车道
 * 几何差（≤1.75m），不再出现 10m 参考系跳变。
 * 无逐点拓扑（旧生产者）时退回统一 target_lane_offset。 */
static void build_lane_reference(int anchor_idx, int anchor_lane) {
    g.lane_ref_count = 0;
    if (!has_fresh_map_ref() || g.map_ref_count < 2) return;
    const int n = g.map_ref_count;

    struct Topo { int lc; double lw; int ow; int rid; };
    auto topo_of = [&](int i) -> Topo {
        int c = g.map_ref_lane_count[i];
        double w = g.map_ref_lane_width[i];
        if (c < 1 || w < 1.0) {
            c = (g.lane_count >= 1) ? g.lane_count : 2;
            w = (g.lane_width > 1.0) ? g.lane_width : 3.5;
            return {c, w, g.road_oneway ? 1 : 0, -1};
        }
        return {c, w, g.map_ref_oneway[i] ? 1 : 0, g.map_ref_road_id[i]};
    };
    auto normal_at = [&](int i, double& nx, double& ny) {
        const int i0 = (i > 0) ? i - 1 : i;
        const int i1 = (i + 1 < n) ? i + 1 : i;
        const double tx = g.map_ref_x[i1] - g.map_ref_x[i0];
        const double ty = g.map_ref_y[i1] - g.map_ref_y[i0];
        const double len = hypot(tx, ty);
        if (len < 1e-9) { nx = 0.0; ny = 1.0; return; }
        nx = -ty / len;
        ny = tx / len;
    };
    auto lane_off_at = [&](int i, const Topo& t, int lane) -> double {
        const double side = planning_coord::lane_group_side_offset(t.lc, t.lw, t.ow != 0);
        return planning_coord::lane_center_d(lane, t.lc, t.lw, side) - g.map_ref_shift_d[i];
    };
    auto lane_world = [&](int i, const Topo& t, int lane,
                          double& wx, double& wy) {
        double nx = 0.0, ny = 1.0;
        normal_at(i, nx, ny);
        const double off = lane_off_at(i, t, lane);
        wx = g.map_ref_x[i] + off * nx;
        wy = g.map_ref_y[i] + off * ny;
    };
    auto clamp_lane = [](int lane, const Topo& t) {
        const int first = planning_coord::first_legal_lane(t.lc, t.ow != 0);
        const int last = t.lc - 1;
        return std::max(first, std::min(lane, last));
    };
    auto pick_continuous = [&](int i, const Topo& t, double ref_wx, double ref_wy) {
        const int first = planning_coord::first_legal_lane(t.lc, t.ow != 0);
        const int last = t.lc - 1;
        int best_lane = first;
        double best_d = 1e18;
        for (int cand = first; cand <= last; ++cand) {
            double wx = 0.0, wy = 0.0;
            lane_world(i, t, cand, wx, wy);
            const double d = hypot(wx - ref_wx, wy - ref_wy);
            if (d < best_d - 1e-6 ||
                (std::fabs(d - best_d) <= 1e-6 && cand > best_lane)) {
                best_d = d;
                best_lane = cand;
            }
        }
        return best_lane;
    };

    const bool have_anchor_topo =
        anchor_idx >= 0 && anchor_idx < n &&
        g.map_ref_lane_count[anchor_idx] >= 1 &&
        g.map_ref_lane_width[anchor_idx] > 1.0;
    if (!have_anchor_topo) {
        const double offset = g.target_lane_offset;
        for (int i = 0; i < n; ++i) g.lane_ref_off[i] = offset;
        for (int i = 0; i < n; ++i) {
            const int i0 = (i > 0) ? i - 1 : 0;
            const int i1 = (i < n - 1) ? i + 1 : n - 1;
            const double theta = atan2(g.map_ref_y[i1] - g.map_ref_y[i0],
                                       g.map_ref_x[i1] - g.map_ref_x[i0]);
            g.lane_ref_x[i] = g.map_ref_x[i] - offset * sin(theta);
            g.lane_ref_y[i] = g.map_ref_y[i] + offset * cos(theta);
        }
    } else {
        int lane_at[128]{};
        const Topo at = topo_of(anchor_idx);
        const int anchor_lane_c = clamp_lane(anchor_lane >= 0 ? anchor_lane : at.lc - 1, at);
        lane_at[anchor_idx] = anchor_lane_c;

        /* 向前传播 */
        Topo prev_t = at;
        int prev_lane = anchor_lane_c;
        double prev_wx = 0.0, prev_wy = 0.0;
        lane_world(anchor_idx, at, anchor_lane_c, prev_wx, prev_wy);
        for (int i = anchor_idx + 1; i < n; ++i) {
            const Topo t = topo_of(i);
            const bool changed = t.rid != prev_t.rid || t.lc != prev_t.lc ||
                                 t.ow != prev_t.ow ||
                                 std::fabs(t.lw - prev_t.lw) > 0.05;
            int lane = changed ? pick_continuous(i, t, prev_wx, prev_wy)
                               : clamp_lane(prev_lane, t);
            lane_at[i] = lane;
            lane_world(i, t, lane, prev_wx, prev_wy);
            prev_t = t;
            prev_lane = lane;
        }

        /* 向后传播（ego 后方几点；锚点已锁定） */
        prev_t = at;
        prev_lane = anchor_lane_c;
        lane_world(anchor_idx, at, anchor_lane_c, prev_wx, prev_wy);
        for (int i = anchor_idx - 1; i >= 0; --i) {
            const Topo t = topo_of(i);
            const bool changed = t.rid != prev_t.rid || t.lc != prev_t.lc ||
                                 t.ow != prev_t.ow ||
                                 std::fabs(t.lw - prev_t.lw) > 0.05;
            int lane = changed ? pick_continuous(i, t, prev_wx, prev_wy)
                               : clamp_lane(prev_lane, t);
            lane_at[i] = lane;
            lane_world(i, t, lane, prev_wx, prev_wy);
            prev_t = t;
            prev_lane = lane;
        }

        /* 每点偏移：先在各自拓扑网格上算 raw offset，再在拓扑切换处
         * 做 ~12 点（CR 加密后约 15m）平滑过渡。接缝两侧车道中心常有
         * 0.2~1.75m 几何差（如匝道 lane1 中心 y=236 ↔ 高架 lane7 237.75）；
         * 直接阶跃会让 control 为追 1.75m 横移打一把方向（道路连接处
         * 左右摇摆），渐进过渡则变成平顺的并线轨迹。 */
        double raw_off[128]{};
        for (int i = 0; i < n; ++i) {
            const Topo t = topo_of(i);
            raw_off[i] = lane_off_at(i, t, lane_at[i]);
        }
        constexpr int kTaperPts = 24;
        double off_s[128]{};
        off_s[0] = raw_off[0];
        int blend_total = 0, blend_t = 0;
        double blend_from = 0.0, blend_to = 0.0;
        for (int i = 1; i < n; ++i) {
            const bool jump = std::fabs(raw_off[i] - raw_off[i - 1]) > 0.5;
            if (jump) {
                blend_from = off_s[i - 1];
                blend_to = raw_off[i];
                blend_total = kTaperPts;
                blend_t = 0;
                off_s[i] = blend_from;
            } else if (blend_total > 0) {
                blend_t++;
                double w = (double)blend_t / (double)blend_total;
                w = w * w * (3.0 - 2.0 * w);
                off_s[i] = blend_to + (blend_from - blend_to) * (1.0 - w);
                if (blend_t >= blend_total) blend_total = 0;
            } else {
                off_s[i] = raw_off[i];
            }
        }
        if (g.lane_anchor_taper && anchor_idx >= 0 && anchor_idx < n) {
            const double to = off_s[anchor_idx];
            const double from = g.lane_anchor_taper_from;
            if (std::fabs(from - to) > 0.3) {
                /* 锚点之前的点（ego 身后）也必须用同一 from：否则 map_ref
                 * 前段用新路网格 offset（如 0）、锚点处突跳回 from（-2.0），
                 * lane_ref 在锚点前打折产生 0.2+ 的假 kappa 尖峰 → control
                 * 误判 MANEUVER 满舵。 */
                for (int i = 0; i <= anchor_idx; ++i) off_s[i] = from;
                for (int t = 0; t < kTaperPts && anchor_idx + t < n; ++t) {
                    double w = (double)(t + 1) / (double)kTaperPts;
                    w = w * w * (3.0 - 2.0 * w);
                    off_s[anchor_idx + t] = to + (from - to) * (1.0 - w);
                }
            }
        }
        for (int i = 0; i < n; ++i) {
            const double off = off_s[i];
            g.lane_ref_off[i] = off;
            double nx = 0.0, ny = 1.0;
            normal_at(i, nx, ny);
            g.lane_ref_x[i] = g.map_ref_x[i] + off * nx;
            g.lane_ref_y[i] = g.map_ref_y[i] + off * ny;
        }
    }
    for (int i = 0; i < n; i++) {
        if (i == 0) {
            g.lane_ref_s[i] = 0.0;
        } else {
            g.lane_ref_s[i] = g.lane_ref_s[i - 1] +
                hypot(g.lane_ref_x[i] - g.lane_ref_x[i - 1],
                      g.lane_ref_y[i] - g.lane_ref_y[i - 1]);
        }
    }
    g.lane_ref_count = n;
    planning_coord::compute_ref_kappa(g.lane_ref_x, g.lane_ref_y, g.lane_ref_s,
                               g.lane_ref_count, g.lane_ref_kappa);
#ifdef HAVE_FRENET
    frenet_set_reference_path(g.frenet, g.lane_ref_x, g.lane_ref_y, g.lane_ref_count);
#endif
}

/* 投影到目标车道中心参考线（lane_ref）。返回 false 表示 lane_ref 不可用。 */
static bool project_to_lane_reference(double x, double y,
                                      double& out_s, double& out_d) {
    if (g.lane_ref_count < 2) return false;
    planning_coord::Projection projection;
    if (!planning_coord::project_to_path(
            x, y, g.lane_ref_x, g.lane_ref_y, g.lane_ref_s,
            g.lane_ref_count, projection)) return false;
    out_s = projection.s;
    out_d = projection.d;
    return true;
}

/* 共享交通信号灯判定：结合来车朝向匹配（支持 E/W/N/S 四向十字）与前方左转意图（独立左转箭头相位） */
static bool traffic_light_evaluate_ahead(int index, double& dx_tl_out, int& eff_state_out,
                                         bool& is_left_turn_out,
                                         double* eff_remain_out = nullptr) {
    double ego_s = 0.0, ego_d = 0.0;
    double light_s = 0.0, light_d = 0.0;
    double ref_x = g.tl_x[index], ref_y = g.tl_y[index], path_h = g.ego_heading;
    double lat_dist = 0.0;
    is_left_turn_out = false;
    if (project_to_reference_path(g.ego_x, g.ego_y, ego_s, ego_d) &&
        project_to_reference_path(
            g.tl_x[index], g.tl_y[index], light_s, light_d, &ref_x, &ref_y, &path_h)) {
        dx_tl_out = light_s - ego_s;
        lat_dist = std::hypot(g.tl_x[index] - ref_x, g.tl_y[index] - ref_y);
        is_left_turn_out = traffic_light_detect_left_turn_ahead(
            g.map_ref_x, g.map_ref_y, g.map_ref_s, g.map_ref_count, light_s, 8.0, 48.0) != 0;
    } else {
        const double rx = g.tl_x[index] - g.ego_x;
        const double ry = g.tl_y[index] - g.ego_y;
        dx_tl_out = rx * std::cos(g.ego_heading) + ry * std::sin(g.ego_heading);
        lat_dist = std::fabs(-rx * std::sin(g.ego_heading) + ry * std::cos(g.ego_heading));
    }
    const double road_half_w = std::max(1, g.lane_count) * (g.lane_width > 1.0 ? g.lane_width : 3.5) * 0.5;
    if (!traffic_light_matches_route_tangent(
            g.tl_approach_heading[index], g.tl_has_approach_heading[index],
            g.tl_lane_offset[index], g.on_return, path_h, lat_dist, road_half_w)) {
        eff_state_out = TL_GREEN;
        return false;
    }
    eff_state_out = traffic_light_effective_state(
        g.tl_state[index], g.tl_has_left_arrow[index], g.tl_left_state[index],
        is_left_turn_out ? 1 : 0);
    if (eff_remain_out) {
        *eff_remain_out = (g.tl_has_left_arrow[index] && is_left_turn_out)
            ? g.tl_left_remain_s[index] : g.tl_remain_s[index];
    }
    /* 视界 120m：22m/s 黄灯在距线 112m 点亮，80m 视界下黄灯被看见时
     * 只剩 ~1.4s、且舒适刹停距离(82m)已大于剩余距离，判定被逼进
     * 两难区。120m 让黄灯一出现就进 ST 墙，剖面提前温和压速。 */
    return (dx_tl_out > 0.0 && dx_tl_out <= 120.0);
}

static bool traffic_light_stop_needed(int index, double& dx_tl_out, int& eff_state_out,
                                      double* eff_remain_out = nullptr) {
    bool is_left = false;
    if (!traffic_light_evaluate_ahead(index, dx_tl_out, eff_state_out, is_left,
                                      eff_remain_out)) {
        return false;
    }
    return (eff_state_out != TL_GREEN && eff_state_out != TL_FLASHING_GREEN);
}

/* 斑马线行人礼让 + 无左转箭头保护时的对向直行车 CPA 让行 */
static void evaluate_left_turn_and_crosswalk_yield(double& command_speed, double& yield_stop_s) {
    yield_stop_s = -1.0;
    const double cos_h = std::cos(g.ego_heading);
    const double sin_h = std::sin(g.ego_heading);

    // 1. 斑马线 / 路内横穿行人礼让
    for (int i = 0; i < g.obs_count; i++) {
        if (g.obs_type[i] != OBJ_TYPE_PEDESTRIAN) continue;
        if (!pf_same_elevation_layer(g.obs_z[i], g.ego_z)) continue;
        const double rx = g.obs_x[i] - g.ego_x;
        const double ry = g.obs_y[i] - g.ego_y;
        const double along = rx * cos_h + ry * sin_h;
        if (along <= 0.2 || along > 32.0) continue;
        const double lat = -rx * sin_h + ry * cos_h;
        const double lat_v = -g.obs_vx[i] * sin_h + g.obs_vy[i] * cos_h;
        bool conflict = (std::fabs(lat) <= 1.35);
        if (!conflict && std::fabs(lat) <= 7.0 && std::fabs(lat_v) > 0.15 && (lat * lat_v) < -0.05) {
            const double t_cross = -lat / lat_v;
            if (t_cross >= 0.0 && t_cross <= 3.2) conflict = true;
        }
        if (!conflict) continue;
        const double cap = std::max(0.0, (along - 5.5) / 2.5);
        if (cap < command_speed) command_speed = cap;
        if (along > 3.5) {
            const double stop_d = std::max(0.5, along - 4.5);
            if (yield_stop_s < 0.0 || stop_d < yield_stop_s) yield_stop_s = stop_d;
        }
    }

    // 2. 前方无左转保护信号时的对向直行车 CPA 让行
    if (!has_fresh_map_ref() || g.map_ref_count < 4) return;
    double ego_s = 0.0, ego_d = 0.0, ego_path_h = g.ego_heading;
    double rx0 = g.ego_x, ry0 = g.ego_y;
    if (!project_to_reference_path(g.ego_x, g.ego_y, ego_s, ego_d, &rx0, &ry0, &ego_path_h)) return;
    if (!traffic_light_detect_left_turn_ahead(
            g.map_ref_x, g.map_ref_y, g.map_ref_s, g.map_ref_count, ego_s, 6.0, 42.0)) {
        return;
    }
    // 判定是否存在保护性左转绿箭头（存在时不需让对向直行车）
    for (int ti = 0; ti < g.tl_count; ti++) {
        double dx_tl = 0.0;
        int eff_state = TL_GREEN;
        bool is_left = false;
        if (traffic_light_evaluate_ahead(ti, dx_tl, eff_state, is_left) &&
            is_left && g.tl_has_left_arrow[ti] && dx_tl <= 48.0) {
            if (eff_state == TL_GREEN || eff_state == TL_FLASHING_GREEN) return;
        }
    }
    // 找左转弯进入点 s_turn_start 与对向冲突点 (cx, cy)
    double s_turn_start = -1.0;
    double cx = 0.0, cy = 0.0, s_conflict = -1.0;
    for (int k = 0; k + 1 < g.map_ref_count; k++) {
        double ds = g.map_ref_s[k + 1] - g.map_ref_s[k];
        if (ds < 0.2 || g.map_ref_s[k] < ego_s || g.map_ref_s[k] > ego_s + 42.0) continue;
        double hk = atan2(g.map_ref_y[k + 1] - g.map_ref_y[k], g.map_ref_x[k + 1] - g.map_ref_x[k]);
        double dh = atan2(sin(hk - ego_path_h), cos(hk - ego_path_h));
        if (s_turn_start < 0.0 && dh > 0.22 && dh < 2.65) {
            s_turn_start = g.map_ref_s[k];
        }
        if (s_turn_start >= 0.0 && g.map_ref_s[k] >= s_turn_start + 8.0) {
            cx = g.map_ref_x[k];
            cy = g.map_ref_y[k];
            s_conflict = g.map_ref_s[k];
            break;
        }
    }
    if (s_conflict < 0.0) return;

    const double dist_ego_c = s_conflict - ego_s;
    if (dist_ego_c <= 2.5) return;
    const double t_ego = dist_ego_c / std::max(g.ego_v, 3.0);
    const double h_cos = std::cos(ego_path_h), h_sin = std::sin(ego_path_h);
    for (int i = 0; i < g.obs_count; i++) {
        if (g.obs_type[i] == OBJ_TYPE_PEDESTRIAN) continue;
        if (!pf_same_elevation_layer(g.obs_z[i], g.ego_z)) continue;
        const double spd = std::hypot(g.obs_vx[i], g.obs_vy[i]);
        if (spd < 1.5) continue;
        const double ux = g.obs_vx[i] / spd, uy = g.obs_vy[i] / spd;
        if (ux * h_cos + uy * h_sin > -0.5) continue;  /* 非对向来车 */
        const double proj_c = (cx - g.obs_x[i]) * ux + (cy - g.obs_y[i]) * uy;
        const double perp_c = std::fabs(-(cx - g.obs_x[i]) * uy + (cy - g.obs_y[i]) * ux);
        if (proj_c < -1.0 || proj_c > 55.0 || perp_c > 9.0) continue;
        const double t_obs = std::max(0.0, proj_c) / spd;
        if (t_obs <= t_ego + 3.0 && t_obs + 1.8 >= t_ego) {
            const double stop_at = std::max(0.5, (s_turn_start - ego_s) - 2.0);
            const double cap = std::max(0.0, stop_at * 0.4);
            if (cap < command_speed) command_speed = cap;
            if (yield_stop_s < 0.0 || stop_at < yield_stop_s) yield_stop_s = stop_at;
        }
    }
}

static void update_reference_path(double start_x, bool opposite = false) {
#ifdef HAVE_FRENET
    if (has_fresh_map_ref()) {
        frenet_set_reference_path(g.frenet, g.map_ref_x, g.map_ref_y, g.map_ref_count);
        g.ref_path_start_x = g.ego_x;
        return;
    }
    double wx[101], wy[101];
    const int ref_n = 101;
    double step = g.cfg_ref_path_length / (double)(ref_n - 1);
    /* 对向车道（lane_id > 0）：参考路径从右向左生成，heading = π，
     * 匹配 U-turn 后的反向行驶方向 */
    for (int i = 0; i < ref_n; i++) {
        wx[i] = opposite ? start_x - (double)i * step : start_x + (double)i * step;
        wy[i] = road_center_y(wx[i], g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    }
    frenet_set_reference_path(g.frenet, wx, wy, ref_n);
    g.ref_path_start_x = opposite ? start_x - g.cfg_ref_path_length : start_x;
#else
    (void)start_x;
    (void)opposite;
#endif
}

/**
 * Frenet→Cartesian 转换：将 (s, d) 沿参考路径映射回全局坐标。
 *
 * 参考路径由 update_reference_path() 构建：等间距沿 x 轴采样，
 * wy[i] = road_center_y(wx[i])。对每个 Frenet 输出点 (s, d)：
 *   1. 找到 s 对应的参考线段，线性插值得 (ref_x, ref_y)
 *   2. 由相邻参考点差分算 heading (theta)
 *   3. x = ref_x - d * sin(theta), y = ref_y + d * cos(theta)
 *   4. 由相邻点 heading 差分算 kappa
 *
 * @return true 成功，false 无效 s（超出参考路径范围或退化）
 */
static bool frenet_to_cartesian(double s, double d,
                                double& out_x, double& out_y,
                                double& out_heading, double& out_kappa) {
    /* W1: 优先用目标车道中心参考线（lane_ref）；无则回退 map_ref（道路中心）。 */
    const bool use_lane = (g.lane_ref_count >= 2);
    const bool use_map  = !use_lane && has_fresh_map_ref();
    if (use_lane || use_map) {
        const double* rx = use_lane ? g.lane_ref_x : g.map_ref_x;
        const double* ry = use_lane ? g.lane_ref_y : g.map_ref_y;
        const double* rs = use_lane ? g.lane_ref_s : g.map_ref_s;
        const double* rk = use_lane ? g.lane_ref_kappa : g.map_ref_kappa;
        const int     rn = use_lane ? g.lane_ref_count : g.map_ref_count;
        double total_s = rs[rn - 1];
        if (total_s <= 1e-6) return false;
        if (s < 0.0) s = 0.0;
        if (s > total_s) s = total_s;
        int idx = 0;
        while (idx + 1 < rn && rs[idx + 1] < s) idx++;
        if (idx >= rn - 1) idx = rn - 2;
        double s0 = rs[idx];
        double s1 = rs[idx + 1];
        double frac = (s1 > s0) ? ((s - s0) / (s1 - s0)) : 0.0;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        double rx0 = rx[idx];
        double ry0 = ry[idx];
        double rx1 = rx[idx + 1];
        double ry1 = ry[idx + 1];
        double ref_x = rx0 + frac * (rx1 - rx0);
        double ref_y = ry0 + frac * (ry1 - ry0);
        double dx = rx1 - rx0;
        double dy = ry1 - ry0;
        double theta = atan2(dy, dx);
        out_x = ref_x - d * sin(theta);
        out_y = ref_y + d * cos(theta);
        out_heading = theta;
        out_kappa = rk[idx] + frac * (rk[idx + 1] - rk[idx]);
        return true;
    }
    const int ref_n = 101;
    double step = g.cfg_ref_path_length / (double)(ref_n - 1);
    double ref_start = g.ref_path_start_x;

    /* s 超出 [0, cfg_ref_path_length] → 夹紧到端点 */
    if (s < 0.0) s = 0.0;
    if (s > g.cfg_ref_path_length) s = g.cfg_ref_path_length;

    int idx = (int)(s / step);
    if (idx < 0) idx = 0;
    if (idx >= ref_n - 1) idx = ref_n - 2;

    double frac = (s - (double)idx * step) / step;
    if (frac > 1.0) frac = 1.0;
    if (frac < 0.0) frac = 0.0;

    /* 参考点坐标 */
    double rx0 = ref_start + (double)idx * step;
    double rx1 = ref_start + (double)(idx + 1) * step;
    double ry0 = road_center_y(rx0, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    double ry1 = road_center_y(rx1, g.curve_start_x, g.curve_length_m, g.curve_offset_m);

    double ref_x = rx0 + frac * (rx1 - rx0);
    double ref_y = ry0 + frac * (ry1 - ry0);

    /* heading = 参考线切线方向 */
    double dx = rx1 - rx0;
    double dy = ry1 - ry0;
    double theta = atan2(dy, dx);

    /* kappa = 参考线曲率（road_center_curvature 已实现了 smoothstep 二阶导） */
    double kappa = 0.0;
    if (frac < 0.5) {
        kappa = road_center_curvature(rx0, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    } else {
        kappa = road_center_curvature(rx1, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    }

    /* Frenet→Cartesian：沿法向偏移 d */
    out_x = ref_x - d * sin(theta);
    out_y = ref_y + d * cos(theta);
    out_heading = theta;
    out_kappa = kappa;
    return true;
}

/* ═══════════════════════════════════════════════════════════════
 * 实车级三把方向掉头轨迹生成器（UTurnPlanner）
 *
 * 中国掉头操作规范（驾考标准）：
 *   1. 先向左打死方向盘，尝试一把完成掉头
 *   2. 若一把过不去（车头逼近对向路沿），向右打方向盘倒车调整
 *   3. 再向左打前进，直至车头能进入对向车道
 *
 * 路端空间不足时的倒车腾挪（人类司机正常操作）：
 *   Phase 0: 若前向空间 < 最小掉头半径（~12m），先直线倒车腾出空间
 *   → 再进入 Phase 1-5 正常掉头流程
 *
 * 自适应相位切换（基于车辆状态，非固定时间）：
 *   Phase 0 (可选): 直线倒车腾挪 → 腾出 ≥12m 前向空间
 *     切换条件：前向空间 ≥12m OR 倒车 ≥5s（安全上限）
 *   Phase 1: 直线重刹 → 掉头安全低速 (v ≤ 3.5 m/s)
 *   Phase 2-4: 多把方向（N-point，2026-08-04 重构）—— 人手式"不碰路边"：
 *     前进弧满舵（±0.6，去/返程都左打）以车身角点达 corner_limit 为界即收，
 *     倒车反打回撤到 |y|≤corridor 走廊，末把 heading 对准目标车道 ±0.10 且
 *     y 在目标车道半幅内即收。替代旧的固定角度（130°/170°）切换 —— 固定角度
 *     几何本身就把角点甩出路沿 0.12m，叠加执行偏差实测出沿 2.1m（2026-08-04）。
 *     （Python control_sim.py mode='multi' 扫参 72/72 PASS）
 *   Phase 5: 巡航 → 剩余点以目标速度直行填充
 *
 * 轨迹点 v 为负表示倒车（control 据此设 GEAR_REVERSE）。
 * 自行车模型与 flowsim physics.cpp 完全一致：
 *   yaw_rate = (speed / wheelbase) * tan(steer)
 *   heading += yaw_rate * dt
 *   x += speed * cos(heading) * dt
 *   y += speed * sin(heading) * dt
 * ═══════════════════════════════════════════════════════════════ */
/* 车身矩形 4 角点是否侵入任一施工区 AABB（可通行域硬约束，margin 外扩）。
 * 与 tools/control_sim.py _rect_hits_construction 一致。 */
static planning_uturn::UturnEnv make_uturn_env(void) {
    planning_uturn::UturnEnv env;
    env.cz_x = g.cz_x;
    env.cz_y = g.cz_y;
    env.cz_len = g.cz_len;
    env.cz_wid = g.cz_wid;
    env.cz_count = g.cz_count;
    env.curve_start_x = g.curve_start_x;
    env.curve_length_m = g.curve_length_m;
    env.curve_offset_m = g.curve_offset_m;
    env.lane_count = g.lane_count;
    env.lane_width = g.lane_width;
    env.road_oneway = g.road_oneway;
    env.cfg_target_speed = g.cfg_target_speed;
    return env;
}

static double construction_forward_space(double ego_x, double ego_y, double clearance) {
    return planning_uturn::construction_forward_space(
        make_uturn_env(), ego_x, ego_y, clearance);
}

static int generate_uturn_trajectory(TrajectoryPoint* points, int max_points,
                                     double ego_x, double ego_y, double ego_heading,
                                     double ego_speed, double wheelbase,
                                     double forward_space_m) {
    return planning_uturn::generate_trajectory(
        make_uturn_env(), points, max_points,
        ego_x, ego_y, ego_heading, ego_speed, wheelbase, forward_space_m);
}

/* ── fusion/localization 订阅回调 ───────────────────────────── */

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    /* cJSON parsing (fusion/localization now publishes cJSON) */
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    cJSON* root = cJSON_Parse(d);
    if (root) {
        /* vehicle/state 近期到达时不覆盖（同 behavior_planner 的修复） */
        uint64_t now = clock_now_us();
        bool vstate_recent = (g.last_vstate_us != 0 && now - g.last_vstate_us < 200000ULL);
        if (!vstate_recent) {
            cJSON* item;
            item = cJSON_GetObjectItem(root, "x");
            if (cJSON_IsNumber(item))       g.ego_x = item->valuedouble;
            item = cJSON_GetObjectItem(root, "y");
            if (cJSON_IsNumber(item))       g.ego_y = item->valuedouble;
            item = cJSON_GetObjectItem(root, "z");
            if (cJSON_IsNumber(item))       g.ego_z = item->valuedouble;
            item = cJSON_GetObjectItem(root, "grade");
            if (cJSON_IsNumber(item))       g.road_grade = item->valuedouble;
            item = cJSON_GetObjectItem(root, "v");
            if (cJSON_IsNumber(item))       g.ego_v = item->valuedouble;
            item = cJSON_GetObjectItem(root, "heading");
            if (cJSON_IsNumber(item))       g.ego_heading = item->valuedouble;
        }
        cJSON_Delete(root);
    }
    g.has_fusion = 1;
    g.last_fusion_us = clock_now_us();
}

/* ── vehicle/state 订阅 — 用 flowsim 真值覆盖 ego 位置 ── */
static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j;
    if ((j = cJSON_GetObjectItem(root, "x")) && cJSON_IsNumber(j))
        g.ego_x = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "y")) && cJSON_IsNumber(j))
        g.ego_y = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "z")) && cJSON_IsNumber(j))
        g.ego_z = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "road_grade")) && cJSON_IsNumber(j))
        g.road_grade = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "spd")) && cJSON_IsNumber(j))
        g.ego_v = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "hdg")) && cJSON_IsNumber(j))
        g.ego_heading = j->valuedouble;
    /* 实际前轮转角（flowsim vehicle/state 用 "st" 广播）。泊车完成判据
     * IsFinished() 需要它，旧实现从未填 vehicle_state.steering，门禁恒真。 */
    if ((j = cJSON_GetObjectItem(root, "st")) && cJSON_IsNumber(j))
        g.ego_steer = j->valuedouble;
    else if ((j = cJSON_GetObjectItem(root, "steer")) && cJSON_IsNumber(j))
        g.ego_steer = j->valuedouble;
    /* 车参同步：flowsim 广播（场景 ego 块配置了 wheelbase 才发） */
    if ((j = cJSON_GetObjectItem(root, "wheelbase")) && cJSON_IsNumber(j) && j->valuedouble > 0.0) {
        g.wheelbase = j->valuedouble;
    }
    if ((j = cJSON_GetObjectItem(root, "lane_id")) && cJSON_IsNumber(j)) {
        /* 量程先行（R5 残面）：1e308/2.9 不强转，损坏保留旧值 */
        int new_lane_id = g.ego_lane_id;
        if (!flowengine::json_int_in_range(j->valuedouble, -1000000,
                                           1000000, new_lane_id)) {
            new_lane_id = g.ego_lane_id;
        }
        /* 检测车道方向变化：负→正（U-turn 到对向车道）或正→负（掉头回前进车道）
         * 参考路径必须立即更新，否则 Frenet 规划器用正向路径生成反向轨迹。 */
        if ((g.ego_lane_id < 0 && new_lane_id > 0) ||
            (g.ego_lane_id > 0 && new_lane_id < 0)) {
            g.ref_path_update_pending = 1;
            LOG_WARN("planning", "lane_id sign change: %d -> %d, ref_path update pending",
                     g.ego_lane_id, new_lane_id);
        }
        g.ego_lane_id = new_lane_id;
    }
    g.last_vstate_us = clock_now_us();
    g.has_fusion = 1;

    /* 真值障碍物缓存（vehicle/state 的 oidN/oxN/oyN/ovN/ovyN）。
     * 仅用于 TTC 安全兜底——感知链（perception/obstacles）漏检/停更时，
     * 本车道前车物理 gap 仍有依据可限速，杜绝"FOLLOW 状态巡航速度追尾"
     * （2026-07 实测 entity6 追尾：TTC 感知链 0 次触发）。 */
    j = cJSON_GetObjectItem(root, "n_obs");
    if (cJSON_IsNumber(j)) {
        /* 量程先行（R5 残面）：损坏计数按 0（无真值障碍），不强转 */
        int n = flowengine::json_int_or(j->valuedouble, 0, 100000, 0);
        if (n > g.kMaxTruthObs) n = g.kMaxTruthObs;
        g.truth_obs_count = 0;
        for (int i = 0; i < n; i++) {
            char key[20];
            snprintf(key, sizeof key, "ox%d", i);
            cJSON* jx = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "oy%d", i);
            cJSON* jy = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "ov%d", i);
            cJSON* jv = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "ol%d", i);
            cJSON* jl = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "ow%d", i);
            cJSON* jw = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "oz%d", i);
            cJSON* jz = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "oh%d", i);
            cJSON* joh = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "ohdg%d", i);
            cJSON* jh = cJSON_GetObjectItem(root, key);
            snprintf(key, sizeof key, "ot%d", i);
            cJSON* jt = cJSON_GetObjectItem(root, key);
            if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) continue;
            /* 并发回调下 truth_obs_count 可被推过上界（2026-12-19
             * 合并波 UBSAN --multi 实测 idx=64 写穿 [64] 数组）：
             * 写前硬界，超额真值障碍丢弃不写穿。 */
            if (g.truth_obs_count >= g.kMaxTruthObs) break;
            const int idx = g.truth_obs_count;
            g.truth_obs_x[idx] = jx->valuedouble;
            g.truth_obs_y[idx] = jy->valuedouble;
            g.truth_obs_vx[idx] = cJSON_IsNumber(jv) ? jv->valuedouble : 0.0;
            g.truth_obs_len[idx] = cJSON_IsNumber(jl) ? jl->valuedouble : OBSTACLE_LENGTH_M;
            g.truth_obs_wid[idx] = cJSON_IsNumber(jw) ? jw->valuedouble : OBSTACLE_WIDTH_M;
            g.truth_obs_h[idx] = (cJSON_IsNumber(joh) && joh->valuedouble > 0.05) ? joh->valuedouble : 1.5;
            g.truth_obs_z[idx] = cJSON_IsNumber(jz) ? jz->valuedouble : 0.0;
            g.truth_obs_hdg[idx] = cJSON_IsNumber(jh) ? jh->valuedouble : 0.0;
            g.truth_obs_is_facility[idx] = 0;
            if (cJSON_IsString(jt) && jt->valuestring) {
                const char* t = jt->valuestring;
                /* Treat any non-dynamic object type as generic static facility OBB (no brittle tag allowlist) */
                const bool is_dynamic =
                    (strcmp(t, "car") == 0 || strcmp(t, "vehicle") == 0 ||
                     strcmp(t, "suv") == 0 || strcmp(t, "truck") == 0 ||
                     strcmp(t, "bus") == 0 || strcmp(t, "van") == 0 ||
                     strcmp(t, "pedestrian") == 0 || strcmp(t, "cyclist") == 0 ||
                     strcmp(t, "bicycle") == 0);
                if (!is_dynamic && t[0] != '\0') {
                    g.truth_obs_is_facility[idx] = 1;
                }
            }
            g.truth_obs_count++;
        }
    }
    cJSON_Delete(root);
}

/* ── perception/obstacles 订阅 — 解析障碍物（车体坐标系→世界坐标） ──── */

static void on_perception_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    ObstacleList list;
    if (ObstacleList_deserialize(&list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0)
        return;

    double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
    int n = 0;
    for (int i = 0; i < (int)list.count && n < g.kMaxObs; i++) {
        const Obstacle* o = &list.obstacles[i];
        const double ow = (o->width  > 0.05f) ? (double)o->width  : 0.0;
        const double ol = (o->length > 0.05f) ? (double)o->length : 0.0;
        /* A ramp/roadside wall is ~7m x 0.35m. DBSCAN publishes it as a
         * "car"; treating it as a lead vehicle stopped the ego 7.4m behind
         * the B1 ramp wall forever (gap never changes, no collision). Real
         * vehicles in this world are >=1.2m wide; keep pedestrians (short)
         * for safety/behavior consumers. */
        if (ow > 0.0 && ow < 0.8 && ol > 2.5) continue;
        /* 车体坐标系 → 世界坐标 */
        g.obs_x[n]  = g.ego_x + o->x * ch - o->y * sh;
        g.obs_y[n]  = g.ego_y + o->x * sh + o->y * ch;
        g.obs_z[n]  = g.ego_z + (double)o->z;
        g.obs_vx[n] = o->vx * ch - o->vy * sh;
        g.obs_vy[n] = o->vx * sh + o->vy * ch;
        g.obs_lane_id[n] = o->lane_id;
        g.obs_type[n]   = (uint8_t)o->type;
        g.obs_length[n] = ol;
        g.obs_width[n]  = ow;
        g.obs_height[n] = (double)o->height;
        g.obs_heading[n] = g.ego_heading + (double)o->heading;
        g.obs_confidence[n] = o->confidence;
        g.obs_lane_match_hint[n] = o->obs_lane_match_hint;  /* D2-06 */
        n++;
    }
    for (int i = n; i < g.kMaxObs; i++) {
        g.obs_x[i] = g.obs_y[i] = g.obs_z[i] = g.obs_vx[i] = g.obs_vy[i] = 0.0;
        g.obs_length[i] = g.obs_width[i] = g.obs_height[i] = g.obs_heading[i] = 0.0;
        g.obs_lane_id[i] = -1;
        g.obs_type[i] = 0;
        g.obs_confidence[i] = 0.0f;
        g.obs_lane_match_hint[i] = false;
    }
    g.obs_count = n;
    g.has_vstate = 1;
}

static void sync_parking_metadata_from_json(const cJSON* root) {
    if (!root) return;
    cJSON* jpg = cJSON_GetObjectItem(root, "parking_goal");
    if (jpg && cJSON_IsObject(jpg)) {
        g.parking_goal.enabled = true;
        cJSON* j = cJSON_GetObjectItem(jpg, "enabled");
        if (j && cJSON_IsBool(j)) g.parking_goal.enabled = cJSON_IsTrue(j);
        j = cJSON_GetObjectItem(jpg, "x");
        if (j && cJSON_IsNumber(j)) g.parking_goal.x = j->valuedouble;
        j = cJSON_GetObjectItem(jpg, "y");
        if (j && cJSON_IsNumber(j)) g.parking_goal.y = j->valuedouble;
        j = cJSON_GetObjectItem(jpg, "z");
        if (j && cJSON_IsNumber(j)) g.parking_goal.z = j->valuedouble;
        j = cJSON_GetObjectItem(jpg, "heading");
        if (j && cJSON_IsNumber(j)) g.parking_goal.heading = j->valuedouble;
        j = cJSON_GetObjectItem(jpg, "width");
        g.parking_goal.width = (j && cJSON_IsNumber(j)) ? j->valuedouble : 2.8;
        j = cJSON_GetObjectItem(jpg, "length");
        g.parking_goal.length = (j && cJSON_IsNumber(j)) ? j->valuedouble : 6.0;
    }

    cJSON* jpo = cJSON_GetObjectItem(root, "park_out");
    if (jpo && cJSON_IsObject(jpo)) {
        g.park_out.enabled = true;
        cJSON* j = cJSON_GetObjectItem(jpo, "enabled");
        if (j && cJSON_IsBool(j)) g.park_out.enabled = cJSON_IsTrue(j);
        j = cJSON_GetObjectItem(jpo, "slot_x");
        if (j && cJSON_IsNumber(j)) g.park_out.slot_x = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "slot_y");
        if (j && cJSON_IsNumber(j)) g.park_out.slot_y = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "slot_z");
        if (j && cJSON_IsNumber(j)) g.park_out.slot_z = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "slot_heading");
        if (j && cJSON_IsNumber(j)) g.park_out.slot_heading = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "exit_x");
        if (j && cJSON_IsNumber(j)) g.park_out.exit_x = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "exit_y");
        if (j && cJSON_IsNumber(j)) g.park_out.exit_y = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "exit_z");
        if (j && cJSON_IsNumber(j)) g.park_out.exit_z = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "exit_heading");
        if (j && cJSON_IsNumber(j)) g.park_out.exit_heading = j->valuedouble;
        j = cJSON_GetObjectItem(jpo, "corridor_width");
        g.park_out.corridor_width = (j && cJSON_IsNumber(j)) ? j->valuedouble : 6.0;
    }

    cJSON* jslots = cJSON_GetObjectItem(root, "parking_slots");
    if (jslots && cJSON_IsArray(jslots)) {
        size_t idx = 0;
        cJSON* slot_item = nullptr;
        cJSON_ArrayForEach(slot_item, jslots) {
            if (!cJSON_IsObject(slot_item) ||
                idx >= flowengine::planning::FrameContext::kMaxParkingSlots) {
                break;
            }
            flowengine::planning::ParkingGoal slot{};
            slot.enabled = true;
            cJSON* jf = cJSON_GetObjectItem(slot_item, "x");
            if (jf && cJSON_IsNumber(jf)) slot.x = jf->valuedouble;
            jf = cJSON_GetObjectItem(slot_item, "y");
            if (jf && cJSON_IsNumber(jf)) slot.y = jf->valuedouble;
            jf = cJSON_GetObjectItem(slot_item, "z");
            if (jf && cJSON_IsNumber(jf)) slot.z = jf->valuedouble;
            jf = cJSON_GetObjectItem(slot_item, "heading");
            if (jf && cJSON_IsNumber(jf)) slot.heading = jf->valuedouble;
            jf = cJSON_GetObjectItem(slot_item, "width");
            slot.width = (jf && cJSON_IsNumber(jf)) ? jf->valuedouble : 2.8;
            jf = cJSON_GetObjectItem(slot_item, "length");
            slot.length = (jf && cJSON_IsNumber(jf)) ? jf->valuedouble : 6.0;
            g.parking_slots[idx++] = slot;
        }
        g.parking_slot_count = idx;
    }

    cJSON* jcr = cJSON_GetObjectItemCaseSensitive(root, "commute_return");
    if (cJSON_IsBool(jcr)) g.commute_return = cJSON_IsTrue(jcr);

    if (g.park_out.enabled || g.parking_goal.enabled || g.parking_slot_count > 0) {
        g.scenario_manager.SetDebounceThreshold(1);
    }
}

/** 返程汇出点：落在当前 route 参考线上，朝向回家方向。 */
static void commute_exit_pose(double ego_x, double ego_y, double ego_z,
                              double& exit_x, double& exit_y,
                              double& exit_z, double& exit_h) {
    exit_x = ego_x - 6.0;
    exit_y = 0.0;
    exit_z = ego_z;
    exit_h = M_PI;
    if (g.map_ref_count < 2) return;

    int best = 0;
    double best_d = 1e18;
    for (int i = 0; i < g.map_ref_count; ++i) {
        double dx = g.map_ref_x[i] - ego_x;
        double dy = g.map_ref_y[i] - ego_y;
        double d = dx * dx + dy * dy;
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    const int i1 = (best + 1 < g.map_ref_count) ? best + 1 : best;
    const int i0 = (i1 == best && best > 0) ? best - 1 : best;
    double h = std::atan2(g.map_ref_y[i1] - g.map_ref_y[i0],
                          g.map_ref_x[i1] - g.map_ref_x[i0]);
    if (!g.on_return) h += M_PI;
    while (h > M_PI) h -= 2.0 * M_PI;
    while (h < -M_PI) h += 2.0 * M_PI;
    exit_h = h;
    /* Exit at the aisle point directly nearest the slot, not 6m down the
     * aisle. Slots sit side-by-side; an exit point offset along the aisle
     * makes the park-out arc turn immediately into the adjacent parked car
     * (observed at the office lot: slot 2 exit target 6m west clipped the
     * car in slot 1). Driving straight out to the aisle first, then turning
     * along it, clears the neighbouring bay. */
    exit_x = g.map_ref_x[best];
    exit_y = g.map_ref_y[best];
}

/* ── road/geometry 订阅回调（Phase 2 统一道路几何） ─────────── */
/* 从 flowsim_node 发布的 road/geometry topic 获取弯道参数，
 * 替代此前从 scenario_load() 读取弯道的冗余方式。
 * NOA route steps 由 navigation_node 在 navigation/path 下发。 */
static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    static int rg_count = 0;
    if (rg_count++ < 5 || rg_count % 50 == 0)
        LOG_INFO("planning", "[RG] recv road/geometry #%d size=%zu: %.80s", rg_count, (size_t)msg->data_size, d);
    cJSON* root = cJSON_Parse(d);
    if (root) {
        cJSON* item;
        if ((item = cJSON_GetObjectItem(root, "curve_start_x")))  g.curve_start_x = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "curve_length_m"))) g.curve_length_m = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "curve_offset_m"))) g.curve_offset_m = item->valuedouble;
        /* 整数字段量程先行（json_int_policy.h，与 behavior 同
         * 一批解析面）：旧口径 (int)valuedouble/valueint 先强转
         * 后查值域，1e308 在检查前已 UB。损坏值保留旧模型。 */
        item = cJSON_GetObjectItemCaseSensitive(root, "road_id");
        if (cJSON_IsNumber(item)) {
            int rid = 0;
            if (flowengine::json_int_in_range(item->valuedouble, -1,
                                              1000000, rid))
                g.current_road_id = rid;
        }
        if ((item = cJSON_GetObjectItem(root, "lane_count")) &&
            cJSON_IsNumber(item)) {
            int new_lc = 0;
            if (flowengine::json_int_in_range(item->valuedouble, 1, 64,
                                              new_lc)) {
                if (new_lc != g.lane_count)
                    LOG_WARN("planning", "[RG] lane_count UPDATE %d -> %d", g.lane_count, new_lc);
                g.lane_count = new_lc;
            }
        }
        if ((item = cJSON_GetObjectItem(root, "lane_width")))     g.lane_width = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "speed_limit")) &&
            cJSON_IsNumber(item) && item->valuedouble > 0.0) {
            g.road_speed_limit = item->valuedouble;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "speed_camera"))) {
            if (cJSON_IsBool(item)) g.speed_camera = cJSON_IsTrue(item);
            else if (cJSON_IsNumber(item)) g.speed_camera = item->valuedouble != 0.0;
        }
        if ((item = cJSON_GetObjectItem(root, "oneway"))) {
            int new_ow = -1;
            if (cJSON_IsBool(item)) new_ow = cJSON_IsTrue(item) ? 1 : 0;
            else if (cJSON_IsNumber(item))
                new_ow = flowengine::json_int_or(item->valuedouble, 0, 1, -1);
            if (new_ow >= 0) {
                if (new_ow != g.road_oneway)
                    LOG_WARN("planning", "[RG] oneway UPDATE %d -> %d", g.road_oneway, new_ow);
                g.road_oneway = new_ow;
            }
        }
        sync_parking_metadata_from_json(root);
        cJSON_Delete(root);
    } else {
        LOG_WARN("planning", "[RG] cJSON_Parse FAILED");
    }
}

static void on_road_ref_path(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* reverse = cJSON_GetObjectItemCaseSensitive(root, "reverse");
    if (cJSON_IsBool(reverse)) g.on_return = cJSON_IsTrue(reverse) ? 1 : 0;
    cJSON* jroad = cJSON_GetObjectItemCaseSensitive(root, "road_id");
    if (cJSON_IsNumber(jroad)) {
        int rid = 0;
        if (flowengine::json_int_in_range(jroad->valuedouble, -1, 1000000, rid))
            g.ref_road_id = rid;
    }
    cJSON* jend = cJSON_GetObjectItemCaseSensitive(root, "road_end_x");
    if (cJSON_IsNumber(jend)) g.route_total_s = jend->valuedouble;
    cJSON* points = cJSON_GetObjectItemCaseSensitive(root, "points");
    if (!cJSON_IsArray(points)) {
        cJSON_Delete(root);
        return;
    }
    int n = cJSON_GetArraySize(points);
    if (n > 128) n = 128;
    double raw_x[128]{};
    double raw_y[128]{};
    int raw_rid[128]{};
    int raw_lc[128]{};
    int raw_ow[128]{};
    double raw_lw[128]{};
    int raw_n = 0;
    double rs0 = -1.0;
    for (int i = 0; i < n; ++i) {
        cJSON* pt = cJSON_GetArrayItem(points, i);
        if (!cJSON_IsObject(pt)) continue;
        cJSON* jx = cJSON_GetObjectItemCaseSensitive(pt, "x");
        cJSON* jy = cJSON_GetObjectItemCaseSensitive(pt, "y");
        if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) continue;
        if (raw_n == 0) {
            cJSON* jrs = cJSON_GetObjectItemCaseSensitive(pt, "rs");
            if (cJSON_IsNumber(jrs)) rs0 = jrs->valuedouble;
        }
        raw_x[raw_n] = jx->valuedouble;
        raw_y[raw_n] = jy->valuedouble;
        cJSON* jr = cJSON_GetObjectItemCaseSensitive(pt, "road_id");
        cJSON* jlc = cJSON_GetObjectItemCaseSensitive(pt, "lane_count");
        cJSON* jow = cJSON_GetObjectItemCaseSensitive(pt, "oneway");
        cJSON* jlw = cJSON_GetObjectItemCaseSensitive(pt, "lane_width");
        /* 逐点整数字段量程先行，损坏落哨兵（同 behavior）。 */
        raw_rid[raw_n] = cJSON_IsNumber(jr)
            ? flowengine::json_int_or(jr->valuedouble, -1, 1000000, -1) : -1;
        raw_lc[raw_n] = cJSON_IsNumber(jlc)
            ? flowengine::json_int_or(jlc->valuedouble, 1, 64, 0) : 0;
        raw_ow[raw_n] = cJSON_IsBool(jow)
            ? (cJSON_IsTrue(jow) ? 1 : 0)
            : (cJSON_IsNumber(jow)
                   ? flowengine::json_int_or(jow->valuedouble, 0, 1, 0) : 0);
        raw_lw[raw_n] = cJSON_IsNumber(jlw) ? jlw->valuedouble : 0.0;
        raw_n++;
    }
    double raw_shift_d[128]{};
    flowengine::align_ref_path_step(raw_x, raw_y, raw_n, g.ego_x, g.ego_y,
                                    /*taper_far_side=*/false,
                                    /*force_far_side=*/g.on_return != 0,
                                    raw_shift_d);
    /* align 会把接缝远侧首点折到近侧末点坐标（同坐标重复点）。Catmull-Rom
     * 遇到 p1==p2 会把切线/点序弄出回摆（x 反向、法向翻转），lane_ref 在
     * 接缝前 2~3 个点被甩到 1.75m 外 → control 打满舵。压掉重复点，保留
     * 后出现的（新路段）拓扑。 */
    {
        int m = 0;
        for (int i = 0; i < raw_n; ++i) {
            if (m > 0 &&
                std::hypot(raw_x[i] - raw_x[m - 1], raw_y[i] - raw_y[m - 1]) < 0.25) {
                raw_x[m - 1] = raw_x[i];
                raw_y[m - 1] = raw_y[i];
                raw_rid[m - 1] = raw_rid[i];
                raw_lc[m - 1] = raw_lc[i];
                raw_ow[m - 1] = raw_ow[i];
                raw_lw[m - 1] = raw_lw[i];
                raw_shift_d[m - 1] = raw_shift_d[i];
                continue;
            }
            if (m != i) {
                raw_x[m] = raw_x[i];
                raw_y[m] = raw_y[i];
                raw_rid[m] = raw_rid[i];
                raw_lc[m] = raw_lc[i];
                raw_ow[m] = raw_ow[i];
                raw_lw[m] = raw_lw[i];
                raw_shift_d[m] = raw_shift_d[i];
            }
            m++;
        }
        raw_n = m;
    }
    int out_n = 0;
    if (raw_n >= 4 && raw_n <= 32) {
        /* Catmull-Rom 4x 加密（~5m 采样 → ~1.25m 平滑曲线），消除急弯/匝道折线弦差 */
        auto cr = [](double p0, double p1, double p2, double p3, double t) -> double {
            double t2 = t * t;
            double t3 = t2 * t;
            return 0.5 * ((2.0 * p1) + (-p0 + p2) * t +
                          (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t2 +
                          (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t3);
        };
        const int sub = 4;
        for (int i = 0; i < raw_n - 1 && out_n < 127; ++i) {
            int i0 = (i > 0) ? (i - 1) : 0;
            int i1 = i;
            int i2 = i + 1;
            int i3 = (i + 2 < raw_n) ? (i + 2) : (raw_n - 1);
            for (int k = 0; k < sub && out_n < 127; ++k) {
                double t = (double)k / (double)sub;
                g.map_ref_x[out_n] = cr(raw_x[i0], raw_x[i1], raw_x[i2], raw_x[i3], t);
                g.map_ref_y[out_n] = cr(raw_y[i0], raw_y[i1], raw_y[i2], raw_y[i3], t);
                g.map_ref_road_id[out_n] = raw_rid[i1];
                g.map_ref_lane_count[out_n] = raw_lc[i1];
                g.map_ref_oneway[out_n] = raw_ow[i1];
                g.map_ref_lane_width[out_n] = raw_lw[i1];
                g.map_ref_shift_d[out_n] = raw_shift_d[i1];
                out_n++;
            }
        }
        if (out_n < 128) {
            g.map_ref_x[out_n] = raw_x[raw_n - 1];
            g.map_ref_y[out_n] = raw_y[raw_n - 1];
            g.map_ref_road_id[out_n] = raw_rid[raw_n - 1];
            g.map_ref_lane_count[out_n] = raw_lc[raw_n - 1];
            g.map_ref_oneway[out_n] = raw_ow[raw_n - 1];
            g.map_ref_lane_width[out_n] = raw_lw[raw_n - 1];
            g.map_ref_shift_d[out_n] = raw_shift_d[raw_n - 1];
            out_n++;
        }
    } else {
        for (int i = 0; i < raw_n && i < 128; ++i) {
            g.map_ref_x[i] = raw_x[i];
            g.map_ref_y[i] = raw_y[i];
            g.map_ref_road_id[i] = raw_rid[i];
            g.map_ref_lane_count[i] = raw_lc[i];
            g.map_ref_oneway[i] = raw_ow[i];
            g.map_ref_lane_width[i] = raw_lw[i];
            g.map_ref_shift_d[i] = raw_shift_d[i];
        }
        out_n = raw_n;
    }
    double accum_s = 0.0;
    for (int i = 0; i < out_n; ++i) {
        if (i > 0) {
            accum_s += hypot(g.map_ref_x[i] - g.map_ref_x[i - 1],
                             g.map_ref_y[i] - g.map_ref_y[i - 1]);
        }
        g.map_ref_s[i] = accum_s;
    }
    g.map_ref_count = out_n;
    if (out_n >= 2) {
        g.last_map_ref_us = clock_now_us();
        planning_coord::compute_ref_kappa(g.map_ref_x, g.map_ref_y, g.map_ref_s,
                                   out_n, g.map_ref_kappa);
    }
    g.map_ref_rs0 = rs0;
    cJSON_Delete(root);
}

/* ── planning/behavior 订阅 — 接收行为规划指令 ──────────── */
static void on_planning_behavior(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    Behavior beh;
    if (Behavior_deserialize(&beh, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0) {
        static int desfail_count = 0;
        if (desfail_count++ < 3)
            LOG_WARN("planning", "[DBG_BEH] deserialize FAILED size=%zu", (size_t)msg->data_size);
        return;
    }
    g.current_behavior = beh;
    int prev_overtake = g.overtake_state;
    g.overtake_state = (beh.command == BEH_LEFT_CHANGE) ? 1 :
                       (beh.command == BEH_RIGHT_CHANGE) ? 2 :
                       (beh.command == BEH_U_TURN) ? 3 : 0;
    /* 掉头退出（overtake 3→其他）时清掉头轨迹缓存，下次掉头重新生成 */
    if (prev_overtake == 3 && g.overtake_state != 3) {
        g.uturn_cache_n = 0;
        LOG_INFO("planning", "[UTURN] exit overtake_state=%d → cache cleared", g.overtake_state);
    }
    g.has_behavior = 1;
    static int beh_recv_count = 0;
    if (beh_recv_count++ % 50 == 0 || beh.command == BEH_RIGHT_CHANGE || beh.command == BEH_LEFT_CHANGE) {
        LOG_WARN("planning", "[DBG_BEH] recv cmd=%d tgt_lane=%d tgt_spd=%.1f has_beh=%d",
                 (int)beh.command, (int)beh.target_lane_idx, (double)beh.target_speed, g.has_behavior);
    }
}

/* ── navigation/path 订阅回调（单轨导航驱动） ─────────────── */
/* 消息格式：
 *   route_status: {"type":"route_status","route_count":N,"next_idx":k}
 *   route_step  : {"type":"route_step","step_type":"lane_change|branch_select|merge", ...}
 */
static void on_navigation_path(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;

    cJSON* jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(jtype) || !jtype->valuestring) {
        cJSON_Delete(root);
        return;
    }

    g.last_nav_us = clock_now_us();

    if (strcmp(jtype->valuestring, "route_status") == 0) {
        cJSON* jcount = cJSON_GetObjectItemCaseSensitive(root, "route_count");
        cJSON* jnext = cJSON_GetObjectItemCaseSensitive(root, "next_idx");
        if (cJSON_IsNumber(jcount)) {
            int v = 0;
            if (flowengine::json_int_in_range(jcount->valuedouble, 0, 100000, v))
                g.route_count = v;
        }
        if (cJSON_IsNumber(jnext)) {
            int v = 0;
            if (flowengine::json_int_in_range(jnext->valuedouble, 0, 100000, v))
                g.route_next_idx = v;
        }
        g.has_navigation = (g.route_count > 0) ? 1 : 0;
        cJSON_Delete(root);
        return;
    }

    if (strcmp(jtype->valuestring, "route_step") != 0) {
        cJSON_Delete(root);
        return;
    }

    RouteStepType step_type = ROUTE_LANE_CHANGE;
    int target_lane = -1;
    double target_speed = -1.0;
    int branch_id = -1;
    int step_index = -1;
    double ego_x = g.ego_x;

    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "step_type");
    if (cJSON_IsString(j) && j->valuestring) {
        if (strcmp(j->valuestring, "branch_select") == 0) step_type = ROUTE_BRANCH_SELECT;
        else if (strcmp(j->valuestring, "merge") == 0)    step_type = ROUTE_MERGE;
        else if (strcmp(j->valuestring, "u_turn") == 0)   step_type = ROUTE_U_TURN;
    }
    j = cJSON_GetObjectItemCaseSensitive(root, "target_lane");
    if (cJSON_IsNumber(j))
        target_lane = flowengine::json_int_or(j->valuedouble, -1, 64, -1);
    j = cJSON_GetObjectItemCaseSensitive(root, "target_speed");
    if (cJSON_IsNumber(j)) target_speed = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(root, "branch_id");
    if (cJSON_IsNumber(j))
        branch_id = flowengine::json_int_or(j->valuedouble, -1, 100000, -1);
    j = cJSON_GetObjectItemCaseSensitive(root, "step_index");
    if (cJSON_IsNumber(j))
        step_index = flowengine::json_int_or(j->valuedouble, -1, 100000, -1);
    j = cJSON_GetObjectItemCaseSensitive(root, "ego_x");
    if (cJSON_IsNumber(j)) ego_x = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(root, "route_count");
    if (cJSON_IsNumber(j)) {
        int v = 0;
        if (flowengine::json_int_in_range(j->valuedouble, 0, 100000, v))
            g.route_count = v;
    }
    g.has_navigation = (g.route_count > 0) ? 1 : 0;
    if (step_index >= 0) g.route_next_idx = step_index + 1;

    g.route_type = step_type;
    switch (step_type) {
        case ROUTE_BRANCH_SELECT: {
            int lane = (target_lane != 0) ? target_lane : -1;
            g.route_target_lane = lane;
            g.current_branch_id = branch_id;
            g.route_target_speed = (target_speed > 0.0) ? target_speed : -1.0;
            update_reference_path(g.ego_x - 5.0, g.ego_lane_id > 0);
            LOG_INFO("planning", "NAV branch_select #%d @x=%.0f -> branch_id=%d lane=%d",
                     step_index, ego_x, branch_id, lane);
            break;
        }
        case ROUTE_MERGE: {
            int lane = (target_lane != 0) ? target_lane : 1;
            g.route_target_lane = lane;
            g.merge_hold_lane = lane;
            g.merge_state = 1;
            g.current_branch_id = -1;
            g.route_target_speed = (target_speed > 0.0) ? target_speed : g.cfg_max_speed;
            LOG_INFO("planning", "NAV merge #%d @x=%.0f -> lane=%d speed=%.1f wait_gap",
                     step_index, ego_x, lane, g.route_target_speed);
            break;
        }
        case ROUTE_U_TURN: {
            /* 掉头触发已统一到 behavior_planner（路端检测 + 状态机 + 冷却 +
             * COMPLETED 完成握手）。navigation 的 route u_turn 步骤仅作播报，
             * 不再直连 overtake_state —— 旧实现与 behavior 触发并存，构成
             * 双重触发：NAV 置位被下一条 behavior 消息无条件覆盖，掉头在
             * 触发边缘抖动（实测 7ms 内退出，2026-08-03）。 */
            LOG_INFO("planning", "NAV u_turn #%d @x=%.0f ignored — u-turn unified to behavior (overtake=%d)",
                     step_index, ego_x, g.overtake_state);
            break;
        }
        case ROUTE_LANE_CHANGE:
        default:
            g.route_target_lane = target_lane;
            g.current_branch_id = -1;
            if (target_speed >= 0.0) g.route_target_speed = target_speed;
            else                     g.route_target_speed = -1.0;
            LOG_INFO("planning", "NAV lane_change #%d @x=%.0f -> lane=%d speed=%.1f",
                     step_index, ego_x, target_lane, g.route_target_speed);
            break;
    }

    cJSON_Delete(root);
}

/* ── localization/lane_match 订阅 — 权威车道匹配（D2-06） ── */
static void on_lane_match(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;

    cJSON* j_val = cJSON_GetObjectItemCaseSensitive(root, "valid");
    cJSON* j_id = cJSON_GetObjectItemCaseSensitive(root, "llt_id");
    cJSON* j_s = cJSON_GetObjectItemCaseSensitive(root, "llt_s");
    cJSON* j_off = cJSON_GetObjectItemCaseSensitive(root, "llt_offset");
    cJSON* j_herr = cJSON_GetObjectItemCaseSensitive(root, "llt_heading_err_rad");
    cJSON* j_curv = cJSON_GetObjectItemCaseSensitive(root, "curvature");
    cJSON* j_lw = cJSON_GetObjectItemCaseSensitive(root, "lane_width");
    cJSON* j_lid = cJSON_GetObjectItemCaseSensitive(root, "left_lanelet_id");
    cJSON* j_rid = cJSON_GetObjectItemCaseSensitive(root, "right_lanelet_id");
    cJSON* j_flags = cJSON_GetObjectItemCaseSensitive(root, "flags");
    cJSON* j_road = cJSON_GetObjectItemCaseSensitive(root, "road_id");
    cJSON* j_lane = cJSON_GetObjectItemCaseSensitive(root, "lane_id");

    g.lane_match.valid = (j_val && cJSON_IsNumber(j_val) && j_val->valuedouble > 0.5);
    /* id 族量程先行（R5 残面）：损坏落 0/-1 哨兵，不强转 */
    if (j_id && cJSON_IsNumber(j_id)) g.lane_match.llt_id = flowengine::json_u64_or(j_id->valuedouble, 0);
    if (j_s && cJSON_IsNumber(j_s)) g.lane_match.llt_s = j_s->valuedouble;
    if (j_off && cJSON_IsNumber(j_off)) g.lane_match.llt_offset = j_off->valuedouble;
    if (j_herr && cJSON_IsNumber(j_herr)) g.lane_match.llt_heading_err_rad = j_herr->valuedouble;
    if (j_curv && cJSON_IsNumber(j_curv)) g.lane_match.curvature = j_curv->valuedouble;
    if (j_lw && cJSON_IsNumber(j_lw) && j_lw->valuedouble > 0.5) g.lane_match.lane_width = j_lw->valuedouble;
    if (j_lid && cJSON_IsNumber(j_lid)) g.lane_match.left_lanelet_id = flowengine::json_u64_or(j_lid->valuedouble, 0);
    if (j_rid && cJSON_IsNumber(j_rid)) g.lane_match.right_lanelet_id = flowengine::json_u64_or(j_rid->valuedouble, 0);
    if (j_flags && cJSON_IsNumber(j_flags)) g.lane_match.flags = flowengine::json_u32_or(j_flags->valuedouble, 0);
    if (j_road && cJSON_IsNumber(j_road)) g.lane_match.road_id = flowengine::json_int_or(j_road->valuedouble, -1, 1000000, -1);
    if (j_lane && cJSON_IsNumber(j_lane)) g.lane_match.lane_id = flowengine::json_int_or(j_lane->valuedouble, -1000000, 1000000, 0);
    cJSON* j_mroad = cJSON_GetObjectItemCaseSensitive(root, "match_road_id");
    cJSON* j_mlane = cJSON_GetObjectItemCaseSensitive(root, "match_lane_id");
    g.lane_match.match_road_id = (j_mroad && cJSON_IsNumber(j_mroad))
                                     ? flowengine::json_int_or(j_mroad->valuedouble, -1, 1000000, -1) : -1;
    g.lane_match.match_lane_id = (j_mlane && cJSON_IsNumber(j_mlane))
                                     ? flowengine::json_int_or(j_mlane->valuedouble, -1000000, 1000000, 0) : 0;
    g.lane_match.last_us = clock_now_us();
    cJSON_Delete(root);
}

/* ── scene/frame 订阅回调 ─────────────────────────────────── */
/* 1) 施工区权威几何（每帧，掉头可通行域）
 * 2) NOA Phase 6 merge 闭环：主线来车前后 gap（仅 ROUTE_MERGE）
 *
 * entities 是世界坐标(x/y/vx/vy)，无 segment_id 字段。主线筛选启发式：
 *   - 类型为 car/suv/truck（排除 ego/pedestrian/tl/etc_gate/stop_line）
 *   - 同向行驶：vx > 2 m/s（主路车流方向，与 ego 一致）
 *   - 主路 y 范围：|y - ego_y| < 6m（粗略排除对向车道和匝道车）
 *
 * gap 计算：相对 ego 的纵向 dx = ent.x - ego_x
 *   - 前方车：dx > 0，取最近一辆的 dx 为 merge_gap_front
 *   - 后方车：dx < 0，取最近一辆的 |dx| 为 merge_gap_rear
 * 同时考虑相对速度：前车比 ego 慢则 gap 会缩小，用 TTC 加权 min_gap。 */
static void on_scene_frame(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;

    /* 施工区：始终解析（掉头可通行域不依赖 merge 状态 / 感知链路） */
    g.cz_count = construction_zones_parse_from_scene_root(
        root, g.cz_x, g.cz_y, g.cz_len, g.cz_wid, g.kMaxCz);
    sync_parking_metadata_from_json(root);

    const bool need_parking_entities =
        (g.park_out.enabled || g.parking_goal.enabled || g.parking_slot_count > 0);
    if (g.route_type != ROUTE_MERGE && !need_parking_entities) {
        /* 非 merge 且非泊车：施工区已更新，跳过 entities 解析（省 CPU） */
        g.has_scene_frame = 1;
        cJSON_Delete(root);
        return;
    }

    cJSON* entities = cJSON_GetObjectItem(root, "entities");
    if (!entities || !cJSON_IsArray(entities)) {
        cJSON_Delete(root);
        g.has_scene_frame = 1;
        return;
    }

    double gap_front = 1e9, gap_rear = 1e9;
    double ego_x = g.ego_x, ego_y = g.ego_y;
    const double MAINLINE_Y_TOL = 6.0;   /* 主路 y 容差(m) */
    const double SAMEDIR_VX_MIN = 2.0;   /* 同向最低速度(m/s) */
    int veh_idx = 0;

    cJSON* ent;
    cJSON_ArrayForEach(ent, entities) {
        cJSON* jtype = cJSON_GetObjectItem(ent, "type");
        if (!jtype || !cJSON_IsString(jtype)) continue;
        const char* t = jtype->valuestring;
        if (strcmp(t, "car") != 0 && strcmp(t, "suv") != 0 && strcmp(t, "truck") != 0) continue;

        cJSON* jx = cJSON_GetObjectItem(ent, "x");
        cJSON* jy = cJSON_GetObjectItem(ent, "y");
        cJSON* jvx = cJSON_GetObjectItem(ent, "vx");
        if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) || !cJSON_IsNumber(jvx)) continue;

        double ex = jx->valuedouble, ey = jy->valuedouble, evx = jvx->valuedouble;
        if (need_parking_entities && veh_idx < g.kMaxSceneVeh) {
            cJSON* jz = cJSON_GetObjectItem(ent, "z");
            cJSON* jh = cJSON_GetObjectItem(ent, "heading");
            cJSON* jvy = cJSON_GetObjectItem(ent, "vy");
            cJSON* jlen = cJSON_GetObjectItem(ent, "length");
            cJSON* jwid = cJSON_GetObjectItem(ent, "width");
            g.scene_veh_x[veh_idx] = ex;
            g.scene_veh_y[veh_idx] = ey;
            g.scene_veh_z[veh_idx] = cJSON_IsNumber(jz) ? jz->valuedouble : 0.0;
            g.scene_veh_h[veh_idx] = cJSON_IsNumber(jh) ? jh->valuedouble : 0.0;
            g.scene_veh_vx[veh_idx] = evx;
            g.scene_veh_vy[veh_idx] = cJSON_IsNumber(jvy) ? jvy->valuedouble : 0.0;
            g.scene_veh_len[veh_idx] = cJSON_IsNumber(jlen) ? jlen->valuedouble : OBSTACLE_LENGTH_M;
            g.scene_veh_wid[veh_idx] = cJSON_IsNumber(jwid) ? jwid->valuedouble : OBSTACLE_WIDTH_M;
            veh_idx++;
        }

        if (g.route_type != ROUTE_MERGE) continue;
        if (evx < SAMEDIR_VX_MIN) continue;                 /* 仅同向来车 */
        if (fabs(ey - ego_y) > MAINLINE_Y_TOL) continue;    /* 仅主路 y 范围 */

        double dx = ex - ego_x;
        if (dx > 0.0 && dx < gap_front) gap_front = dx;
        else if (dx < 0.0 && -dx < gap_rear) gap_rear = -dx;
    }
    if (need_parking_entities) {
        g.scene_veh_count = veh_idx;
    }
    cJSON_Delete(root);

    if (g.route_type == ROUTE_MERGE) {
        g.merge_gap_front = gap_front;
        g.merge_gap_rear  = gap_rear;
    }
    g.has_scene_frame = 1;
}

/* ── road/traffic_lights 订阅回调（Phase 2 红绿灯） ────────── */
/* 从 flowsim_node 发布的 road/traffic_lights topic 获取红绿灯状态。
 * JSON 格式: {"lights":[{"id":0,"x":100.0,"y":-12.0,"lane_offset":-1.75,
 *                         "state":"red","remain_s":12.3},...]}
 * x/y 是世界停止线，lane_offset 是前向参考系管辖半幅。
 * 缓存后供 Frenet 障碍物注入逻辑读取。 */
static void on_traffic_lights(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    TrafficLightCache c;
    traffic_lights_parse((const char*)((const uint8_t*)message_bus_message_data(msg)), &c);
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
        g.tl_remain_s[i]             = c.remain_s[i];
        g.tl_left_remain_s[i]        = c.left_remain_s[i];
    }

}

static void on_environment_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* visibility = cJSON_GetObjectItemCaseSensitive(root, "visibility_m");
    cJSON* weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    double factor = 1.0;
    if (cJSON_IsNumber(visibility)) {
        if (visibility->valuedouble < 50.0) factor = 0.4;
        else if (visibility->valuedouble < 100.0) factor = 0.55;
        else if (visibility->valuedouble < 200.0) factor = 0.7;
    }
    if (cJSON_IsString(weather) &&
        (strcmp(weather->valuestring, "rain") == 0 ||
         strcmp(weather->valuestring, "snow") == 0)) {
        factor = std::min(factor, 0.75);
    }
    g.environment_speed_factor = factor;
    cJSON_Delete(root);
}

/* ── 协程任务 ────────────────────────────────────────────────── */

static ClockLockstepSlot g_lockstep = {-1, 0};

class PlanningTask : public CoroutineTask {
public:
    PlanningTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport) {
        transport_ = transport;
    }

    /* 在 Trajectory 上按时间插值。
     * 返回距离 t_rel_us 最近的两个点的线性插值。 */
    static bool traj_interpolate(const Trajectory* traj, uint32_t t_rel_us,
                                  double* x, double* y, double* heading,
                                  double* v, double* a) {
        if (!traj || traj->point_count == 0) return false;
        uint32_t n = traj->point_count;

        /* 找到最后一个 t <= target 的点 */
        int idx = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (traj->points[i].t_rel_us <= t_rel_us) idx = (int)i;
        }

        if (idx >= (int)n - 1) {
            /* 超出轨迹末端，用最后一个点 */
            *x = (double)traj->points[n-1].x;
            *y = (double)traj->points[n-1].y;
            *heading = (double)traj->points[n-1].heading;
            *v = (double)traj->points[n-1].v;
            *a = (double)traj->points[n-1].a;
            return true;
        }

        const TrajectoryPoint* p0 = &traj->points[idx];
        const TrajectoryPoint* p1 = &traj->points[idx+1];
        double dt = (double)(p1->t_rel_us - p0->t_rel_us);
        double frac = (dt > 0) ? (double)(t_rel_us - p0->t_rel_us) / dt : 0.0;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;

        *x = (double)p0->x + frac * ((double)p1->x - (double)p0->x);
        *y = (double)p0->y + frac * ((double)p1->y - (double)p0->y);
        *heading = (double)p0->heading + frac * ((double)p1->heading - (double)p0->heading);
        *v = (double)p0->v + frac * ((double)p1->v - (double)p0->v);
        *a = (double)p0->a + frac * ((double)p1->a - (double)p0->a);
        return true;
    }

protected:
    Task run() override {
        /* 参考路径: 长直线（左车道中心 y=-1.75）。运行时间较长时，ego 会开出
         * 初始路径范围；接近末端时向前滑动 reference path，避免 Frenet 插值越界
         * 导致 planning 线程挂掉。 */
        update_reference_path(0.0);

        /* BusQueueBridge 常驻订阅，替代 select_for 每次循环反复注册/退订 */
        BusQueueBridge plan_bridge(bus(),
            {TOPIC_FUSION_LOCALIZATION, TOPIC_PERCEPTION_OBSTACLES,
             TOPIC_ROAD_GEOMETRY, TOPIC_ROAD_REF_PATH});

        while (!should_stop()) {
            /* recv_any_for: 等待 fusion、障碍物或道路几何更新触发规划，50ms 超时兜底 */
            if (!clock_lockstep_sync(&g_lockstep, 100)) {
                LOG_ERROR("planning", "lock-step sync failed — explicit stop, not running unsynchronized");
                break;
            }
            (void)co_await plan_bridge.recv_any_for(50000);
            if (should_stop()) break;

            /* 20Hz rate limit */
            uint64_t _plan_now = clock_now_us();
            if (_plan_now - g.last_plan_us < 50000) continue;
            g.last_plan_us = _plan_now;

            /* §11.2: heartbeat 上报 — monitor_node 的 degrade_supervisor_tick 据此检测超时 */
            degrade_supervisor_record_heartbeat("planning_node", (int64_t)(clock_now_monotonic_wall_us() / 1000));

            if (!g.has_fusion) continue;

            /* 参数热重载（三处之三）：漏了这步，注册了也改不动，只能重启。 */
            g.cfg_lane_edge_guard_m = param_get_float("planning.lane_edge_guard_m");
            g.cfg_ego_half_width_m  = param_get_float("planning.ego_half_width_m");
            g.cfg_model_assist_gain = param_get_float("planning.model_assist");
            g.cfg_model_assist_min_conf = param_get_float("planning.model_assist_min_conf");
            g.cfg_diffusion_gain = param_get_float("planning.diffusion_gain");

            /* ── 驾驶模式仲裁：周期性检查条件，尝试升级；定位丢失时立即降级 ── */
            uint64_t now_us = clock_now_us();
            g.highway_ready = (g.ego_v >= g.cfg_highway_speed_mps) &&
                               (g.highway_speed_timer >= HIGHWAY_SPEED_HOLD_S);
            if (g.ego_v >= g.cfg_highway_speed_mps) g.highway_speed_timer += 0.05;
            else                                    g.highway_speed_timer = 0.0;

            check_mode_downgrade(now_us);
            if (now_us - g.mode_last_check_us >= MODE_CHECK_INTERVAL_US) {
                try_mode_progress();
                g.mode_last_check_us = now_us;
            }

            /* 路线触发由 navigation_node 完成；planning 只消费 navigation/path。 */

            /* 参考路径更新：车道方向变化（U-turn 完成）时立即重建参考路径
             *   负→正（对向车道）：ref_path 从右向左生成，匹配反向行驶方向
             *   正→负（回到前进车道）：ref_path 从左向右生成，恢复正常行驶 */
            if (g.ref_path_update_pending) {
                g.ref_path_update_pending = 0;
                bool opposite = (g.ego_lane_id > 0);
                double start_x = opposite ? g.ego_x + g.cfg_ref_path_length * 0.5
                                          : fmax(g.ego_x - 50.0, 0.0);
                update_reference_path(start_x, opposite);
                LOG_WARN("planning", "ref_path rebuilt for lane_id=%d opposite=%d start_x=%.0f..%.0f",
                         g.ego_lane_id, opposite ? 1 : 0,
                         opposite ? start_x - g.cfg_ref_path_length : start_x,
                         opposite ? start_x : start_x + g.cfg_ref_path_length);
            }

            /* 参考路径滑动：根据行驶方向（lane_id 符号）前移/后移
             *   前进车道（lane_id < 0）：ego_x 递增，路径向右滑动
             *   对向车道（lane_id > 0）：ego_x 递减，路径向左滑动
             * 对向车道的参考路径覆盖 [ref_path_start_x, ref_path_start_x + ref_path_length]，
             * "前方"方向是 x 递减（从高 x 到低 x），故 ego 应位于高 x 端（路径末端）。
             * 滑动条件：ego 接近路径低 x 端（< 20% 位置）时，将路径末端前移到 ego 附近。 */
            bool opposite = (g.ego_lane_id > 0);
            if (opposite) {
                if (g.ego_x < g.ref_path_start_x + g.cfg_ref_path_length * 0.2) {
                    /* 对向车道：路径覆盖 [ref_path_start_x, ref_path_start_x + ref_path_length]，
                     * "前方"是 x 递减方向，ego 应位于路径末端（高 x 端）。
                     * ego 到达低 x 端（<20%）时，把路径末端移到 ego 前方 50m。 */
                    double new_start = g.ego_x + 50.0;
                    update_reference_path(new_start, true);
                    LOG_INFO("planning", "ref path shifted (opposite) to x=%.0f..%.0f",
                             new_start - g.cfg_ref_path_length, new_start);
                }
            } else {
                if (g.ego_x > g.ref_path_start_x + g.cfg_ref_path_length * 0.8) {
                    double new_start = g.ego_x - 50.0;
                    if (new_start < 0.0) new_start = 0.0;
                    update_reference_path(new_start, false);
                    LOG_INFO("planning", "reference path shifted to x=%.0f..%.0f",
                             g.ref_path_start_x, g.ref_path_start_x + g.cfg_ref_path_length);
                }
            }

            /* ── 速度决策：behavior 是唯一来源（Apollo 原则）──
             * behavior_planner 拥有速度决策权：
             *   - CRUISE → cfg_cruise_speed（如 15.0）
             *   - FOLLOW → lead_speed 或 CTG 计算速度
             *   - STOP/YIELD/EMERGENCY → 0
             *   - LEFT_CHANGE/RIGHT_CHANGE → 变道速度
             *
             * planning 无条件消费 behavior 的 target_speed，不再只在 < command_speed 时覆盖。
             * 无 behavior 时回退到 scenario 默认 target_speed。
             * NOA route_target_speed 优先级最高（匝道限速/stop_at_red）。 */
            double command_speed;
            if (g.route_target_speed >= 0.0) {
                command_speed = g.route_target_speed;  /* NOA 路线步骤显式指定 */
            } else if (g.has_behavior && g.current_behavior.target_speed >= 0.0f) {
                command_speed = (double)g.current_behavior.target_speed;  /* behavior 决策 */
            } else {
                command_speed = g.target_speed;  /* scenario 默认 */
            }

        /* DBG: 打印 behavior 覆盖后的 command_speed */
        if (g.has_behavior && g.plan_count == 5) {
            LOG_WARN("planning", "[DBG_SPD] route_ts=%.1f g.ts=%.1f beh_cmd=%d beh_spd=%.1f cmd_spd=%.1f has_beh=%d",
                     g.route_target_speed >= 0.0 ? g.route_target_speed : -1.0,
                     g.target_speed,
                     g.has_behavior ? (int)g.current_behavior.command : -1,
                     g.has_behavior ? (double)g.current_behavior.target_speed : -1.0,
                     command_speed, g.has_behavior);
        }
            /* 方向四：模型软建议（model_assist gain>0 才生效；置信度低/过期自动回退）。
             * 放在安全夹紧之前 —— 模型建议先被 0.6×~1.2× 规则值夹住，再经下面的
             * cfg_max/road_limit/environment 上限；规则层仍是硬护栏。 */
            if (g.cfg_model_assist_gain > 0.0 && g.assist_last_us > 0 &&
                (clock_now_us() - g.assist_last_us) < 250000ULL) {
                command_speed = planning_model_assist_blend(
                    command_speed, g.assist_speed, g.assist_confidence,
                    g.cfg_model_assist_min_conf, g.cfg_model_assist_gain);
            }

            /* 安全夹紧：scenario JSON 的 target_speed 是"信任来源"，但安全上限不变量
             * 应在规划层就守住——任何来源的目标速度都不能超过 cfg_max_speed。
             *
             * 原 failsafe 分支（line 800）有此夹紧，主分支漏了。若 scenario 误写
             * target_speed: 50.0，规划层会原样下发，依赖 safety_control 的 TTC 限幅
             * 兜底——但 safety_control 假定上游 speed 已合理，不做绝对速度上限夹紧。
             * 这是安全分层架构里职责错位（上限夹紧应在最靠近数据源的层做）。 */
            /* 上限跟当前道路，不再用管线 max_speed=20 把高架压回 72 km/h。
             * 不超车夹到该路限速；超车看摄像头（1.2 倍或车技）。天气因子仍乘在顶上。 */
            g.ahead_kappa = flowengine::polyline_max_kappa(
                g.map_ref_x, g.map_ref_y, g.map_ref_count, 40.0);
            const double posted = (g.road_speed_limit > 0.5) ? g.road_speed_limit
                                                             : g.cfg_max_speed;
            const bool passing = (g.overtake_state == 1 || g.overtake_state == 2);
            /* 曲率帽走距离感知刹车剖面（80m horizon）：弯心限速不变，
             * 不再弯道一进 horizon 就全程爬行（左转 stagnation 回归）。 */
            double environment_max_speed = flowengine::command_cap_mps(
                posted, passing, g.speed_camera, 0.0);
            const double curve_cap = flowengine::polyline_curve_speed_cap(
                g.map_ref_x, g.map_ref_y, g.map_ref_count, 80.0);
            if (curve_cap < environment_max_speed)
                environment_max_speed = curve_cap;
            environment_max_speed *= g.environment_speed_factor;
            if (command_speed > environment_max_speed) {
                command_speed = environment_max_speed;
            }

            /* §5a: 掉头后重置 route_target_speed
             * flowsim_node 在路尾把 ego 瞬移到 s=0 (x≈5)，但 route_target_speed
             * 残留上次 route 步骤的值（如 enter_noa_route 的 12.0），导致
             * command_speed 被锁死在低值，车辆无法加速到巡航速度。
             * 检测条件：ego_x < 60（第一个 route 步骤 trigger_x），说明已回到起点。 */
            if (g.ego_x < 60.0 && g.route_target_speed >= 0.0) {
                static int teleport_warn = 0;
                if (teleport_warn < 3) {
                    LOG_WARN("planning", "teleport detected (ego_x=%.1f < 60), resetting route_target_speed %.1f → -1",
                             g.ego_x, g.route_target_speed);
                    teleport_warn++;
                }
                g.route_target_speed = -1.0;
            }

            /* ── NOA Phase 6 merge 闭环：基于 scene/frame 主线来车 gap 决策并入 ──
             * merge_state==1（等 gap）：用 on_scene_frame 缓存的前后 gap 判断
             *   - 前 gap ≥ min_gap 且 后 gap ≥ min_gap*0.6 → state=2，恢复 route_target_lane 下发并入
             *   - 否则：route_target_lane 置 0（不下发变道），command_speed 跟前车（gap_front<60m 时按 TTC 限速）
             * merge_state==2（已下发并入）：保持 route_target_lane，不再干预
             * 无 scene/frame 数据时（has_scene_frame==0）保守放行，避免阻塞 demo。 */
            if (g.merge_state == 1 && g.route_type == ROUTE_MERGE) {
                double gf = g.merge_gap_front, gr = g.merge_gap_rear;
                double min_front = g.merge_min_gap;
                double min_rear  = g.merge_min_gap * 0.6;
                if (!g.has_scene_frame || (gf >= min_front && gr >= min_rear)) {
                    /* gap 充足或无数据 → 放行并入 */
                    g.route_target_lane = g.merge_hold_lane;
                    g.merge_state = 2;
                    LOG_INFO("planning",
                             "NOA merge gap OK front=%.0f rear=%.0f -> commit lane=%d",
                             gf, gr, g.merge_hold_lane);
                } else {
                    /* gap 不足：跟车巡航，不下发变道（N 车道模型：-1=无目标） */
                    g.route_target_lane = -1;
                    /* 前 gap < 60m 时按 3s TTC 限速跟随前车 */
                    if (gf < 60.0 && gf > 0.0) {
                        double follow_speed = (gf - 5.0) / 3.0;  /* (gap-5m)/3s */
                        if (follow_speed < 0.0) follow_speed = 0.0;
                        if (follow_speed > command_speed) follow_speed = command_speed;
                        command_speed = follow_speed;
                    }
                    if (g.plan_count % 25 == 0) {
                        LOG_INFO("planning",
                                 "NOA merge wait gap front=%.0f rear=%.0f (need f>=%.0f r>=%.0f) follow=%.1f",
                                 gf, gr, min_front, min_rear, command_speed);
                    }
                }
            }

            /* ── 常规跟车 TTC 兜底 ─────────────────────────────
             * 与 NOA merge 的 (gap-5)/3 同一模式，但作用于常规巡航/跟车链：
             * 无论 behavior 是否正确下发 follow_speed（2026-07 实测追尾 id 11
             * 时 FOLLOW 状态速度保持 15.1 巡航值——感知抖动/状态翻转空窗），
             * 本车道前车物理 gap 逼近时按 3s TTC 强制限速，杜绝巡航速度追尾。
             * 用 planning 自己的感知障碍物（perception/obstacles），与
             * behavior 的 tracked_objects 独立，形成第二道防线。
             * 横向归属：对**应跟随车道中心线**求横向距离（D2-07）——变道中取
             * behavior 下发的目标车道，巡航取 ego 最近车道。不再以 ego 瞬时
             * 位置为零点：变道途中 ego 悬在两车道之间时，零点漂移会把"离开
             * 车道"的邻道车误判为跟车目标（实测永久刹停，见下方详注）。 */
            if (g.has_vstate && g.lane_count >= 1) {
                double lane_w = g.lane_width;
                /* ego 当前车道：先用 project_to_reference_path 求 Frenet 横向坐标 ego_d，
                 * 再用 nearest_lane + 单向路 side_offset 反推。绝不能直接传世界坐标 g.ego_y，
                 * 否则道路偏离 y=0（如 city_comprehensive y=-22）时 cur_lane 会被夹死在最右侧车道，
                 * 导致 TTC follow 把右侧邻道车误当本车道前车而无端降速跟车。 */
                double ego_s_ttc = 0.0, ego_d_ttc = g.ego_y;
                project_to_reference_path(g.ego_x, g.ego_y, ego_s_ttc, ego_d_ttc);
                const double cur_side_offset = planning_coord::lane_group_side_offset(
                    g.lane_count, lane_w, g.road_oneway != 0);
                int cur_lane = planning_coord::nearest_lane(
                    ego_d_ttc, g.lane_count, lane_w, !g.road_oneway, cur_side_offset);
                if (cur_lane < 0) cur_lane = 0;
                if (cur_lane >= g.lane_count) cur_lane = g.lane_count - 1;
                double min_gap = 1e9;
                int gap_src = 0;  /* 0=none 1=perception 2=truth */
                /* ── D2-07: TTC 横向门限参考系 = 应跟随车道中心线 ────────────
                 * 旧实现以 |obs_lat|（**ego 瞬时位置**为零点）做横向门限。变道
                 * 途中 ego_y 悬在两车道之间（实测 ego_y=-4.58，源道 -1.75 /
                 * 目标道 -5.25），零点随之漂移，"离开车道"的邻道车会被误判为
                 * 跟车目标：真值障碍 lat=3.17 恰在门外，而 DBSCAN 只聚到近面、
                 * 感知质心偏向可见侧 1.0m 后 lat=2.18 落进门内 → 把邻道静止障碍
                 * 当本车道前车 → gap≈3m → command_speed 刹到 0 且永不恢复
                 * （r157_cut_out 永久卡死）。
                 * 修法：横向距离改为对"应跟随车道中心线"求（Frenet 投影，
                 * `obs_d − follow_lane_center_d`），与 ego 位置解耦。参考系与
                 * behavior_planner_node.cpp 的 lead 判据
                 * `lat = |obs_projection.d − current_lane_d|` 完全一致，两模块对
                 * 同一目标结论不再翻转。Python 先行验证 tools/ttc_lat_gate_sim.py。
                 * 应跟随车道：变道中 = behavior 下发的目标车道（与 W1
                 * target_lane_offset 同源），否则 = ego 当前最近车道。 */
                double follow_lane_center_d = 0.0;
                {
                    const double side_offset = planning_coord::lane_group_side_offset(
                        g.lane_count, lane_w, g.road_oneway != 0);
                    int follow_lane = cur_lane;
                    if (g.has_behavior && g.current_behavior.target_lane_idx >= 0 &&
                        g.current_behavior.target_lane_idx < g.lane_count &&
                        (g.current_behavior.command == BEH_LEFT_CHANGE ||
                         g.current_behavior.command == BEH_RIGHT_CHANGE)) {
                        follow_lane = g.current_behavior.target_lane_idx;
                    }
                    follow_lane_center_d = planning_coord::lane_center_d(
                        follow_lane, g.lane_count, lane_w, side_offset);
                }
                /* 前方 = 沿车头方向（2026-08-04 掉头返程撞车修复）：
                 * 旧实现硬编码 dx>0（+x 前进方向）—— 返程（heading≈π 朝 -x）
                 * 时前方车在 -x 被跳过 → 不减速 → 撞车。沿车头方向投影对
                 * 前进/返程/任意 heading 正确。 */
                /* D2-06: 两段式 TTC follow 候选选择
                 *   pass 1 (hint-first): 仅 obs.obs_lane_match_hint=true 的 obs
                 *                          横向门限 lane_w*0.5 + 0.6（D2-07 起与
                 *                          behavior 的 lead_lat_tol 同式同值）。
                 *                          fusion 已验证 obs 在 ego 同车道或相邻 ±1。
                 *                          gap_src = 1 (percept + hint verified)
                 *   pass 2 (legacy fallback): 所有 obs 都考虑
                 *                          横向门限更严 lane_w * 0.5（未验证同车道，保守方向）
                 *                          仅当 pass 1 无候选时执行。
                 *                          gap_src = 3 (percept + hint unavailable)
                 * gap_src=2 留给真值兜底分支不变。
                 * 注：两段的横向门限都是对**应跟随车道中心线**的距离（D2-07），
                 * 不再以 ego 瞬时位置为零点。 */
                {
                    TtcObsView view[g.kMaxObs];
                    int n_view = 0;
                    const double obs_fwd_x = std::cos(g.ego_heading);
                    const double obs_fwd_y = std::sin(g.ego_heading);
                    for (int i = 0; i < g.obs_count; i++) {
                        const double layer_along =
                            (g.obs_x[i] - g.ego_x) * obs_fwd_x +
                            (g.obs_y[i] - g.ego_y) * obs_fwd_y;
                        if (!pf_same_elevation_layer_along(g.obs_z[i], g.ego_z, layer_along)) continue;
                        view[n_view].x = g.obs_x[i];
                        view[n_view].y = g.obs_y[i];
                        view[n_view].vx = g.obs_vx[i];
                        view[n_view].vy = g.obs_vy[i];
                        view[n_view].lane_match_hint = g.obs_lane_match_hint[i];
                        /* 横向距离 = obs 到**应跟随车道中心线**的距离。
                         * 优先用 Frenet 投影（与 behavior_planner 同参考系，
                         * 弯道正确）；map_ref 不可用时退化为车体系横向距离。 */
                        double obs_s = 0.0, obs_d = 0.0;
                        if (project_to_reference_path(g.obs_x[i], g.obs_y[i], obs_s, obs_d)) {
                            view[n_view].lat_m = obs_d - follow_lane_center_d;
                        } else {
                            const double rx = g.obs_x[i] - g.ego_x;
                            const double ry = g.obs_y[i] - g.ego_y;
                            view[n_view].lat_m = -rx * obs_fwd_y + ry * obs_fwd_x;
                        }
                        n_view++;
                    }
                    /* pass 1: hint-first。门限 0.5*lane_w + 0.6 与
                     * behavior_planner 的 lead_lat_tol 同式同值——两模块对同一
                     * 目标结论一致（旧版此处 0.75*lane_w 与 behavior 不等，加上
                     * 参考系不同，才会出现"behavior 说无前车、planning 说 gap=3m
                     * 刹停"的自相矛盾）。 */
                    int idx = ttc_select_follow_lead(
                        view, n_view,
                        g.ego_x, g.ego_y, g.ego_heading,
                        lane_w,
                        /*along_min*/ 0.0, /*along_max*/ 80.0,
                        /*rel_v_min*/ -2.0,
                        /*lat_max*/   lane_w * 0.5 + 0.2,
                        /*require_hint*/ true);
                    if (idx >= 0) {
                        const double rx = view[idx].x - g.ego_x;
                        const double ry = view[idx].y - g.ego_y;
                        const double fwd_x = std::cos(g.ego_heading);
                        const double fwd_y = std::sin(g.ego_heading);
                        min_gap = rx * fwd_x + ry * fwd_y;
                        gap_src = 1;  /* percept + hint verified */
                    } else {
                        /* pass 2: legacy lateral-only fallback */
                        idx = ttc_select_follow_lead(
                            view, n_view,
                            g.ego_x, g.ego_y, g.ego_heading,
                            lane_w,
                            /*along_min*/ 0.0, /*along_max*/ 80.0,
                            /*rel_v_min*/ -2.0,
                            /*lat_max*/   lane_w * 0.5,
                            /*require_hint*/ false);
                        if (idx >= 0) {
                            const double rx = view[idx].x - g.ego_x;
                            const double ry = view[idx].y - g.ego_y;
                            const double fwd_x = std::cos(g.ego_heading);
                            const double fwd_y = std::sin(g.ego_heading);
                            min_gap = rx * fwd_x + ry * fwd_y;
                            gap_src = 3;  /* percept + hint unavailable (legacy) */
                        }
                    }
                }
                /* 真值兜底：感知链未提供本车道前车（漏检/停更）时，
                 * 用 flowsim 真值障碍物计算 gap——安全兜底不依赖感知链。
                 * 横向同样对**应跟随车道中心线**求距（D2-07），否则变道途中
                 * 真值兜底会重蹈"以 ego 为零点"的覆辙。 */
                if (min_gap >= 1e8) {
                    const double fwd_x = std::cos(g.ego_heading);
                    const double fwd_y = std::sin(g.ego_heading);
                    for (int i = 0; i < g.truth_obs_count; i++) {
                        if (!pf_same_elevation_layer(g.truth_obs_z[i], g.ego_z)) continue;
                        const double rx = g.truth_obs_x[i] - g.ego_x;
                        const double ry = g.truth_obs_y[i] - g.ego_y;
                        const double along = rx * fwd_x + ry * fwd_y;
                        if (along <= 0.0 || along > 80.0) continue;
                        if (g.truth_obs_vx[i] < -2.0) continue;
                        double truth_s = 0.0, truth_d = 0.0;
                        double lat;
                        if (project_to_reference_path(g.truth_obs_x[i], g.truth_obs_y[i],
                                                      truth_s, truth_d)) {
                            lat = std::fabs(truth_d - follow_lane_center_d);
                        } else {
                            lat = std::fabs(-rx * fwd_y + ry * fwd_x);
                        }
                        if (lat > lane_w * 0.5 + 0.2) continue;
                        if (along < min_gap) { min_gap = along; gap_src = 2; }
                    }
                }
                if (min_gap < 80.0 && min_gap > 0.0) {
                    /* 4s TTC：gap=65m 起开始压制（(65-5)/4=15≈巡航），
                     * 比 3s 版提前 15m 介入。2026-07 追尾复盘：3s 版在
                     * gap 23.5m 才压到 6.2 m/s，全刹制动距离 21m 加上
                     * 决策→执行延迟（~0.5s≈7.5m），物理上刹不住。 */
                    double ttc_follow = (min_gap - 5.0) / 4.0;
                    if (ttc_follow < 0.0) ttc_follow = 0.0;
                    if (ttc_follow < command_speed) {
                        if (g.plan_count % 10 == 0) {
                            LOG_WARN("planning", "TTC follow: gap=%.1f (src=%s) -> %.1f m/s (was %.1f)",
                                     min_gap, gap_src == 2 ? "truth" : (gap_src == 3 ? "legacy" : "hint"), ttc_follow,
                                     command_speed);
                        }
                        command_speed = ttc_follow;
                    }
                }
            }

            /* ── Phase 5: 会车让行 + 窄路减速 ────────────────
             * 在 Frenet 规划前调整 command_speed,让规划器在约束下生成轨迹。
             * 会车: 对向有来车时降速让行; 窄路: 两侧间距不足时降速。 */
            if (g.has_vstate) {
                int oncoming = 0;
                double min_clearance_left  = 1e9;  /* 左侧最近障碍横向距离 */
                double min_clearance_right = 1e9;  /* 右侧最近障碍横向距离 */
                /* 会车横向判定上限：只在**同一条车道**才算迎头（2026-08-05 与
                 * safety min_oncoming_ttc 对齐）。旧逻辑 2.0<|dy|≤1.5×路宽把
                 * 相邻对向车道（3.5m 外）也当迎头 → 掉头返程每次接近对向车
                 * 都 0.4× 让行 = 幽灵刹车（用户实测）。同车道头对头才是真风险，
                 * 分隔车道不是。 */
                const double oncoming_lat_max = (g.lane_width > 1.0 ? g.lane_width : 3.5) * 0.55;
                /* 方向感知（2026-08-04 返程修复 + 2026-08-05 移除世界 dx 预筛）：
                 * 旧世界 dx 窗口 (-10,80] 在返程朝 -x 时前方车 dx<−10 被跳过
                 * （方向盲，该侧无对向保护）。沿车头方向投影后前进/返程统一：
                 * 同向车沿向速度恒为正（远离）、对向车为负（接近）。 */
                const double fwd_x = std::cos(g.ego_heading);
                const double fwd_y = std::sin(g.ego_heading);
                for (int i = 0; i < g.obs_count; i++) {
                    const double rx = g.obs_x[i] - g.ego_x;
                    const double ry = g.obs_y[i] - g.ego_y;
                    const double along = rx * fwd_x + ry * fwd_y;       /* 沿车头前方 */
                    if (!pf_same_elevation_layer_along(g.obs_z[i], g.ego_z, along)) continue;
                    const double lat_signed = -rx * fwd_y + ry * fwd_x; /* 左为正 */

                    /* 会车检测: 同车道头对头（lat ≤ 0.65×路宽）、迎面驶来
                     * （rel_v < -2）、前方 60m 内 */
                    const double rel_v = g.obs_vx[i] * fwd_x + g.obs_vy[i] * fwd_y;
                    if (std::fabs(lat_signed) <= oncoming_lat_max &&
                        along > 0.0 && along < 60.0 && rel_v < -2.0) {
                        oncoming = 1;
                    }

                    /* 窄路检测: 统计左右两侧最近障碍物横向距离（前瞻窗沿车头方向）*/
                    if (along > 0.0 && along < 20.0) {  /* 20m 前瞻窗 */
                        if (lat_signed < 0.0 && fabs(lat_signed) < min_clearance_right)
                            min_clearance_right = fabs(lat_signed);
                        if (lat_signed > 0.0 && lat_signed < min_clearance_left)
                            min_clearance_left = lat_signed;
                    }
                }

                /* 会车让行: 降速到 40% 巡航速度 (≈5m/s),让对向车先通过 */
                if (oncoming) {
                    double yield_speed = g.target_speed * 0.4;
                    if (yield_speed < command_speed)
                        command_speed = yield_speed;
                }

                /* 窄路减速: 两侧间距 < 1.5m 时限制速度 */
                double narrow_width = min_clearance_left + min_clearance_right;
                if (narrow_width < 1e8 && narrow_width < 1.5) {
                    /* 间距越窄速度越低: 1.5m→100%, 0.5m→33% */
                    double ratio = (narrow_width - 0.3) / 1.2;
                    if (ratio < 0.1) ratio = 0.1;
                    if (ratio > 1.0) ratio = 1.0;
                    double narrow_speed = g.target_speed * ratio;
                    if (narrow_speed < command_speed)
                        command_speed = narrow_speed;
                }
            }

            double yield_stop_s = -1.0;
            if (g.has_vstate) {
                evaluate_left_turn_and_crosswalk_yield(command_speed, yield_stop_s);
            }

            /* 向 Frenet 规划器注入障碍物（世界坐标），触发自动避障/变道 */
#ifdef HAVE_FRENET
            if (g.has_vstate) {
                /* 障碍物数组扩容到 128：vehicle/state 障碍物 + 最多 4 个
             * 红绿灯虚拟停止线墙。红绿灯墙在红灯/黄灯时注入，绿灯时不注入。
             * Phase 3: 添加 vx/vy 数组，传给 Frenet 做位置外推。 */
            double ox[128], oy[128], ow[128], ol[128], ovx[128], ovy[128];
            int n_obs = 0;
            const double obs_ch = std::cos(g.ego_heading);
            const double obs_sh = std::sin(g.ego_heading);
            double cur_s = 0.0, cur_d = 0.0;
            const bool near_turn = project_to_reference_path(g.ego_x, g.ego_y, cur_s, cur_d) &&
                traffic_light_detect_left_turn_ahead(
                    g.map_ref_x, g.map_ref_y, g.map_ref_s, g.map_ref_count, cur_s, 6.0, 42.0);
            for (int i = 0; i < g.obs_count && n_obs < 128; i++) {
                    /* 改用 ego 车体前向/横向过滤：任意 N/S/E/W 与转弯/平移路段不再漏掉障碍物与斑马线行人 */
                    const double rx = g.obs_x[i] - g.ego_x;
                    const double ry = g.obs_y[i] - g.ego_y;
                    const double along = rx * obs_ch + ry * obs_sh;
                    if (!pf_same_elevation_layer_along(g.obs_z[i], g.ego_z, along)) continue;
                    const double lat = -rx * obs_sh + ry * obs_ch;
                    const double max_lat = (near_turn || g.obs_type[i] == OBJ_TYPE_PEDESTRIAN)
                                               ? 16.0 : OBS_MAX_ABS_Y_M;
                    if (along < OBS_MIN_DX_M || along > OBS_MAX_DX_M) continue;
                    if (std::fabs(lat) > max_lat) continue;
                    ox[n_obs]  = g.obs_x[i];
                    oy[n_obs]  = g.obs_y[i];
                    ow[n_obs]  = (g.obs_width[i]  > 0.05) ? g.obs_width[i]  : OBSTACLE_WIDTH_M;
                    ol[n_obs]  = (g.obs_length[i] > 0.05) ? g.obs_length[i] : OBSTACLE_LENGTH_M;
                    ovx[n_obs] = g.obs_vx[i];
                    ovy[n_obs] = g.obs_vy[i];
                    n_obs++;
                }

                /* 注入设施障碍物（道闸栏杆、车库立柱、花坛等），避免与感知障碍物重复 */
                for (int t = 0; t < g.truth_obs_count && n_obs < 128; t++) {
                    if (!g.truth_obs_is_facility[t]) continue;
                    if (!pf_same_elevation_layer(g.truth_obs_z[t], g.ego_z)) continue;
                    /* Use ego-frame projection like the perception loop above;
                     * world dx is direction-blind on the return leg (heading≈π)
                     * and would drop gates/columns ahead while injecting the
                     * ones behind the car. */
                    const double fdx = g.truth_obs_x[t] - g.ego_x;
                    const double fdy = g.truth_obs_y[t] - g.ego_y;
                    const double along = fdx * obs_ch + fdy * obs_sh;
                    const double lat = -fdx * obs_sh + fdy * obs_ch;
                    if (along < OBS_MIN_DX_M || along > OBS_MAX_DX_M) continue;
                    if (std::fabs(lat) > 15.0) continue;
                    bool dup = false;
                    for (int k = 0; k < n_obs; k++) {
                        if (hypot(ox[k] - g.truth_obs_x[t], oy[k] - g.truth_obs_y[t]) < 0.8) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    ox[n_obs]  = g.truth_obs_x[t];
                    oy[n_obs]  = g.truth_obs_y[t];
                    ow[n_obs]  = g.truth_obs_wid[t];
                    ol[n_obs]  = g.truth_obs_len[t];
                    ovx[n_obs] = g.truth_obs_vx[t];
                    ovy[n_obs] = 0.0;
                    n_obs++;
                }

                /* 红绿灯虚拟停止线墙注入：
                 * 遍历缓存的灯，找前方最近的红/黄灯。若 ego 与停止线距离在
                 * 刹停可行范围内，注入一面跨车道宽度的静止"墙"——
                 * Frenet 规划器在轨迹优化时会绕开/减速至墙前停车。
                 *
                 * 注意：虚拟墙仅存在于 Frenet 内部障碍物数组，不发布到
                 * perception/obstacles topic，故 safety_control 看不到虚拟墙。
                 * 红绿灯停车的执行链路是 planning(target_speed=0) → control(PID 跟踪)
                 * → safety(透传)。safety_control 作为最后闸门不直接感知红绿灯，
                 * 依赖 control 正确跟踪 planning 下发的 target_speed。
                 *
                 * 刹停距离估算: d_brake = v² / (2*a) + 余量，红灯 a=2.6
                 * （舒适剖面同口径），黄灯 a=4（硬刹停判定）。
                 * 黄灯判据: 仅当能安全刹停时注入（dx > min_stop_dist）；
                 *           太近无法安全刹停时不注入（让车通过，避免急刹追尾）。 */
                if (g.has_traffic_lights && n_obs < 128) {
                    double v = g.ego_v;
                    if (v < 0.0) v = 0.0;
                    /* 红灯刹停距离按舒适减速度 2.6m/s²（与 ST 图停点剖面
                     * STG_A_BRAKE_COMFORT 同口径）：虚拟墙随剖面提前
                     * 注入，Frenet 不在近距才突然见到墙。黄灯仍按硬
                     * 刹停距离（4m/s²）判定注入，避免可通过的黄灯
                     * 提前竖墙诱发绕行。最小 5m 保证近距也能停。 */
                    double brake_dist = v * v / 5.2 + 3.0;
                    if (brake_dist < 5.0) brake_dist = 5.0;
                    double brake_dist_hard = v * v / 8.0 + 3.0;
                    if (brake_dist_hard < 5.0) brake_dist_hard = 5.0;
                    /* 黄灯最小安全刹停距离：速度太低时用 3m */
                    double min_yellow_stop = (v > 2.0) ? 3.0 : 0.0;

                    for (int ti = 0; ti < g.tl_count && n_obs < 128; ti++) {
                        double dx_tl = 0.0;
                        int eff_state = TL_GREEN;
                        if (!traffic_light_stop_needed(ti, dx_tl, eff_state)) continue;
                        if (dx_tl > 60.0) continue;  /* 太远，不注入 */

                        if (eff_state == TL_RED) {
                            /* 红灯：在刹停距离内注入墙
                             * 加大余量到 brake_dist + 20m 补 fusion 滞后。 */
                            if (dx_tl > brake_dist + 20.0) continue;  /* 还很远，不急 */
                        } else {
                            /* 黄灯：仅当能安全刹停时注入（太近则通过） */
                            if (dx_tl < min_yellow_stop) continue;
                            if (dx_tl > brake_dist_hard + 5.0) continue;
                        }

                        /* 注入虚拟墙：位置在停止线前 1m，宽度覆盖全路（8m > 6m OBS_MAX_ABS_Y），
                         * 长度给薄墙 0.5m。vx=0 静止。返程墙在停止线的 -x 侧。 */
                        ox[n_obs]  = g.tl_x[ti];
                        oy[n_obs]  = g.tl_y[ti];
                        ow[n_obs]  = 8.0;                /* 跨双车道 */
                        ol[n_obs]  = 0.5;                /* 薄墙 */
                        ovx[n_obs] = 0.0;                /* 静止虚拟墙 */
                        ovy[n_obs] = 0.0;
                        n_obs++;
                    }
                }

                /* Phase 3: 传入速度数据,Frenet bridge 做 2s 位置外推 */
                frenet_set_obstacles_v(g.frenet, ox, oy, ow, ol, ovx, ovy, n_obs);
                /* 留一份副本给发布点的 W3 扫掠诊断（块内数组出了作用域就没了） */
                {
                    int keep = (n_obs < 128) ? n_obs : 128;
                    for (int i = 0; i < keep; i++) {
                        g.frenet_obs_x[i] = ox[i];
                        g.frenet_obs_y[i] = oy[i];
                        g.frenet_obs_w[i] = ow[i];
                        g.frenet_obs_l[i] = ol[i];
                        g.frenet_obs_vx[i] = ovx[i];
                        g.frenet_obs_vy[i] = ovy[i];
                    }
                    g.frenet_obs_n = keep;
                }
            }
#endif

            /* ── 消费 behavior_planner 的行为指令 ──
             * behavior_planner_node 运行状态机（巡航/跟车/变道），
             * 我们只根据 Behavior.target_lane_idx 算横向偏移；横向坐标网格
             * 与 behavior 同源取 ref_path 投影点的逐点车道拓扑（road_id/
             * lane_count/oneway/lane_width）。 */
            {
                double ego_lane_d = g.ego_y;
                double ego_ref_s = 0.0;
                double ego_ref_heading = 0.0;
                const bool have_ref = project_to_reference_path(
                    g.ego_x, g.ego_y, ego_ref_s, ego_lane_d,
                    nullptr, nullptr, &ego_ref_heading);

                int ref_lane_count = g.lane_count;
                int ref_oneway = g.road_oneway;
                double ref_lane_width = g.lane_width;
                int ref_topo_idx = -1;
                if (have_ref) {
                    ref_topo_idx = map_ref_topology_index(
                        ego_ref_s, g.lane_count, g.lane_width,
                        &ref_lane_count, &ref_oneway, &ref_lane_width);
                }
                const bool point_model_ok =
                    have_ref && ref_topo_idx >= 0 &&
                    g.map_ref_road_id[ref_topo_idx] >= 0 &&
                    ref_lane_count >= 1 && ref_lane_width > 1.0;
                const int lat_lc = (ref_lane_count >= 1) ? ref_lane_count
                                                         : (g.lane_count >= 1 ? g.lane_count : 2);
                const double lat_lw = (ref_lane_width > 1.0) ? ref_lane_width
                                                             : (g.lane_width > 1.0 ? g.lane_width : 3.5);
                const int lat_oneway = point_model_ok ? ref_oneway : g.road_oneway;
                const int lat_road = point_model_ok ? g.map_ref_road_id[ref_topo_idx] : -1;
                const double lat_side_offset =
                    planning_coord::lane_group_side_offset(lat_lc, lat_lw, lat_oneway != 0);
                const double lat_shift = point_model_ok
                    ? g.map_ref_shift_d[ref_topo_idx] : 0.0;
                auto lat_lane_center = [&](int idx) {
                    return planning_coord::lane_center_d(
                        idx, lat_lc, lat_lw, lat_side_offset) - lat_shift;
                };
                g.last_ref_topo_idx = ref_topo_idx;

                if (g.lane_count < 1 || g.lane_count > 16 || g.lane_width < 1.0 || g.lane_width > 10.0) {
                    LOG_WARN("planning", "lane invariant: lane_count=%d lane_width=%.1f (unreasonable)",
                             g.lane_count, g.lane_width);
                }

                /* 更新 target_lane_offset（D2-06 真消费 lane_match，但参考系
                 * 必须与 ref_path 逐点拓扑同一路段）：
                 *   1) 显式变道：behavior.target_lane_idx（同一点拓扑网格）；
                 *   2) 巡航/跟车：优先 lane_match 的 llt_id/llt_offset（仅在
                 *      match_road_id == ref 点 road_id 且 target 落在该路
                 *      合法车道中心 ±0.5m 内时采信），否则回退逐点车道网格
                 *      中心 + 迟滞。
                 * 旧实现只比较 lane_match.road_id（world_to_frenet 原始最近
                 * 路）且跨 lane_count 直接混用 ego_d/llt_offset，接缝处
                 * target 跳 10m → 规划左右摇摆。 */
                const bool own_side_only = !(lat_oneway != 0);
                if (g.has_behavior && g.current_behavior.target_lane_idx >= 0 &&
                    g.current_behavior.target_lane_idx < lat_lc &&
                    (g.current_behavior.command == BEH_LEFT_CHANGE ||
                     g.current_behavior.command == BEH_RIGHT_CHANGE)) {
                    const int first = planning_coord::first_legal_lane(lat_lc, lat_oneway != 0);
                    const int target_idx = std::max(first, std::min(
                        (int)g.current_behavior.target_lane_idx, lat_lc - 1));
                    g.committed_lane_idx = target_idx;
                    g.target_lane_offset = lat_lane_center(target_idx);
                    g.lane_model_road_id = lat_road;
                    g.lane_model_lane_count = lat_lc;
                    g.lane_anchor_taper = false;
                } else {
                    const uint64_t now_us = clock_now_us();
                    const bool model_changed =
                        (lat_road != g.lane_model_road_id) ||
                        (lat_lc != g.lane_model_lane_count);
                    g.lane_model_road_id = lat_road;
                    g.lane_model_lane_count = lat_lc;
                    const double ego_lane_d_raw = ego_lane_d + lat_shift;
                    int cand_lane = planning_coord::nearest_lane(
                        ego_lane_d_raw, lat_lc, lat_lw, own_side_only, lat_side_offset);
                    if (model_changed || g.committed_lane_idx < 0 ||
                        g.committed_lane_idx >= lat_lc) {
                        g.committed_lane_idx = cand_lane;
                        /* 跨路段/跨车道模型时，新旧目标车道中心常差 0.2~1.75m
                         * （匝道 lane1 → 高架 lane7）；若 ego 尚在旧车道，直接
                         * 把 lane_ref 切到新中心会横甩一把方向。先让 lane_ref
                         * 从 ego 当前位置起、在 15m 内平滑收敛到新中心。 */
                    } else {
                        g.committed_lane_idx = planning_coord::hold_lane_index(
                            ego_lane_d_raw, cand_lane, g.committed_lane_idx,
                            lat_lc, lat_lw, lat_side_offset);
                    }
                    /* 换模型后的 lane_ref 收敛要跨多帧保持：每帧从 ego 当前横向
                     * 位置起、15m 内收敛到新目标中心；偏差 <0.25m 才撤掉。
                     * 只做一帧的 taper 会在下一帧被模型已更新后的直切抹掉。 */
                    if (model_changed) {
                        const double dev = std::fabs(
                            ego_lane_d - lat_lane_center(g.committed_lane_idx));
                        if (lat_road >= 0 && dev > 0.4) {
                            g.lane_anchor_taper = true;
                            g.lane_anchor_taper_from = ego_lane_d;
                        } else {
                            g.lane_anchor_taper = false;
                        }
                    } else if (g.lane_anchor_taper) {
                        const double dev = std::fabs(
                            ego_lane_d - lat_lane_center(g.committed_lane_idx));
                        if (dev < 0.25 || lat_road < 0) {
                            g.lane_anchor_taper = false;
                        } else {
                            g.lane_anchor_taper_from = ego_lane_d;
                        }
                    }
                    const double lw_gate = (g.lane_match.lane_width > 1.0)
                                         ? g.lane_match.lane_width : lat_lw;
                    const double max_lane_offset_m = lw_gate * 0.5 - 0.1;
                    const double lane_heading =
                        g.ego_heading - g.lane_match.llt_heading_err_rad;
                    const bool ref_frame_ok = have_ref &&
                        planning_coord::lane_ref_aligned(ego_ref_heading, lane_heading);
                    const int lm_road = (g.lane_match.match_road_id >= 0)
                                        ? g.lane_match.match_road_id
                                        : g.lane_match.road_id;
                    const bool lm_same_road = !point_model_ok || (lm_road == lat_road);
                    const bool lane_match_fresh =
                        ref_frame_ok && lm_same_road &&
                        g.lane_match.valid &&
                        (g.lane_match.llt_id != 0) &&
                        (g.lane_match.last_us != 0) &&
                        (now_us - g.lane_match.last_us < 500000ULL) &&
                        (fabs(g.lane_match.llt_offset) <= max_lane_offset_m);

                    double target = lat_lane_center(g.committed_lane_idx);
                    bool used_lane_match = false;
                    if (lane_match_fresh) {
                        const double llt_target_d = ego_lane_d - g.lane_match.llt_offset;
                        if (planning_coord::is_lane_d_in_legal_band(
                                llt_target_d + lat_shift, lat_lc, lat_lw, lat_side_offset)) {
                            const int llt_lane = planning_coord::nearest_lane(
                                llt_target_d + lat_shift, lat_lc, lat_lw,
                                own_side_only, lat_side_offset);
                            const double llt_grid = lat_lane_center(llt_lane);
                            /* 参考几何一致才采信：路口 fillet / 接缝处
                             * lane_match 的 lanelet 中心与 map_ref 曲线不
                             * 同一法系，差 >0.5m 时坚持网格中心。 */
                            if (std::fabs(llt_target_d - llt_grid) <= 0.5) {
                                target = llt_target_d;
                                used_lane_match = true;
                                g.committed_lane_idx = planning_coord::hold_lane_index(
                                    ego_lane_d_raw, llt_lane, g.committed_lane_idx,
                                    lat_lc, lat_lw, lat_side_offset);
                            }
                        }
                    }
                    g.target_lane_offset = target;
                    (void)used_lane_match;
                    /* P1: 车道内微调绕行 (Nudge) */
                    if (g.trav_valid && (now_us - g.trav_last_us < 1000000ULL) &&
                        !g.trav_blocked && g.trav_corridor_width_m >= 2.2 &&
                        g.trav_nearest_obs_x > 0.0 && g.trav_nearest_obs_x < 25.0 &&
                        fabs(g.trav_corridor_center_y) >= 0.25 &&
                        fabs(g.trav_corridor_center_y) <= 0.75) {
                        double nudge_d = fmax(-0.55, fmin(0.55, g.trav_corridor_center_y));
                        double nudged = g.target_lane_offset + nudge_d;
                        if (planning_coord::is_lane_d_in_legal_band(
                                nudged + lat_shift, lat_lc, lat_lw, lat_side_offset)) {
                            g.target_lane_offset = nudged;
                        }
                    }
                    /* 阶段三硬约束：双向道路非掉头目标不越中心双黄线 */
                    if (!lat_oneway &&
                        !(g.has_behavior && g.current_behavior.command == BEH_U_TURN)) {
                        g.target_lane_offset =
                            std::min(g.target_lane_offset, -1.15 - lat_shift);
                    }
                }
                if (g.plan_count % 200 == 0) {
                    LOG_WARN("planning", "[DBG_LC] pc=%d has_beh=%d cmd=%d tgt_lane=%d n_lanes=%d offset=%.2f ego_y=%.2f",
                            g.plan_count, g.has_behavior, (int)g.current_behavior.command,
                            (int)g.current_behavior.target_lane_idx, lat_lc, g.target_lane_offset, g.ego_y);
                }
            }
            /* W1: 用最新 target_lane_offset 构建目标车道中心参考线（lane_ref），
             * Frenet 参考线即目标车道中心（d=0）。无新鲜 map_ref 时 lane_ref_count=0，
             * 后续回退到 map_ref/直线逻辑。 */
            build_lane_reference(g.last_ref_topo_idx, g.committed_lane_idx);
            if (g.committed_lane_idx != g.prev_committed_lane_idx) {
                if (g.prev_committed_lane_idx != -999) {
                    g.committed_lane_changes++;
                    g.committed_lane_last_change_seq = (uint32_t)g.plan_count;
                    g.committed_lane_change_beh_cmd =
                        g.has_behavior ? (int)g.current_behavior.command : -1;
                }
                g.prev_committed_lane_idx = g.committed_lane_idx;
            }

            /* 规划轨迹 */
            TrajectoryPoint points[64];
            int n_pts = 0;
            int n_wp = 0;  /* 规划路径点数量（Frenet 规划器输出；UTurn 时保持 0） */
            bool frenet_failed_frame = false;  /* 本帧 Frenet 降级（声明须在 goto 之前） */
            bool use_stitch = false;  /* 轨迹拼接标志 */
            double ego_ref_s = g.ego_x;
            double ego_ref_d = g.ego_y - road_center_y(g.ego_x, g.curve_start_x,
                                                       g.curve_length_m, g.curve_offset_m);
            memset(points, 0, sizeof(points));
            /* W1: 优先投影到目标车道中心参考线（lane_ref），使 ego_ref_d 相对
             * 目标车道中心（变道/避障的 Frenet 初始条件同坐标系）；
             * 无 lane_ref 时回退 map_ref（道路中心）。 */
            if (!project_to_lane_reference(g.ego_x, g.ego_y, ego_ref_s, ego_ref_d)) {
                (void)project_to_reference_path(g.ego_x, g.ego_y, ego_ref_s, ego_ref_d);
            }

            /* ── Scenario-Stage-Task: 泊出 / 开放空间多车位泊车场景 ── */
            if (g.park_out.enabled || g.parking_goal.enabled || g.parking_slot_count > 0) {
                g.commute.observe_scenario(g.commute_return, g.parking_goal, g.park_out);
                double exit_x = 0.0, exit_y = 0.0, exit_z = 0.0, exit_h = M_PI;
                commute_exit_pose(g.ego_x, g.ego_y, g.ego_z, exit_x, exit_y, exit_z, exit_h);
                g.commute.apply(clock_now_us() * 1e-6,
                                g.ego_x, g.ego_y, g.ego_z, g.ego_v,
                                g.valet_parking_scenario.IsFinished(),
                                exit_x, exit_y, exit_z, exit_h,
                                g.parking_goal, g.park_out, g.parking_slot_count);
                if (g.commute.phase != g.commute_logged) {
                    LOG_INFO("planning", "commute phase %d -> %d",
                             (int)g.commute_logged, (int)g.commute.phase);
                    g.commute_logged = g.commute.phase;
                }
                if (g.commute.pulse_reset) {
                    g.valet_parking_scenario.Reset();
                    g.park_out_scenario.Reset();
                    g.park_out_scenario.ClearCompleted();
                    LOG_INFO("planning",
                             "commute return: park-out of office (%.1f,%.1f) toward (%.1f,%.1f) h=%.2f",
                             g.park_out.slot_x, g.park_out.slot_y,
                             g.park_out.exit_x, g.park_out.exit_y, g.park_out.exit_heading);
                }
                flowengine::planning::FrameContext fctx;
                fctx.seq = g.plan_count;
                fctx.timestamp_us = clock_now_us();
                fctx.vehicle_state.x = g.ego_x;
                fctx.vehicle_state.y = g.ego_y;
                fctx.vehicle_state.z = g.ego_z;
                fctx.vehicle_state.v = g.ego_v;
                fctx.vehicle_state.heading = g.ego_heading;
                fctx.vehicle_state.steering = g.ego_steer;
                fctx.vehicle_state.wheelbase = g.wheelbase;
                fctx.parking_goal = g.parking_goal;
                fctx.park_out = g.park_out;
                fctx.parking_slot_count = g.parking_slot_count;
                for (size_t si = 0; si < g.parking_slot_count && si < fctx.parking_slots.size(); ++si) {
                    fctx.parking_slots[si] = g.parking_slots[si];
                }

                bool matched_scene_veh[PlanningContext::kMaxSceneVeh]{};
                bool matched_truth_obs[PlanningContext::kMaxTruthObs]{};
                for (int i = 0; i < g.obs_count && i < 128; ++i) {
                    if (!pf_same_elevation_layer(g.obs_z[i], g.ego_z)) continue;
                    int match_idx = -1;
                    double best_d2 = 4.0;  /* 2m 匹配半径 */
                    for (int s = 0; s < g.scene_veh_count; ++s) {
                        /* Only match same-floor scene vehicles. Matching by XY
                         * first and then dropping the perception obstacle also
                         * deleted a real same-floor car when a stacked-deck
                         * vehicle happened to share the same XY. */
                        if (!pf_same_elevation_layer(g.scene_veh_z[s], g.ego_z)) continue;
                        double dx = g.obs_x[i] - g.scene_veh_x[s];
                        double dy = g.obs_y[i] - g.scene_veh_y[s];
                        double d2 = dx * dx + dy * dy;
                        if (d2 < best_d2) {
                            best_d2 = d2;
                            match_idx = s;
                        }
                    }

                    int tmatch_idx = -1;
                    if (match_idx < 0) {
                        double best_td2 = 2.25; /* 1.5m radius */
                        for (int t = 0; t < g.truth_obs_count; ++t) {
                            if (!pf_same_elevation_layer(g.truth_obs_z[t], g.ego_z)) continue;
                            double dx = g.obs_x[i] - g.truth_obs_x[t];
                            double dy = g.obs_y[i] - g.truth_obs_y[t];
                            double d2 = dx * dx + dy * dy;
                            if (d2 < best_td2) {
                                best_td2 = d2;
                                tmatch_idx = t;
                            }
                        }
                    }

                    Obstacle obs{};
                    obs.id = i;
                    obs.x = (float)g.obs_x[i];
                    obs.y = (float)g.obs_y[i];
                    obs.z = (float)(g.obs_z[i] - g.ego_z);
                    obs.vx = (float)g.obs_vx[i];
                    obs.vy = (float)g.obs_vy[i];
                    if (match_idx >= 0) {
                        obs.length = (float)g.scene_veh_len[match_idx];
                        obs.width = (float)g.scene_veh_wid[match_idx];
                        obs.height = 1.5f;
                        obs.heading = (float)(g.scene_veh_h[match_idx] - g.ego_heading);
                        matched_scene_veh[match_idx] = true;
                        fctx.AddObstacle(obs, true, g.scene_veh_h[match_idx], 1.5f);
                    } else if (tmatch_idx >= 0) {
                        obs.length = (float)g.truth_obs_len[tmatch_idx];
                        obs.width = (float)g.truth_obs_wid[tmatch_idx];
                        obs.height = (float)g.truth_obs_h[tmatch_idx];
                        obs.heading = (float)(g.truth_obs_hdg[tmatch_idx] - g.ego_heading);
                        matched_truth_obs[tmatch_idx] = true;
                        fctx.AddObstacle(obs, true, g.truth_obs_hdg[tmatch_idx], (float)g.truth_obs_h[tmatch_idx]);
                    } else {
                        obs.length = (g.obs_length[i] > 0.05) ? (float)g.obs_length[i] : 4.6f;
                        obs.width = (g.obs_width[i] > 0.05) ? (float)g.obs_width[i] : 2.0f;
                        obs.height = (float)((g.obs_height[i] > 0.05) ? g.obs_height[i] : 1.5);
                        obs.heading = (float)(g.obs_heading[i] - g.ego_heading);
                        fctx.AddObstacle(obs, true, (float)g.obs_heading[i], obs.height);
                    }
                }
                for (int s = 0; s < g.scene_veh_count; ++s) {
                    if (matched_scene_veh[s]) continue;
                    if (!pf_same_elevation_layer(g.scene_veh_z[s], g.ego_z)) continue;
                    if (std::hypot(g.scene_veh_vx[s], g.scene_veh_vy[s]) > 0.3) continue;
                    if (std::hypot(g.scene_veh_x[s] - g.ego_x, g.scene_veh_y[s] - g.ego_y) > 80.0) continue;
                    Obstacle obs{};
                    obs.id = 1000 + s;
                    obs.x = (float)g.scene_veh_x[s];
                    obs.y = (float)g.scene_veh_y[s];
                    obs.z = (float)(g.scene_veh_z[s] - g.ego_z);
                    obs.vx = 0.0f;
                    obs.vy = 0.0f;
                    obs.length = (float)g.scene_veh_len[s];
                    obs.width = (float)g.scene_veh_wid[s];
                    obs.height = 1.5f;
                    obs.heading = (float)(g.scene_veh_h[s] - g.ego_heading);
                    fctx.AddObstacle(obs, true, g.scene_veh_h[s], 1.5f);
                }
                for (int t = 0; t < g.truth_obs_count; ++t) {
                    if (!g.truth_obs_is_facility[t] || matched_truth_obs[t]) continue;
                    if (!pf_same_elevation_layer(g.truth_obs_z[t], g.ego_z)) continue;
                    if (std::hypot(g.truth_obs_x[t] - g.ego_x, g.truth_obs_y[t] - g.ego_y) > 80.0) continue;
                    Obstacle obs{};
                    obs.id = 2000 + t;
                    obs.x = (float)g.truth_obs_x[t];
                    obs.y = (float)g.truth_obs_y[t];
                    obs.z = (float)(g.truth_obs_z[t] - g.ego_z);
                    obs.vx = (float)g.truth_obs_vx[t];
                    obs.vy = 0.0f;
                    obs.length = (float)g.truth_obs_len[t];
                    obs.width = (float)g.truth_obs_wid[t];
                    obs.height = (float)g.truth_obs_h[t];
                    obs.heading = (float)(g.truth_obs_hdg[t] - g.ego_heading);
                    fctx.AddObstacle(obs, true, g.truth_obs_hdg[t], (float)g.truth_obs_h[t]);
                }

                Trajectory plan_traj{};
                g.park_out_scenario.RearmIfAtStartSlot(fctx);
                flowengine::planning::ScenarioStatus st = g.scenario_manager.Update(fctx, plan_traj);
                (void)st;
                g.selected_slot_index = g.valet_parking_scenario.SelectedSlotIndex();
                g.active_parking_goal = g.valet_parking_scenario.ActiveGoal();

                flowengine::planning::Scenario* cur_sc = g.scenario_manager.CurrentScenario();
                if (cur_sc) {
                    g.active_scenario_name = std::string(cur_sc->Name());
                    flowengine::planning::Stage* cur_st = cur_sc->CurrentStage();
                    g.active_stage_name = cur_st ? std::string(cur_st->Name()) : "UNKNOWN";
                }

                // 在泊出 / 泊车阶段直接消费规划框架输出的带符号轨迹
                if (g.park_out_scenario.IsActive() || g.valet_parking_scenario.IsActive()) {
                    n_pts = (plan_traj.point_count > 0 && plan_traj.point_count <= 64)
                                ? (int)plan_traj.point_count
                                : 64;
                    std::memcpy(points, plan_traj.points, sizeof(TrajectoryPoint) * (size_t)n_pts);
                    use_stitch = false;
                    /* 非 Frenet 模式（泊车/掉头替代规划器在工作）：
                     * 持续达标/停稳才清降级（R5：一帧模式
                     * 抖动不清锚），不让 health/debug 跨模式残留恒
                     * -1；回 Frenet 再失败重新打锚。 */
#ifdef HAVE_FRENET
                    if (g.frenet_tracker.degraded &&
                        g.frenet_tracker.on_non_frenet(clock_now_us(),
                                                       g.ego_v)) {
                        LOG_INFO("planning",
                                 "frenet degraded cleared by sustained "
                                 "non-frenet mode (total=%llu)",
                                 (unsigned long long)g.frenet_tracker.total_failures);
                        g.frenet_degraded_health.store(false);
                    }
#endif
                    goto publish_trajectory;
                }
            } else {
                g.active_scenario_name = "LANE_FOLLOW";
                g.active_stage_name = "CRUISE";
            }

            /* ── UTurnPlanner: 掉头时跳过 Frenet，直接生成自行车模型轨迹 ── */
            if (g.overtake_state == 3) {
                /* 车参单一事实源：场景 ego 块 → flowsim 广播 → 此处同步。
                 * 旧硬编码 2.8 与 physics 2.7 差 3.7% → 轨迹 yaw_rate 与实际
                 * 积分不一致 → 掉头轨迹与实车位姿漂移（2026-08 修复收口）。 */
                const double wheelbase = g.wheelbase;
                /* 掉头轨迹固定化：触发时生成一次，整个掉头期间复用。
                 * 旧实现每帧从当前 ego 状态重生成 → 车一旦偏离（v 归零/冲出
                 * 路面），新轨迹从偏离位置重新出发，目标永远跟着车跑 → 掉头
                 * 失败死循环（实测 y=11.05 路面外卡死 3 分钟）。固定轨迹让
                 * control 沿原始掉头弧执行，偏离会被拉回。 */
                bool cache_hit = (g.uturn_cache_n > 0) &&
                    (fabs(g.ego_x - g.uturn_cache_ego_x) < 40.0) &&
                    (fabs(g.ego_y - g.uturn_cache_ego_y) < 40.0);
                if (cache_hit) {
                    memcpy(points, g.uturn_cache, sizeof(TrajectoryPoint) * (size_t)g.uturn_cache_n);
                    n_pts = g.uturn_cache_n;
                    use_stitch = false;
                    /* 非 Frenet 模式（泊车/掉头替代规划器在工作）：
                     * 持续达标/停稳才清降级（R5：一帧模式
                     * 抖动不清锚），不让 health/debug 跨模式残留恒
                     * -1；回 Frenet 再失败重新打锚。 */
#ifdef HAVE_FRENET
                    if (g.frenet_tracker.degraded &&
                        g.frenet_tracker.on_non_frenet(clock_now_us(),
                                                       g.ego_v)) {
                        LOG_INFO("planning",
                                 "frenet degraded cleared by sustained "
                                 "non-frenet mode (total=%llu)",
                                 (unsigned long long)g.frenet_tracker.total_failures);
                        g.frenet_degraded_health.store(false);
                    }
#endif
                    goto publish_trajectory;
                }
                /* 计算前向可用空间：到路端/施工墙/障碍物的距离，用于倒车腾挪决策 */
                double forward_space_m = 1e9;  /* 默认无限（无路端信息） */
                if (has_fresh_map_ref() && g.map_ref_count >= 2) {
                    /* 前向空间 = 沿参考路径弧长到路端（flowsim 参考路径恒从 ego
                     * 向前延伸，map_ref_s[last]-ego_s 即前向弧长）。
                     * 旧实现 road_end_x - ego_x 假定朝 +x：N-S 路上 road_end_x≈
                     * ego_x → fwd≈0/小正值 → 掉头 Phase 0 误触发；E-W 返程反向
                     * 路径下得 0（=无约束）→ 完整弧（靠巧合工作）。
                     * 曾直接改弧长 map_ref_s[last]-ego_s，但返程起步时 flowsim
                     * 参考路径只覆盖 ~15m（未延伸到路端）→ fwd≈15m → 掉头弧
                     * 被截断卡死。加覆盖护栏：参考路径不足 60m 说明路端测不准，
                     * 不约束掉头弧（真实障碍由下方方向感知钳制兜底）。 */
                    double ego_s = 0.0, ego_d = 0.0;
                    if (project_to_reference_path(g.ego_x, g.ego_y, ego_s, ego_d)) {
                        const double ahead_s =
                            g.map_ref_s[g.map_ref_count - 1] - ego_s;
                        if (ahead_s >= 60.0) forward_space_m = ahead_s;
                    } else {
                        double road_end_x = g.map_ref_x[g.map_ref_count - 1];
                        forward_space_m = road_end_x - g.ego_x;
                        if (forward_space_m < 0.0) forward_space_m = 0.0;
                    }
                }
                /* 施工区权威前缘（scene/frame）：不依赖感知。感知丢墙或
                 * |dy|<3 横向漏检时旧链路会虚高 fwd → 满舵扫进施工。 */
                {
                    double cz_fwd = construction_forward_space(g.ego_x, g.ego_y, 2.0);
                    if (cz_fwd < forward_space_m) forward_space_m = cz_fwd;
                }
                /* 前方静止障碍（施工区/停放车）同样占据掉头空间：只看路端会在
                 * 施工区前 1.3m 处误判 fwd=30m → 跳过 Phase 0 倒车腾挪直接
                 * 前进满舵 → 撞墙被 safety 拦停（2026-08-03 实测）。取
                 * min(路端, 施工前缘, 本车道前方最近静止障碍距离-安全裕度)。
                 *
                 * 2026-08-14 方向感知：旧实现写死 obs_x > ego_x（隐含朝 +x 行驶）
                 * ——西行起步（heading≈π，straight_road 返程）把身后的 +x 障碍
                 * 误当"前方"，与方向感知弧长配合会把 fwd 截小 → 掉头弧截断。
                 * 改为沿车头方向投影：ahead>0（行进前方）+ 横向相近才算占用。 */
                {
                    for (int i = 0; i < g.obs_count; i++) {
                        /* 有效性由 obs_count 上界保证（未用槽位清零 → 会被
                         * 当成"世界原点有障碍物"，见 obs_count 注释）。 */
                        if (fabs(g.obs_vx[i]) < 0.5 && fabs(g.obs_vy[i]) < 0.5) {
                            const double d = pf_obb_forward_space_m(
                                g.ego_x, g.ego_y, g.ego_z, g.ego_heading,
                                g.obs_x[i], g.obs_y[i], g.obs_z[i],
                                g.obs_length[i], g.obs_width[i], g.obs_height[i],
                                g.obs_heading[i], 3.0, 2.0);
                            if (d < forward_space_m) forward_space_m = d;
                        }
                    }
                }
                /* 512 点细生成 + 段感知下采样到 64：Phase 0 倒车 3.4s×20Hz
                 * 就吃掉 69 点，直接生成 64 点必截断满舵弧（kappa 全 0 →
                 * control 认不出机动，2026-08-03 demo5 实测）。 */
                static TrajectoryPoint uturn_big[512];
                int big_n = generate_uturn_trajectory(uturn_big, 512,
                                                  g.ego_x, g.ego_y, g.ego_heading,
                                                  g.ego_v, wheelbase,
                                                  forward_space_m);
                n_pts = downsample_uturn(uturn_big, big_n, points, 64);
                memcpy(g.uturn_cache, points, sizeof(TrajectoryPoint) * (size_t)n_pts);
                g.uturn_cache_n = n_pts;
                g.uturn_cache_ego_x = g.ego_x;
                g.uturn_cache_ego_y = g.ego_y;
                LOG_INFO("planning", "[UTURN] planner generated %d pts (ego_x=%.1f y=%.2f h=%.2f v=%.1f fwd=%.1fm) — cached, replay until exit",
                         n_pts, g.ego_x, g.ego_y, g.ego_heading, g.ego_v, forward_space_m);
                /* ── 掉头曲率-速度约束校验（M4，planning 重生）──
                 * 掉头弧 κ≈0.18 → 进弯 v ≤ sqrt(a_lat_max/κ) ≈ 5.3 m/s。
                 * 当前生成器已「刹 0 + uturn_speed=2.5 进弯」满足，此为防线：
                 * 未来掉头速度调高时 ST 图曲率约束自动压速，不依赖 behavior
                 * 兜底（v≤5 触发）。与 §8.5 可行性检查同式（v²·κ ≤ 5）。 */
                for (int i = 0; i < n_pts; i++) {
                    double k = fabs((double)points[i].kappa);
                    if (k > 1e-6) {
                        double v_lim = 0.95 * sqrt(STG_A_LAT_MAX / k);
                        if ((double)points[i].v > v_lim) {
                            LOG_WARN("planning", "[UTURN] pt %d κ=%.3f v=%.1f > 曲率限 %.1f — 压速",
                                     i, k, (double)points[i].v, v_lim);
                            points[i].v = (float)v_lim;
                        }
                    }
                }
                /* 跳过 stitch（掉头是全新轨迹，不与上帧拼接） */
                use_stitch = false;
                    /* 非 Frenet 模式（泊车/掉头替代规划器在工作）：
                     * 持续达标/停稳才清降级（R5：一帧模式
                     * 抖动不清锚），不让 health/debug 跨模式残留恒
                     * -1；回 Frenet 再失败重新打锚。 */
#ifdef HAVE_FRENET
                    if (g.frenet_tracker.degraded &&
                        g.frenet_tracker.on_non_frenet(clock_now_us(),
                                                       g.ego_v)) {
                        LOG_INFO("planning",
                                 "frenet degraded cleared by sustained "
                                 "non-frenet mode (total=%llu)",
                                 (unsigned long long)g.frenet_tracker.total_failures);
                        g.frenet_degraded_health.store(false);
                    }
#endif
                /* 跳过下方所有 Frenet 规划逻辑 */
                goto publish_trajectory;
            }

            double s_out[50], d_out[50], spd_out[50];

#ifdef HAVE_FRENET
            {
                /* map_ref 是 flowsim 发布的 route centerline 前视参考线时，
                 * Frenet 初始条件必须投影到该参考线本地弧长坐标系，不能再把全局
                 * ego_x 当 ego_s。否则右转/支路场景下 s 与参考线语义错位，control
                 * 只会忠实跟踪一条已经偏出路沿的坏轨迹。 */
                const bool frenet_inputs_finite =
                    std::isfinite(ego_ref_s) && std::isfinite(ego_ref_d) &&
                    std::isfinite(g.ego_v) && std::isfinite(command_speed);
                /* 真实横向速度进 Frenet 初值：重规划假装横向静止会把
                 * quintic 剖面越修越陡，变道过冲出路（r157_cut_out
                 * nightly 回归：航向 -0.40rad 穿过目标线仍按静止规划）。
                 * d 为左法向坐标，d_dot = v·sin(heading - ref_heading)。 */
                double ego_d_dot = 0.0;
                {
                    double tmp_s = 0.0, tmp_d = 0.0, ref_h = g.ego_heading;
                    if (project_to_reference_path(g.ego_x, g.ego_y,
                                                  tmp_s, tmp_d,
                                                  nullptr, nullptr,
                                                  &ref_h)) {
                        ego_d_dot = g.ego_v *
                            std::sin(g.ego_heading - ref_h);
                    }
                }
                n_wp = frenet_inputs_finite
                    ? frenet_plan_lat(g.frenet,
                                      ego_ref_s, ego_ref_d, ego_d_dot,
                                      g.ego_v, command_speed,
                                      s_out, d_out, spd_out, 50)
                    : 0;
                if (n_wp >= 3 &&
                    !flowengine::frenet_outputs_finite(s_out, d_out, spd_out,
                                                       n_wp)) {
                    /* 输出非有限整帧按规划失败：旧口径靠发布边界有限性
                     * 门判 invalid，control 直接 park，无降级轨迹。 */
                    n_wp = 0;
                }
                if (n_wp < 3) {
                    /* Frenet 规划失败降级（frenet_failure_policy.h）：
                     * 横向保持当前偏移，纵向封顶以失败起始速度为锚
                     * 2.5m/s² 衰减到 0（持续失败=受控停车），封顶压
                     * command_speed 使 ST 图速度目标同步降级。旧口径
                     * 全速直行 50m + 日志一生一次 + valid/health 全绿，
                     * 障碍封死候选时恰恰全速直行。 */
                    frenet_failed_frame = true;
                    const uint64_t now_us = clock_now_us();
                    /* 状态机打锚/续锚：恢复观察期内再失败不重置
                     * 锚点，封顶沿原锚持续衰减（间歇失败不回速）。 */
                    const double cap = g.frenet_tracker.on_failure(
                        now_us, g.ego_v, command_speed);
                    g.frenet_degraded_health.store(true);
                    if (g.frenet_tracker.consecutive_failures == 1 ||
                        g.frenet_tracker.consecutive_failures % 100 == 0) {
                        LOG_WARN("planning",
                                 "frenet_plan failed n_wp=%d (handle=%d inputs_finite=%d) "
                                 "— degraded fallback: hold lateral, speed cap %.2f "
                                 "(consecutive=%u total=%llu elapsed=%.1fs)",
                                 n_wp, g.frenet ? 1 : 0,
                                 frenet_inputs_finite ? 1 : 0, cap,
                                 g.frenet_tracker.consecutive_failures,
                                 (unsigned long long)g.frenet_tracker.total_failures,
                                 g.frenet_tracker.elapsed_s(now_us));
                    }
                    command_speed = cap;
                    double horizon = 50.0;
                    int n = 10;
                    for (int i = 0; i < n; i++) {
                        s_out[i] = ego_ref_s + horizon * (double)i / (double)(n - 1);
                        d_out[i] = ego_ref_d;  /* 保持当前横向位置 */
                        spd_out[i] = cap;
                    }
                    n_wp = n;
                } else {
                    /* 恢复迟滞：连续成功帧数+跨度达标才解除。
                     * 观察期内本帧仍是降级帧（横向不发起变道
                     * 剖面、command_speed 继续压封顶），health
                     * 保持 -1 不闪烁；单帧成功不清锚。 */
                    const uint32_t failures_before =
                        g.frenet_tracker.consecutive_failures;
                    bool just_recovered = false;
                    const double cap = g.frenet_tracker.on_success(
                        clock_now_us(), command_speed, &just_recovered);
                    if (just_recovered) {
                        LOG_INFO("planning",
                                 "frenet_plan recovered after %u consecutive "
                                 "failures (total=%llu, hysteresis %u frames)",
                                 failures_before,
                                 (unsigned long long)g.frenet_tracker.total_failures,
                                 flowengine::kFrenetRecoverySuccessFrames);
                        g.frenet_degraded_health.store(false);
                    } else if (cap >= 0.0) {
                        frenet_failed_frame = true;
                        command_speed = cap;
                        /* 观察期横向真保持（R5）：旧口径只抑制
                         * 变道剖面/lane-keep 覆盖，solver 的 d_out
                         * 仍直接生效，与「横向保持」宣称差一格。
                         * 恢复达标前横向恒为当前偏移。 */
                        for (int i = 0; i < n_wp; i++)
                            d_out[i] = ego_ref_d;
                    }
                }
            }
#else
            /* Fallback: 生成简单的车道保持 + 恒速轨迹。无 Frenet
             * 构建是永久降级，degraded 恒置位、health 恒 -1，
             * 不冒充完整规划（日志周期重复见循环尾）。 */
            g.frenet_tracker.degraded = true;
            g.frenet_tracker.cap_mps = -1.0; /* 永久降级无封顶语义 */
            g.frenet_degraded_health.store(true);
            {
                double horizon = 50.0;   /* 前方 50m */
                int n = 10;              /* 10 个路径点 */
                for (int i = 0; i < n; i++) {
                    s_out[i] = ego_ref_s + horizon * (double)i / (double)(n - 1);
                    d_out[i] = ego_ref_d;  /* 保持当前参考线横向位置 */
                    spd_out[i] = command_speed;
                }
                n_wp = n;
            }
#endif

            /* 变道时覆盖 d_out：Frenet 规划器只知收敛到参考线中心 (d=0)，
             * 不知目标车道偏移。behavior_planner 下发的 target_lane_idx 必须
             * 通过 d_out 显式插值到目标车道，否则车永远不变道。
             * 对 fallback 路径（d_out 恒为 ego_ref_d）同样适用。
             *
             * 渐变形态 = 圆弧 sagitta（2026-08 用户规范 + HTML 车辆实验室
             * 验证："左变道每一个方向盘固定就是一个圆弧，是圆的一部分，
             * 车头先进"）：d(s) = R·(1-cos(s/R))，固定曲率（固定方向盘）
             * 的圆的一段。车头沿弧线先转进目标车道，车身/屁股沿弧线跟随。
             * 与 tools/vehicle_lab.html 的操控行为一致。
             *
             * 数值稳健性（上次圆弧实现乱飞的修复）：
             *   - 变道纵向长度固定 L=50m，不依赖 target_ref_s 投影（投影
             *     在弯道/异常位置可能返回远点 → R 巨大 → cos 参数极小）。
             *   - D 取目标投影 d 与当前 d 之差（有界）。
             *   - 圆弧半径 R = (L²+D²)/(2|D|)，|D| 下限保护。 */
            if (!frenet_failed_frame && g.has_behavior && n_wp > 2 &&
                (g.current_behavior.command == BEH_LEFT_CHANGE || g.current_behavior.command == BEH_RIGHT_CHANGE)) {
                /* W1: 参考线已是目标车道中心线（lane_ref 按 target_lane_offset 平移），
                 * 变道目标在 Frenet 坐标系中即 d=0，起点 ego_ref_d（相对目标车道中心）
                 * 约 ±lane_width。quintic 从当前车道中心平滑过渡到目标车道中心。
                 * 禁止先用 legacy road_center_y(x) 拼世界 y 再投影：road_network
                 * S 弯没有 legacy curve 参数，该函数返回 0，目标点会被投影成
                 * 随道路中心漂移的 d（实测 -7m），轨迹因此驶出护栏。 */
                const double target_ref_d = 0.0;
                {
                    /* 最外侧车道为目标时路缘余量仅 ~0.75m，剖面拉长到 70m
                     * 降横向速度峰值，防航向过冲冲出路缘 (r157_cut_out)。 */
                    const double L = (std::fabs(g.target_lane_offset) >= 4.5)
                        ? 70.0 : 50.0;
                    /* |D|<=0.2 也必须覆盖：quintic 拒绝小位移时若整段跳过，
                     * d_out 保留 Frenet 候选，前视点可 overshoot 到目标车道
                     * 外侧 -1.73m 拽车出路缘 (r157_cut_out 实测)。 */
                    if (std::fabs(target_ref_d - ego_ref_d) < 8.0) {
                        const double D = target_ref_d - ego_ref_d;
                        /* 五次多项式横向轨迹（Apollo LateralQPOptimizer 标准解，
                         * 2026-08-04 用户认可的 Apollo 对齐路线第一步）：
                         *   l(s) = a0 + a1·s + a2·s² + a3·s³ + a4·s⁴ + a5·s⁵
                         * 边界条件：起点/终点横向位置 = l0/l1，横向速度、加速度
                         * = 0（a1=a2=0）→ 车头渐进偏转（标准 S 曲线，jerk 连续），
                         * 横向速度先增后减。替换手工 smoothstep/圆弧插值。 */
                        const double L2 = L * L, L3 = L2 * L, L4 = L3 * L, L5 = L4 * L;
                        const double a3 = 10.0 * D / L3;
                        const double a4 = -15.0 * D / L4;
                        const double a5 = 6.0 * D / L5;
                        for (int i = 0; i < n_wp; i++) {
                            const double t = (double)i / (double)(n_wp - 1);
                            const double s = t * L;
                            if (!planning_coord::quintic_lane_change(
                                    ego_ref_d, target_ref_d, L, s, d_out[i])) {
                                /* |D|<=0.2 时 quintic 拒绝：手动 smoothstep，
                                 * 否则 d_out 保留 Frenet 候选，实测前视点
                                 * overshoot 到目标车道外 -1.73m 把车拽出路缘
                                 * (r157_cut_out)。 */
                                const double u = s / L;
                                const double blend = u * u * u *
                                    (10.0 + u * (-15.0 + 6.0 * u));
                                d_out[i] = ego_ref_d + D * blend;
                            }
                            /* 变道剖面不得越过目标车道中心外侧 0.35m：
                             * 起点与目标之间的单调走廊钳制。 */
                            const double overshoot =
                                (std::fabs(g.target_lane_offset) >= 4.5)
                                ? 0.10 : 0.35;
                            const double lo = (ego_ref_d < target_ref_d
                                ? ego_ref_d : target_ref_d) - overshoot;
                            const double hi = (ego_ref_d > target_ref_d
                                ? ego_ref_d : target_ref_d) + overshoot;
                            if (d_out[i] < lo) d_out[i] = lo;
                            if (d_out[i] > hi) d_out[i] = hi;
                        }
                        /* kappa 前馈：五次多项式曲率 l''/(1+l'²)^1.5，取中段
                         * 曲率近似（l''(L/4) = 5.625·D/L²，端点 l''=0）——
                         * 变道中段曲率最大，符号随 D（右变道曲率负）。 */
                        const double sm = L * 0.25;
                        const double kappa_m = 6.0 * a3 * sm
                                             + 12.0 * a4 * sm * sm
                                             + 20.0 * a5 * sm * sm * sm;
                        g.lane_change_kappa = kappa_m;
                        g.lane_change_kappa_active = 1;
                    }
                }
            } else {
                g.lane_change_kappa_active = 0;
            }

            /* 最外侧车道变道限速：路缘余量仅 ~0.75m，18m/s 下横向
             * 惯性 + 控制时序空档（实测 0.36s 无纠偏）必过冲出路
             * （r157_cut_out nightly 回归出路 1.4~1.6m）。变道期压到
             * 12m/s，横向速度峰值与空档滑移量同比下降；变道完成
             * behavior 切 CRUISE 后自动恢复巡航速。 */
            if (g.has_behavior &&
                (g.current_behavior.command == BEH_LEFT_CHANGE ||
                 g.current_behavior.command == BEH_RIGHT_CHANGE) &&
                std::fabs(g.target_lane_offset) >= 4.5 &&
                command_speed > 12.0) {
                command_speed = 12.0;
            }

            /* 行为规划下发的 command_speed 是硬约束，不是 Frenet 的优化目标。
             * Frenet 只决定横向路径（s, d），纵向速度全由 command_speed 确定。
             * 从当前速度线性过渡到目标速度，保证轨迹末点 100% 跟踪行为指令。 */
            if (n_wp > 2) {
                double v0 = g.ego_v;  /* 用车子实际速度，不是 Frenet 首点（可能已被设为目标速度） */
                for (int i = 0; i < n_wp; i++) {
                    double t = (double)i / (double)(n_wp - 1);
                    spd_out[i] = v0 * (1.0 - t) + command_speed * t;
                }
                /* 降级帧剖面下限：线性斜坡铺满 50m 在 ST 失败
                 * 回退时减速度约 -v²/50、cap=0 低速蠕行无界。
                 * 按空间衰减剖面再压一遍（ST 成功时 points 另
                 * 有同剖面钳制，见下方反填后）。 */
                if (frenet_failed_frame &&
                    g.frenet_tracker.cap_mps >= 0.0) {
                    for (int i = 0; i < n_wp; i++) {
                        const double allow =
                            flowengine::frenet_fallback_profile_speed(
                                g.frenet_tracker.cap_mps, v0,
                                s_out[i] - s_out[0]);
                        if (spd_out[i] > allow) spd_out[i] = allow;
                    }
                }
            }

            /* 车道保持：直接设目标车道中心，不再渐变混合。
             * 旧实现用线性渐变 d_out = d_out*(1-t) + target_lane_offset*t，
             * 0.5s 前视点只混合了 ~10% 的 target_lane_offset，Frenet 的
             * kd=1.0 代价又往 d=0（道路中心）拉 → 车逐渐偏离车道中心。
             * 修复：Frenet 设 kd=0（不再拉 d=0），此处巡航时直接锁定
             * target_lane_offset，控制层前视点拿到的就是精确车道中心。
             * 变道时 d_out 由上方 1668-1684 的变道逻辑覆盖，此处跳过。 */
            if (n_wp > 0) {
                bool in_lane_change = (g.has_behavior &&
                    (g.current_behavior.command == BEH_LEFT_CHANGE ||
                     g.current_behavior.command == BEH_RIGHT_CHANGE));
                /* W1: 有 lane_ref 时参考线已是目标车道中心，FOT 的 kd>0 自行居中，
                 * 此处不覆盖 → 避障时 Frenet 横向偏移真正生效。
                 * 无 lane_ref（老场景/直线 fallback）时参考线仍是道路中心，
                 * 必须显式把 d_out 设到目标车道中心，否则车永远不变道/不居中。 */
                if (frenet_failed_frame) {
                    /* 降级帧横向保持 ego_ref_d：不归零到车道中心、
                     * 不设目标车道偏移，盲目横移比保持更危险。 */
                } else if (!in_lane_change && g.lane_ref_count < 2) {
                    for (int i = 0; i < n_wp; i++) {
                        d_out[i] = g.target_lane_offset;
                    }
                } else if (!in_lane_change) {
                    /* lane_ref 有效：d=0 即目标车道中心。
                     *
                     * 2026-10-08 压线自锁修复 + 弯道滞后放大消除：
                     * `frenet_plan` 每周期从自车当前横向偏移 `ic.c_d = ego_ref_d`
                     * 重新规划五次多项式。若终端无障碍偏移（`|d_out[last]| <= 0.25m`），
                     * 0.5s 前瞻点仍保留约 90% 的 `ego_ref_d`，会把弯道上的微小稳态
                     * 控制偏差放大 ~10 倍并反复撞上 `[LANE_EDGE]`。`resolve_lane_keep_d_profile`
                     * 在无偏移避让时直接归零整条剖面，仅在主动偏出中心时保留 `safe_band`
                     * 边界保护。 */
                    const double lane_w = g.lane_width > 1.0 ? g.lane_width : 3.5;
                    double safe_band = lane_w * 0.5 - g.cfg_ego_half_width_m
                                       - g.cfg_lane_edge_guard_m;
                    if (safe_band < 0.0) safe_band = 0.0;
                    int forced = 0;
                    planning_coord::resolve_lane_keep_d_profile(
                        d_out, n_wp, safe_band, &forced);
                    if (forced > 0 && g.plan_count % 100 == 0) {
                        LOG_WARN("planning",
                                 "[LANE_EDGE] forced %d/%d traj pts to lane center: "
                                 "band=%.2fm (lane_w=%.2f ego_hw=%.2f guard=%.2f)",
                                 forced, n_wp, safe_band, lane_w,
                                 g.cfg_ego_half_width_m, g.cfg_lane_edge_guard_m);
                    }
                }
            }

            /* 最小空间视界保底：低速或匝道压速时 Frenet 固定时间域轨迹会缩成十余米，
             * 沿有效参考线平滑延拓到 ≥30m（不超参考线总长），避免下游前视退化与画面短线抖动。 */
            if (n_wp >= 2 && (g.lane_ref_count >= 2 || has_fresh_map_ref())) {
                const bool use_lane = (g.lane_ref_count >= 2);
                const double* rs = use_lane ? g.lane_ref_s : g.map_ref_s;
                const int     rn = use_lane ? g.lane_ref_count : g.map_ref_count;
                const double total_s = (rn >= 2) ? rs[rn - 1] : 0.0;
                const double s_start = s_out[0];
                const double s_end   = s_out[n_wp - 1];
                const double min_horizon = 30.0;
                double target_end = s_start + min_horizon;
                if (target_end > total_s) target_end = total_s;
                if (s_end - s_start < min_horizon - 2.0 && target_end > s_end + 1.0 && n_wp < 50) {
                    const int room = 50 - n_wp;
                    const double rem = target_end - s_end;
                    const int ext_n = (room < 10) ? room : 10;
                    const double d_last = d_out[n_wp - 1];
                    const double v_last = spd_out[n_wp - 1];
                    for (int k = 1; k <= ext_n; k++) {
                        const double f = (double)k / (double)ext_n;
                        s_out[n_wp]   = s_end + rem * f;
                        d_out[n_wp]   = use_lane ? (d_last * (1.0 - f)) : d_last;
                        spd_out[n_wp] = v_last;
                        n_wp++;
                    }
                }
            }

            /* §9 轨迹拼接 */
            g.stitch_total_count++;
            if (g.prev_traj.point_count > 0 && g.prev_traj_stamp_us > 0) {
                /* 计算当前时刻在上一帧轨迹上的时间偏移 */
                uint64_t dt_us = clock_now_us() - g.prev_traj_stamp_us;
                if (dt_us < 500000) {  /* 只在上帧 0.5s 内有效 */
                    double pred_x, pred_y, pred_h, pred_v, pred_a;
                    if (traj_interpolate(&g.prev_traj, (uint32_t)dt_us,
                                          &pred_x, &pred_y, &pred_h, &pred_v, &pred_a)) {
                        /* 一致性检查 */
                        double pos_diff = hypot(pred_x - g.ego_x, pred_y - g.ego_y);
                        double spd_diff = fabs(pred_v - g.ego_v);
                        if (pos_diff < 2.0 && spd_diff < 3.0) {
                            use_stitch = true;
                        }
                    }
                }
            }

            /* ── 构建二进制 Trajectory 数组 ── */
            if (n_wp > 0) {
                /* 移除错误的 command_speed = max(command_speed, spd_out[0]) 逻辑。
                 * 原注释担心的"停车闭锁"(v=0→target=0→永远0)实际不成立：
                 *   - 红灯时 TL override 强制 command_speed=0
                 *   - 灯转绿后 TL override 不再触发（dx_tl<=0 或 state==green），
                 *     command_speed 自然回到巡航/跟车速度，不会被锁在0
                 *
                 * 而这行代码的实际危害是：FOLLOW 降速时，spd_out[0]≈当前车速(如15m/s)，
                 * 会把 behavior 下发的 lead_speed(如7m/s) 覆盖回去，导致 PID 永远追不到
                 * 目标速度，ego 以15m/s直冲7m/s前车→追尾。
                 *
                 * 加速度/减速度限制由 control 侧 PID 和 safety_control 负责，
                 * planning 不应在此处"帮倒忙"。 */
                if (command_speed > environment_max_speed)
                    command_speed = environment_max_speed;
                if (command_speed < 0.0) command_speed = 0.0;

                /* ── 红绿灯速度 override 已删除（planning 重生 M1）──
                 * 旧实现在此按 brake_dist+20m 提前触发重建 spd_out 斜坡到 0，
                 * 是「线性斜坡 + override 堆」的典型成员（每场景一个 override，
                 * 各有边界 bug：闯灯/停后不走/返程误停对向灯）。
                 * 现由 ST 图 + DP 统一处理：红灯作为 StgRedWall 约束进
                 * st_graph_plan()（下方），制动自洽 v≤sqrt(2·a_max·(stop_s-s))
                 * 自动提前压速，变绿后墙消失剖面自然恢复 —— 无 override。 */
                for (int i = 0; i < n_wp && n_pts < 64; i++) {
                    points[n_pts].t_rel_us = (uint32_t)(i * 100000);  /* 100ms per point (10Hz trajectory), in µs */
                    points[n_pts].x = 0.0f;   /* 占位，下面 Frenet→Cartesian 回填 */
                    points[n_pts].y = 0.0f;
                    points[n_pts].s = (float)s_out[i];
                    points[n_pts].l = (float)d_out[i];
                    points[n_pts].heading = 0.0f;  /* 占位 */
                    points[n_pts].kappa = 0.0f;    /* 占位 */
                    points[n_pts].v = (float)spd_out[i];
                    points[n_pts].a = 0.0f;
                    points[n_pts].jerk = 0.0f;
                    points[n_pts].z = (float)g.ego_z;
                    points[n_pts].grade = (float)g.road_grade;
                    n_pts++;
                }
                /* ── Frenet→Cartesian 回填：用 (s, d) 沿参考路径映射回全局 x/y/heading/kappa ── */
                double ref_h[64] = {};
                bool ref_valid[64] = {};
                double l_ref_off[64] = {};
                double l_rel_lane_ref[64] = {};
                const int hn = n_pts <= 64 ? n_pts : 64;
                if (g.lane_ref_count >= 2) {
                    /* 双向路双黄线硬护栏：Frenet 横向避让/微调不得越过道路中心线
                     * 闯入对向车道（media_1794984324367_caa80166 复盘）。
                     * 逐点取 lane_ref 相对 map_ref 的偏移（接缝处路段模型会变，
                     * 不能再用单一 target_lane_offset）。 */
                    for (int i = 0; i < hn; i++) {
                        l_ref_off[i] = lane_ref_offset_at_s(
                            (double)points[i].s, g.target_lane_offset);
                        points[i].l = (float)planning_coord::clamp_double_yellow_lateral(
                            l_ref_off[i], (double)points[i].l, g.road_oneway != 0);
                    }
                }
                for (int i = 0; i < hn; i++) {
                    double cx, cy, ch, ck;
                    if (frenet_to_cartesian((double)points[i].s, (double)points[i].l,
                                             cx, cy, ch, ck)) {
                        points[i].x = (float)cx;
                        points[i].y = (float)cy;
                        points[i].heading = (float)ch;
                        points[i].kappa = (float)ck;
                        ref_h[i] = ch;
                        ref_valid[i] = true;
                    }
                }
                /* TrajectoryPoint.l 坐标系契约（2026-12 起）：l 为相对 **lane_ref**
                 * （目标车道中心参考线）的横向偏移 d_out（即 frenet 规划输出），
                 * 不再叠加 l_ref_off 变成相对 map_ref 的绝对偏移。
                 * control 的 query_ref_at 用 p - l·n̂ 重建 lane_ref 中心，再加
                 * lookahead lane_d·n̂ 得目标点 = p_local + (d_out_look - d_out_local)n̂：
                 * 既保留 0.5s 前视（变道/避障收敛），又不会在道路连接处把
                 * 「本地 lane_ref 位置」与「前视点另一路段的绝对 offset」混加
                 * （旧契约在 2→8 / 8→2 接缝导致 target 跳 1~10m）。 */
                for (int i = 0; i < hn; i++) {
                    l_rel_lane_ref[i] = (double)points[i].l;
                    points[i].l = (float)l_rel_lane_ref[i];
                }
                /* 轨迹 heading 重构：内点用对称中心差分保留变道 dl/ds 倾角并消除弯道前向弦
                 * 偏置 `-ds/(2R)`；起终点用参考切线 `ref_h` 叠加邻点横向斜率。 */
                if (hn > 0) {
                    double tx[64], ty[64], ts[64], tl[64], th[64];
                    for (int i = 0; i < hn; i++) {
                        tx[i] = (double)points[i].x;
                        ty[i] = (double)points[i].y;
                        ts[i] = (double)points[i].s;
                        /* 端点 heading 修正的 dl/ds 必须是相对 lane_ref 的偏移
                         * （lane_ref 自身几何已把接缝 taper/车道中心曲率算进
                         * ref_h 切线）；用含 l_ref_off 的绝对 l 会把 taper 斜率
                         * 加两遍，端点 heading 偏 ~0.25rad → 接缝处 steer 甩动。 */
                        tl[i] = l_rel_lane_ref[i];
                        th[i] = (double)points[i].heading;
                    }
                    planning_coord::refine_trajectory_headings(
                        tx, ty, ts, tl, ref_h, ref_valid, hn, th);
                    for (int i = 0; i < hn; i++) {
                        points[i].heading = (float)th[i];
                    }
                }
                /* 变道段 kappa = 圆弧固定曲率（固定方向盘，2026-08）：
                 * control 的 kappa 前馈（ff_term = wb·kappa）让车沿圆弧走，
                 * 而不是靠反馈慢慢追上。frenet_to_cartesian 的 kappa=0
                 * （参考线直线），圆弧曲率在这里显式填入。 */
                if (g.lane_change_kappa_active) {
                    for (int i = 0; i < n_pts; i++) {
                        points[i].kappa = (float)g.lane_change_kappa;
                    }
                }

#ifdef HAVE_FRENET
                /* ── ST 图 + DP 速度规划（planning 重生 M1）──
                 * 替换 1961 行的线性斜坡（spd_out = v0*(1-t)+command_speed*t）：
                 * 那个斜坡无曲率/制动/红灯距离自适应，所有场景靠 override 堆
                 * 打补丁。这里用轨迹自身 kappa 剖面（已回填）+ 红绿灯墙 +
                 * 制动自洽解出沿 s 的速度剖面，反填 points[].v。
                 * 设计文档：docs/PLANNING_SPEED_UPGRADE_DESIGN.md */
                if (n_pts > 2) {
                    StgInput stg;
                    memset(&stg, 0, sizeof(stg));
                    stg.v0 = g.ego_v;
                    if (stg.v0 < 0.0) stg.v0 = 0.0;
                    stg.v_target = command_speed;  /* 行为指令是优化目标，非硬约束 */
                    stg.t0 = (double)clock_now_us() / 1e6;  /* 全局时间：墙变绿才消失 */
                    stg.stop_s = -1.0;
                    stg.kappa_fn = nullptr;
                    stg.kappa_user = nullptr;
                    stg.n_obstacles = 0;

                    /* 红绿灯 → ST 图墙（方向感知沿用 1221fad 同式推导：
                     * 返程翻转 dx + 只响应本侧车道灯。掉头后对向灯不再误停） */
                    if (g.has_traffic_lights) {
                        for (int ti = 0; ti < g.tl_count && stg.n_walls < 4; ti++) {
                            double dx_tl = 0.0;
                            int eff_state = TL_GREEN;
                            double eff_remain = 0.0;
                            if (!traffic_light_stop_needed(ti, dx_tl, eff_state,
                                                           &eff_remain)) continue;
                            if (dx_tl > 120.0) continue;  /* 视界内才参与 */
                            if (eff_state == TL_YELLOW &&
                                adas_planning::yellow_light_can_clear(
                                    dx_tl, g.ego_v, eff_remain)) {
                                continue;
                            }
                            /* ST 图坐标从 ego 起算，停止线必须使用方向投影距离，
                             * 不能塞世界 x；否则 wall 与 s_list(0..horizon) 不同系，
                             * 约束形同虚设并导致闯红。 */
                            stg.walls[stg.n_walls].stopline_s = dx_tl;
                            stg.walls[stg.n_walls].t_red = -1.0;  /* 红/黄=一直红（阶段 1 简化） */
                            /* 给控制跟踪、定位采样和车头长度留足余量，目标停在
                             * 停止线前 5m，避免速度剖面数学上到零但车辆中心因
                             * 离散控制跨线。 */
                            stg.walls[stg.n_walls].wall_margin = 5.0;
                            stg.n_walls++;
                        }
                        /* 最近红墙 → 硬停点（制动自洽从墙前开始压速；已紧贴停止线则钳位到 0 保持刹停） */
                        for (int w = 0; w < stg.n_walls; w++) {
                            double d = adas_planning::tl_effective_stop_s(
                                stg.walls[w].stopline_s, stg.walls[w].wall_margin);
                            stg.stop_s = adas_planning::merge_min_stop_s(stg.stop_s, d);
                        }
                    }
                    stg.stop_s = adas_planning::merge_min_stop_s(stg.stop_s, yield_stop_s);

                    /* route 终点停车：终点在 ST 视界内时注入 stop_s，DP 自动
                     * 刹停在终点前 5m（旧行为：ref_path 截断后车冲出 route
                     * 走廊 ~24m 被 ROAD_GUARD 拽停，陆家嘴实测）。
                     * behavior 已下发 U-turn / 返程中跳过：掉头轨迹自带停走。 */
                    {
                        bool uturn_cmd = g.has_behavior &&
                            g.current_behavior.command == BEH_U_TURN;
                        if (!uturn_cmd && !g.on_return &&
                            g.route_total_s > 1.0 && g.map_ref_rs0 >= 0.0) {
                            double stop_d = g.route_total_s - g.map_ref_rs0 - 5.0;
                            if (stop_d > 0.0 && stop_d < 89.0 &&
                                (stg.stop_s < 0.0 || stop_d < stg.stop_s)) {
                                stg.stop_s = stop_d;
                            }
                        }
                    }

                    /* 同向/静止障碍 → ST 图移动/静止占据（M2，planning 重生）。
                     * 只画本车道 ± 半路宽内（跨车道决策是 behavior 职责）：
                     * 对向车（沿向速度 < -2）不进图 —— 同车道头对头是逆行
                     * 异常，由会车让行 override（0.4× 降速给对向车绕行空间）
                     * 负责；停车让行模型已被仿真证伪（对向车会撞停着的车）。
                     * 占据检查含移动障碍：fabs(s - (s0 + v·(t-t0))) ≤ half_len
                     * —— 前车减速/静止时 DP 自然压速跟随，替代 TTC override
                     * 的标量限速（TTC 兜底保留作感知漏检安全网）。 */
                    if (g.has_vstate && stg.n_obstacles < STG_MAX_OBS) {
                        const double fwd_x = std::cos(g.ego_heading);
                        const double fwd_y = std::sin(g.ego_heading);
                        const double lane_half = g.lane_width * 0.5;
                        for (int i = 0; i < g.obs_count && stg.n_obstacles < STG_MAX_OBS; i++) {
                            const double rx = g.obs_x[i] - g.ego_x;
                            const double ry = g.obs_y[i] - g.ego_y;
                            const double along = rx * fwd_x + ry * fwd_y;       /* 沿车头前方 */
                            if (!pf_same_elevation_layer_along(g.obs_z[i], g.ego_z, along)) continue;
                            const double lat = std::fabs(-rx * fwd_y + ry * fwd_x);
                            if (along <= 0.0 || along > 80.0) continue;
                            if (lat > lane_half) continue;                        /* 本车道外 */
                            const double rel_v = g.obs_vx[i] * fwd_x + g.obs_vy[i] * fwd_y;
                            if (rel_v < -2.0) continue;                           /* 对向车不进图 */
                            stg.obstacles[stg.n_obstacles].s0 = along;
                            stg.obstacles[stg.n_obstacles].v = rel_v;
                            stg.obstacles[stg.n_obstacles].half_len = 2.5;        /* 车长/2+0.25 */
                            stg.obstacles[stg.n_obstacles].t_enter = 0.0;
                            stg.n_obstacles++;
                        }

                        /* M2: 消费 prediction/tracks 邻车道高概率 cut-in 目标进 ST 图。
                         * 缓存超龄（>500ms，与 prediction 过期契约同口径）整表失效：
                         * 预测停发后旧 cut-in 不得永久进 ST 图。 */
                        pthread_mutex_lock(&g.pred_mutex);
                        if (g.pred_cutin_rx_wall_us == 0 ||
                            clock_now_monotonic_wall_us() - g.pred_cutin_rx_wall_us
                                > 500000ULL) {
                            g.pred_cutin_count = 0;
                        }
                        for (int p = 0; p < g.pred_cutin_count && stg.n_obstacles < STG_MAX_OBS; p++) {
                            const auto& po = g.pred_cutin_targets[p];
                            if (po.along <= 2.0 || po.along > 65.0) continue;
                            if (po.rel_v < -2.0) continue;
                            if (std::fabs(po.lat) <= lane_half) continue; /* 已在车道内，原障碍物循环已加 */
                            stg.obstacles[stg.n_obstacles].s0 = po.along;
                            stg.obstacles[stg.n_obstacles].v = po.rel_v;
                            stg.obstacles[stg.n_obstacles].half_len = 3.0;
                            stg.obstacles[stg.n_obstacles].t_enter = po.t_enter > 0.0 ? po.t_enter : 1.5;
                            stg.n_obstacles++;
                        }
                        pthread_mutex_unlock(&g.pred_mutex);
                    }

                    /* kappa 剖面：用轨迹已回填的 kappa（含变道固定曲率）。
                     * 轨迹点 s 是 Frenet 弧长，直接作为 ST 图 s 轴 */
                    double kappa_at[STG_MAX_GRID];
                    double s_pts[STG_MAX_GRID];
                    int nk = n_pts < STG_MAX_GRID ? n_pts : STG_MAX_GRID;
                    for (int i = 0; i < nk; i++) {
                        s_pts[i] = (double)points[i].s - (double)points[0].s;  /* ego 系 */
                        kappa_at[i] = (double)points[i].kappa;
                    }
                    /* 线性插值查询 κ(s) */
                    struct { int n; double s[STG_MAX_GRID]; double k[STG_MAX_GRID]; } kctx;
                    kctx.n = nk;
                    for (int i = 0; i < nk; i++) { kctx.s[i] = s_pts[i]; kctx.k[i] = kappa_at[i]; }
                    stg.kappa_fn = [](double s, void* user) -> double {
                        auto* c = (decltype(kctx)*)user;
                        if (c->n < 2) return 0.0;
                        if (s <= c->s[0]) return c->k[0];
                        if (s >= c->s[c->n - 1]) return c->k[c->n - 1];
                        for (int i = 1; i < c->n; i++) {
                            if (s <= c->s[i]) {
                                double f = (c->s[i] - c->s[i - 1]) > 1e-9
                                         ? (s - c->s[i - 1]) / (c->s[i] - c->s[i - 1]) : 0.0;
                                return c->k[i - 1] + f * (c->k[i] - c->k[i - 1]);
                            }
                        }
                        return c->k[c->n - 1];
                    };
                    stg.kappa_user = &kctx;

                    StgResult stg_res;
                    if (st_graph_plan(&stg, &stg_res) == 0) {
                        /* 反填 points[].v：线性插值 ST 剖面速度 + 曲率/加减速前向后向平滑，
                         * 消除 1m 网格截断阶跃与弯心钳幅折角导致的 jerk 尖峰。 */
                        double lookahead = 0.3 * stg.v0;
                        double v_sm[256];
                        double s_sm[256];
                        double k_sm[256];
                        double a_sm[256];
                        double j_sm[256];
                        int m = n_pts < 256 ? n_pts : 256;
                        for (int i = 0; i < m; i++) {
                            double s_i = (double)points[i].s - (double)points[0].s + lookahead;
                            s_sm[i] = (double)points[i].s - (double)points[0].s;
                            k_sm[i] = (double)points[i].kappa;
                            v_sm[i] = planning_speed::sample_speed_linear(
                                stg_res.v_out, stg_res.n, STG_S_RES, s_i);
                        }
                        planning_speed::smooth_speed_profile(
                            s_sm, k_sm, m, STG_A_LAT_MAX, 3.0, STG_A_MAX,
                            environment_max_speed, v_sm, a_sm, j_sm);
                        for (int i = 0; i < m; i++) {
                            points[i].v = (float)v_sm[i];
                            points[i].a = (float)a_sm[i];
                            points[i].jerk = (float)j_sm[i];
                        }
                        for (int i = m; i < n_pts; i++) {
                            double s_i = (double)points[i].s - (double)points[0].s + lookahead;
                            double v_i = planning_speed::sample_speed_linear(
                                stg_res.v_out, stg_res.n, STG_S_RES, s_i);
                            double k = fabs((double)points[i].kappa);
                            if (k > 1e-6) {
                                double vmax = 0.9 * sqrt(5.0 / k);
                                if (v_i > vmax) v_i = vmax;
                            }
                            points[i].v = (float)v_i;
                        }
                    } else {
                        /* ST 图失败 → 保留 1961 线性斜坡（已在 spd_out，
                         * 降级帧已过剖面下限）；stop_s==0 时强制刹停 */
                        for (int i = 0; i < n_pts; i++) {
                            points[i].v = (stg.stop_s == 0.0) ? 0.0f : (float)spd_out[i];
                        }
                    }
                    /* 降级帧 ST 成功也钳剖面：v_target=cap 只约束
                     * 目标，剖面近端仍可高于空间衰减上限。 */
                    if (frenet_failed_frame &&
                        g.frenet_tracker.cap_mps >= 0.0) {
                        for (int i = 0; i < n_pts; i++) {
                            const double allow =
                                flowengine::frenet_fallback_profile_speed(
                                    g.frenet_tracker.cap_mps, g.ego_v,
                                    (double)points[i].s -
                                        (double)points[0].s);
                            if ((double)points[i].v > allow)
                                points[i].v = (float)allow;
                        }
                        /* 钳后重算 a/jerk/t_rel（R5）：旧口径只钳 v，
                         * a/jerk 仍是 ST 平滑剖面的、t_rel 恒
                         * 100ms/点，与发布 v/s 互相不一致。按钳后
                         * v(s) 逐段重算（R6 有界化，见
                         * FrenetFallbackRecompute：a/jerk/dt 全钳、
                         * t_rel 饱和不回绕、输出恒有限）。ST 成功/
                         * 失败两路都在此重算（本块在分支之后）。 */
                        flowengine::FrenetFallbackRecompute recompute;
                        for (int i = 0; i < n_pts; i++) {
                            if (i == 0) {
                                points[i].t_rel_us = 0;
                                points[i].a = 0.0f;
                                points[i].jerk = 0.0f;
                                continue;
                            }
                            const auto seg = recompute.next(
                                (double)points[i].s -
                                    (double)points[i - 1].s,
                                (double)points[i - 1].v,
                                (double)points[i].v);
                            points[i].a = (float)seg.a_mps2;
                            points[i].jerk = (float)seg.jerk_mps3;
                            points[i].t_rel_us = seg.t_rel_us;
                        }
                        /* 首点 a 回填首段 a（R7）：首段 jerk=0
                         * 须与发布 a 序列自洽，旧口径 a0=0 使
                         * 隐含 jerk (a1-0)/dt 可超 ±25 宣称界；
                         * 与 smooth a_out[0]=a_out[1] 同口径。
                         * 单点轨迹无首段，a0=0 不变。 */
                        if (n_pts >= 2)
                            points[0].a =
                                (float)recompute.first_a_mps2;
                    }
                }
#endif /* HAVE_FRENET */
            } else {
                /* 规划失败 → 停车（Apollo 原则：不能规划就停）
                 * 用 ego 当前位置 + v=0，control PID 会匀减速到 0。
                 * 不用 (0,0) ——否则 Stanley 疯狂转向。
                 * 不用 command_speed——planning 失败时不应继续按目标速度行驶。 */
                n_pts = 1;
                points[0].t_rel_us = 0;
                points[0].x = (float)g.ego_x;
                points[0].y = (float)g.ego_y;
                points[0].heading = (float)g.ego_heading;
                points[0].v = 0.0f;  /* 停车 */
                points[0].z = (float)g.ego_z;
                points[0].grade = (float)g.road_grade;
            }

publish_trajectory:
            for (int i = 0; i < n_pts; i++) {
                if (points[i].v > environment_max_speed) {
                    points[i].v = (float)environment_max_speed;
                }
            }
            /* ── 大升级③：Diffusion 小规划器精修（默认关闭）──
             * 对规则轨迹（Frenet/ST 输出）做锚定截断扩散精修：
             * 候选净空/代价不优于规则或不可行时逐点原样回退；
             * 横向偏离与速度比硬钳、起终点不变（入位契约）。
             * 障碍用喂 Frenet 的同一份缓存，口径一致。 */
            if (g.cfg_diffusion_gain > 0.0 && n_pts >= 3 && n_pts <= 64) {
                PlanningDiffusionPoint din[64], dout[64];
                PlanningDiffusionObstacle dobs[128];
                int dn_obs = g.frenet_obs_n;
                if (dn_obs > 128) dn_obs = 128;
                if (dn_obs < 0) dn_obs = 0;
                for (int i = 0; i < n_pts; i++) {
                    din[i].x = points[i].x;
                    din[i].y = points[i].y;
                    din[i].v = points[i].v;
                    din[i].t = (double)points[i].t_rel_us / 1e6;
                    din[i].heading = points[i].heading;
                }
                for (int i = 0; i < dn_obs; i++) {
                    dobs[i].x = g.frenet_obs_x[i];
                    dobs[i].y = g.frenet_obs_y[i];
                    dobs[i].w = g.frenet_obs_w[i];
                    dobs[i].l = g.frenet_obs_l[i];
                    dobs[i].vx = g.frenet_obs_vx[i];
                    dobs[i].vy = g.frenet_obs_vy[i];
                }
                PlanningDiffusionConfig dcfg =
                    planning_diffusion_default_config();
                dcfg.gain = g.cfg_diffusion_gain;
                /* 横向偏离不得越出车道安全带（与发布轨迹同一口径：
                 * safe_band = lane_width/2 - ego_half_width - guard）。 */
                {
                    double lane_w = (g.lane_width > 1.0) ? g.lane_width : 3.5;
                    double safe_band = lane_w * 0.5 - g.cfg_ego_half_width_m -
                                       g.cfg_lane_edge_guard_m;
                    if (safe_band < 0.0) safe_band = 0.0;
                    if (dcfg.max_lat_dev > safe_band)
                        dcfg.max_lat_dev = safe_band;
                }
                PlanningDiffusionResult dres;
                if (planning_diffusion_refine(
                        din, n_pts, g.ego_x, g.ego_y, g.ego_heading,
                        dn_obs > 0 ? dobs : nullptr, dn_obs,
                        &dcfg, dout, &dres)) {
                    g.diffusion_used_frames++;
                    for (int i = 0; i < n_pts; i++) {
                        double nx = -std::sin((double)points[i].heading);
                        double ny = std::cos((double)points[i].heading);
                        double dl = (dout[i].x - din[i].x) * nx +
                                    (dout[i].y - din[i].y) * ny;
                        points[i].x = (float)dout[i].x;
                        points[i].y = (float)dout[i].y;
                        points[i].v = (float)dout[i].v;
                        points[i].l = (float)((double)points[i].l + dl);
                        /* 精修在环境限速钳之后执行，速度缩放不得
                         * 绕过 environment_max_speed（A/B 实测：
                         * 积极锚 1.1x 让 ego 60s 多跑 106m）。 */
                        if (points[i].v > environment_max_speed)
                            points[i].v = (float)environment_max_speed;
                    }
                    if (g.diffusion_used_frames % 200 == 1) {
                        LOG_INFO("planning",
                                 "[diffusion] anchor=%d clr %.2f->%.2f "
                                 "cost %.1f->%.1f dev=%.2f scale=%.2f "
                                 "used=%llu fallback=%llu",
                                 dres.anchor_idx,
                                 dres.min_clearance_rule,
                                 dres.min_clearance_best,
                                 dres.cost_rule, dres.cost_best,
                                 dres.max_lat_dev_used,
                                 dres.speed_scale_used,
                                 (unsigned long long)g.diffusion_used_frames,
                                 (unsigned long long)g.diffusion_fallback_frames);
                    }
                } else {
                    g.diffusion_fallback_frames++;
                    if (g.diffusion_fallback_frames % 200 == 1) {
                        LOG_INFO("planning",
                                 "[diffusion] fallback reason=%d "
                                 "clr %.2f->%.2f cost %.1f->%.1f "
                                 "used=%llu fallback=%llu",
                                 dres.fallback_reason,
                                 dres.min_clearance_rule,
                                 dres.min_clearance_best,
                                 dres.cost_rule, dres.cost_best,
                                 (unsigned long long)g.diffusion_used_frames,
                                 (unsigned long long)g.diffusion_fallback_frames);
                    }
                }
            }
            /* ── 发布二进制 Trajectory ── */
            Trajectory traj;
            memset(&traj, 0, sizeof(traj));
            traj.seq = g.plan_count;
            traj.stamp_us = clock_now_us();
            traj.ref_line_id = 0;  /* No reference line yet */
            traj.point_count = (uint16_t)n_pts;
            traj.planner_state = 2; /* QP */
            traj.is_stitched = use_stitch ? 1 : 0;

            for (int i = 0; i < n_pts && i < 64; i++) {
                traj.points[i] = points[i];
            }

            /* ── W3 诊断：轨迹扫掠碰撞检查（只统计 + 限频告警，不改行为） ──
             * Frenet planner 内部的碰撞判定是"点测"（只问采样点是否落在障碍物里），
             * 采样间距可达数米；0.5m 的薄障碍（红灯虚拟墙就是 ol=0.5）可能整根落在
             * 两个采样点之间 → 点测放行、实际会撞。这里对**最终发布轨迹**做线段×AABB
             * 扫掠检查，先把"到底会不会发生"量化出来（traj_safety.c + 单测）。
             * 全部障碍物的 raw 计数只做诊断；真正接入可行性判断的是下面的
             * **静态 + 目标车道 + 60m 视界** 过滤结果，避免邻道静止车/路侧设施误刹。 */
            bool swept_static_reject = false;
            int  swept_static_seg = -1;
            bool swept_dynamic_reject = false;
            int  swept_dynamic_seg = -1;
#ifdef HAVE_FRENET
            if (n_pts >= 2 && g.frenet_obs_n > 0) {
                g.traj_swept_check_frames++;
                float sw_x[64], sw_y[64];
                int sw_n = (n_pts < 64) ? n_pts : 64;
                for (int i = 0; i < sw_n; i++) {
                    sw_x[i] = points[i].x;
                    sw_y[i] = points[i].y;
                }
                TrajSweptResult sw = traj_swept_check(sw_x, sw_y, sw_n,
                                                      g.frenet_obs_x, g.frenet_obs_y,
                                                      g.frenet_obs_w, g.frenet_obs_l,
                                                      g.frenet_obs_n);
                if (sw.hits > 0) {
                    g.traj_swept_hits += (uint32_t)sw.hits;
                    g.traj_swept_hit_frames++;
                    if (g.traj_swept_hit_frames % 20 == 1) {
                        LOG_WARN("planning",
                                 "[W3] 发布轨迹扫掠命中障碍物：累计 %u 帧 / %u 次，本帧 seg=%d obs=%d（pts=%d obs=%d）"
                                 " — Frenet 点测未拦下，详见 traj_safety.h",
                                 g.traj_swept_hit_frames, g.traj_swept_hits,
                                 sw.seg_idx, sw.obs_idx, sw_n, g.frenet_obs_n);
                    }
                }

                /* 过滤后的可行性判据：只保留
                 *   - 静止障碍（|v|<0.5 m/s，含红灯虚拟墙/路侧设施）
                 *   - 在自车目标车道带内（目标车道中心 ± 半车道 + 障碍半宽）
                 *   - 自车前方 60m 内
                 * 任一条件不满足的邻道车/路侧物不参与 traj.valid=0，避免 600s
                 * 实测 247 帧全量命中把车刹停。 */
                double fx[128], fy[128], fw[128], fl[128];
                int fn = 0;
                const double ch = std::cos(g.ego_heading);
                const double sh = std::sin(g.ego_heading);
                const double lane_w = (g.lane_width > 1.0) ? g.lane_width : 3.5;
                const double target_lat = g.target_lane_offset;
                for (int i = 0; i < g.frenet_obs_n && fn < 128; i++) {
                    if (std::hypot(g.frenet_obs_vx[i], g.frenet_obs_vy[i]) > 0.5) continue;
                    const double rx = g.frenet_obs_x[i] - g.ego_x;
                    const double ry = g.frenet_obs_y[i] - g.ego_y;
                    const double along = rx * ch + ry * sh;
                    const double lat = -rx * sh + ry * ch;
                    if (along < 0.0 || along > 60.0) continue;
                    const double margin = lane_w * 0.5 + g.frenet_obs_w[i] * 0.5 + 0.4;
                    if (std::fabs(lat - target_lat) > margin) continue;
                    fx[fn] = g.frenet_obs_x[i];
                    fy[fn] = g.frenet_obs_y[i];
                    fw[fn] = g.frenet_obs_w[i];
                    fl[fn] = g.frenet_obs_l[i];
                    fn++;
                }
                if (fn > 0) {
                    TrajSweptResult sw2 = traj_swept_check(sw_x, sw_y, sw_n,
                                                           fx, fy, fw, fl, fn);
                    if (sw2.hits > 0) {
                        g.traj_swept_static_hits += (uint32_t)sw2.hits;
                        if (sw2.seg_idx >= 0 && sw2.seg_idx < sw_n &&
                            (double)points[sw2.seg_idx].t_rel_us < 2500000.0) {
                            swept_static_reject = true;
                            swept_static_seg = sw2.seg_idx;
                        }
                    }
                }

                /* 动态障碍扫掠诊断（只计数，不参与 traj.valid —— 误刹风险高）。
                 * 过滤：运动障碍 + 自车目标车道带 + 2s 视界（v·2 + 6m 余量）。
                 * 目的：先量化"真实切入/加塞"会被扫掠抓到多少帧，再决定是否接入
                 * 可行性判断；邻道/横穿/远端目标不计入，避免 600s 长跑误刹。 */
                double dx[128], dy[128], dw[128], dl[128];
                int dn = 0;
                const double dyn_horizon = std::max(8.0, g.ego_v * 2.0 + 6.0);
                for (int i = 0; i < g.frenet_obs_n && dn < 128; i++) {
                    if (std::hypot(g.frenet_obs_vx[i], g.frenet_obs_vy[i]) <= 0.5) continue;
                    const double rx = g.frenet_obs_x[i] - g.ego_x;
                    const double ry = g.frenet_obs_y[i] - g.ego_y;
                    const double along = rx * ch + ry * sh;
                    const double lat = -rx * sh + ry * ch;
                    if (along < 0.0 || along > dyn_horizon) continue;
                    const double margin = lane_w * 0.5 + g.frenet_obs_w[i] * 0.5 + 0.4;
                    if (std::fabs(lat - target_lat) > margin) continue;
                    dx[dn] = g.frenet_obs_x[i];
                    dy[dn] = g.frenet_obs_y[i];
                    dw[dn] = g.frenet_obs_w[i];
                    dl[dn] = g.frenet_obs_l[i];
                    dn++;
                }
                if (dn > 0) {
                    g.traj_swept_dynamic_frames++;
                    TrajSweptResult sw3 = traj_swept_check(sw_x, sw_y, sw_n,
                                                           dx, dy, dw, dl, dn);
                    if (sw3.hits > 0) {
                        g.traj_swept_dynamic_hits += (uint32_t)sw3.hits;
                        if (sw3.seg_idx >= 0 && sw3.seg_idx < sw_n &&
                            (double)points[sw3.seg_idx].t_rel_us < 2000000.0) {
                            g.traj_swept_dynamic_close_frames++;
                            swept_dynamic_reject = true;
                            swept_dynamic_seg = sw3.seg_idx;
                        }
                        if (g.traj_swept_dynamic_close_frames > 0 &&
                            g.traj_swept_dynamic_close_frames % 40 == 1) {
                            LOG_INFO("planning",
                                     "[W3dyn] 动态障碍扫掠命中（诊断，不刹车）：close_frames=%u hits=%u "
                                     "cand=%d ego_v=%.1f horizon=%.1fm",
                                     g.traj_swept_dynamic_close_frames,
                                     g.traj_swept_dynamic_hits, dn, g.ego_v, dyn_horizon);
                        }
                    }
                }
            }
#endif

            /* §8.5 可行性检查 */
            traj.valid = 1;  /* 默认有效 */
            /* 有限性门在发布边界无条件执行（trajectory_validity.h）：
             * 全部 float 字段任一非有限整条判 invalid，空轨迹同样
             * invalid，control 走 park 兜底。旧门只挂 Frenet 路径
             * （n_wp>1）且只查 5 个字段，掉头/泊车 n_wp=0 整门跳过，
             * 含 NaN 的轨迹照样 valid=1。下面的 kappa/a_lat/v 范围
             * 检查与机动相关（掉头/泊车倒车 v 为负），仍只在 Frenet
             * 作用域。 */
            {
                int first_bad_pt = -1;
                const int finite_n = n_pts < 64 ? n_pts : 64;
                if (!flowengine::trajectory_points_finite(
                        traj.points, finite_n, &first_bad_pt)) {
                    traj.valid = 0;
                    LOG_WARN("planning",
                             "#%d non-finite/empty trajectory (n_pts=%d first_bad=%d n_wp=%d) — marking invalid",
                             g.plan_count, n_pts, first_bad_pt, n_wp);
                }
            }
            if (traj.valid && n_wp > 1) {
                for (int i = 0; i < n_pts && i < 64; i++) {
                    /* kappa 超限检查 */
                    if (fabs((double)traj.points[i].kappa) > 0.25) {  /* ~14deg steer equivalent */
                        traj.valid = 0;
                        break;
                    }
                    /* 横向加速度检查 */
                    double a_lat = (double)traj.points[i].v * (double)traj.points[i].v * fabs((double)traj.points[i].kappa);
                    if (a_lat > 5.0) {  /* 5 m/s² max lateral accel */
                        traj.valid = 0;
                        break;
                    }
                    /* 速度合法性 */
                    if ((double)traj.points[i].v < -0.5 ||
                        (double)traj.points[i].v > flowengine::kVehicleMaxMps * 1.1) {
                        traj.valid = 0;
                        break;
                    }
                }
            }
            /* #4: 全零退化轨迹检测 — 所有点 x==0 && y==0 时视为未初始化 */
            if (traj.valid && n_pts > 1) {
                int all_zero = 1;
                for (int i = 0; i < n_pts && i < 64; i++) {
                    if (fabs((double)traj.points[i].x) > 0.001 ||
                        fabs((double)traj.points[i].y) > 0.001) {
                        all_zero = 0;
                        break;
                    }
                }
                if (all_zero) {
                    traj.valid = 0;
                    LOG_WARN("planning", "#%d all-zero trajectory (x/y all ==0) — marking invalid",
                             g.plan_count);
                }
            }
            /* W3 接入：静态 + 目标车道 + 2.5s 视界的扫掠命中 → 判不可行。
             * 变道/掉头/泊车/汇入机动交给各自的安全复检，避免与机动轨迹冲突。 */
            if (swept_static_reject && traj.valid) {
                const bool maneuver =
                    (g.has_behavior &&
                     (g.current_behavior.command == BEH_LEFT_CHANGE ||
                      g.current_behavior.command == BEH_RIGHT_CHANGE ||
                      g.current_behavior.command == BEH_U_TURN)) ||
                    g.park_out_scenario.IsActive() ||
                    g.valet_parking_scenario.IsActive() ||
                    g.route_type == ROUTE_MERGE;
                /* 3 m/s 门槛：低速排队/红灯前 FOLLOW 已经在处理静止前车，
                 * 再判 invalid 会触发 control park fallback（full16 实测 24 帧
                 * reject 全部发生在 0.6~1.9 m/s 的红灯排队段）。扫掠守卫只负责
                 * 高速下 Frenet 点测漏掉的静止障碍。 */
                if (!maneuver && g.ego_v > 3.0) {
                    traj.valid = 0;
                    g.traj_swept_reject_frames++;
                    if (g.traj_swept_reject_frames % 10 == 1) {
                        LOG_WARN("planning",
                                 "[W3] static swept hit -> traj.valid=0 (seg=%d, reject_frames=%u, "
                                 "static_hits=%u) — Frenet point test missed a static obstacle",
                                 swept_static_seg, g.traj_swept_reject_frames,
                                 g.traj_swept_static_hits);
                    }
                }
            }

            /* W3 动态接入：运动障碍 + 目标车道 + 2s 内的扫掠命中 → 判不可行。
             * 变道/掉头/泊车/汇入机动交给各自的安全复检（与静态同豁免）。
             * 33 个 enabled 场景 filtered hit 全 0，先证明无误刹；核心扫掠的
             * 正例/负例由 tests/test_adas_nodes_logic.c 覆盖。 */
            if (swept_dynamic_reject && traj.valid) {
                const bool maneuver =
                    (g.has_behavior &&
                     (g.current_behavior.command == BEH_LEFT_CHANGE ||
                      g.current_behavior.command == BEH_RIGHT_CHANGE ||
                      g.current_behavior.command == BEH_U_TURN)) ||
                    g.park_out_scenario.IsActive() ||
                    g.valet_parking_scenario.IsActive() ||
                    g.route_type == ROUTE_MERGE;
                if (!maneuver) {
                    traj.valid = 0;
                    g.traj_swept_dynamic_reject_frames++;
                    if (g.traj_swept_dynamic_reject_frames % 5 == 1) {
                        LOG_WARN("planning",
                                 "[W3dyn] dynamic swept hit -> traj.valid=0 (seg=%d, "
                                 "reject_frames=%u, close_frames=%u) — cut-in inside 2s",
                                 swept_dynamic_seg, g.traj_swept_dynamic_reject_frames,
                                 g.traj_swept_dynamic_close_frames);
                    }
                }
            }
            if (!traj.valid) {
                LOG_WARN("planning", "#%d trajectory FAILED feasibility check — publishing invalid",
                         g.plan_count);
                /* 定位哪条约束挂了：非有限 / κ 超限 / a_lat 超限 / v 非法，打印首违点 */
                for (int i = 0; i < n_pts && i < 64; i++) {
                    double k = fabs((double)traj.points[i].kappa);
                    double v = (double)traj.points[i].v;
                    double al = v * v * k;
                    if (!flowengine::trajectory_points_finite(
                            &traj.points[i], 1) ||
                        k > 0.25 || al > 5.0 || v < -0.5 || v > flowengine::kVehicleMaxMps * 1.1) {
                        LOG_WARN("planning",
                                 "  feasibility first-violation: pt[%d] s=%.1f kappa=%.3f v=%.1f a_lat=%.2f (lim κ0.25 a5.0)",
                                 i, (double)traj.points[i].s, k, v, al);
                        break;
                    }
                }
            }

            uint8_t buf[4096];
            size_t ser_len = sizeof(buf);
            int rc = Trajectory_serialize(&traj, buf, &ser_len);
            if (rc == 0) {
                transport_publish(transport_, TOPIC_PLANNING_TRAJECTORY, buf, (uint32_t)ser_len);
            }
            /* DEBUG: 临时打印发布的轨迹首点速度 */
            if (g.plan_count >= 760 && g.plan_count <= 810) {
                LOG_WARN("planning", "[DBG pub] #%d cmd_speed=%.2f pts[0].v=%.2f spd_out[0]=%.2f n_wp=%d beh_cmd=%d",
                         g.plan_count, command_speed, (double)points[0].v, spd_out[0], n_wp,
                         g.has_behavior ? (int)g.current_behavior.command : -1);
            }

            /* 发布 planning/debug（全链路横向调试，每10帧≈2Hz；泊车/泊出机动期全帧发布） */
            if (g.plan_count % 10 == 0 ||
                g.park_out_scenario.IsActive() ||
                g.valet_parking_scenario.IsActive() ||
                (g.parking_goal.enabled && !g.park_out.enabled && g.parking_slot_count == 0)) {
                double dbg_rc_y = road_center_y(g.ego_x, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
                double dbg_ref_s = g.ego_x;
                double dbg_ego_d = g.ego_y - dbg_rc_y;
                double dbg_ref_x = g.ego_x;
                double dbg_ref_y = dbg_rc_y;
                double dbg_ref_heading = 0.0;
                (void)project_to_reference_path(g.ego_x, g.ego_y, dbg_ref_s, dbg_ego_d,
                                                &dbg_ref_x, &dbg_ref_y, &dbg_ref_heading);
                dbg_rc_y = dbg_ref_y;
                cJSON* dbg = cJSON_CreateObject();
                char mode_buf[32] = {0};
                statem_format_hierarchical(statem_current(&g.mode_sm), mode_buf, sizeof(mode_buf));
                cJSON_AddNumberToObject(dbg, "seq", g.plan_count);
                cJSON_AddNumberToObject(dbg, "ego_x", g.ego_x);
                cJSON_AddNumberToObject(dbg, "ego_y", g.ego_y);
                cJSON_AddNumberToObject(dbg, "ego_v", g.ego_v);
                cJSON_AddStringToObject(dbg, "driver_mode", mode_buf[0] ? mode_buf : "NA:READY");
                cJSON_AddStringToObject(dbg, "active_scenario", g.active_scenario_name.c_str());
                cJSON_AddStringToObject(dbg, "active_stage", g.active_stage_name.c_str());
                cJSON_AddNumberToObject(dbg, "selected_slot_index", g.selected_slot_index);
                if (g.active_parking_goal.enabled) {
                    cJSON* apg = cJSON_CreateObject();
                    cJSON_AddNumberToObject(apg, "x", g.active_parking_goal.x);
                    cJSON_AddNumberToObject(apg, "y", g.active_parking_goal.y);
                    cJSON_AddNumberToObject(apg, "z", g.active_parking_goal.z);
                    cJSON_AddNumberToObject(apg, "heading", g.active_parking_goal.heading);
                    cJSON_AddNumberToObject(apg, "width", g.active_parking_goal.width);
                    cJSON_AddNumberToObject(apg, "length", g.active_parking_goal.length);
                    cJSON_AddItemToObject(dbg, "active_parking_goal", apg);
                }
                cJSON_AddNumberToObject(dbg, "route_lane", g.route_target_lane);
                cJSON_AddNumberToObject(dbg, "route_count", g.route_count);
                cJSON_AddNumberToObject(dbg, "route_next_idx", g.route_next_idx);
                cJSON_AddNumberToObject(dbg, "road_center_y", dbg_rc_y);
                cJSON_AddNumberToObject(dbg, "current_road_id", g.current_road_id);
                cJSON_AddNumberToObject(dbg, "ref_road_id", g.ref_road_id);
                cJSON_AddNumberToObject(dbg, "ego_d", dbg_ego_d);
                cJSON_AddNumberToObject(dbg, "ref_s", dbg_ref_s);
                cJSON_AddNumberToObject(dbg, "ref_x", dbg_ref_x);
                cJSON_AddNumberToObject(dbg, "ref_y", dbg_ref_y);
                cJSON_AddNumberToObject(dbg, "ref_heading", dbg_ref_heading);
                cJSON_AddNumberToObject(dbg, "target_lane_offset", g.target_lane_offset);
                cJSON_AddBoolToObject(dbg, "lane_match_valid", g.lane_match.valid);
                cJSON_AddNumberToObject(dbg, "lane_match_offset", g.lane_match.llt_offset);
                cJSON_AddNumberToObject(dbg, "lane_match_llt_id", (double)g.lane_match.llt_id);
                cJSON_AddNumberToObject(dbg, "lane_match_llt_s", g.lane_match.llt_s);
                cJSON_AddNumberToObject(dbg, "command_speed", command_speed);
                cJSON_AddNumberToObject(dbg, "n_wp", n_wp);
                /* Frenet 降级显形：degraded/连续与累计失败/封顶值 */
                cJSON_AddBoolToObject(dbg, "frenet_degraded",
                                      g.frenet_tracker.degraded);
                cJSON_AddNumberToObject(
                    dbg, "frenet_consecutive_failures",
                    (double)g.frenet_tracker.consecutive_failures);
                cJSON_AddNumberToObject(dbg, "frenet_total_failures",
                                        (double)g.frenet_tracker.total_failures);
                cJSON_AddNumberToObject(
                    dbg, "frenet_recovery_successes",
                    (double)g.frenet_tracker.recovery_successes);
                cJSON_AddNumberToObject(dbg, "frenet_fallback_cap",
                                        g.frenet_tracker.cap_mps);
                cJSON_AddNumberToObject(
                    dbg, "frenet_clock_rollbacks",
                    (double)g.frenet_tracker.clock_rollbacks);
                cJSON_AddNumberToObject(dbg, "traj_valid", traj.valid ? 1.0 : 0.0);
                /* 归位 vs 接缝翻转判读（与 behavior/state.last_reason
                 * 对照）：committed_lane + ego 处 lane_ref_off +
                 * 翻转计数/翻转时 beh_cmd。 */
                cJSON_AddNumberToObject(dbg, "committed_lane", g.committed_lane_idx);
                cJSON_AddNumberToObject(dbg, "lane_ref_off_ego",
                    lane_ref_offset_at_s(dbg_ref_s, g.target_lane_offset));
                cJSON_AddNumberToObject(dbg, "lane_ref_count", g.lane_ref_count);
                cJSON_AddNumberToObject(dbg, "committed_lane_changes",
                                        (double)g.committed_lane_changes);
                cJSON_AddNumberToObject(dbg, "committed_lane_last_change_seq",
                                        (double)g.committed_lane_last_change_seq);
                cJSON_AddNumberToObject(dbg, "committed_lane_change_beh_cmd",
                                        g.committed_lane_change_beh_cmd);
                /* W3 诊断（扫掠碰撞）：累计命中帧/次数，供长时间统计 */
                cJSON_AddNumberToObject(dbg, "traj_swept_hit_frames", (double)g.traj_swept_hit_frames);
                cJSON_AddNumberToObject(dbg, "traj_swept_hits", (double)g.traj_swept_hits);
                cJSON_AddNumberToObject(dbg, "traj_swept_check_frames", (double)g.traj_swept_check_frames);
                cJSON_AddNumberToObject(dbg, "traj_swept_static_hits", (double)g.traj_swept_static_hits);
                cJSON_AddNumberToObject(dbg, "traj_swept_reject_frames", (double)g.traj_swept_reject_frames);
                cJSON_AddNumberToObject(dbg, "ref_smooth_fallback_frames", (double)g.ref_smooth_fallback_frames);
                cJSON_AddNumberToObject(dbg, "traj_swept_dynamic_frames", (double)g.traj_swept_dynamic_frames);
                cJSON_AddNumberToObject(dbg, "traj_swept_dynamic_hits", (double)g.traj_swept_dynamic_hits);
                cJSON_AddNumberToObject(dbg, "traj_swept_dynamic_close_frames", (double)g.traj_swept_dynamic_close_frames);
                cJSON_AddNumberToObject(dbg, "traj_swept_dynamic_reject_frames", (double)g.traj_swept_dynamic_reject_frames);
                cJSON_AddNumberToObject(dbg, "n_lanes", g.lane_count);
                cJSON_AddNumberToObject(dbg, "lane_width", g.lane_width);
                if (g.has_behavior) {
                    cJSON_AddNumberToObject(dbg, "beh_cmd", (double)g.current_behavior.command);
                    cJSON_AddNumberToObject(dbg, "beh_target_lane", (double)g.current_behavior.target_lane_idx);
                    cJSON_AddNumberToObject(dbg, "beh_target_speed", (double)g.current_behavior.target_speed);
                }
                /* 轨迹前视点和末点的 d 值（横向偏移），用于验证变道轨迹 */
                if (n_wp > 0) {
                    int la_idx = n_wp / 2;  /* 前视点（轨迹中点） */
                    cJSON_AddNumberToObject(dbg, "d_start", d_out[0]);
                    cJSON_AddNumberToObject(dbg, "d_lookahead", d_out[la_idx]);
                    cJSON_AddNumberToObject(dbg, "d_end", d_out[n_wp - 1]);
                    cJSON_AddNumberToObject(dbg, "v_end", spd_out[n_wp - 1]);
                }
                char* dbg_s = cJSON_PrintUnformatted(dbg);
                transport_publish(transport_, TOPIC_PLANNING_DEBUG,
                                  (const uint8_t*)dbg_s, (uint32_t)strlen(dbg_s) + 1);
                free(dbg_s);
                cJSON_Delete(dbg);
            }
            /* 缓存轨迹用于拼接 */
            g.prev_traj_stamp_us = clock_now_us();
            memcpy(&g.prev_traj, &traj, sizeof(traj));
            g.plan_count++;

            /* ── 发布参考线（经 QP 平滑） ── */
            {
                ReferenceLinePoint ref_pts[101];
                int n_ref = 101;
                double ref_start = g.ego_x;
                double ref_len = g.cfg_ref_path_length;

                /* 收集原始路径点 */
                double raw_x[101], raw_y[101];
                for (int i = 0; i < n_ref; i++) {
                    double px = ref_start + (double)i * (ref_len / (double)(n_ref - 1));
                    double py = road_center_y(px, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
                    raw_x[i] = px;
                    raw_y[i] = py;
                }

                /* QP 平滑（⑮第一刀：必须查返回码，失败时 sm_x/sm_y 未写，
                 * 不得当有效参考线发布。降级口径：原始点全有限则退回原始线
                 * 并告警；原始点含非有限则本帧不发布参考线。）
                 * 注：此处仅改调用点查 rc 一处，与⑬规划线协调，勿在此
                 * 顺手改参考线语义。 */
                double sm_x[101], sm_y[101];
                double w_raw = 10.0;  /* 原始点信任度，越大越贴合原始线型 */
                int smooth_rc = pjqp_smooth_2d(sm_x, sm_y, raw_x, raw_y,
                                               w_raw, n_ref);
                /* ⑮R3: 成功路径同样过量级守卫——平滑成功但坐标量级
                 * 超 float 范围时，下方强转溢出成 inf 仍是假参考线，
                 * 与降级路径守卫不对称（两席一般项）。 */
                if (smooth_rc == PJQP_OK) {
                    for (int i = 0; i < n_ref; i++) {
                        if (!std::isfinite(sm_x[i]) ||
                            !std::isfinite(sm_y[i]) ||
                            std::fabs(sm_x[i]) > 3.0e38 ||
                            std::fabs(sm_y[i]) > 3.0e38) {
                            smooth_rc = PJQP_ERR_ITER;
                            break;
                        }
                    }
                }
                if (smooth_rc != PJQP_OK) {
                    /* ⑮R2: 降级计数进 planning/debug（上方 dbg 发布在本
                     * 帧平滑之前，计数滞后一帧可见），日志限频防刷屏；
                     * 原始点除有限外还要量级可转 float，否则降级线
                     * 强转溢出成 inf 照样是假参考线。 */
                    g.ref_smooth_fallback_frames++;
                    bool raw_usable = true;
                    for (int i = 0; i < n_ref; i++) {
                        if (!std::isfinite(raw_x[i]) ||
                            !std::isfinite(raw_y[i]) ||
                            std::fabs(raw_x[i]) > 3.0e38 ||
                            std::fabs(raw_y[i]) > 3.0e38)
                            raw_usable = false;
                    }
                    if (g.ref_smooth_fallback_frames % 100 == 1)
                        LOG_WARN("planning",
                                 "pjqp_smooth_2d failed rc=%d -> %s "
                                 "(fallback_frames=%llu)",
                                 smooth_rc,
                                 raw_usable ? "fallback to raw reference line"
                                            : "skip reference line publish",
                                 (unsigned long long)
                                     g.ref_smooth_fallback_frames);
                    if (raw_usable) {
                        memcpy(sm_x, raw_x, sizeof(raw_x));
                        memcpy(sm_y, raw_y, sizeof(raw_y));
                    } else {
                        n_ref = 0;  /* 下方填充循环与发布均跳过 */
                    }
                }

                /* 填充参考线点，计算 heading 和曲率 */
                for (int i = 0; i < n_ref; i++) {
                    ref_pts[i].s = (float)(sm_x[i] - ref_start);
                    ref_pts[i].x = (float)sm_x[i];
                    ref_pts[i].y = (float)sm_y[i];

                    /* heading = atan2(dy, dx) */
                    if (i > 0 && i < n_ref - 1) {
                        double dx = sm_x[i+1] - sm_x[i-1];
                        double dy = sm_y[i+1] - sm_y[i-1];
                        ref_pts[i].theta = (float)atan2(dy, dx);
                    } else if (i == 0) {
                        double dx = sm_x[1] - sm_x[0];
                        double dy = sm_y[1] - sm_y[0];
                        ref_pts[i].theta = (float)atan2(dy, dx);
                    } else {
                        double dx = sm_x[n_ref-1] - sm_x[n_ref-2];
                        double dy = sm_y[n_ref-1] - sm_y[n_ref-2];
                        ref_pts[i].theta = (float)atan2(dy, dx);
                    }

                    /* kappa = d(theta)/ds, 用三点中心差分 */
                    if (i > 0 && i < n_ref - 1) {
                        double ds = ref_pts[i+1].s - ref_pts[i-1].s;
                        double dtheta = (double)(ref_pts[i+1].theta - ref_pts[i-1].theta);
                        /* 角度归一化 */
                        while (dtheta >  M_PI) dtheta -= 2.0 * M_PI;
                        while (dtheta < -M_PI) dtheta += 2.0 * M_PI;
                        ref_pts[i].kappa = (float)(dtheta / ds);
                    } else {
                        ref_pts[i].kappa = 0.0f;
                    }

                    ref_pts[i].dkappa = 0.0f;
                    ref_pts[i].left_bound = 10.0f;
                    ref_pts[i].right_bound = 10.0f;
                    ref_pts[i].speed_limit = (float)environment_max_speed;
                }
                uint8_t ref_buf[4096];
                uint16_t ref_count = (uint16_t)n_ref;
                uint32_t ref_len_bytes = 0;
                memcpy(ref_buf, &ref_count, sizeof(ref_count));
                memcpy(ref_buf + 2, ref_pts, n_ref * sizeof(ReferenceLinePoint));
                ref_len_bytes = 2 + n_ref * sizeof(ReferenceLinePoint);
                if (n_ref > 0)
                    transport_publish(transport_, TOPIC_PLANNING_REFERENCE_LINE, ref_buf, ref_len_bytes);
            }

            if (g.plan_count % 25 == 1) {
                LOG_INFO("planning",
                         "#%d ego@(%.0f,%.1f) z=%.1f h=%.2f v=%.1f cmd=%.1f road=%.1f beh_v=%.1f lane=%d cap=%.1f",
                         g.plan_count, g.ego_x, g.ego_y, g.ego_z, g.ego_heading, g.ego_v,
                         command_speed, g.road_speed_limit,
                         g.has_behavior ? (double)g.current_behavior.target_speed : -1.0,
                         g.has_behavior ? (int)g.current_behavior.target_lane_idx : -1,
                         environment_max_speed);
            }
#ifndef HAVE_FRENET
            /* Repeat this loudly and periodically (not just once at init) so it
             * doesn't get lost in scrollback during a long-running demo — this is
             * exactly the kind of "why won't it overtake" question that should be
             * answerable from logs alone. */
            if (g.plan_count % 200 == 1) {
                LOG_WARN("planning", "#%d running WITHOUT Frenet planner — "
                         "lane-keep-only fallback, ego will NEVER change lanes. "
                         "Install libeigen3-dev and rebuild modules/adas_nodes.",
                         g.plan_count);
            }
#endif
        }

        LOG_INFO("planning", "stopped (%d trajectories, state=%s)",
                 g.plan_count, statem_state_name(&g.sm, g.sm.current));
        statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
        statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    }

private:
    Transport* transport_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 planning_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(PlanningTask, planning)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static void on_traversability(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    double ly = 0.0, ry = 0.0;
    bool has_ly = false, has_ry = false;
    cJSON* j = nullptr;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "corridor_left_y")) && cJSON_IsNumber(j)) {
        ly = j->valuedouble;
        has_ly = true;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "corridor_right_y")) && cJSON_IsNumber(j)) {
        ry = j->valuedouble;
        has_ry = true;
    }
    if (has_ly && has_ry) g.trav_corridor_center_y = 0.5 * (ly + ry);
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

/* 方向四：模型 → planning 软建议（仅 plan_assist 模式发布；默认关闭）。 */
static void on_model_assist(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "speed");
    if (cJSON_IsNumber(j)) g.assist_speed = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(root, "confidence");
    if (cJSON_IsNumber(j)) g.assist_confidence = j->valuedouble;
    g.assist_last_us = clock_now_us();
    cJSON_Delete(root);
}

/* M2: 运动预测切入目标订阅 (prediction/tracks) */
static void on_prediction_tracks(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;

    cJSON* j_tracks = cJSON_GetObjectItemCaseSensitive(root, "tracks");
    if (!cJSON_IsArray(j_tracks)) {
        cJSON_Delete(root);
        return;
    }
    /* prediction 自报 degraded（输入超龄发空）→ 立即清缓存，不等消费侧过期 */
    cJSON* j_deg = cJSON_GetObjectItemCaseSensitive(root, "degraded");
    if (cJSON_IsBool(j_deg) && cJSON_IsTrue(j_deg)) {
        pthread_mutex_lock(&g.pred_mutex);
        g.pred_cutin_count = 0;
        g.pred_cutin_rx_wall_us = clock_now_monotonic_wall_us();
        pthread_mutex_unlock(&g.pred_mutex);
        cJSON_Delete(root);
        return;
    }

    int n = cJSON_GetArraySize(j_tracks);
    decltype(g)::PredCutinTarget targets[16];
    int count = 0;

    const double ego_x = g.ego_x;
    const double ego_y = g.ego_y;
    const double fwd_x = std::cos(g.ego_heading);
    const double fwd_y = std::sin(g.ego_heading);

    for (int i = 0; i < n && count < 16; i++) {
        cJSON* trk = cJSON_GetArrayItem(j_tracks, i);
        if (!trk) continue;
        cJSON* j_trajs = cJSON_GetObjectItemCaseSensitive(trk, "trajectories");
        if (!cJSON_IsArray(j_trajs)) continue;

        cJSON* j_id = cJSON_GetObjectItemCaseSensitive(trk, "object_id");
        int obj_id = (j_id && cJSON_IsNumber(j_id))
                         ? flowengine::json_int_or(j_id->valuedouble, 0, 1000000, i + 1)
                         : (i + 1);

        double max_cutin_prob = 0.0;
        double t_enter = 0.0;
        int n_trajs = cJSON_GetArraySize(j_trajs);
        cJSON* cutin_traj = nullptr;

        for (int m = 0; m < n_trajs; m++) {
            cJSON* tr = cJSON_GetArrayItem(j_trajs, m);
            if (!tr) continue;
            cJSON* j_intent = cJSON_GetObjectItemCaseSensitive(tr, "intent");
            const char* intent_str = (j_intent && cJSON_IsString(j_intent)) ? j_intent->valuestring : "";
            if (strncmp(intent_str, "cut_in", 6) == 0) {
                cJSON* j_prob = cJSON_GetObjectItemCaseSensitive(tr, "prob");
                double prob = (j_prob && cJSON_IsNumber(j_prob)) ? j_prob->valuedouble : 0.0;
                if (prob > max_cutin_prob) {
                    max_cutin_prob = prob;
                    cutin_traj = tr;
                    cJSON* j_te = cJSON_GetObjectItemCaseSensitive(tr, "t_enter");
                    t_enter = (j_te && cJSON_IsNumber(j_te)) ? j_te->valuedouble : 2.0;
                }
            }
        }

        if (max_cutin_prob >= 0.40 && cutin_traj) {
            double along = 0.0, lat = 0.0, rel_v = 0.0;
            cJSON* wps = cJSON_GetObjectItemCaseSensitive(cutin_traj, "waypoints");
            if (cJSON_IsArray(wps) && cJSON_GetArraySize(wps) > 0) {
                cJSON* wp0 = cJSON_GetArrayItem(wps, 0);
                if (cJSON_IsArray(wp0) && cJSON_GetArraySize(wp0) >= 3) {
                    along = cJSON_GetArrayItem(wp0, 0)->valuedouble;
                    lat   = cJSON_GetArrayItem(wp0, 1)->valuedouble;
                    rel_v = cJSON_GetArrayItem(wp0, 2)->valuedouble - g.ego_v;
                }
            } else {
                cJSON* j_wx = cJSON_GetObjectItemCaseSensitive(trk, "wx");
                cJSON* j_wy = cJSON_GetObjectItemCaseSensitive(trk, "wy");
                if (j_wx && j_wy) {
                    double rx = j_wx->valuedouble - ego_x;
                    double ry = j_wy->valuedouble - ego_y;
                    along = rx * fwd_x + ry * fwd_y;
                    lat   = -rx * fwd_y + ry * fwd_x;
                }
            }

            if (std::isfinite(along) && std::isfinite(lat) &&
                std::isfinite(rel_v) && std::isfinite(max_cutin_prob) &&
                along > 2.0 && along < 65.0 && rel_v > -2.0) {
                targets[count].object_id = obj_id;
                targets[count].along = along;
                targets[count].lat = lat;
                targets[count].rel_v = rel_v;
                targets[count].prob_cutin = max_cutin_prob;
                targets[count].t_enter = t_enter > 0.0 ? t_enter : 1.5;
                count++;
            }
        }
    }
    cJSON_Delete(root);

    pthread_mutex_lock(&g.pred_mutex);
    g.pred_cutin_count = count;
    g.pred_cutin_rx_wall_us = clock_now_monotonic_wall_us();
    for (int i = 0; i < count; i++) {
        g.pred_cutin_targets[i] = targets[i];
    }
    pthread_mutex_unlock(&g.pred_mutex);
}

static const char* s_inputs[]  = {
    TOPIC_FUSION_LOCALIZATION,
    TOPIC_PERCEPTION_OBSTACLES,
    TOPIC_ROAD_GEOMETRY,
    TOPIC_ROAD_REF_PATH,
    TOPIC_ROAD_TRAFFIC_LIGHTS,
    "environment/state",
    TOPIC_SCENE_FRAME,
    TOPIC_PLANNING_BEHAVIOR,
    TOPIC_NAVIGATION_PATH,
    TOPIC_LOCALIZATION_LANE_MATCH,
    "inference/assist",      /* 方向四：plan_assist 软建议（默认 gain=0 不消费） */
    TOPIC_PREDICTION_TRACKS,
    nullptr
};
static const char* s_outputs[] = { TOPIC_PLANNING_TRAJECTORY, nullptr };

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾 */

static int planning_init(MessageBus* bus, Transport* transport,
                         DiscoveryManager* discovery, Scheduler* scheduler,
                         const char* params_json) {
    /* 清零并重新初始化 */
    g.transport    = transport;
    g.discovery    = discovery;
    g.scheduler    = scheduler;
    g.has_fusion   = 0;
    g.has_vstate   = 0;
    pthread_mutex_init(&g.pred_mutex, nullptr);
    g.pred_cutin_count = 0;

    g.mode_last_check_us = 0;
    g.last_fusion_us     = 0;
    g.highway_ready      = 0;
    g.highway_speed_timer = 0.0;

    g.route_count        = 0;
    g.route_next_idx     = 0;
    g.current_road_id    = -1;
    g.ref_road_id        = -1;
    g.route_target_lane  = -1;  /* N 车道模型：-1=无目标 */
    g.route_target_speed = -1.0;  /* -1=未设置 */
    /* NOA Phase 3.2/3.3: 路线步骤类型默认 lane_change，branch_id 复位 */
    g.route_type         = ROUTE_LANE_CHANGE;
    g.current_branch_id  = -1;

    g.plan_count  = 0;

    /* §9 轨迹拼接初始化 */
    g.prev_traj.point_count = 0;
    g.prev_traj_stamp_us = 0;
    g.stitch_skip_count = 0;
    g.stitch_total_count = 0;

    /* 行为规划状态初始化 */
    memset(&g.current_behavior, 0, sizeof(g.current_behavior));
    g.has_behavior = 0;
    g.overtake_state = 0;
    g.committed_lane_idx = -1;
    g.prev_committed_lane_idx = -999;
    g.committed_lane_changes = 0;
    g.committed_lane_last_change_seq = 0;
    g.committed_lane_change_beh_cmd = -1;
    g.frenet_tracker = flowengine::FrenetFailureTracker{};
#ifdef HAVE_FRENET
    g.frenet_degraded_health.store(false);
#else
    /* 无 Frenet 构建首帧前即降级，health 与 debug 口径一致 */
    g.frenet_tracker.degraded = true;
    g.frenet_degraded_health.store(true);
#endif
    g.target_lane_offset = 0.0;
    g.lane_match = {};
    g.lane_match.lane_width = 3.5;

    g.ego_x = g.ego_y = g.ego_z = g.ego_v = g.ego_heading = g.road_grade = 0.0;
    g.cz_count = 0;
    g.obs_count = 0;
    for (int i = 0; i < g.kMaxObs; i++) { 
        g.obs_x[i] = g.obs_y[i] = g.obs_z[i] = g.obs_vx[i] = g.obs_vy[i] = 0.0;
        g.obs_length[i] = g.obs_width[i] = g.obs_height[i] = g.obs_heading[i] = 0.0;
        g.obs_lane_id[i] = -1;
        g.obs_type[i] = 0;
        g.obs_confidence[i] = 0.0f;
    }

    g.assist_speed = 0.0;
    g.assist_confidence = 0.0;
    g.assist_last_us = 0;
    g.curve_start_x   = 0.0;
    g.curve_length_m  = 0.0;
    g.curve_offset_m  = 0.0;
    g.ref_path_start_x = 0.0;
    g.map_ref_count = 0;
    g.last_map_ref_us = 0;

    /* 默认参数 */
    g.cfg_target_speed      = 15.0;
    g.cfg_max_speed         = 20.0;
    g.cfg_max_accel         = 4.0;
    g.cfg_ref_path_length   = 5000.0;
    g.cfg_highway_speed_mps = 13.0;  /* 未提供 highway_speed_mps 参数时的兜底默认值，
                                        需低于当前场景实际巡航速度才能触发 NP 升级；
                                        pipeline.json 会显式覆盖为更贴近实际场景的值。 */

    if (params_json) {
        cJSON* root = cJSON_Parse(params_json);
        if (root) {
            cJSON* item;
            if ((item = cJSON_GetObjectItem(root, "target_speed")))
                g.cfg_target_speed = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "max_speed")))
                g.cfg_max_speed = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "max_accel")))
                g.cfg_max_accel = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "ref_path_length_m")))
                g.cfg_ref_path_length = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "highway_speed_mps")))
                g.cfg_highway_speed_mps = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "lane_edge_guard_m")))
                g.cfg_lane_edge_guard_m = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "ego_half_width_m")))
                g.cfg_ego_half_width_m = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "model_assist")) && cJSON_IsNumber(item))
                g.cfg_model_assist_gain = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "model_assist_min_conf")) && cJSON_IsNumber(item))
                g.cfg_model_assist_min_conf = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "diffusion_gain")) && cJSON_IsNumber(item))
                g.cfg_diffusion_gain = item->valuedouble;
            cJSON_Delete(root);
        }
    }

    /* 参数注册（三处之二）：默认值取上面解析后的值，不用硬编码字面量，
     * 否则会把 params_json 里的值盖掉。逐帧 param_get_float 重读见主循环。 */
    param_register_float_hot("planning.lane_edge_guard_m", g.cfg_lane_edge_guard_m,
                         0.0, 1.0,
                         "发布轨迹横向偏移安全带外沿到车道线的余量 (m)："
                         "safe_band = lane_width/2 - ego_half_width - guard");
    param_register_float_hot("planning.ego_half_width_m", g.cfg_ego_half_width_m,
                         0.5, 3.0,
                         "ego 车身半宽 (m)，用于计算轨迹横向偏移的安全带");
    param_register_float_hot("planning.model_assist", g.cfg_model_assist_gain,
                         0.0, 1.0,
                         "模型 → planning 软建议混合增益 (0=关闭；建议 [0,1])");
    param_register_float_hot("planning.model_assist_min_conf", g.cfg_model_assist_min_conf,
                         0.0, 1.0,
                         "模型软建议最低置信度（低于此值忽略模型）");
    param_register_float_hot("planning.diffusion_gain", g.cfg_diffusion_gain,
                         0.0, 1.0,
                         "Diffusion 小规划器混合增益 (0=关闭；锚定截断扩散精修"
                         "规则轨迹，偏离/速度比硬钳，端点不变，不可行回退规则)");

    g.target_speed = g.cfg_target_speed;
    g.route_target_speed = -1.0;  /* -1=未设置 */

    /* Frenet 规划器 */
#ifdef HAVE_FRENET
    /* Frenet 速度天花板必须覆盖 command_cap_mps 的上限
     * (kVehicleMaxMps=36: 超车 1.5x 限速可达 33)。旧口径传
     * cfg_max_speed=20, 而 command_speed 可达 33, 规划输出速度
     * >20 时被 frenet_bridge 输出校验整帧拒绝 (n_wp=0), 降级
     * 封顶衰减到停车, 变道/超车场景周期性停死 (波7 35 场景
     * lane_change avg 6.77 vs 基线 13.33, cut_in/cut_out/
     * construction FAIL; 基线 31bf9994 同场景全 PASS)。 */
    g.frenet = frenet_create(
        g.cfg_max_speed > flowengine::kVehicleMaxMps
            ? g.cfg_max_speed
            : flowengine::kVehicleMaxMps,
        g.cfg_max_accel);
    if (!g.frenet) {
        LOG_ERROR("planning", "frenet_create failed");
        return -1;
    }
#else
    g.frenet = nullptr;
    LOG_WARN("planning", "════════════════════════════════════════════════════════");
    LOG_WARN("planning", "构建未启用 Frenet/Eigen — 规划已降级为「恒速车道保持」");
    LOG_WARN("planning", "  · 无横向轨迹优化：不做超车/绕障/变道路径规划");
    LOG_WARN("planning", "  · 障碍物仅由行为层减速处理，规划层不主动避让");
    LOG_WARN("planning", "  如需完整规划：装 Eigen 并以 -DHAVE_FRENET 重新构建");
    LOG_WARN("planning", "════════════════════════════════════════════════════════");
#endif

    transport_subscribe(transport, TOPIC_FUSION_LOCALIZATION, on_fusion, nullptr);
    transport_subscribe(transport, TOPIC_VEHICLE_STATE, on_vehicle_state, nullptr);
    transport_subscribe(transport, TOPIC_PERCEPTION_OBSTACLES, on_perception_obstacles, nullptr);
    transport_subscribe(transport, TOPIC_ROAD_GEOMETRY, on_road_geometry, nullptr);
    transport_subscribe(transport, TOPIC_ROAD_REF_PATH, on_road_ref_path, nullptr);
    transport_subscribe(transport, TOPIC_ROAD_TRAFFIC_LIGHTS, on_traffic_lights, nullptr);
    transport_subscribe(transport, "environment/state", on_environment_state, nullptr);
    transport_subscribe(transport, TOPIC_SCENE_FRAME, on_scene_frame, nullptr);
    transport_subscribe(transport, TOPIC_PLANNING_BEHAVIOR, on_planning_behavior, nullptr);
    transport_subscribe(transport, TOPIC_NAVIGATION_PATH, on_navigation_path, nullptr);
    transport_subscribe(transport, TOPIC_LOCALIZATION_LANE_MATCH, on_lane_match, nullptr);
    transport_subscribe(transport, "inference/assist", on_model_assist, nullptr);
    transport_subscribe(transport, "perception/traversability", on_traversability, nullptr);
    transport_subscribe(transport, TOPIC_PREDICTION_TRACKS, on_prediction_tracks, nullptr);
    transport_advertise(transport, TOPIC_PLANNING_TRAJECTORY, 0x3A7B1C2Du);
    transport_advertise(transport, TOPIC_PLANNING_DEBUG, 0u);  /* JSON text */

    discovery_advertise(discovery, TOPIC_FUSION_LOCALIZATION, 0xF0ED10C0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_PERCEPTION_OBSTACLES, OBSTACLELIST_TYPE_ID,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_ROAD_GEOMETRY, 0x80AD5C12u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_ROAD_REF_PATH, 0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_ROAD_TRAFFIC_LIGHTS, 0x7E5C0FFEu,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_SCENE_FRAME,         0x5CF12A60u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_PLANNING_BEHAVIOR,   0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_NAVIGATION_PATH,     0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_LOCALIZATION_LANE_MATCH, 0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_PREDICTION_TRACKS, 0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_PLANNING_TRAJECTORY, 0x3A7B1C2Du,
                        CAP_PUBLISHER, 10.0);
    discovery_advertise(discovery, TOPIC_PLANNING_DEBUG, 0u, CAP_PUBLISHER, 2.0);

    /* 初始化反射式状态机 */
    statem_init(&g.sm, nullptr, SM_STATE_INITIALIZED, "planning");
    statem_send_event(&g.sm, SM_EVENT_START, nullptr);

    /* 初始化驾驶模式状态机（NA/ACC/CP/NP/NOA）：真实条件驱动升降级 */
    statem_init(&g.mode_sm, SM_TABLE_MODE_SWITCHING, SM_MODE_NA, "driving_mode");
    statem_set_guard(&g.mode_sm, mode_transition_guard);

    /* Milestone M3: 注册 Scenario-Stage-Task 决策规划框架场景 */
    g.scenario_manager.Reset();
    g.park_out_scenario.ClearCompleted();
    g.scenario_manager.RegisterScenario(&g.emergency_stop_scenario);
    g.scenario_manager.RegisterScenario(&g.park_out_scenario);
    g.scenario_manager.RegisterScenario(&g.valet_parking_scenario);
    g.scenario_manager.RegisterScenario(&g.lane_follow_scenario);

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "planning");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = planning_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("planning", "planning_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport);
    if (!clock_lockstep_init(&g_lockstep)) {
        LOG_ERROR("planning", "lock-step register failed — refusing to run unsynchronized");
        return -1;
    }
    s_plugin.taskbase = planning_get_base(g.task_wrapper);

    LOG_INFO("planning", "initialized (FlowCoro, target=%.0f m/s, max=%.0f m/s)",
             g.cfg_target_speed, g.cfg_max_speed);
    return 0;
}

static int planning_start(void) {
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) LOG_WARN("planning", "node_start_managed failed: %d", rc);
    node_announce_self(g.transport, &s_plugin);  /* start() 时广播: monitor 已订阅 */
    LOG_INFO("planning", "started (managed mode) [state=%s]", statem_state_name(&g.sm, g.sm.current));
    return 0;
}

static void planning_stop(void) {
    clock_lockstep_deinit(&g_lockstep);
    if (g.task_wrapper) {
        planning_stop(&g.task_wrapper->base);
    }
}

static void planning_cleanup(void) {
    if (g.task_wrapper) {
        planning_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
#ifdef HAVE_FRENET
    if (g.frenet) { frenet_destroy(g.frenet); g.frenet = nullptr; }
#else
    g.frenet = nullptr;
#endif
    statem_cleanup(&g.sm);
    statem_cleanup(&g.mode_sm);
    pthread_mutex_destroy(&g.pred_mutex);
    LOG_INFO("planning", "cleanup done");
}

static int planning_health(void) {
    /* Frenet 降级期（规划失败兜底/无 Frenet 构建）health=-1，
     * 旧口径恒 0 与规划成功不可区分。 */
    return g.frenet_degraded_health.load() ? -1 : 0;
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "planning",
    "1.0.0",
    "Frenet Optimal Trajectory Planner [FlowCoro]",
    s_inputs,
    s_outputs,
    planning_init,
    planning_start,
    planning_stop,
    planning_cleanup,
    planning_health,
    nullptr,  /* taskbase: 在 init() 中通过 planning_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
