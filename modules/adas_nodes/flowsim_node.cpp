/**
 * flowsim_node.cpp — FlowSim v2 仿真世界节点 (C++20 + flowcoro + esmini)
 *
 * 替换 sim_world_node.c。集成 Phase 1 组件（road_network / entity / physics /
 * npc_ai / collision / scene_events）为一个完整的 60Hz 仿真主循环节点。
 *
 * 架构（见 docs/FLOWSIM_ARCHITECTURE.md）：
 *   - esmini RoadManager 处理道路网络（Frenet↔World / 限速 / 车道）
 *   - Entity System 固定池管理 ego + NPC + 事件触发器
 *   - 自行车模型积分 ego 动力学
 *   - IDM 跟车 + 状态机驱动 NPC
 *   - OBB SAT 碰撞检测
 *   - 红绿灯/ETC 场景事件调度
 *   - flowcoro 协程主循环（CoroutineTask，线程池 resume）
 *
 * 向后兼容（与 sim_world_node.c 的 topic 契约完全一致）：
 *   订阅: control/cmd（二进制 ControlCmd + JSON fallback）
 *   发布: vehicle/state, road/geometry, road/traffic_lights, sim/tick, sim/collision
 *
 * 采用 CoroutineTask（线程池 resume）：物理积分 + NPC AI + 碰撞 + 事件 + JSON
 * 序列化单次 ~50-200μs，同步 resume 会阻塞消息总线分发线程，故改用线程池 resume。
 */

#include "node_plugin.h"
#include "topic_registry.h"
#include "scenario_loader.h"
#include "fault_inject.h"   /* L3-P2：场景声明的传感器失效注入 */
#include "road_geometry.h"
#include "clock_service.h"
#include "platform_paths.h"
#include "coroutine_task.h"
#include "logger.h"
#include <cjson/cJSON.h>

/* adas_msgs_gen.h 提供 ControlCmd 二进制反序列化（control/cmd） */
#include "adas_msgs_gen.h"

#include "flowsim/road_network.h"
#include "flowsim/entity.h"
#include "flowsim/physics.h"
#include "flowsim/npc_ai.h"
#include "flowsim/collision.h"
#include "flowsim/building.h"   /* OSM 建筑 OBB：碰撞 + 遮挡共用 */
#include "flowsim/building_filter.h"
#include "flowsim/scene_events.h"
#include "flowsim/scene_pub.h"
#include "flowsim/world_engine.h"
#include "flowsim/actor/VehicleActor.h"   /* 车灯信号派生（Phase 1 重构）*/
#include "flowsim/route.h"
#include "flowsim/sim_digest.h"
#include "flowsim/lane_frenet.h"          /* C-2: 共享车道中心横向偏移公式 */
#include "flowsim/lane_match_helpers.h"
#include "planning_coordinates.h"         /* 共享单双向判定与本向车道统计 */
#include "accel_lane_policy.h"            /* 缩减禁区半径：upcoming 前视须覆盖 */
#include "flowsim/sim_rng.h"              /* 方向五：自持 RNG（须在 Context 前） */

#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
#include <lanelet2_core/LaneletMap.h>
#include <stdexcept>
#include <fstream>
#endif
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
#include "flowsim/physics_world.h"
#endif
   /* D2-04 M3: lane_match 纯算法 helper（曲率/synthesize/邻车道查找/失败归零） */
#include "flowsim/flowsim_time.h"
#include "scenario_router.h"              /* 车道级 A*：主循环建图 + ego 起终点路由 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <string>
#include <cmath>
#include <vector>
#include <algorithm>
#include <atomic>

#include "flowsim/traffic_spawner.h"

namespace {

/* ── 仿真常量（与 sim_world_node.c 一致，保证下游节点兼容） ───── */


/* control/cmd 陈旧超时：2000ms 未收到则回退 FSAFE 停车。
 * 原 500ms 在高负载（15 tasks, ~34% 丢包率）下过于激进：
 * 消息总线偶尔拥塞导致 2-3 帧连续丢失 → 500ms 内无新消息 → FSAFE 误触发
 * → brake=1.0 与间歇到达的 throttle 形成"走/停"振荡 → 车速恒为 0
 * （2026-08-03 事故链）。改为 2000ms（120 帧 @60Hz），给传输层恢复窗口。 */
#define CONTROL_STALE_TIMEOUT_US  2000000ULL

/* road/geometry 周期性重发：30 cycle = 0.5s @ 60Hz。
 * 另：路段/车道数/upcoming 变化时会立即补发，避免 planning/behavior
 * 在新 road 上继续用旧 lane_count。周期从 150 缩到 30 是 behavior
 * 门新鲜度契约的前提（⑬ R2）：dist_to_lane_drop_m 连续变化但旧
 * 周期下可陈旧 2.5s（15m/s 时 37m，250m 禁区实际缩到约 213m），
 * 且 behavior 的 2s 超龄判死在 2.5s 重发周期下会正常误触发。
 * 改此周期须同步 behavior_planner_node.cpp 的 geometry 新鲜度阈值。 */
#define ROAD_GEOMETRY_REPUBLISH_CYCLES 30

/* topic type IDs（与 sim_world_node.c 一致） */
#define VEHICLE_STATE_TYPE_ID       0x1C0E5A7Eu
#define SIM_COLLISION_TYPE_ID       0xC0115101u
#define SIM_TICK_TYPE_ID            0x51C7710Cu
#define ROAD_GEOMETRY_TYPE_ID       0x80AD5C12u
#define ROAD_TRAFFIC_LIGHTS_TYPE_ID 0x7E5C0FFEu
#define CONTROL_CMD_TYPE_ID         0x2D95C6D2u
/* scene/frame 是 FlowSim v2 新增 topic，无历史兼容负担，独立 type ID */
#define SCENE_FRAME_TYPE_ID         0x5CE4E011u
#define ENVIRONMENT_STATE_TYPE_ID   0xE17A0E01u
#define TOPIC_ENVIRONMENT_STATE     "environment/state"

/* ego 车辆几何（与 sim_world_node EGO_LEN_M/EGO_WID_M 一致） */
#define EGO_LEN_M   4.6
#define EGO_WID_M   2.0

/* ── 节点状态 ───────────────────────────────────────────────── */

struct FlowSimContext {
    /* 注入的基础设施 */
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct flowsim_Wrapper* task_wrapper{nullptr};

    /* Phase 1 组件 */
    flowsim::FlowRoadNetwork  roads;
    flowsim::EntityPool       pool;
    flowsim::NpcAiConfig      ai_cfg;
    flowsim::Route            route;         // 中央有序 route（ego 与主链 NPC）
    /* 方向三：NPC 多 OD 链（scenario.npc_routes → routes.json road_chain）。
     * 这些链上的 NPC 不挂在中央 route 上（route_dir=0），靠 road_pos.advance
     * 沿真实拓扑行驶；复用现有 lane-follow 主路径，不引入平行代码。 */
    std::vector<flowsim::Route> npc_routes;
    int npc_route_spawned{0};   /* 方向三：落在多 OD 链上的 NPC 数（门禁可观测） */

    /* OSM 建筑：单源真相（footprint→OBB）解析出的静态碰撞/遮挡体。
     * 由 road_network_json 中的 buildings[] 加载（scenario_loader 已随 road_network 注入）。 */
    std::vector<flowsim::BuildingOBB> buildings;
    struct FacilityCollider {
        double x, y, z, len, wid, heading;
        std::string kind;
        double height{1.5};
        bool is_cylinder{false};
    };
    std::vector<FacilityCollider> facility_obstacles;

    /* Phase 2.2: scene/frame 发布配置（init 阶段填充，主循环每帧传入） */
    flowsim::ScenePubConfig   scene_pub_cfg;

    /* 场景配置 */
    ScenarioConfig*   scenario{nullptr};
    char              scenario_file[256]{};
    double            init_speed{5.0};
    double            target_speed{12.0};
    double            lane_width{3.5};
    uint32_t          random_seed{42};
    SimRng            sim_rng{0x9E3779B97F4A7C15ULL};  /* 自持随机源（方向五） */
    SimRng            ped_rng{0x9E3779B97F4A7C15ULL};  /* 行人槽位判定（独立流） */
    /* 初始化指纹（方向五）：对 seed + 初始实体布局/转向意图做 FNV-1a。
     * 两次同 seed 运行必须相同 —— 这是 RNG 隔离后能确定性断言的部分
     * （动态轨迹仍受墙钟/调度影响，见 FAILURE_MODES §6）。 */
    uint64_t          init_fingerprint{0};
    /* 方向五：确定性轨迹 dump（非空时每 10 cycle 写一行全实体哈希）。
     * 门禁用它证明"同 seed → 同动态轨迹"（只跑 flowsim 单节点时无调度干扰）。 */
    char              deterministic_dump_path[256]{};
    FILE*             deterministic_dump{nullptr};
    uint64_t          deterministic_dump_rows{0};
    bool              deterministic_dump_failed{false};
    double            start_s{-1.0};   /* >=0: route 弧长起点覆盖 */
    double            start_d{0.0};    /* route 参考线横向偏移（仅 start_d_set 时生效） */
    bool              start_d_set{false}; /* 未显式给 start_d 时 spawn 落最内侧本向车道中心，
                                           * 不落参考线 d=0：双向路上 d=0 即双黄线本身，
                                           * ego 中心压线、左半车身进对向（2026-12-21
                                           * park_to_park_city --start-s 2300 实测 ego_d=0、
                                           * lane_match offset=+1.75）。 */

    /* 道路几何（可选弯道，兼容旧场景；esmini 加载失败时仍用此做车道保持） */
    double            curve_start_x{0};
    double            curve_length_m{0};
    double            curve_offset_m{0};

    /* 物理模型选择："kinematic"（默认）| "dynamic"（线性轮胎二自由度）| "pacejka" | "jolt3d" */
    char              physics_model[32]{"kinematic"};
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
    flowsim::PhysicsWorld physics_world;
    std::vector<int>  gate_physics_handles;
    std::vector<int>  gate_entity_indices;
#endif

    /* 随机泊松动态交通流发生器 */
    bool              enable_poisson_traffic{false};
    double            poisson_rate{0.25};         /* 动态到达率 (veh/s) */
    int               poisson_max_vehicles{24};   /* 动态车辆配额上限 */

    /* control/cmd 状态 */
    std::atomic<int>  has_control_input{0};
    std::atomic<uint64_t> last_control_cmd_us{0};
    /* ego 当前控制量（on_control_cmd 写，tick 读；单写单读，无需锁） */
    std::atomic<double> ego_throttle{0};
    std::atomic<double> ego_brake{0};
    std::atomic<double> ego_steer{0};
    /* 灯光指令（control_node 决策下发，意图先行） */
    std::atomic<uint8_t> ego_turn_signal{0};
    std::atomic<bool>    ego_hazard{false};
    std::atomic<bool>    ego_low_beam{false};
    /* 档位（control_node→safety_control→flowsim 透传，DRIVE=1/REVERSE=-1） */
    std::atomic<int8_t>  ego_gear{GEAR_DRIVE};

    /* 统计 */
    uint32_t          cycle{0};
    /* 车道级定位诊断：vehicle/state 里那份"生成时刻快照"与权威解算不一致的帧数
     * （见 topic_registry.h 的 TOPIC_LOCALIZATION_LANE_MATCH 说明）。 */
    uint32_t          lane_match_id_mismatch{0};
    uint32_t          lane_match_frames{0};
    /* 车道归属迟滞锁存（compute_lane_match 用）：road 变了就作废，
     * 避免跨 road / 掉头后粘在旧 lane 上。0 = 尚未锁存。 */
    int               lm_held_lane{0};
    int               lm_held_road{-1};
#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
    /* D2-03 Prefer A: loaded once at init when sibling lanelet.osm exists. */
    lanelet::LaneletMapPtr lanelet_map{};
    bool                   lanelet_synthesize_warned{false};
#endif

    uint64_t          sim_start_us{0};
    bool              roads_loaded{false};
    int               last_road_geom_road_id{-9999};
    int               last_road_geom_lane_count{-1};
    int               last_road_geom_oneway{-1};
    int               last_road_geom_upcoming_own_lanes{-1};

    /* 仿真基础层：静态 digest（几何变更时建一次）+ 上一帧动态 digest（时序 invariant） */
    flowsim::StaticDigest  static_digest;
    flowsim::DynamicDigest prev_dynamic_digest;
    bool                   digest_initialized{false};

    /* P2-7: invariant 失败计数。cleanup 时打印汇总 marker，
     * demo_evaluator.py 扫描此 marker 把 invariant 失败升级为 FAIL。
     * 旧行为只 LOG_WARN，不影响退出码也不被 evaluator 捕获 → 同类回归漏检。 */
    std::atomic<uint32_t>  invariant_fail_count{0};
    uint32_t               ego_maneuver_grace_until{0};

    /* P2-8: 物理掉头标志。当车辆在对向车道（lane_id > 0）时为 true，
     * 此时 esmini advance 方向与车辆行驶方向相反，需要用 world_to_frenet
     * 同步 esmini position。由 lane_id 符号自动推导，不再由硬编码状态机设置。 */
    bool                   u_turn_active{false};

    /* ego 在 route 上的累计 s 跟踪 hint（route.project 的窗口中心）。
     * -1 = 未初始化（首次全 route 扫描）。OSM 平行对向车道/路口区域内
     * nearest-road 投影会在道路间跳变，route 投影 + 单调 hint 才稳定。 */
    double                 ego_route_s_hint{-1.0};

    /* 机动模式（off-rails）：掉头/倒车期间自行车模型是位姿唯一权威。
     * 进入：control 命令 |steer|>0.28（超巡航钳位域，只能是掉头轨迹）或倒挡。
     * 退出：转向需求消失 且 车头与车道方向夹角 < 20°（对齐后才重新上轨）。
     * 期间跳过 Frenet 轨道位置覆盖 —— 轨道覆盖是纯"沿车头平移"，丢掉了
     * step_bicycle 的 half_wb·yaw_rate 旋转项，大角速度时车绕自身中心
     * 原地旋转（"屁股横扫"视觉伪影）。 */
    bool                   off_rails{false};

    /* ⑩ R2: init 事务状态。init_committed 之前不产生对外副作用
     * （fault_inject 全局规则 / buildings 广播 / subscribe / advertise /
     * 仿真时钟重置）；started_ok 决定 cleanup 是否打印 [INV] marker——
     * start 失败还打印 marker 等于给没跑起来的世界发证据。bound_* 是
     * marker 绑定的场景身份（evaluator 与声明对账）。 */
    bool                   init_committed{false};
    bool                   started_ok{false};
    bool                   fault_applied_by_us{false};
    bool                   subscribed_control{false};
    char                   bound_scenario_name[64]{};
    int                    bound_actor_count{0};
    int                    bound_road_count{0};
    /* ⑩ R4: marker 绑定的 fault/dump 证据。fault_source: 0=none
     * 1=scenario 2=env；dropped 是本进程 transport 丢弃计数（dlopen
     * 单进程覆盖全节点，multi 只覆盖 flowsim 进程——evaluator 另用
     * topic pub 停滞对账跨进程发生，不拿本计数冒充全链路）。 */
    int                    bound_fault_declared{0};
    int                    bound_fault_applied{0};
    int                    bound_fault_source{0};
    /* ⑩ R18: fault 计时起点墙钟锚（提交点 fault_inject_init
     * 同刻捕获的 realtime/monotonic 秒）。evaluator offset
     * 轴证据定位按此锚相对化——monitor 首帧滞后无界，
     * 首样本原点会把 fault 窗口整体平移滞后量。source
     * 非 scenario 时为 0（env 规则计时起点在 launcher，
     * 本节点无权冒充其 epoch）。 */
    double                 bound_fault_start_unix_s{0.0};
    double                 bound_fault_start_mono_s{0.0};
    std::string            buildings_broadcast_json;
    std::string            world_layout_written_path;

    /* 进程级缓存，重复初始化时必须清零。 */
    double                prev_steer{0.0};
    uint64_t              bridge_last_cb_check{0};
    uint64_t              bridge_prev_cb_count{0};
    uint64_t              bridge_last_reconnect_us{0};  /* 桥重连防抖时间戳（10s 窗口） */
    };

FlowSimContext g;

static bool game_path(char* out, size_t out_size, const char* name) {
    return flow_temp_path(out, out_size, name) == 0;
}

/* ⑩ R3 确定性第一刀：dump 是门禁证据，写失败不能静默——旧口径 fprintf/
 * fflush/fclose 全不查，磁盘满时只剩公共前缀照样能过 plant gate。
 * 现在：逐行查写、失败锁存（health 非零），正常关闭写完整性 trailer
 * （rows+seed），gate 要求 trailer 在场且 rows 对账，截断文件不再冒充
 * 完整轨迹。close 幂等（execute 收尾与 cleanup 都可能走到）。 */
static void close_deterministic_dump(bool complete = true) {
    if (!g.deterministic_dump) return;
    FILE* fp = g.deterministic_dump;
    g.deterministic_dump = nullptr;
    if (!g.deterministic_dump_failed) {
        /* ⑩ R4: 被拒绝的 init 不写 complete trailer——从未运行的 dump
         * 带完整性证据是假证据；incomplete 明说，plant gate 只认 complete。 */
        if (fprintf(fp, complete ? "# complete rows=%llu seed=%u\n"
                                 : "# incomplete rows=%llu seed=%u reason=not_started\n",
                    (unsigned long long)g.deterministic_dump_rows,
                    g.random_seed) < 0)
            g.deterministic_dump_failed = true;
    }
    if (fflush(fp) != 0) g.deterministic_dump_failed = true;
    if (fclose(fp) != 0) g.deterministic_dump_failed = true;
    if (g.deterministic_dump_failed)
        LOG_ERROR("flowsim", "deterministic dump write/close failed for '%s' "
                  "— trajectory evidence is incomplete",
                  g.deterministic_dump_path);
}

/* ⑩ R3: 场景声明的 fault_injection 规格严格预验（提交点前，纯函数）。
 * fault_inject_init 对坏段是跳过+WARN（测试基础设施口径），但场景声明
 * 的失效注入是判据的一部分：规格写坏（sensor/lidar:8s）→ 传感器永不
 * 失效、marker 绑定正确、场景照常 PASS。声明的每一段都必须能应用，
 * 段数与 fault_inject_init 返回值在提交点再对账一次。 */
static bool fault_spec_valid(const char* spec, int* out_segments,
                             uint64_t* out_max_after_ms = nullptr) {
    *out_segments = 0;
    if (out_max_after_ms) *out_max_after_ms = 0;
    if (!spec || !spec[0]) return true;
    std::string buf(spec);
    size_t pos = 0;
    while (pos <= buf.size()) {
        size_t semi = buf.find(';', pos);
        std::string seg = buf.substr(pos, semi == std::string::npos
                                              ? std::string::npos
                                              : semi - pos);
        pos = (semi == std::string::npos) ? buf.size() + 1 : semi + 1;
        size_t b = seg.find_first_not_of(" \t");
        /* ⑩ R5: 空段（含尾随 ';'）非法——旧口径跳过，env/声明
         * "good:1000;;bad" 部分应用冒充全量；与 evaluator 同口径。 */
        if (b == std::string::npos) return false;
        size_t e = seg.find_last_not_of(" \t");
        seg = seg.substr(b, e - b + 1);
        /* topic:after_ms[:duration_ms]，topic 不含 ':' */
        size_t c1 = seg.find(':');
        if (c1 == std::string::npos || c1 == 0 || c1 >= 64) return false;
        for (size_t i = 0; i < c1; ++i)
            if ((unsigned char)seg[i] <= ' ' || seg[i] == 0x7f) return false;
        std::string rest = seg.substr(c1 + 1);
        size_t c2 = rest.find(':');
        std::string after = rest.substr(0, c2);
        std::string dur = (c2 == std::string::npos) ? "" : rest.substr(c2 + 1);
        if (dur.find(':') != std::string::npos) return false;
        auto uint_ok = [](const std::string& v) {
            if (v.empty() || v.size() > 10) return false;
            for (char ch : v) if (ch < '0' || ch > '9') return false;
            return std::strtoull(v.c_str(), nullptr, 10) <= 86400000ULL;
        };
        if (!uint_ok(after)) return false;
        if (c2 != std::string::npos && !uint_ok(dur)) return false;
        if (out_max_after_ms) {
            uint64_t a = std::strtoull(after.c_str(), nullptr, 10);
            if (a > *out_max_after_ms) *out_max_after_ms = a;
        }
        if (++(*out_segments) > 8) return false;  /* FAULT_INJECT_MAX_RULES */
    }
    return *out_segments > 0;
}

static void on_control_cmd(const Message* msg, void* user_data);

static void reset_runtime_state() {
    if (g.scenario) {
        scenario_free(g.scenario);
        g.scenario = nullptr;
    }

    g.roads.release();
    g.pool.clear();
    g.route = flowsim::Route();
    g.scene_pub_cfg = flowsim::ScenePubConfig();
    g.scene_pub_cfg.lane_count = 2;
    g.scene_pub_cfg.lane_width = 3.5;
    g.scene_pub_cfg.cached_road_network_json.clear();
    g.scene_pub_cfg.roads = nullptr;
    g.scene_pub_cfg.construction_zones.clear();
    g.scene_pub_cfg.friction_zones.clear();
    g.scene_pub_cfg.traffic_density = flowsim::ScenePubTrafficDensity();

    g.has_control_input.store(0, std::memory_order_relaxed);
    g.last_control_cmd_us.store(0, std::memory_order_relaxed);
    g.ego_throttle.store(0.0, std::memory_order_relaxed);
    g.ego_brake.store(0.0, std::memory_order_relaxed);
    g.ego_steer.store(0.0, std::memory_order_relaxed);
    g.ego_turn_signal.store(0, std::memory_order_relaxed);
    g.ego_hazard.store(false, std::memory_order_relaxed);
    g.ego_low_beam.store(false, std::memory_order_relaxed);
    g.ego_gear.store(GEAR_DRIVE, std::memory_order_relaxed);

    g.cycle = 0;
    g.lane_match_id_mismatch = 0;
    g.lane_match_frames = 0;
    g.lm_held_lane = 0;
    g.lm_held_road = -1;
    g.sim_start_us = 0;
    g.roads_loaded = false;
#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
    g.lanelet_map.reset();
    g.lanelet_synthesize_warned = false;
#endif

    g.last_road_geom_road_id = -9999;
    g.last_road_geom_lane_count = -1;
    g.last_road_geom_oneway = -1;
    g.last_road_geom_upcoming_own_lanes = -1;
    g.ego_route_s_hint = -1.0;
    g.static_digest = flowsim::StaticDigest();
    g.prev_dynamic_digest = flowsim::DynamicDigest();
    g.digest_initialized = false;
    g.invariant_fail_count.store(0, std::memory_order_relaxed);
    g.u_turn_active = false;
    g.off_rails = false;
    g.enable_poisson_traffic = false;
    g.poisson_rate = 0.25;
    g.poisson_max_vehicles = 24;
    g.ego_maneuver_grace_until = 0;
    g.prev_steer = 0.0;
    g.bridge_last_cb_check = 0;
    g.bridge_prev_cb_count = 0;
    g.bridge_last_reconnect_us = 0;

    /* ⑩ R3: reset 不再只清标志——fault 规则/订阅是全局副作用，清标志
     * 不回滚会让上一趟规则变无主残留（re-init 路径僵尸副作用复活）。 */
    if (g.fault_applied_by_us) fault_inject_clear();
    if (g.subscribed_control && g.transport)
        transport_unsubscribe(g.transport, TOPIC_CONTROL_CMD, on_control_cmd);
    g.init_committed = false;
    g.started_ok = false;
    g.fault_applied_by_us = false;
    g.subscribed_control = false;
    g.bound_scenario_name[0] = '\0';
    g.bound_actor_count = 0;
    g.bound_road_count = 0;
    g.bound_fault_declared = 0;
    g.bound_fault_applied = 0;
    g.bound_fault_source = 0;
    g.bound_fault_start_unix_s = 0.0;
    g.bound_fault_start_mono_s = 0.0;
    g.buildings_broadcast_json.clear();
    g.world_layout_written_path.clear();
    close_deterministic_dump(false);
    g.deterministic_dump_rows = 0;
    g.deterministic_dump_failed = false;
    g.deterministic_dump_path[0] = '\0';
    g.scenario_file[0] = '\0';
    std::snprintf(g.physics_model, sizeof(g.physics_model), "%s", "kinematic");
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
    g.physics_world.reset();
    g.gate_physics_handles.clear();
    g.gate_entity_indices.clear();
#endif
    g.init_speed = 5.0;
    g.target_speed = 12.0;
    g.lane_width = 3.5;
    g.random_seed = 42;
    g.start_s = -1.0;
    g.start_d = 0.0;
    g.start_d_set = false;
    g.curve_start_x = 0.0;
    g.curve_length_m = 0.0;
    g.curve_offset_m = 0.0;

    flowsim::reset_choreography_state();

}

/* ── control/cmd 订阅回调 ─────────────────────────────────────── */
/* 与 sim_world_node.c on_control_cmd 行为一致：先试二进制 ControlCmd，
 * 失败则 JSON fallback。解析结果写入 g.ego_throttle/brake/steer。 */

static void on_control_cmd(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    /* 游戏模式（demo.sh --game）：玩家键盘操控，忽略自动驾驶指令
     * （control_node 会覆盖游戏输入 → 车"自己走"）。 */
    char mode_path[512];
    if (game_path(mode_path, sizeof(mode_path), "game_mode") &&
        access(mode_path, F_OK) == 0) return;

    /* 二进制 ControlCmd 路径 */
    {
        ControlCmd bin;
        if (ControlCmd_deserialize(&bin, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
            g.ego_throttle.store(bin.throttle, std::memory_order_relaxed);
            g.ego_brake.store(bin.brake, std::memory_order_relaxed);
            g.ego_steer.store(bin.steering, std::memory_order_relaxed);
            g.ego_turn_signal.store(bin.turn_signal, std::memory_order_relaxed);
            g.ego_hazard.store(bin.hazard, std::memory_order_relaxed);
            g.ego_gear.store(bin.gear, std::memory_order_relaxed);
            g.has_control_input.store(1, std::memory_order_relaxed);
            g.last_control_cmd_us.store(clock_now_us(), std::memory_order_relaxed);
            return;
        }
    }

    /* JSON fallback */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "throttle")) && cJSON_IsNumber(j))
            g.ego_throttle.store(j->valuedouble, std::memory_order_relaxed);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "brake")) && cJSON_IsNumber(j))
            g.ego_brake.store(j->valuedouble, std::memory_order_relaxed);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "steer")) && cJSON_IsNumber(j))
            g.ego_steer.store(j->valuedouble, std::memory_order_relaxed);
        cJSON_Delete(root);
    }
    g.has_control_input.store(1, std::memory_order_relaxed);
    g.last_control_cmd_us.store(clock_now_us(), std::memory_order_relaxed);
}

#include "flowsim_xodr_cache.h"

/* ── 从场景配置填充 EntityPool ─────────────────────────────────── */

/**
 * 计算 (x, y) 处的道路切线航向角。
 * - esmini 模式：world_to_frenet → frenet_to_world 获取准确航向
 * - legacy 模式：road_center_heading() 解析计算
 */
