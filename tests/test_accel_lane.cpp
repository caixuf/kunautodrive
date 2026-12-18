#include "accel_lane_policy.h"
#include "merge_back_policy.h"
#include "road_speed_policy.h"
#include "trajectory_validity.h"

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
    /* 默认拓扑已知且确认无缩减；未知形态在专项用例里显式构造 */
    in.topology_known = true;
    in.upcoming_own_lanes = -1;
    in.dist_to_lane_drop_m = -1.0;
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

    /* 拓扑已知且确认无缩减（upcoming=-1）：正常外移 */
    in.upcoming_own_lanes = -1;
    in.dist_to_lane_drop_m = -1.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && !d.topology_unknown && d.target_lane == 6,
          "confirmed no drop keeps outward step");

    /* 拓扑未知（geometry 缺失/超龄）：holding 禁外移 fail-closed。
     * 旧口径与确认无缩减同编码 -1 并放行，正是评审实锤的变体。 */
    in.topology_known = false;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.topology_unknown && d.target_lane == 5,
          "unknown topology blocks outward step");
    /* 未知时即使 upcoming 残留旧缩减值也不置 drop_zone，靠
     * topology_unknown 单独钳制，归因不混 */
    in.upcoming_own_lanes = 2;
    in.dist_to_lane_drop_m = 100.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.topology_unknown && d.target_lane == 5,
          "stale topology values do not pose as drop zone");
    in.topology_known = true;

    /* upcoming=0：缩减后无幸存车道，任何外移都超出幸存集 */
    in.current_idx = 5;
    in.upcoming_own_lanes = 0;
    in.dist_to_lane_drop_m = 280.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.target_lane == 5,
          "upcoming=0 blocks outward step beyond surviving set");
    in.dist_to_lane_drop_m = 100.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.drop_zone && d.target_lane == 5,
          "upcoming=0 inside 250m is drop zone");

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

static void test_nonfinite_inputs() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    flowengine::AccelLaneInput in = base_out();
    in.current_idx = 5;
    /* NaN 速度旧口径落入 merge_inward 发起向内变道 */
    in.speed_mps = nan;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(!d.active && !d.holding && !d.merge_inward,
          "NaN speed makes no decision");
    in = base_out();
    in.current_idx = 5;
    in.cruise_mps = nan;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.active && !d.merge_inward, "NaN cruise makes no decision");
    in.cruise_mps = std::numeric_limits<double>::infinity();
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.active, "infinite cruise makes no decision");
}

static void test_merge_back_gate() {
    using flowengine::MergeBackBlock;
    flowengine::MergeBackInput in;
    /* 默认 inputs_fresh=false fail-closed：没数据不许归位 */
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kStaleInput,
          "stale inputs block merge back by default");
    in.inputs_fresh = true;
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
    /* kappa 是幅值，负值是非法输入不是直道 */
    in.ahead_kappa = -0.005;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kCurvature,
          "negative kappa fails closed");
    in.ahead_kappa = 0.005;
    /* 陈旧优先于其它原因上报，归因区分没数据与门挡住 */
    in.right_turn_ahead = true;
    in.inputs_fresh = false;
    CHECK(flowengine::merge_back_block(in) == MergeBackBlock::kStaleInput,
          "stale input reported before turn ahead");
    in.right_turn_ahead = false;
    in.inputs_fresh = true;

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

