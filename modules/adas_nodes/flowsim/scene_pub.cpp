/**
 * scene_pub.cpp — scene/frame topic 发布实现
 *
 * 把 EntityPool 当前状态 + 道路网络快照序列化成 JSON，发布到 scene/frame topic。
 * 设计文档 §6.3 约定的 JSON 帧格式，20Hz 与仿真 tick 一致。
 *
 * 关键设计：
 *   - 道路网络采样：若 esmini RoadManager 已加载，按 road 索引遍历，每条 road 在
 *     参考线（lane_id=0, offset=0）上等距采样 N 点，输出为 nodes [[x,y,z],...]
 *     给前端用 CatmullRomCurve3 渲染。esmini 未加载时退化为单条直/弯道 edge，
 *     端点用 road_geometry.h 的 road_center_y() 计算，z 恒为 0（C-5 统一 schema）。
 *   - 实体序列化：按 EntityType 分发到不同字段集合，事件触发器（TL/ETCGate）
 *     只发可视化必需字段，避免每帧冗余传输。
 *   - cJSON 内存管理：所有 cJSON 节点最终由 cJSON_Delete(root) 递归释放，
 *     打印结果 free(s) 显式释放 cJSON_PrintUnformatted 的返回字符串。
 */

#include "scene_pub.h"
#include "traffic_light.h"
#include "road_geometry.h"   /* road_center_y / road_center_heading */
#include "transport.h"
#include "logger.h"

#include <cjson/cJSON.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace flowsim {

namespace {

/* ── 类型/状态 → JSON 字符串 ─────────────────────────────────── */

const char* entity_type_str(EntityType t) {
    switch (t) {
        case EntityType::Ego:         return "ego";
        case EntityType::Car:         return "car";
        case EntityType::SUV:         return "suv";
        case EntityType::Truck:       return "truck";
        case EntityType::Pedestrian:  return "pedestrian";
        case EntityType::TrafficLight:return "tl";
        case EntityType::ETCGate:     return "etc_gate";
        case EntityType::StopLine:    return "stop_line";
        case EntityType::UnknownStatic:return "unknown_static";
        default:                      return "unknown";
    }
}

const char* npc_state_str(NpcState s) {
    switch (s) {
        case NpcState::Cruise:     return "cruise";
        case NpcState::Follow:     return "follow";
        case NpcState::StopForTL:  return "stop_for_tl";
        case NpcState::LaneChange: return "lane_change";
        case NpcState::CutIn:      return "cutin";
        case NpcState::Stopped:    return "stopped";
        case NpcState::Yield:      return "yield";
        default:                   return "cruise";
    }
}

const char* tl_phase_str(int phase_state) {
    /* phase_state 与 TLPhase 枚举一致（scene_events.h）。 */
    switch (phase_state) {
        case TL_GREEN:          return "green";
        case TL_FLASHING_GREEN: return "flashing_green";
        case TL_YELLOW:         return "yellow";
        case TL_RED:            return "red";
        default: return "green";
    }
}

const char* etc_gate_state_by_phase(int ps) {
    /* ETC 抬杆状态：0=closed 1=opening 2=open */
    switch (ps) {
        case 0:  return "closed";
        case 1:  return "opening";
        case 2:  return "open";
        default: return "closed";
    }
}

/* ── 道路网络采样 ─────────────────────────────────────────────── */

/* 每条 road 沿参考线采样的节点数（按道路长度自适应，~25m 一点）。
 * 前端用 CatmullRomCurve3 平滑插值、评估器 demo_evaluator 用弦长算出路沿偏差，
 * 两者都直接消费这份 nodes —— 点太少（旧固定 8 点）在长弯道（如 curve_road
 * 3000m S 弯）上会采样过疏：前端 CR 过 8 点严重过冲、评估器弦长偏离真值
 * ~14m → 车明明在车道里却被判 road departure（2026-08-04 实测）。
 * 25m 间距下 R≈500m 的 sagitta <0.2m，render/physics/evaluator 三方一致。 */
static int road_nodes_per_edge(double length_m) {
    int n = (int)(length_m / 25.0) + 1;
    if (n < 8) n = 8;
    if (n > 128) n = 128;
    return n;
}

/* 无 esmini 时单条 legacy 道路的端点采样数（弯道用更多点保证平滑）。 */
constexpr int LEGACY_ROAD_NODES = 8;

/**
 * 从 esmini RoadManager 采样一条道路的参考线节点。
 * @param roads   esmini 网络封装（非 const：frenet_to_world 会更新内部 position 状态）
 * @param index   道路索引 [0, roads.road_count())
 * @param nodes   输出 [x,y,z] 三元组数组（追加到末尾），z 为道路 elevation
 * @return true 成功采样；false 表示道路不存在或采样失败
 */
bool sample_road_nodes(FlowRoadNetwork& roads, int index,
                       cJSON* nodes_array) {
    RoadInfo info;
    if (!roads.road_info(index, info) || info.length <= 0) return false;

    /* 沿 s 等距采样：lane_id=0（参考线）, offset=0 */
    const int n_nodes = road_nodes_per_edge(info.length);
    for (int i = 0; i < n_nodes; ++i) {
        double s = info.length * (double)i / (n_nodes - 1);
        WorldPos w;
        if (!roads.frenet_to_world(info.id, 0, s, 0.0, w)) {
            /* 中途采样失败：用最后成功点占位，保证 nodes 数组等长 */
            w.x = 0; w.y = 0; w.z = 0;
        }
        cJSON* pt = cJSON_CreateArray();
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(w.x));
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(w.y));
        /* 第三元素 z 是道路 elevation（高架高度）。平地场景恒为 0，
         * 与旧版 [x,y] 二元组前端读取 nodes[ni][2] || 0 完全兼容。 */
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(w.z));
        cJSON_AddItemToArray(nodes_array, pt);
    }
    return true;
}