static double compute_road_heading_at(double x, double y) {
    if (g.roads_loaded) {
        flowsim::FrenetPos fp;
        if (g.roads.world_to_frenet(x, y, fp)) {
            flowsim::WorldPos wp;
            if (g.roads.frenet_to_world(fp.road_id, 0, fp.s, 0.0, wp)) {
                return wp.h;
            }
        }
    }
    return road_center_heading(x, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
}

static flowsim::EntityType actor_type_to_entity(const char* type) {
    if (!type || !type[0]) return flowsim::EntityType::Car;
    if (strcmp(type, "pedestrian") == 0) return flowsim::EntityType::Pedestrian;
    if (strcmp(type, "truck") == 0)      return flowsim::EntityType::Truck;
    if (strcmp(type, "suv") == 0)        return flowsim::EntityType::SUV;
    if (strcmp(type, "car") == 0 || strcmp(type, "vehicle") == 0)
        return flowsim::EntityType::Car;
    return flowsim::EntityType::UnknownStatic;
}

/* ── 工况脚本（Task 3）：触发器评估 + actor_overrides 应用 ──
 *
 * 每个仿真 tick 在 NPC AI 之前调用。对每个未触发的脚本评估 trigger：
 *   ego_x_gte   → ego.x ≥ value
 *   ego_x_lte   → ego.x ≤ value
 *   time_gte    → sim_time_s ≥ value
 *   route_s_gte → ego route 累计 s ≥ value
 * 触发后把 actor_overrides 应用到 pool 中 actor_id 匹配的实体（一次性，fired=true）。
 *
 * ai_state 字符串 → AIState 枚举映射（与 scene_pub.cpp::ai_state_str 反向）。
 */
static flowsim::NpcState ai_state_from_str(const char* s) {
    if (!s || !s[0]) return flowsim::NpcState::Cruise;
    if (strcmp(s, "follow") == 0)       return flowsim::NpcState::Follow;
    if (strcmp(s, "stop") == 0)         return flowsim::NpcState::Stopped;
    if (strcmp(s, "stop_for_tl") == 0)  return flowsim::NpcState::StopForTL;
    if (strcmp(s, "etc_approach") == 0) return flowsim::NpcState::Yield;      /* ETC 接近 → 让行减速 */
    if (strcmp(s, "branch_sel") == 0)   return flowsim::NpcState::Cruise;     /* 路口选路由 road_pos 处理 */
    if (strcmp(s, "merge") == 0)        return flowsim::NpcState::Cruise;     /* 汇入由 road_pos 处理 */
    if (strcmp(s, "yield") == 0)        return flowsim::NpcState::Yield;
    if (strcmp(s, "cutin") == 0)        return flowsim::NpcState::CutIn;
    return flowsim::NpcState::Cruise;
}

static flowsim::Entity* find_entity_by_actor_id(int actor_id) {
    for (int i = 0; i < g.pool.size(); ++i) {
        flowsim::Entity& e = g.pool[i];
        if (e.active && e.scenario_id == actor_id) return &e;
    }
    return nullptr;
}

static void apply_actor_override(flowsim::Entity& e,
                                 const ScenarioActorOverride* o) {
    /* P1.3 修复：状态转移改走统一入口 npc_request_state。
     *
     * 原实现直接 `e.state = ai_state_from_str(o->ai_state)` 绕过状态机，
     * 并手动初始化 cutin_pid_integral / cutin_pid_prev / cutin_active，
     * 与 npc_request_state 内部清理逻辑重复——任何后续在 npc_request_state
     * 新增的状态相关字段重置（LaneChange 冷却、Stopped 立即刹车等）都不会
     * 被脚本 override 路径覆盖到，导致脚本触发的 CutIn/Stop 与状态机自动
     * 触发的同类状态行为不一致。
     *
     * 修复：用 NpcEvent::ScriptSet + req.target_state 把脚本请求的目标状态
     * 喂回统一入口；target_offset / target_vx / vx / vy 也通过 req 字段下发，
     * 由 npc_request_state 末尾"应用请求覆盖字段"段统一写入。
     * ScenarioActorOverride 用 NaN 标记未设置，NpcTransitionRequest 用
     * NPC_REQ_UNSET，这里做转换。无 ai_state 时用当前 state 作占位，
     * target==old → 状态不变，仅应用覆盖字段。 */
    flowsim::NpcTransitionRequest req;
    req.event        = flowsim::NpcEvent::ScriptSet;
    req.target_state = o->ai_state[0] ? ai_state_from_str(o->ai_state) : e.state;
    if (!isnan(o->target_offset)) req.target_offset = o->target_offset;
    if (!isnan(o->target_vx))      req.target_vx     = o->target_vx;
    if (!isnan(o->vx))             req.vx            = o->vx;
    if (!isnan(o->vy))             req.vy            = o->vy;
    flowsim::npc_request_state(e, req, g.ai_cfg);
}

/* Compute ego's cumulative s along the central route.
 *
 * 实现：Route::project 把 ego 世界坐标投到 route 几何上（hint 限窗，跟踪单调）。
 * 历史实现用 nearest-road 投影（road_pos.frenet / world_to_frenet → index_of
 * 反查 route），OSM 平行对向车道洞/路口连接段处 nearest-road 跳变会导致
 * route_s 跳变/丢失（-1）。route 投影与路网投影解耦，天然免疫。
 * 返回 -1.0 表示 route 不可用（未加载路网/空 route）。 */
static double compute_ego_route_s() {
    if (!g.route.ok() || !g.roads_loaded) return -1.0;
    const flowsim::Entity& ego = g.pool[0];
    /* route 几何投影（2026-08-15 OSM 修复）：不再用 nearest-road 投影反查
     * route（world_to_frenet → index_of）。OSM 平行对向车道洞/路口连接段
     * 会让 nearest-road 跳变到 route 上的另一条 road（陆家嘴双洞隧道：
     * ego 在东洞被吸到西洞，route_s 从 ~200m 跳变 ~2500m，ref_path 瞬间
     * 指向 2km 外 → 车被拽离路面）。route 是唯一权威行进路径，直接投到
     * route 几何上 + 单调 hint 限窗，投影天然稳定。 */
    double rs = g.route.project(g.roads, ego.x, ego.y, g.ego_route_s_hint);
    /* 跳变观测（OSM 调试）：投影结果离 hint 超过 20m 即记录，定位 route_s
     * 跳变来源。确认稳定后可移除。 */
    if (rs >= 0.0 && g.ego_route_s_hint >= 0.0 &&
        std::fabs(rs - g.ego_route_s_hint) > 20.0) {
        LOG_WARN("flowsim", "[ROUTE_S_JUMP] %.1f→%.1f ego(%.1f,%.1f) h=%.2f",
                 g.ego_route_s_hint, rs, ego.x, ego.y, ego.heading);
    }
    if (rs >= 0.0) g.ego_route_s_hint = rs;
    return rs;
}

static void apply_scenario_scripts(double sim_time_s) {
    if (!g.scenario || g.scenario->script_count <= 0) return;
    const flowsim::Entity& ego = g.pool[0];
    /* 预算 ego route_s（route_s_gte 触发器用） */
    double ego_route_s = compute_ego_route_s();
    /* Phase 2: ego.road_pos.ok() 时也用 road_pos.s() 作为触发条件的 OR 来源。
     * route_s 是沿中央 route 的累计 s（跨 road 段），road_pos.s() 是当前 road
     * 内的局部 s；二者度量的不是同一个量，但 route_s_gte 触发器一般是粗粒度
     * 「ego 已驶过 X 米」判断，取 max(route_s, road_pos.s()) 让任一来源满足即触发，
     * 避免旧 route 在 fork 路段失真时触发器永远不 fire。 */
    double ego_pos_s = -1.0;
    if (ego.road_pos.ok()) {
        ego_pos_s = ego.road_pos.s();
    }
    for (int i = 0; i < g.scenario->script_count; ++i) {
        ScenarioScript* s = &g.scenario->scripts[i];
        if (s->fired) continue;
        bool fire = false;
        switch (s->trigger.type) {
            case SCRIPT_TRIGGER_EGO_X_GTE:
                fire = (ego.x >= s->trigger.value); break;
            case SCRIPT_TRIGGER_EGO_X_LTE:
                fire = (ego.x <= s->trigger.value); break;
            case SCRIPT_TRIGGER_TIME_GTE:
                fire = (sim_time_s >= s->trigger.value); break;
            case SCRIPT_TRIGGER_ROUTE_S_GTE:
                /* route_s 或 road_pos.s() 任一 ≥ value 即触发（OR 语义） */
                if (ego_route_s >= 0.0 && ego_route_s >= s->trigger.value) {
                    fire = true;
                } else if (ego_pos_s >= 0.0 && ego_pos_s >= s->trigger.value) {
                    fire = true;
                }
                break;
        }
        if (!fire) continue;
        s->fired = true;
        LOG_INFO("flowsim", "scenario script '%s' fired (trigger type=%d val=%.2f)",
                 s->name, (int)s->trigger.type, s->trigger.value);
        for (int k = 0; k < s->override_count; ++k) {
            const ScenarioActorOverride* o = &s->overrides[k];
            flowsim::Entity* e = find_entity_by_actor_id(o->actor_id);
            if (!e) {
                LOG_WARN("flowsim", "scenario '%s' override actor id=%d not found in pool",
                         s->name, o->actor_id);
                continue;
            }
            apply_actor_override(*e, o);
            LOG_INFO("flowsim", "  override actor id=%d ai_state='%s' target_offset=%.2f target_vx=%.2f",
                     o->actor_id, o->ai_state, o->target_offset, o->target_vx);
        }
    }
}

#include "traffic_density_spawn.h"   /* D3-2: spawn 算式 helper（可单测） */

static flowsim::TrafficSpawnerContext make_traffic_spawner_ctx(void) {
    flowsim::TrafficSpawnerContext ctx;
    ctx.scenario = g.scenario;
    ctx.roads_loaded = g.roads_loaded;
    ctx.roads = &g.roads;
    ctx.route = &g.route;
    ctx.npc_routes = &g.npc_routes;
    ctx.pool = &g.pool;
    ctx.ped_rng = &g.ped_rng;
    ctx.sim_rng = &g.sim_rng;
    ctx.npc_route_spawned = &g.npc_route_spawned;
    ctx.enable_poisson_traffic = g.enable_poisson_traffic;
    ctx.poisson_rate = g.poisson_rate;
    ctx.poisson_max_vehicles = g.poisson_max_vehicles;
    ctx.target_speed = g.target_speed;
    ctx.cycle = g.cycle;
    return ctx;
}

static void build_npc_routes_from_scenario(void) {
    auto ctx = make_traffic_spawner_ctx();
    flowsim::build_npc_routes_from_scenario(ctx);
}

static int flowsim_auto_populate_traffic_density(const ScenarioConfig* sc,
                                                 bool* pool_full_out) {
    auto ctx = make_traffic_spawner_ctx();
    return flowsim::auto_populate_traffic_density(ctx, sc, pool_full_out);
}

static void populate_entities_from_scenario(const ScenarioConfig* sc) {
    g.pool.clear();

    /* Ego 固定 index 0。
     * ScenarioEgo 结构体无 id 字段（ego 无场景业务 id），scenario_id 保留
     * 默认 0 —— 与 pool 索引一致，且 actors(id=1..N)/tls/etc_gates 不会
     * 用 0 与 ego 冲突（前端 (type, id) 复合键已隔离，type='ego' 唯一）。 */
    flowsim::EntityId ego_id = g.pool.alloc(flowsim::EntityType::Ego);
    flowsim::Entity& ego = g.pool[ego_id];
    ego.x = sc->ego.x;
    ego.y = sc->ego.y;
    ego.z = sc->ego.has_z ? sc->ego.z : 0.0;
    ego.heading = sc->ego.heading;
    ego.speed = 0.0;  /* 冷启动：初始速度恒为 0，等控制指令到达后再加速。
                       * 原 init_speed=10.0 在控制未就绪时让 ego 以 10m/s 无控行驶，
                       * 可能与 NPC 碰撞。冷启动分支（use_internal_cruise=true,
                       * last==0）已设 brake=1.0/speed=0，但 init 阶段设非零速度
                       * 会在第一帧 step_bicycle 前残留。 */
    ego.target_vx = (sc->ego.target_speed > 0) ? sc->ego.target_speed : g.target_speed;
    ego.vx = ego.speed;  /* 初始沿 x 方向 */
    /* 车参单一事实源 = 场景 ego 块（scenario_loader 已解析）。
     * 场景未配置（0）时用默认值，再交给 apply_vehicle_defaults 兜底。
     * 旧实现三处硬编码 2.7（entity.h/flowsim/planning 2.8 甚至不一致），
     * 2026-08 收口：场景配了 → Entity 用之并广播给 planning/control。 */
    ego.length = (sc->ego.length > 0.0) ? sc->ego.length : EGO_LEN_M;
    ego.width = (sc->ego.width > 0.0) ? sc->ego.width : EGO_WID_M;
    ego.wheelbase = (sc->ego.wheelbase > 0.0) ? sc->ego.wheelbase : 2.7;
    ego.mass = 1500.0;
    ego.drag_coeff = 0.3;
    flowsim::apply_vehicle_defaults(ego);

    /* Phase 2: ego 持久 road_pos 初始化。
     * 用 world_to_frenet 把场景 ego.x/y 转成 Frenet 后 init esmini position handle。
     * 失败时 road_pos.ok()==false，主循环走旧 route 逻辑兜底。
     * 成功时用 esmini 算出的实际 WorldPos 反向覆盖 ego.x/y/heading，保证 ego
     * 起点严格在 road 0 参考线/车道中心上（场景 x/y 可能是手填的相对值，
     * 例如中凯路 ego.x=5 含义是沿 road 0 s=5m 而非世界坐标 (5, -1.75)，
     * 不覆盖会出现在路网外的"鬼影 ego"）。 */
    if (g.roads_loaded) {
        flowsim::FrenetPos fp;
        const double z_hint = sc->ego.has_z ? sc->ego.z : std::nan("");
        if (g.roads.world_to_frenet(sc->ego.x, sc->ego.y, fp, z_hint)) {
            if (ego.road_pos.init(g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset)) {
                /* 车位泊出场景（park_out）：保留车位内真实 (x, y, heading) 与显式 z，
                 * 否则 esmini 会把垂直/斜列车位内的自车直接瞬移吸附到车道中心线并抹平朝向。 */
                flowsim::WorldPos wp;
                if (ego.road_pos.world(wp)) {
                    if (!sc->park_out.enabled) {
                        ego.x = wp.x;
                        ego.y = wp.y;
                        ego.heading = wp.h;
                    }
                    if (!sc->ego.has_z) {
                        ego.z = wp.z;
                    }
                }
            } else {
                LOG_WARN("flowsim", "ego road_pos.init failed (road=%d lane=%d s=%.1f)",
                         fp.road_id, fp.lane_id, fp.s);
            }
        } else {
            LOG_WARN("flowsim", "ego world_to_frenet failed at (%.1f,%.1f) — road_pos off",
                     sc->ego.x, sc->ego.y);
        }
    }
    if (sc->park_out.enabled) {
        g.off_rails = true;
        ego.steer_override = true;
    }

    /* Actors → NPC 车辆 / 行人 */
    for (int i = 0; i < sc->actor_count && i < flowsim::MAX_ENTITIES - 1; i++) {
        const ScenarioActor* a = &sc->actors[i];
        flowsim::EntityType et = actor_type_to_entity(a->type);
        flowsim::EntityId id = g.pool.alloc(et);
        if (id == flowsim::INVALID_ENTITY) break;
        flowsim::Entity& e = g.pool[id];
        e.scenario_id = a->id;  /* 业务 id 存独立字段；e.id 保持 pool 索引，全局唯一 */

        /* 新格式：segment_id ≥ 0 → 用 esmini Frenet→World 转换
         *
         * NOA Phase 6 P2 兜底：esmini 加载失败（roads_loaded=false）时，新格式场景
         * 的 actors 仍走此分支做线性放置（e.x=s, e.y=l），而非 fallthrough 到旧
         * 格式 x/y（新场景 x/y 可能为 0，导致 NPC 全堆原点）。线性放置虽不精确
         * （忽略道路弯曲），但至少沿 s 方向分散，NPC AI 仍能正常巡航/跟车。 */
        if (a->segment_id >= 0) {
            if (g.roads_loaded) {
                flowsim::WorldPos wp;
                if (g.roads.frenet_to_world(a->segment_id, 0, a->s, a->l, wp)) {
                    e.x = wp.x;
                    e.y = wp.y;
                    e.z = wp.z;
                    e.heading = wp.h;
                } else {
                    /* esmini 查不到此 road id → 退化为沿 x 轴线性放置 */
                    e.x = a->s;
                    e.y = a->l;
                    e.heading = 0.0;
                    LOG_WARN("flowsim", "NPC %d: road %d not in esmini, fallback to (%.1f, %.1f)",
                             a->id, a->segment_id, e.x, e.y);
                }
            } else {
                /* esmini 未加载 → 线性放置：s 当 x，l 当 y，heading=0（直道假设）。
                 * 叠加弯道中心线偏移（若场景配了弯道），让 NPC 不全在 y=l 上。 */
                e.x = a->s;
                e.y = a->l + road_center_y(a->s, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
                e.heading = 0.0;
                if (a->id <= 2) {  /* 只对前几个 NPC 日志，避免刷屏 */
                    LOG_WARN("flowsim", "NPC %d: esmini offline, linear spawn at (%.1f, %.1f)",
                             a->id, e.x, e.y);
                }
            }
        } else {
            /* 旧格式：全局 x/y 坐标。
             * road_network/esmini 已加载时 x/y 视为世界坐标（弯道场景把 NPC
             * 投到路中心线附近，再 world_to_frenet snap）；未加载时回退
             * pipeline 参数弯道：y = road_center_y(x) + 横向偏移（vy==0 约定）。 */
            e.x = a->x;
            if (g.roads_loaded) {
                e.y = a->y;
            } else if (a->vy == 0.0) {
                e.y = road_center_y(a->x, g.curve_start_x, g.curve_length_m, g.curve_offset_m) + a->y;
            } else {
                e.y = a->y;
            }
        }
        e.parked_fixed = a->parked_fixed;
        if (a->has_z) {
            e.z = a->z;
        } else if (a->segment_id < 0 && g.roads_loaded) {
            flowsim::FrenetPos zfp;
            flowsim::WorldPos zwp;
            if (g.roads.world_to_frenet(e.x, e.y, zfp) &&
                g.roads.frenet_to_world(zfp.road_id, zfp.lane_id, zfp.s, zfp.offset, zwp)) {
                e.z = zwp.z;
            }
        }
        if (e.parked_fixed) {
            e.vx = 0.0;
            e.vy = 0.0;
            e.speed = 0.0;
            e.target_vx = 0.0;
            e.state = flowsim::NpcState::Stopped;
        } else {
            e.vx = a->vx;
            e.vy = a->vy;
            e.speed = sqrt(a->vx * a->vx + a->vy * a->vy);
        }
        if (a->has_heading) {
            e.heading = a->heading;
            if (!e.parked_fixed) {
                e.target_vx = (a->vx < 0.0 && a->vy == 0.0) ? -a->vx : a->vx;
            }
        } else {
            /* 对向来车 (vx<0)：叠加 π 到 esmini 报告的 heading，
             * 而非覆盖为固定 M_PI。弯道路段 esmini heading 可能非零。 */
            if (a->vx < 0.0 && a->vy == 0.0) {
                e.heading = fmod(e.heading + M_PI, 2.0 * M_PI);
                e.target_vx = -a->vx;
            } else {
                e.target_vx = a->vx;  /* NPC 初始目标速度 = 场景速度 */
            }
        }
        e.length = (a->len > 0) ? a->len : (e.type == flowsim::EntityType::UnknownStatic ? 1.0 : 4.6);
        e.width = (a->wid > 0) ? a->wid : (e.type == flowsim::EntityType::UnknownStatic ? 1.0 : 2.0);
        e.height = (a->height > 0.0) ? a->height : 0.0;
        if (e.type == flowsim::EntityType::UnknownStatic &&
            std::hypot(e.vx, e.vy) < 0.05) {
            e.parked_fixed = true;
            e.state = flowsim::NpcState::Stopped;
            e.target_vx = 0.0;
            if (e.height <= 0.0) e.height = 1.0;
        }
        if (e.is_vehicle()) {
            flowsim::apply_vehicle_defaults(e);
            e.length = (a->len > 0) ? a->len : e.length;
            e.width = (a->wid > 0) ? a->wid : e.width;
        } else if (e.type == flowsim::EntityType::Pedestrian) {
            /* 行人默认尺寸：0.5m × 0.5m（场景配置了 len/wid 时优先使用） */
            if (a->len <= 0) e.length = 0.5;
            if (a->wid <= 0) e.width = 0.5;
            if (a->segment_id >= 0 && g.roads_loaded) {
                flowsim::FrenetPos fp;
                if (g.roads.world_to_frenet(e.x, e.y, fp, a->has_z ? a->z : std::nan(""))) {
                    e.road_id = fp.road_id;
                    e.lane_id = fp.lane_id;
                    e.s       = fp.s;
                    e.offset  = flowsim::offset_from_lane_internal(
                        g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                } else {
                    e.road_id = a->segment_id;
                    e.s       = a->s;
                    e.offset  = a->l;
                }
                e.target_offset = e.offset;
            } else {
                /* 世界系行人（segment_id < 0）：置 road_id = -1 走世界坐标线性积分，
                 * 避免默认 road_id=0 被 step_npc_pedestrian 投回 road 0 lane 0 原点重叠；
                 * offset 同步为世界横向偏移供 sim_digest 记录。 */
                e.road_id = -1;
                e.lane_id = 0;
                e.offset = e.y;
                e.target_offset = e.y;
            }
        }
        if (!e.parked_fixed && e.is_npc_vehicle()) {
            int r = sim_rng_below(&g.sim_rng, 10);
            e.turn_intent = (r < 6) ? 0 : ((r % 2) ? 1 : 2);  /* 60% 直, 20% 左, 20% 右 */
        }
        if (e.parked_fixed && g.roads_loaded && e.is_npc_vehicle()) {
            flowsim::FrenetPos fp;
            if (g.roads.world_to_frenet(e.x, e.y, fp, e.z)) {
                e.road_id = fp.road_id;
                e.lane_id = fp.lane_id;
                e.s = fp.s;
                e.offset = flowsim::offset_from_lane_internal(
                    g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                e.target_offset = e.offset;
            } else {
                e.road_id = -1;
            }
        }
        /* 中央 route 初始化：所有非静态占位 NPC 车辆都通过 world_to_frenet
         * 定位到路网后初始化 route_dir/route_s/offset，保证严格贴道路几何行驶。 */
        if (!e.parked_fixed && g.roads_loaded && g.route.ok() && e.is_npc_vehicle()) {
            if (a->segment_id >= 0) {
                /* s/l 先被投成世界坐标；再反投得到真实 driving lane。不能把
                 * a->l 当 lane 0 的 offset：RoadPosition 以 lane 0 初始化会将
                 * 同向 NPC 翻到中心参考线的反向朝向。 */
                flowsim::FrenetPos fp;
                if (g.roads.world_to_frenet(e.x, e.y, fp, e.z)) {
                    e.road_id = fp.road_id;
                    e.lane_id = fp.lane_id;
                    e.s = fp.s;
                    e.offset = flowsim::offset_from_lane_internal(
                        g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                    e.target_offset = e.offset;
                } else {
                    e.road_id = a->segment_id;
                    e.s = a->s;
                    e.offset = a->l;
                    e.target_offset = a->l;
                }
            } else {
                /* 旧格式：用 world_to_frenet 反算路网位置 */
                flowsim::FrenetPos fp;
                if (g.roads.world_to_frenet(e.x, e.y, fp, a->has_z ? a->z : std::nan(""))) {
                    e.road_id = fp.road_id;
                    e.lane_id = fp.lane_id;   /* P1 修复：保存 lane_id，
                                              * 供 road_pos.init 用真实车道而非 lane_id=0
                                              * 中心线。原代码丢掉 fp.lane_id 让下游
                                              * road_pos.init 硬编码 lane_id=0，
                                              * RM_SetLanePosition 对 type="none" 的中心
                                              * 线车道 align=true 时返回 h=PI（对向），
                                              * 导致同向 NPC vx = speed*cos(PI) = -speed
                                              * 倒着开（npc1 从 x=120 倒退到 x=99）。 */
                    e.s       = fp.s;
                    /* fp.offset 是车道内偏移（车在车道中心时≈0），需换算成相对
                     * 参考线的横向偏移：ref_offset = lane_center + fp.offset。
                     * C-2: 用 lane_frenet.h 共享 helper 替换手写公式，避免各处
                     * 复制 sign(lane_id)·(|lane_id|−0.5)·lane_width 同一公式。
                     * 这与 ego 路径一致（ego 走 fp.lane_id，road_pos 内部算车道中心）。 */
                    e.offset        = flowsim::offset_from_lane_internal(
                                          g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                    e.target_offset = e.offset;
                }
                /* world_to_frenet 失败 → route_dir 保持 0，走旧世界系兜底 */
            }
            /* ── Bug 修复：原条件 `e.road_id > 0` 漏掉了 road_id == 0 的合法道路。
             *
             * straight_road.json 等场景的 road_network.edges[0].id = 0，
             * world_to_frenet 正确返回 fp.road_id = 0，但原 `> 0` 判断让
             * npc_init_route 永远不被调用 → route_dir 保持 0 → step_npc_vehicle
             * 走 world_to_frenet 兜底分支（line ~762）。
             *
             * 兜底分支用 `npc.offset = f.offset` 覆写 offset（raw lane offset，
             * 不是 lane_center + offset），与 init 时 `e.offset = lane_center_t + fp.offset`
             * 不一致 → 第一帧 npc.offset 从 -1.75 跳到 0（车道边线/中心线），
             * 之后 world_to_frenet 在车道边界抖动把 NPC 反复 snap 到不同 lane_id，
             * npc.y 在 -1.75 / 0.0 / +1.75 之间"变来变去"。
             *
             * 改为 `>= 0`：road_id=0 是合法道路，npc_init_route 内部会用
             * route.index_of(road_id) 判断是否在主 route 上，不在则置 route_dir=0
             * 自动走兜底，所以这里无条件调用是安全的。 */
            if (e.road_id >= 0 || a->segment_id >= 0) {
                flowsim::npc_init_route(e, g.route, (a->vx < 0.0) ? -1 : 1);
            }
        }

        /* Phase 2: NPC 持久 road_pos 初始化（与 route 共存）。
         * 新格式 (segment_id≥0) NPC：直接用场景指定的 segment_id/s/l init。
         * 旧格式 (segment_id<0) NPC：用上一步 world_to_frenet 反算的
         * (road_id, lane_id, s, offset) init，让 NPC 也能沿真实 OpenDRIVE 拓扑推进。
         *
         * 对向车 (route_dir<0) 虽然 road_pos.advance 不支持 -s 方向（step_npc_vehicle
         * 会走旧 route 分支），但 road_pos.init 后 set_offset 可正确更新横向位置，
         * 且 road_pos.frenet() 供 same_lane/find_lead 等用。 */
        if (!e.parked_fixed && g.roads_loaded && e.is_npc_vehicle()) {
            int rid = e.road_id;
            int lid = e.lane_id;
            double sl = e.s;
            /* road_pos.init 的 offset 是车道内偏移。e.offset 是相对道路参考线
             * 的偏移，不能直接传；新旧场景都以已投影到的真实 lane_id + 0 初始化。 */
            double ol = 0.0;
            /* ── Bug 修复：原条件 `rid > 0` 漏掉了 road_id == 0 的合法道路。
             *
             * 这与 line 561 的 `e.road_id >= 0` 修复是同一个 bug 模式：
             * straight_road.json 的 road_network.edges[0].id = 0，NPC 通过
             * world_to_frenet 反算得到 road_id=0，但此处 `> 0` 让 road_pos
             * 永远不被 init → step_npc_vehicle 中 `npc.road_pos.ok()` 为 false
             * → 跳过 line 637 的 RoadPosition 推进分支，落到 line 701 的
             * route 兜底分支。
             *
             * route 分支虽然也能工作（用 npc.offset 直接调 frenet_to_world），
             * 但失去了 road_pos 的精确车道对齐 + junction 选支路能力，且
             * recycle_npc 内部也依赖 road_pos.init 把 NPC 重新定位到新位置。
             * 改为 `>= 0` 与 line 561 一致，让 road_id=0 的 NPC 也走 road_pos
             * 主路径。esmini 内部 RM_CreatePosition 对 road_id=0 是合法的。 */
            if (rid >= 0) {
                if (!e.road_pos.init(g.roads, rid, lid, sl, ol) && a->id <= 2) {
                    LOG_WARN("flowsim", "NPC %d road_pos.init failed — fallback to route/world logic",
                             a->id);
                }
            }
        }
    }

    /* ── D3-2 auto-spawn（D3-1 traffic_density 契约的执行路径）──
     * 沿 ego route 走每条 RouteSeg，按 cars_per_km 算 spawn 数 + Poisson
     * 抖动 + 跨车道铺开，落点用 roads.frenet_to_world 投到世界坐标。
     * 与手列 actors[] 共用 entity pool（index 续编），不覆盖既有 NPC。
     * 关键设计：
     *   - 速度初值 vx = uniform(8, 14) m/s（中速巡航；IDM 跟车自己会调整）
     *   - 横向 offset = 0（lane center），不强行贴车道边
     *   - lane_spread=true 时在**本段的同向可行驶车道**间交替（负 lane id =
     *     行进方向，正 id 在对向；0 = 参考线不可用），由 spawn 函数查
     *     drivable_lane_ids 决定，绝不落在 lane 0
     *   - spawn 顺序按 (seg_idx, s_in_seg) 升序，便于复现
     *   - 复用现有 road_pos.init + npc_init_route，与手列 NPC 走完全相同的
     *     lane-follow / same_lane / find_lead 主路径，不引入平行代码
     */
    {
        const ScenarioTrafficDensity* td = &sc->traffic_density;
        if (td->cars_per_km > 0) {
            bool pool_full = false;
            int spawned = flowsim_auto_populate_traffic_density(sc, &pool_full);
            const int route_segs = g.route.ok() ? g.route.count() : 0;
            /* 结果落进 scene/frame 静态段（D3-2 可观测性）：
             * 经 monitor 透传进 /tmp/flow_topology.json 的
             * metrics.scene.traffic_density，demo_evaluator 据此断言
             * "场景声明了密度 → 世界里必须真有 NPC"。这是唯一公共数据源
             * 路径，不要另开 topic 或只依赖日志。 */
            g.scene_pub_cfg.traffic_density.enabled     = true;
            g.scene_pub_cfg.traffic_density.cars_per_km = td->cars_per_km;
            g.scene_pub_cfg.traffic_density.route_segs  = route_segs;
            g.scene_pub_cfg.traffic_density.spawned     = spawned;
            g.scene_pub_cfg.traffic_density.npc_route_spawned = g.npc_route_spawned;
            g.scene_pub_cfg.traffic_density.pool_full   = pool_full;
            /* 无论 spawn 成功与否都打一行：旧代码把日志套在 `if (spawned > 0)` 里，
             * 于是"场景写了 traffic_density 却一辆没发"（route 没建、pool 满、
             * spacing 算错）在日志里完全静默 —— 排查时只能看到 scene/frame 里
             * 没有 traffic_density 字段，无从分辨是没声明还是没跑。 */
            if (spawned > 0) {
                LOG_INFO("flowsim",
                         "traffic_density auto-spawned %d NPCs (cars_per_km=%d, route_segs=%d, roads_loaded=%d%s)",
                         spawned, td->cars_per_km, route_segs, g.roads_loaded ? 1 : 0,
                         pool_full ? ", stopped: pool full" : "");
            } else {
                LOG_WARN("flowsim",
                         "traffic_density declared cars_per_km=%d but spawned 0 NPCs "
                         "(route_segs=%d, roads_loaded=%d) — no NPC will be populated",
                         td->cars_per_km, route_segs, g.roads_loaded ? 1 : 0);
            }
        }
    }

    /* 红绿灯 → TrafficLight 实体 */
    /* 杆位置修正（两层语义）：
     *   1) 场景 y_lane 是「停止线所在车道中心」的横向偏移（仅用于规划/停止线判定）；
     *   2) 3D 渲染里红绿灯杆应放在路缘外侧 +1.5m 退让，避免「杆立在路中间」的诡异画面。
     * 之前 world_half_width 硬编码为 3.5m（2 车道 × 3.5），但中凯路 road 3 是 3 车道
     * （半宽 5.25m）→ 杆位 y=5.0 实际在中央车道分隔线上。修复：esmini 加载时
     * 用 RM_GetRoadNumberOfDrivableLanes + RM_GetLaneIdByIndex 反查车道数+宽度
     * 算 road_half_width；非 esmini 路径从 sc->road.lanes/lane_width
     * （scenario_loader 从 road_network.edges[0] 提取）算 road_half_width，
     * 避免 4 车道场景灯杆落在路面内与车辆位置重叠。
     * 此外场景 traffic_lights[*].x 可能是手填的「近似世界坐标」（中凯路 x=770
     * 实际应在路口中心 x=560）——esmini 加载时用 world_to_frenet 校正 x/y，
     * 找到最近的 (road_id, s, lane_id, offset) 再 frenet_to_world 反算真值。
     * 这样无论场景 JSON 用相对值还是手填世界坐标，灯杆永远落在正确车道。
     *
     * heading 修正：灯杆臂应垂直于道路切线方向（指向道路中心）。
     *   - 北侧杆 (sign=+1)：heading = road_tangent - π/2（臂朝南）
     *   - 南侧杆 (sign=-1)：heading = road_tangent + π/2（臂朝北）
     * 之前 `if (e.heading == 0.0)` 检查会在垂直计算恰好得 0 时误覆盖
     * （如道路朝北 + 北侧杆 → π/2 - π/2 = 0），且非 esmini 路径从未设垂直朝向。 */
    {
        /* 非 esmini 路径的 road_half_width：从场景配置算一次，循环外缓存。
         * sc->road.lanes/lane_width 由 scenario_loader 从 road_network.edges[0]
         * 提取；未配置（旧场景）时 fallback 2 车道 × 3.5m = 7m 宽，半宽 3.5m。 */
        int    fallback_lanes = (sc->road.lanes > 0) ? sc->road.lanes : 2;
        double fallback_lw    = (sc->road.lane_width > 0.0) ? sc->road.lane_width : 3.5;
        double fallback_half_width = (fallback_lanes * fallback_lw) / 2.0;

        /* 缓存：每个 (road_id, s) 位置处的 road_half_width，避免重复 esmini 调用 */
        double cached_half_width = -1.0;
        for (int i = 0; i < sc->traffic_light_count && i < SCENARIO_MAX_TRAFFIC_LIGHTS; i++) {
            const ScenarioTrafficLight* tl = &sc->traffic_lights[i];
            flowsim::EntityId id = g.pool.alloc(flowsim::EntityType::TrafficLight);
            if (id == flowsim::INVALID_ENTITY) break;
            flowsim::Entity& e = g.pool[id];
            e.scenario_id = tl->id;  /* 业务 id 存独立字段；e.id 保持 pool 索引，全局唯一 */
            e.throttle = tl->green_s;
            e.brake    = tl->yellow_s;
            e.steer    = tl->red_s;
            e.target_vx = tl->phase_offset_s;
            e.has_left_arrow      = tl->has_left_arrow;
            e.left_green_s        = tl->left_green_s;
            e.left_yellow_s       = tl->left_yellow_s;
            e.left_red_s          = tl->left_red_s;
            e.left_phase_offset_s = tl->left_phase_offset_s;
            e.heading = tl->heading;
            e.offset = tl->y_lane;
            e.signal_stop_x = tl->x;
            e.signal_stop_y = tl->y_lane;
            double sign = (tl->y_lane >= 0.0) ? 1.0 : -1.0;
            /* esmini 接管世界坐标：world_to_frenet → 反算真值。
             * 兼容两条约定：(a) 水平主干道 y_lane=-1.75 相对/世界一致；
             * (b) 正交十字路口或曲线路段传入世界 (x, y_lane) 时直接取 fp.offset
             * 作为 Frenet 横向偏移，避免把世界 Y=-25 当成 25m 横向偏置。 */
            if (g.roads_loaded) {
                flowsim::FrenetPos fp;
                double probe_y = tl->y_lane;
                if (g.roads.world_to_frenet(tl->x, probe_y, fp)) {
                    flowsim::WorldPos rc_wp;
                    bool have_rc = g.roads.frenet_to_world(fp.road_id, 0, fp.s, 0.0, rc_wp);
                    auto lane_ids = g.roads.drivable_lane_ids(fp.road_id, fp.s);
                    bool has_left = false, has_right = false;
                    for (int lid : lane_ids) {
                        if (lid > 0) has_left = true;
                        else if (lid < 0) has_right = true;
                    }
                    const bool is_oneway_right = (has_right && !has_left);
                    if (cached_half_width < 0.0 || fp.road_id != e.road_id) {
                        int n_drivable = g.roads.drivable_lane_count(fp.road_id, fp.s);
                        cached_half_width = (n_drivable * g.lane_width) / 2.0;
                        e.road_id = fp.road_id;
                    }
                    /* fp.offset 是所在车道内相对偏移（≈0），不能作道路中心 t；
                     * 用道路参考线左法向 (-sin h, cos h) 投影反算真实道路横向 t。 */
                    double proj_t = tl->y_lane;
                    if (have_rc) {
                        const double dx = tl->x - rc_wp.x;
                        const double dy = probe_y - rc_wp.y;
                        proj_t = -dx * std::sin(rc_wp.h) + dy * std::cos(rc_wp.h);
                    }
                    const double min_t = is_oneway_right
                        ? -(2.0 * cached_half_width + 6.0) : -(cached_half_width + 6.0);
                    const double max_t = is_oneway_right ? 6.0 : (cached_half_width + 6.0);
                    const double lat_off = (proj_t >= min_t && proj_t <= max_t)
                                               ? proj_t : tl->y_lane;
                    const double lat_sign = is_oneway_right
                        ? -1.0
                        : ((lat_off >= 0.0) ? 1.0 : -1.0);
                    e.offset = lat_off;
                    flowsim::WorldPos stop_wp;
                    const bool have_stop = g.roads.frenet_to_world(
                        fp.road_id, 0, fp.s, lat_off, stop_wp);
                    const double lane_center_x = have_stop ? stop_wp.x
                                                           : (have_rc ? rc_wp.x : tl->x);
                    const double lane_center_y = have_stop ? stop_wp.y
                                                           : (have_rc ? rc_wp.y + lat_off
                                                                      : lat_off);
                    /* 灯杆 3D 位置：双向路在 ±(half_width+1.5)；单向 right 路缘在 -(2*half_width+1.5) */
                    const double pole_t = is_oneway_right
                        ? -(2.0 * cached_half_width + 1.5)
                        : lat_sign * (cached_half_width + 1.5);
                    flowsim::WorldPos pole_wp;
                    const bool have_pole = g.roads.frenet_to_world(
                        fp.road_id, 0, fp.s, pole_t, pole_wp);
                    e.x = have_pole ? pole_wp.x : (have_rc ? rc_wp.x : tl->x);
                    e.y = have_pole ? pole_wp.y
                                    : (have_rc ? rc_wp.y + pole_t : pole_t);
                    e.signal_stop_x = lane_center_x;
                    e.signal_stop_y = lane_center_y;
                    e.width = lane_center_y;
                    const double tan_h = have_rc ? rc_wp.h
                                                 : compute_road_heading_at(tl->x, tl->y_lane);
                    const bool opp_dir = (fp.lane_id > 0) ||
                                         (fp.lane_id == 0 && lat_off > 0.0 &&
                                          !sc->road.oneway && !is_oneway_right);
                    e.approach_heading = tan_h + (opp_dir ? M_PI : 0.0);
                    if (tl->heading != 0.0) {
                        e.heading = tl->heading;
                    } else {
                        e.heading = tan_h + (lat_sign > 0.0 ? -M_PI_2 : M_PI_2);
                    }
                } else {
                    /* world_to_frenet 失败：场景坐标不在路网附近，fallback */
                    e.x = tl->x;
                    e.y = sign * (fallback_half_width + 1.5);
                    e.width = tl->y_lane;
                    double tan_h = compute_road_heading_at(tl->x, tl->y_lane);
                    e.approach_heading = tan_h + ((sign > 0.0 && !sc->road.oneway) ? M_PI : 0.0);
                    e.heading = (tl->heading != 0.0) ? tl->heading
                                : (tan_h + (sign > 0.0 ? -M_PI_2 : M_PI_2));
                }
            } else {
                /* esmini 不可用：从场景配置算 road_half_width + 垂直朝向 */
                e.x = tl->x;
                e.y = sign * (fallback_half_width + 1.5);
                e.width = tl->y_lane;
                double tan_h = compute_road_heading_at(tl->x, tl->y_lane);
                e.approach_heading = tan_h + ((sign > 0.0 && !sc->road.oneway) ? M_PI : 0.0);
                e.heading = (tl->heading != 0.0) ? tl->heading
                            : (tan_h + (sign > 0.0 ? -M_PI_2 : M_PI_2));
            }
        }
    }

    /* Phase 4: ETC 门架 → ETCGate 实体（高速收费站抬杆）。
     * scene_events.cpp 的 tick_etc_gates() 根据 ego 距离门架的距离驱动
     * 抬杆动画：远距 closed → 进入 open_range_m 时 opening → 通过后 open。
     * approach_speed 复用 target_vx 字段，open_range_m 复用 phase_timer 字段。
     * esmini 接管世界坐标：etc_gates[*].x/y 可能是手填的「近似世界坐标」（中凯路
     * 实际 road 1 起点 (250,0) 但 etc_gates x=290 对应 road 1 内 s=40，y 通道
     * 中心 ±1.75/±5.25 来自场景车道布局）——esmini 加载时用 world_to_frenet 找
     * 最近 (road_id, s, offset)，再 frenet_to_world 反算真值。这样 etc_gates
     * 自动跟随路网几何（弯曲/匝道等），不依赖场景手填精度。 */
    for (int i = 0; i < sc->etc_gate_count && i < SCENARIO_MAX_ETC_GATES; i++) {
        const ScenarioETCGate* eg = &sc->etc_gates[i];
        flowsim::EntityId id = g.pool.alloc(flowsim::EntityType::ETCGate);
        if (id == flowsim::INVALID_ENTITY) break;
        flowsim::Entity& e = g.pool[id];
        e.scenario_id = eg->id;  /* 业务 id 存独立字段；e.id 保持 pool 索引，全局唯一 */
        e.target_vx = eg->approach_speed;   /* ETC 通过目标速度 */
        e.phase_timer = 0.0;                 /* 抬杆进度 [0,1]，初始 closed */
        e.width = eg->open_range_m;          /* open_range_m 存到 width 字段 */
        e.state = flowsim::NpcState::Stopped; /* 初始 closed 状态 */
        double road_z = 0.0;
        e.heading = eg->heading;
        /* esmini 校正坐标 */
        if (g.roads_loaded) {
            flowsim::FrenetPos fp;
            if (g.roads.world_to_frenet(eg->x, eg->y, fp)) {
                flowsim::WorldPos wp;
                if (g.roads.frenet_to_world(fp.road_id, fp.lane_id, fp.s, fp.offset, wp)) {
                    e.x = wp.x;
                    e.y = wp.y;
                    road_z = wp.z;
                    if (std::fabs(eg->heading) <= 1e-4) {
                        e.heading = wp.h;
                    }
                } else {
                    e.x = eg->x; e.y = eg->y;
                }
            } else {
                e.x = eg->x; e.y = eg->y;
            }
        } else {
            e.x = eg->x; e.y = eg->y;
        }
        e.z = eg->has_z ? eg->z : road_z;
        if (e.heading == 0.0) {
            e.heading = compute_road_heading_at(e.x, e.y);
        }
    }

}

/* ── 发布函数 ─────────────────────────────────────────────────── */

/* 施工区域障碍物注入：把场景 construction_zones 前缘按车道宽铺成一排静态
 * 障碍物写进 vehicle/state，供 perception 识别为 type="construction"（前方封路）。
 * 位置 = 施工段前缘 front_x = center_x - length/2（ego 顺行 +x 从低 x 侧接近），
 * 横向铺满施工宽度。这些障碍物不入实体池（不参与碰撞/NPC AI），仅作感知目标。
 *
 * 2026-08-07：围栏厚度 2→4m，中心放在 front_x + 0.5*ol，使障碍物前表面贴齐
 * 施工前缘（与 ConstructionView 围栏 / planning 可通行域一致）。旧 ol=2 中心
 * 落在 front → 前表面在 front-1，且薄墙在 FOV 边缘易被遮挡/跟踪丢掉，
 * 表现为"感知没看到那面墙"。
 * 返回追加后的障碍物总数 n_obs。 */
static int append_construction_obstacles(cJSON* vstate, int n_obs) {
    if (!g.scenario) return n_obs;
    const double lw = (g.lane_width > 0.5) ? g.lane_width : 3.5;
    const double wall_ol = 4.0;  /* 围栏纵向厚度：覆盖薄墙漏检 */
    for (int z = 0; z < g.scenario->construction_zone_count; ++z) {
        const ScenarioConstructionZone* cz = &g.scenario->construction_zones[z];
        const double front_x = cz->x - cz->length * 0.5;
        const double ox = front_x + 0.5 * wall_ol;  /* 中心：前表面贴齐 front_x */
        const double width = (cz->width > 0.0) ? cz->width : (lw * 4.0);
        int lanes = (int)std::ceil(width / lw);
        if (lanes < 1) lanes = 1;
        const double y0 = cz->y - width * 0.5 + lw * 0.5;
        for (int k = 0; k < lanes; ++k) {
            if (n_obs >= 120) break;  /* 留余量给 128 上限 */
            const double oy = y0 + (double)k * lw;
            char key[24];
            snprintf(key, sizeof(key), "oid%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, (double)(9000 + cz->id * 10 + k));
            snprintf(key, sizeof(key), "ox%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, ox);
            snprintf(key, sizeof(key), "oy%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, oy);
            snprintf(key, sizeof(key), "ov%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, 0.0);
            snprintf(key, sizeof(key), "ovy%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, 0.0);
            snprintf(key, sizeof(key), "ot%d", n_obs);
            cJSON_AddStringToObject(vstate, key, "construction");
            snprintf(key, sizeof(key), "ol%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, wall_ol);
            snprintf(key, sizeof(key), "ow%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, lw);     /* 单段宽 ≈ 车道宽 */
            n_obs++;
        }
    }
    return n_obs;
}

static void publish_vehicle_state(uint64_t sim_time_us) {
    flowsim::Entity& ego = g.pool[0];

    cJSON* vstate = cJSON_CreateObject();
    /* vehicle/state 字段约定（缩写 → 全称映射）：
     *   x, y    → ENU 世界坐标
     *   spd     → speed
     *   hdg     → heading
     *   thr     → throttle
     *   brk     → brake
     *   tgt     → target_vx
     *   st      → steer
     *   t_us    → time (micros)
     *   road_id, lane_id → Frenet 路网定位
     *   oxN, oyN, ovN, ovyN, otN, olN, owN → 障碍物（N=索引）
     *   n_obs   → 障碍物计数
     * scene/frame 用全称，本 topic 用缩写是为了保持向后兼容。 */
    cJSON_AddNumberToObject(vstate, "x", ego.x);
    cJSON_AddNumberToObject(vstate, "y", ego.y);
    cJSON_AddNumberToObject(vstate, "spd", ego.speed);
    cJSON_AddNumberToObject(vstate, "hdg", ego.heading);
    cJSON_AddNumberToObject(vstate, "thr", ego.throttle);
    cJSON_AddNumberToObject(vstate, "brk", ego.brake);
    cJSON_AddNumberToObject(vstate, "tgt", ego.target_vx);
    cJSON_AddNumberToObject(vstate, "st", ego.steer);
    cJSON_AddNumberToObject(vstate, "yr", ego.yaw_rate);
    cJSON_AddNumberToObject(vstate, "t_us", (double)sim_time_us);
    cJSON_AddNumberToObject(vstate, "road_id", (double)ego.road_id);
    cJSON_AddNumberToObject(vstate, "lane_id", (double)ego.lane_id);
    /* M4 姿态与路面物理字段 */
    cJSON_AddNumberToObject(vstate, "z", ego.z);
    cJSON_AddNumberToObject(vstate, "pitch", ego.pitch);
    cJSON_AddNumberToObject(vstate, "roll", ego.roll);
    cJSON_AddNumberToObject(vstate, "mu_scale", ego.surface_mu_scale);
    cJSON_AddNumberToObject(vstate, "road_grade", ego.road_grade);
    /* 车参广播（车参单一事实源 = 场景 ego 块）：仅场景显式配置时才发，
     * 下游（planning/control）收到字段即同步，未收到保持各自默认/配置。
     * 这样 RC 小车（pipeline_car.json 场景配 wheelbase=0.25）也能同步。 */
    if (g.scenario && g.scenario->ego.wheelbase > 0.0) {
        cJSON_AddNumberToObject(vstate, "wheelbase", ego.wheelbase);
        cJSON_AddNumberToObject(vstate, "length", ego.length);
        cJSON_AddNumberToObject(vstate, "width", ego.width);
        cJSON_AddNumberToObject(vstate, "max_steer",
                                (g.scenario->ego.max_steer > 0.0)
                                    ? g.scenario->ego.max_steer : 0.60);
    }

    /* 收集非 ego 的活跃实体作为障碍物（车辆 + 行人 + 未全开道闸） */
    int n_obs = 0;
    for (int i = 1; i < g.pool.size(); i++) {
        const flowsim::Entity& e = g.pool[i];
        if (!e.active) continue;
        if (e.type == flowsim::EntityType::TrafficLight ||
            e.type == flowsim::EntityType::StopLine) continue;
        if (e.type == flowsim::EntityType::ETCGate &&
            (e.phase_state == 2 || e.phase_timer >= 0.85)) continue;
        if (n_obs >= 128) break;

        char key[20];
        snprintf(key, sizeof(key), "oid%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, (double)e.id);
        snprintf(key, sizeof(key), "ox%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.x);
        snprintf(key, sizeof(key), "oy%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.y);
        snprintf(key, sizeof(key), "ov%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.vx);
        snprintf(key, sizeof(key), "ovy%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.vy);
        snprintf(key, sizeof(key), "ot%d", n_obs);
        const char* tname = "car";
        double ol = e.length;
        double ow = e.width;
        double oh = 1.5;
        switch (e.type) {
            case flowsim::EntityType::Pedestrian:    tname = "pedestrian"; oh = 1.75; break;
            case flowsim::EntityType::Truck:         tname = "truck";      oh = 4.0;  break;
            case flowsim::EntityType::SUV:           tname = "suv";        oh = 1.85; break;
            case flowsim::EntityType::ETCGate:       tname = "barrier"; ol = 0.6; ow = 3.5; oh = 1.2; break;
            case flowsim::EntityType::UnknownStatic:
                tname = "unknown_static";
                oh = (e.height > 0.0) ? e.height : 1.0;
                break;
            default: break;
        }
        cJSON_AddStringToObject(vstate, key, tname);
        snprintf(key, sizeof(key), "ol%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, ol);
        snprintf(key, sizeof(key), "ow%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, ow);
        snprintf(key, sizeof(key), "oh%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, oh);
        snprintf(key, sizeof(key), "oz%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.z);
        snprintf(key, sizeof(key), "ohdg%d", n_obs);
        cJSON_AddNumberToObject(vstate, key, e.heading);
        n_obs++;
    }
    /* 静态设施障碍物（同层 80m 内优先前向视野与交通标志，确保泊车区近邻与前方标志不被远距侧方围栏挤出 128 上限） */
    {
        const double ch_e = std::cos(ego.heading);
        const double sh_e = std::sin(ego.heading);
        std::vector<std::pair<double, size_t>> near_facs;
        for (size_t fi = 0; fi < g.facility_obstacles.size(); ++fi) {
            const auto& f = g.facility_obstacles[fi];
            if (f.kind == "pier" && ego.z > f.z + 1.8) continue;
            if (std::fabs(f.z - ego.z) > 2.5) continue;
            const double dx = f.x - ego.x, dy = f.y - ego.y;
            const double d2 = dx * dx + dy * dy;
            if (d2 > 80.0 * 80.0) continue;
            const double along = dx * ch_e + dy * sh_e;
            double score = d2;
            if (d2 > 18.0 * 18.0) {
                score *= (along >= -2.0) ? 0.35 : 2.5;
            }
            if (f.kind == "sign") {
                score *= (along >= -2.0) ? 0.15 : 0.65;
            }
            near_facs.emplace_back(score, fi);
        }
        std::sort(near_facs.begin(), near_facs.end());
        for (size_t k = 0; k < near_facs.size() && n_obs < 128; ++k) {
            const size_t fi = near_facs[k].second;
            const auto& f = g.facility_obstacles[fi];
            char key[20];
            snprintf(key, sizeof(key), "oid%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, (double)(8000 + (int)fi));
            snprintf(key, sizeof(key), "ox%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.x);
            snprintf(key, sizeof(key), "oy%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.y);
            snprintf(key, sizeof(key), "ov%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, 0.0);
            snprintf(key, sizeof(key), "ovy%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, 0.0);
            snprintf(key, sizeof(key), "ot%d", n_obs);
            cJSON_AddStringToObject(vstate, key, f.kind.empty() ? "facility" : f.kind.c_str());
            snprintf(key, sizeof(key), "ol%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.len);
            snprintf(key, sizeof(key), "ow%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.wid);
            snprintf(key, sizeof(key), "oh%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.height);
            snprintf(key, sizeof(key), "oz%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.z);
            snprintf(key, sizeof(key), "ohdg%d", n_obs);
            cJSON_AddNumberToObject(vstate, key, f.heading);
            n_obs++;
        }
    }
    /* 施工区域障碍物（前方封路）：追加到障碍物列表供感知识别 */
    n_obs = append_construction_obstacles(vstate, n_obs);
    /* Mock NPC 注入已移除（2026-08）：空场景时伪造两辆前车会把"无车场景"
     * 变成"有前车场景"，behavior/planning 无法区分真伪（测试脚手架不应在
     * 产线路径上）。空场景 = 无前车 = 正常巡航。 */
    cJSON_AddNumberToObject(vstate, "n_obs", n_obs);

    char* s = cJSON_PrintUnformatted(vstate);
    transport_publish(g.transport, TOPIC_VEHICLE_STATE,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(vstate);
}

struct RoadGeometrySnapshot {
    int    road_id{-1};
    int    lane_count{2};
    int    oneway{0};
    double speed_limit{20.0};
    int    upcoming_own_lanes{-1};
    double dist_to_lane_drop_m{-1.0};
};

/**
 * 查询 ego 当前路段几何与前方 300m 内首个车道缩减提示（含 per-road 单双向判定）。
 * 前视须覆盖 accel 启发式 250m 缩减禁区（accel_lane_policy.h），
 * 旧 120m 使加速段全在感知窗外、车先被赶到外侧再逐条并回。
 */
static RoadGeometrySnapshot infer_road_geometry_snapshot(void) {
    RoadGeometrySnapshot snap;
    const bool fallback_oneway = (g.scenario && g.scenario->road.oneway);
    snap.oneway = fallback_oneway ? 1 : 0;
    if (!g.roads_loaded) return snap;

    const flowsim::Entity& ego = g.pool[0];
    flowsim::FrenetPos ef;
    if (g.roads.world_to_frenet(ego.x, ego.y, ef, ego.z)) {
        snap.road_id = ef.road_id;
        const int n = g.roads.drivable_lane_count(ef.road_id, ef.s);
        if (n > 0) snap.lane_count = n;
        const std::vector<int> ids = g.roads.drivable_lane_ids(ef.road_id, ef.s);
        snap.oneway = planning_coord::infer_oneway_from_lane_ids(
                          ids.data(), (int)ids.size(), fallback_oneway) ? 1 : 0;
        snap.speed_limit = g.roads.speed_limit(
            ef.road_id, ef.lane_id, ef.s, snap.speed_limit);
    }

    if (g.route.ok()) {
        const double ego_rs = (g.ego_route_s_hint >= 0.0)
                                  ? g.ego_route_s_hint
                                  : compute_ego_route_s();
        if (ego_rs >= 0.0) {
            int cur_rid = -1;
            double cur_sl = 0.0;
            int cur_idx = -1;
            g.route.locate(ego_rs, cur_rid, cur_sl, cur_idx);
            if (cur_idx >= 0) {
                const int cur_own = planning_coord::own_direction_lane_count(
                    snap.lane_count, snap.oneway != 0);
                constexpr double kLookaheadM = 300.0;
                /* 前视必须覆盖 accel 250m 缩减禁区，任一侧改值
                 * 另一侧编译期报错，不靠注释维系（⑬ R2） */
                static_assert(kLookaheadM >=
                                  flowengine::kAccelLaneDropForbiddenM,
                              "upcoming lookahead must cover accel drop zone");
                for (int j = cur_idx + 1; j < g.route.count(); ++j) {
                    const flowsim::RouteSeg& seg = g.route.seg(j);
                    const double dist = seg.s_start - ego_rs;
                    if (dist > kLookaheadM) break;
                    if (seg.is_virtual) continue;
                    const double s_probe = seg.s0 + std::min(5.0, seg.length * 0.5);
                    const int seg_n = g.roads.drivable_lane_count(seg.road_id, s_probe);
                    if (seg_n <= 0) continue;
                    const std::vector<int> seg_ids =
                        g.roads.drivable_lane_ids(seg.road_id, s_probe);
                    const bool seg_ow = planning_coord::infer_oneway_from_lane_ids(
                        seg_ids.data(), (int)seg_ids.size(), fallback_oneway);
                    const int seg_own = planning_coord::own_direction_lane_count(
                        seg_n, seg_ow);
                    if (seg_own > 0 && seg_own < cur_own) {
                        snap.upcoming_own_lanes = seg_own;
                        snap.dist_to_lane_drop_m = std::max(0.0, dist);
                        break;
                    }
                }
            }
        }
    }
    return snap;
}

/** 当前 esmini road 是否标了测速摄像头。场景边没写 speed_camera 就是没有。 */
static bool road_has_speed_camera(int road_id) {
    static int cached_n = -1;
    static int ids[128];
    if (cached_n < 0) {
        if (!g.scenario || !g.scenario->road_network_json) return false;
        cached_n = 0;
        cJSON* rn = cJSON_Parse(g.scenario->road_network_json);
        cJSON* edges = rn ? cJSON_GetObjectItemCaseSensitive(rn, "edges") : nullptr;
        if (cJSON_IsArray(edges)) {
            cJSON* edge = nullptr;
            cJSON_ArrayForEach(edge, edges) {
                if (cached_n >= 128) break;
                cJSON* jid = cJSON_GetObjectItemCaseSensitive(edge, "id");
                cJSON* jcam = cJSON_GetObjectItemCaseSensitive(edge, "speed_camera");
                const bool on = (cJSON_IsBool(jcam) && cJSON_IsTrue(jcam)) ||
                                (cJSON_IsNumber(jcam) && jcam->valuedouble != 0.0);
                if (on && cJSON_IsNumber(jid) && std::isfinite(jid->valuedouble) &&
                    jid->valuedouble >= -1000000.0 && jid->valuedouble <= 1000000.0 &&
                    std::floor(jid->valuedouble) == jid->valuedouble)
                    ids[cached_n++] = (int)jid->valuedouble;
            }
        }
        if (rn) cJSON_Delete(rn);
    }
    for (int i = 0; i < cached_n; ++i) {
        if (ids[i] == road_id) return true;
    }
    return false;
}

static void publish_road_geometry(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "curve_start_x", g.curve_start_x);
    cJSON_AddNumberToObject(root, "curve_length_m", g.curve_length_m);
    cJSON_AddNumberToObject(root, "curve_offset_m", g.curve_offset_m);
    cJSON_AddNumberToObject(root, "lane_width", g.lane_width);
    /* 按当前 ego 所在 road 实时查询可行驶车道数。
     * 旧实现硬编码 lane_count=2，导致 4 车道 toll_plaza / 3 车道 urban 段
     * control_node 的 cruise_lane_y 算式只能算出 ±half_lane（中间两车道），
     * ego 永远到不了 +5.25 / -5.25 外侧车道，看起来像"逆行"。
     * 这里查询失败时回退 2（向后兼容 2 车道场景）。 */
    const RoadGeometrySnapshot snap = infer_road_geometry_snapshot();
    const int lane_count = snap.lane_count;
    const int road_id = snap.road_id;
    const double speed_limit = snap.speed_limit;
    cJSON_AddNumberToObject(root, "lane_count", lane_count);
    cJSON_AddNumberToObject(root, "road_id", road_id);
    cJSON_AddNumberToObject(root, "speed_limit", speed_limit);
    cJSON_AddBoolToObject(root, "speed_camera", road_has_speed_camera(road_id));
    /* 单双向：per-road OpenDRIVE lane_id 推导，确保单向匝道与双向主干道无缝衔接 */
    cJSON_AddNumberToObject(root, "oneway", snap.oneway);
    cJSON_AddBoolToObject(root, "enable_uturn",
                          g.scenario ? (g.scenario->enable_uturn ? 1 : 0) : 1);
    cJSON_AddNumberToObject(root, "upcoming_own_lanes", snap.upcoming_own_lanes);
    cJSON_AddNumberToObject(root, "dist_to_lane_drop_m", snap.dist_to_lane_drop_m);
    /* 停止线（场景 stop_lines）：behavior 据此在停止线前停车让行。
     * 只在场景显式声明时发布，既有场景行为零变化。 */
    if (g.scenario && g.scenario->stop_line_count > 0) {
        cJSON* jsl = cJSON_CreateArray();
        for (int si = 0; si < g.scenario->stop_line_count; ++si) {
            const auto& sl = g.scenario->stop_lines[si];
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", sl.id);
            cJSON_AddNumberToObject(item, "x", sl.x);
            cJSON_AddNumberToObject(item, "y", sl.y);
            cJSON_AddNumberToObject(item, "heading", sl.heading);
            cJSON_AddItemToArray(jsl, item);
        }
        cJSON_AddItemToObject(root, "stop_lines", jsl);
    }
    /* 泊车目标（Milestone M3 开放空间泊车）：透传给 planning_node */
    if (g.scenario && g.scenario->parking_goal.enabled) {
        cJSON* jpg = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpg, "enabled", 1);
        cJSON_AddNumberToObject(jpg, "x", g.scenario->parking_goal.x);
        cJSON_AddNumberToObject(jpg, "y", g.scenario->parking_goal.y);
        cJSON_AddNumberToObject(jpg, "z", g.scenario->parking_goal.z);
        cJSON_AddNumberToObject(jpg, "heading", g.scenario->parking_goal.heading);
        cJSON_AddNumberToObject(jpg, "width", g.scenario->parking_goal.width);
        cJSON_AddNumberToObject(jpg, "length", g.scenario->parking_goal.length);
        cJSON_AddItemToObject(root, "parking_goal", jpg);
    }
    if (g.scenario && g.scenario->park_out.enabled) {
        cJSON* jpo = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpo, "enabled", 1);
        cJSON_AddNumberToObject(jpo, "slot_x", g.scenario->park_out.slot_x);
        cJSON_AddNumberToObject(jpo, "slot_y", g.scenario->park_out.slot_y);
        cJSON_AddNumberToObject(jpo, "slot_z", g.scenario->park_out.slot_z);
        cJSON_AddNumberToObject(jpo, "slot_heading", g.scenario->park_out.slot_heading);
        cJSON_AddNumberToObject(jpo, "exit_x", g.scenario->park_out.exit_x);
        cJSON_AddNumberToObject(jpo, "exit_y", g.scenario->park_out.exit_y);
        cJSON_AddNumberToObject(jpo, "exit_z", g.scenario->park_out.exit_z);
        cJSON_AddNumberToObject(jpo, "exit_heading", g.scenario->park_out.exit_heading);
        cJSON_AddNumberToObject(jpo, "corridor_width", g.scenario->park_out.corridor_width);
        cJSON_AddItemToObject(root, "park_out", jpo);
    }
    if (g.scenario && g.scenario->parking_slot_count > 0) {
        cJSON* jslots = cJSON_CreateArray();
        for (int si = 0; si < g.scenario->parking_slot_count; ++si) {
            const auto& ps = g.scenario->parking_slots[si];
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", ps.id);
            cJSON_AddNumberToObject(item, "x", ps.x);
            cJSON_AddNumberToObject(item, "y", ps.y);
            cJSON_AddNumberToObject(item, "z", ps.z);
            cJSON_AddNumberToObject(item, "heading", ps.heading);
            cJSON_AddNumberToObject(item, "width", ps.width);
            cJSON_AddNumberToObject(item, "length", ps.length);
            cJSON_AddItemToArray(jslots, item);
        }
        cJSON_AddItemToObject(root, "parking_slots", jslots);
    }
    /* 同步到 scene_pub_cfg，供 ego fallback 横向控制（lane_keep_ego_fallback）
     * 和 scene/frame 发布使用，否则它们仍用 init 默认值 2，导致 4 车道场景
     * ego target_y 算错。 */
    g.scene_pub_cfg.lane_count = lane_count;
    char* s = cJSON_PrintUnformatted(root);
    transport_publish(g.transport, TOPIC_ROAD_GEOMETRY,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(root);
    g.last_road_geom_road_id = road_id;
    g.last_road_geom_lane_count = lane_count;
    g.last_road_geom_oneway = snap.oneway;
    g.last_road_geom_upcoming_own_lanes = snap.upcoming_own_lanes;
}

/* D2-05 lane_match 计算（M2 baseline） ────────────────────────
 * 从 (x, y, ego_heading) 推出 5 个 M2 契约字段：
 *   llt_id / llt_s / llt_offset / llt_heading_err_rad / valid
 *
 * 算法：投影 + 全图最近（FR-RT-03 简化版，未上 Temporal ROI Cache）。
 *   1. esmini world_to_frenet 拿 road_id / lane_id / s / offset
 *   2. frenet_to_world 拿车道切线 heading（用几何差分，避开 RM pd.h 污染）
 *   3. ego_heading - lane_heading，wrap 到 [-π, π]
 *
 * llt_id 占位（M2 → M3 step 1）：road_id*1000 + (lane_id+500)，M3 step 2 起
 * flowsim 加载 lanelet::LaneletMap 后换真 Lanelet 全局 ID（D2-03 / D2-05 design §4）。
 *
 * M3 追加 5 字段（spec §6.1 v1.0）：
 *   curvature        — 当前 lane centerline 在 ego_s 处的三点曲率（1/m，带符号：
 *                      + 左转弯 / - 右转弯 / ≈0 直线）；用 ±0.5m 前后两点取样，
 *                      Menger 公式 2·cross / (|a|·|b|·|c|)，共线/重合返回 0
 *   lane_width       — g.roads.lane_width(road, lane, s)（m，0 = 未知）
 *   left_lanelet_id  — 邻 lane（左 = id 更大，OpenDRIVE 约定）合成的 llt_id；
 *                      无左邻返回 0
 *   right_lanelet_id — 邻 lane（右 = id 更小）合成的 llt_id；无右邻返回 0
 *   flags            — ABI 保留位，本期必须置 0（M3 后续 D2-06/D2-07 会定义语义）
 *
 * 失败路径：world_to_frenet/frenet_to_world 任一失败 -> 全部 10 字段归零 + valid=0
 * （通过 lane_match_helpers.h 的 `flowsim_lm_zero_outputs_on_failure` 保证字段
 * 一致性，避免漏写新字段导致 valid=0 时仍有 stale 值）。
 */

/**
 * 求自车相对**指定 lane** 中心线的横向偏移（OpenDRIVE offset 语义：左正）。
 *
 * 用于车道归属迟滞：world_to_frenet 只给"最近车道"的 offset，但迟滞需要知道
 * 自车相对**锁存车道**偏了多少，才能判断是否真的越过了分界。
 *
 * 做法：沿用同一把 esmini position handle（单线程独占，与 road_network 其余
 * 查询一致）设到 (road, lane, s, offset=0) 拿到该 lane 中心的世界坐标，
 * 再和自车位置求横向距离，符号按 lane 中心切线左法向投影。
 *
 * @return true 成功；false 表示 road/lane 不存在或几何退化（调用方须放弃迟滞）
 */
static bool lane_offset_to_lane(int road_id, int lane_id, double s,
                                double x, double y, double* out_offset) {
    if (!out_offset) return false;
    flowsim::WorldPos c0, c1;
    if (!g.roads.frenet_to_world(road_id, lane_id, s, 0.0, c0)) return false;
    /* 取 s+0.5 处一点求切线（与 world_to_frenet 里 h 的求法同源） */
    const double ds = 0.5;
    if (!g.roads.frenet_to_world(road_id, lane_id, s + ds, 0.0, c1)) {
        if (!g.roads.frenet_to_world(road_id, lane_id, s - ds, 0.0, c1)) return false;
    }
    const double tx = c1.x - c0.x;
    const double ty = c1.y - c0.y;
    const double len = std::hypot(tx, ty);
    if (len < 1e-6) return false;
    /* 左法向 n̂ = (-ty, tx)/|t|；offset = (ego - center) · n̂ */
    const double nx = -ty / len;
    const double ny = tx / len;
    *out_offset = (x - c0.x) * nx + (y - c0.y) * ny;
    return true;
}

/**
 * route-aware lane_match：分叉/并行路时，world_to_frenet 的 nearest-road 会
 * 匹配到几何更近的直行路，而 ego 实际按 route 走支路。用 route 的当前 road
 * 和 s，在**该 road** 上重新求 lane_id/offset；仅当 ego 确实在 route 道路
 * 半宽内时才覆盖，避免把正常最近的匹配抢走。
 */
static bool route_aware_lane_match(double x, double y, double z,
                                   int* out_road, int* out_lane,
                                   double* out_s, double* out_offset) {
    if (!out_road || !out_lane || !out_s || !out_offset) return false;
    if (!g.route.ok()) return false;
    double rs = (g.ego_route_s_hint >= 0.0) ? g.ego_route_s_hint
                                            : compute_ego_route_s();
    if (rs < 0.0) return false;
    int rid = -1;
    double sl = 0.0;
    int ridx = 0;
    g.route.locate(rs, rid, sl, ridx);
    if (rid < 0) return false;

    flowsim::WorldPos c0, c1;
    if (!g.roads.frenet_to_world(rid, 0, sl, 0.0, c0)) return false;
    if (!g.roads.frenet_to_world(rid, 0, sl + 0.5, 0.0, c1) &&
        !g.roads.frenet_to_world(rid, 0, sl - 0.5, 0.0, c1)) return false;
    const double tx = c1.x - c0.x;
    const double ty = c1.y - c0.y;
    const double len = std::hypot(tx, ty);
    if (len < 1e-6) return false;
    const double nx = -ty / len;
    const double ny = tx / len;
    const double off_center = (x - c0.x) * nx + (y - c0.y) * ny;

    const int lc = g.roads.drivable_lane_count(rid, sl);
    if (lc <= 0) return false;
    const std::vector<int> ids = g.roads.drivable_lane_ids(rid, sl);
    /* lane 0 是 OpenDRIVE 中心线（width=0）；必须用可行驶 lane 查宽度。 */
    double lw = (!ids.empty()) ? g.roads.lane_width(rid, ids[0], sl) : 0.0;
    if (!(lw > 0.5)) lw = 3.5;
    /* route 道路确实在 ego 附近才接管；否则保留 nearest-road。 */
    if (std::fabs(off_center) > (double)lc * lw * 0.5 + 2.0) return false;
    int best_lane = 0;
    double best_abs = 1e18;
    double best_off = 0.0;
    for (int lid : ids) {
        if (lid == 0) continue;
        flowsim::WorldPos lc0;
        if (!g.roads.frenet_to_world(rid, lid, sl, 0.0, lc0)) continue;
        const double off = (x - lc0.x) * nx + (y - lc0.y) * ny;
        if (std::fabs(off) < best_abs) {
            best_abs = std::fabs(off);
            best_lane = lid;
            best_off = off;
        }
    }
    if (best_lane == 0) return false;
    *out_road = rid;
    *out_lane = best_lane;
    *out_s = sl;
    *out_offset = best_off;
    (void)z;
    return true;
}

static void compute_lane_match(double x, double y, double z, double ego_heading,
                               uint64_t* out_llt_id, double* out_llt_s,
                               double* out_llt_offset, double* out_heading_err,
                               int* out_valid,
                               /* M3 新增 5 字段（spec §6.1 v1.0 顺序） */
                               double* out_curvature,
                               double* out_lane_width,
                               uint64_t* out_left_lanelet_id,
                               uint64_t* out_right_lanelet_id,
                               uint32_t* out_flags,
                               /* 权威匹配帧（route override + 迟滞之后）：
                                * 与 llt_id/llt_offset 同一套 lanelet，供 planning
                                * 判断 lane_match 与 ref_path 是否同一路段参考系 */
                               int* out_match_road_id,
                               int* out_match_lane_id) {
    if (out_match_road_id) *out_match_road_id = -1;
    if (out_match_lane_id) *out_match_lane_id = 0;
    flowsim::FrenetPos fp;
    const bool ok = g.roads_loaded && g.roads.world_to_frenet(x, y, fp, z);
    if (!ok || fp.road_id < 0) {
        /* 丢失匹配：清掉锁存，下次重新采纳硬判据（防止跨 road/掉头后粘在旧 lane） */
        g.lm_held_lane = 0;
        g.lm_held_road = -1;
        flowsim_lm_zero_outputs_on_failure(
            out_llt_id, out_llt_s, out_llt_offset, out_heading_err, out_valid,
            out_curvature, out_lane_width,
            out_left_lanelet_id, out_right_lanelet_id, out_flags);
        return;
    }

    /* route-aware override：nearest-road 在分叉/并行路可能选错路。route 的
     * 当前 road 与 nearest 不同且 ego 在该 road 半宽内时，用 route road 的
     * lane_id/offset 覆盖，避免 lane_match 与 planning 的 ref_path 分属两条路。 */
    bool route_override = false;
    {
        int rr = -1, rl = 0;
        double rs = 0.0, ro = 0.0;
        if (route_aware_lane_match(x, y, z, &rr, &rl, &rs, &ro) &&
            rr != fp.road_id) {
            fp.road_id = rr;
            fp.lane_id = rl;
            fp.s = rs;
            fp.offset = ro;
            route_override = true;
        }
    }

    /* ── 车道归属迟滞（2026-10-22）──
     * world_to_frenet 的 lane_id 是"最近车道中心"的硬判据，自车贴分界时每帧
     * 翻转，llt_offset 随之在 ±半车道宽之间翻转。下游 planning 把 llt_offset
     * 当"相对当前车道中心"直接换算横向参考，于是每次翻转目标阶跃一个车道宽
     * （实测 63 次/45s，超车时车在两车道中心之间锯）。
     * 这里锁存车道归属，只有真越过分界 0.25·lane_width 才改判。 */
    int lane_id = fp.lane_id;
    double lane_off = fp.offset;
    if (route_override) {
        g.lm_held_lane = lane_id;
        g.lm_held_road = fp.road_id;
    } else {
        const int prev = (g.lm_held_road == fp.road_id) ? g.lm_held_lane : 0;
        if (prev != 0 && prev != lane_id) {
            double off_to_held = 0.0;
            if (lane_offset_to_lane(fp.road_id, prev, fp.s, x, y, &off_to_held)) {
                double lw = g.roads.lane_width(fp.road_id, prev, fp.s);
                if (!(lw > 0.5)) lw = 3.5;   /* 未知宽度 → 按标准车道宽判 */
                if (flowsim_lm_hold_lane_id(lane_id, prev, off_to_held, lw) == prev) {
                    lane_id = prev;
                    lane_off = off_to_held;
                }
            }
        }
        g.lm_held_lane = lane_id;
        g.lm_held_road = fp.road_id;
    }

    flowsim::WorldPos wp;
    if (!g.roads.frenet_to_world(fp.road_id, lane_id, fp.s, lane_off, wp)) {
        flowsim_lm_zero_outputs_on_failure(
            out_llt_id, out_llt_s, out_llt_offset, out_heading_err, out_valid,
            out_curvature, out_lane_width,
            out_left_lanelet_id, out_right_lanelet_id, out_flags);
        return;
    }
    double err = ego_heading - wp.h;
    while (err > M_PI)  err -= 2.0 * M_PI;
    while (err < -M_PI) err += 2.0 * M_PI;

    /* M2 / D2-03 Prefer A dual-mode fields */
#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
    if (g.lanelet_map) {
        *out_llt_id = flowsim_lm::real_lanelet_id_at(*g.lanelet_map, x, y);
    } else {
        *out_llt_id = flowsim_lm_synthesize_lanelet_id(fp.road_id, lane_id);
    }
#else
    *out_llt_id = flowsim_lm_synthesize_lanelet_id(fp.road_id, lane_id);
#endif
    *out_llt_s = fp.s;
    *out_llt_offset = lane_off;
    *out_heading_err = err;
    *out_valid = 1;
    if (out_match_road_id) *out_match_road_id = fp.road_id;
    if (out_match_lane_id) *out_match_lane_id = lane_id;

    /* M3 字段 */
    /* curvature：±0.5m centerline 三点采样 → Menger 公式（退化返 0） */
    constexpr double kCurvatureDs = 0.5;
    flowsim::WorldPos p_prev, p_cur, p_next;
    bool have_prev = g.roads.frenet_to_world(fp.road_id, lane_id,
                                             fp.s - kCurvatureDs, 0.0, p_prev);
    bool have_cur  = g.roads.frenet_to_world(fp.road_id, lane_id,
                                             fp.s, 0.0, p_cur);
    bool have_next = g.roads.frenet_to_world(fp.road_id, lane_id,
                                             fp.s + kCurvatureDs, 0.0, p_next);
    if (have_prev && have_cur && have_next) {
        *out_curvature = flowsim_lm_curvature_3pt(
            p_prev.x, p_prev.y, p_cur.x, p_cur.y, p_next.x, p_next.y);
    } else {
        *out_curvature = 0.0;   /* s 越界或 road 退化（<0.5m 长）→ 0 */
    }

    /* lane_width：直接透传 road_network API（0 = 未知；spec §6.1 允许）。
     * 用迟滞后的 lane_id：否则车道宽会跟着硬判据每帧翻。 */
    *out_lane_width = g.roads.lane_width(fp.road_id, lane_id, fp.s);

    /* left/right_lanelet_id：枚举 drivable lane ids，挑 closest-on-side 邻 lane，
     * 合成 llt_id。无邻 → 0。`drivable_lane_ids` 把 esmini RM_GetDrivableLaneIdByIndex
     * 封装在 FlowRoadNetwork 内，flowsim_node.cpp 不直接耦合 esminiRMLib。 */
    const std::vector<int> drivable_ids = g.roads.drivable_lane_ids(fp.road_id, fp.s);
    const int left_lid  = flowsim_lm_pick_adjacent_lane_id(
        lane_id, drivable_ids.data(), (int)drivable_ids.size(), +1);
    const int right_lid = flowsim_lm_pick_adjacent_lane_id(
        lane_id, drivable_ids.data(), (int)drivable_ids.size(), -1);
#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
    if (g.lanelet_map) {
        /* Loaded path: real IDs via findNearest at neighbour centre; never synthesize. */
        auto id_at_lane = [&](int odr_lane) -> uint64_t {
            if (odr_lane == 0) return 0ULL;
            flowsim::WorldPos nwp;
            if (!g.roads.frenet_to_world(fp.road_id, odr_lane, fp.s, 0.0, nwp))
                return 0ULL;
            return flowsim_lm::real_lanelet_id_at(*g.lanelet_map, nwp.x, nwp.y);
        };
        *out_left_lanelet_id  = id_at_lane(left_lid);
        *out_right_lanelet_id = id_at_lane(right_lid);
    } else {
        *out_left_lanelet_id  = (left_lid  != 0)
            ? flowsim_lm_synthesize_lanelet_id(fp.road_id, left_lid)  : 0ULL;
        *out_right_lanelet_id = (right_lid != 0)
            ? flowsim_lm_synthesize_lanelet_id(fp.road_id, right_lid) : 0ULL;
    }
#else
    *out_left_lanelet_id  = (left_lid  != 0)
        ? flowsim_lm_synthesize_lanelet_id(fp.road_id, left_lid)  : 0ULL;
    *out_right_lanelet_id = (right_lid != 0)
        ? flowsim_lm_synthesize_lanelet_id(fp.road_id, right_lid) : 0ULL;
#endif

    /* flags：ABI 保留位，本期必须置 0 */
    *out_flags = 0U;
}

/* ── 车道级定位（诊断/契约）─────────────────────────────────────
 * 每帧用权威解算 world_to_frenet 重新求 ego 的 (road_id, lane_id, s, offset)，
 * 并与 vehicle/state 里那份**生成时刻快照**做对比，把漂移量化进
 * id_mismatch_frames（见 topic_registry.h 的 TOPIC_LOCALIZATION_LANE_MATCH）。
 * 只发布、不改任何控制/规划行为。 */
static void publish_lane_match(void) {
    flowsim::Entity& ego = g.pool[0];
    flowsim::FrenetPos fp;
    const bool ok = g.roads_loaded && g.roads.world_to_frenet(ego.x, ego.y, fp, ego.z);
    if (ok) {
        g.lane_match_frames++;
        if (fp.lane_id != ego.lane_id || fp.road_id != ego.road_id) {
            g.lane_match_id_mismatch++;
        }
    }

    cJSON* j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", ok);
    cJSON_AddNumberToObject(j, "x", ego.x);
    cJSON_AddNumberToObject(j, "y", ego.y);
    if (ok) {
        cJSON_AddNumberToObject(j, "road_id", (double)fp.road_id);
        cJSON_AddNumberToObject(j, "lane_id", (double)fp.lane_id);
        cJSON_AddNumberToObject(j, "s", fp.s);
        cJSON_AddNumberToObject(j, "offset", fp.offset);
    }
    /* vehicle/state 里那份（生成时刻）快照，供对比与漂移统计 */
    cJSON_AddNumberToObject(j, "pub_road_id", (double)ego.road_id);
    cJSON_AddNumberToObject(j, "pub_lane_id", (double)ego.lane_id);
    cJSON_AddNumberToObject(j, "id_mismatch_frames", (double)g.lane_match_id_mismatch);
    cJSON_AddNumberToObject(j, "frames", (double)g.lane_match_frames);

    /* M2 起追加 D2-04/D2-05 契约字段（spec §6.1 v1.0 顺序）。
     * 字段顺序锁定：M2 5 字段在前 → M3 5 字段在后。cJSON_AddNumberToObject 内部
     * 用链表保插入顺序，所以序列化后 print(j) 看到的就是这个顺序。
     *
     *   llt_id, llt_s, llt_offset, llt_heading_err_rad, valid,             ← M2
     *   curvature, lane_width, left_lanelet_id, right_lanelet_id, flags    ← M3
     *
     * ⚠ 不要调整顺序：gate lane_match_schema_check.py 与下游 fusion / planning
     * 都按这个顺序读字段。 */
    uint64_t llt_id = 0;
    double llt_s = 0.0, llt_offset = 0.0, llt_heading_err_rad = 0.0;
    int valid = 0;
    /* M3 新增字段 */
    double curvature = 0.0, lane_width = 0.0;
    uint64_t left_lanelet_id = 0, right_lanelet_id = 0;
    uint32_t flags = 0U;
    int match_road_id = -1, match_lane_id = 0;
    compute_lane_match(ego.x, ego.y, ego.z, ego.heading,
                       &llt_id, &llt_s, &llt_offset,
                       &llt_heading_err_rad, &valid,
                       &curvature, &lane_width,
                       &left_lanelet_id, &right_lanelet_id, &flags,
                       &match_road_id, &match_lane_id);
    cJSON_AddNumberToObject(j, "llt_id", (double)llt_id);
    cJSON_AddNumberToObject(j, "llt_s", llt_s);
    cJSON_AddNumberToObject(j, "llt_offset", llt_offset);
    cJSON_AddNumberToObject(j, "llt_heading_err_rad", llt_heading_err_rad);
    cJSON_AddNumberToObject(j, "valid", (double)valid);
    /* M3 5 字段（顺序见上） */
    cJSON_AddNumberToObject(j, "curvature", curvature);
    cJSON_AddNumberToObject(j, "lane_width", lane_width);
    cJSON_AddNumberToObject(j, "left_lanelet_id", (double)left_lanelet_id);
    cJSON_AddNumberToObject(j, "right_lanelet_id", (double)right_lanelet_id);
    cJSON_AddNumberToObject(j, "flags", (double)flags);
    /* 额外字段（schema 允许 forward-compat 扩展）：llt_id/llt_offset 实际所属
     * 的路段/车道（route override + 迟滞之后）。顶层 road_id/lane_id 是
     * world_to_frenet 原始最近路结果，二者在分叉/接缝可能不同；planning
     * 必须拿这份和 ref_path 对账，否则会跨参考系混用 llt_offset 造成摇摆。 */
    cJSON_AddNumberToObject(j, "match_road_id", (double)match_road_id);
    cJSON_AddNumberToObject(j, "match_lane_id", (double)match_lane_id);


    char* s = cJSON_PrintUnformatted(j);
    transport_publish(g.transport, TOPIC_LOCALIZATION_LANE_MATCH,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(j);
}

static bool should_publish_road_geometry_now(void) {
    if (g.cycle % ROAD_GEOMETRY_REPUBLISH_CYCLES == 0) return true;
    if (!g.roads_loaded) return false;
    const RoadGeometrySnapshot snap = infer_road_geometry_snapshot();
    return snap.road_id != g.last_road_geom_road_id ||
           snap.lane_count != g.last_road_geom_lane_count ||
           snap.oneway != g.last_road_geom_oneway ||
           snap.upcoming_own_lanes != g.last_road_geom_upcoming_own_lanes;
}

/**
 * publish_ref_path — ego route-following 参考路径发布。
 *
 * 背景：control_node Stanley 横向控制原本依赖全局单段 curve_*（curve_start_x/
 * curve_length_m/curve_offset_m）算 cte/heading/kappa，road_network 多 edge 场景
 * 下 curve_* 全零 → 参考线退化为 y=0 直线 → ego 过 fork 后沿直线开进空地。
 * 本函数发布 **route centerline** 前方 N 个参考点（含曲率前馈），让 planning/
 * control 对 d=0 的理解统一为"道路中心线"，而不是当前 ego 车道中心。
 * 旧实现优先用 ego.road_pos.sample_ahead()，它采到的是当前 lane handle 的
 * 中心线；planning 再叠 target_lane_offset 时会出现双重偏移，右转/支路场景下
 * control 只会忠实跟踪一条已经偏到路肩上的坏轨迹。
 *
 * 每 cycle 发布（60Hz），control_node 按需消费。
 * 无 route / esmini 加载失败时发布空数组（control_node 检测到空数组回退 curve_*）。
 */
static void publish_ref_path(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "t_us", (double)clock_now_us());

    cJSON* pts = cJSON_CreateArray();
    bool reverse_route = false;
    int ego_road_id = -1;
    if (g.roads_loaded && g.route.ok()) {
        const flowsim::Entity& ego = g.pool[0];
        /* ego 在 route 上的累计 s：用 compute_ego_route_s 复用 road_pos handle */
        double ego_route_s = compute_ego_route_s();
        if (ego_route_s < 0.0) ego_route_s = 0.0;  /* 不在 route 上时从起点采样 */
        {
            double sl = 0.0;
            int ridx = 0;
            g.route.locate(ego_route_s, ego_road_id, sl, ridx);
            (void)sl; (void)ridx;
        }
        /* 采样 ego 前方 100m、间距 5m（21 个点）；lookahead 远一些保证
         * 控制器在高速段（27m/s）每步 1.35m 也有充足前视距离。 */
        std::vector<flowsim::RefPathPoint> samples;
        int n = 0;
        /* Decide the sampling direction from the ego's actual heading, not only
         * from the U-turn state machine. Commute return starts from a parked
         * pose without a U-turn; u_turn_active stays false, so the old code
         * kept sampling the outbound route eastward while the ego drove west —
         * at the viaduct join the ref path pointed back down the ramp and the
         * ego U-turned in place. heading vs route tangent is the authoritative
         * signal for "traveling against the authored route". */
        reverse_route = (g.u_turn_active != 0);
        /* Commute return latch: after the office parking goal has been held
         * stationary for >0.2s, the mission is on its way home. Without this,
         * the return start (still turning out of the slot) can have a heading
         * within 90° of the outbound route tangent, so the heading check below
         * samples the outbound path and drives east to the lot exit. */
        static bool commute_return_latched = false;
        static uint64_t goal_stopped_since_us = 0;
        if (g.scenario && g.scenario->parking_goal.enabled) {
            const double gx = g.scenario->parking_goal.x;
            const double gy = g.scenario->parking_goal.y;
            const double goal_dist = std::hypot(ego.x - gx, ego.y - gy);
            if (goal_dist < 5.0 && std::fabs(ego.speed) < 0.15) {
                if (goal_stopped_since_us == 0) goal_stopped_since_us = clock_now_us();
                if (clock_now_us() - goal_stopped_since_us > 200000ULL) {
                    commute_return_latched = true;
                }
            } else if (goal_dist > 40.0) {
                goal_stopped_since_us = 0;
                /* Keep the latch for the whole return leg. Clearing it here
                 * made the ref path flip back to outbound mid-return (the
                 * viaduct join then pointed east and the ego U-turned). */
            }
        }
        if (commute_return_latched) reverse_route = true;
        /* At the home park-out slot the ego is perpendicular to the lane and
         * physically reversing; that is not a route-direction reversal. The
         * old startup path published reverse=1 here, so behavior logged
         * "wrong carriageway ... on_return=1" and the planner drove the first
         * seconds as if returning. Keep the outbound route until clear. */
        if (g.scenario && g.scenario->park_out.enabled) {
            const double dx = ego.x - g.scenario->park_out.slot_x;
            const double dy = ego.y - g.scenario->park_out.slot_y;
            if (std::hypot(dx, dy) < 8.0) reverse_route = false;
        }
        if (!reverse_route) {
            double rx = 0.0, ry = 0.0, rh = 0.0;
            if (g.route.sample_pose(g.roads, ego_route_s, rx, ry, rh)) {
                double dh = ego.heading - rh;
                while (dh > M_PI) dh -= 2.0 * M_PI;
                while (dh < -M_PI) dh += 2.0 * M_PI;
                if (std::fabs(dh) > M_PI * 0.5) reverse_route = true;
            }
        }
        /* reverse_route（ego 行进方向 = route_s 递减）时反向采样：
         * ref_path 始终代表「ego 真实行进方向前方的道路」，heading 已翻转 π。
         * 这样 planning/control 无需知道 +x/-x，把 ref_path 当作前方路径自然跟随。 */
        n = g.route.sample_ahead(g.roads, ego_route_s, 100.0, 5.0, samples,
                                 /*reverse=*/reverse_route);
        /* fallback：route 采样失败时再退回当前车道中心线，避免完全断 ref_path。
         * 对向行驶（u_turn_active）时跳过：road_pos.sample_ahead 只能沿 +s 前进采样，
         * 在返程（实际行进方向 = -s）会产出指向车后的坏 ref_path，比空 ref_path 更糟
         * （control 会主动朝错误方向跟）。返程 route 采样失败宁可发空、走 control 的
         * curve_* 兜底。 */
        if (n == 0 && !reverse_route && ego.road_pos.ok()) {
            flowsim::FrenetPos saved_fp;
            bool has_saved = ego.road_pos.frenet(saved_fp);
            flowsim::Entity& ego_mut = g.pool[0];
            n = ego_mut.road_pos.sample_ahead(g.roads, 100.0, 5.0, M_PI, samples);
            if (has_saved) {
                ego_mut.road_pos.relocate(g.roads, saved_fp.road_id,
                                          saved_fp.lane_id, saved_fp.s,
                                          saved_fp.offset);
            }
        }
        for (int i = 0; i < n; ++i) {
            const auto& p = samples[i];
            cJSON* pt = cJSON_CreateObject();
            cJSON_AddNumberToObject(pt, "x", p.x);
            cJSON_AddNumberToObject(pt, "y", p.y);
            cJSON_AddNumberToObject(pt, "h", p.h);
            cJSON_AddNumberToObject(pt, "kappa", p.kappa);
            cJSON_AddNumberToObject(pt, "rs", p.route_s);
            int pt_rid = -1;
            double pt_sl = 0.0;
            int pt_idx = 0;
            g.route.locate(p.route_s, pt_rid, pt_sl, pt_idx);
            (void)pt_idx;
            cJSON_AddNumberToObject(pt, "road_id", pt_rid);
            /* per-point lane topology：route 中心线本身是 lane 0；带
             * lane_count/oneway/lane_width 供 planning 在跨路段/分叉时按点
             * 选择车道模型，而不是继续用上一段的全局 lane_count。 */
            cJSON_AddNumberToObject(pt, "lane_id", 0);
            struct PtTopo { int rid; int lc; int ow; double lw; };
            static PtTopo cache[16];
            static int cache_n = 0;
            static uint64_t cache_stamp = 0;
            if (cache_stamp != g.cycle) { cache_n = 0; cache_stamp = g.cycle; }
            int lc = 0, ow = 0;
            double lw = 0.0;
            if (pt_rid >= 0) {
                bool found = false;
                for (int ci = 0; ci < cache_n; ci++) {
                    if (cache[ci].rid == pt_rid) {
                        lc = cache[ci].lc; ow = cache[ci].ow; lw = cache[ci].lw;
                        found = true; break;
                    }
                }
                if (!found) {
                    lc = g.roads.drivable_lane_count(pt_rid, pt_sl);
                    const std::vector<int> ids = g.roads.drivable_lane_ids(pt_rid, pt_sl);
                    ow = planning_coord::infer_oneway_from_lane_ids(
                             ids.data(), (int)ids.size(), false) ? 1 : 0;
                    /* lane 0 是 OpenDRIVE 参考线（非可行驶车道），RM_GetLaneWidth
                     * 对它返回 0 → 下游 per-point 拓扑校验 lane_width>1 全失败，
                     * behavior 的逐点车道模型永远不生效。用首条可行驶车道 id 查询，
                     * 失败时回退标准 3.5m。 */
                    lw = g.roads.lane_width(pt_rid, ids.empty() ? 0 : ids.front(), pt_sl);
                    if (!(lw > 0.5)) lw = 3.5;
                    if (cache_n < (int)(sizeof(cache) / sizeof(cache[0]))) {
                        cache[cache_n++] = {pt_rid, lc, ow, lw};
                    }
                }
            }
            cJSON_AddNumberToObject(pt, "lane_count", lc);
            cJSON_AddNumberToObject(pt, "oneway", ow);
            cJSON_AddNumberToObject(pt, "lane_width", lw);
            cJSON_AddItemToArray(pts, pt);
        }
    }
    cJSON_AddItemToObject(root, "points", pts);
    /* 权威行进方向信号：u_turn_active 由 flowsim 掉头状态机在 finalize 时置位、
     * 整个返程保持 true（第二次掉头才复位），永不抖动。navigation 消费此标志作为
     * 唯一权威 travel_dir，取代基于 dx/heading 的猜测（掉头/绕圈时会来回翻）。 */
    cJSON_AddBoolToObject(root, "reverse", reverse_route ? 1 : 0);
    cJSON_AddNumberToObject(root, "road_id", ego_road_id);
    /* 路端位置（单一事实源）：route 总长。behavior 的掉头触发用它做固定
     * 参考（替代"采样末点封顶检测"——低速起步时末点位移小会误判封顶，
     * 导致启动即触发掉头逆行，2026-08-03 实测）。 */
    cJSON_AddNumberToObject(root, "road_end_x", g.route.total_length());
    char* s = cJSON_PrintUnformatted(root);
    transport_publish(g.transport, TOPIC_ROAD_REF_PATH,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(root);
}

static const char* tl_phase_str(flowsim::TLPhase ph) {
    switch (ph) {
        case flowsim::TLPhase::Green:  return "green";
        case flowsim::TLPhase::FlashingGreen: return "flashing_green";
        case flowsim::TLPhase::Yellow: return "yellow";
        case flowsim::TLPhase::Red:    return "red";
    }
    return "green";
}

static void publish_traffic_lights() {
    /* 无红绿灯实体则不发布（同 sim_world_node） */
    bool has_tl = false;
    for (int i = 0; i < g.pool.size(); i++) {
        if (g.pool[i].active && g.pool[i].type == flowsim::EntityType::TrafficLight) {
            has_tl = true; break;
        }
    }
    if (!has_tl) return;

    cJSON* root = cJSON_CreateObject();
    cJSON* lights = cJSON_CreateArray();
    for (int i = 0; i < g.pool.size(); i++) {
        const flowsim::Entity& e = g.pool[i];
        if (!e.active || e.type != flowsim::EntityType::TrafficLight) continue;
        cJSON* light = cJSON_CreateObject();
        cJSON_AddNumberToObject(light, "id", e.id);
        /* C-6: 加 scenario_id 字段（场景业务 id，前端用它匹配场景 JSON 的
         * traffic_lights[*].id 做 phase override / choreography beat 定位）。
         * e.id 是 pool 索引（全局唯一但与场景无关），scenario_id 是场景里
         * 写死的业务 id，二者不可混用——前端旧代码用 e.id 反查场景配置会失败。 */
        cJSON_AddNumberToObject(light, "scenario_id", e.scenario_id);
        cJSON_AddNumberToObject(light, "x", e.signal_stop_x);
        /* y = 车道中心世界 y（停止线判定用），非灯杆 3D 位置。
         * 灯杆的 3D y 在 scene/frame entities 中以 "y" 字段发布。
         * 这里复用 e.width 存储初始化时写入的 lane_center_y（见 line 701）。 */
        cJSON_AddNumberToObject(light, "y", e.signal_stop_y);
        cJSON_AddNumberToObject(light, "y_lane", e.signal_stop_y);
        cJSON_AddNumberToObject(light, "lane_offset", e.offset);
        cJSON_AddNumberToObject(light, "approach_heading", e.approach_heading);
        flowsim::TLPhase ph = static_cast<flowsim::TLPhase>(e.phase_state);
        cJSON_AddStringToObject(light, "state", tl_phase_str(ph));
        cJSON_AddNumberToObject(light, "remain_s", e.phase_timer);
        cJSON_AddBoolToObject(light, "has_left_arrow", e.has_left_arrow ? 1 : 0);
        if (e.has_left_arrow) {
            flowsim::TLPhase lph = static_cast<flowsim::TLPhase>(e.left_phase_state);
            cJSON_AddStringToObject(light, "left_state", tl_phase_str(lph));
            cJSON_AddNumberToObject(light, "left_remain_s", e.left_phase_timer);
        }
        cJSON_AddItemToArray(lights, light);
    }
    cJSON_AddItemToObject(root, "lights", lights);
    char* s = cJSON_PrintUnformatted(root);
    transport_publish(g.transport, TOPIC_ROAD_TRAFFIC_LIGHTS,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(root);
}

static void publish_sim_tick(uint64_t sim_time_us) {
    cJSON* tick = cJSON_CreateObject();
    cJSON_AddNumberToObject(tick, "t_us", (double)sim_time_us);
    cJSON_AddNumberToObject(tick, "cycle", g.cycle);
    char* s = cJSON_PrintUnformatted(tick);
    transport_publish(g.transport, TOPIC_SIM_TICK,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(tick);
}

static void publish_sim_collision(const flowsim::Entity& a, const flowsim::Entity& b) {
    cJSON* col = cJSON_CreateObject();
    cJSON_AddNumberToObject(col, "ego_x", a.x);
    cJSON_AddNumberToObject(col, "ego_y", a.y);
    cJSON_AddNumberToObject(col, "ego_heading", a.heading);
    cJSON_AddNumberToObject(col, "ego_speed", a.speed);
    cJSON_AddNumberToObject(col, "obs_id", b.id);
    /* NPC 现场数据：位置/速度/航向，复盘时无需推演 */
    cJSON_AddNumberToObject(col, "obs_x", b.x);
    cJSON_AddNumberToObject(col, "obs_y", b.y);
    cJSON_AddNumberToObject(col, "obs_heading", b.heading);
    cJSON_AddNumberToObject(col, "obs_vx", b.vx);
    cJSON_AddNumberToObject(col, "obs_vy", b.vy);
    cJSON_AddNumberToObject(col, "obs_speed", b.speed);
    cJSON_AddNumberToObject(col, "overlap_x",
        (a.length + b.length) * 0.5 - fabs(a.x - b.x));
    cJSON_AddNumberToObject(col, "overlap_y",
        (a.width + b.width) * 0.5 - fabs(a.y - b.y));
    char* s = cJSON_PrintUnformatted(col);
    transport_publish(g.transport, TOPIC_SIM_COLLISION,
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
    cJSON_Delete(col);
}

/* ── 内置巡航（无 control/cmd 时的 ego 闭环） ─────────────────── */
/* 与 sim_world_node.c 的内置巡航一致：简单 P 控制追 target_speed + 车道保持。 */

static void internal_cruise_control(flowsim::Entity& ego) {
    /* 纵向：P 控制追 target_vx */
    double err = ego.target_vx - ego.speed;
    if (err > 0.1) {
        ego.throttle = 0.5;
        ego.brake = 0.0;
    } else if (err < -0.1) {
        ego.throttle = 0.0;
        ego.brake = 0.3;
    } else {
        ego.throttle = 0.1;
        ego.brake = 0.0;
    }

    /* 横向：车道保持 — 朝 ego 当前所在车道中心。
     * 旧实现硬编码 -0.5*lane_width（2 车道左车道中心），是 2 车道假设。
     * N 车道模型：用 lane_idx_from_y 量化 ego 当前车道 idx，再算该车道中心 y。
     * 单车道路段（如 ramp_curve）回退到道路中心。
     *
     * 2026-07-26 fix：替换旧公式 road_h - heading + y_err*0.05。
     * 运动学模型下heading 在变道中累积偏转角后不自动回正，
     * road_h - heading 在变道结束 heading 未收敛时产生不必要的大 steer。
     * 改用 heading_err*0.3 + lat_err*0.03 降低对 heading 残留的敏感度。 */
    double rc_y = road_center_y(ego.x, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    /* 单向路车道组整体偏在 -y 侧（与 planning/behavior 同源）。
     * 用 road_geometry.h::lane_center_y 的 side_offset 项表达，保证 fallback
     * 车道保持目标与 flowsim 物理车道、planning 目标一致（否则单向路 fallback
     * 会把 ego 保到对称（错误）的车道中心）。 */
    const int  fb_lane_count = g.scene_pub_cfg.lane_count;
    const bool fb_oneway = infer_road_geometry_snapshot().oneway != 0;
    const double fb_side_offset =
        lane_group_side_offset(fb_lane_count, g.lane_width, fb_oneway ? 1 : 0);
    int ego_lane_idx = lane_idx_from_y(ego.y, fb_lane_count, g.lane_width, rc_y, fb_side_offset);
    double target_y = lane_center_y(ego_lane_idx, fb_lane_count, g.lane_width, rc_y, fb_side_offset);
    double y_err = target_y - ego.y;
    double road_h = road_center_heading(ego.x, g.curve_start_x, g.curve_length_m, g.curve_offset_m);
    double heading_err = road_h - ego.heading;
    while (heading_err >  M_PI) heading_err -= 2.0 * M_PI;
    while (heading_err < -M_PI) heading_err += 2.0 * M_PI;
    const double IH_KD_HEADING = 0.3;    /* heading 阻尼系数 */
    const double IH_KP_LAT = 0.03;        /* 横向偏差 P 增益 */
    ego.steer = heading_err * IH_KD_HEADING
              + y_err * IH_KP_LAT;
    if (ego.steer > 0.15) ego.steer = 0.15;
    if (ego.steer < -0.15) ego.steer = -0.15;
}

/* ── 随机泊松动态交通流发生与超距淘汰 ────────────────────────────── */
static void step_poisson_traffic(double dt, double ego_route_s, double sim_time_s) {
    auto ctx = make_traffic_spawner_ctx();
    flowsim::step_poisson_traffic(ctx, dt, ego_route_s, sim_time_s);
}

/* ── 协程主循环 ───────────────────────────────────────────────── */

class FlowSimTask : public CoroutineTask {
public:
    FlowSimTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport) {
        transport_ = transport;
    }

protected:
    Task run() override {
        /* 场景时钟零点 = 世界首 tick，不是 init 时刻。sim_start_us 在
         * init 提交时锚定，但 init→start 之间要等其余节点逐个 init
         * （实测 ~6.7s），这段墙钟被算进 sim_time_s → choreography beat /
         * scenario script time_gte / 红绿灯相位全部提前 ~6.7s 触发
         * （r157_hard_brake 设计 t=8s 前车急刹、实测 sample t≈1.35s 已刹，
         * ego 尚在起步加速段 → 追尾）。首 tick 重锚后场景相对时间与
         * 世界运动同零点。sim 模式下逻辑钟 init 时已置 0 且仅由本节点
         * 推进，sim_start_us=0 不变。 */
        if (!clock_is_sim_mode()) {
            g.sim_start_us = clock_now_us();
        }
        LOG_INFO("flowsim", "FlowCoro flowsim started (60Hz, roads=%s)",
                 g.roads_loaded ? "esmini" : "fallback");

        flowsim::Entity& ego = g.pool[0];

        /* 常驻订阅桥：订阅生命周期=节点，替代 WhenAnyBusAwaitableT
         * （select_for）的反复订阅/退订——该适配器多次循环后消息与超时
         * fire 双失效（2026-07-31 safety/flowsim 均复现永久挂起，
         * control/cmd 断流 → 内置巡航追尾）。桥的回调只覆盖单槽
         * （depth=1 drop_oldest 语义），协程每 tick try_take 取走。 */
        BusQueueBridge cmd_bridge(bus(), {TOPIC_CONTROL_CMD});

        /* use_internal_cruise 是持久状态（不再每 tick 重置）。
         * 之前是每 tick 局部变量 → 无新消息的 tick 上 FSAFE 误触发
         * brake=1.0 → 与控制指令的 throttle 形成"走/停"振荡 → 车速
         * 恒为 0（2026-08-03 事故链）。改为持久状态后：
         *   - 收到指令 → false（用控制值）
         *   - 指令陈旧 >2000ms → true（FSAFE 停车）
         *   - 再次收到指令 → false（恢复正常） */
        bool use_internal_cruise = true;
        bool was_game_control_active = false;
        char game_mode_path[512];
        char game_input_path[512];
        char game_rescue_path[512];
        const bool game_paths_ok =
            game_path(game_mode_path, sizeof(game_mode_path), "game_mode") &&
            game_path(game_input_path, sizeof(game_input_path), "game_input.json") &&
            game_path(game_rescue_path, sizeof(game_rescue_path), "game_rescue");
        uint64_t game_stale_since_wall_us = 0;

        /* lock-step tick 预算（--lockstep-ticks / FLOW_LOCKSTEP_TICKS）：
         * 到达预算后冻结在该 tick（held），不再推进/发布，等待 duration
         * 关停。使同 seed 两次运行的 tick 数/采样数与墙钟无关。 */
        const uint64_t lockstep_tick_budget = []() -> uint64_t {
            const char* env = std::getenv("FLOW_LOCKSTEP_TICKS");
            if (!env || !env[0]) return 0;
            char* end = nullptr;
            unsigned long long v = std::strtoull(env, &end, 10);
            return (end && *end == '\0') ? (uint64_t)v : 0;
        }();
        bool lockstep_held_logged = false;
        /* flowcoro PeriodicSchedule：实时模式 60Hz 绝对网格节拍。
         * 旧自适应 sleep（DT - 本帧工作）每帧把唤醒迟到累积进下一帧
         * 相位（period = DT + lateness，漂移无界累积且 miss 无计数）；
         * 绝对网格 deadline = origin + period*index，迟到不累积，
         * 整拍错过按 Skip 跳过并显式计数（misses/skipped/max_lateness
         * 随 [PERF] 日志打出，deadline miss 不静默）。加速/锁步模式
         * 不按墙钟限速，仍走 100µs 让出调度，不碰网格。 */
        flowcoro::rt::PeriodicSchedule frame_schedule(
            std::chrono::microseconds(FLOWSIM_DT_US),
            flowcoro::rt::MissPolicy::Skip);

        while (!should_stop()) {
            if (lockstep_tick_budget > 0 &&
                clock_get_mode() == CLOCK_MODE_LOCK_STEP &&
                g.cycle >= lockstep_tick_budget) {
                clock_barrier_set_held(true);
                if (!lockstep_held_logged) {
                    LOG_INFO("flowsim",
                             "lock-step tick budget %llu reached at cycle %u "
                             "— holding (no further advance/publish)",
                             (unsigned long long)lockstep_tick_budget,
                             g.cycle);
                    lockstep_held_logged = true;
                }
                co_await sleep_us(50000);
                continue;
            }
            /* 用墙钟单调时间测量帧工作时间——clock_now_us() 在仿真模式下
             * 返回按 50ms/tick 推进的逻辑时间，同一 tick 内 clock_advance_us
             * 后 t_frame_us 恒为 50000 → sleep 恒为 0 → 节点以 3000+Hz
             * 空转，消息总线被淹没（2026-08-03 根因）。
             * clock_now_monotonic_wall_us() 始终返回真实 CLOCK_MONOTONIC，
             * 不受仿真时钟污染。 */
            uint64_t t_start = clock_now_monotonic_wall_us();

            /* 每 tick：桥取最新控制指令（若有）并解析到 atomics。
             * 固定 50ms 周期（sleep_us），不再依赖消息唤醒——即使
             * 消息迟到/丢失，主循环仍以 60Hz 稳定推进。
             * 解析成功即置 use_internal_cruise=false（直接路径，不依赖
             * 陈旧检查——仿真时钟同 tick 内 now==last）。 */
            bool game_control_requested =
                game_paths_ok && access(game_mode_path, F_OK) == 0;
            {
                Message take_msg;
                if (cmd_bridge.try_take(TOPIC_CONTROL_CMD, &take_msg) &&
                    take_msg.data_size > 0 && !game_control_requested) {
                    /* 二进制 ControlCmd 路径 */
                    ControlCmd bin;
                    if (ControlCmd_deserialize(&bin,
                            (const uint8_t*)take_msg.data, take_msg.data_size) == 0) {
                        use_internal_cruise = false;
                        g.ego_throttle.store(bin.throttle, std::memory_order_relaxed);
                        g.ego_brake.store(bin.brake, std::memory_order_relaxed);
                        g.ego_steer.store(bin.steering, std::memory_order_relaxed);
                        g.ego_turn_signal.store(bin.turn_signal, std::memory_order_relaxed);
                        g.ego_hazard.store(bin.hazard, std::memory_order_relaxed);
                        g.ego_gear.store(bin.gear, std::memory_order_relaxed);
                        g.last_control_cmd_us.store(clock_now_us(),
                            std::memory_order_relaxed);
                    } else {
                        /* JSON fallback */
                        cJSON* root = cJSON_Parse((const char*)take_msg.data);
                        if (root) {
                            use_internal_cruise = false;
                            cJSON* j;
                            if ((j = cJSON_GetObjectItemCaseSensitive(root, "throttle"))
                                && cJSON_IsNumber(j))
                                g.ego_throttle.store(j->valuedouble,
                                    std::memory_order_relaxed);
                            if ((j = cJSON_GetObjectItemCaseSensitive(root, "brake"))
                                && cJSON_IsNumber(j))
                                g.ego_brake.store(j->valuedouble,
                                    std::memory_order_relaxed);
                            if ((j = cJSON_GetObjectItemCaseSensitive(root, "steer"))
                                && cJSON_IsNumber(j))
                                g.ego_steer.store(j->valuedouble,
                                    std::memory_order_relaxed);
                            cJSON_Delete(root);
                            g.last_control_cmd_us.store(clock_now_us(),
                                std::memory_order_relaxed);
                        } else {
                            /* 两种解析路径都失败 → 诊断日志 */
                            if (g.cycle % 300 == 0) {
                                LOG_WARN("flowsim",
                                         "[DESER_FAIL] control/cmd msg %uB "
                                         "neither binary nor JSON — "
                                         "first 16B: %02x%02x%02x%02x %02x%02x%02x%02x "
                                         "%02x%02x%02x%02x %02x%02x%02x%02x",
                                         (unsigned)take_msg.data_size,
                                         take_msg.data_size > 0 ? (unsigned)take_msg.data[0] : 0,
                                         take_msg.data_size > 1 ? (unsigned)take_msg.data[1] : 0,
                                         take_msg.data_size > 2 ? (unsigned)take_msg.data[2] : 0,
                                         take_msg.data_size > 3 ? (unsigned)take_msg.data[3] : 0,
                                         take_msg.data_size > 4 ? (unsigned)take_msg.data[4] : 0,
                                         take_msg.data_size > 5 ? (unsigned)take_msg.data[5] : 0,
                                         take_msg.data_size > 6 ? (unsigned)take_msg.data[6] : 0,
                                         take_msg.data_size > 7 ? (unsigned)take_msg.data[7] : 0,
                                         take_msg.data_size > 8 ? (unsigned)take_msg.data[8] : 0,
                                         take_msg.data_size > 9 ? (unsigned)take_msg.data[9] : 0,
                                         take_msg.data_size > 10 ? (unsigned)take_msg.data[10] : 0,
                                         take_msg.data_size > 11 ? (unsigned)take_msg.data[11] : 0,
                                         take_msg.data_size > 12 ? (unsigned)take_msg.data[12] : 0,
                                         take_msg.data_size > 13 ? (unsigned)take_msg.data[13] : 0,
                                         take_msg.data_size > 14 ? (unsigned)take_msg.data[14] : 0,
                                         take_msg.data_size > 15 ? (unsigned)take_msg.data[15] : 0);
                            }
                        }
                    }
                }
            }

            /* 持久状态切换：无近期控制指令 → 切回内置巡航/FSAFE */
            if (!use_internal_cruise) {
                uint64_t now = clock_now_us();
                uint64_t last = g.last_control_cmd_us.load(
                    std::memory_order_relaxed);
                if (last == 0 || (now > last &&
                    now - last >= CONTROL_STALE_TIMEOUT_US)) {
                    use_internal_cruise = true;
                }
            }

            /* 桥自愈：仅当回调真正停滞（200 cycle 内 cb_count 零增长）
             * 才重建订阅。原逻辑无条件重连 → 重置 cb/take 计数器 →
             * 重连窗口内消息丢失 → FSAFE 立即触发 → 车速恒为 0
             * （2026-08-03 事故链：cb=4→reconnect→cb=0→FSAFE→cb=5
             * →reconnect→cb=0... 无限循环）。
             *
             * 修复：跟踪上一检查点的 cb_count，仅当它未增长（桥回调
             * 确实停滞）时才重连。重连后重置 last_control_cmd_us 给
             * 新订阅 2s 窗口期，避免立即 FSAFE。 */
            {
                /* 桥自愈检查：状态用 g 字段（reset_runtime_state 场景切换清零），
                 * 旧实现是函数内 static —— 跨场景残留 + 与 g 字段双份状态
                 * （2026-08 修复）。 */
                if (g.cycle % 600 == 0) {
                    uint64_t last = g.last_control_cmd_us.load(std::memory_order_relaxed);
                    uint64_t now  = clock_now_us();
                    uint64_t cur_cb = cmd_bridge.cb_count;
                    bool cb_stalled = (cur_cb == g.bridge_prev_cb_count &&
                                       g.bridge_last_cb_check > 0);
                    g.bridge_prev_cb_count = cur_cb;
                    g.bridge_last_cb_check = now;

                    if (last > 0 && now > last &&
                        now - last >= CONTROL_STALE_TIMEOUT_US &&
                        use_internal_cruise && cb_stalled) {
                        /* 重连防抖：距上次重连 <10s 不再重连。
                         * 旧实现无防抖：短暂卡顿（2s 断流后恢复）在 10s 检查点
                         * 若 cb 恰好未增长 → 误判停滞 → reconnect → 重连本身
                         * 造成短暂断流 → 下一轮又满足 → 反复重连放大控制断流
                         * （2026-08 事故链 cb=4→reconnect→cb=0→FSAFE 循环）。 */
                        if (g.bridge_last_reconnect_us == 0 ||
                            now - g.bridge_last_reconnect_us >= 10000000ULL) {
                            cmd_bridge.reconnect();
                            g.bridge_last_reconnect_us = now;
                            /* 重连后重置时间戳：给新订阅 CONTROL_STALE_TIMEOUT_US
                             * 窗口期建立连接，避免重连后立即 FSAFE。 */
                            g.last_control_cmd_us.store(now, std::memory_order_relaxed);
                            LOG_WARN("flowsim",
                                     "[BRIDGE_RECONNECT] cb stalled %llu→%llu over %.0fms — "
                                     "resubscribed, reset timer (debounced 10s)",
                                     (unsigned long long)g.bridge_prev_cb_count,
                                     (unsigned long long)cur_cb,
                                     (double)(now - last) / 1000.0);
                        }
                    }
                }
            }

            /* ── 游戏模式（demo.sh --game）：玩家键盘操控 ──
             * /tmp/game_mode 存在 = 游戏模式：主循环从 /tmp/game_input.json
             * 读 {throttle, brake, steer, turn_signal, hazard, low_beam}
             * （flowmond POST /api/game/control
             * 写入，浏览器键盘 → HTTP）当控制指令，绕过 control_node。
             * 同时刷新 last_control_cmd_us 避免 FSAFE 误触发。 */
            if ((g.cycle % 30u) == 0u) {
                char environment_path[512];
                FILE* ef = game_path(environment_path, sizeof(environment_path),
                                      "flow_environment.json")
                               ? fopen(environment_path, "r") : nullptr;
                if (ef) {
                    char ebuf[512] = {0};
                    size_t en = fread(ebuf, 1, sizeof(ebuf) - 1, ef);
                    fclose(ef);
                    cJSON* ej = en > 0 ? cJSON_Parse(ebuf) : nullptr;
                    if (ej) {
                        cJSON* jl = cJSON_GetObjectItemCaseSensitive(ej, "lighting");
                        cJSON* jw = cJSON_GetObjectItemCaseSensitive(ej, "weather");
                        cJSON* jv = cJSON_GetObjectItemCaseSensitive(ej, "visibility_m");
                        if (cJSON_IsString(jl)) {
                            if (strcmp(jl->valuestring, "night") == 0)
                                g.scene_pub_cfg.lighting = SCENARIO_LIGHT_NIGHT;
                            else if (strcmp(jl->valuestring, "dusk") == 0 ||
                                     strcmp(jl->valuestring, "dawn") == 0)
                                g.scene_pub_cfg.lighting = SCENARIO_LIGHT_DUSK;
                            else
                                g.scene_pub_cfg.lighting = SCENARIO_LIGHT_DAY;
                        }
                        if (cJSON_IsString(jw)) g.scene_pub_cfg.weather = jw->valuestring;
                        if (cJSON_IsNumber(jv)) g.scene_pub_cfg.visibility_m = jv->valuedouble;
                        cJSON_Delete(ej);
                    }
                }
            }
            bool game_control_active = game_control_requested;
            if (was_game_control_active && !game_control_active) {
                g.last_control_cmd_us.store(0, std::memory_order_relaxed);
                use_internal_cruise = true;
                g.ego_turn_signal.store(0, std::memory_order_relaxed);
                g.ego_hazard.store(false, std::memory_order_relaxed);
                g.ego_low_beam.store(false, std::memory_order_relaxed);
            }
            was_game_control_active = game_control_active;
            if (game_control_active) {
                bool fresh_game_input = false;
                FILE* gf = fopen(game_input_path, "r");
                if (gf) {
                    char gbuf[512] = {0};
                    size_t gn = fread(gbuf, 1, sizeof(gbuf) - 1, gf);
                    fclose(gf);
                    if (gn > 0) {
                        cJSON* gj = cJSON_Parse(gbuf);
                        if (gj) {
                            cJSON* gjt = cJSON_GetObjectItemCaseSensitive(gj, "throttle");
                            cJSON* gjb = cJSON_GetObjectItemCaseSensitive(gj, "brake");
                            cJSON* gjs = cJSON_GetObjectItemCaseSensitive(gj, "steer");
                            cJSON* gjts = cJSON_GetObjectItemCaseSensitive(gj, "turn_signal");
                            cJSON* gjh = cJSON_GetObjectItemCaseSensitive(gj, "hazard");
                            cJSON* gjl = cJSON_GetObjectItemCaseSensitive(gj, "low_beam");
                            cJSON* gjw = cJSON_GetObjectItemCaseSensitive(gj, "wall_us");
                            uint64_t now_wall = clock_now_monotonic_wall_us();
                            fresh_game_input = cJSON_IsNumber(gjw) &&
                                gjw->valuedouble > 0.0 &&
                                now_wall >= (uint64_t)gjw->valuedouble &&
                                now_wall - (uint64_t)gjw->valuedouble <= 300000ULL;
                            if (fresh_game_input && cJSON_IsNumber(gjs)) {
                                double st = gjs->valuedouble;
                                if (st >  0.6) st =  0.6;
                                if (st < -0.6) st = -0.6;
                                g.ego_steer.store(st, std::memory_order_relaxed);
                            }
                            if (fresh_game_input && cJSON_IsNumber(gjt)) {
                                double th = gjt->valuedouble;
                                if (th >  1.0) th = 1.0;
                                if (th < -1.0) th = -1.0;   // 负值 = 倒车驱动
                                g.ego_throttle.store(th, std::memory_order_relaxed);
                            }
                            if (fresh_game_input && cJSON_IsNumber(gjb)) {
                                double br = gjb->valuedouble;
                                if (br >  1.0) br = 1.0;
                                if (br <  0.0) br = 0.0;
                                g.ego_brake.store(br, std::memory_order_relaxed);
                            }
                            if (fresh_game_input && cJSON_IsNumber(gjts)) {
                                int ts = (int)gjts->valuedouble;
                                if (ts < 0) ts = 0;
                                if (ts > 2) ts = 2;
                                g.ego_turn_signal.store((uint8_t)ts,
                                    std::memory_order_relaxed);
                            }
                            if (fresh_game_input && cJSON_IsBool(gjh)) {
                                g.ego_hazard.store(cJSON_IsTrue(gjh),
                                    std::memory_order_relaxed);
                            }
                            if (fresh_game_input && cJSON_IsBool(gjl)) {
                                g.ego_low_beam.store(cJSON_IsTrue(gjl),
                                    std::memory_order_relaxed);
                            }
                            cJSON_Delete(gj);
                        }
                    }
                }
                if (!fresh_game_input) {
                    g.ego_throttle.store(0.0, std::memory_order_relaxed);
                    g.ego_brake.store(0.0, std::memory_order_relaxed);
                    g.ego_steer.store(0.0, std::memory_order_relaxed);
                }
                if (!fresh_game_input) {
                    uint64_t now_wall = clock_now_monotonic_wall_us();
                    if (game_stale_since_wall_us == 0) game_stale_since_wall_us = now_wall;
                    if (now_wall - game_stale_since_wall_us >= 1000000ULL) {
                        unlink(game_mode_path);
                        unlink(game_input_path);
                        game_control_active = false;
                        game_control_requested = false;
                        was_game_control_active = false;
                        use_internal_cruise = true;
                        g.last_control_cmd_us.store(0, std::memory_order_relaxed);
                        g.ego_turn_signal.store(0, std::memory_order_relaxed);
                        g.ego_hazard.store(false, std::memory_order_relaxed);
                        g.ego_low_beam.store(false, std::memory_order_relaxed);
                        LOG_WARN("flowsim",
                                 "[GAME_LEASE_EXPIRED] no browser input for 1s — "
                                 "automatic control restored");
                    }
                } else {
                    game_stale_since_wall_us = 0;
                }
                if (game_control_active) {
                    g.last_control_cmd_us.store(clock_now_us(), std::memory_order_relaxed);
                    use_internal_cruise = false;
                }
            } else {
                game_stale_since_wall_us = 0;
            }
            if (game_control_active && remove(game_rescue_path) == 0) {
                flowsim::FrenetPos fp;
                if (g.roads_loaded && g.roads.world_to_frenet(ego.x, ego.y, fp, ego.z)) {
                    flowsim::WorldPos wp;
                    if (g.roads.frenet_to_world(fp.road_id, fp.lane_id, fp.s, 0.0, wp) &&
                        ego.road_pos.relocate(g.roads, fp.road_id, fp.lane_id, fp.s, 0.0)) {
                        ego.x = wp.x;
                        ego.y = wp.y;
                        ego.z = wp.z;
                        ego.heading = wp.h;
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
                        if (strcmp(g.physics_model, "jolt3d") == 0 && g.physics_world.ready()) {
                            g.physics_world.set_vehicle_pose(0, ego.x, ego.y, ego.z, ego.heading, 0.0);
                        }
#endif
                        ego.road_id = fp.road_id;
                        ego.lane_id = fp.lane_id;
                        ego.s = fp.s;
                        ego.offset = flowsim::offset_from_lane_internal(
                            g.roads, fp.road_id, fp.lane_id, fp.s, 0.0);
                        ego.speed = 0.0;
                        ego.vx = 0.0;
                        ego.vy = 0.0;
                        ego.v_x_body = 0.0;
                        ego.v_y_body = 0.0;
                        ego.yaw_rate = 0.0;
                        ego.steer = 0.0;
                        ego.throttle = 0.0;
                        ego.brake = 0.0;
                        g.ego_throttle.store(0.0, std::memory_order_relaxed);
                        g.ego_brake.store(0.0, std::memory_order_relaxed);
                        g.ego_steer.store(0.0, std::memory_order_relaxed);
                        g.prev_steer = 0.0;
                        g.off_rails = false;
                        ego.steer_override = false;
                        LOG_INFO("flowsim",
                                 "[GAME_RESCUE] relocated to road=%d lane=%d s=%.1f",
                                 fp.road_id, fp.lane_id, fp.s);
                    } else {
                        LOG_WARN("flowsim", "[GAME_RESCUE] nearest lane relocation failed");
                    }
                } else {
                    LOG_WARN("flowsim", "[GAME_RESCUE] no nearby drivable lane");
                }
            }

            /* ── Step 1: ego 动力学 ──
             * 失效安全：控制指令陈旧（断流 >2000ms）时停车而非内置巡航——
             * 内置巡航用油门维持速度，会把"失去控制"伪装成"正常巡航"，
             * 15.1 直冲前车追尾（2026-07-31 事故链：select_for/transport
             * 回调在 control/cmd 高频下间歇断流，三通道全断 30s+）。
             * Apollo 原则：控制丢失 → 减速停车，不允许继续前进。
             * 超时从 500ms 提升到 2000ms：高负载下消息总线 ~34% 丢包率，
             * 500ms 过于激进导致 FSAFE 误触发（2026-08-03 事故链）。 */
            if (use_internal_cruise) {
                uint64_t last = g.last_control_cmd_us.load(std::memory_order_relaxed);
                uint64_t now  = clock_now_us();
                if (last == 0) {
                    /* 冷启动：从未收到控制指令 → 保持静止 */
                    ego.throttle = 0.0;
                    ego.brake    = 1.0;
                    ego.steer    = 0.0;
                    ego.speed = 0.0;
                    ego.vx = 0.0;
                    ego.vy = 0.0;
                } else if (now > last &&
                    now - last >= CONTROL_STALE_TIMEOUT_US) {
                    /* 曾收到过控制指令但已陈旧 → 失效安全停车 */
                    ego.throttle = 0.0;
                    ego.brake    = 1.0;
                    ego.steer    = 0.0;
                    if (g.cycle % 300 == 0) {
                        LOG_WARN("flowsim",
                                 "[FSAFE] control cmd stale %.0fms — fail-safe stop "
                                 "(was cruise fallback: throttle ramp)",
                                 (double)(now - last) / 1000.0);
                    }
                } else {
                    /* 短暂间隙（<500ms）→ 不应到达（持久状态保证） */
                    internal_cruise_control(ego);
                }
            } else {
                ego.throttle = g.ego_throttle.load(std::memory_order_relaxed);
                ego.brake    = g.ego_brake.load(std::memory_order_relaxed);
                ego.steer    = g.ego_steer.load(std::memory_order_relaxed);
            }
            /* 灯光指令：从 ControlCmd 决策下发（意图先行），非 steer 反推。
             * 遵循 ADAS 智驾域与 BCM 车身域职责边界：ADAS 仅操作转向灯/双闪，
             * 绝不得清空或覆盖 BCM 负责的近光大灯/示廓灯/雾灯。 */
            {
                uint8_t ts = g.ego_turn_signal.load(std::memory_order_relaxed);
                bool    hz = g.ego_hazard.load(std::memory_order_relaxed);
                ego.lights.clear_turn();
                if (ts == 1)      ego.lights.set_turn_left(true);
                else if (ts == 2) ego.lights.set_turn_right(true);
                if (hz)           ego.lights.set_hazard(true);
            }
            /* ── off-rails 机动模式进入判定 ──
             * control 巡航钳位上限 0.16rad，只有掉头/倒车轨迹会命令 |steer|>0.28。
             * 进入后 ego.steer_override=true 放开物理层满舵限幅（0.25→0.60），
             * 且下方 Frenet 轨道位置覆盖整体跳过（见 off_rails 声明处注释）。 */
            {
                int8_t gear = g.ego_gear.load(std::memory_order_relaxed);
                if (!g.off_rails &&
                    (std::fabs(ego.steer) > 0.28 || gear == GEAR_REVERSE)) {
                    g.off_rails = true;
                    LOG_WARN("flowsim", "[OFFRAILS] enter: steer=%.3f gear=%d x=%.1f y=%.2f h=%.2f v=%.1f",
                             ego.steer, (int)gear, ego.x, ego.y, ego.heading, ego.speed);
                }
                ego.steer_override = g.off_rails;
            }
            /* EPS 转向执行器低通滤波：模拟电动助力转向惯性。
             * 倒车/机动（off-rails）时绕过此滤波器：掉头需要满舵迅速到位，
             * physics.cpp 的 update_steer 提供执行器层滤波（τ=0.15s）已是足够约束。 */
            {
                int8_t gear = g.ego_gear.load(std::memory_order_relaxed);
                if (gear != GEAR_REVERSE && !g.off_rails) {
                    /* prev_steer 用 g 结构（reset_runtime_state 场景切换清零），
                     * 不再用函数内 static —— 旧实现跨场景残留上一场景的 steer
                     * 滤波状态，重进场景首帧转向被旧值污染（2026-08 修复）。 */
                    const double eps_alpha = 0.4;  /* 滤波系数：0-1，越小滤波越强 */
                    double raw = ego.steer;
                    ego.steer = eps_alpha * raw + (1.0 - eps_alpha) * g.prev_steer;
                    g.prev_steer = ego.steer;
                }
            }
            /* 局部摩擦区与坡度更新（Milestone M4） */
            {
                double mu = 1.0;
                if (g.scenario && g.scenario->friction_zone_count > 0) {
                    for (int k = 0; k < g.scenario->friction_zone_count; ++k) {
                        const auto& fz = g.scenario->friction_zones[k];
                        if (ego.x >= fz.x_min && ego.x <= fz.x_max &&
                            ego.y >= fz.y_min && ego.y <= fz.y_max) {
                            mu = fz.mu_scale;
                            break;
                        }
                    }
                }
                ego.surface_mu_scale = mu;

                double grade = 0.0;
                if (g.roads_loaded && ego.road_id >= 0) {
                    flowsim::WorldPos wp_a, wp_b;
                    double ds = 1.0;
                    if (g.roads.frenet_to_world(ego.road_id, ego.lane_id, ego.s + ds, ego.offset, wp_a) &&
                        g.roads.frenet_to_world(ego.road_id, ego.lane_id, ego.s - ds, ego.offset, wp_b)) {
                        double dz = wp_a.z - wp_b.z;
                        if (std::fabs(dz) > 1e-4) {
                            grade = std::atan2(dz, 2.0 * ds);
                        }
                    }
                }
                ego.road_grade = grade;
            }

#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
            const bool use_jolt3d =
                (strcmp(g.physics_model, "jolt3d") == 0) && g.physics_world.ready();
#else
            const bool use_jolt3d = false;
#endif
            if (use_jolt3d) {
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
                for (size_t gi = 0; gi < g.gate_physics_handles.size(); ++gi) {
                    int pool_idx = g.gate_entity_indices[gi];
                    if (pool_idx >= 0 && pool_idx < g.pool.size()) {
                        const flowsim::Entity& ge = g.pool[pool_idx];
                        bool open = (!ge.active || ge.phase_state == 2 || ge.phase_timer >= 0.85);
                        g.physics_world.set_gate_open(g.gate_physics_handles[gi], open);
                    }
                }
                const double steer_limit = ego.steer_override ? 0.60 : 0.25;
                const double steer_cmd = std::clamp(ego.steer, -steer_limit, steer_limit);
                const int raw_gear = g.ego_gear.load(std::memory_order_relaxed);
                const bool reversing = (raw_gear == GEAR_REVERSE) || (ego.throttle < -0.01);
                const int gear_sign = reversing ? -1 : 1;
                const double throttle_mag =
                    reversing ? std::fabs(ego.throttle) : std::max(0.0, ego.throttle);
                g.physics_world.set_vehicle_input(
                    0, throttle_mag, ego.brake, steer_cmd, gear_sign, ego.surface_mu_scale);
                g.physics_world.step(FLOWSIM_DT_SEC);
                g.physics_world.sync_entity_from_vehicle(0, ego);
#endif
            } else if (strcmp(g.physics_model, "dynamic") == 0) {
                flowsim::step_bicycle_dynamic(ego, FLOWSIM_DT_SEC,
                                              ego.throttle, ego.brake, ego.steer);
            } else if (strcmp(g.physics_model, "pacejka") == 0) {
                flowsim::step_bicycle_dynamic_pacejka(ego, FLOWSIM_DT_SEC,
                                                      ego.throttle, ego.brake, ego.steer);
            } else {
                flowsim::step_bicycle(ego, FLOWSIM_DT_SEC,
                                      ego.throttle, ego.brake, ego.steer);
            }
            /* 掉头对向车道标志（2026-08-15 OSM 修复）：与「route 切线航向」比较，
             * 不再与世界 x 轴或 nearest-road 切线比较。两个旧判据在 OSM 路网都
             * 会误判：世界轴向假定道路东西向（南/北向道路 |h|≈π/2 逐帧翻转）；
             * nearest-road 在平行对向车道洞/路口区跳变（ego 在东洞、切线取西洞
             * → 差 176° → 误判返程）。route 是唯一权威行进路径，其切线即 ego
             * 应行驶方向：返程 = 车头与 route 切线对折角 >90°。
             * 直道 U-turn 场景 route 沿道路，判据行为不变。 */
            if (!g.off_rails) {
                double ref_h = 0.0;
                bool   have_ref = false;
                int    ref_rid = -1;
                double ref_sl = -1.0;
                double ref_rs = -1.0;
                if (g.route.ok() && g.roads_loaded) {
                    double rs = compute_ego_route_s();
                    if (rs >= 0.0) {
                        /* 统一走 sample_pose：虚拟 fillet 段 locate 返回 rid=-1，
                         * 直接 frenet_to_world 必失败 → 回退 nearest-road 拿到
                         * 对向/叉路切线 → dh≈180° 误置 u_turn_active → ref_path
                         * 反向 → 车在路口掉头逆行（陆家嘴 2026-08-15 实测）。
                         * sample_pose 对虚拟段插值折线，切线恒为行进方向。 */
                        flowsim::WorldPos rwp;
                        if (g.route.sample_pose(g.roads, rs, rwp.x, rwp.y, rwp.h)) {
                            ref_h = rwp.h;
                            have_ref = true;
                            ref_rs = rs;
                            /* 翻转观测：投影点世界坐标与 ego 实际位置对比，
                             * 可区分"投影跳变"与"切线异常" */
                            if (std::fabs(rwp.h - ego.heading) > M_PI * 0.45) {
                                int rid = 0, ridx = -1; double sl = 0.0;
                                g.route.locate(rs, rid, sl, ridx);
                                ref_rid = rid; ref_sl = sl;
                                LOG_WARN("flowsim", "[REFH_DBG] rid=%d sl=%.1f → world(%.2f,%.2f) h=%.1f° | ego(%.2f,%.2f) h=%.1f° | rs=%.1f",
                                         rid, sl, rwp.x, rwp.y, rwp.h * 180.0 / M_PI,
                                         ego.x, ego.y, ego.heading * 180.0 / M_PI, rs);
                            }
                        }
                    }
                }
                if (!have_ref && ego.road_pos.ok()) {
                    flowsim::WorldPos rwp;
                    if (ego.road_pos.world(rwp)) {
                        ref_h = rwp.h;
                        have_ref = true;
                    }
                }
                if (have_ref) {
                    double dh = ego.heading - ref_h;
                    while (dh >  M_PI) dh -= 2.0 * M_PI;
                    while (dh < -M_PI) dh += 2.0 * M_PI;
                    /* 迟滞翻转：>100° 置位、<80° 清除（之间保持）。直角路口
                     * 转弯 dh 实测可到 ±90°，无迟滞时阈值附近逐帧抖动
                     * （陆家嘴 84° 弯实测 rs 投影失败期 dh=±90° 振荡）。 */
                    double adh = std::fabs(dh);
                    bool new_flag = g.u_turn_active ? (adh > M_PI * 80.0 / 180.0)
                                                    : (adh > M_PI * 100.0 / 180.0);
                    if (new_flag != g.u_turn_active) {
                        LOG_INFO("flowsim", "[UTURN_FLAG] %d→%d dh=%.1f° ego_h=%.1f° ref_h=%.1f° rs=%.1f rid=%d sl=%.1f ego(%.1f,%.1f)",
                                 (int)g.u_turn_active, (int)new_flag,
                                 dh * 180.0 / M_PI, ego.heading * 180.0 / M_PI,
                                 ref_h * 180.0 / M_PI, ref_rs, ref_rid, ref_sl, ego.x, ego.y);
                    }
                    g.u_turn_active = new_flag;
                }
            }

            /* Phase 2: ego 用 road_pos 推进纵向 + set_offset 做横向变道。
             *
             * 两个模式都自由积分 heading（不做道路切线重置）：
             *   运动学模式由 step_bicycle 的自行车模型积分 heading，稳定性来自
             *     sin(dh) 负反馈闭环 + control 的 cte_term/heading_term/低通/死区
             *     （旧版曾每帧重置到道路切线，已改为不重置，见下方 is_dynamic
             *     分支只做归一化）；
             *   动力学模式由 step_bicycle_dynamic 的轮胎侧偏力积分自主演化 heading。
             *
             * 横向位移由 delta_lat 独立控制（与 heading 解耦）：
             *   delta_lat = speed * dt * tan(steer) * gain
             *   gain=1.0：tan(0.05) * 12 * 0.05 = 0.030 m/帧
             *   直路巡航时 steer≈0.02 → delta_lat≈0.012 m/帧 → 过冲可控
             *   变道 steer≈0.10 → delta_lat≈0.060 m/帧 → ~3.5s 完成车道变换 */
            bool is_dynamic = (strcmp(g.physics_model, "dynamic") == 0);
            if (g.off_rails) {
                /* ── off-rails：机动期（掉头/倒车）自行车模型是位姿唯一权威 ──
                 * 不做任何轨道位置覆盖（轨道覆盖 = 纯沿车头平移，丢掉
                 * step_bicycle 的 half_wb·yaw_rate 旋转项 → 车绕自身中心
                 * 原地旋转、"屁股横扫"）。每帧只把物理真值投影回 Frenet：
                 *   1. 遥测字段回写（road_id/lane_id/s/offset + u_turn_active）
                 *   2. relocate 让 handle 跟随（不回写 ego.x/y/heading）
                 *   3. 退出判定：转向需求消失 且 车头与车道方向对折角 <20° */
                bool exit_ok = false;
                /* 退出残差观测（迭代返程对齐用）：退出瞬间车头与车道方向的对折角
                 * 和到车道中心的横向偏移。残差大 = 掉头结束位姿差 → 之后 on-rails
                 * 段要靠 slew 原地转车身对齐（"屁股横扫"），或位置被 relocate 钉
                 * 回车道时产生横向跳变。 */
                double exit_fold_deg = 1e9;
                double exit_lat_m    = 1e9;
                if (g.roads_loaded) {
                    flowsim::FrenetPos fp;
                    if (g.roads.world_to_frenet(ego.x, ego.y, fp, ego.z)) {
                        ego.road_id = fp.road_id;
                        ego.lane_id = fp.lane_id;
                        ego.s = fp.s;
                        ego.offset = fp.offset;
                        /* 同上方修复：与道路切线比较（lane_id 符号与世界轴向
                         * 都会误判——前者跨中心线同向路误判对向，后者 OSM 任意
                         * 朝向道路 |h|≈π/2 处逐帧翻转） */
                        {
                            flowsim::WorldPos rwp;
                            if (g.roads.frenet_to_world(fp.road_id, 0, fp.s, 0.0, rwp)) {
                                double dh = ego.heading - rwp.h;
                                while (dh >  M_PI) dh -= 2.0 * M_PI;
                                while (dh < -M_PI) dh += 2.0 * M_PI;
                                g.u_turn_active = (std::fabs(dh) > M_PI * 0.5);
                            }
                        }
                        exit_lat_m = fp.offset;
                            double ref_off = flowsim::offset_from_lane_internal(
                                g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                            if (ego.road_pos.relocate(g.roads, fp.road_id, 0, fp.s, ref_off)) {
                                flowsim::WorldPos wp;
                                if (ego.road_pos.world(wp)) {
                                    if (!use_jolt3d) {
                                        flowsim::WorldPos zwp;
                                        if (g.roads.frenet_to_world(fp.road_id, fp.lane_id, fp.s, fp.offset, zwp)) {
                                            ego.z = zwp.z;
                                        } else {
                                            ego.z = wp.z;
                                        }
                                    }
                                    double dh = ego.heading - wp.h;
                                    while (dh >  M_PI) dh -= 2.0 * M_PI;
                                    while (dh < -M_PI) dh += 2.0 * M_PI;
                                    /* 对折角：与车道方向或其反向的最小夹角
                                     * （掉头终点在对向车道，heading ≈ 路切线 +π）。 */
                                    double fold = std::min(std::fabs(dh),
                                                           M_PI - std::fabs(dh));
                                    exit_fold_deg = fold * 180.0 / M_PI;
                                    int8_t gear = g.ego_gear.load(std::memory_order_relaxed);
                                    bool park_out_cleared = true;
                                    if (g.scenario && g.scenario->park_out.enabled && g.cycle < 1200) {
                                        double pdx = ego.x - g.scenario->park_out.slot_x;
                                        double pdy = ego.y - g.scenario->park_out.slot_y;
                                        park_out_cleared = (std::hypot(pdx, pdy) >= 3.5);
                                    }
                                    exit_ok = park_out_cleared &&
                                              (gear != GEAR_REVERSE) &&
                                              (std::fabs(ego.steer) <= 0.28) &&
                                              (fold < 20.0 * M_PI / 180.0);
                                }
                            }
                    }
                }
                if (exit_ok) {
                    g.off_rails = false;
                    LOG_WARN("flowsim", "[OFFRAILS] exit: x=%.1f y=%.2f h=%.2f v=%.1f fold=%.1fdeg lat=%.2fm",
                             ego.x, ego.y, ego.heading, ego.speed, exit_fold_deg, exit_lat_m);
                } else if (g.cycle % 300 == 0) {
                    LOG_WARN("flowsim", "[OFFRAILS] active: x=%.1f y=%.2f h=%.2f v=%.1f steer=%.3f",
                             ego.x, ego.y, ego.heading, ego.speed, ego.steer);
                }
            } else if (ego.road_pos.ok()) {
                /* ⚠ 横向位移由 heading 与道路切线的夹角 dh 驱动，不是由 steer 直接驱动。
                 *
                 * 原 bug（3d092ad）：delta_lat = v * dt * tan(steer) 把转角当成了
                 * 横向速度，真车不是这样。两个后果：
                 *   1. 变道慢：v_lat = v*tan(0.047) = 0.56 m/s，3.5m 要 6 秒
                 *   2. MPC 模型失配（P1 级）：AutoMPC 内部用含侧偏角模型
                 *      x_dot = v*cos(θ+β), y_dot = v*sin(θ+β), β=atan(0.5*tan(δ))
                 *      θ_dot = v/L*cos(β)*tan(δ)，而 flowsim step_bicycle 用纯运动学
                 *      θ_dot = v/L*tan(δ), x_dot=v*cos(θ)。AutoMPC 是代码生成器产物，
                 *      QP 求解器矩阵与模型绑定，单独改前向积分公式会破坏内部一致性。
                 *      MPC 依赖反馈校正补偿此失配，影响预测精度但不影响稳定性。
                 *
                 * 模型：转角 → heading（step_bicycle 自由积分）→ 横向速度，
                 * delta_lat = v * dt * sin(ego.heading - wp.h)
                 * sin(dh) 本身构成负反馈：heading 偏 → 横向漂 → 控制器看到
                 * lat_error → 回打 → heading 收回来，闭环自洽。 */
                double dist = ego.speed * FLOWSIM_DT_SEC;
                bool advanced = false;
                /* 前进帧开始的「车头 − 道路切线」夹角 dh0（一次算好，advance 与
                 * 横向共用）：
                 *   沿道路推进 = dist·cos(dh0) —— 车沿车头方向的分量投影到路上。
                 *                旧版 advance(满 dist) 让车沿路"斜滑"：车头偏角
                 *                dh 大时运动方向 atan(sin dh) 滞后车头、掉头转不过
                 *                去（py-sim 量化：dh=45° 斜走 9.7°，60° 斜走 19°）。
                 *   横向偏移   = dist·sin(dh0) —— 车头偏角产生的横向移动。
                 * 净位移 = dist·(cos·路切 + sin·法向) = 沿车头方向 dist（贴路约束），
                 * 与 step_bicycle 的世界系积分一致，消除"斜着直行"。 */
                double dh0 = 0.0;
                {
                    flowsim::WorldPos wp0;
                    if (ego.road_pos.world(wp0)) {
                        dh0 = ego.heading - wp0.h;
                        while (dh0 >  M_PI) dh0 -= 2.0 * M_PI;
                        while (dh0 < -M_PI) dh0 += 2.0 * M_PI;
                    }
                }
                if (dist > 0.0) {
                    /* 物理掉头后：对向车道行驶时 esmini advance 方向（+s）
                     * 与车辆实际行驶方向相反。改用 world_to_frenet 从物理
                     * 模型的世界坐标同步 esmini position。 */
                    if (g.u_turn_active && g.roads_loaded) {
                        flowsim::FrenetPos fp;
                        if (g.roads.world_to_frenet(ego.x, ego.y, fp, ego.z)) {
                            /* 掉头返程段（2026-08 架构收口）：
                             * 位置 = step_bicycle 积分（物理真值，与 HTML 车辆
                             * 实验室一致）。旧实现 relocate 读回 ego.x/y 把位置
                             * 钉到参考线 + heading slew 对齐 —— 位置被轨道拽、
                             * heading 原地转 → "屁股横扫/大移动"（用户实测
                             * 掉头屁股大移动）。现在 relocate 仅同步 esmini
                             * handle（碰撞/路网查询），位置/heading 保持
                             * step_bicycle 自由积分，车道对齐由 control 横向
                             * 控制完成（与正常模式一致；Phase 4 收严后掉头
                             * 结束残差 <6°，无"斜着直行"）。 */
                            double ref_off = flowsim::offset_from_lane_internal(
                                g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                            if (ego.road_pos.relocate(g.roads, fp.road_id, 0, fp.s, ref_off)) {
                                advanced = true;
                                /* 字段从 world_to_frenet 的 fp 直接读（权威）；
                                 * 不从 relocate 后的 handle 读（参考线上 lane_id 恒 0）。 */
                                ego.road_id = fp.road_id;
                                ego.lane_id = fp.lane_id;
                                ego.s = fp.s;
                                ego.offset = ref_off;
                            }
                        }
                        /* world_to_frenet 失败时回退到 esmini advance */
                        if (!advanced) {
                            advanced = ego.road_pos.advance(dist, M_PI);
                        }
                    } else {
                        /* 正常模式：位置 = step_bicycle 积分（物理真值，架构
                         * 收口 2026-08）。旧实现 advance+set_offset 后把
                         * ego.x/y 覆盖为 esmini 轨道位置 —— 车的位置由"参考线
                         * 推进 + 手填横向偏移"决定而非车模型 → 变道 = 轨道
                         * 拖动（"车屁股平移"的根因）。现在位置姿态单一来源
                         * = 自行车模型（GTA 式：一个积分器算位置+朝向）；
                         * 车道保持由 control 的 Stanley 横向控制完成。
                         * esmini 仅做投影查询：车道归属/限速/碰撞。 */
                        advanced = false;
                    }
                    if (true) {
                        /* esmini handle 每帧 relocate 跟随物理位置（碰撞/路网
                         * 查询用；物理位置本身不依赖 handle）。车道归属用物理
                         * 位置的 world_to_frenet 投影（比 handle 的轨道位置准，
                         * 车在物理位置而非轨道上）。 */
                        flowsim::FrenetPos fp;
                        if (g.roads_loaded && g.roads.world_to_frenet(ego.x, ego.y, fp, ego.z)) {
                            /* route 权威归属（高架中段拓扑 2026-12-22）：
                             * 减速平行段匝道车道与主线最外侧车道 XY 重叠，
                             * nearest-road 把已分流的 ego 匹配回贯通主线
                             * (8 车道、z=9)，behavior 以为可左超进贯通
                             * 车道、ego.z 不随匝道下降，匝道弯离后 ego
                             * 悬在桥边 ROAD_GUARD 锁死。与 lane_match 的
                             * route override 同口径：ego 在 route 道路
                             * 半宽内时，road/lane/s/offset/z 以 route 段
                             * 为准。 */
                            {
                                int rr = -1, rl = 0;
                                double rs = 0.0, ro = 0.0;
                                if (route_aware_lane_match(ego.x, ego.y, ego.z,
                                                           &rr, &rl, &rs, &ro) &&
                                    rr != fp.road_id) {
                                    fp.road_id = rr;
                                    fp.lane_id = rl;
                                    fp.s = rs;
                                    fp.offset = ro;
                                }
                            }
                            ego.road_id = fp.road_id;
                            ego.lane_id = fp.lane_id;
                            ego.s = fp.s;
                            ego.offset = fp.offset;
                            if (!use_jolt3d) {
                                flowsim::WorldPos wp;
                                if (g.roads.frenet_to_world(
                                        fp.road_id, fp.lane_id, fp.s, fp.offset, wp)) {
                                    ego.z = wp.z;
                                }
                            }
                            double ref_off = flowsim::offset_from_lane_internal(
                                g.roads, fp.road_id, fp.lane_id, fp.s, fp.offset);
                            ego.road_pos.relocate(g.roads, fp.road_id, fp.lane_id, fp.s, ref_off);
                        }
                    }
                }
                /* ── 物理掉头循环 ──────────────────────────────────────────
                 * 判据根据当前车道方向区分：
                 *   前进车道（lane_id < 0）：前方施工区前缘之前（无施工则路末 s≈road_len）
                 *                            掉头到对向车道
                 *   对向车道（lane_id > 0）：起点（s ≈ 0）掉头回前进车道
                 * 对向车道行驶时 esmini advance 方向与车辆行驶方向相反，
                 * 由上方 world_to_frenet 同步块处理。 */
                /* U-turn 触发已迁移到 behavior_planner → planning → control 链路。
             * flowsim 只执行控制指令（含 gear），不再做掉头决策。 */
            }

            /* ── Step 2: 场景事件预检查（让 NPC 知道前方红绿灯/ETC） ── */
            flowsim::check_npc_scene_events(g.pool, g.ai_cfg.look_ahead, g.ai_cfg);

            /* ── Step 2.5: 工况脚本（Task 3）—— 触发器评估 + actor_overrides 应用 ──
             * 必须在 NPC AI 之前：CutIn 触发后 set ai_state+target_offset，
             * 同 tick step_npc_vehicle 看到 ai_state==CutIn 即进入 PID 横向控制，
             * 实现一次触发即生效（无 1-tick 延迟）。 */
            double pre_time_s = (double)(clock_now_us() - g.sim_start_us) / 1e6;
            apply_scenario_scripts(pre_time_s);

            /* ── Step 3: NPC AI ── */
            flowsim::FlowRoadNetwork* roads_ptr = g.roads_loaded ? &g.roads : nullptr;
            const flowsim::Route* route_ptr =
                (g.roads_loaded && g.route.ok()) ? &g.route : nullptr;
            /* ego 在 route 上的累计 s：回收 NPC 时用来放到 ego 附近，形成持续车流。
             * 用 compute_ego_route_s 复用 road_pos handle，避免每帧 world_to_frenet 全网扫描 */
            double ego_route_s = compute_ego_route_s();
            if (ego_route_s < 0.0) ego_route_s = 0.0;  /* 不在 route 上时回退到起点 */

            /* ── Step 2.8: 随机泊松动态交通流发生与超距淘汰 ── */
            step_poisson_traffic(FLOWSIM_DT_SEC, ego_route_s, pre_time_s);

            for (int i = 1; i < g.pool.size(); i++) {
                flowsim::Entity& e = g.pool[i];
                if (!e.active) continue;
                if (e.is_npc_vehicle()) {
                    double mu = 1.0;
                    if (g.scenario && g.scenario->friction_zone_count > 0) {
                        for (int k = 0; k < g.scenario->friction_zone_count; ++k) {
                            const auto& fz = g.scenario->friction_zones[k];
                            if (e.x >= fz.x_min && e.x <= fz.x_max &&
                                e.y >= fz.y_min && e.y <= fz.y_max) {
                                mu = fz.mu_scale;
                                break;
                            }
                        }
                    }
                    e.surface_mu_scale = mu;
                    flowsim::step_npc_vehicle(e, g.pool, FLOWSIM_DT_SEC,
                                              g.ai_cfg, roads_ptr, route_ptr, ego_route_s,
                                              g.cycle, g.off_rails);
                } else if (e.type == flowsim::EntityType::Pedestrian) {
                    flowsim::step_npc_pedestrian(e, FLOWSIM_DT_SEC, g.ai_cfg,
                                                 g.roads_loaded ? &g.roads : nullptr,
                                                 &g.pool);
                }
            }

            auto is_near_parking_zone = [&]() -> bool {
                if (!g.scenario) return false;
                if (g.scenario->park_out.enabled) {
                    double dx = ego.x - g.scenario->park_out.slot_x;
                    double dy = ego.y - g.scenario->park_out.slot_y;
                    double dz = std::fabs(ego.z - g.scenario->park_out.slot_z);
                    if (std::hypot(dx, dy) < 28.0 && dz < 2.5) return true;
                }
                if (g.scenario->parking_goal.enabled) {
                    double dx = ego.x - g.scenario->parking_goal.x;
                    double dy = ego.y - g.scenario->parking_goal.y;
                    double dz = std::fabs(ego.z - g.scenario->parking_goal.z);
                    if (std::hypot(dx, dy) < 50.0 && dz < 2.5) return true;
                }
                for (int si = 0; si < g.scenario->parking_slot_count; ++si) {
                    const auto& ps = g.scenario->parking_slots[si];
                    double dx = ego.x - ps.x;
                    double dy = ego.y - ps.y;
                    double dz = std::fabs(ego.z - ps.z);
                    if (std::hypot(dx, dy) < 50.0 && dz < 2.5) return true;
                }
                return false;
            };

            /* ── Step 4: 碰撞检测 ── */
            if (use_jolt3d) {
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
                g.physics_world.sync_npcs_from_pool(g.pool, FLOWSIM_DT_SEC);
                auto jolt_contacts = g.physics_world.consume_contacts();
                for (const auto& ev : jolt_contacts) {
                    if (ev.entity_a != 0 && ev.entity_b != 0) continue;
                    if (ego.crash_cooldown > 0.0) continue;
                    if (ev.kind_b == "ground_impact" && ev.impact_speed < 4.5) continue;
                    ego.crash_cooldown = 0.5;
                    if (ev.entity_b >= 0 && ev.entity_b < g.pool.size()) {
                        LOG_ERROR("flowsim", "COLLISION ego↔entity%d (jolt3d v=%.2f)",
                                  ev.entity_b, ev.impact_speed);
                        publish_sim_collision(ego, g.pool[ev.entity_b]);
                    } else {
                        LOG_ERROR("flowsim", "COLLISION ego↔%s%d (jolt3d v=%.2f)",
                                  ev.kind_b.c_str(), ev.obstacle_index, ev.impact_speed);
                        publish_sim_collision(ego, ego);
                    }
                }
                for (int i = 1; i < g.pool.size(); ++i) {
                    flowsim::Entity& ped = g.pool[i];
                    if (!ped.active || ped.type != flowsim::EntityType::Pedestrian) continue;
                    double gz = ped.z, nx = 0.0, ny = 0.0, nz = 1.0;
                    if (g.physics_world.raycast_ground(ped.x, ped.y, ped.z + 1.5, 4.0,
                                                       gz, nx, ny, nz)) {
                        ped.z = gz;
                    }
                }
#endif
            } else {
            std::vector<flowsim::CollisionPair> pairs;
            int n_col = flowsim::detect_collisions(g.pool, pairs);
            if (n_col > 0) {
                flowsim::apply_collision_response(g.pool, pairs);
                for (const auto& p : pairs) {
                    /* 碰撞分离是位置跳变，标记 teleport 供 invariant 跳过 Δpos 检查 */
                    if (g.pool[p.a].is_vehicle()) g.pool[p.a].last_teleport_cycle = g.cycle;
                    if (g.pool[p.b].is_vehicle()) g.pool[p.b].last_teleport_cycle = g.cycle;
                    int is_ego = (p.a == 0 || p.b == 0);
                    if (is_ego) {
                        LOG_ERROR("flowsim", "COLLISION ego↔entity%d", p.a == 0 ? p.b : p.a);
                    }
                    /* 仅发布涉及 ego 的碰撞事件，与旧 sim_world 行为一致；
                     * NPC 间 AABB 重叠不产生 topic 消息，避免 evaluator 误判。 */
                    if (is_ego) publish_sim_collision(g.pool[p.a], g.pool[p.b]);
                }
            }

            /* ── Step 4.2: 车辆↔建筑静态碰撞 ──
             * 建筑是静态实体（OBB），车辆撞上即视为碰撞，与车-车碰撞同处理：
             * 速度归零 + 刹车 + 沿外法线推出建筑 + 进入碰撞冷却。ego 撞建筑
             * 同样发 COLLISION 标记，使 no_collision 判据失败（与车-车一致）。
             * 建筑数量有限，直接 O(n_veh × n_bld) 的 OBB SAT（broad-phase 用 AABB）。 */
            if (!g.buildings.empty()) {
                for (int i = 0; i < g.pool.size(); ++i) {
                    flowsim::Entity& e = g.pool[i];
                    if (!e.active || !e.is_vehicle() || e.crash_cooldown > 0.0) continue;
                    for (size_t bi = 0; bi < g.buildings.size(); ++bi) {
                        const flowsim::BuildingOBB& b = g.buildings[bi];
                        // AABB broad-phase：建筑 OBB 的轴对齐包络
                        double bhx = (std::fabs(b.len * 0.5 * std::cos(b.heading)) +
                                      std::fabs(b.wid * 0.5 * std::sin(b.heading)));
                        double bhy = (std::fabs(b.len * 0.5 * std::sin(b.heading)) +
                                      std::fabs(b.wid * 0.5 * std::cos(b.heading)));
                        if (std::fabs(e.x - b.x) > e.length * 0.5 + bhx) continue;
                        if (std::fabs(e.y - b.y) > e.width * 0.5 + bhy) continue;
                        if (!flowsim::obb_hits_building(e.x, e.y, e.length, e.width,
                                                       e.heading, b)) continue;

                        // 命中：停下 + 刹车 + 沿外法线推出建筑外
                        e.speed = 0; e.vx = 0; e.vy = 0;
                        e.brake = 1.0; e.throttle = 0.0;
                        double dx = e.x - b.x, dy = e.y - b.y;
                        double d = std::hypot(dx, dy);
                        if (d < 1e-6) { dx = 1.0; dy = 0.0; d = 1.0; }
                        double nx = dx / d, ny = dy / d;
                        // 建筑沿 (nx,ny) 方向的支撑半径
                        double support = std::fabs(b.len * 0.5 * (nx * std::cos(b.heading) + ny * std::sin(b.heading))) +
                                         std::fabs(b.wid * 0.5 * (-nx * std::sin(b.heading) + ny * std::cos(b.heading)));
                        double veh_r = std::max(e.length, e.width) * 0.5;
                        double back = support + veh_r + 0.05;
                        e.x = b.x + nx * back;
                        e.y = b.y + ny * back;
                        e.last_teleport_cycle = g.cycle;
                        e.crash_cooldown = 0.5;
                        if (i == 0) {
                            LOG_ERROR("flowsim", "COLLISION ego↔building%d", (int)bi);
                            publish_sim_collision(e, e);
                        }
                        break;  // 一辆车一帧只处理一次建筑碰撞
                    }
                }
            }

            /* ── Step 4.2b: 车辆↔未全开道闸 / 静态设施（车库立柱墙体、树池岛、灯杆、施工区）碰撞 ── */
            for (int i = 0; i < g.pool.size(); ++i) {
                flowsim::Entity& e = g.pool[i];
                if (!e.active || !e.is_vehicle() || e.parked_fixed || e.crash_cooldown > 0.0) continue;
                bool hit = false;
                for (int gi = 0; gi < g.pool.size(); ++gi) {
                    const flowsim::Entity& gate = g.pool[gi];
                    if (!gate.active || gate.type != flowsim::EntityType::ETCGate) continue;
                    if (gate.phase_state == 2 || gate.phase_timer >= 0.85) continue;
                    if (std::fabs(e.z - gate.z) > 2.0) continue;
                    if (std::hypot(e.x - gate.x, e.y - gate.y) > 8.0) continue;
                    flowsim::BuildingOBB gate_obb{gate.x, gate.y, 0.5, 3.6, gate.heading};
                    if (!flowsim::obb_hits_building(e.x, e.y, e.length, e.width, e.heading, gate_obb)) continue;
                    e.speed = 0; e.vx = 0; e.vy = 0;
                    e.brake = 1.0; e.throttle = 0.0;
                    e.x -= std::cos(gate.heading) * (e.length * 0.5 + 0.4);
                    e.y -= std::sin(gate.heading) * (e.length * 0.5 + 0.4);
                    e.last_teleport_cycle = g.cycle;
                    e.crash_cooldown = 0.5;
                    if (i == 0) {
                        LOG_ERROR("flowsim", "COLLISION ego↔gate%d (closed barrier)", gate.scenario_id);
                        publish_sim_collision(e, gate);
                    }
                    hit = true;
                    break;
                }
                if (hit) continue;
                for (size_t fi = 0; fi < g.facility_obstacles.size(); ++fi) {
                    const auto& f = g.facility_obstacles[fi];
                    if (f.kind == "pier" && e.z > f.z + 1.8) continue;
                    if (std::fabs(e.z - f.z) > 2.5) continue;
                    if (std::fabs(e.x - f.x) > e.length * 0.5 + std::max(f.len, f.wid) + 1.0) continue;
                    if (std::fabs(e.y - f.y) > e.length * 0.5 + std::max(f.len, f.wid) + 1.0) continue;
                    const double col_len = (f.height <= 0.25)
                        ? std::min(e.length, ((e.wheelbase > 0.5) ? e.wheelbase : 2.7) + 0.55)
                        : e.length;
                    flowsim::BuildingOBB f_obb{f.x, f.y, f.len, f.wid, f.heading};
                    if (!flowsim::obb_hits_building(e.x, e.y, col_len, e.width, e.heading, f_obb)) continue;
                    e.speed = 0; e.vx = 0; e.vy = 0;
                    e.brake = 1.0; e.throttle = 0.0;
                    double cf = std::cos(f.heading), sf = std::sin(f.heading);
                    double rel_x = e.x - f.x, rel_y = e.y - f.y;
                    double loc_x = rel_x * cf + rel_y * sf;
                    double loc_y = -rel_x * sf + rel_y * cf;
                    double pen_x = (f.len * 0.5 + e.width * 0.5 + 0.1) - std::fabs(loc_x);
                    double pen_y = (f.wid * 0.5 + e.width * 0.5 + 0.1) - std::fabs(loc_y);
                    if (pen_x < pen_y) {
                        double sgn = (loc_x >= 0.0) ? 1.0 : -1.0;
                        loc_x = sgn * (f.len * 0.5 + e.width * 0.5 + 0.15);
                    } else {
                        double sgn = (loc_y >= 0.0) ? 1.0 : -1.0;
                        loc_y = sgn * (f.wid * 0.5 + e.width * 0.5 + 0.15);
                    }
                    e.x = f.x + loc_x * cf - loc_y * sf;
                    e.y = f.y + loc_x * sf + loc_y * cf;
                    e.last_teleport_cycle = g.cycle;
                    e.crash_cooldown = 0.5;
                    if (i == 0) {
                        LOG_ERROR("flowsim",
                                  "COLLISION ego↔facility%d (%s) ego=(%.1f,%.1f,%.1f) fac=(%.1f,%.1f,%.1f)",
                                  (int)fi, f.kind.c_str(), e.x, e.y, e.z, f.x, f.y, f.z);
                        publish_sim_collision(e, e);
                    }
                    hit = true;
                    break;
                }
                if (hit) continue;
                for (int ui = 0; ui < g.pool.size(); ++ui) {
                    const flowsim::Entity& u = g.pool[ui];
                    if (!u.active || u.type != flowsim::EntityType::UnknownStatic) continue;
                    if (std::fabs(e.z - u.z) > 2.2) continue;
                    if (std::hypot(e.x - u.x, e.y - u.y) > e.length * 0.5 + std::max(u.length, u.width) + 1.0) continue;
                    flowsim::BuildingOBB u_obb{u.x, u.y, u.length, u.width, u.heading};
                    if (!flowsim::obb_hits_building(e.x, e.y, e.length, e.width, e.heading, u_obb)) continue;
                    e.speed = 0; e.vx = 0; e.vy = 0;
                    e.brake = 1.0; e.throttle = 0.0;
                    double cu = std::cos(u.heading), su = std::sin(u.heading);
                    double rel_x = e.x - u.x, rel_y = e.y - u.y;
                    double loc_x = rel_x * cu + rel_y * su;
                    double loc_y = -rel_x * su + rel_y * cu;
                    double pen_x = (u.length * 0.5 + e.width * 0.5 + 0.1) - std::fabs(loc_x);
                    double pen_y = (u.width * 0.5 + e.width * 0.5 + 0.1) - std::fabs(loc_y);
                    if (pen_x < pen_y) {
                        loc_x = ((loc_x >= 0.0) ? 1.0 : -1.0) * (u.length * 0.5 + e.width * 0.5 + 0.15);
                    } else {
                        loc_y = ((loc_y >= 0.0) ? 1.0 : -1.0) * (u.width * 0.5 + e.width * 0.5 + 0.15);
                    }
                    e.x = u.x + loc_x * cu - loc_y * su;
                    e.y = u.y + loc_x * su + loc_y * cu;
                    e.last_teleport_cycle = g.cycle;
                    e.crash_cooldown = 0.5;
                    if (i == 0) {
                        LOG_ERROR("flowsim", "COLLISION ego↔unknown_static%d", u.scenario_id);
                        publish_sim_collision(e, u);
                    }
                    hit = true;
                    break;
                }
                if (hit || !g.scenario) continue;
                for (int cz_i = 0; cz_i < g.scenario->construction_zone_count; ++cz_i) {
                    const ScenarioConstructionZone& cz = g.scenario->construction_zones[cz_i];
                    if (std::fabs(e.z) > 2.5) continue;
                    if (std::hypot(e.x - cz.x, e.y - cz.y) > e.length + std::max(cz.length, cz.width) + 2.0) continue;
                    flowsim::BuildingOBB cz_obb{cz.x, cz.y, cz.length, cz.width, 0.0, {}};
                    if (!flowsim::obb_hits_building(e.x, e.y, e.length, e.width, e.heading, cz_obb)) continue;
                    e.speed = 0; e.vx = 0; e.vy = 0;
                    e.brake = 1.0; e.throttle = 0.0;
                    double dx = e.x - cz.x, dy = e.y - cz.y;
                    double d = std::hypot(dx, dy);
                    if (d < 1e-6) { dx = -1.0; dy = 0.0; d = 1.0; }
                    double back = cz.length * 0.5 + e.length * 0.5 + 0.2;
                    e.x = cz.x + (dx / d) * back;
                    e.y = cz.y + (dy / d) * back;
                    e.last_teleport_cycle = g.cycle;
                    e.crash_cooldown = 0.5;
                    if (i == 0) {
                        LOG_ERROR("flowsim", "COLLISION ego↔construction%d", cz_i);
                        publish_sim_collision(e, e);
                    }
                    break;
                }
            }

            /* ── Step 4.5: 护栏/路缘碰撞 ──
             * 车辆横向偏移超出道路可行驶边界（路缘）时被护栏阻挡：钳制到路缘、
             * 削减速度。需路网已加载。泊车区机动期（off_rails）与静态车位车辆豁免。 */
            if (g.roads_loaded) {
                const bool ego_in_parking = (g.off_rails && is_near_parking_zone());
                for (int i = 0; i < g.pool.size(); ++i) {
                    flowsim::Entity& v = g.pool[i];
                    if (!v.active || !v.is_vehicle() || v.parked_fixed) continue;
                    if (i == 0 && ego_in_parking) continue;
                    flowsim::apply_guardrail(v, g.roads, FLOWSIM_DT_SEC);
                }
            }

            /* ── Step 4.6: 重力落体 + 道路支撑（垂直方向物理）──
             * z 由重力 + 道路高度场决定：在道路上贴地，冲出路面则自然下坠。 */
            if (g.roads_loaded) {
                for (int i = 0; i < g.pool.size(); ++i) {
                    flowsim::Entity& v = g.pool[i];
                    if (!v.active || !v.is_vehicle()) continue;
                    flowsim::apply_gravity(v, g.roads, FLOWSIM_DT_SEC);
                }
            }
            }  /* end if (!use_jolt3d) legacy collisions & gravity */
            const bool near_parking_zone = is_near_parking_zone();

            /* ── Step 5: 场景事件推进 ── */
            double sim_time_s = (double)(clock_now_us() - g.sim_start_us) / 1e6;
            flowsim::tick_traffic_lights(g.pool, sim_time_s);
            flowsim::tick_etc_gates(g.pool, ego, FLOWSIM_DT_SEC);
            /* 编舞循环：每 loop_period_s 重置 actor 到 ego 附近，实现反复演示 */
            if (g.scenario) {
                flowsim::tick_choreography(g.pool, ego, sim_time_s, FLOWSIM_DT_SEC,
                                           &g.scenario->choreography,
                                           g.roads_loaded ? &g.roads : nullptr,
                                           g.route.ok() ? &g.route : nullptr,
                                           g.cycle);
            }

            /* ── Step 5.5: 车身域控 (BCM) 车灯信号仲裁 ──
             * 由 VehicleActor 统一仲裁驾驶员手动控制（manual_ego_low）与 AUTO 自动感应
             * （环境暗光/雨雪低能见度/浓雾），写入 Entity.lights。
             * scene_pub 序列化为 JSON "lights" 字段传给前端。
             * 在 scene_pub 之前调用，确保当前帧 lights 已更新。 */
            const bool dark = g.scene_pub_cfg.lighting != SCENARIO_LIGHT_DAY;
            const bool weather_lights =
                g.scene_pub_cfg.weather == "rain" || g.scene_pub_cfg.weather == "storm" ||
                g.scene_pub_cfg.weather == "snow" || g.scene_pub_cfg.weather == "fog" ||
                g.scene_pub_cfg.weather == "sandstorm" || g.scene_pub_cfg.visibility_m <= 500.0;
            // 雾灯仅在遇雾/沙尘/雷暴或能见度 <= 200m（GB 4785 交规标准）时开启，避免晴天夜间眩目
            const bool foggy =
                g.scene_pub_cfg.weather == "fog" || g.scene_pub_cfg.weather == "sandstorm" ||
                g.scene_pub_cfg.weather == "storm" || g.scene_pub_cfg.visibility_m <= 200.0;
            const bool manual_ego_low = g.ego_low_beam.load(std::memory_order_relaxed);
            flowsim::VehicleActor::update_all_lights(
                g.pool, dark || weather_lights, foggy, manual_ego_low);

            /* ── Step 6: 推进逻辑时钟 ──
             * Lock-step fail-closed：屏障超时/参与方不全时 step_all
             * 不推进并返回 -1；此处原地停滞重试（物理已步进本帧，
             * 不能回主循环重步），节流上报，超过
             * FLOW_LOCKSTEP_STALL_CAP_MS（缺省 30s）显式退出进程，
             * 绝不照常发布未同步的帧（此前超时照常推进=假同步）。 */
            if (clock_get_mode() == CLOCK_MODE_LOCK_STEP) {
                uint64_t stall_start = clock_now_monotonic_wall_us();
                uint64_t last_report = stall_start;
                const uint32_t stall_cap_ms = []() -> uint32_t {
                    const char* env =
                        std::getenv("FLOW_LOCKSTEP_STALL_CAP_MS");
                    if (env && env[0]) {
                        long v = std::strtol(env, nullptr, 10);
                        if (v > 0) return (uint32_t)v;
                    }
                    return 30000U;
                }();
                while (clock_barrier_step_all(FLOWSIM_DT_US, 2000) < 0) {
                    if (should_stop()) break;
                    uint64_t now = clock_now_monotonic_wall_us();
                    if (now - last_report >= 1000000ULL) {
                        uint32_t active = 0, left = 0, ready = 0, exp = 0;
                        clock_barrier_counts(&active, &left, &ready, &exp);
                        LOG_ERROR("flowsim",
                                  "lock-step barrier stall cycle=%u "
                                  "tick=%llu stalled=%llums active=%u "
                                  "ready=%u left=%u expected=%u — NOT "
                                  "publishing unsynchronized frame",
                                  g.cycle,
                                  (unsigned long long)clock_get_tick_seq(),
                                  (unsigned long long)
                                      ((now - stall_start) / 1000ULL),
                                  active, ready, left, exp);
                        last_report = now;
                    }
                    if (now - stall_start >=
                        (uint64_t)stall_cap_ms * 1000ULL) {
                        uint32_t active = 0, left = 0, ready = 0, exp = 0;
                        clock_barrier_counts(&active, &left, &ready, &exp);
                        LOG_ERROR("flowsim",
                                  "lock-step barrier FAILED cycle=%u "
                                  "tick=%llu active=%u ready=%u left=%u "
                                  "expected=%u stalled %ums (cap) — "
                                  "explicit exit, participant absent or "
                                  "wedged",
                                  g.cycle,
                                  (unsigned long long)clock_get_tick_seq(),
                                  active, ready, left, exp, stall_cap_ms);
                        std::fflush(nullptr);
                        _exit(3);
                    }
                    co_await sleep_us(5000);
                }
                if (should_stop()) break;
            } else {
                clock_advance_us(FLOWSIM_DT_US);
            }
            uint64_t sim_time_us = clock_now_us();

            /* ── Step 7: 发布 ── */
            publish_sim_tick(sim_time_us);
            if (should_publish_road_geometry_now()) {
                publish_road_geometry();
            }
            /* road/ref_path：ego 前方参考路径，每 cycle 发布给 control_node Stanley
             * 横向控制消费；无 route 时发布空数组（control_node 回退到 curve_*）。 */
            publish_ref_path();
            publish_traffic_lights();
            publish_vehicle_state(sim_time_us);
            publish_lane_match();
            if ((g.cycle % 30u) == 0u) {
                cJSON* env = cJSON_CreateObject();
                const char* lighting = g.scene_pub_cfg.lighting == SCENARIO_LIGHT_NIGHT
                    ? "night" : (g.scene_pub_cfg.lighting == SCENARIO_LIGHT_DUSK ? "dusk" : "day");
                cJSON_AddStringToObject(env, "lighting", lighting);
                cJSON_AddStringToObject(env, "weather", g.scene_pub_cfg.weather.c_str());
                cJSON_AddNumberToObject(env, "visibility_m", g.scene_pub_cfg.visibility_m);
                char* env_json = cJSON_PrintUnformatted(env);
                if (env_json) {
                    transport_publish(g.transport, TOPIC_ENVIRONMENT_STATE,
                                      (const uint8_t*)env_json,
                                      (uint32_t)strlen(env_json) + 1);
                    free(env_json);
                }
                cJSON_Delete(env);
            }
            /* scene/frame：完整场景帧 60Hz 给 3D 前端（Phase 2.2）。
             * 方向三：NPC 变道完成次数汇总后发布（门禁可观测）。 */
            {
                int completed = 0;
                for (int i = 1; i < g.pool.size(); ++i) {
                    const flowsim::Entity& e = g.pool[i];
                    if (e.active) completed += (int)e.lane_changes_completed;
                }
                g.scene_pub_cfg.npc_lane_changes_completed = completed;
            }
            flowsim::publish_scene_frame(g.transport, g.pool, g.scene_pub_cfg,
                                         sim_time_us, g.cycle);

            /* 固定 60Hz 节拍：实时模式走 PeriodicSchedule 绝对网格
             * （见 frame_schedule 声明处注释）；加速/锁步模式不按墙钟
             * 限速，仅 100µs 让出调度。帧超时整拍错过按 Skip 跳过
             * 网格点（不 burst 补跑过期帧），miss 显式计数。 */
            uint64_t t_frame_us = clock_now_monotonic_wall_us() - t_start;
            const bool wall_clock_paced =
                clock_get_mode() != CLOCK_MODE_FAST_TIME &&
                clock_get_mode() != CLOCK_MODE_LOCK_STEP;
            if (g.cycle % 600 == 0) {
                const auto& ps = frame_schedule.stats();
                LOG_INFO("flowsim",
                         "[PERF] cycle=%u frame_time=%llu us (%.1f ms) "
                         "paced=%d ticks=%llu misses=%llu skipped=%llu "
                         "max_lateness=%.3f ms",
                         g.cycle, (unsigned long long)t_frame_us,
                         (double)t_frame_us / 1000.0,
                         wall_clock_paced ? 1 : 0,
                         (unsigned long long)ps.ticks,
                         (unsigned long long)ps.misses,
                         (unsigned long long)ps.skipped,
                         std::chrono::duration<double, std::milli>(
                             ps.max_lateness).count());
            }
            if (wall_clock_paced) {
                co_await flowcoro::rt::periodic_tick(frame_schedule);
            } else {
                co_await sleep_us(100);
            }

            /* 方向五：确定性轨迹指纹（每 10 cycle 一行，全实体状态哈希）。 */
            if (g.deterministic_dump && (g.cycle % 10u) == 0u) {
                uint64_t h = 1469598103934665603ULL;
                auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
                auto q = [](double v) {
                    if (!std::isfinite(v)) v = 0.0;
                    if (v > 9.0e15) v = 9.0e15;
                    if (v < -9.0e15) v = -9.0e15;
                    return (uint64_t)(int64_t)llround(v * 1000.0);
                };
                mix((uint64_t)g.cycle);
                mix(sim_time_us);
                for (int i = 0; i < g.pool.size(); ++i) {
                    const flowsim::Entity& e = g.pool[i];
                    if (!e.active) continue;
                    mix((uint64_t)e.id);
                    mix((uint64_t)(int)e.type);
                    mix(q(e.x)); mix(q(e.y)); mix(q(e.heading)); mix(q(e.speed));
                    mix(q(e.offset)); mix(q(e.throttle)); mix(q(e.brake));
                }
                if (fprintf(g.deterministic_dump, "%u,%llu,%016llx\n",
                            g.cycle, (unsigned long long)sim_time_us,
                            (unsigned long long)h) < 0) {
                    if (!g.deterministic_dump_failed)
                        LOG_ERROR("flowsim", "deterministic dump write failed "
                                  "at cycle %u — evidence incomplete", g.cycle);
                    g.deterministic_dump_failed = true;
                } else {
                    ++g.deterministic_dump_rows;
                }
            }
            g.cycle++;
            if (g.cycle % 600 == 0) {
                uint64_t last_cmd = g.last_control_cmd_us.load(std::memory_order_relaxed);
                double cmd_age_ms = last_cmd > 0
                    ? (double)(clock_now_us() - last_cmd) / 1000.0 : -1.0;
                TopicStats cmd_stats;
                int sc = message_bus_get_topic_stats(bus(), TOPIC_CONTROL_CMD, &cmd_stats);
                LOG_INFO("flowsim", "#%u ego(%.1f,%.1f) spd=%.1f thr=%.2f brk=%.2f st=%.3f npc=%d cruise=%d cmd_age=%.0fms cb=%llu take=%llu subs=%d",
                         g.cycle, ego.x, ego.y, ego.speed,
                         ego.throttle, ego.brake, ego.steer,
                         g.pool.active_count() - 1, use_internal_cruise ? 1 : 0,
                         cmd_age_ms,
                         (unsigned long long)cmd_bridge.cb_count,
                         (unsigned long long)cmd_bridge.take_count,
                         sc == 0 ? (int)cmd_stats.subscriber_count : -1);
            }
            /* 低速急刹诊断：speed>2 且 brake>0.5 且速度未降 → 每 50 帧打一次，
             * 抓"指令全刹但物理速度不掉"的执行断点（2026-07 追尾事故）。
             * 旧频率每 5 帧（250ms）过于密集，配合 fflush 阻塞主循环。 */
            if (ego.speed > 2.0 && ego.brake > 0.5 && g.cycle % 150 == 0) {
                LOG_WARN("flowsim", "[BRK] cyc=%u spd=%.2f thr=%.2f brk=%.2f last_cmd_us_age=%.0fms",
                         g.cycle, ego.speed, ego.throttle, ego.brake,
                         g.last_control_cmd_us.load(std::memory_order_relaxed) > 0
                             ? (double)(clock_now_us() - g.last_control_cmd_us.load(
                                   std::memory_order_relaxed)) / 1000.0
                             : -1.0);
            }

            /* ── 仿真基础层：每帧 digest + invariant 检查 ──
             * 每 20 帧（~1s）跑一次完整 invariant，避免每帧序列化开销过大。
             * 时序 invariant 需要连续两帧，从第 2 帧开始。 */
            if (g.cycle % 60 == 0 && g.digest_initialized) {
                /* ego_maneuver：掉头机动期豁免 lane-keeping invariant
                 * （倒车/横穿/heading 扫过 ±π 是机动路径本身，非"横着/倒着开"故障）。
                 * 2026-08-04 多把方向掉头后豁免窗口扩宽：
                 *   旧 = u_turn_active（heading 派生，|hn|>π/2）—— Phase 0 腾挪
                 *   倒车（heading≈0）与返程倒车起始段（|hn|<π/2）漏豁免 → 误报
                 *   dot=-1.000/-0.946（实测 540s 长跑 motion_direction 2 次 FAIL）。
                 *   掉头倒车是仿真里唯一的倒车场景（GEAR_REVERSE 只由掉头轨迹
                 *   触发），故 gear==REVERSE 并入豁免 = 覆盖整个掉头执行窗口。 */
                const int8_t gear = g.ego_gear.load(std::memory_order_relaxed);
                if (g.u_turn_active || g.off_rails || gear == GEAR_REVERSE || near_parking_zone) {
                    g.ego_maneuver_grace_until = g.cycle + 120;  // ~2s at 60Hz
                }
                bool ego_maneuver = (g.cycle <= g.ego_maneuver_grace_until);
                auto dd = flowsim::build_dynamic_digest(g.pool, sim_time_s, (int)g.cycle, true,
                                                        ego_maneuver);
                // 空间 invariant
                auto spatial = flowsim::check_spatial_invariants(dd, g.static_digest,
                    g.roads_loaded ? &g.roads : nullptr);
                /* 仅失败时输出到 stderr；每帧计数用 DEBUG 级别避免刷屏。 */
                if (spatial.failed > 0) {
                    g.invariant_fail_count.fetch_add(spatial.failed, std::memory_order_relaxed);
                    if (!spatial.details.empty()) {
                        fprintf(stderr, "[INV] spatial_invariant cycle=%u\n%s",
                                g.cycle, spatial.details.c_str());
                    }
                }
                // 运动方向 invariant
                auto motion = flowsim::check_motion_direction(dd, g.static_digest,
                    g.roads_loaded ? &g.roads : nullptr);
                if (motion.failed > 0) {
                    g.invariant_fail_count.fetch_add(motion.failed, std::memory_order_relaxed);
                    if (!motion.details.empty()) {
                        fprintf(stderr, "[INV] motion_direction cycle=%u\n%s",
                                g.cycle, motion.details.c_str());
                    }
                }
                // 时序 invariant（需要上一帧）
                if (g.prev_dynamic_digest.actors.size() > 0) {
                    /* 用实际 sim_time 差值作为 dt，避免帧率波动导致
                     * Δpos/accel 检查误报。旧代码用固定 FLOWSIM_DT_SEC*20=1.0s，
                     * 但实际帧间隔可能因系统负载偏移。 */
                    double inv_dt = dd.sim_time - g.prev_dynamic_digest.sim_time;
                    if (inv_dt < 0.01) inv_dt = FLOWSIM_DT_SEC * 60;  // fallback（digest 周期 = 60 cycle ≈ 1s）
                    auto temporal = flowsim::check_temporal_invariants(
                        g.prev_dynamic_digest, dd, inv_dt);
                    if (temporal.failed > 0) {
                        g.invariant_fail_count.fetch_add(temporal.failed, std::memory_order_relaxed);
                    }
                    if (!temporal.details.empty()) {
                        /* failed=0 但有 EXEMPT 明细（传送窗豁免）也打：
                         * 豁免计数/明细是审计面，不静默。 */
                        fprintf(stderr, "[INV] temporal_invariant cycle=%u "
                                        "failed=%d teleport_exemptions=%d\n%s",
                                g.cycle, temporal.failed,
                                temporal.teleport_exemptions,
                                temporal.details.c_str());
                    }
                }
                // ASCII 俯视图：3D 运行时自动生成，写到配置的临时目录，
                // 供 dashboard / 终端 cat 查看。每 100 帧（5s）更新一次，
                // 避免高频文件 I/O 阻塞主循环。
                if (g.cycle % 300 == 0) {
                    std::string ascii = flowsim::render_ascii_overhead(g.static_digest, dd, 80, 40);
                    char ascii_path[512];
                    FILE* fp = game_path(ascii_path, sizeof(ascii_path),
                                          "flow_ascii_overhead.txt")
                                   ? fopen(ascii_path, "w") : nullptr;
                    if (fp) {
                        fputs(ascii.c_str(), fp);
                        fclose(fp);
                    }
                }
                g.prev_dynamic_digest = std::move(dd);
            } else if (!g.digest_initialized && g.cycle == 1) {
                // 第一帧：初始化 prev_digest 供后续时序检查
                g.prev_dynamic_digest = flowsim::build_dynamic_digest(g.pool, sim_time_s, 0, true);
                g.digest_initialized = true;
            }
        }

        LOG_INFO("flowsim", "stopped (%u cycles, sim_time=%.3fs, final speed=%.1f)",
                 g.cycle, (double)clock_now_us() / 1e6, ego.speed);
        close_deterministic_dump();
    }

private:
    Transport* transport_;
};

/* ── A* 接入主循环（路径 1：in-process 建图，见 docs/MAP_ENGINE_ROUTING.md §6）
 *
 * 从 scenario->road_network_json（resolve_map_reference 注入，lanes[] 含
 * id/direction/successors，且已按 route_file/route_id 过滤到与 xodr 同集合同编号）
 * 建 RouterGraph → 跑 ego 起终点 A* → 车道链去重 road → Route::build_from_chain。
 * 成功后 ref_path 沿 A* 车道链发布，planning/control 跟随（M2 控制链路）。
 *
 * 起终点约定：route 链首尾（road_network_json edges[] 首尾 id）正向第一车道。
 * resolve_map_reference 按 route_file/route_id 过滤后 edges[] 顺序即 road_chain
 * 顺序，首尾即链首/链末；无 route 过滤时全量 edges 首尾近似旧 0→max_road。
 * 城市环形/网格场景的 main 链是开链，A* 结果 = 预设 road_chain（零行为变化）；
 * 需要含转向的 O-D 时换一个带弯的 route_id（如 city_grid 'astar_turn'）即可。
 *
 * 2026-08 P0：edges[] 顺序本身即 route 链（过滤后 road_chain 顺序），因此
 * **直接以 edges[] 作 road_chain 调 build_from_chain**，A* 仅作"该链不可达时
 * 兜底改道"——OSM 主链的 lane successors 带岔路（way_* / 中山东二路等），
 * 起终点 A* 会抄近路跳段，丢了预设主链。 */
static bool build_route_via_astar(void) {
    if (!g.scenario || !g.scenario->road_network_json) return false;
    if (!g.roads_loaded) return false;

    /* ── 取 edges[] 顺序作为 route 链 ──
     * edges 顺序 == resolve_map_reference 过滤后的 road_chain 顺序；每个 edge 的
     * 数字 id == legacy_id（全量索引，与 json_to_xodr 全量导出的 xodr road id 同
     * 一编号空间），可直接喂 build_from_chain 匹配 esmini。 */
    int chain_ids[ROUTER_MAX_PATH];
    flowsim::RouteChainItem chain_items[ROUTER_MAX_PATH];
    int chain_n = 0;
    cJSON* rn = cJSON_Parse(g.scenario->road_network_json);
    /* 四向十字/分支路网场景可用 road_network.route_chain 显式指定 ego 主线边序，
     * 避免跨路口的南北横交支路被盲目串进 ego 主路线。未配置时沿用全量 edges[] 顺序。 */
    cJSON* jchain = rn ? cJSON_GetObjectItemCaseSensitive(rn, "route_chain") : NULL;
    if (cJSON_IsArray(jchain) && cJSON_GetArraySize(jchain) >= 2) {
        int nc = cJSON_GetArraySize(jchain);
        for (int i = 0; i < nc && chain_n < ROUTER_MAX_PATH; i++) {
            /* 数字 = 整段；{"id":N,"s0":..,"s1":..} = 中段 span
             * （高架主线贯通、ego 只走汇入→分流中段）。 */
            flowsim::RouteChainItem item;
            if (flowsim::parse_route_chain_item(
                    cJSON_GetArrayItem(jchain, i), item)) {
                chain_items[chain_n] = item;
                chain_ids[chain_n] = item.road_id;
                chain_n++;
            }
        }
    } else {
        cJSON* jedges = rn ? cJSON_GetObjectItemCaseSensitive(rn, "edges") : NULL;
        if (cJSON_IsArray(jedges)) {
            int ne = cJSON_GetArraySize(jedges);
            for (int i = 0; i < ne && chain_n < ROUTER_MAX_PATH; i++) {
                cJSON* e = cJSON_GetArrayItem(jedges, i);
                cJSON* jid = e ? cJSON_GetObjectItemCaseSensitive(e, "id") : NULL;
                if (cJSON_IsNumber(jid) && std::isfinite(jid->valuedouble) &&
                        jid->valuedouble >= -1000000.0 && jid->valuedouble <= 1000000.0 &&
                        std::floor(jid->valuedouble) == jid->valuedouble) {
                        chain_items[chain_n] = {(int)jid->valuedouble, -1.0, -1.0};
                        chain_ids[chain_n++] = (int)jid->valuedouble;
                }
            }
        }
    }
    if (rn) cJSON_Delete(rn);
    if (chain_n < 2) {
        LOG_WARN("flowsim", "astar: no valid road chain from edges — fallback auto chain");
        return false;
    }
    if (g.route.build_from_chain(g.roads, chain_items, chain_n)) {
        LOG_INFO("flowsim", "central route via A* chain: %d segments, %.0fm total",
                 g.route.count(), g.route.total_length());
        return true;
    }

    /* ── 兜底：预设链不可达（图外 road / 断链）时用起终点 A* 改道 ── */
    RouterGraph graph;
    router_graph_init(&graph);
    int lane_count = 0;
    if (router_build_from_map_json(&graph, g.scenario->road_network_json,
                                   /*lane_change_penalty=*/8.0, &lane_count) != 0) {
        LOG_WARN("flowsim", "astar: router_build_from_map_json failed — fallback auto chain");
        router_graph_free(&graph);
        return false;
    }
    if (lane_count <= 0) {
        router_graph_free(&graph);
        return false;
    }

    int start_lane = router_lane_id_in_road(&graph, chain_ids[0], 1, 0);
    int goal_lane  = router_lane_id_in_road(&graph, chain_ids[chain_n - 1], 1, 0);
    if (start_lane < 0 || goal_lane < 0) {
        LOG_WARN("flowsim", "astar: start/goal lane missing (start=%d goal=%d)",
                 chain_ids[0], chain_ids[chain_n - 1]);
        router_graph_free(&graph);
        return false;
    }

    RouterPath path;
    if (router_astar(&graph, start_lane, goal_lane, &path) != 0 || path.count < 2) {
        LOG_WARN("flowsim", "astar: 无路可达 lane %d -> %d — fallback auto chain",
                 start_lane, goal_lane);
        router_graph_free(&graph);
        return false;
    }

    /* lane 链 → 去重 road 链（连续同 road 合并，routes.json road_chain 契约） */
    int road_chain[ROUTER_MAX_PATH];
    int rc_count = 0;
    int prev_road = -1;
    for (int i = 0; i < path.count; i++) {
        int rid = graph.lanes[path.lane_ids[i]].road_id;
        if (rid != prev_road) {
            road_chain[rc_count++] = rid;
            prev_road = rid;
        }
    }

    if (!g.route.build_from_chain(g.roads, road_chain, rc_count)) {
        LOG_WARN("flowsim", "astar: route build_from_chain(%d roads) failed — fallback",
                 rc_count);
        router_graph_free(&graph);
        return false;
    }
    router_graph_free(&graph);
    std::string chain_str;
    for (int i = 0; i < rc_count; i++) {
        if (i) chain_str += ",";
        chain_str += std::to_string(road_chain[i]);
    }
    LOG_INFO("flowsim", "astar route: %d lanes / %d roads, cost=%.0fm (lane %d -> %d) road_chain=[%s]",
             path.count, rc_count, path.total_cost, start_lane, goal_lane, chain_str.c_str());
    return true;
}

/* ── 压路建筑过滤（委托 flowsim/building_filter.h）──────────────────── */
static void filter_buildings_over_roads(void) {
    if (!g.roads_loaded || g.buildings.empty()) return;
    const int total = (int)g.buildings.size();
    const int ndrop = flowsim::filter_buildings_overlapping_roads(g.roads, g.buildings);
    if (ndrop > 0) {
        LOG_INFO("flowsim",
                 "filtered %d/%d buildings overlapping carriageway (tunnel-overpass/data artifact) from collision list",
                 ndrop, total);
    }
}

/* ── TaskBase 包装器（宏生成）— 必须在 flowsim_init 前展开 ──────── */
EXPORT_COROUTINE_TASK(FlowSimTask, flowsim)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = { TOPIC_CONTROL_CMD, nullptr };
static const char* s_outputs[] = {
    TOPIC_VEHICLE_STATE, TOPIC_ROAD_GEOMETRY, TOPIC_ROAD_TRAFFIC_LIGHTS,
    TOPIC_ROAD_REF_PATH,
    TOPIC_SIM_TICK, TOPIC_SIM_COLLISION, TOPIC_SCENE_FRAME,
    TOPIC_ENVIRONMENT_STATE,
    TOPIC_LOCALIZATION_LANE_MATCH,  /* A-F5: D2-04 漏写，补齐 s_outputs 契约 */
    nullptr
};

extern NodePlugin s_plugin;

/* physics_model 合法集（⑩ 第一刀 fail-closed）：未知值/不可用模型一律拒绝
 * 启动，不再静默落 kinematic —— 拼写错误跑出的世界不是声明的世界。 */
static bool physics_model_known(const char* m) {
    return m && (strcmp(m, "kinematic") == 0 || strcmp(m, "dynamic") == 0 ||
                 strcmp(m, "pacejka") == 0 || strcmp(m, "jolt3d") == 0);
}
static bool physics_model_available(const char* m) {
    if (!physics_model_known(m)) return false;
    if (strcmp(m, "jolt3d") == 0) {
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
        return true;
#else
        return false;
#endif
    }
    return true;
}

static int flowsim_init(MessageBus* bus, Transport* transport,
                        DiscoveryManager* discovery, Scheduler* scheduler,
                        const char* params_json) {
    /* ⑩ R3: 未 cleanup 的重复 init 拒绝——旧口径 reset 只清标志，
     * 上一趟 fault 规则/订阅/task 变无主残留，cleanup 永不再清。
     * 所有权状态机：committed 后必须 cleanup 才能再 init。 */
    if (g.init_committed || g.task_wrapper || g.fault_applied_by_us ||
        g.subscribed_control) {
        LOG_ERROR("flowsim", "re-init without cleanup refused "
                  "(committed=%d task=%p fault=%d subscribed=%d) — "
                  "previous world still owns global side effects",
                  g.init_committed ? 1 : 0, (void*)g.task_wrapper,
                  g.fault_applied_by_us ? 1 : 0,
                  g.subscribed_control ? 1 : 0);
        return -1;
    }
    g.transport  = transport;
    g.discovery  = discovery;
    g.scheduler  = scheduler;
    g.cycle      = 0;

    /* 运行时状态重置必须在配置解析之前：reset 会清 scenario_file/
     * physics_model/init_speed 等配置字段（它们是"输入"，由 params_json
     * 重新注入）。旧接线放在场景加载前（配置解析后）→ scenario_file 被
     * 清空 → scenario_load 跳过 → 默认空场景（actors=0，NPC 全灭，
     * 2026-08-03 实测回归）。重复 init 时这里同样先清旧状态再解析。 */
    reset_runtime_state();
    /* ⑩ R4/R5: env 显式给了 FLOW_FAULT_INJECT 就必须全段可应用——
     * R4 只查零规则，"good:1000;garbage" 一好一坏时坏段被
     * fault_inject_init 跳过只留 WARN，操作者以为两条覆盖都生效。
     * 现在与场景声明同严：fault_spec_valid 全段校验 + 已应用规则数
     * 对账，不符拒绝，不跑部分注入冒充全量。 */
    if (const char* env_fi = std::getenv("FLOW_FAULT_INJECT")) {
        if (env_fi[0] != '\0') {
            int env_segments = 0;
            if (!fault_spec_valid(env_fi, &env_segments)) {
                LOG_ERROR("flowsim", "FLOW_FAULT_INJECT='%s' is not a "
                          "valid fault spec (every segment must be "
                          "topic:after_ms[:duration_ms]) — refusing "
                          "to run a partial override (fix the spec or "
                          "unset it)", env_fi);
                return -1;
            }
            if (!fault_inject_enabled() ||
                fault_inject_rule_count() != env_segments) {
                LOG_ERROR("flowsim", "FLOW_FAULT_INJECT='%s' is not "
                          "fully applied (declared segments=%d, applied "
                          "rules=%d) — refusing to run a partial "
                          "override (fix the spec or unset it)",
                          env_fi, env_segments,
                          fault_inject_rule_count());
                return -1;
            }
        }
    }
    /* Operator overrides are scoped to one simulator run.  Other launch paths
     * do not pass through demo.sh cleanup, so FlowSim owns the reset too.
     * ⑩ R2: 删除动作推迟到 init 提交点——init 被拒绝时不该动别人的文件。 */

    /* 默认 AI 配置（与 Phase 1 测试一致） */
    g.ai_cfg.lane_width = 3.5;
    g.ai_cfg.same_lane_tol = 2.0;
    g.ai_cfg.look_ahead = 80.0;

    /* 解析 params_json。声明了 params 却解析失败 = 配置坏了，拒绝启动，
     * 不再静默用默认值跑一个没声明过的世界（⑩ fail-closed）。 */
    if (params_json && params_json[0] != '\0') {
        /* ⑩ R2: params 严格解析。未知键（scenario_fil / physcis_model 这类
         * 拼写）旧行为是静默忽略 → 跑默认空世界/kinematic 还报成功；
         * 重复键 cJSON 取首个、尾随垃圾照收，同样是声明≠实际。
         * 现在：尾随垃圾拒绝、未知键点名拒绝、重复键拒绝、已知键类型
         * 错拒绝、字符串超长拒绝（不截断）。frequency_hz 是 launcher
         * 通用节点参数（存量 pipeline 在用），flowsim 不消费但认账。 */
        const char* parse_end = nullptr;
        cJSON* p = cJSON_ParseWithOpts(params_json, &parse_end, 1);
        if (!p || !cJSON_IsObject(p)) {
            LOG_ERROR("flowsim", "params_json is not a valid JSON object — refusing to start with defaults");
            if (p) cJSON_Delete(p);
            return -1;
        }
        {
            /* ⑩ R3: 数值键带量程——旧口径只查 finite，random_seed=1e308
             * 进 (uint32_t) 强转是 UB、lane_width=-3/poisson_rate=-1 照收
             * 还打印正常 marker。声明的值域与实际世界必须一致。 */
            static const struct {
                const char* key; int kind;
                double lo, hi; bool integer; bool lo_exclusive;
            } kKnownParams[] = {
                {"init_speed", 0, 0.0, 55.0, false, false},
                {"target_speed", 0, 0.0, 55.0, false, false},
                {"lane_width", 0, 0.5, 10.0, false, true},
                {"random_seed", 0, 0.0, 4294967295.0, true, false},
                {"start_s", 0, -1.0, 1.0e6, false, false},
                {"start_d", 0, -100.0, 100.0, false, false},
                {"poisson_rate", 0, 0.0, 10.0, false, false},
                {"poisson_max_vehicles", 0, 0.0, 512.0, true, false},
                {"frequency_hz", 0, 0.0, 1000.0, false, true},
                {"enable_poisson_traffic", 1, 0, 0, false, false},
                {"scenario_file", 2, 0, 0, false, false},
                {"physics_model", 2, 0, 0, false, false},
                {"deterministic_dump", 2, 0, 0, false, false},
            };  /* kind: 0=number 1=bool 2=string */
            for (cJSON* it = p->child; it; it = it->next) {
                const char* key = it->string ? it->string : "";
                int kind = -1;
                const auto* spec = &kKnownParams[0];
                for (const auto& k : kKnownParams)
                    if (strcmp(key, k.key) == 0) { kind = k.kind; spec = &k; break; }
                bool dup = false;
                for (cJSON* prev = p->child; prev != it; prev = prev->next)
                    if (prev->string && strcmp(prev->string, key) == 0) dup = true;
                bool range_ok = true;
                if (kind == 0 && cJSON_IsNumber(it)) {
                    double v = it->valuedouble;
                    range_ok = std::isfinite(v) &&
                        (spec->lo_exclusive ? v > spec->lo : v >= spec->lo) &&
                        v <= spec->hi &&
                        (!spec->integer || std::floor(v) == v) &&
                        /* start_s 只有 -1（未声明哨兵）或 >=0 合法 */
                        (strcmp(key, "start_s") != 0 || v == -1.0 || v >= 0.0);
                }
                const bool type_ok =
                    (kind == 0 && cJSON_IsNumber(it) && range_ok) ||
                    (kind == 1 && cJSON_IsBool(it)) ||
                    (kind == 2 && cJSON_IsString(it) && it->valuestring);
                if (kind < 0 || dup || !type_ok) {
                    LOG_ERROR("flowsim",
                              "params_json %s key '%s' — refusing to start "
                              "(declared config must match the world that runs)",
                              kind < 0 ? "unknown" : (dup ? "duplicate"
                                          : (range_ok ? "ill-typed" : "out-of-range")),
                              key);
                    cJSON_Delete(p);
                    return -1;
                }
            }
            cJSON* j;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "init_speed")))
                g.init_speed = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "target_speed")))
                g.target_speed = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lane_width"))) {
                g.lane_width = j->valuedouble;
                g.ai_cfg.lane_width = g.lane_width;
            }
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "random_seed")))
                g.random_seed = (uint32_t)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "start_s")))
                g.start_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "start_d"))) {
                g.start_d = j->valuedouble;
                g.start_d_set = true;
            }
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "scenario_file"))) {
                if (strlen(j->valuestring) >= sizeof(g.scenario_file)) {
                    LOG_ERROR("flowsim", "scenario_file too long (%zu >= %zu) — refusing to start with a truncated path",
                              strlen(j->valuestring), sizeof(g.scenario_file));
                    cJSON_Delete(p);
                    return -1;
                }
                strncpy(g.scenario_file, j->valuestring, sizeof(g.scenario_file) - 1);
            }
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "physics_model"))) {
                if (!physics_model_known(j->valuestring)) {
                    LOG_ERROR("flowsim",
                              "unknown physics_model '%s' (valid: kinematic/dynamic/pacejka/jolt3d) — refusing to start",
                              j->valuestring);
                    cJSON_Delete(p);
                    return -1;
                }
                if (!physics_model_available(j->valuestring)) {
                    LOG_ERROR("flowsim",
                              "physics_model=jolt3d requested but this build has no FLOW_HAS_JOLT — refusing to silently run kinematic");
                    cJSON_Delete(p);
                    return -1;
                }
                strncpy(g.physics_model, j->valuestring, sizeof(g.physics_model) - 1);
                g.physics_model[sizeof(g.physics_model) - 1] = '\0';
                if (strcmp(g.physics_model, "dynamic") == 0) {
                    LOG_INFO("flowsim", "physics_model=dynamic selected "
                             "(线性轮胎二自由度；<5m/s 退化运动学，见 CALIBRATION_GUIDE.md)");
                } else if (strcmp(g.physics_model, "pacejka") == 0) {
                    LOG_INFO("flowsim", "physics_model=pacejka selected "
                             "(Pacejka 魔术公式轮胎；峰值受 μ·Fz 限制，可模拟湿滑路面，"
                             "见 CALIBRATION_GUIDE.md)");
                } else if (strcmp(g.physics_model, "jolt3d") == 0) {
                    /* 可用性已在上方 physics_model_available 校验（无 Jolt 拒绝启动） */
                    LOG_INFO("flowsim", "physics_model=jolt3d selected "
                             "(Jolt 3D 6-DOF 刚体 + 四轮独立悬架 + Pacejka 联合滑移)");
                }
            }
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "enable_poisson_traffic")))
                g.enable_poisson_traffic = cJSON_IsTrue(j);
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "poisson_rate")))
                g.poisson_rate = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "poisson_max_vehicles")))
                g.poisson_max_vehicles = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "deterministic_dump"))) {
                if (strlen(j->valuestring) >= sizeof(g.deterministic_dump_path)) {
                    LOG_ERROR("flowsim", "deterministic_dump path too long — refusing to start with a truncated path");
                    cJSON_Delete(p);
                    return -1;
                }
                strncpy(g.deterministic_dump_path, j->valuestring,
                        sizeof(g.deterministic_dump_path) - 1);
            }
            cJSON_Delete(p);
        }
    }

    /* env physics 覆盖提前到任何副作用之前校验（⑩ R2）：旧位置在
     * subscribe/advertise 之后才拒绝，留僵尸订阅。 */
    if (const char* env_pm = std::getenv("FLOWSIM_PHYSICS_MODEL")) {
        if (env_pm[0] != '\0') {
            if (!physics_model_available(env_pm)) {
                LOG_ERROR("flowsim",
                          "FLOWSIM_PHYSICS_MODEL='%s' is unknown or unavailable in this build "
                          "(valid: kinematic/dynamic/pacejka/jolt3d) — refusing to start",
                          env_pm);
                return -1;
            }
            std::snprintf(g.physics_model, sizeof(g.physics_model), "%s", env_pm);
            LOG_INFO("flowsim", "physics_model overridden by env: %s", g.physics_model);
        }
    }

    /* 加载场景文件（reset_runtime_state 已在 flowsim_init 开头调用，
     * 此时 scenario_file 由 params_json 解析注入完毕） */
    if (g.scenario_file[0] != '\0') {
        g.scenario = scenario_load(g.scenario_file);
        /* ⑩ R2: 场景声明的 fault_injection 不在这里应用——它是全局传输层
         * 规则，xodr/route/esmini 校验还没过就应用，init 被拒绝后其余节点
         * 仍被已拒绝场景的失效注入打。推迟到 init 提交点统一应用。 */
    }
    if (g.scenario && g.scenario_file[0] != '\0') {
        /* ⑩ R3: 声明场景必须可绑定（name 非空无空白，loader 已严查，
         * 这里防御其他构造路径）且 fault 规格每段可应用——都在提交点
         * 前拒绝，不留副作用。 */
        bool name_ok = g.scenario->name[0] != '\0';
        for (const unsigned char* q =
                 (const unsigned char*)g.scenario->name; *q; ++q)
            if (*q <= ' ' || *q == 0x7f) name_ok = false;
        int fault_segments = 0;
        uint64_t fault_max_after_ms = 0;
        if (g.scenario->load_degraded) {
            /* Wave5 09x10 union: loader degraded is visible, not
             * silent -- but not yet a refuse/marker gate (stock has
             * degraded scenarios needing cleanup first). Log loud
             * so a degraded world is never mistaken for clean. */
            LOG_WARN("flowsim", "scenario '%s' loaded DEGRADED "
                     "(truncated=%d): %s -- world differs from "
                     "declaration in the named ways",
                     g.scenario_file,
                     g.scenario->load_truncated_items,
                     g.scenario->load_degraded_reason);
        }
        if (!name_ok) {
            LOG_ERROR("flowsim", "scenario '%s' has no bindable name "
                      "(empty or whitespace) — refusing to run an "
                      "unidentifiable world", g.scenario_file);
            return -1;
        }
        if (g.scenario->fault_injection[0] &&
            !fault_spec_valid(g.scenario->fault_injection, &fault_segments,
                              &fault_max_after_ms)) {
            LOG_ERROR("flowsim", "scenario-declared fault_injection '%s' is "
                      "malformed (want topic:after_ms[:duration_ms] segments) "
                      "— refusing to run without the declared fault",
                      g.scenario->fault_injection);
            return -1;
        }
        /* ⑩ R4: fault 触发时刻在场景时长之外 = 声明的失效永不发生。
         * duration_s=0 时退 criteria.max_duration_s；两者都无则不判
         * （evaluator 按实际运行时长对账）。 */
        if (fault_segments > 0) {
            double run_s = g.scenario->duration_s > 0
                               ? g.scenario->duration_s
                               : g.scenario->criteria.max_duration_s;
            if (run_s > 0 &&
                (double)fault_max_after_ms >= run_s * 1000.0) {
                LOG_ERROR("flowsim", "scenario-declared fault_injection "
                          "triggers at %llums, at/after scenario duration "
                          "%.1fs — declared fault would never occur, "
                          "refusing", (unsigned long long)fault_max_after_ms,
                          run_s);
                return -1;
            }
            g.bound_fault_declared = fault_segments;
        }
    }
    if (!g.scenario) {
        if (g.scenario_file[0] != '\0') {
            /* 声明了场景却加载失败（文件不存在/坏 JSON/字段非法）：拒绝启动。
             * 旧行为 WARN 后跑空世界 return 0，判据可能照样绿（⑩ 第一刀）。 */
            LOG_ERROR("flowsim",
                      "scenario_load failed for '%s' — refusing to start an empty/default world",
                      g.scenario_file);
            return -1;
        }
        /* 未声明 scenario_file 是显式无场景模式（手动/单测），保留默认空世界，
         * 但把口径说清：这不是任何场景的证据。 */
        LOG_WARN("flowsim", "no scenario_file configured — default empty world (not a scenario run)");
        g.scenario = (ScenarioConfig*)calloc(1, sizeof(ScenarioConfig));
        g.scenario->ego.x = 0.0;
        g.scenario->ego.y = -1.75;
        g.scenario->ego.init_speed = g.init_speed;
        g.scenario->ego.target_speed = g.target_speed;
    }

    /* OSM 建筑加载：从 road_network_json 的 buildings[] 解析为静态 OBB。
     * 供车辆-建筑碰撞（Step 4.2）与感知遮挡（world/buildings 广播）共用。 */
    if (g.scenario && g.scenario->road_network_json) {
        flowsim::load_buildings(g.scenario->road_network_json, g.buildings);
        if (!g.buildings.empty()) {
            LOG_INFO("flowsim", "loaded %d OSM buildings as static colliders/occluders",
                     (int)g.buildings.size());
        }
        /* 前端渲染用原始 buildings[]（含 footprint/height，非 OBB）：从同一 JSON 提取
         * 为 raw 字符串缓存进 scene_pub_cfg，每帧 emit 给 BuildingView。 */
        g.facility_obstacles.clear();
        cJSON* rn = cJSON_Parse(g.scenario->road_network_json);
        if (rn) {
            cJSON* barr = cJSON_GetObjectItemCaseSensitive(rn, "buildings");
            if (barr) {
                char* bs = cJSON_PrintUnformatted(barr);
                if (bs) { g.scene_pub_cfg.buildings_json = bs; free(bs); }
                /* 广播给感知节点（world/buildings），供传感器视线遮挡判定。静态数据，
                 * 仅在 init 发布一次；obstacle 位置每帧变化，遮挡在 perception 内计算。
                 * ⑩ R2: 先缓存、提交点再发布——校验没过就广播等于拒绝的节点
                 * 已对外发布过静态数据。 */
                char* bsp = cJSON_PrintUnformatted(barr);
                if (bsp) {
                    g.buildings_broadcast_json = bsp;
                    free(bsp);
                }
            }
            cJSON_Delete(rn);
        }
    }

    /* 场景参数覆盖 */
    /* ⑩ R3: 场景显式声明 seed（含 0）才覆盖 params；未声明时 params
     * seed 生效（旧口径缺省 42 恒覆盖 params、seed=0 配不了）。 */
    if (g.scenario->random_seed_declared)
        g.random_seed = g.scenario->random_seed;
    g.curve_start_x  = g.scenario->road.curve_start_x;
    g.curve_length_m = g.scenario->road.curve_length_m;
    g.curve_offset_m = g.scenario->road.curve_offset_m;
    if (g.scenario->ego.init_speed > 0)   g.init_speed   = g.scenario->ego.init_speed;
    if (g.scenario->ego.target_speed > 0) g.target_speed = g.scenario->ego.target_speed;

    /* NPC 行为开关：启用 MOBIL 自主变道 */
    g.ai_cfg.enable_mobil = g.scenario->npc_lane_change;

    /* 随机源自持（方向五）：不再 srand() 全局状态；NPC 模块单独一条流。
     * 其他节点后续 srand(42) 只影响它们自己，不会改写这里的交织/到达序列。 */
    sim_rng_seed(&g.sim_rng, g.random_seed);
    sim_rng_seed(&g.ped_rng, (uint64_t)g.random_seed ^ 0xA5A5A5A5ULL);
    flowsim::npc_ai_seed_rng((uint64_t)g.random_seed ^ 0x5DEECE66DULL);

    /* JSON → xodr → esmini RoadManager */
    if (g.scenario_file[0] != '\0') {
        std::string xodr = convert_scenario_to_xodr(g.scenario_file);
        if (!xodr.empty()) {
            if (g.roads.load(xodr)) {
                g.roads_loaded = true;
                LOG_INFO("flowsim", "esmini road network loaded: %d roads",
                         g.roads.road_count());
                /* A* 接入主循环（M1+M2）：场景带 map 引用时，用 map.json 的
                 * lane successors 建全局图 → ego 起终点 A* → Route 沿 A* 车道链。
                 * 失败回退旧的自动端点连续性链式 build()（无 map 场景必然走这里）。 */
                if (build_route_via_astar()) {
                    LOG_INFO("flowsim", "central route via A*: %d segments, %.0fm total",
                             g.route.count(), g.route.total_length());
                    /* 虚拟连接段诊断：逐段打印折线长度与峰值曲率（采样差分），
                     * 验证 fillet 是否达到 R≈10m 设计（κ≤0.1）。 */
                    for (int si = 0; si < g.route.count(); ++si) {
                        const flowsim::RouteSeg& sg = g.route.seg(si);
                        if (!sg.is_virtual || sg.pts.size() < 3) continue;
                        double kmax = 0.0;
                        for (size_t pi = 1; pi + 1 < sg.pts.size(); ++pi) {
                            double h0 = sg.pts[pi - 1].h, h1 = sg.pts[pi + 1].h;
                            double dh = h1 - h0;
                            while (dh >  M_PI) dh -= 2.0 * M_PI;
                            while (dh < -M_PI) dh += 2.0 * M_PI;
                            double ds = std::hypot(sg.pts[pi + 1].x - sg.pts[pi - 1].x,
                                                   sg.pts[pi + 1].y - sg.pts[pi - 1].y);
                            if (ds > 1e-6) {
                                double k = std::fabs(dh / ds);
                                if (k > kmax) kmax = k;
                            }
                        }
                        LOG_INFO("flowsim",
                                 "  vseg[%d] s0=%.1f len=%.1fm pts=%d kappa_max=%.3f (R=%.1fm)",
                                 si, sg.s_start, sg.length, (int)sg.pts.size(),
                                 kmax, kmax > 1e-6 ? 1.0 / kmax : 1e9);
                        const flowsim::RefPathPoint& pa = sg.pts.front();
                        const flowsim::RefPathPoint& pb = sg.pts.back();
                        double dh_deg = (pb.h - pa.h) * 180.0 / M_PI;
                        while (dh_deg > 180.0)  dh_deg -= 360.0;
                        while (dh_deg < -180.0) dh_deg += 360.0;
                        LOG_INFO("flowsim",
                                 "    endpts: (%.1f,%.1f h=%.0f°) → (%.1f,%.1f h=%.0f°) chord=%.1fm dh=%.0f°",
                                 pa.x, pa.y, pa.h * 180.0 / M_PI,
                                 pb.x, pb.y, pb.h * 180.0 / M_PI,
                                 std::hypot(pb.x - pa.x, pb.y - pa.y), dh_deg);
                    }
                } else if (g.route.build(g.roads)) {
                    LOG_INFO("flowsim", "central route built: %d segments, %.0fm total",
                             g.route.count(), g.route.total_length());
                } else {
                    LOG_ERROR("flowsim",
                              "route build failed (A* and endpoint-chain both) — refusing to run a road network with no route");
                    return -1;
                }
                /* 压路建筑剔除（隧道上方建筑/数据瑕疵不参与碰撞） */
                filter_buildings_over_roads();
            } else {
                LOG_WARN("flowsim", "esmini load failed for %s — NPC AI falls back to lateral distance",
                         xodr.c_str());
                /* 离线排查指引：逐段验证链路（对齐 pipeline_check.py 的离线哲学）。
                 * 1) 手动生成 xodr 看报错：python3 tools/json_to_xodr.py <scenario> -o /tmp/t.xodr
                 * 2) 离线自检：cd build/modules/adas_nodes && ctest -R road_network
                 * 3) 预构建库格式：file lib/libesminiRMLib.so 必须是 ELF（Mach-O 交叉提交会晦涩失败） */
                LOG_WARN("flowsim",
                         "esmini 排查: 1) 手动转 xodr: python3 tools/json_to_xodr.py %s -o /tmp/t.xodr"
                         "  2) 离线自检: ctest -R road_network (build/modules/adas_nodes)"
                         "  3) 库格式: file lib/libesminiRMLib.so 应为 ELF",
                         g.scenario_file);
                LOG_ERROR("flowsim",
                          "esmini road network failed to load for '%s' — refusing to run a degraded world",
                          g.scenario_file);
                return -1;
            }
        } else {
            LOG_ERROR("flowsim",
                      "scenario→xodr conversion failed for '%s' — refusing to run without a road network",
                      g.scenario_file);
            return -1;
        }
    }


    /* --- D2-03 Prefer A: load sibling lanelet.osm once (dual-mode) ---
     * declared map_file/map_id + missing/load-fail -> startup FAIL.
     * no-osm road_network scenes -> keep synthesize + one-shot WARN. */
#if defined(KUN_HAS_LANELET2) && KUN_HAS_LANELET2
    if (g.scenario_file[0] != '\0') {
        bool declared = false;
        const std::string osm_path =
            flowsim_lm::resolve_lanelet_osm_path(g.scenario_file, &declared);
        if (declared) {
            try {
                if (osm_path.empty()) {
                    throw std::runtime_error("declared map but osm path empty");
                }
                std::ifstream _osm_probe(osm_path);
                if (!_osm_probe.good()) {
                    throw std::runtime_error("lanelet.osm missing: " + osm_path);
                }
                _osm_probe.close();
                g.lanelet_map = flowsim_lm::load_lanelet_map(osm_path);
                LOG_INFO("flowsim",
                         "D2-03 lanelet map loaded once: %zu lanelets from %s",
                         g.lanelet_map->laneletLayer.size(), osm_path.c_str());
            } catch (const std::exception& ex) {
                LOG_ERROR("flowsim",
                          "D2-03 lanelet load FAIL (declared osm): %s", ex.what());
                return -1;
            }
        } else if (!g.lanelet_synthesize_warned) {
            LOG_WARN("flowsim",
                     "D2-03: no map_file/map_id — using synthesize llt_id "
                     "(temporary; road_network-only scenes)");
            g.lanelet_synthesize_warned = true;
        }
    }
#endif

    /* 专项回归起点覆盖：route 构建后把 (start_s,start_d) 精确映射到世界
     * 坐标。无需复制/修改场景 JSON，可直接从施工区、路口或掉头前起跑。 */
    if (g.start_s >= 0.0 && g.route.ok() && g.roads_loaded) {
        int road_id = 0, route_idx = 0;
        double local_s = 0.0;
        g.route.locate(g.start_s, road_id, local_s, route_idx);
        flowsim::WorldPos wp;
        /* 未显式给 start_d：落最内侧本向车道（OpenDRIVE lane -1）中心。
         * 参考线 d=0 在双向路上是双黄线、在单向路上是最内侧车道内边界，
         * 都不是可行驶的车道中心；显式 start_d（含 0）保持原语义，
         * 供压线/边界专项回归使用。 */
        const flowsim::StartSpawnPos spawn =
            flowsim::start_spawn_pos(g.start_d_set, g.start_d);
        if (g.roads.frenet_to_world(road_id, spawn.lane_id, local_s, spawn.offset, wp)) {
            g.scenario->ego.x = wp.x;
            g.scenario->ego.y = wp.y;
            g.scenario->ego.z = wp.z;
            g.scenario->ego.has_z = true;
            g.scenario->ego.heading = wp.h;
            LOG_INFO("flowsim",
                     "start override: route_s=%.1f d=%.2f%s -> road=%d local_s=%.1f world=(%.1f,%.1f,%.1f h=%.2f)",
                     g.start_s,
                     g.start_d_set ? g.start_d : -0.5 * g.roads.lane_width(road_id, -1, local_s),
                     g.start_d_set ? "" : " (lane-1 center)",
                     road_id, local_s, wp.x, wp.y, wp.z, wp.h);
        } else {
            LOG_ERROR("flowsim", "start override failed: route_s=%.1f d=%.2f",
                      g.start_s, g.start_d);
            return -1;
        }
    }

    /* 填充 EntityPool（ego + actors + 红绿灯 + ETC 门架）。
     * 必须在 build_static_digest 之前——digest 的 traffic_lights 字段从 pool
     * 提取（位置/朝向/受控车道），早于 populate 会导致 sd.traffic_lights 为空，
     * ASCII 渲染看不到灯杆，闭环调试失效。 */
    /* 方向三：NPC 多 OD 链（必须在 populate 内 auto-spawn 之前建好）。 */
    build_npc_routes_from_scenario();

    populate_entities_from_scenario(g.scenario);

    /* 方向五：初始化指纹。只覆盖"由 seed 决定的启动期结果"（实体 id/类型/
     * 位置/朝向/路口转向意图/横向目标），不含后续动态轨迹。 */
    {
        uint64_t h = 1469598103934665603ULL;   /* FNV offset basis */
        auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
        auto q = [](double v) {
            /* ⑩ R3: 非有限/极端实体状态进 llround 是 UB；钳到可表示域，
             * 哈希仍确定（坏状态与好状态不会撞出同一量化值域外）。 */
            if (!std::isfinite(v)) v = 0.0;
            if (v > 9.0e15) v = 9.0e15;
            if (v < -9.0e15) v = -9.0e15;
            return (uint64_t)(int64_t)llround(v * 1000.0);
        };
        mix((uint64_t)g.random_seed);
        for (int i = 1; i < g.pool.size(); ++i) {
            const flowsim::Entity& e = g.pool[i];
            if (!e.active) continue;
            mix((uint64_t)e.id);
            mix((uint64_t)e.scenario_id);
            mix((uint64_t)(int)e.type);
            mix(q(e.x)); mix(q(e.y)); mix(q(e.heading));
            mix((uint64_t)(int)e.turn_intent);
            mix((uint64_t)(int)e.route_dir);
            mix(q(e.offset)); mix(q(e.target_offset));
            mix(q(e.target_vx));
        }
        g.init_fingerprint = h;
        g.scene_pub_cfg.init_fingerprint = h;
        LOG_INFO("flowsim", "init fingerprint: %016llx (seed=%u)",
                 (unsigned long long)h, g.random_seed);
    }

    /* 仿真基础层：几何变更时建一次静态 digest。
     * 放在 populate_entities_from_scenario 之后，使 traffic_light 实体的
     * 位置/朝向能被 build_static_digest 提取到 TrafficLightDigest.x/y/heading，
     * 供 ASCII 俯视渲染（render_ascii_overhead）画 G/Y/R 字符 + 静态 invariant
     * 检查（check_static_invariants）校验灯杆朝向。 */
    if (g.roads_loaded) {
        g.static_digest = flowsim::build_static_digest(g.roads, g.route, g.pool);
        LOG_INFO("flowsim", "static digest: %zu lanes, %zu markings, %zu traffic_lights",
                 g.static_digest.lanes.size(),
                 g.static_digest.markings.size(),
                 g.static_digest.traffic_lights.size());
        /* 静态 invariant：车道宽/边界自洽/标线/红绿灯朝向等 */
        auto static_inv = flowsim::check_static_invariants(g.static_digest);
        /* A-4b: 始终打印 passed/failed/warned 计数——旧行为只在 failed>0 时打印，
         * 让"所有检查都 passed"的正常路径看不到任何输出，无法判断 invariant
         * 是否真的在跑。改为无条件 LOG_INFO，失败时再补 LOG_WARN + stderr。 */
        LOG_INFO("flowsim", "static_invariant: %d passed, %d failed, %d warned",
                static_inv.passed, static_inv.failed, static_inv.warned);
        if (static_inv.failed > 0) {
            g.invariant_fail_count.fetch_add(static_inv.failed, std::memory_order_relaxed);
            if (!static_inv.details.empty()) {
                fprintf(stderr, "[flowsim::static_invariant]\n%s", static_inv.details.c_str());
            }
        }
    }

    /* ⑩ R2: 仿真时钟重置 + subscribe/advertise 推迟到 init 提交点。 */

    /* 填充 scene_pub_cfg：roads_loaded 之后才有 esmini 网络指针 */
    g.scene_pub_cfg.curve_start_x  = g.curve_start_x;
    g.scene_pub_cfg.curve_length_m = g.curve_length_m;
    g.scene_pub_cfg.curve_offset_m = g.curve_offset_m;
    g.scene_pub_cfg.lane_width     = g.lane_width;
    /* lane_count：从场景配置读取（scenario_loader 从 road_network.edges[0].lanes
     * 提取）。旧实现硬编码 2，导致 4 车道 straight_road / 3 车道 urban 段的
     * legacy scene_pub 路径（非 esmini）把 halfWidth 算成 3.5m 而非 7m，
     * 路灯/树等家具落到路面内。esmini 路径用 info.drivable_lanes 不受此影响。 */
    g.scene_pub_cfg.lane_count     = (g.scenario && g.scenario->road.lanes > 0)
                                     ? g.scenario->road.lanes : 2;
    g.scene_pub_cfg.roads          = g.roads_loaded ? &g.roads : nullptr;
    g.scene_pub_cfg.type_id        = SCENE_FRAME_TYPE_ID;
    /* Task 4：把场景 JSON 的 lighting 字段透传到 scene/frame topic，
     * 前端 scene3d.js 据此调整 AmbientLight/DirectionalLight/Bloom 阈值。 */
    g.scene_pub_cfg.lighting       = (int)g.scenario->lighting;
    g.scene_pub_cfg.weather        = g.scenario->weather;
    g.scene_pub_cfg.visibility_m   = g.scenario->visibility_m;
    g.scene_pub_cfg.scenario_name  = g.scenario->name;
    /* 道路类型：从 road_network.edges[0].type 提取（如 viaduct_highway），
     * 用于前端识别场景类型并选择对应的渲染模式。 */
    if (g.scenario->road.type[0]) {
        g.scene_pub_cfg.road_type = g.scenario->road.type;
    }

    /* 施工区：把 scenario 定义拷入 scene_pub_cfg，每帧透传给前端渲染
     * （后端单一事实源，取代前端"道路末端 30m"自算逻辑）。 */
    g.scene_pub_cfg.construction_zones.clear();
    for (int z = 0; z < g.scenario->construction_zone_count; ++z) {
        const ScenarioConstructionZone* cz = &g.scenario->construction_zones[z];
        flowsim::ScenePubConstructionZone pz;
        pz.id     = cz->id;
        pz.x      = cz->x;
        pz.y      = cz->y;
        pz.length = cz->length;
        pz.width  = cz->width;
        g.scene_pub_cfg.construction_zones.push_back(pz);
    }

    /* 局部湿滑摩擦区：把 scenario 定义拷入 scene_pub_cfg，每帧透传给前端渲染 */
    g.scene_pub_cfg.friction_zones.clear();
    for (int z = 0; z < g.scenario->friction_zone_count; ++z) {
        const ScenarioFrictionZone* fz = &g.scenario->friction_zones[z];
        flowsim::ScenePubFrictionZone pz;
        pz.x_min    = fz->x_min;
        pz.x_max    = fz->x_max;
        pz.y_min    = fz->y_min;
        pz.y_max    = fz->y_max;
        pz.mu_scale = fz->mu_scale;
        pz.surface  = fz->surface;
        g.scene_pub_cfg.friction_zones.push_back(pz);
    }

    /* 泊车目标（Milestone M3 开放空间泊车）：把 scenario 定义拷入 scene_pub_cfg */
    if (g.scenario && g.scenario->parking_goal.enabled) {
        g.scene_pub_cfg.parking_goal.enabled = true;
        g.scene_pub_cfg.parking_goal.x = g.scenario->parking_goal.x;
        g.scene_pub_cfg.parking_goal.y = g.scenario->parking_goal.y;
        g.scene_pub_cfg.parking_goal.z = g.scenario->parking_goal.z;
        g.scene_pub_cfg.parking_goal.heading = g.scenario->parking_goal.heading;
        g.scene_pub_cfg.parking_goal.width = g.scenario->parking_goal.width;
        g.scene_pub_cfg.parking_goal.length = g.scenario->parking_goal.length;
    }
    if (g.scenario && g.scenario->park_out.enabled) {
        g.scene_pub_cfg.park_out.enabled = true;
        g.scene_pub_cfg.park_out.slot_x = g.scenario->park_out.slot_x;
        g.scene_pub_cfg.park_out.slot_y = g.scenario->park_out.slot_y;
        g.scene_pub_cfg.park_out.slot_z = g.scenario->park_out.slot_z;
        g.scene_pub_cfg.park_out.slot_heading = g.scenario->park_out.slot_heading;
        g.scene_pub_cfg.park_out.exit_x = g.scenario->park_out.exit_x;
        g.scene_pub_cfg.park_out.exit_y = g.scenario->park_out.exit_y;
        g.scene_pub_cfg.park_out.exit_z = g.scenario->park_out.exit_z;
        g.scene_pub_cfg.park_out.exit_heading = g.scenario->park_out.exit_heading;
        g.scene_pub_cfg.park_out.corridor_width = g.scenario->park_out.corridor_width;
    }
    if (g.scenario) {
        g.scene_pub_cfg.commute_return = g.scenario->commute_return;
    }
    if (g.scenario && g.scenario->parking_slot_count > 0) {
        g.scene_pub_cfg.parking_slots.clear();
        for (int si = 0; si < g.scenario->parking_slot_count; ++si) {
            const auto& ps = g.scenario->parking_slots[si];
            flowsim::ScenePubConfig::ScenePubParkingSlot out_ps;
            out_ps.id = ps.id;
            out_ps.x = ps.x;
            out_ps.y = ps.y;
            out_ps.z = ps.z;
            out_ps.heading = ps.heading;
            out_ps.width = ps.width;
            out_ps.length = ps.length;
            g.scene_pub_cfg.parking_slots.push_back(out_ps);
        }
    }
    /* ── WorldEngine: 单一权威程序化 3D/物理/感知世界编译器 ── */
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
    std::vector<flowsim::StaticBoxObstacle> jolt_obs;
#endif
    {
        flowsim::WorldEngineInput wg_in;
        const char* rn_ptr = nullptr;
        if (g.roads_loaded) {
            const std::string& esmini_rn = flowsim::ensure_road_network_json(g.scene_pub_cfg);
            if (!esmini_rn.empty()) rn_ptr = esmini_rn.c_str();
        }
        if (!rn_ptr && g.scenario && g.scenario->road_network_json &&
            g.scenario->road_network_json[0]) {
            rn_ptr = g.scenario->road_network_json;
        }
        wg_in.road_network_json = rn_ptr;
        wg_in.scenario_file_path = g.scenario_file[0] ? g.scenario_file : nullptr;
        wg_in.random_seed = g.random_seed;
        wg_in.manual_buildings = g.buildings;

        if (g.scenario) {
            for (int gi = 0; gi < g.scenario->etc_gate_count; ++gi) {
                const auto& eg = g.scenario->etc_gates[gi];
                wg_in.etc_gates.push_back({eg.x, eg.y, eg.z, eg.heading});
            }
            for (int si = 0; si < g.scenario->parking_slot_count; ++si) {
                const auto& ps = g.scenario->parking_slots[si];
                wg_in.parking_slots.push_back({ps.id, ps.x, ps.y, ps.z, ps.heading, ps.width, ps.length});
            }
            if (g.scenario->parking_goal.enabled) {
                wg_in.has_parking_goal = true;
                wg_in.parking_goal = {
                    -1, g.scenario->parking_goal.x, g.scenario->parking_goal.y,
                    g.scenario->parking_goal.z, g.scenario->parking_goal.heading,
                    g.scenario->parking_goal.width, g.scenario->parking_goal.length
                };
            }
            if (g.scenario->park_out.enabled) {
                wg_in.park_out.enabled = true;
                wg_in.park_out.slot_x = g.scenario->park_out.slot_x;
                wg_in.park_out.slot_y = g.scenario->park_out.slot_y;
                wg_in.park_out.slot_z = g.scenario->park_out.slot_z;
                wg_in.park_out.slot_heading = g.scenario->park_out.slot_heading;
                wg_in.park_out.exit_x = g.scenario->park_out.exit_x;
                wg_in.park_out.exit_y = g.scenario->park_out.exit_y;
                wg_in.park_out.exit_z = g.scenario->park_out.exit_z;
                wg_in.park_out.exit_heading = g.scenario->park_out.exit_heading;
                wg_in.park_out.corridor_width = g.scenario->park_out.corridor_width;
            }
        }
        for (int ei = 1; ei < g.pool.size(); ++ei) {
            const auto& ent = g.pool[ei];
            if (ent.active && ent.type == flowsim::EntityType::TrafficLight) {
                wg_in.traffic_lights.push_back({ent.id, ent.x, ent.y, ent.z, ent.heading});
            }
        }

        flowsim::WorldLayout world_layout = flowsim::compile_world(wg_in);

        /* 二次 esmini Frenet 精裁（防止复杂拓扑重叠处伸入行车道） */
        if (g.roads_loaded) {
            auto hits_esmini_road = [&](double fx, double fy, double fz, double margin) -> bool {
                flowsim::FrenetPos fp{};
                if (!g.roads.world_to_frenet(fx, fy, fp, fz)) return false;
                flowsim::WorldPos wp{};
                if (!g.roads.frenet_to_world(fp.road_id, 0, fp.s, 0.0, wp)) return false;
                if (std::fabs(fz - wp.z) > 2.5) return false;
                int nlanes = g.roads.drivable_lane_count(fp.road_id, fp.s);
                double lw = g.roads.lane_width(fp.road_id, 0, fp.s);
                if (lw < 1.0) lw = 3.5;
                double half_w = std::max(1, nlanes) * lw * 0.5 + margin;
                return std::hypot(fx - wp.x, fy - wp.y) < half_w;
            };
            world_layout.poles.erase(
                std::remove_if(world_layout.poles.begin(), world_layout.poles.end(),
                    [&](const flowsim::WorldPole& p) { return hits_esmini_road(p.x, p.y, p.z, 0.4); }),
                world_layout.poles.end());
            world_layout.trees.erase(
                std::remove_if(world_layout.trees.begin(), world_layout.trees.end(),
                    [&](const flowsim::WorldTree& t) { return hits_esmini_road(t.x, t.y, t.z, 1.0); }),
                world_layout.trees.end());
            world_layout.signs.erase(
                std::remove_if(world_layout.signs.begin(), world_layout.signs.end(),
                    [&](const flowsim::WorldSign& s) { return hits_esmini_road(s.x, s.y, s.z, 0.4); }),
                world_layout.signs.end());
            world_layout.colliders.erase(
                std::remove_if(world_layout.colliders.begin(), world_layout.colliders.end(),
                    [&](const flowsim::WorldCollider& c) {
                        if (c.kind != "pole" && c.kind != "tree" && c.kind != "sign") return false;
                        double margin = (c.kind == "tree") ? 1.0 : 0.4;
                        return hits_esmini_road(c.x, c.y, c.z, margin);
                    }),
                world_layout.colliders.end());
            world_layout.sanity.poles = static_cast<int>(world_layout.poles.size());
            world_layout.sanity.trees = static_cast<int>(world_layout.trees.size());
            world_layout.sanity.signs = static_cast<int>(world_layout.signs.size());
            world_layout.sanity.colliders = static_cast<int>(world_layout.colliders.size());
        }

        const char* wl_path = std::getenv("FLOW_WORLD_LAYOUT_FILE");
        if (!wl_path || !wl_path[0]) wl_path = "/tmp/flow_world_layout.json";
        if (flowsim::write_world_layout_json(world_layout, wl_path)) {
            g.scene_pub_cfg.world_layout_hash = world_layout.world_hash;
            /* ⑩ R2: 记录已写路径，提交点前被拒绝时回滚删除，不留
             * 已拒绝世界的 layout 证据。 */
            g.world_layout_written_path = wl_path;
        } else {
            LOG_WARN("flowsim", "failed to write world layout JSON to %s", wl_path);
        }

        g.facility_obstacles.clear();
        g.scene_pub_cfg.facilities.clear();
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
        jolt_obs.reserve(world_layout.colliders.size());
#endif
        for (const auto& c : world_layout.colliders) {
            if (flowsim::is_perception_facility_collider(c)) {
                g.facility_obstacles.push_back({
                    c.x, c.y, c.z, c.len, c.wid, c.heading, c.kind, c.height, c.is_cylinder
                });
                flowsim::ScenePubConfig::ScenePubFacility pf;
                pf.kind = c.kind;
                pf.x = c.x;
                pf.y = c.y;
                pf.z = c.z;
                pf.length = c.len;
                pf.width = c.wid;
                pf.height = c.height;
                pf.heading = c.heading;
                g.scene_pub_cfg.facilities.push_back(std::move(pf));
            }
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
            if (flowsim::is_jolt_static_collider(c)) {
                flowsim::StaticBoxObstacle o;
                o.x = c.x;
                o.y = c.y;
                o.z = c.z;
                o.len = c.len;
                o.wid = c.wid;
                o.height = c.height;
                o.heading = c.heading;
                o.kind = c.kind;
                o.is_cylinder = c.is_cylinder;
                jolt_obs.push_back(std::move(o));
            }
#endif
        }

        LOG_INFO("flowsim",
                 "[world_engine] preset=%s hash=%s poles=%d trees=%d barriers=%d piers=%d signs=%d furniture=%d bldgs=%d props=%d colliders=%d (%.2fms)",
                 world_layout.preset.c_str(), world_layout.world_hash.c_str(),
                 world_layout.sanity.poles, world_layout.sanity.trees,
                 world_layout.sanity.barrier_posts, world_layout.sanity.piers,
                 world_layout.sanity.signs, world_layout.sanity.furniture,
                 world_layout.sanity.buildings, world_layout.sanity.props,
                 world_layout.sanity.colliders, world_layout.sanity.compile_ms);
    }

#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
    if (strcmp(g.physics_model, "jolt3d") == 0) {
        g.physics_world.build_static_world(
            g.roads_loaded ? &g.roads : nullptr,
            g.scenario,
            g.buildings,
            jolt_obs);
        g.gate_physics_handles.clear();
        g.gate_entity_indices.clear();
        for (int gi = 0; gi < g.pool.size(); ++gi) {
            const flowsim::Entity& ge = g.pool[gi];
            if (!ge.active || ge.type != flowsim::EntityType::ETCGate) continue;
            bool open = (ge.phase_state == 2 || ge.phase_timer >= 0.85);
            int gh = g.physics_world.add_gate_barrier(
                ge.x, ge.y, ge.z, 0.5, 3.6, 1.3, ge.heading, gi);
            if (gh >= 0 && open) {
                g.physics_world.set_gate_open(gh, true);
            }
            g.gate_physics_handles.push_back(gh);
            g.gate_entity_indices.push_back(gi);
        }
        if (g.pool.size() > 0 && g.pool[0].active) {
            g.physics_world.register_ego(g.pool[0], /*abs_enabled=*/true);
        }
        g.physics_world.sync_npcs_from_pool(g.pool, 0.0);
        LOG_INFO("flowsim",
                 "Jolt 3D physics world initialized: bodies=%d, gates=%zu, obstacles=%zu, buildings=%zu",
                 g.physics_world.body_count(), g.gate_physics_handles.size(),
                 jolt_obs.size(), g.buildings.size());
    }
#else
    if (strcmp(g.physics_model, "jolt3d") == 0) {
        /* params/env 两路都已校验可用性，走到这里说明口径被绕过 —— 拒绝，
         * 不静默 kinematic（⑩ fail-closed）。 */
        LOG_ERROR("flowsim", "physics_model=jolt3d unavailable without FLOW_HAS_JOLT — refusing to silently run kinematic");
        if (!g.world_layout_written_path.empty())
            remove(g.world_layout_written_path.c_str());
        return -1;
    }
#endif

    /* 构造协程任务（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "flowsim");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = flowsim_create(&tcfg, bus);
    if (!g.task_wrapper) {
        if (!g.world_layout_written_path.empty())
            remove(g.world_layout_written_path.c_str());
        return -1;
    }
    g.task_wrapper->impl->set_params(transport);
    s_plugin.taskbase = flowsim_get_base(g.task_wrapper);

    if (g.deterministic_dump_path[0]) {
        g.deterministic_dump = fopen(g.deterministic_dump_path, "w");
        if (!g.deterministic_dump) {
            /* 声明了 dump 却打不开：确定性门禁的证据面不存在，拒绝启动
             * 而不是 WARN 后让门禁靠文件缺失兜底（⑩ fail-closed）。
             * ⑩ R2: 此刻尚未 subscribe/advertise/应用 fault_inject，
             * 回滚只需销毁任务 + 删除已写 layout。 */
            LOG_ERROR("flowsim", "cannot open deterministic dump '%s' — refusing to start",
                      g.deterministic_dump_path);
            flowsim_destroy(g.task_wrapper);
            g.task_wrapper = nullptr;
            s_plugin.taskbase = nullptr;
            if (!g.world_layout_written_path.empty())
                remove(g.world_layout_written_path.c_str());
            return -1;
        } else {
            LOG_INFO("flowsim", "deterministic dump → %s", g.deterministic_dump_path);
        }
    }

    /* ── ⑩ R2/R4 init 提交点 ──
     * 到这里全部校验已通过，才产生对外副作用。顺序按可回滚性排：
     * fault → subscribe → advertise（逐个短路，首败后不再继续注册）
     * → buildings 广播 → environment 文件删除 → 时钟重置。后三者不可
     * 撤回（广播已见/文件已删/时钟已重置），故只在前面全成后执行；
     * advertise 注册表无 unadvertise API，失败时已注册项残留——宣称
     * 口径是「拒绝 + 本地所有权回滚」，不是外部状态全撤回。 */
    int commit_rc = 0;
    const char* commit_what = "";
    auto commit_check = [&](const char* what, int rc) {
        if (rc != 0 && commit_rc == 0) { commit_rc = rc; commit_what = what; }
    };
    /* 场景声明的失效注入（L3-P2）：env 是显式人工覆盖、优先级更高，
     * 覆盖时 marker 记 source=env，evaluator 对声明场景判
     * INCONCLUSIVE（声明的失效没跑），不冒充。 */
    if (fault_inject_enabled()) {
        g.bound_fault_source = 2;
        g.bound_fault_applied = fault_inject_rule_count();
        if (g.scenario && g.scenario->fault_injection[0])
            LOG_WARN("flowsim", "scenario-declared fault injection '%s' NOT "
                     "applied — FLOW_FAULT_INJECT env override is active",
                     g.scenario->fault_injection);
    } else if (g.scenario && g.scenario->fault_injection[0]) {
        int declared_segments = 0;
        fault_spec_valid(g.scenario->fault_injection, &declared_segments);
        /* ⑩ R18: fault epoch 锚与计时起点同刻捕获——
         * fault_inject_init 的 start_us 是 after_ms 的
         * 计时原点，锚取同一时刻的 realtime（monitor
         * timestamp 尺度）与 monotonic（单调源尺度）
         * 墙钟秒进 marker，evaluator 按锚定位证据，
         * 不再拿 monitor 首样本当原点（首帧滞后无界，
         * 窗口会被整体平移滞后量）。 */
        const uint64_t fault_start_us = clock_now_us();
        g.bound_fault_start_unix_s =
            (double)clock_now_realtime_us() / 1000000.0;
        g.bound_fault_start_mono_s =
            (double)clock_now_monotonic_wall_us() / 1000000.0;
        const int nfi = fault_inject_init(g.scenario->fault_injection,
                                          fault_start_us);
        g.bound_fault_declared = declared_segments;
        g.bound_fault_applied = nfi > 0 ? nfi : 0;
        g.bound_fault_source = 1;
        if (nfi != declared_segments) {
            LOG_ERROR("flowsim", "scenario-declared fault injection "
                      "applied %d of %d declared rule(s) — refusing",
                      nfi, declared_segments);
            commit_check("fault_inject", -1);
            if (nfi > 0) g.fault_applied_by_us = true;
        } else {
            g.fault_applied_by_us = true;
            LOG_WARN("flowsim", "scenario-declared fault injection ACTIVE: "
                     "%d rule(s) from '%s'", nfi, g.scenario->name);
        }
    }
    if (commit_rc == 0) {
        commit_check("subscribe control/cmd",
                     transport_subscribe(transport, TOPIC_CONTROL_CMD,
                                         on_control_cmd, nullptr));
        if (commit_rc == 0) g.subscribed_control = true;
    }
    /* advertise 逐个短路：首个失败后其余不再执行（⑩ R4，旧口径
     * commit_check 只记首败、其余 advertise 照常注册）。 */
    auto adv = [&](const char* what, auto&& fn) {
        if (commit_rc == 0) commit_check(what, fn());
    };
    if (discovery) adv("discovery control/cmd", [&] {
        return discovery_advertise(discovery, TOPIC_CONTROL_CMD,
                                   CONTROL_CMD_TYPE_ID, CAP_SUBSCRIBER, 0); });
    adv("advertise vehicle/state", [&] {
        return transport_advertise(transport, TOPIC_VEHICLE_STATE,
                                   VEHICLE_STATE_TYPE_ID); });
    if (discovery) adv("discovery vehicle/state", [&] {
        return discovery_advertise(discovery, TOPIC_VEHICLE_STATE,
                                   VEHICLE_STATE_TYPE_ID, CAP_PUBLISHER, 20.0); });
    adv("advertise localization/lane_match", [&] {
        return transport_advertise(transport, TOPIC_LOCALIZATION_LANE_MATCH, 0u); });
    if (discovery) adv("discovery localization/lane_match", [&] {
        return discovery_advertise(discovery, TOPIC_LOCALIZATION_LANE_MATCH, 0u,
                                   CAP_PUBLISHER, 20.0); });
    adv("advertise road/geometry", [&] {
        return transport_advertise(transport, TOPIC_ROAD_GEOMETRY,
                                   ROAD_GEOMETRY_TYPE_ID); });
    if (discovery) adv("discovery road/geometry", [&] {
        return discovery_advertise(discovery, TOPIC_ROAD_GEOMETRY,
                                   ROAD_GEOMETRY_TYPE_ID, CAP_PUBLISHER, 1.0); });
    adv("advertise road/traffic_lights", [&] {
        return transport_advertise(transport, TOPIC_ROAD_TRAFFIC_LIGHTS,
                                   ROAD_TRAFFIC_LIGHTS_TYPE_ID); });
    adv("advertise sim/tick", [&] {
        return transport_advertise(transport, TOPIC_SIM_TICK, SIM_TICK_TYPE_ID); });
    adv("advertise sim/collision", [&] {
        return transport_advertise(transport, TOPIC_SIM_COLLISION,
                                   SIM_COLLISION_TYPE_ID); });
    adv("advertise scene/frame", [&] {
        return transport_advertise(transport, TOPIC_SCENE_FRAME,
                                   SCENE_FRAME_TYPE_ID); });
    if (discovery) adv("discovery scene/frame", [&] {
        return discovery_advertise(discovery, TOPIC_SCENE_FRAME,
                                   SCENE_FRAME_TYPE_ID, CAP_PUBLISHER, 20.0); });
    adv("advertise environment/state", [&] {
        return transport_advertise(transport, TOPIC_ENVIRONMENT_STATE,
                                   ENVIRONMENT_STATE_TYPE_ID); });
    if (discovery) adv("discovery environment/state", [&] {
        return discovery_advertise(discovery, TOPIC_ENVIRONMENT_STATE,
                                   ENVIRONMENT_STATE_TYPE_ID, CAP_PUBLISHER, 2.0); });
    if (commit_rc == 0 && !g.buildings_broadcast_json.empty()) {
        commit_check("publish world/buildings",
                     transport_publish(g.transport, TOPIC_WORLD_BUILDINGS,
                          (const uint8_t*)g.buildings_broadcast_json.c_str(),
                          (uint32_t)g.buildings_broadcast_json.size() + 1));
    }
    if (commit_rc != 0) {
        LOG_ERROR("flowsim", "init commit failed at %s (rc=%d) — refusing, "
                  "rolling back local ownership (fault/subscription/task/"
                  "dump/layout); already-registered advertises cannot be "
                  "unregistered", commit_what, commit_rc);
        if (g.fault_applied_by_us) {
            fault_inject_clear();
            g.fault_applied_by_us = false;
        }
        if (g.subscribed_control) {
            transport_unsubscribe(transport, TOPIC_CONTROL_CMD, on_control_cmd);
            g.subscribed_control = false;
        }
        close_deterministic_dump(false);
        flowsim_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
        s_plugin.taskbase = nullptr;
        if (!g.world_layout_written_path.empty())
            remove(g.world_layout_written_path.c_str());
        return -1;
    }
    /* 不可撤回动作只在提交全成后：environment 文件删除 + 时钟重置。 */
    {
        char environment_path[512];
        if (game_path(environment_path, sizeof(environment_path),
                      "flow_environment.json")) {
            remove(environment_path);
        }
    }
    if (clock_is_sim_mode()) {
        clock_set_sim_time(0);
        clock_set_step_us(FLOWSIM_DT_US);
        g.sim_start_us = 0;
    } else {
        g.sim_start_us = clock_now_us();
    }

    /* marker 绑定的场景身份快照（cleanup 时 scenario 已可能被释放顺序
     * 影响，提前钉死）。无场景模式 name="(default)"、actors/roads=0，
     * evaluator 对声明场景要求 name/actors 对账、roads>0。 */
    std::snprintf(g.bound_scenario_name, sizeof(g.bound_scenario_name), "%s",
                  g.scenario_file[0] && g.scenario->name[0]
                      ? g.scenario->name : "(default)");
    g.bound_actor_count = g.scenario_file[0] ? g.scenario->actor_count : 0;
    g.bound_road_count = g.roads_loaded ? g.roads.road_count() : 0;
    g.init_committed = true;

    LOG_INFO("flowsim", "initialized (scenario=%s, actors=%d, traffic_lights=%d, esmini=%s)",
             g.scenario_file[0] ? g.scenario_file : "(default)",
             g.scenario->actor_count,
             g.scenario->traffic_light_count,
             g.roads_loaded ? "on" : "off");
    return 0;
}

