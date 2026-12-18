#include "accel_lane_policy.h"
#include "merge_back_policy.h"

#include <limits>

#include <cmath>
#include <cstdio>

static int g_fails = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s\n", msg);                           \
            ++g_fails;                                                        \
        }                                                                     \
    } while (0)

static flowengine::AccelLaneInput base_out() {
    flowengine::AccelLaneInput in;
    in.lane_count = 8;
    in.oneway = false;
    in.current_idx = 7;
    in.cruise_mps = 100.0 / 3.6;
    in.speed_mps = in.cruise_mps * 0.5;
    in.inner_lane_empty = true;
    return in;
}

static void test_hold_and_step() {
    const double cruise = 100.0 / 3.6;
    flowengine::AccelLaneInput in = base_out();
    in.speed_mps = 14.0; /* above 85% of the 15 m/s fallback, below 85% of 27.8 */
    auto d = flowengine::decide_accel_lane(in);
    CHECK(d.active && d.holding && !d.merge_inward, "slow outbound holds");
    CHECK(d.target_lane == 7, "already on the outer lane stays there");

    in.current_idx = 5;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.target_lane == 6, "outbound steps one lane toward the outside");
    CHECK(!d.merge_inward, "below 85% does not merge inward");

    /* The return leg uses the same lane-index frame (outer = lane_count-1),
     * so it behaves identically to the outbound leg. */
    in = base_out();
    in.current_idx = 7;
    in.speed_mps = cruise * 0.5;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.target_lane == 7 && !d.merge_inward,
          "return holds the outer lane");

    in.current_idx = 5;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.target_lane == 6,
          "return steps one lane toward the outside");
}

static void test_release() {
    const double cruise = 100.0 / 3.6;
    flowengine::AccelLaneInput in = base_out();
    in.speed_mps = cruise * 0.85;
    in.inner_lane_empty = true;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(!d.holding && d.merge_inward && d.target_lane == 6,
          "at 85% an empty inner lane is taken");

    in.inner_lane_empty = false;
    in.inner_lead_mps = cruise * 0.70;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.merge_inward && d.target_lane == 6, "a fast inner lead is taken");

    in.inner_lead_mps = cruise * 0.50;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.active && !d.holding && !d.merge_inward, "a slow inner lead is refused");

    in.current_idx = 7;
    in.speed_mps = cruise * 0.85;
    in.inner_lane_empty = true;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.merge_inward && d.target_lane == 6,
          "return merges inward one lane");

    in.inner_lane_empty = false;
    in.inner_lead_mps = cruise * 0.4;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.merge_inward, "return also refuses a slow inner lead");
}

static void test_inactive() {
    flowengine::AccelLaneInput in = base_out();
    in.lane_count = 4;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(!d.active, "narrower roads are outside this policy");
    in.lane_count = 8;
    in.oneway = true;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.active, "oneway roads are outside this policy");
}

static void test_lane_drop_forbidden_zone() {
    /* 8 车道双向本向 4 条，前方缩减到 2 条：250m 内禁 holding 外移 */
    flowengine::AccelLaneInput in = base_out();
    in.current_idx = 5;
    in.upcoming_own_lanes = 2;
    in.dist_to_lane_drop_m = 240.0;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(d.active && d.holding && d.drop_zone, "drop zone flagged inside 250m");
    CHECK(d.target_lane == 5, "no outward step inside drop forbidden zone");

    in.dist_to_lane_drop_m = 250.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.drop_zone && d.target_lane == 5, "250m boundary still forbidden");

    in.dist_to_lane_drop_m = 251.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.target_lane == 5,
          "outside 250m still no step into a lane known to disappear");

    /* 幸存集内的外移在 250m 外放行：缩减到本向 3 条（幸存 lane<=6），
     * lane5->6 目标在幸存集内 */
    in.upcoming_own_lanes = 3;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.target_lane == 6,
          "outside 250m step within surviving lanes allowed");
    in.upcoming_own_lanes = 2;

    /* 已在最外侧：禁区内保持，不再外移（也无处可移） */
    in.current_idx = 7;
    in.dist_to_lane_drop_m = 100.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.drop_zone && d.target_lane == 7, "outer lane holds inside drop zone");

    /* upcoming 不小于本向车道数不是缩减 */
    in.current_idx = 5;
    in.upcoming_own_lanes = 4;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.target_lane == 6, "no drop when upcoming >= own lanes");

    /* 无缩减信息保持旧行为 */
    in.upcoming_own_lanes = -1;
    in.dist_to_lane_drop_m = -1.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.target_lane == 6, "unknown topology keeps legacy step");

    /* 距离 NaN 但已知缩减：fail-closed 按禁区 */
    in.upcoming_own_lanes = 2;
    in.dist_to_lane_drop_m = std::numeric_limits<double>::quiet_NaN();
    d = flowengine::decide_accel_lane(in);
    CHECK(d.drop_zone && d.target_lane == 5, "NaN drop distance fails closed");

    /* 速度达标向内并线不受禁区影响（向内是脱离消失车道） */
    in.dist_to_lane_drop_m = 100.0;
    in.speed_mps = in.cruise_mps * 0.9;
    in.inner_lane_empty = true;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.merge_inward && d.target_lane == 4,
          "inward merge still allowed inside drop zone");
}

static void test_merge_back_gate() {
    using flowengine::MergeBackBlock;
    flowengine::MergeBackInput in;
    CHECK(flowengine::merge_back_allowed(in), "straight road allows merge back");

    in.right_turn_ahead = true;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kTurnAhead,
          "right turn ahead blocks merge back");
    in.right_turn_ahead = false;
    in.left_turn_ahead = true;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kTurnAhead,
          "left turn ahead blocks merge back");
    in.left_turn_ahead = false;

    in.ahead_kappa = 0.05; /* R=20m 路口弯量级 */
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kCurvature,
          "tight curvature blocks merge back");
    in.ahead_kappa = 0.01;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kCurvature,
          "kappa at gate boundary blocks");
    in.ahead_kappa = std::numeric_limits<double>::quiet_NaN();
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kCurvature,
          "NaN kappa fails closed");
    in.ahead_kappa = 0.005;

    in.sec_since_turn_end = 2.9;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kTurnEndCooldown,
          "within 3s after turn end blocks merge back");
    in.sec_since_turn_end = 3.0;
    CHECK(flowengine::merge_back_allowed(in),
          "3s after turn end with low kappa allows merge back");
    in.sec_since_turn_end = std::numeric_limits<double>::quiet_NaN();
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kTurnEndCooldown,
          "NaN turn-end age fails closed");
}

int main() {
    test_hold_and_step();
    test_release();
    test_inactive();
    test_lane_drop_forbidden_zone();
    test_merge_back_gate();
    if (g_fails) {
        std::fprintf(stderr, "FAIL accel lane (%d)\n", g_fails);
        return 1;
    }
    std::printf("PASS accel lane\n");
    return 0;
}