/**
 * 旧场景几何（curve_start_x/length/offset）→ 单条 edge 的节点采样。
 * 弯道段用 smoothstep 参数化，在 [curve_start_x, curve_start_x+length] 上等距采样，
 * 每点 y = road_center_y(x)。直道（curve_length_m<=0）只输出起点+终点。
 *
 * 道路总长 = max(curve_start_x + curve_length_m, 200m)，保证 ego 行进过程中
 * 总有道路可渲（旧场景无显式 length 字段，按场景 actor 的 x 范围外推 200m 即可）。
 */
void sample_legacy_road_nodes(const ScenePubConfig& cfg, cJSON* nodes_array) {
    double total_len = cfg.curve_start_x + cfg.curve_length_m;
    if (total_len < 200.0) total_len = 200.0;

    bool is_curve = (cfg.curve_length_m > 0.0 && cfg.curve_offset_m != 0.0);
    int n = is_curve ? LEGACY_ROAD_NODES : 2;

    for (int i = 0; i < n; ++i) {
        double x = total_len * (double)i / (n - 1);
        double y = road_center_y(x, cfg.curve_start_x,
                                  cfg.curve_length_m, cfg.curve_offset_m);
        cJSON* pt = cJSON_CreateArray();
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(x));
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(y));
        /* C-5: 与 esmini 模式 nodes 三元组对齐，统一 schema。
         * legacy 道路无 elevation，z 恒为 0；前端 nodes[ni][2] || 0 仍兼容。 */
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(0.0));
        cJSON_AddItemToArray(nodes_array, pt);
    }
}