static int flowsim_start(void) {
    if (!g.task_wrapper || !g.init_committed) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        /* ⑩ R2: start 失败不再假成功——不 announce、不报 started、
         * cleanup 不打印 [INV] marker，evaluator 据此判 FAIL。
         * launcher 目前忽略 start 返回值（⑥ 面），诚实信号先在这里立住。 */
        LOG_ERROR("flowsim", "node_start_managed failed: %d — not announcing, world did not start", rc);
        return -1;
    }
    g.started_ok = true;
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("flowsim", "started (managed mode)");
    return 0;
}

static void flowsim_stop(void) {
    if (g.task_wrapper) {
        flowsim_stop(&g.task_wrapper->base);  /* 宏生成：设 impl->set_stop() */
    }
}

static void flowsim_cleanup(void) {
    /* 先销毁包装器（task_start 创建的线程在 execute 返回后自动退出，
     * flowsim_destroy 会 delete impl + free 包装器内存） */
    if (g.task_wrapper) {
        flowsim_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    /* P2-7: invariant 失败汇总 marker。demo_evaluator.py 扫描此 marker
     * 把 invariant 失败升级为 FAIL。demo.sh 实时监控也通过 [INV] 标签
     * 展示失败详情。此处打印汇总（含 total=0 的正常路径，便于确认 invariant
     * 确实跑了）。 */
    uint32_t inv_fails = g.invariant_fail_count.load(std::memory_order_relaxed);
    /* ⑩ R4: marker 前先关 dump、抓 fault 丢弃计数——dump 写失败与
     * fault 实际发生都进 marker 证据，evaluator 不再靠 health/日志猜。 */
    const uint64_t fault_dropped = fault_inject_dropped_count();
    /* ⑩ R5: 逐规则 dropped 归因进 marker——多规则总数掩盖单条
     * 未发生/沉默 topic，evaluator 按规则对账。 */
    std::string fault_by_rule;
    for (int i = 0; i < fault_inject_rule_count(); i++) {
        if (i) fault_by_rule += ',';
        fault_by_rule += std::to_string(
            (unsigned long long)fault_inject_rule_dropped_count(i));
    }
    if (fault_by_rule.empty()) fault_by_rule = "0";
    close_deterministic_dump(g.started_ok);
    if (g.init_committed && g.started_ok) {
        fprintf(stderr,
                "[INV] summary total=%u scenario=%s actors=%d roads=%d "
                "fault_declared=%d fault_applied=%d fault_source=%s "
                "fault_dropped=%llu dump_declared=%d dump_failed=%d "
                "dump_rows=%llu fault_dropped_by_rule=%s "
                "fault_start_unix_s=%.6f fault_start_mono_s=%.6f "
                "(spatial+motion+temporal)\n",
                inv_fails, g.bound_scenario_name, g.bound_actor_count,
                g.bound_road_count, g.bound_fault_declared,
                g.bound_fault_applied,
                g.bound_fault_source == 1 ? "scenario"
                    : (g.bound_fault_source == 2 ? "env" : "none"),
                (unsigned long long)fault_dropped,
                g.deterministic_dump_path[0] ? 1 : 0,
                g.deterministic_dump_failed ? 1 : 0,
                (unsigned long long)g.deterministic_dump_rows,
                fault_by_rule.c_str(),
                g.bound_fault_start_unix_s,
                g.bound_fault_start_mono_s);
    } else {
        LOG_ERROR("flowsim",
                  "cleanup without committed+started world (committed=%d started=%d) "
                  "— no [INV] summary marker emitted",
                  g.init_committed ? 1 : 0, g.started_ok ? 1 : 0);
    }
    fflush(stderr);
    /* 回滚本节点应用的全局失效注入与订阅，不留给下一趟/其余节点。 */
    if (g.fault_applied_by_us) {
        fault_inject_clear();
        g.fault_applied_by_us = false;
    }
    if (g.subscribed_control && g.transport) {
        transport_unsubscribe(g.transport, TOPIC_CONTROL_CMD, on_control_cmd);
        g.subscribed_control = false;
    }
    /* 在 RM_Close 之前释放所有 entity 的 road_pos handle。
     * g.pool/Entity 是静态对象，dlclose 后它们的 dtor 还会跑一次，
     * 若 RoadPosition::handle_ 仍有效，dtor 调 RM_DeletePosition 时
     * RM 已经 close → crash (SIGABRT)。先把所有 handle 清零，dtor
     * 就变成 no-op。 */
    for (int i = 0; i < flowsim::MAX_ENTITIES; ++i) {
        g.pool[i].road_pos = flowsim::RoadPosition{};
    }
#if defined(FLOW_HAS_JOLT) && FLOW_HAS_JOLT
    g.physics_world.reset();
    g.gate_physics_handles.clear();
    g.gate_entity_indices.clear();
#endif
    g.roads.release();
    g.roads_loaded = false;
    if (g.scenario) {
        scenario_free(g.scenario);
        g.scenario = nullptr;
    }
    g.pool.clear();
    /* cleanup 后所有权释放，允许下一次 init（R3 re-init 状态机）。 */
    g.init_committed = false;
    g.started_ok = false;
    LOG_INFO("flowsim", "cleanup done");
}

static int flowsim_health(void) {
    if (g.deterministic_dump_failed) return 1;
    return (g.cycle > 0) ? 0 : 1;
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "flowsim",
    "2.0.0",
    "FlowSim v2 simulation world (C++ flowcoro + esmini RoadManager)",
    s_inputs,
    s_outputs,
    flowsim_init,
    flowsim_start,
    flowsim_stop,
    flowsim_cleanup,
    flowsim_health,
    nullptr,  /* taskbase: 在 init() 中通过 flowsim_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
