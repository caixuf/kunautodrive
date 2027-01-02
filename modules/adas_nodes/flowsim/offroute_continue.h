/**
 * offroute_continue.h — Transition/loop helpers for off-route NPCs (route_dir == 0)
 * when RoadPosition::advance() reaches an unlinked road boundary.
 */

#ifndef FLOWSIM_OFFROUTE_CONTINUE_H
#define FLOWSIM_OFFROUTE_CONTINUE_H

#include "entity.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace flowsim {

struct FlowRoadNetwork;
class Route;

struct RouteEndpointCand {
    int    route_idx{0};
    int    road_id{0};
    bool   is_virtual{false};
    double s0{0.0};
    double length{0.0};
    double start_x{0.0}, start_y{0.0}, start_z{0.0}, start_h{0.0};
    double end_x{0.0},   end_y{0.0},   end_z{0.0},   end_h{0.0};
};

struct OffrouteContinuation {
    bool   matched{false};
    int    route_idx{-1};
    int    road_id{-1};
    int    route_dir{0};
    double s_local{0.0};
    double dist_m{1e9};
};

inline double normalize_angle_pm_pi(double h) {
    while (h > M_PI)  h -= 2.0 * M_PI;
    while (h < -M_PI) h += 2.0 * M_PI;
    return h;
}

/**
 * Selects the closest aligned Route segment endpoint to seamlessly continue
 * an off-route NPC onto the central route (matching heading onto a seg
 * start, oncoming heading onto a seg end).
 *
 * Seam geometry, not raw distance: route seg endpoints are fillet-trimmed
 * back by R=12m (90deg junction) to 20m from the true junction centre, so
 * an NPC stopped at the centre sits that far *along* the seg tangent from
 * the endpoint it must continue onto, at lane-offset lateral distance.
 * Accept along-track gaps up to 25m on the approach side of the endpoint
 * (behind a start / beyond an end, 2m overshoot tolerance) with lateral
 * deviation <=12m (same road corridor, not a parallel street). A plain
 * radius gate at this size falsely matches perpendicular approaches whose
 * heading happens to align with a nearby seg start 20m to the side.
 * Heading alignment (cos>0.85), closest-wins and the caller's 15m
 * spawn-clearance check remain as guards.
 */
inline OffrouteContinuation select_offroute_route_continuation(
    double npc_x, double npc_y, double npc_z, double npc_heading,
    const RouteEndpointCand* cands, int cand_count) {
    OffrouteContinuation best;
    if (!cands || cand_count <= 0) {
        return best;
    }
    /* Decompose NPC position relative to an endpoint into along-track
     * (signed, +tangent direction) and lateral deviation. */
    auto seam = [](double ex, double ey, double eh,
                   double nx, double ny, double& along, double& lat) {
        const double tx = std::cos(eh), ty = std::sin(eh);
        const double rx = nx - ex, ry = ny - ey;
        along = rx * tx + ry * ty;
        lat = std::fabs(rx * ty - ry * tx);
    };
    for (int i = 0; i < cand_count; ++i) {
        const RouteEndpointCand& c = cands[i];
        if (c.is_virtual || c.road_id < 0 || c.length < 1.0) {
            continue;
        }
        const double eps = std::min(0.5, c.length * 0.1);
        if (std::fabs(npc_z - c.start_z) <= 2.2) {
            const double d = std::hypot(npc_x - c.start_x, npc_y - c.start_y);
            const double cos_h = std::cos(c.start_h - npc_heading);
            double along = 0.0, lat = 0.0;
            seam(c.start_x, c.start_y, c.start_h, npc_x, npc_y, along, lat);
            if (along >= -25.0 && along <= 2.0 && lat <= 12.0 &&
                cos_h > 0.85 && d < best.dist_m) {
                best.matched = true;
                best.route_idx = c.route_idx;
                best.road_id = c.road_id;
                best.route_dir = 1;
                best.s_local = c.s0 + eps;
                best.dist_m = d;
            }
        }
        if (std::fabs(npc_z - c.end_z) <= 2.2) {
            const double d = std::hypot(npc_x - c.end_x, npc_y - c.end_y);
            const double cos_h = std::cos(c.end_h - npc_heading);
            double along = 0.0, lat = 0.0;
            seam(c.end_x, c.end_y, c.end_h, npc_x, npc_y, along, lat);
            if (along <= 25.0 && along >= -2.0 && lat <= 12.0 &&
                cos_h < -0.85 && d < best.dist_m) {
                best.matched = true;
                best.route_idx = c.route_idx;
                best.road_id = c.road_id;
                best.route_dir = -1;
                best.s_local = c.s0 + std::max(0.0, c.length - eps);
                best.dist_m = d;
            }
        }
    }
    return best;
}