cJSON* build_road_network_json(ScenePubConfig& cfg) {
    cJSON* rn = cJSON_CreateObject();
    cJSON* edges = cJSON_CreateArray();

    /* 路网可用时预检测路口（数据层单一事实源，前端 JunctionDetect 降级兜底） */
    std::vector<JunctionInfo> detected_junctions;

    if (cfg.roads && cfg.roads->loaded() && cfg.roads->road_count() > 0) {
        /* 先预检路口（esmini 路网模式）：数据层单一事实源，前端 JunctionDetect 降级兜底 */
        detected_junctions = cfg.roads->detect_junctions();
        const double cluster_radius = 15.0;   /* 端点→路口中心匹配半径（m） */
        auto all_eps = cfg.roads->road_endpoints();  /* 每条 road 两端点世界坐标 */
        /* esmini 模式：每条 road 一个 edge。
         * 注意 cfg.roads 是非 const 指针 — frenet_to_world 会更新内部 position
         * 状态（esmini C API 限制），所以 ScenePubConfig 在 publish_scene_frame
         * 里需要去 const。 */
        for (int i = 0; i < cfg.roads->road_count(); ++i) {
            RoadInfo info;
            if (!cfg.roads->road_info(i, info)) continue;

            cJSON* edge = cJSON_CreateObject();
            cJSON_AddNumberToObject(edge, "id", (double)info.id);
            cJSON_AddStringToObject(edge, "name", info.str_id.c_str());

            cJSON* nodes = cJSON_CreateArray();
            if (!sample_road_nodes(*cfg.roads, i, nodes)) {
                cJSON_Delete(nodes);
                cJSON_Delete(edge);
                continue;
            }
            cJSON_AddItemToObject(edge, "nodes", nodes);

            /* lanes = 双向总计车道数。前端 RoadView 用 lanes*lane_width/2 算半宽，
             * 已包含双向全部车道。info.drivable_lanes 来自 esmini/OpenDRIVE 真实
             * 车道数，不再除 2（旧 json_to_xodr.py 曾生成双倍车道，现已修正）。 */
            cJSON_AddNumberToObject(edge, "lanes", (double)info.drivable_lanes);
            /* 从 esmini 查询该 road 第一条行驶车道的实际宽度；
             * 查询失败或为 0 时退回 cfg.lane_width（默认 3.5m）。 */
            {
                double road_lw = cfg.roads->lane_width(info.id, -1, 0.0);
                cJSON_AddNumberToObject(edge, "lane_width",
                                        (road_lw > 0.0) ? road_lw : cfg.lane_width);
            }
            /* oneway: derive from the actual OpenDRIVE lane signs whenever
             * available. A name-based "ramp => oneway" heuristic incorrectly
             * marks ramp_curve roads that keep an opposing lane for the return
             * trip; world_engine then shifts the centerline/barriers by half a
             * road width, placing them in a travel lane. */
            const std::string& tag = !info.name.empty() ? info.name : info.str_id;
            bool is_access = (tag.find("exit_merge") != std::string::npos) ||
                             (tag.find("right_in") != std::string::npos);
            bool is_oneway = is_access ||
                             ((tag.find("ramp") != std::string::npos) &&
                              (tag.find("open_ramp") == std::string::npos));
            const std::vector<int> lane_ids = cfg.roads
                ? cfg.roads->drivable_lane_ids(info.id, 0.0)
                : std::vector<int>{};
            if (!lane_ids.empty()) {
                bool has_pos = false, has_neg = false;
                for (int lid : lane_ids) {
                    if (lid > 0) has_pos = true;
                    else if (lid < 0) has_neg = true;
                }
                /* Both signs => two-way regardless of the road name. One sign
                 * => one-way. lane 0 alone is not a travel lane; keep heuristic. */
                if (has_pos != has_neg) is_oneway = true;
                else if (has_pos && has_neg) is_oneway = false;
            }
            cJSON_AddBoolToObject(edge, "oneway", is_oneway);
            cJSON_AddNumberToObject(edge, "length", info.length);
            /* 道路类型：优先使用 xodr <road name="..."> 推断；若无 name 再由 edge 0 继承 cfg.road_type */
            if (i == 0 && !cfg.road_type.empty() && info.name.empty()) {
                cJSON_AddStringToObject(edge, "type", cfg.road_type.c_str());
            } else {
                /* 根据 name/str_id 推断类型，与 json_to_xodr.py 的命名约定一致 */
                const char* etype = "road";
                if (tag.find("exit_merge") != std::string::npos) {
                    etype = "exit_merge";
                } else if (tag.find("right_in") != std::string::npos) {
                    etype = "right_in";
                } else if (tag.find("garage") != std::string::npos) {
                    etype = "garage_hall";
                } else if (tag.find("open_ramp") != std::string::npos) {
                    etype = "open_ramp";
                } else if (tag.find("ramp") != std::string::npos) {
                    etype = "ramp_curve";
                } else if (tag.find("viaduct") != std::string::npos) {
                    etype = "viaduct_highway";
                } else if (tag.find("urban") != std::string::npos) {
                    etype = "urban";
                } else if (tag.find("cross") != std::string::npos) {
                    etype = "cross_road";
                }
                cJSON_AddStringToObject(edge, "type", etype);
            }
            cJSON_AddItemToArray(edges, edge);
        }

        /* ── 路口匹配 + 导出 junctions[] ──
         * 对每个检测到的路口中心，找出所有"端点落在中心 cluster_radius 内"的 road：
         *   起点落在中心附近 → 该 road 的 start 连到这个路口
         *   终点落在中心附近 → 该 road 的 end 连到这个路口
         * 输出给前端 ConnectorView/RoadView 直接消费（无需几何再猜一次）。
         * 坐标：ENU（前端 worldToThree 统一转换）。 */
        auto junction_of = [&](double ex, double ey) -> int {
            for (size_t j = 0; j < detected_junctions.size(); ++j) {
                double dx = ex - detected_junctions[j].x;
                double dy = ey - detected_junctions[j].y;
                if (dx * dx + dy * dy <= cluster_radius * cluster_radius) {
                    return (int)j;
                }
            }
            return -1;
        };
        cJSON* juncs = cJSON_AddArrayToObject(rn, "junctions");
        for (size_t j = 0; j < detected_junctions.size(); ++j) {
            const JunctionInfo& ji = detected_junctions[j];
            cJSON* jj = cJSON_CreateObject();
            cJSON_AddNumberToObject(jj, "id", (double)ji.id);
            cJSON_AddNumberToObject(jj, "x", ji.x);
            cJSON_AddNumberToObject(jj, "y", ji.y);
            cJSON_AddNumberToObject(jj, "z", 0.0);
            cJSON_AddNumberToObject(jj, "radius", ji.radius);
            cJSON_AddNumberToObject(jj, "n", (double)ji.n);
            /* 关联 road：遍历 edge 起点/终点坐标匹配 */
            cJSON* roads_arr = cJSON_AddArrayToObject(jj, "roads");
            for (int i = 0; i < cfg.roads->road_count(); ++i) {
                RoadInfo info;
                if (!cfg.roads->road_info(i, info)) continue;
                /* 起点/终点世界坐标（用端点列表匹配，避免重复查询） */
                double sx = 0, sy = 0, ex = 0, ey = 0;
                for (const auto& ep : all_eps) {
                    if ((int)ep.road_id == (int)info.id) {
                        if (ep.is_start) { sx = ep.x; sy = ep.y; }
                        else            { ex = ep.x; ey = ep.y; }
                    }
                }
                if (junction_of(sx, sy) == (int)j || junction_of(ex, ey) == (int)j) {
                    cJSON_AddItemToArray(roads_arr, cJSON_CreateNumber((double)info.id));
                }
            }
            cJSON_AddItemToArray(juncs, jj);
        }
    } else {
        /* 旧场景模式：单条 edge 表示整条道路 */
        cJSON* edge = cJSON_CreateObject();
        cJSON_AddNumberToObject(edge, "id", 0);
        cJSON_AddStringToObject(edge, "name", "legacy_road");

        cJSON* nodes = cJSON_CreateArray();
        sample_legacy_road_nodes(cfg, nodes);
        cJSON_AddItemToObject(edge, "nodes", nodes);

        cJSON_AddNumberToObject(edge, "lanes", (double)cfg.lane_count);
        cJSON_AddNumberToObject(edge, "lane_width", cfg.lane_width);
        cJSON_AddBoolToObject(edge, "oneway", false);  // 旧版直道默认双向
        double total_len = cfg.curve_start_x + cfg.curve_length_m;
        if (total_len < 200.0) total_len = 200.0;
        cJSON_AddNumberToObject(edge, "length", total_len);
        /* C-5: 与 esmini 模式 edge schema 对齐——legacy edge 显式标注 type="road"，
         * 前端无需再对缺失 type 字段做特判分支。 */
        cJSON_AddStringToObject(edge, "type", "road");
        cJSON_AddItemToArray(edges, edge);
    }

    cJSON_AddItemToObject(rn, "edges", edges);
    return rn;
}

