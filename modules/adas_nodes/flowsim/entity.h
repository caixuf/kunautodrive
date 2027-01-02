/**
 * entity.h — FlowSim v2 Entity System
 *
 * 固定池 128 实体，AOS（Array of Structs）布局。池小（128），AOS 简单且
 * 缓存友好（tick 时遍历全部实体）。设计文档提到 SOA 是远期优化方向，
 * 当前 AOS 足够。
 *
 * 实体类型：
 *   - Ego: 自车，由外部 control/cmd 驱动
 *   - Car/SUV/Truck: NPC 车辆，由 IDM + 状态机驱动
 *   - Pedestrian: 行人，横穿或路边行走
 *   - TrafficLight/ETCGate/StopLine: 场景事件触发器（无动力学）
 *
 * EntityId 是 pool 索引（0..127），-1 表示无效。Ego 固定占用 index 0。
 */

#ifndef FLOWSIM_ENTITY_H
#define FLOWSIM_ENTITY_H

#include <cstdint>
#include <cstring>

#include "road_position.h"
#include "vehicle_lights.h"

namespace flowsim {

using EntityId = int;
constexpr EntityId INVALID_ENTITY = -1;
constexpr int MAX_ENTITIES = 128;

enum class EntityType : uint8_t {
    None,
    Ego,
    Car,
    SUV,
    Truck,
    Pedestrian,
    TrafficLight,
    ETCGate,
    StopLine,
    UnknownStatic,
};

/**
 * NPC 统一状态机 — 每个状态完整定义纵向+横向行为。
 *
 * 状态语义：
 *   Cruise     — 自由巡航到 target_vx，车道保持（E2 平滑 offset→target_offset）
 *   Follow     — IDM 跟车，车道保持
 *   StopForTL  — 红绿灯前减速/停车，车道保持
 *   LaneChange — MOBIL 自主变道，E2 平滑横移
 *   CutIn      — 编舞/脚本触发的加塞变道（PID 横向+纵向压制）
 *   Stopped    — 碰撞冷却/完全停止，speed=0 brake=1
 *   Yield      — 让行减速（NPC 汇入；红绿灯黄灯；ETC 抬杆中）
 *
 * 非 NPC 实体复用约定：
 *   TrafficLight: Cruise=绿灯, Yield=黄灯, Stopped=红灯
 *   ETCGate:      Stopped=关闭, Yield=抬杆中, Cruise=全开
 *
 * 状态转移统一由 npc_request_state() 仲裁，外部不得直接写 state 字段。
 */
enum class NpcState : uint8_t {
    Cruise     = 0,
    Follow     = 1,
    StopForTL  = 2,
    LaneChange = 3,
    CutIn      = 4,
    Stopped    = 5,
    Yield      = 6,
};

/**
 * 单个仿真实体。包含 Transform + Vehicle 参数 + AI 状态。
 * 行人/事件触发器只填 Transform 部分，Vehicle/AI 字段忽略。
 */
struct Entity {
    bool       active{false};
    EntityType type{EntityType::None};
    int        id{0};              /**< pool 索引（alloc 写入，全局唯一），序列化/前端 Map key 用此字段 */
    int        scenario_id{0};     /**< 场景业务 id（JSON 里的 actor/tl/egc/ego id），choreography/override 查找用此字段 */
    bool       is_dynamic_traffic{false}; /**< 泊松流动态注入车辆标记（用于距离超限淘汰与动态流配额统计） */

    /* ── Transform ── */
    double x{0}, y{0}, z{0}, heading{0}; /**< 世界坐标（含道路高程）+ 航向 (rad) */
    double signal_stop_x{0}, signal_stop_y{0}; /**< TrafficLight 世界停止线点 */
    double vx{0}, vy{0};           /**< 世界系速度 (m/s) */
    double vz{0};                  /**< 世界系垂直速度 (m/s)，重力落体物理用 */
    double speed{0};               /**< 标量速度 = √(vx²+vy²)，车辆用 */
    double target_vx{0};           /**< AI 目标纵向速度 */
    double steer{0};               /**< 当前方向盘转角 (rad) */
    double throttle{0}, brake{0};  /**< 油门/刹车 [0,1] */
    VehicleLights lights;          /**< 车灯状态（位掩码），由 control/actor 写入，scene_pub 发布 */

