#ifndef FLOWSIM_TRAFFIC_SPAWNER_H
#define FLOWSIM_TRAFFIC_SPAWNER_H

#include <cmath>
#include <cstdint>
#include <vector>

#include <cjson/cJSON.h>

#include "flowsim/entity.h"
#include "flowsim/road_network.h"
#include "flowsim/route.h"
#include "flowsim/sim_rng.h"
#include "scenario_loader.h"

namespace flowsim {

struct TrafficSpawnerContext {
    const ScenarioConfig* scenario{nullptr};
    bool                  roads_loaded{false};
    FlowRoadNetwork*      roads{nullptr};
    Route*                route{nullptr};
    std::vector<Route>*   npc_routes{nullptr};
    EntityPool*           pool{nullptr};
    SimRng*               ped_rng{nullptr};
    SimRng*               sim_rng{nullptr};
    int*                  npc_route_spawned{nullptr};

    bool                  enable_poisson_traffic{false};
    double                poisson_rate{0.25};
    int                   poisson_max_vehicles{24};
    double                target_speed{12.0};
    uint32_t              cycle{0};
};

/**
 * route_chain / npc_route_chains 元素解析（ego 与 NPC 链共用同一契约）：
 * 数字 = 整条 road；对象 {"id":N,"s0":..,"s1":..} = road 中段 span
 * （s0/s1 可缺省，缺省为 road 起/终点）。非法元素返回 false，调用方跳过
 * （scenario_loader 已在加载期严格校验引用与 span 合法性，这里只防崩）。
 */
inline bool parse_route_chain_item(cJSON* elem, RouteChainItem& out) {
    auto valid_id = [](cJSON* j, int& id) {
        if (!cJSON_IsNumber(j) || !std::isfinite(j->valuedouble) ||
            j->valuedouble < -1000000.0 || j->valuedouble > 1000000.0 ||
            std::floor(j->valuedouble) != j->valuedouble)
            return false;
        id = (int)j->valuedouble;
        return true;
    };
    out = RouteChainItem{};
    if (valid_id(elem, out.road_id)) return true;
    if (!cJSON_IsObject(elem)) return false;
    if (!valid_id(cJSON_GetObjectItemCaseSensitive(elem, "id"), out.road_id))
        return false;
    cJSON* js0 = cJSON_GetObjectItemCaseSensitive(elem, "s0");
    cJSON* js1 = cJSON_GetObjectItemCaseSensitive(elem, "s1");
    if (js0) {
        if (!cJSON_IsNumber(js0) || !std::isfinite(js0->valuedouble) ||
            js0->valuedouble < 0.0)
            return false;
        out.s0 = js0->valuedouble;
    }
    if (js1) {
        if (!cJSON_IsNumber(js1) || !std::isfinite(js1->valuedouble) ||
            js1->valuedouble < 0.0)
            return false;
        out.s1 = js1->valuedouble;
    }
    if (out.s0 >= 0.0 && out.s1 >= 0.0 && out.s1 <= out.s0) return false;
    return true;
}

void build_npc_routes_from_scenario(TrafficSpawnerContext& ctx);

int auto_populate_traffic_density(TrafficSpawnerContext& ctx,
                                  const ScenarioConfig* sc,
                                  bool* pool_full_out);

void step_poisson_traffic(TrafficSpawnerContext& ctx,
                          double dt, double ego_route_s, double sim_time_s);

}  // namespace flowsim

#endif  // FLOWSIM_TRAFFIC_SPAWNER_H
