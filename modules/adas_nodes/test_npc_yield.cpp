#include "flowsim/npc_yield.h"
#include "flowsim/offroute_continue.h"
#include "traffic_light.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                    \
        }                                                                    \
    } while (0)

namespace {

flowsim::Entity& add_veh(flowsim::EntityPool& pool,
                         double x, double y, double h, double v) {
    flowsim::EntityId id = pool.alloc(flowsim::EntityType::Car);
    flowsim::Entity& e = pool[id];
    e.x = x;
    e.y = y;
    e.heading = h;
    e.speed = v;
    e.target_vx = v;
    return e;
}

void test_crossing_yields_to_ego() {
    flowsim::EntityPool pool;
    // Ego (id=0) heading +X at (0, 0), v=10 m/s -> arrives at (20, 0) in 2.0s
    add_veh(pool, 0.0, 0.0, 0.0, 10.0);
    // NPC (id=1) heading +Y at (20, -20), v=10 m/s -> arrives at (20, 0) in 2.0s
    const auto& npc = add_veh(pool, 20.0, -20.0, 1.57079632679, 10.0);

    auto res = flowsim::evaluate_crossing_conflict_yield(npc, pool);
    CHECK(res.should_yield);
    CHECK(res.yield_to == 0);
    CHECK(res.cpa_dist_m < 0.5);
    CHECK(res.speed_cap < 10.0);
}

void test_parallel_same_lane_does_not_trigger_crossing_yield() {
    flowsim::EntityPool pool;
    add_veh(pool, 20.0, 0.0, 0.0, 10.0);
    const auto& npc = add_veh(pool, 0.0, 0.0, 0.0, 10.0);

    auto res = flowsim::evaluate_crossing_conflict_yield(npc, pool);
    CHECK(!res.should_yield);
}

void test_earlier_npc_does_not_yield_to_later_npc() {
    flowsim::EntityPool pool;
    // id=0 dummy parked far away
    add_veh(pool, 1000.0, 1000.0, 0.0, 0.0);
    // NPC 1 is 14m from intersection (1.4s away), NPC 2 is 17m away (1.7s away)
    const auto& npc1 = add_veh(pool, 0.0, -14.0, 1.57079632679, 10.0);
    const auto& npc2 = add_veh(pool, -17.0, 0.0, 0.0, 10.0);

    auto res1 = flowsim::evaluate_crossing_conflict_yield(npc1, pool);
    auto res2 = flowsim::evaluate_crossing_conflict_yield(npc2, pool);
    CHECK(!res1.should_yield);
    CHECK(res2.should_yield);
    CHECK(res2.yield_to == 1);
}

void test_npc_yields_to_crosswalk_pedestrian() {
    flowsim::EntityPool pool;
    add_veh(pool, 1000.0, 1000.0, 0.0, 0.0);
    const auto& npc = add_veh(pool, 0.0, -1.75, 0.0, 8.0);
    flowsim::EntityId pid = pool.alloc(flowsim::EntityType::Pedestrian);
    flowsim::Entity& ped = pool[pid];
    ped.x = 12.0;
    ped.y = -4.0;
    ped.vx = 0.0;
    ped.vy = 1.4;
    ped.speed = 1.4;

    auto res = flowsim::evaluate_crossing_conflict_yield(npc, pool);
    CHECK(res.should_yield);
    CHECK(res.yield_to == pid);
    CHECK(res.speed_cap < 8.0);
}

void test_left_turn_arrow_signal_contract() {
    const char* json =
        "{\"lights\":["
        "{\"x\":100,\"y\":-1.75,\"lane_offset\":-1.75,\"approach_heading\":0.0,"
        "\"state\":\"green\",\"has_left_arrow\":true,\"left_state\":\"red\"},"
        "{\"x\":120,\"y\":-18.0,\"lane_offset\":-1.75,\"approach_heading\":1.57079632679,"
        "\"state\":\"red\",\"has_left_arrow\":false}"
        "]}";
    TrafficLightCache c;
    traffic_lights_parse(json, &c);
    CHECK(c.valid == 1 && c.count == 2);
    CHECK(c.has_left_arrow[0] == 1);
    CHECK(c.state[0] == TL_GREEN);
    CHECK(c.left_state[0] == TL_RED);
    CHECK(c.has_approach_heading[0] == 1);

    // 东向主线与信号 0 对齐，拒绝横向北行信号 1
    CHECK(traffic_light_matches_route_tangent(
              c.approach_heading[0], c.has_approach_heading[0], c.lane_offset[0],
              0, 0.0, 1.75, 7.0) == 1);
    CHECK(traffic_light_matches_route_tangent(
              c.approach_heading[1], c.has_approach_heading[1], c.lane_offset[1],
              0, 0.0, 18.0, 7.0) == 0);

    // 左转轨迹识别 + 生效相位切换（左转走 left_state=RED，直行走 state=GREEN）
    const double rx[5] = {80.0, 95.0, 108.0, 118.0, 120.0};
    const double ry[5] = {0.0, 0.0, 3.0, 15.0, 35.0};
    const double rs[5] = {0.0, 15.0, 28.34, 43.96, 64.06};
    const int is_left = traffic_light_detect_left_turn_ahead(rx, ry, rs, 5, 20.0, 8.0, 48.0);
    CHECK(is_left == 1);
    CHECK(traffic_light_effective_state(c.state[0], c.has_left_arrow[0], c.left_state[0], is_left) == TL_RED);
    CHECK(traffic_light_effective_state(c.state[0], c.has_left_arrow[0], c.left_state[0], 0) == TL_GREEN);

    // regression: 5m 间隔 road/ref_path 从 ego 起点发布时 ref_s ≈ 0.0，首段中点 mid_s = 2.5 > ref_s + 2.0
    double rs5[21], rx5[21], ry5[21];
    for (int i = 0; i < 21; i++) {
        rs5[i] = i * 5.0;
        if (i <= 10) {
            rx5[i] = 510.0 + i * 5.0;
            ry5[i] = 0.0;
        } else {
            rx5[i] = 560.0;
            ry5[i] = (i - 10) * 5.0;
        }
    }
    CHECK(traffic_light_detect_left_turn_ahead(rx5, ry5, rs5, 21, 0.0, 6.0, 90.0) == 1);
}

void test_offroute_continue_helpers() {
    flowsim::RouteEndpointCand cands[3] = {};
    // seg 0: virtual junction polyline (must be skipped)
    cands[0].route_idx = 0;
    cands[0].road_id = -1;
    cands[0].is_virtual = true;
    cands[0].length = 30.0;
    cands[0].start_x = 560.0; cands[0].start_y = 0.0; cands[0].start_h = 1.5707963;
    // seg 1: real road starting at (560, 0) heading +Y (northbound)
    cands[1].route_idx = 1;
    cands[1].road_id = 3;
    cands[1].s0 = 2.0;
    cands[1].length = 200.0;
    cands[1].start_x = 560.0; cands[1].start_y = 0.0; cands[1].start_h = 1.5707963;
    cands[1].end_x = 560.0;   cands[1].end_y = 200.0; cands[1].end_h = 1.5707963;
    // seg 2: real road ending at (540, 0) heading +X (eastbound)
    cands[2].route_idx = 2;
    cands[2].road_id = 2;
    cands[2].s0 = 0.0;
    cands[2].length = 100.0;
    cands[2].start_x = 440.0; cands[2].start_y = 0.0; cands[2].start_h = 0.0;
    cands[2].end_x = 540.0;   cands[2].end_y = 0.0; cands[2].end_h = 0.0;

    // 1. Forward continuation onto seg 1 start
    auto m_fwd = flowsim::select_offroute_route_continuation(
        561.5, -2.0, 0.0, 1.57, cands, 3);
    CHECK(m_fwd.matched && m_fwd.road_id == 3 && m_fwd.route_dir == 1);
    CHECK(std::fabs(m_fwd.s_local - 2.5) < 1e-6);

    // 2. Oncoming continuation onto seg 2 end (heading west PI against +X end)
    auto m_rev = flowsim::select_offroute_route_continuation(
        541.5, 1.75, 0.0, 3.14, cands, 3);
    CHECK(m_rev.matched && m_rev.road_id == 2 && m_rev.route_dir == -1);
    CHECK(std::fabs(m_rev.s_local - 99.5) < 1e-6);

    // 2b. Fillet-trim seam: NPC stopped at the true junction centre sits
    // ~12.5m past the trimmed seg end (R=12m trim + lane offset) heading
    // west; continuation onto seg 2 end must still match (regression:
    // unprotected_left_turn actor2 stuck looping at the junction centre).
    auto m_rev_far = flowsim::select_offroute_route_continuation(
        552.4, 1.75, 0.0, 3.14, cands, 3);
    CHECK(m_rev_far.matched && m_rev_far.road_id == 2 &&
          m_rev_far.route_dir == -1);

    // 3. Perpendicular approach at (540, 0) heading north does NOT falsely match seg 2 end
    auto m_perp = flowsim::select_offroute_route_continuation(
        540.0, -1.0, 0.0, 1.57, cands, 3);
    CHECK(!m_perp.matched);

    // 4. Elevation isolation prevents z=0 matching z=6 viaduct
    auto m_elev = flowsim::select_offroute_route_continuation(
        560.0, -1.0, 6.0, 1.57, cands, 3);
    CHECK(!m_elev.matched);

    // 5. Directional lane selection & 15m clearance check
    std::vector<int> lanes = {2, 1, -1, -2};
    CHECK(flowsim::pick_directional_lane(lanes, 2, -1) == -2);
    CHECK(flowsim::pick_directional_lane(lanes, 3, -1) == -1);
    CHECK(flowsim::pick_directional_lane(lanes, 1, 1) == 1);
    CHECK(flowsim::pick_directional_lane({-1, -2}, 1, 1) == 0);

    // 6. Junction-box crossing continuity: 15.4m gap at 12m/s, dt=0.05
    //    must arrive with per-tick displacement <= speed*dt (no teleport).
    {
        double x = 561.75, y = -1.69;
        const double tx = 561.94, ty = 13.68;
        bool arrived = false;
        for (int i = 0; i < 200 && !arrived; ++i) {
            const double px = x, py = y;
            arrived = flowsim::offroute_crossing_step(x, y, tx, ty, 12.0, 0.05);
            CHECK(std::hypot(x - px, y - py) <= 12.0 * 0.05 + 1e-9);
        }
        CHECK(arrived);
        CHECK(std::hypot(x - tx, y - ty) < 1e-9);
        // Stopped vehicle holds position, does not drift or arrive.
        double sx = 0.0, sy = 0.0;
        CHECK(!flowsim::offroute_crossing_step(sx, sy, 10.0, 0.0, 0.0, 0.05));
        CHECK(sx == 0.0 && sy == 0.0);
    }

    flowsim::EntityPool pool;
    add_veh(pool, 100.0, 0.0, 0.0, 5.0);
    CHECK(!flowsim::has_spawn_clearance(pool, 99, 110.0, 0.0, 0.0, 15.0));
    CHECK(flowsim::has_spawn_clearance(pool, 99, 120.0, 0.0, 0.0, 15.0));
    CHECK(flowsim::has_spawn_clearance(pool, 99, 110.0, 0.0, 6.0, 15.0));

    // 6. Stub loop scan yields multiple spaced offsets along stub roads
    auto cands_200 = flowsim::stub_loop_candidates(200.0);
    CHECK(cands_200.size() >= 4 && std::fabs(cands_200[0] - 2.0) < 1e-6 &&
          std::fabs(cands_200[1] - 14.0) < 1e-6);
    CHECK(flowsim::stub_loop_candidates(8.0).empty());
}

void test_surface_recycle_and_lane_change_safety() {
    // 1. Surface recycle guard never targets underground (< 240m) when surface starts at 240m
    CHECK(std::fabs(flowsim::adjust_recycle_target_for_surface(0.0, 1, 350.0, 3200.0, 240.0, 28) - 240.0) < 1e-6);
    const double ahead_when_in_garage =
        flowsim::adjust_recycle_target_for_surface(0.0, 1, 20.0, 3200.0, 240.0, 28);
    CHECK(ahead_when_in_garage >= 270.0 && ahead_when_in_garage <= 3180.0);
    CHECK(std::fabs(flowsim::adjust_recycle_target_for_surface(900.0, 1, 1000.0, 3200.0, 240.0, 28) - 900.0) < 1e-6);

    // 2. Target lane safety: blocks side-by-side, concurrent merge, fast follower, and ego;
    //    allows elevation-separated or well-spaced vehicles.
    flowsim::EntityPool pool;
    auto& ego = add_veh(pool, 100.0, -5.25, 0.0, 10.0);
    ego.route_dir = 0; ego.offset = -5.25; ego.length = 4.6;

    auto& npc = add_veh(pool, 150.0, -1.75, 0.0, 10.0);
    npc.route_dir = 1; npc.route_s = 150.0; npc.offset = -1.75; npc.length = 4.6;

    // Ego at x=100 is 50m behind npc -> changing into -5.25 is safe
    CHECK(flowsim::is_target_lane_safe_for_change(npc, -5.25, pool, 2.0));

    // Concurrent lane-changer from -8.75 to -5.25 beside npc at route_s=154.0 -> blocked
    auto& other = add_veh(pool, 154.0, -8.75, 0.0, 10.0);
    other.route_dir = 1; other.route_s = 154.0; other.offset = -8.75; other.length = 4.6;
    other.state = flowsim::NpcState::LaneChange; other.target_offset = -5.25;
    CHECK(!flowsim::is_target_lane_safe_for_change(npc, -5.25, pool, 2.0));

    // Move concurrent lane-changer onto viaduct z=6.0 -> elevation-isolated, safe
    other.z = 6.0;
    CHECK(flowsim::is_target_lane_safe_for_change(npc, -5.25, pool, 2.0));

    // Side-by-side exact ahead==0 in target lane -> blocked
    other.z = 0.0; other.state = flowsim::NpcState::Cruise;
    other.offset = -5.25; other.target_offset = -5.25; other.route_s = 150.0;
    CHECK(!flowsim::is_target_lane_safe_for_change(npc, -5.25, pool, 2.0));

    // Move ego right alongside target lane at (149, -5.25) -> blocked even with route_dir==0
    other.active = false;
    ego.x = 149.0; ego.y = -5.25;
    CHECK(!flowsim::is_target_lane_safe_for_change(npc, -5.25, pool, 2.0));

    // 3. One-way 2-lane ramps {-1, -2} retain 2 same-dir lanes and [-7.6, +0.6] guardrail
    const std::vector<int> oneway2 = {-1, -2};
    CHECK(flowsim::count_same_dir_lanes(oneway2, 1) == 2);
    double min_t = 0.0, max_t = 0.0;
    flowsim::compute_guardrail_bounds(oneway2, 3.5, 0.6, min_t, max_t);
    CHECK(std::fabs(min_t - (-7.6)) < 1e-6 && std::fabs(max_t - 0.6) < 1e-6);

    const std::vector<int> twoway4 = {-1, -2, 1, 2};
    CHECK(flowsim::count_same_dir_lanes(twoway4, 1) == 2);
    CHECK(flowsim::count_same_dir_lanes(twoway4, -1) == 2);
    flowsim::compute_guardrail_bounds(twoway4, 3.5, 0.6, min_t, max_t);
    CHECK(std::fabs(min_t - (-7.6)) < 1e-6 && std::fabs(max_t - 7.6) < 1e-6);
}

static void test_guardrail_clamp_lane_drop_and_pedestrian_yield() {
    // 1) Guardrail trigger epsilon + inset avoids floating-point re-trigger lock at -7.60 / -4.10
    auto ok_edge = flowsim::compute_guardrail_clamp_action(-7.6001, -7.6, 7.6);
    CHECK(!ok_edge.triggered);
    auto over = flowsim::compute_guardrail_clamp_action(-7.68, -7.6, 7.6);
    CHECK(over.triggered && over.clamped_t > -7.6 && over.clamped_t <= -7.50);
    CHECK(!flowsim::compute_guardrail_clamp_action(over.clamped_t, -7.6, 7.6).triggered);

    // 2) Upstream lane-drop lookahead begins inward merge before entering 1-lane road 7
    CHECK(flowsim::compute_eff_lane_drop_same_dir_lanes(2, 1, 80.0, 65.0) == 2);
    CHECK(flowsim::compute_eff_lane_drop_same_dir_lanes(2, 1, 50.0, 65.0) == 1);

    // 3) Pedestrian at crosswalk must wait when stepping closer into a queued vehicle
    flowsim::EntityPool pool;
    auto& car = add_veh(pool, 578.5, 0.0, M_PI, 0.0);
    car.z = 0.0;

    flowsim::EntityId pid = pool.alloc(flowsim::EntityType::Pedestrian);
    flowsim::Entity& ped = pool[pid];
    ped.active = true;
    ped.x = 578.5;
    ped.y = 1.8;
    ped.z = 0.0;
    ped.length = 0.5;
    ped.width = 0.5;
    CHECK(flowsim::is_pedestrian_step_blocked_by_vehicle(ped, 578.5, 1.6, pool));
    CHECK(!flowsim::is_pedestrian_step_blocked_by_vehicle(ped, 578.5, 2.0, pool));
    /* Ego stopped in the crosswalk with brake=1 is yielding; it must not
     * freeze the pedestrian in a mutual deadlock. */
    car.brake = 1.0;
    CHECK(!flowsim::is_pedestrian_step_blocked_by_vehicle(ped, 578.5, 1.6, pool));
    car.brake = 0.0;

    ped.z = -4.5;
    CHECK(!flowsim::is_pedestrian_step_blocked_by_vehicle(ped, 578.5, 1.6, pool));

    // 4) Cross-street / off-route vehicles with road_pos stay road-tracked cleanly
    CHECK(flowsim::is_road_tracked_vehicle(30, 0, true));
    CHECK(flowsim::is_road_tracked_vehicle(2, 1, false));
    CHECK(!flowsim::is_road_tracked_vehicle(-1, 0, false));
    CHECK(!flowsim::is_road_tracked_vehicle(30, 0, false));
    const auto own_proj = flowsim::project_onto_road_tangent(
        561.75, -8.5, 0.0, 560.0, -8.5, 0.0, M_PI / 2.0);
    CHECK(own_proj.valid);
    CHECK(std::fabs(own_proj.along) < 1e-6);
    CHECK(std::fabs(own_proj.lat - (-1.75)) < 1e-6);

    // 5) Corridor intrusion yield during perpendicular parking swing-out:
    // Eastbound lane -1 NPC sees ego swung at y=+1.56 (lane_id=+1, h=0.92),
    // westbound lane +1 NPC sees ego via negative-X projection, and once ego
    // parks inside bay y=-6.48 the road lane resumes without obstruction.
    {
        flowsim::EntityPool cpool;
        auto& ego = add_veh(cpool, 3226.5, 1.56, 0.92, 0.9);
        ego.length = 4.6; ego.width = 2.0; ego.road_id = 8; ego.lane_id = 1; ego.offset = 1.56;

        auto& eb_npc = add_veh(cpool, 3219.0, -1.75, 0.0, 6.0);
        eb_npc.length = 4.6; eb_npc.width = 1.9; eb_npc.road_id = 8; eb_npc.lane_id = -1;
        eb_npc.route_dir = 1; eb_npc.offset = -1.75;

        double gap = 1e9;
        CHECK(flowsim::compute_corridor_lead_gap(eb_npc, ego, false, true, 60.0, gap));
        CHECK(gap > 2.5 && gap < 4.0);

        auto& wb_npc = add_veh(cpool, 3234.0, 1.75, M_PI, 6.0);
        wb_npc.length = 4.6; wb_npc.width = 1.9; wb_npc.road_id = 8; wb_npc.lane_id = 1;
        wb_npc.route_dir = -1; wb_npc.offset = 1.75;
        double wb_gap = 1e9;
        CHECK(flowsim::compute_corridor_lead_gap(wb_npc, ego, true, true, 60.0, wb_gap));
        CHECK(wb_gap > 2.5 && wb_gap < 4.0);

        // Once ego finishes backing into bay (y=-6.48, h=1.53), lane -1 is unobstructed
        ego.x = 3225.6; ego.y = -6.48; ego.heading = 1.53; ego.speed = 0.0; ego.offset = -6.48;
        double parked_gap = 1e9;
        CHECK(!flowsim::compute_corridor_lead_gap(eb_npc, ego, false, true, 60.0, parked_gap));

        // Adjacent parallel vehicle on y=+1.75 during normal cruise does not trigger intrusion
        ego.x = 3226.5; ego.y = 1.75; ego.heading = 0.0; ego.speed = 8.0; ego.offset = 1.75;
        double adj_gap = 1e9;
        CHECK(!flowsim::compute_corridor_lead_gap(eb_npc, ego, false, false, 60.0, adj_gap));
    }
}

void test_phantom_route_lead_and_low_speed_zipper() {
    flowsim::EntityPool pool;
    flowsim::EntityId npc_id = pool.alloc(flowsim::EntityType::Car);
    flowsim::Entity& npc = pool[npc_id];
    npc.active = true;
    npc.id = 74;
    npc.x = 562.4;
    npc.y = 150.4;
    npc.z = 0.0;
    npc.heading = 1.51;
    npc.speed = 0.0;
    npc.length = 4.6;
    npc.width = 1.9;
    npc.route_dir = 1;
    npc.route_s = 700.0;
    npc.offset = -1.75;

    // Phantom off-route car: nearby route_s (+5m) but 120m away in 3D world space
    flowsim::EntityId ph_id = pool.alloc(flowsim::EntityType::Car);
    flowsim::Entity& phantom = pool[ph_id];
    phantom.active = true;
    phantom.id = 88;
    phantom.x = 680.0;
    phantom.y = 10.0;
    phantom.z = 0.0;
    phantom.heading = 0.0;
    phantom.speed = 0.0;
    phantom.length = 4.6;
    phantom.width = 1.9;
    phantom.route_dir = 1;
    phantom.route_s = 705.0;
    phantom.offset = -1.75;

    double gap = 1e9;
    CHECK(!flowsim::compute_corridor_lead_gap(npc, phantom, true, false, 60.0, gap));
    CHECK(flowsim::is_target_lane_safe_for_change(npc, -1.75, pool, 1.5, 6.0, 6.0));

    // Low-speed zipper merge: real vehicle 9.6m ahead (5.0m bumper gap) at <3 m/s
    phantom.x = 562.9;
    phantom.y = 160.0;
    phantom.route_s = 709.6;
    phantom.speed = 0.5;
    npc.speed = 0.5;
    CHECK(flowsim::is_target_lane_safe_for_change(npc, -1.75, pool, 1.5, 6.0, 6.0));
}

/* Integration tests for step_offroute_transition_core with fake road
 * callbacks: hold -> recover -> land, relocate-failure fallback,
 * double-integration undo, timeout escape (hard-clear land / hard-blocked
 * abandon), behind-follower clearance exclusion, speed=0 timeout, WARN
 * once-per-episode, landing heading rate limit. */
struct OffrouteFake {
    int relocate_calls{0};
    bool relocate_ok{true};
    double tangent_h{0.0};
    std::vector<std::string> warns;
    bool step(flowsim::Entity& npc, const flowsim::EntityPool& pool,
              double dt) {
        return flowsim::step_offroute_transition_core(
            npc, pool, dt,
            [this]() {
                ++relocate_calls;
                return relocate_ok;
            },
            [this](double& h) {
                h = tangent_h;
                return true;
            },
            [this](const char* msg) { warns.emplace_back(msg); });
    }
};

flowsim::Entity& add_transition_npc(flowsim::EntityPool& pool, double x,
                                    double y, double speed, double tx,
                                    double ty) {
    flowsim::Entity& npc = add_veh(pool, x, y, 0.0, speed);
    npc.vx = speed;
    npc.vy = 0.0;
    npc.route_dir = 0;
    npc.offroute_transition = true;
    npc.offroute_target_x = tx;
    npc.offroute_target_y = ty;
    npc.offroute_target_z = 0.0;
    npc.offroute_road_id = 7;
    npc.offroute_lane_id = -1;
    npc.offroute_route_dir = 1;
    npc.offroute_s = 2.0;
    npc.offroute_offset = -1.75;
    npc.offroute_route_s = 100.0;
    npc.offroute_wait_time = 0.0;
    npc.scenario_id = 25;  // actor 号与 pool id 不同，WARN 须报 actor
    return npc;
}

void test_offroute_transition_integration() {
    const double dt = 0.05;
    // 1. Arrival hold (occupant inside 6m ahead) -> occupant clears ->
    //    lands next tick without needing speed restored first.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        auto& occ = add_veh(pool, 3.0, 0.0, 0.0, 0.0);
        OffrouteFake fake;
        npc.x += npc.vx * dt;  // step_bicycle pre-integration
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);       // held, not landed/stacked
        CHECK(npc.speed == 0.0);
        CHECK(std::fabs(npc.x) < 1e-9);       // pre-integration undone
        CHECK(npc.offroute_wait_time > 0.0);  // hold timer running
        CHECK(fake.relocate_calls == 0);
        occ.x = 30.0;  // occupant clears
        CHECK(fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 1 && npc.road_id == 7 && npc.lane_id == -1);
        CHECK(std::fabs(npc.x - 0.4) < 1e-9);
        CHECK(npc.offroute_wait_time == 0.0);
        CHECK(fake.relocate_calls == 1);
    }
    // 2. Relocate failure falls back: transition cleared, route_dir stays
    //    0, position not snapped onto the landing point.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        OffrouteFake fake;
        fake.relocate_ok = false;
        npc.x += npc.vx * dt;
        CHECK(!fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 0);
        CHECK(std::fabs(npc.x) < 1e-9);
        CHECK(npc.offroute_wait_time == 0.0);
        // Relocate failure must WARN (docs contract), never silent.
        CHECK(fake.warns.size() == 1);
        CHECK(fake.warns[0].find("reason=relocate_failed") !=
              std::string::npos);
        CHECK(fake.warns[0].find("actor=25") != std::string::npos);
        CHECK(fake.warns[0].find("target=(0.4,0.0)") != std::string::npos);
        CHECK(fake.warns[0].find("wait=") != std::string::npos);
    }
    // 3. Double-integration undo: vx/vy pre-integrated by step_bicycle,
    //    crossing step is the tick's only displacement (0.5m, not 1.0m).
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 15.0, 0.0);
        OffrouteFake fake;
        npc.x += npc.vx * dt;
        npc.y += npc.vy * dt;
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);
        CHECK(std::fabs(npc.x - 10.0 * dt) < 1e-9);
        CHECK(std::fabs(npc.y) < 1e-9);
    }
    // 4. Timeout escape, hard ring free: occupant parked 3.6m past the
    //    landing point (soft-blocked, hard-clear). Hold WARN fires once
    //    past 2s; at 5s the NPC lands instead of freezing forever.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        auto& occ = add_veh(pool, 4.0, 0.0, 0.0, 0.0);
        occ.scenario_id = 77;
        OffrouteFake fake;
        const double hdt = 0.25;  // exact binary steps: 20 ticks = 5.0s
        npc.x += npc.vx * hdt;
        for (int i = 0; i < 19; ++i) {
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);  // still holding before 5s
        }
        CHECK(fake.step(npc, pool, hdt));    // tick 20: wait = 5.0s
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 1);
        CHECK(std::fabs(npc.x - 0.4) < 1e-9);
        CHECK(npc.offroute_wait_time == 0.0);
        int hold_warns = 0;
        bool saw_occupant = false;
        bool saw_escape = false;
        for (const auto& w : fake.warns) {
            if (w.find("offroute hold actor=25") != std::string::npos) {
                ++hold_warns;
                // First hold WARN names the escape direction.
                if (w.find("escape=land_if_hard_ring_free_else_abandon_at_5s") !=
                    std::string::npos) {
                    saw_escape = true;
                }
            }
            // Occupant by actor number (77), not pool id, with distance.
            if (w.find("occupant_actor=77") != std::string::npos &&
                w.find("occupant_dist=3.6m") != std::string::npos) {
                saw_occupant = true;
            }
        }
        CHECK(hold_warns == 1);  // once per episode, no spam
        CHECK(saw_occupant);
        CHECK(saw_escape);
        CHECK(fake.warns.size() == 2);  // hold WARN + timeout-land WARN
    }
    // 5. Timeout abandon, hard ring blocked: occupant 1.1m past landing.
    //    At 5s transition is abandoned with WARN, route_dir stays 0 for
    //    continuation/stub-loop retry, position never snapped.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        add_veh(pool, 1.5, 0.0, 0.0, 0.0);
        OffrouteFake fake;
        const double hdt = 0.25;
        npc.x += npc.vx * hdt;
        for (int i = 0; i < 20; ++i) {
            CHECK(fake.step(npc, pool, hdt));
        }
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 0);
        CHECK(std::fabs(npc.x) < 1e-9);
        CHECK(npc.offroute_wait_time == 0.0);
        CHECK(fake.relocate_calls == 0);
        bool saw_abandon = false;
        for (const auto& w : fake.warns) {
            if (w.find("reason=arrival_occupied_hard_blocked") !=
                std::string::npos) {
                saw_abandon = true;
            }
        }
        CHECK(saw_abandon);
    }
    // 6. Behind follower does not block arrival (queueing at box centre),
    //    but a follower inside the hard 2.5m ring still blocks.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        add_veh(pool, -4.0, 0.0, 0.0, 0.0);  // 4.4m behind landing point
        OffrouteFake fake;
        npc.x += npc.vx * dt;
        CHECK(fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);  // landed ahead of follower
        CHECK(npc.route_dir == 1);
    }
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        add_veh(pool, -1.5, 0.0, 0.0, 0.0);  // 1.9m from landing: hard ring
        OffrouteFake fake;
        npc.x += npc.vx * dt;
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);  // held
        CHECK(npc.speed == 0.0);
    }
    // 7. speed=0 mid-box hold also times out and abandons (no permanent
    //    freeze in transition state).
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.0, 15.0, 0.0);
        OffrouteFake fake;
        const double hdt = 0.25;
        for (int i = 0; i < 19; ++i) {
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
            CHECK(std::fabs(npc.x) < 1e-9);
        }
        CHECK(fake.step(npc, pool, hdt));
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 0);
        CHECK(npc.offroute_wait_time == 0.0);
        bool saw_abandon = false;
        for (const auto& w : fake.warns) {
            if (w.find("reason=speed_zero_timeout") != std::string::npos) {
                saw_abandon = true;
            }
            // No occupant: explicit none, never occupant=-1 noise.
            CHECK(w.find("occupant=-1") == std::string::npos);
            CHECK(w.find("occupant_actor=none") != std::string::npos);
        }
        CHECK(saw_abandon);
    }
    // 8. Landing heading is rate-limited toward the tangent (0.6 rad/s),
    //    not snapped, even when the tangent is 1 rad away.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        OffrouteFake fake;
        fake.tangent_h = 1.0;
        npc.x += npc.vx * dt;
        CHECK(fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);
        CHECK(std::fabs(npc.heading - 0.6 * dt) < 1e-9);
        // Residual stays pending: following ticks keep blending at
        // 0.6 rad/s toward the tangent instead of snapping in one tick.
        CHECK(npc.offroute_heading_align);
        double h = npc.heading;
        bool aligned = false;
        int ticks = 0;
        while (!aligned && ticks < 200) {
            const double prev = h;
            h = flowsim::offroute_blend_heading(h, 1.0, dt, aligned);
            CHECK(std::fabs(h - prev) <= 0.6 * dt + 1e-9);
            ++ticks;
        }
        CHECK(aligned);
        CHECK(std::fabs(h - 1.0) < 1e-9);
        CHECK(ticks > 10);  // ~0.97 rad residual takes many ticks, no snap
    }
    // 7. High-speed approach hard stop: 25m/s freezes pre-hold step
    //    1.25m, but the hold arrival reach is absolutely capped at
    //    0.9m (< temporal invariant 1.0m stationary threshold), so a
    //    standstill landing never snaps 1.2m in one tick.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 25.0, 1.2, 0.0);
        auto& occ = add_veh(pool, 4.2, 0.0, 0.0, 0.0);
        OffrouteFake fake;
        npc.x += npc.vx * dt;  // step_bicycle pre-integration
        CHECK(fake.step(npc, pool, dt));  // arrival occupied -> hold
        CHECK(npc.offroute_transition);
        CHECK(npc.speed == 0.0);
        CHECK(npc.offroute_pre_hold_step_m > 1.0);  // frozen 1.25m
        occ.x = 30.0;  // occupant clears while npc stands still 1.2m out
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);  // cap 0.9m: no 1.2m snap landing
        CHECK(std::fabs(npc.x) < 1e-9);
        npc.x = 0.35;  // now 0.85m out, inside the cap
        CHECK(fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);  // lands, snap 0.85m <= 0.9m
        CHECK(std::fabs(npc.x - 1.2) < 1e-9);
    }
    // 8. Hold WARN cross-episode cooldown: a vehicle inside its 30s
    //    cooldown does not re-WARN on a fresh hold episode (intermittent
    //    creep used to spam 24 lines / 120s); abandon WARN still fires.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.0, 15.0, 0.0);
        npc.offroute_warn_cooldown_s = 10.0;
        OffrouteFake fake;
        const double hdt = 0.25;
        for (int i = 0; i < 20; ++i) {  // 5s unexplained stall -> abandon
            CHECK(fake.step(npc, pool, hdt));
        }
        CHECK(!npc.offroute_transition);
        int hold_warns = 0;
        for (const auto& w : fake.warns) {
            if (w.find("offroute hold actor=") != std::string::npos) {
                ++hold_warns;
            }
        }
        CHECK(hold_warns == 0);          // suppressed by cooldown
        CHECK(!fake.warns.empty());      // abandon WARN never suppressed
        CHECK(npc.offroute_warn_cooldown_s < 10.0);  // ticking down
    }
}