    /* ── Vehicle 参数（Car/SUV/Truck/UnknownStatic）── */
    double length{4.6}, width{2.0}, height{0.0};
    double wheelbase{2.7};
    double mass{1500.0};           /**< kg */
    double drag_coeff{0.4};        /**< 空气阻力系数 */
    /* P2 清理：移除 max_accel —— 仅在 apply_vehicle_defaults 写入，无任何
     * 读取者。max_brake 仍保留（scene_events.cpp:147 用于刹车距离估算）。 */
    double max_brake{4.0};         /**< m/s² */

    /* ── 动力学模型字段（physics_model=dynamic 时启用，见 physics.cpp
     *    integrate_lateral_dynamics / apply_vehicle_defaults）──
     * 运动学模式下这些字段为 0，不影响现有逻辑。
     * 动力学模式：轮胎侧偏力 F_yf/F_yr → 车身侧偏角 v_y_body → yaw_rate → heading 积分。
     * 线性轮胎模型（F_y=Cα·α），标定边界见 docs/CALIBRATION_GUIDE.md。 */
    double v_x_body{0};            /**< 车体系纵向速度 (m/s) */
    double v_y_body{0};            /**< 车体系横向速度 (m/s) */
    double yaw_rate{0};            /**< 偏航角速度 (rad/s) */
    double F_yf{0};                /**< 前轴侧向力 (N) */
    double F_yr{0};                /**< 后轴侧向力 (N) */
    double tire_stiffness_f{0};    /**< 前轮侧偏刚度 (N/rad)，默认 0 = 未初始化 */
    double tire_stiffness_r{0};    /**< 后轮侧偏刚度 (N/rad)，默认 0 = 未初始化 */
    double yaw_inertia{0};         /**< 绕 Z 轴转动惯量 (kg·m²)，默认 0 = 未初始化 */

    /* ── Pacejka 魔术公式参数（physics_model=pacejka 时启用，见 physics.cpp）──
     * F_y = D·sin(C·atan(B·α − E·(B·α − atan(B·α))))，D=μ·Fz（峰值受附着限制），
     * α 为滑移角（不硬饱和，由魔术公式自然饱和）。标定扫描见
     * tools/tire_dynamics_sim.py --tune（B=8.0 C=1.2 E=-0.2 μ=0.7 为乘用车最优）。 */
    double pacejka_b{0};           /**< 刚度因子 B，默认 0 = 未初始化 */
    double pacejka_c{0};           /**< 形状因子 C，默认 0 = 未初始化 */
    double pacejka_e{0};           /**< 曲率因子 E，默认 0 = 未初始化 */
    double pacejka_mu{0};          /**< 峰值附着系数 μ，默认 0 = 未初始化（摩擦圆上限） */

    /* ── 3D 簧载姿态动力学与路面环境字段（Milestone M4）──
     * ENU 车体系右手定则：x前 y左 z上。
     * 制动点头 nose-down 为 pitch > 0，加速抬头为 pitch < 0；
     * 左转离心力向右车身右倾为 roll > 0，右转左倾为 roll < 0。 */
    double pitch{0};               /**< 俯仰角 (rad) */
    double pitch_rate{0};          /**< 俯仰角速度 (rad/s) */
    double roll{0};                /**< 侧倾角 (rad) */
    double roll_rate{0};           /**< 侧倾角速度 (rad/s) */
    double a_x_body{0};            /**< 车体系纵向加速度 (m/s²) */
    double a_y_body{0};            /**< 车体系横向加速度 (m/s²) */
    double cg_height{0.55};        /**< 质心高 (m，轿车 0.55, SUV 0.68, 卡车 1.10) */
    double road_grade{0};          /**< 道路坡度 (rad，上坡>0，下坡<0) */
    double surface_mu_scale{1.0};  /**< 局部路面摩擦因数倍率 (默认 1.0，湿滑区 0.35) */
    double F_zf{0};                /**< 前轴动态垂直载荷 (N) */
    double F_zr{0};                /**< 后轴动态垂直载荷 (N) */