/* ── 实体序列化 ─────────────────────────────────────────────── */

cJSON* build_ego_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "ego");
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "z", e.z);
    cJSON_AddNumberToObject(j, "heading", e.heading);
    cJSON_AddNumberToObject(j, "speed", e.speed);
    cJSON_AddNumberToObject(j, "steer", e.steer);
    cJSON_AddNumberToObject(j, "yaw_rate", e.yaw_rate);
    cJSON_AddNumberToObject(j, "throttle", e.throttle);
    cJSON_AddNumberToObject(j, "brake", e.brake);
    cJSON_AddNumberToObject(j, "length", e.length);
    cJSON_AddNumberToObject(j, "width", e.width);
    cJSON_AddNumberToObject(j, "height", 1.5);
    cJSON_AddNumberToObject(j, "target_vx", e.target_vx);
    cJSON_AddNumberToObject(j, "lateral_offset", e.offset);
    /* vx/vy 用于前端速度向量可视化（弯道时 vy≠0） */
    cJSON_AddNumberToObject(j, "vx", e.vx);
    cJSON_AddNumberToObject(j, "vy", e.vy);
    /* 车灯位掩码（vehicle_lights.h）：bit0=左转 bit1=右转 bit2=双闪
     * bit3=远光 bit4=近光 bit6=倒车 bit7=雾灯。刹车灯由 brake 字段驱动。 */
    cJSON_AddNumberToObject(j, "lights", (double)e.lights.mask);
    /* AI 状态字符串（ego 通常为空，兜底给空串） */
    cJSON_AddStringToObject(j, "ai_state", npc_state_str(e.state));
    /* M4 姿态与路面物理状态 */
    cJSON_AddNumberToObject(j, "pitch", e.pitch);
    cJSON_AddNumberToObject(j, "roll", e.roll);
    cJSON_AddNumberToObject(j, "mu_scale", e.surface_mu_scale);
    cJSON_AddNumberToObject(j, "road_grade", e.road_grade);
    if (e.parked_fixed) {
        cJSON_AddBoolToObject(j, "parked_fixed", true);
    }
    return j;
}

cJSON* build_npc_vehicle_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", entity_type_str(e.type));
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    /* ⑩ R2: 场景业务 id——evaluator 按声明 actor id 对账身份，
     * traffic_density 补给 id 在声明 id 之后分配、动态交通为负，
     * 补给车顶替不了从未 spawn 的声明 actor。 */
    cJSON_AddNumberToObject(j, "scenario_id", (double)e.scenario_id);
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "z", e.z);
    cJSON_AddNumberToObject(j, "heading", e.heading);
    cJSON_AddNumberToObject(j, "speed", e.speed);
    cJSON_AddNumberToObject(j, "yaw_rate", e.yaw_rate);
    cJSON_AddNumberToObject(j, "length", e.length);
    cJSON_AddNumberToObject(j, "width", e.width);
    /* height 按类型：car=1.5, suv=1.85, truck/bus=4.0 */
    double vehH = 1.5;
    if (e.type == EntityType::SUV) vehH = 1.85;
    else if (e.type == EntityType::Truck) vehH = 4.0;
    cJSON_AddNumberToObject(j, "height", vehH);
    cJSON_AddStringToObject(j, "ai_state", npc_state_str(e.state));
    cJSON_AddNumberToObject(j, "vx", e.vx);
    cJSON_AddNumberToObject(j, "vy", e.vy);
    cJSON_AddNumberToObject(j, "steer", e.steer);
    cJSON_AddNumberToObject(j, "brake", e.brake);
    cJSON_AddNumberToObject(j, "throttle", e.throttle);
    /* 车灯位掩码（同 ego）：CutIn→转向灯，Yield/Stop→双闪，Cruise→随 steer */
    cJSON_AddNumberToObject(j, "lights", (double)e.lights.mask);
    /* P3: 传播 last_teleport_cycle 供 evaluator 区分合法 recycle（设计内瞬移）
     * vs id-collision pollution。evaluator 据此跳过 recycle 引起的 >200m 位移 FAIL。 */
    cJSON_AddNumberToObject(j, "tp_cycle", (double)e.last_teleport_cycle);
    /* M4 姿态与路面物理状态 */
    cJSON_AddNumberToObject(j, "pitch", e.pitch);
    cJSON_AddNumberToObject(j, "roll", e.roll);
    cJSON_AddNumberToObject(j, "mu_scale", e.surface_mu_scale);
    cJSON_AddNumberToObject(j, "road_grade", e.road_grade);
    if (e.parked_fixed) {
        cJSON_AddBoolToObject(j, "parked_fixed", true);
    }
    return j;
}