/**
 * Picks a drivable lane ID with the requested OpenDRIVE sign (-1 for forward
 * right-hand lanes, +1 for oncoming lanes), preserving preferred magnitude when
 * available or falling back to the closest lane to centerline.
 */
inline int pick_directional_lane(const std::vector<int>& lanes,
                                 int preferred_abs_lane,
                                 int want_sign) {
    if (lanes.empty() || want_sign == 0) {
        return 0;
    }
    const int target = (want_sign < 0) ? -std::max(1, preferred_abs_lane)
                                       :  std::max(1, preferred_abs_lane);
    int best = 0;
    int best_abs = 1000000;
    for (int id : lanes) {
        if ((want_sign < 0 && id >= 0) || (want_sign > 0 && id <= 0)) {
            continue;
        }
        if (id == target) {
            return id;
        }
        if (std::abs(id) < best_abs) {
            best_abs = std::abs(id);
            best = id;
        }
    }
    return best;
}

/**
 * Returns true if no active vehicle (same elevation layer) lies within min_dist_m.
 */
inline bool has_spawn_clearance(const EntityPool& pool, int self_id,
                                double x, double y, double z,
                                double min_dist_m = 15.0) {
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& o = pool[i];
        if (!o.active || o.id == self_id || !o.is_vehicle()) {
            continue;
        }
        if (std::fabs(o.z - z) > 2.2) {
            continue;
        }
        if (std::hypot(o.x - x, o.y - y) < min_dist_m) {
            return false;
        }
    }
    return true;
}

/* Offroute transition hold/escape contract (see docs/SIM_DIGEST.md §2.5):
 * arrival clearance 6m (tighter than 15m registration so a follower queued
 * at the box centre cannot deadlock the crossing vehicle); hold accumulates
 * offroute_wait_time, WARN once past 2s, escape at 5s -- land if the hard
 * 2.5m ring is free, otherwise abandon the transition. */
constexpr double kOffrouteArrivalClearanceM = 6.0;
constexpr double kOffrouteHardClearanceM = 2.5;
constexpr double kOffrouteHoldWarnS = 2.0;
constexpr double kOffrouteHoldTimeoutS = 5.0;

struct OffrouteBlocker {
    bool   blocked{false};
    int    occupant_id{-1};
    double dist_m{1e9};
};

/**
 * Nearest vehicle blocking the registered landing point within min_dist_m.
 * A vehicle behind the NPC relative to the landing direction (queueing
 * follower) does not block the soft clearance ring -- the NPC lands ahead
 * of it -- but anything inside the hard 2.5m ring always blocks (centres
 * that close overlap regardless of approach side).
 */
inline OffrouteBlocker offroute_arrival_blocker(const EntityPool& pool,
                                                const Entity& npc,
                                                double min_dist_m) {
    double ux = npc.offroute_target_x - npc.x;
    double uy = npc.offroute_target_y - npc.y;
    const double ul = std::hypot(ux, uy);
    if (ul < 1e-6) {
        ux = std::cos(npc.heading);
        uy = std::sin(npc.heading);
    } else {
        ux /= ul;
        uy /= ul;
    }
    OffrouteBlocker best;
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& o = pool[i];
        if (!o.active || o.id == npc.id || !o.is_vehicle()) {
            continue;
        }
        if (std::fabs(o.z - npc.offroute_target_z) > 2.2) {
            continue;
        }
        const double d = std::hypot(o.x - npc.offroute_target_x,
                                    o.y - npc.offroute_target_y);
        if (d >= min_dist_m) {
            continue;
        }
        const double behind = (o.x - npc.x) * ux + (o.y - npc.y) * uy;
        if (behind < 0.0 && d >= kOffrouteHardClearanceM) {
            continue;  // queueing follower behind the NPC: not an occupant
        }
        if (d < best.dist_m) {
            best.blocked = true;
            best.occupant_id = o.id;
            best.dist_m = d;
        }
    }
    return best;
}

/**
 * Generates candidate local s offsets along an isolated stub road for looping
 * off-route NPCs so transient congestion at s=2m does not force a route flip.
 */