    /* ── 执行器滞后参数（运动学模型也启用，用于 yaw_rate 精确计算）── */
    double steer_tau{0.15};        /**< 转向执行器一阶滞后时间常数 (s)，典型 EPS 0.10-0.20 */
    double steer_rate_max{0.6};    /**< 最大转向速率 (rad/s)，EPS 物理限制 */
    bool   steer_override{false};  /**< 掉头时临时放宽转向限幅，绕过 0.25rad 硬边界 */

    /* ── AI 状态（NPC 车辆 / 场景事件触发器复用）── */
    NpcState   state{NpcState::Cruise};  /**< 统一状态机：NPC 纵向+横向行为；TL/ETC 复用 */
    EntityId   lead_id{INVALID_ENTITY};  /**< 跟车目标 */
    double     follow_gap{1e9};          /**< 当前前车间距 (m) */
    double     crash_cooldown{0.0};      /**< 碰撞冷却计时器(s)：>0 期间速度归零不参与 AI；=0 后释放 */

    /* ── 道路坐标（Frenet）── */
    int    road_id{0};
    int    lane_id{0};
    double s{0};                   /**< 沿当前 road 的纵向距离 */
    double offset{0};              /**< 相对参考线横向偏移（= 车道横向位置） */

    /* ── 中央 route 跟随（NPC 车道行驶，见 npc_ai.cpp / route.h）── */
    double route_s{0};             /**< 沿中央 route 的累计纵向距离 */
    int    route_dir{0};           /**< route 行驶方向：+1 顺行，-1 对向，0=未上route(走旧逻辑) */
    int    route_fail_count{0};    /**< frenet_to_world 连续失败计数（≥5 强制 recycle 防飞出） */
    bool   spawn_projection_checked{false}; /**< 首帧声明位置投影 sanity 已查（npc_ai 一次性 WARN，防路外 actor 静默吸附） */

    /* ── 路口转向意图（M3：NPC 路口按需选择支路）──
     * 0=直行 1=左转 2=右转。spawn 时随机分配（直行为主），road_pos 推进
     * 过路口（road_id 变化）后重新随机，避免一直右转绕圈。
     * junctionSelectorAngle 语义（esmini 代码实测，2026-08-14）：
     *   0=直行, M_PI/2=左转, 3*M_PI/2=右转。
     *   ⚠ esmini 头文件注释误写为 pi=straight pi/2=right 3pi/2=left，
     *   代码实际 Math：deltaHeading = (outHeading - drivingHeading) mod 2π，
     *   直行时 deltaHeading=0，绝不可能等于 π。 */
    int    turn_intent{0};

    /* ── NPC 避障换道（让 NPC 不再"堵成一坨"）── */
    double lane_change_timer{0.0};  /**< 换道冷却计时器 (s)：>0 期间不评估换道，避免频繁抖动 */
    uint32_t lane_changes_completed{0}; /**< 已完成的 MOBIL 变道次数（门禁可观测） */
    double lane_change_from_offset{0.0}; /**< 进入 LaneChange 时的源车道 offset（中止时回退） */
    double lane_change_blocked_time{0.0}; /**< 目标车道被占用累计时间；超时后就地中止变道 */
    double target_offset{0.0};      /**< E2: 换道目标横向偏移，offset 每帧向此值平滑插值 */
    bool   seam_transition{false};  /**< 跨段接缝过渡中：参考线台阶由 offset 渐变吸收 */
    double seam_target_offset{0.0}; /**< 接缝过渡目标 offset（目标车道中心） */