cJSON* build_pedestrian_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "pedestrian");
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    /* ⑩ R2: 场景业务 id——evaluator 按声明 actor id 对账身份，
     * traffic_density 补给 id 在声明 id 之后分配、动态交通为负，
     * 补给车顶替不了从未 spawn 的声明 actor。 */
    cJSON_AddNumberToObject(j, "scenario_id", (double)e.scenario_id);
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "z", e.z);
    /* 行人 heading 从 vx/vy 推算（step_pedestrian 不维护 heading 字段，
     * 横穿时 e.heading 为道路航向而非行人朝向） */
    double ped_heading = e.heading;
    double spd = std::sqrt(e.vx * e.vx + e.vy * e.vy);
    if (spd > 0.1) {
        ped_heading = std::atan2(e.vy, e.vx);
    }
    cJSON_AddNumberToObject(j, "heading", ped_heading);
    cJSON_AddNumberToObject(j, "speed", spd);
    cJSON_AddNumberToObject(j, "vx", e.vx);
    cJSON_AddNumberToObject(j, "vy", e.vy);
    /* 行人尺寸：0.5m × 0.5m × 1.75m */
    cJSON_AddNumberToObject(j, "length", e.length > 0 && e.length < 2.0 ? e.length : 0.5);
    cJSON_AddNumberToObject(j, "width",  e.width  > 0 && e.width  < 2.0 ? e.width  : 0.5);
    cJSON_AddNumberToObject(j, "height", 1.75);
    /* ped_parked 状态供前端区分"站立"vs"行走"动画 */
    cJSON_AddBoolToObject(j, "parked", e.ped_parked != 0);
    return j;
}

cJSON* build_traffic_light_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "tl");
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    cJSON_AddNumberToObject(j, "scenario_id", (double)e.scenario_id);
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "stop_x", e.signal_stop_x);
    cJSON_AddNumberToObject(j, "stop_y", e.signal_stop_y);
    cJSON_AddNumberToObject(j, "lane_offset", e.offset);
    cJSON_AddNumberToObject(j, "heading", e.heading);
    cJSON_AddNumberToObject(j, "approach_heading", e.approach_heading);
    cJSON_AddStringToObject(j, "state", tl_phase_str(e.phase_state));
    cJSON_AddNumberToObject(j, "remain_s", e.phase_timer);
    cJSON_AddBoolToObject(j, "has_left_arrow", e.has_left_arrow ? 1 : 0);
    if (e.has_left_arrow) {
        cJSON_AddStringToObject(j, "left_state", tl_phase_str(e.left_phase_state));
        cJSON_AddNumberToObject(j, "left_remain_s", e.left_phase_timer);
    }
    return j;
}

cJSON* build_etc_gate_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "etc_gate");
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "z", e.z);
    cJSON_AddNumberToObject(j, "heading", e.heading);
    cJSON_AddStringToObject(j, "state", etc_gate_state_by_phase(e.phase_state));
    /* phase_timer ∈ [0,1] 表示抬杆进度（scene_events.cpp 约定） */
    cJSON_AddNumberToObject(j, "progress", e.phase_timer);
    return j;
}

cJSON* build_unknown_static_json(const Entity& e) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "unknown_static");
    cJSON_AddNumberToObject(j, "id", (double)e.id);
    cJSON_AddNumberToObject(j, "scenario_id", (double)e.scenario_id);  /* ⑩ R2 身份对账 */
    cJSON_AddNumberToObject(j, "x", e.x);
    cJSON_AddNumberToObject(j, "y", e.y);
    cJSON_AddNumberToObject(j, "z", e.z);
    cJSON_AddNumberToObject(j, "heading", e.heading);
    cJSON_AddNumberToObject(j, "speed", 0.0);
    cJSON_AddNumberToObject(j, "vx", 0.0);
    cJSON_AddNumberToObject(j, "vy", 0.0);
    cJSON_AddNumberToObject(j, "length", e.length > 0.0 ? e.length : 1.0);
    cJSON_AddNumberToObject(j, "width", e.width > 0.0 ? e.width : 1.0);
    cJSON_AddNumberToObject(j, "height", e.height > 0.0 ? e.height : 1.0);
    cJSON_AddBoolToObject(j, "parked_fixed", true);
    return j;
}