static void test_polyline_kappa_strict() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    /* 直道：严格口径给出真 0，不是不可信 */
    const double sx[] = {0.0, 10.0, 20.0, 30.0};
    const double sy[] = {0.0, 0.0, 0.0, 0.0};
    CHECK(flowengine::polyline_max_kappa_strict(sx, sy, 4, 40.0) == 0.0,
          "straight polyline strict kappa is true zero");
    /* NaN 参考线：宽容口径洗成 0（速度帽旧行为），严格口径 NaN。
     * 评审实锤形态：NaN 参考线 -> kappa=0 -> 归位放行。 */
    const double nx[] = {0.0, 10.0, nan, 30.0};
    CHECK(flowengine::polyline_max_kappa(nx, sy, 4, 40.0) == 0.0,
          "lenient kappa keeps legacy zero on NaN polyline");
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(nx, sy, 4, 40.0)),
          "strict kappa is NaN on NaN polyline");
    /* 点数不足 / 无可评估段 / horizon 非法：严格口径一律 NaN */
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(sx, sy, 2, 40.0)),
          "strict kappa NaN with too few points");
    const double cx[] = {0.0, 0.1, 0.2};
    const double cy[] = {0.0, 0.0, 0.0};
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(cx, cy, 3, 40.0)),
          "strict kappa NaN with no evaluable segment");
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(sx, sy, 4, nan)),
          "strict kappa NaN with NaN horizon");
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(nullptr, sy, 4, 40.0)),
          "strict kappa NaN with null points");
    /* 弯道：两口径一致且为正 */
    const double bx[] = {0.0, 10.0, 20.0};
    const double by[] = {0.0, 0.0, 10.0};
    const double ks = flowengine::polyline_max_kappa_strict(bx, by, 3, 40.0);
    CHECK(ks > 0.01 && ks == flowengine::polyline_max_kappa(bx, by, 3, 40.0),
          "curved polyline strict and lenient kappa agree");
}

struct TestTrajPoint {
    float x, y, s, l, heading, kappa, v, a, jerk, z, grade;
};

static void test_trajectory_finite() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    TestTrajPoint pts[3] = {
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {10, 1, 10, 0.5f, 0.1f, 0.01f, 5, 0.5f, 0.1f, 0, 0},
        {20, 2, 20, 0.5f, 0.1f, 0.01f, 5, 0, 0, 0, 0},
    };
    int first_bad = -2;
    CHECK(flowengine::trajectory_points_finite(pts, 3, &first_bad) &&
              first_bad == -1,
          "finite trajectory passes");
    /* 单点轨迹（规划失败兜底形态）同样过门 */
    CHECK(flowengine::trajectory_points_finite(pts, 1),
          "single finite point passes");
    /* 空轨迹不许 valid */
    CHECK(!flowengine::trajectory_points_finite(pts, 0, &first_bad) &&
              first_bad == -1,
          "empty trajectory is invalid");
    CHECK(!flowengine::trajectory_points_finite<TestTrajPoint>(nullptr, 3),
          "null trajectory is invalid");
    /* 每个字段逐一注入 NaN/Inf 都必须被拒——旧门只查 5 个字段，
     * s/a/jerk/z/grade/l 非有限照样 valid=1 */
    float* fields[] = {&pts[1].x, &pts[1].y, &pts[1].s, &pts[1].l,
                       &pts[1].heading, &pts[1].kappa, &pts[1].v, &pts[1].a,
                       &pts[1].jerk, &pts[1].z, &pts[1].grade};
    for (float* f : fields) {
        const float saved = *f;
        *f = nan;
        first_bad = -2;
        CHECK(!flowengine::trajectory_points_finite(pts, 3, &first_bad) &&
                  first_bad == 1,
              "NaN in any trajectory field is rejected");
        *f = inf;
        CHECK(!flowengine::trajectory_points_finite(pts, 3),
              "Inf in any trajectory field is rejected");
        *f = saved;
    }
    CHECK(flowengine::trajectory_points_finite(pts, 3),
          "restored trajectory passes again");
}

int main() {
    test_hold_and_step();
    test_release();
    test_inactive();
    test_lane_drop_forbidden_zone();
    test_nonfinite_inputs();
    test_merge_back_gate();
    test_polyline_kappa_strict();
    test_trajectory_finite();
    if (g_fails) {
        std::fprintf(stderr, "FAIL accel lane (%d)\n", g_fails);
        return 1;
    }
    std::printf("PASS accel lane\n");
    return 0;
}