    /* ── offroute 路口穿盒过渡（支路无 successor 续接中央 route）──
     * route 段端点被 fillet 修剪 12m，续接落点在路口盒另一侧；直接
     * relocate = 15.4m 瞬移（park npc spike 62.4m/s）。过渡期保持
     * route_dir=0 世界系直行穿盒，到达落点再落位，位置全程连续。 */
    bool   offroute_transition{false};
    double offroute_target_x{0.0}, offroute_target_y{0.0}, offroute_target_z{0.0};
    int    offroute_road_id{-1};
    int    offroute_lane_id{0};
    int    offroute_route_dir{0};
    double offroute_s{0.0};
    double offroute_offset{0.0};
    double offroute_route_s{0.0};
    double offroute_wait_time{0.0}; /**< 过渡 hold 累计等待 (s)：落点占用/speed=0/低速蠕行无进展时累计，有效移动/落位/放弃/recycle 清零；无解释停滞 >2s WARN 一次、5s 超时逃逸，合法红灯/排队/让行拉长到 120s（越过场景最长 red_s=100s）（见 SIM_DIGEST §2.5），防路口盒内永久冻结又不把排队车传送走 */
    double offroute_pre_hold_step_m{0.0}; /**< 进入 hold 前最后一 tick 的实际步长 speed*dt (m)：hold 期到达半径封顶于此，不用 target_vx 放大（防静止单 tick 跳 1.25m 自爆 temporal invariant）；hold episode 内冻结，落位/放弃/recycle/重新登记清零 */
    double offroute_warn_cooldown_s{0.0}; /**< hold WARN 跨 episode 冷却剩余 (s)：间歇蠕行反复重置 episode 闩锁曾 120s 刷 24 条 WARN，冷却内抑制 hold WARN（放弃/超时 WARN 不抑制）；落位/放弃不清零，靠 tick 递减 */
    bool   offroute_hold_warned{false}; /**< 本 hold episode 是否已 WARN（每 episode 一次，分类切换不重复刷屏）；有效移动/落位/放弃/recycle 清零 */
    bool   offroute_heading_align{false}; /**< 落位后 heading 尚未对齐车道切线：后续 tick 由 npc_ai 以 0.6 rad/s 限速渐变对齐而非无条件覆写 snap；对齐/recycle/放弃清零 */

    /* ── CutIn 加塞状态机（横向 PID 跨实线变道）── */
    double cutin_pid_integral{0.0};  /**< CutIn 横向 PID 积分项（target_offset - offset 的累计误差） */
    double cutin_pid_prev{0.0};      /**< CutIn 横向 PID 上次误差（用于微分项） */
    bool   cutin_active{false};      /**< CutIn 是否激活（ai_state==CutIn 时为 true，结束变道后置 false） */

    /* ── 瞬移标记（choreography beat / recycle_npc 传送 actor 时设置）──
     * 记录最近一次被显式传送到新位置的仿真 cycle。
     * build_dynamic_digest 把它写入 ActorDigest，check_temporal_invariants
     * 据此跳过本次采样间隔的 Δpos 检查（设计内瞬移，非 bug）。 */
    uint32_t last_teleport_cycle{0};

    /* ── 行人专用 ── */
    double ped_wait_timer{0};      /**< 行人等待计时器 (s) */
    int    ped_parked{0};          /**< 行人是否停在路边 */
    double ped_home_x{0};          /**< 斑马线往返锚点起点 x */
    double ped_home_y{0};          /**< 斑马线往返锚点起点 y */
    double ped_axis_x{0};          /**< 斑马线往返单位方向 x */
    double ped_axis_y{1};          /**< 斑马线往返单位方向 y */
    double ped_cross_span{0};      /**< >0 时沿 ped_axis 往返总跨度 (m) */
    bool   ped_home_init{false};   /**< 是否已初始化斑马线锚点 */
    bool   parked_fixed{false};    /**< 静态停放车辆（固定在车位/路边，不参与路网推进） */