cJSON* build_entities_json(const EntityPool& pool) {
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& e = pool[i];
        if (!e.active) continue;

        cJSON* j = nullptr;
        switch (e.type) {
            case EntityType::Ego:          j = build_ego_json(e); break;
            case EntityType::Car:
            case EntityType::SUV:
            case EntityType::Truck:        j = build_npc_vehicle_json(e); break;
            case EntityType::Pedestrian:   j = build_pedestrian_json(e); break;
            case EntityType::TrafficLight: j = build_traffic_light_json(e); break;
            case EntityType::ETCGate:      j = build_etc_gate_json(e); break;
            case EntityType::UnknownStatic:j = build_unknown_static_json(e); break;
            default: continue;
        }
        if (j) cJSON_AddItemToArray(arr, j);
    }
    return arr;
}

}  // anonymous namespace

char* build_scene_frame_json(const EntityPool& pool,
                             ScenePubConfig& cfg,
                             uint64_t sim_time_us,
                             uint32_t cycle) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return nullptr;

    cJSON_AddNumberToObject(root, "t_us", (double)sim_time_us);
    cJSON_AddNumberToObject(root, "cycle", (double)cycle);
    cJSON_AddStringToObject(root, "scenario_name", cfg.scenario_name.c_str());

    /* lighting（Task 4）：day/night/dusk。前端 vis/main.js 据此切换光照参数。
     * 整数编码与 ScenarioLighting 枚举一致：0=day, 1=night, 2=dusk。
     * 前端首次收到后缓存，避免每帧切换灯光导致抖动。 */
    const char* light_str = "day";
    switch (cfg.lighting) {
        case 1:  light_str = "night"; break;
        case 2:  light_str = "dusk";  break;
        default: light_str = "day";   break;
    }
    cJSON_AddStringToObject(root, "lighting", light_str);
    cJSON_AddStringToObject(root, "weather", cfg.weather.c_str());
    cJSON_AddNumberToObject(root, "visibility_m", cfg.visibility_m);

    /* road_network JSON 缓存：道路网络在仿真过程中不变，首次构建后缓存为
     * 字符串，后续帧用 cJSON_AddRawToObject 复用（strdup 开销远小于全网采样）。
     * 性能：build_road_network_json 调用 sample_road_nodes → frenet_to_world
     * 做 esmini position 查询，20Hz × road_count × sample_count 是显著开销。 */
    if (cfg.cached_road_network_json.empty()) {
        cJSON* rn = build_road_network_json(cfg);
        if (rn) {
            char* rn_str = cJSON_PrintUnformatted(rn);
            cJSON_Delete(rn);
            if (rn_str) {
                cfg.cached_road_network_json = rn_str;
                free(rn_str);
            }
        }
    }
    /* 静态段体积门禁（2026-08-15 OSM 大地图修复）：
     * 消息总线单消息上限 MSG_BUS_MAX_DATA_SIZE(64KB)。OSM 大地图（陆家嘴 491
     * roads + 564 buildings ≈ 数百 KB 静态段）内嵌会让整帧 publish 返回
     * ERR_OVERFLOW 被总线静默丢弃——ego/entities/scenario_name 全部到不了
     * monitor，前端只剩 init() 的 1 条兜底直道。超过预算时省略静态段：
     * 帧保持小体积照常流通，前端改经 /api/map/preview 拉权威地图合成 edges
     * （MapData.js）。小地图（city_ring 等）维持内嵌，零回归。 */
    const size_t static_bytes =
        cfg.cached_road_network_json.size() + cfg.buildings_json.size();
    const bool embed_static =
        static_bytes + 8192 /* entities/ego/meta 余量 */ < MSG_BUS_MAX_DATA_SIZE;
    if (!embed_static) {
        static bool s_omit_logged = false;
        if (!s_omit_logged) {
            s_omit_logged = true;
            LOG_INFO("flowsim", "scene/frame: static payload %zu bytes > bus limit, "
                     "omitting road_network/buildings (frontend uses /api/map/preview)",
                     static_bytes);
        }
    }
    if (embed_static && !cfg.cached_road_network_json.empty()) {
        /* cJSON_AddRawToObject 会 strdup 字符串并作为 raw 子项添加，
         * cJSON_Delete(root) 时随 root 一起释放，无内存泄漏。 */
        cJSON_AddRawToObject(root, "road_network", cfg.cached_road_network_json.c_str());
    } else if (embed_static) {
        /* 缓存失败（极少见，如首次 build 返回 nullptr）→ 降级为直接构建 */
        cJSON* rn = build_road_network_json(cfg);
        if (rn) cJSON_AddItemToObject(root, "road_network", rn);
    }

    /* OSM 建筑（静态）：emit 缓存的 raw buildings[] 给前端 BuildingView 渲染真实轮廓。 */
    if (embed_static && !cfg.buildings_json.empty()) {
        cJSON_AddRawToObject(root, "buildings", cfg.buildings_json.c_str());
    }

    cJSON* entities = build_entities_json(pool);
    cJSON_AddItemToObject(root, "entities", entities);

    /* 施工区（后端单一事实源）：把 scenario 定义的施工区几何透传给前端。
     * 前端 ConstructionView 优先消费此数组渲染，取代"道路末端自算 30m"。
     * 世界坐标：施工段占 [x-length/2, x+length/2]，横向以 y 为中心宽 width。 */
    if (!cfg.construction_zones.empty()) {
        cJSON* czs = cJSON_AddArrayToObject(root, "construction_zones");
        for (const auto& cz : cfg.construction_zones) {
            cJSON* z = cJSON_CreateObject();
            cJSON_AddNumberToObject(z, "id", (double)cz.id);
            cJSON_AddNumberToObject(z, "x", cz.x);
            cJSON_AddNumberToObject(z, "y", cz.y);
            cJSON_AddNumberToObject(z, "length", cz.length);
            cJSON_AddNumberToObject(z, "width", cz.width);
            cJSON_AddItemToArray(czs, z);
        }
    }

    /* 局部湿滑摩擦区（Milestone M4）：透传给前端渲染积水/冰面贴花与摩擦系数展示 */
    if (!cfg.friction_zones.empty()) {
        cJSON* fzs = cJSON_AddArrayToObject(root, "friction_zones");
        for (const auto& fz : cfg.friction_zones) {
            cJSON* z = cJSON_CreateObject();
            cJSON_AddNumberToObject(z, "x_min", fz.x_min);
            cJSON_AddNumberToObject(z, "x_max", fz.x_max);
            cJSON_AddNumberToObject(z, "y_min", fz.y_min);
            cJSON_AddNumberToObject(z, "y_max", fz.y_max);
            cJSON_AddNumberToObject(z, "mu_scale", fz.mu_scale);
            cJSON_AddStringToObject(z, "surface", fz.surface.c_str());
            cJSON_AddItemToArray(fzs, z);
        }
    }

    /* 泊车目标（Milestone M3 开放空间泊车）：透传给前端渲染车位指示框 */
    if (cfg.parking_goal.enabled) {
        cJSON* jpg = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpg, "enabled", true);
        cJSON_AddNumberToObject(jpg, "x", cfg.parking_goal.x);
        cJSON_AddNumberToObject(jpg, "y", cfg.parking_goal.y);
        if (cfg.parking_goal.z != 0.0)
            cJSON_AddNumberToObject(jpg, "z", cfg.parking_goal.z);
        cJSON_AddNumberToObject(jpg, "heading", cfg.parking_goal.heading);
        cJSON_AddNumberToObject(jpg, "width", cfg.parking_goal.width);
        cJSON_AddNumberToObject(jpg, "length", cfg.parking_goal.length);
        cJSON_AddItemToObject(root, "parking_goal", jpg);
    }

    if (cfg.park_out.enabled) {
        cJSON* jpo = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpo, "enabled", true);
        cJSON_AddNumberToObject(jpo, "slot_x", cfg.park_out.slot_x);
        cJSON_AddNumberToObject(jpo, "slot_y", cfg.park_out.slot_y);
        cJSON_AddNumberToObject(jpo, "slot_z", cfg.park_out.slot_z);
        cJSON_AddNumberToObject(jpo, "slot_heading", cfg.park_out.slot_heading);
        cJSON_AddNumberToObject(jpo, "exit_x", cfg.park_out.exit_x);
        cJSON_AddNumberToObject(jpo, "exit_y", cfg.park_out.exit_y);
        cJSON_AddNumberToObject(jpo, "exit_z", cfg.park_out.exit_z);
        cJSON_AddNumberToObject(jpo, "exit_heading", cfg.park_out.exit_heading);
        cJSON_AddNumberToObject(jpo, "corridor_width", cfg.park_out.corridor_width);
        cJSON_AddItemToObject(root, "park_out", jpo);
    }

    if (cfg.commute_return) {
        cJSON_AddBoolToObject(root, "commute_return", true);
    }

    if (!cfg.parking_slots.empty()) {
        cJSON* jps = cJSON_AddArrayToObject(root, "parking_slots");
        for (const auto& s : cfg.parking_slots) {
            cJSON* js = cJSON_CreateObject();
            cJSON_AddNumberToObject(js, "id", (double)s.id);
            cJSON_AddNumberToObject(js, "x", s.x);
            cJSON_AddNumberToObject(js, "y", s.y);
            cJSON_AddNumberToObject(js, "z", s.z);
            cJSON_AddNumberToObject(js, "heading", s.heading);
            cJSON_AddNumberToObject(js, "width", s.width);
            cJSON_AddNumberToObject(js, "length", s.length);
            cJSON_AddItemToArray(jps, js);
        }
    }

    if (!cfg.facilities.empty() && pool.size() > 0 && pool[0].active) {
        const Entity& ego_e = pool[0];
        const double ch_e = std::cos(ego_e.heading);
        const double sh_e = std::sin(ego_e.heading);
        std::vector<std::pair<double, size_t>> near_facs;
        for (size_t fi = 0; fi < cfg.facilities.size(); ++fi) {
            const auto& f = cfg.facilities[fi];
            if (std::fabs(f.z - ego_e.z) > 12.0) continue;
            const double dx = f.x - ego_e.x;
            const double dy = f.y - ego_e.y;
            const double d2 = dx * dx + dy * dy;
            if (d2 <= 85.0 * 85.0) {
                const double along = dx * ch_e + dy * sh_e;
                double score = (d2 > 18.0 * 18.0 && along < -2.0) ? (d2 * 2.5) : d2;
                if (f.kind == "sign") score *= (along >= -2.0) ? 0.15 : 0.65;
                near_facs.emplace_back(score, fi);
            }
        }
        std::sort(near_facs.begin(), near_facs.end());
        if (!near_facs.empty()) {
            cJSON* jfacs = cJSON_AddArrayToObject(root, "facilities");
            const size_t limit = std::min<size_t>(near_facs.size(), 80);
            for (size_t k = 0; k < limit; ++k) {
                const auto& f = cfg.facilities[near_facs[k].second];
                cJSON* jf = cJSON_CreateObject();
                cJSON_AddStringToObject(jf, "kind", f.kind.c_str());
                cJSON_AddNumberToObject(jf, "x", f.x);
                cJSON_AddNumberToObject(jf, "y", f.y);
                cJSON_AddNumberToObject(jf, "z", f.z);
                cJSON_AddNumberToObject(jf, "length", f.length);
                cJSON_AddNumberToObject(jf, "width", f.width);
                cJSON_AddNumberToObject(jf, "height", f.height);
                cJSON_AddNumberToObject(jf, "heading", f.heading);
                cJSON_AddItemToArray(jfacs, jf);
            }
        }
    }

    /* traffic_density 自动补给结果（D3-2 可观测性）：spawn 结论此前只有一条
     * `if (spawned > 0) LOG_INFO`，spawn 数为 0 时静默，门禁无从断言。
     * 这里随静态段发出去，经 monitor 进 /tmp/flow_topology.json，由
     * demo_evaluator 对"场景声明了密度 → 世界里必须真有 NPC"下断言。
     * 体积为 5 个标量，**不随 embed_static 省略**（该门禁只管 road_network/
     * buildings 这类可能撑爆 64KB 总线的大块；大地图 OSM 场景若连带省略，
     * 评估器会把"静态段太大"误判成"spawn 没跑"）。 */
    if (cfg.traffic_density.enabled) {
        cJSON* td = cJSON_AddObjectToObject(root, "traffic_density");
        cJSON_AddNumberToObject(td, "cars_per_km", (double)cfg.traffic_density.cars_per_km);
        cJSON_AddNumberToObject(td, "route_segs", (double)cfg.traffic_density.route_segs);
        cJSON_AddNumberToObject(td, "spawned", (double)cfg.traffic_density.spawned);
        cJSON_AddNumberToObject(td, "npc_route_spawned",
                                (double)cfg.traffic_density.npc_route_spawned);
        cJSON_AddBoolToObject(td, "pool_full", cfg.traffic_density.pool_full);
    }

    /* NPC 行为可观测（方向三）：MOBIL 变道完成次数。始终发布（0 也要可读），
     * 让门禁能区分"没打算变道"与"打算了但一帧中止"。 */
    {
        cJSON* npc = cJSON_AddObjectToObject(root, "npc");
        cJSON_AddNumberToObject(npc, "lane_changes_completed",
                                (double)cfg.npc_lane_changes_completed);
    }

    /* 方向五：初始化指纹（hex 字符串，避免 uint64 在 cJSON double 里丢精度）。 */
    {
        char fp[32];
        snprintf(fp, sizeof(fp), "%016llx", (unsigned long long)cfg.init_fingerprint);
        cJSON_AddStringToObject(root, "init_fingerprint", fp);
    }

    if (!cfg.world_layout_hash.empty()) {
        cJSON_AddStringToObject(root, "world_layout_hash", cfg.world_layout_hash.c_str());
    }

    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

const std::string& ensure_road_network_json(ScenePubConfig& cfg) {
    if (cfg.cached_road_network_json.empty()) {
        cJSON* rn = build_road_network_json(cfg);
        if (rn) {
            char* s = cJSON_PrintUnformatted(rn);
            if (s) {
                cfg.cached_road_network_json = s;
                free(s);
            }
            cJSON_Delete(rn);
        }
    }
    return cfg.cached_road_network_json;
}

void publish_scene_frame(Transport* transport,
                         const EntityPool& pool,
                         ScenePubConfig& cfg,
                         uint64_t sim_time_us,
                         uint32_t cycle) {
    if (!transport) return;

    char* s = build_scene_frame_json(pool, cfg, sim_time_us, cycle);
    if (!s) return;

    transport_publish(transport, "scene/frame",
                      (const uint8_t*)s, (uint32_t)strlen(s) + 1);
    free(s);
}

}  // namespace flowsim