void test_offroute_hold_r2() {
    const double dt = 0.05;
    const double hdt = 0.25;  // exact binary steps
    // 1. Creep 0.05 m/s mid-box: timer runs (no per-tick reset), WARN
    //    once with escape direction, abandons at 5s, position only
    //    crept ~0.25m (never snapped to the landing point).
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.05, 15.0, 0.0);
        OffrouteFake fake;
        for (int i = 0; i < 19; ++i) {
            npc.x += npc.vx * hdt;  // step_bicycle pre-integration
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
        }
        CHECK(npc.offroute_wait_time > 4.0);  // accumulated, not reset
        npc.x += npc.vx * hdt;
        CHECK(fake.step(npc, pool, hdt));     // tick 20: wait = 5.0s
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 0);
        CHECK(npc.x > 0.1 && npc.x < 0.5);    // crept, not teleported
        int hold_warns = 0;
        bool saw_abandon = false;
        for (const auto& w : fake.warns) {
            if (w.find("reason=creep_no_progress") != std::string::npos &&
                w.find("escape=abandon_at_5s") != std::string::npos) {
                ++hold_warns;
            }
            if (w.find("reason=creep_no_progress_timeout") !=
                std::string::npos) {
                saw_abandon = true;
            }
        }
        CHECK(hold_warns == 1);
        CHECK(saw_abandon);
    }
    // 2. Creep recovery: speeding back up past the progress speed resets
    //    the timer and the once-per-episode WARN latch.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.05, 15.0, 0.0);
        OffrouteFake fake;
        for (int i = 0; i < 12; ++i) CHECK(fake.step(npc, pool, hdt));
        CHECK(npc.offroute_wait_time > 2.0);
        npc.speed = 10.0;
        npc.vx = 10.0;
        npc.x += npc.vx * hdt;  // step_bicycle pre-integration
        CHECK(fake.step(npc, pool, hdt));
        CHECK(npc.offroute_transition);
        CHECK(npc.offroute_wait_time == 0.0);
        CHECK(!npc.offroute_hold_warned);
    }
    // 3. Legal red light: speed=0 in StopForTL is not escaped at 5s and
    //    stays silent through the longest scenario red (red_s=100s,
    //    urban_challenge); WARN at 105s, abandon at 120s.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.0, 15.0, 0.0);
        npc.state = flowsim::NpcState::StopForTL;
        OffrouteFake fake;
        for (int i = 0; i < 400; ++i) {  // 100s: longest red_s in scenarios/
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
        }
        CHECK(fake.warns.empty());  // even a 100s red: no WARN, no teleport
        for (int i = 0; i < 79; ++i) {  // to 119.75s (WARN fires at 105s)
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
        }
        CHECK(fake.step(npc, pool, hdt));  // 120.0s: legal-stop escape
        CHECK(!npc.offroute_transition);
        CHECK(npc.route_dir == 0);
        CHECK(fake.warns.size() == 2);  // 105s hold WARN + abandon WARN
        CHECK(fake.warns[0].find("escape=abandon_at_120s_legal_stop") !=
              std::string::npos);
    }
    // 4. Queue creep behind a lead (Follow + lead) is a legal stop too;
    //    Follow without a lead is unexplained and escapes at 5s.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.05, 15.0, 0.0);
        auto& lead = add_veh(pool, 8.0, 0.0, 0.0, 0.0);
        npc.state = flowsim::NpcState::Follow;
        npc.lead_id = lead.id;
        npc.follow_gap = 3.0;
        OffrouteFake fake;
        for (int i = 0; i < 40; ++i) {  // 10s queue creep
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
        }
        CHECK(fake.warns.empty());
    }
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.0, 15.0, 0.0);
        npc.state = flowsim::NpcState::Follow;  // no lead: unexplained
        OffrouteFake fake;
        for (int i = 0; i < 20; ++i) CHECK(fake.step(npc, pool, hdt));
        CHECK(!npc.offroute_transition);  // abandoned at 5s
    }
    // 5. Arrival reach capped at the pre-hold step: standstill with
    //    target_vx=25 does not jump 0.7m in one tick (old target_vx*dt
    //    reach was 1.25m); after a real 10 m/s approach (step 0.5m) the
    //    hold recovery reach is 0.5m, still not 0.7m.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 0.0, 0.7, 0.0);
        npc.target_vx = 25.0;
        npc.offroute_wait_time = 1.0;  // already in a hold episode
        OffrouteFake fake;
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);  // held, not landed
        CHECK(std::fabs(npc.x) < 1e-9);  // no snap
        CHECK(fake.relocate_calls == 0);
    }
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.7, 0.0);
        npc.target_vx = 25.0;
        auto& occ = add_veh(pool, 3.0, 0.0, 0.0, 0.0);
        OffrouteFake fake;
        npc.x += npc.vx * dt;  // step_bicycle pre-integration
        // dist 0.7 > step 0.5: crossing step moves 0.5m toward landing.
        CHECK(fake.step(npc, pool, dt));
        CHECK(std::fabs(npc.x - 0.5) < 1e-9);
        // Now 0.2m out, occupant blocks arrival: hold, speed zeroed,
        // pre-hold step frozen at 0.5m.
        npc.x += npc.vx * dt;
        CHECK(fake.step(npc, pool, dt));
        CHECK(npc.offroute_transition);
        CHECK(npc.speed == 0.0);
        CHECK(std::fabs(npc.offroute_pre_hold_step_m - 0.5) < 1e-9);
        occ.x = 30.0;  // clears: recovery lands within pre-hold step
        CHECK(fake.step(npc, pool, dt));
        CHECK(!npc.offroute_transition);
        CHECK(std::fabs(npc.x - 0.7) < 1e-9);
        CHECK(npc.offroute_pre_hold_step_m == 0.0);
    }
    // 6. Queued occupant inside the hard ring: abandon stretches to
    //    legal-stop magnitude instead of teleporting the queue at 5s;
    //    once the occupant is no longer queued, escape proceeds.
    {
        flowsim::EntityPool pool;
        auto& npc = add_transition_npc(pool, 0.0, 0.0, 10.0, 0.4, 0.0);
        auto& occ = add_veh(pool, 1.5, 0.0, 0.0, 0.0);
        occ.state = flowsim::NpcState::Follow;
        OffrouteFake fake;
        npc.x += npc.vx * hdt;
        for (int i = 0; i < 40; ++i) {  // 10s: past 5s, still holding
            CHECK(fake.step(npc, pool, hdt));
            CHECK(npc.offroute_transition);
        }
        occ.state = flowsim::NpcState::Cruise;  // no longer explained
        CHECK(fake.step(npc, pool, hdt));
        CHECK(!npc.offroute_transition);  // abandoned
        CHECK(npc.route_dir == 0);
    }
}