    /* ── 场景事件触发器专用 ── */
    int    phase_state{0};         /**< 红绿灯当前相位：0=绿 1=黄 2=红 */
    double phase_timer{0};         /**< 当前相位剩余时间 (s) */
    int    phase_override_frames{0}; /**< 相位锁定帧数（>0 时 tick_traffic_lights 跳过重算，由 choreography 设置用于覆盖锁定） */
    bool   has_left_arrow{false};  /**< 是否带独立左转箭头信号头 */
    int    left_phase_state{0};    /**< 左转箭头当前相位：0=绿 1=闪绿 2=黄 3=红 */
    double left_phase_timer{0};    /**< 左转箭头剩余时间 (s) */
    double left_green_s{0};        /**< 左转绿灯时长 (s) */
    double left_yellow_s{0};       /**< 左转黄灯时长 (s) */
    double left_red_s{0};          /**< 左转红灯时长 (s) */
    double left_phase_offset_s{0}; /**< 左转初始相位偏移 (s) */
    double approach_heading{0};    /**< 受控来车朝向 (rad, ENU) */

    /* ── RoadPosition（Task: 地图路由重构）──
     * 每车持久的 esmini position handle，替代 route_s/route_dir 的单链路由。
     * ego + 每个 NPC 各自持有独立 handle，用 RM_PositionMoveForward 沿真实
     * OpenDRIVE 拓扑推进，路口按 junction_angle 选支路。
     * 非 vehicle 类型（行人/红绿灯/ETC/停止线）不初始化，handle_ 保持 -1。 */
    RoadPosition road_pos;

    /* 因 RoadPosition 不可拷贝，Entity 显式声明移动语义、删除拷贝 */
    Entity() = default;
    Entity(const Entity&) = delete;
    Entity& operator=(const Entity&) = delete;
    Entity(Entity&&) noexcept = default;
    Entity& operator=(Entity&&) noexcept = default;

    bool is_vehicle() const {
        return type == EntityType::Car || type == EntityType::SUV ||
               type == EntityType::Truck || type == EntityType::Ego;
    }
    bool is_npc_vehicle() const {
        return type == EntityType::Car || type == EntityType::SUV ||
               type == EntityType::Truck;
    }
};

/**
 * 固定容量实体池。alloc() 找第一个 active==false 的槽位。
 * Ego 约定固定在 index 0，由 spawn_ego() 显式分配。
 */
class EntityPool {
public:
    EntityPool() {
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            entities_[i].active = false;
        }
    }

    /** 分配一个新实体，返回索引；池满返回 INVALID_ENTITY。 */
    EntityId alloc(EntityType type) {
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            if (!entities_[i].active) {
                /* Entity 不可拷贝但可移动；Entity{} 创建临时对象后移动赋值。
                 * 旧 road_pos handle（如有）在移动赋值时被 RoadPosition::operator= 自动释放。 */
                entities_[i] = Entity{};
                entities_[i].active = true;
                entities_[i].type = type;
                entities_[i].id = i;
                if (i >= count_) count_ = i + 1;
                return i;
            }
        }
        return INVALID_ENTITY;
    }

    /** 释放实体。 */
    void free(EntityId id) {
        if (id < 0 || id >= MAX_ENTITIES) return;
        entities_[id].active = false;
    }

    /** 访问实体（带边界检查）。 */
    Entity& operator[](EntityId id) {
        if (id < 0 || id >= MAX_ENTITIES) {
            static Entity invalid_entity;
            invalid_entity.active = false;
            return invalid_entity;
        }
        return entities_[id];
    }
    const Entity& operator[](EntityId id) const {
        if (id < 0 || id >= MAX_ENTITIES) {
            static const Entity invalid_entity;
            return invalid_entity;
        }
        return entities_[id];
    }

    /** 已使用的最高索引+1（遍历上界）。 */
    int size() const { return count_; }

    /** 实际活跃实体数。 */
    int active_count() const {
        int n = 0;
        for (int i = 0; i < count_; ++i) if (entities_[i].active) ++n;
        return n;
    }

    /** 清空所有实体（保留容量）。 */
    void clear() {
        for (int i = 0; i < MAX_ENTITIES; ++i) entities_[i].active = false;
        count_ = 0;
    }

    /** 迭代支持 */
    Entity* begin() { return entities_; }
    Entity* end() { return entities_ + count_; }
    const Entity* begin() const { return entities_; }
    const Entity* end() const { return entities_ + count_; }

private:
    Entity entities_[MAX_ENTITIES];
    int    count_{0};
};

}  // namespace flowsim

#endif  // FLOWSIM_ENTITY_H
