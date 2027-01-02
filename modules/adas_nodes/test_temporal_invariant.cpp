/* test_temporal_invariant.cpp -- temporal invariant teleport-window rules.
 *
 * Regression (park_to_park_city 600s, actor37, total=2): recycle_npc
 * respawns an NPC on a road whose tangent differs from the old road by
 * >1.6 rad. Position/accel checks already exempt the teleport window,
 * but the heading check did not, so a designed respawn failed as a
 * heading snap. Teleport is a whole-pose discontinuity (landing heading
 * = new road tangent, speed reset to 0); heading must follow the same
 * exemption as dpos. Non-teleport snaps must still fail.
 */
#include "flowsim/sim_digest.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                              do {                                                                             if (!(cond)) {                                                                   std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,                              #cond);                                                         std::abort();                                                            }                                                                        } while (0)

namespace {

flowsim::DynamicDigest make_digest(int frame, double heading, double x,
                                   uint32_t teleport_cycle, int type = 1,
                                   bool maneuver = false) {
    flowsim::DynamicDigest d{};
    d.sim_time = frame / 60.0;
    d.frame = frame;
    d.ego_centered = false;
    d.origin[0] = d.origin[1] = 0.0;
    d.maneuver = maneuver;
    flowsim::ActorDigest a{};
    a.id = 37;
    a.type = type;
    a.pos[0] = x;
    a.pos[1] = 0.0;
    a.pos[2] = 0.0;
    a.heading = heading;
    a.speed = 0.0;
    a.road_id = 5;
    a.lane_id = -1;
    a.s = 100.0;
    a.route_dir = 1;
    a.last_teleport_cycle = teleport_cycle;
    d.actors.push_back(a);
    return d;
}

/* Recycle inside the sampling window: 200m position jump + 2.8 rad
 * heading jump, teleport marked between prev and curr -> no FAIL. */
void test_teleport_window_heading_exempt() {
    auto r = flowsim::check_temporal_invariants(
        make_digest(600, 0.0, 0.0, 0), make_digest(660, 2.8, 200.0, 630),
        1.0);
    CHECK(r.failed == 0);
    /* Exemption is auditable, not silent: counted + detail line. */
    CHECK(r.teleport_exemptions == 1);
    CHECK(r.details.find("EXEMPT") != std::string::npos);
}

/* Same heading jump without any teleport is a real snap -> FAIL. */
void test_heading_snap_without_teleport_fails() {
    auto r = flowsim::check_temporal_invariants(
        make_digest(600, 0.0, 0.0, 0), make_digest(660, 2.8, 0.0, 0), 1.0);
    CHECK(r.failed >= 1);
}

/* A stale teleport marker from before the window must not exempt a
 * later snap (exemption is window-scoped, not history-scoped). */
void test_stale_teleport_does_not_exempt() {
    auto r = flowsim::check_temporal_invariants(
        make_digest(600, 0.0, 0.0, 500), make_digest(660, 2.8, 0.0, 500),
        1.0);
    CHECK(r.failed >= 1);
}

/* Ego maneuver grace covers dpos/accel transients, not heading snaps:
 * a u-turn rotates continuously, so a 2.8 rad jump in 1s still fails. */
void test_ego_maneuver_does_not_exempt_heading() {
    auto r = flowsim::check_temporal_invariants(
        make_digest(600, 0.0, 0.0, 0, 0, true),
        make_digest(660, 2.8, 0.0, 0, 0, true), 1.0);
    CHECK(r.failed >= 1);
}

/* Ordinary continuous rotation within yaw_max passes. */
void test_continuous_heading_passes() {
    auto r = flowsim::check_temporal_invariants(
        make_digest(600, 0.0, 0.0, 0), make_digest(660, 0.5, 0.0, 0), 1.0);
    CHECK(r.failed == 0);
    CHECK(r.teleport_exemptions == 0);
}

}  // namespace

int main() {
    test_teleport_window_heading_exempt();
    test_heading_snap_without_teleport_fails();
    test_stale_teleport_does_not_exempt();
    test_ego_maneuver_does_not_exempt_heading();
    test_continuous_heading_passes();
    std::printf("test_temporal_invariant: all passed\n");
    return 0;
}