inline std::vector<double> stub_loop_candidates(double road_length) {
    std::vector<double> out;
    if (road_length < 10.0) {
        return out;
    }
    const double max_s = std::min(road_length - 8.0, 96.0);
    for (double s = 2.0; s <= max_s + 1e-6; s += 12.0) {
        out.push_back(s);
    }
    if (out.empty()) {
        out.push_back(2.0);
    }
    return out;
}

/**
 * One tick of junction-box crossing movement: advance (x,y) toward the
 * landing point by at most speed*dt. Returns true when the landing point
 * is reached this tick. Pure math so the no-teleport continuity contract
 * (per-tick displacement <= speed*dt) is unit-testable without a road
 * network.
 */
inline bool offroute_crossing_step(double& x, double& y,
                                   double target_x, double target_y,
                                   double speed, double dt) {
    const double dx = target_x - x;
    const double dy = target_y - y;
    const double dist = std::hypot(dx, dy);
    const double step = speed * dt;
    if (dist <= std::max(0.05, step)) {
        x = target_x;
        y = target_y;
        return true;
    }
    if (step <= 0.0) {
        return false;
    }
    x += dx / dist * step;
    y += dy / dist * step;
    return false;
}

/**
 * Prevents forward route_dir>0 NPC recycling from landing in underground garage
 * or ramp segments (route_s < surface_start_s). Places behind ego once ego has
 * cleared the surface entry by >=50m, otherwise safely ahead on the surface.
 */
inline double adjust_recycle_target_for_surface(double raw_target, int route_dir,
                                                double ego_route_s, double total_len,
                                                double surface_start_s, int entity_id) {
    if (total_len <= 0.0) {
        return 0.0;
    }
    double clamped = std::clamp(raw_target, 0.0, total_len);
    if (route_dir <= 0 || surface_start_s <= 0.5 || total_len <= surface_start_s + 10.0) {
        return clamped;
    }
    if (clamped >= surface_start_s) {
        return clamped;
    }
    if (ego_route_s >= surface_start_s + 50.0) {
        return surface_start_s;
    }
    const double max_ahead = std::max(surface_start_s, total_len - 20.0);
    const double downstream = std::max(
        surface_start_s + 30.0,
        ego_route_s + 200.0 + (double)(std::abs(entity_id) % 5) * 25.0);
    return std::clamp(downstream, surface_start_s, max_ahead);
}

/**
 * One tick of an offroute junction-box crossing, templated on road
 * callbacks so the integration behaviour (arrival hold, timeout escape,
 * relocate-failure fallback, double-integration undo) is unit-testable
 * without a road network. The production wrapper below passes road
 * lambdas; tests pass fakes. Callbacks:
 *   relocate()        -> bool, reposition road_pos onto the landing seg
 *   tangent_heading(h)-> bool, overwrite h with landing tangent heading
 *   warn(msg)         -> emit one WARN line (already formatted)
 *
 * Position is continuous throughout (step capped by speed*dt, landing
 * snap bounded by the same), so no teleport exemption is needed.
 *
 * Hold/escape: arrival clearance occupied or speed==0 accumulates
 * offroute_wait_time; crossing 2s WARNs once per hold episode (id /
 * landing point / occupant), at 5s the transition escapes instead of
 * freezing in the box forever -- arrival holds land if the hard 2.5m
 * ring is free, otherwise the transition is abandoned (route_dir stays
 * 0 and the caller's continuation/stub-loop retry takes over;
 * re-registration needs 15m clearance, so a still-occupied landing
 * cannot immediately re-enter hold). Moving, landing, abandoning and
 * recycle all reset the wait timer.
 */