void test_oncoming_recycle_stretch() {
    using flowsim::OncomingSegInfo;
    using flowsim::oncoming_recycle_target;
    /* cbd_avenue 大环缩影：主干双向 1700 → 虚拟跳段 671 → 单向匝道。
     * 对向车在主干段回收必须落在主干段内，不得去 route 末端匝道。 */
    const OncomingSegInfo cbd[] = {
        {0.0, 1700.0, false, true},
        {1700.0, 671.0, true, false},
        {2371.0, 201.0, false, false},
    };
    const double t = oncoming_recycle_target(cbd, 3, 0, 130.0);
    CHECK(std::fabs(t - 1570.0) < 1e-9);
    /* 当前段已是单向匝道（存量逆行车）：回退到第一个双向段。 */
    const double t2 = oncoming_recycle_target(cbd, 3, 2, 130.0);
    CHECK(std::fabs(t2 - 1570.0) < 1e-9);
    /* 相邻双向段合并为一条 stretch。 */
    const OncomingSegInfo two[] = {
        {0.0, 500.0, false, true},
        {500.0, 500.0, false, true},
        {1000.0, 200.0, false, false},
    };
    CHECK(std::fabs(oncoming_recycle_target(two, 3, 0, 100.0) - 900.0) < 1e-9);
    /* 无双向段 → -1 回退旧行为；短段不循环。 */
    const OncomingSegInfo oneway[] = {{0.0, 800.0, false, false}};
    CHECK(oncoming_recycle_target(oneway, 1, 0, 100.0) < 0.0);
    const OncomingSegInfo stub[] = {{0.0, 20.0, false, true}};
    CHECK(oncoming_recycle_target(stub, 1, 0, 100.0) < 0.0);
    /* R2 必须修三形态：cur 中段 / 短尾段 / 首桩短。
     * 中段：cur 在 stretch 中间段，目标按整段末端算。 */
    const OncomingSegInfo mid[] = {
        {0.0, 400.0, false, true},
        {400.0, 400.0, false, true},
        {800.0, 400.0, false, true},
        {1200.0, 300.0, false, false},
    };
    CHECK(std::fabs(oncoming_recycle_target(mid, 4, 1, 100.0) - 1100.0) < 1e-9);
    /* 短尾段：cur 在长 stretch 的 20m 尾段，向后扩仍认整段，
     * 不得因尾段 <30 返回 -1 回退旧落点。 */
    const OncomingSegInfo tail[] = {
        {0.0, 1000.0, false, true},
        {1000.0, 20.0, false, true},
        {1020.0, 671.0, true, false},
        {1691.0, 201.0, false, false},
    };
    CHECK(std::fabs(oncoming_recycle_target(tail, 4, 1, 130.0) - 890.0) < 1e-9);
    /* 首桩短：cur 非双向、第一个双向段是 20m 短桩，跳过短桩
     * 用后面的长 stretch。 */
    const OncomingSegInfo stub_first[] = {
        {0.0, 20.0, false, true},
        {20.0, 500.0, false, false},
        {520.0, 800.0, false, true},
        {1320.0, 200.0, false, false},
    };
    CHECK(std::fabs(oncoming_recycle_target(stub_first, 4, 1, 100.0) - 1220.0) < 1e-9);
    /* bounds 输出：occupancy 步进钳回的依据，lo/hi 在 stretch 内。 */
    double lo = -1.0, hi = -1.0;
    const double tb = oncoming_recycle_target(tail, 4, 1, 50.0, &lo, &hi);
    CHECK(std::fabs(tb - 970.0) < 1e-9);
    CHECK(std::fabs(lo - 10.0) < 1e-9);
    CHECK(std::fabs(hi - 1015.0) < 1e-9);
    CHECK(tb >= lo && tb <= hi);
}

}  // namespace

int main() {
    test_crossing_yields_to_ego();
    test_parallel_same_lane_does_not_trigger_crossing_yield();
    test_earlier_npc_does_not_yield_to_later_npc();
    test_npc_yields_to_crosswalk_pedestrian();
    test_left_turn_arrow_signal_contract();
    test_offroute_continue_helpers();
    test_surface_recycle_and_lane_change_safety();
    test_guardrail_clamp_lane_drop_and_pedestrian_yield();
    test_phantom_route_lead_and_low_speed_zipper();
    test_offroute_transition_integration();
    test_offroute_hold_r2();
    test_oncoming_recycle_stretch();
    std::printf("test_npc_yield: all 12 tests passed\n");
    return 0;
}