template <typename RelocateFn, typename HeadingFn, typename WarnFn>
inline bool step_offroute_transition_core(Entity& npc, const EntityPool& pool,
                                          double dt, RelocateFn&& relocate,
                                          HeadingFn&& tangent_heading,
                                          WarnFn&& warn) {
    if (!npc.offroute_transition) {
        return false;
    }
    /* step_bicycle already integrated x/y by vx/vy*dt this tick (normal
     * branches overwrite it from road_pos). Undo it so the crossing step
     * below is the tick's only displacement -- otherwise the vehicle
     * crosses at double speed (park sample: 6m/0.25s at 12m/s). */
    npc.x -= npc.vx * dt;
    npc.y -= npc.vy * dt;

    auto land = [&]() -> bool {
        if (npc.offroute_route_dir > 0 && !relocate()) {
            npc.offroute_transition = false;
            npc.offroute_wait_time = 0.0;
            return false;
        }
        double h = npc.heading;
        (void)tangent_heading(h);
        npc.road_id = npc.offroute_road_id;
        npc.lane_id = npc.offroute_lane_id;
        npc.s = npc.offroute_s;
        npc.offset = npc.offroute_offset;
        npc.target_offset = npc.offroute_offset;
        npc.route_dir = npc.offroute_route_dir;
        npc.route_s = npc.offroute_route_s;
        npc.x = npc.offroute_target_x;
        npc.y = npc.offroute_target_y;
        npc.z = npc.offroute_target_z;
        /* Heading rate-limit at landing (0.6 rad/s, well inside the
         * temporal invariant yaw cap): crossing already lerps heading
         * toward the drive direction, so the residual to the tangent is
         * normally tiny; cap it so a misaligned landing cannot snap. */
        const double dh = normalize_angle_pm_pi(h - npc.heading);
        const double max_dh = 0.6 * dt;
        npc.heading = normalize_angle_pm_pi(
            npc.heading + std::clamp(dh, -max_dh, max_dh));
        npc.vx = npc.speed * std::cos(npc.heading);
        npc.vy = npc.speed * std::sin(npc.heading);
        npc.offroute_transition = false;
        npc.offroute_wait_time = 0.0;
        return true;
    };

    auto abandon = [&](const char* reason, int occupant_id) -> bool {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "offroute transition abandoned npc id=%d "
                      "target=(%.1f,%.1f) wait=%.1fs reason=%s occupant=%d; "
                      "route_dir stays 0, continuation/stub-loop retry "
                      "takes over",
                      npc.id, npc.offroute_target_x, npc.offroute_target_y,
                      npc.offroute_wait_time, reason, occupant_id);
        warn(buf);
        npc.offroute_transition = false;
        npc.offroute_wait_time = 0.0;
        return true;
    };

    /* Accumulate one hold tick; WARN once when crossing the 2s threshold
     * (wait only grows within an episode and resets on move/land/abandon,
     * so the crossing fires exactly once). Returns true when the 5s
     * timeout is reached and the caller must escape. */
    auto hold_tick = [&](const char* reason, int occupant_id) -> bool {
        const double prev = npc.offroute_wait_time;
        npc.offroute_wait_time += dt;
        if (prev < kOffrouteHoldWarnS &&
            npc.offroute_wait_time >= kOffrouteHoldWarnS) {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "offroute hold npc id=%d target=(%.1f,%.1f) "
                          "wait=%.1fs reason=%s occupant=%d",
                          npc.id, npc.offroute_target_x,
                          npc.offroute_target_y, npc.offroute_wait_time,
                          reason, occupant_id);
            warn(buf);
        }
        return npc.offroute_wait_time >= kOffrouteHoldTimeoutS;
    };

    const double dx = npc.offroute_target_x - npc.x;
    const double dy = npc.offroute_target_y - npc.y;
    const double dist = std::hypot(dx, dy);
    const double step = npc.speed * dt;
    /* Arrival reach: normally this tick's step. While holding (speed was
     * zeroed by the hold), reach extends to target_vx*dt -- the step the
     * vehicle was making before the hold -- so recovery lands as soon as
     * clearance frees instead of depending on the AI re-accelerating
     * first; the landing snap stays bounded by that same step. */
    double arrival_reach = std::max(0.05, step);
    if (npc.offroute_wait_time > 0.0) {
        arrival_reach = std::max(arrival_reach, npc.target_vx * dt);
    }
    if (dist <= arrival_reach) {
        const OffrouteBlocker blocker = offroute_arrival_blocker(
            pool, npc, kOffrouteArrivalClearanceM);
        if (!blocker.blocked) {
            return land();
        }
        npc.speed = 0.0;
        npc.vx = 0.0;
        npc.vy = 0.0;
        if (hold_tick("arrival_occupied", blocker.occupant_id)) {
            const OffrouteBlocker hard = offroute_arrival_blocker(
                pool, npc, kOffrouteHardClearanceM);
            if (!hard.blocked) {
                char buf[320];
                std::snprintf(buf, sizeof(buf),
                              "offroute hold timeout npc id=%d "
                              "target=(%.1f,%.1f) wait=%.1fs occupant=%d "
                              "outside hard %.1fm ring; landing",
                              npc.id, npc.offroute_target_x,
                              npc.offroute_target_y, npc.offroute_wait_time,
                              blocker.occupant_id, kOffrouteHardClearanceM);
                warn(buf);
                return land();
            }
            return abandon("arrival_occupied_hard_blocked",
                           hard.occupant_id);
        }
        return true;  // hold at box exit, retry next tick
    }
    if (step <= 0.0) {
        /* Stopped mid-box (lead/TL): hold, but the same timeout applies
         * so a permanently zeroed speed cannot freeze the NPC in the
         * transition state forever. */
        if (hold_tick("speed_zero", -1)) {
            return abandon("speed_zero_timeout", -1);
        }
        return true;
    }
    npc.offroute_wait_time = 0.0;  // moving again: hold episode over
    const double move_h = std::atan2(dy, dx);
    (void)offroute_crossing_step(npc.x, npc.y, npc.offroute_target_x,
                                 npc.offroute_target_y, npc.speed, dt);
    npc.z += (npc.offroute_target_z - npc.z) *
             std::min(1.0, step / dist);
    const double dh = normalize_angle_pm_pi(move_h - npc.heading);
    npc.heading = normalize_angle_pm_pi(
        npc.heading + dh * std::min(1.0, 2.0 * dt));
    npc.vx = npc.speed * std::cos(npc.heading);
    npc.vy = npc.speed * std::sin(npc.heading);
    return true;
}

}  // namespace flowsim

#if defined(FLOWSIM_ROAD_NETWORK_H) && defined(FLOWSIM_ROUTE_H)
#include "lane_frenet.h"

namespace flowsim {

/**
 * Computes road tangent heading at (rid, s, offset) using two-point finite
 * difference along the reference centerline so esmini lane-0 heading ambiguity
 * never flips orientation.
 */
inline bool compute_road_tangent_heading(FlowRoadNetwork& roads, int rid, double s,
                                         double offset, int route_dir, double& out_h) {
    WorldPos w0, w1;
    const double ds = 0.5;
    if (!roads.frenet_to_world(rid, 0, s, offset, w0)) {
        return false;
    }
    double hx = 0.0;
    double hy = 0.0;
    if (roads.frenet_to_world(rid, 0, s + ds, offset, w1)) {
        hx = w1.x - w0.x;
        hy = w1.y - w0.y;
    } else if (roads.frenet_to_world(rid, 0, std::max(0.0, s - ds), offset, w1)) {
        hx = w0.x - w1.x;
        hy = w0.y - w1.y;
    } else {
        return false;
    }
    if (hx * hx + hy * hy < 1e-10) {
        return false;
    }
    double h = std::atan2(hy, hx);
    if (route_dir < 0) {
        h += M_PI;
    }
    out_h = normalize_angle_pm_pi(h);
    return true;
}

inline bool apply_route_continuation(Entity& npc, const EntityPool& pool,
                                     FlowRoadNetwork& roads, const Route& route,
                                     uint32_t cycle) {
    std::vector<RouteEndpointCand> cands;
    cands.reserve((size_t)route.count());
    for (int i = 0; i < route.count(); ++i) {
        const RouteSeg& seg = route.seg(i);
        if (seg.is_virtual || seg.road_id < 0 || seg.length < 1.0) {
            continue;
        }
        WorldPos ws, we;
        if (!roads.frenet_to_world(seg.road_id, 0, seg.s0, 0.0, ws) ||
            !roads.frenet_to_world(seg.road_id, 0, seg.s0 + seg.length, 0.0, we)) {
            continue;
        }
        double sh = ws.h;
        double eh = we.h;
        (void)compute_road_tangent_heading(roads, seg.road_id, seg.s0, 0.0, 1, sh);
        (void)compute_road_tangent_heading(roads, seg.road_id, seg.s0 + seg.length, 0.0, 1, eh);
        RouteEndpointCand c;
        c.route_idx = i;
        c.road_id = seg.road_id;
        c.is_virtual = seg.is_virtual;
        c.s0 = seg.s0;
        c.length = seg.length;
        c.start_x = ws.x; c.start_y = ws.y; c.start_z = ws.z; c.start_h = sh;
        c.end_x = we.x;   c.end_y = we.y;   c.end_z = we.z;   c.end_h = eh;
        cands.push_back(c);
    }

    const OffrouteContinuation cont = select_offroute_route_continuation(
        npc.x, npc.y, npc.z, npc.heading, cands.data(), (int)cands.size());
    if (!cont.matched) {
        return false;
    }

    const int want_sign = (cont.route_dir > 0) ? -1 : 1;
    const int target_lane = pick_directional_lane(
        roads.drivable_lane_ids(cont.road_id, cont.s_local),
        std::max(1, std::abs(npc.lane_id)), want_sign);
    if (target_lane == 0) {
        return false;
    }

    const double target_offset = lane_center_t(roads, cont.road_id, target_lane, cont.s_local);
    WorldPos wp;
    if (!roads.frenet_to_world(cont.road_id, target_lane, cont.s_local, 0.0, wp)) {
        return false;
    }
    if (!has_spawn_clearance(pool, npc.id, wp.x, wp.y, wp.z, 15.0)) {
        return false;
    }
    /* 穿盒过渡：落点距当前位置 >1.5m 时不瞬移。fillet 修剪使段端点
     * 退到路口盒外 12m，NPC 在盒中心直接 relocate 即 15.4m 跳移
     * （park spike 62.4m/s id=25）。登记落点、保持 route_dir=0，
     * 由 step_offroute_transition 世界系直行穿盒后落位；不打
     * teleport 标记，temporal invariant 全程可检。 */
    if (std::hypot(wp.x - npc.x, wp.y - npc.y) > 1.5) {
        npc.offroute_transition = true;
        npc.offroute_target_x = wp.x;
        npc.offroute_target_y = wp.y;
        npc.offroute_target_z = wp.z;
        npc.offroute_road_id = cont.road_id;
        npc.offroute_lane_id = target_lane;
        npc.offroute_route_dir = cont.route_dir;
        npc.offroute_s = cont.s_local;
        npc.offroute_offset = target_offset;
        npc.offroute_route_s = route.to_route_s(cont.route_idx, cont.s_local);
        npc.offroute_wait_time = 0.0;
        return true;
    }
    if (cont.route_dir > 0 &&
        !npc.road_pos.relocate(roads, cont.road_id, target_lane, cont.s_local, 0.0)) {
        return false;
    }

    double h = normalize_angle_pm_pi(wp.h + (cont.route_dir < 0 ? M_PI : 0.0));
    (void)compute_road_tangent_heading(roads, cont.road_id, cont.s_local,
                                       target_offset, cont.route_dir, h);

    const double prev_x = npc.x;
    const double prev_y = npc.y;
    npc.road_id = cont.road_id;
    npc.lane_id = target_lane;
    npc.s = cont.s_local;
    npc.offset = target_offset;
    npc.target_offset = target_offset;
    npc.route_dir = cont.route_dir;
    npc.route_s = route.to_route_s(cont.route_idx, cont.s_local);
    npc.x = wp.x;
    npc.y = wp.y;
    npc.z = wp.z;
    npc.heading = h;
    npc.vx = npc.speed * std::cos(h);
    npc.vy = npc.speed * std::sin(h);
    npc.offroute_transition = false;
    npc.offroute_wait_time = 0.0;
    if (std::hypot(wp.x - prev_x, wp.y - prev_y) > 1.5) {
        npc.last_teleport_cycle = cycle;
    }
    return true;
}


/**
 * Production wrapper: advances the crossing with road-backed relocate /
 * tangent-heading callbacks. `warn` receives formatted WARN lines (the
 * caller routes them through LOG_WARN; this header stays logger-free so
 * the unit test can include it without the repo include path).
 */
template <typename WarnFn>
inline bool step_offroute_transition(Entity& npc, const EntityPool& pool,
                                     FlowRoadNetwork& roads, double dt,
                                     WarnFn&& warn) {
    return step_offroute_transition_core(
        npc, pool, dt,
        [&]() {
            return npc.road_pos.relocate(roads, npc.offroute_road_id,
                                         npc.offroute_lane_id,
                                         npc.offroute_s, 0.0);
        },
        [&](double& h) {
            return compute_road_tangent_heading(
                roads, npc.offroute_road_id, npc.offroute_s,
                npc.offroute_offset, npc.offroute_route_dir, h);
        },
        warn);
}

inline bool try_loop_offroute_stub(Entity& npc, const EntityPool& pool,
                                   FlowRoadNetwork& roads, uint32_t cycle) {
    RoadInfo ri;
    bool found = false;
    const int n_roads = roads.road_count();
    for (int i = 0; i < n_roads; ++i) {
        if (roads.road_info(i, ri) && (int)ri.id == npc.road_id) {
            found = true;
            break;
        }
    }
    if (!found || ri.length < 10.0) {
        return false;
    }

    const std::vector<double> cands = stub_loop_candidates(ri.length);
    for (double s_cand : cands) {
        /* Positive lanes travel toward -s: their upstream re-entry end is
         * the high-s end of the stub, mirrored from the low-s candidates. */
        const bool oncoming_lane = npc.lane_id > 0;
        const double s_loop = oncoming_lane ? (ri.length - s_cand) : s_cand;
        if (s_loop < 0.0 || s_loop > ri.length) {
            continue;
        }
        const std::vector<int> lanes = roads.drivable_lane_ids(npc.road_id, s_loop);
        int loop_lane = npc.lane_id;
        if (loop_lane == 0 ||
            std::find(lanes.begin(), lanes.end(), loop_lane) == lanes.end()) {
            loop_lane = pick_directional_lane(lanes, 1, oncoming_lane ? 1 : -1);
        }
        if (loop_lane == 0) {
            continue;
        }

        const double loop_offset = lane_center_t(roads, npc.road_id, loop_lane, s_loop);
        WorldPos wp;
        if (!roads.frenet_to_world(npc.road_id, loop_lane, s_loop, 0.0, wp)) {
            continue;
        }
        if (!has_spawn_clearance(pool, npc.id, wp.x, wp.y, wp.z, 10.0)) {
            continue;
        }
        if (!npc.road_pos.relocate(roads, npc.road_id, loop_lane, s_loop, 0.0)) {
            continue;
        }

        double h = normalize_angle_pm_pi(wp.h);
        (void)compute_road_tangent_heading(roads, npc.road_id, s_loop,
                                           loop_offset,
                                           loop_lane > 0 ? -1 : 1, h);

        npc.lane_id = loop_lane;
        npc.s = s_loop;
        npc.offset = loop_offset;
        npc.target_offset = loop_offset;
        npc.x = wp.x;
        npc.y = wp.y;
        npc.z = wp.z;
        npc.heading = h;
        npc.vx = npc.speed * std::cos(h);
        npc.vy = npc.speed * std::sin(h);
        npc.last_teleport_cycle = cycle;
        npc.offroute_transition = false;
        npc.offroute_wait_time = 0.0;
        return true;
    }
    return false;
}

/**
 * Finds the earliest route_s whose centerline elevation reaches `min_z`,
 * so underground garage/ramp starts are never targeted by surface recycling.
 */
inline double find_surface_route_s(const Route& route, FlowRoadNetwork* roads,
                                   double min_z = -0.35) {
    if (!route.ok() || !roads || !roads->loaded()) {
        return 0.0;
    }
    for (int i = 0; i < route.count(); ++i) {
        const RouteSeg& seg = route.seg(i);
        if (seg.is_virtual || seg.road_id < 0 || seg.length <= 0.0) {
            continue;
        }
        for (double ds = 0.0; ds <= seg.length + 1e-6; ds += 5.0) {
            const double s_loc = seg.s0 + std::min(ds, seg.length);
            WorldPos wp;
            if (roads->frenet_to_world(seg.road_id, 0, s_loc, 0.0, wp) &&
                wp.z >= min_z) {
                return route.to_route_s(i, s_loc);
            }
        }
    }
    return 0.0;
}

/**
 * Attempts to continue an off-route (route_dir == 0) NPC onto an aligned route
 * segment seam, or loop back onto its stub road with >=10m clearance.
 */
inline bool try_continue_offroute_npc(Entity& npc, const EntityPool& pool,
                                      FlowRoadNetwork* roads, const Route* route,
                                      uint32_t cycle) {
    if (npc.route_dir != 0 || !roads || !roads->loaded()) {
        return false;
    }
    if (route && route->ok() &&
        apply_route_continuation(npc, pool, *roads, *route, cycle)) {
        return true;
    }
    return try_loop_offroute_stub(npc, pool, *roads, cycle);
}

}  // namespace flowsim
#endif  // FLOWSIM_ROAD_NETWORK_H

#endif  // FLOWSIM_OFFROUTE_CONTINUE_H
