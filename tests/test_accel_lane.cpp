#include "accel_lane_policy.h"
#include "merge_back_policy.h"
#include "road_speed_policy.h"
#include "trajectory_validity.h"
#include "frenet_failure_policy.h"
#include "json_int_policy.h"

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

    /* upcoming>=own 是契约外数据（生产者只发缩减目标或 -1），
     * R3 起按拓扑未知 fail-closed，不再洗成确认无缩减放行外移 */
    in.current_idx = 5;
    in.upcoming_own_lanes = 4;
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.topology_unknown && d.target_lane == 5,
          "upcoming >= own lanes is out of contract, blocks outward");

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

    /* 距离 NaN：值域损坏按拓扑未知 fail-closed（R3 前按禁区，
     * 同样禁外移；归因口径改为未知，与损坏帧计数对齐） */
    in.upcoming_own_lanes = 2;
    in.dist_to_lane_drop_m = std::numeric_limits<double>::quiet_NaN();
    d = flowengine::decide_accel_lane(in);
    CHECK(!d.drop_zone && d.topology_unknown && d.target_lane == 5,
          "NaN drop distance fails closed as unknown");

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
    /* 直道：严格口径给出真 0，不是不可信（覆盖须 >= horizon） */
    const double sx[] = {0.0, 10.0, 20.0, 30.0, 40.0};
    const double sy[] = {0.0, 0.0, 0.0, 0.0, 0.0};
    CHECK(flowengine::polyline_max_kappa_strict(sx, sy, 5, 40.0) == 0.0,
          "straight polyline strict kappa is true zero");
    /* 覆盖不足：只伸到 30m 不能证明前方 40m 无弯，严格口径 NaN；
     * 宽容口径（速度帽）保持旧行为。ref 近路端/采样失败形态。 */
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(sx, sy, 4, 40.0)),
          "strict kappa NaN when coverage shorter than horizon");
    CHECK(flowengine::polyline_max_kappa(sx, sy, 4, 40.0) == 0.0,
          "lenient kappa unchanged on short coverage");
    CHECK(flowengine::polyline_max_kappa_strict(sx, sy, 4, 30.0) == 0.0,
          "strict kappa ok when coverage equals horizon");
    /* NaN 参考线：宽容口径洗成 0（速度帽旧行为），严格口径 NaN。
     * 评审实锤形态：NaN 参考线 -> kappa=0 -> 归位放行。 */
    const double nx[] = {0.0, 10.0, nan, 30.0, 40.0};
    CHECK(flowengine::polyline_max_kappa(nx, sy, 5, 40.0) == 0.0,
          "lenient kappa keeps legacy zero on NaN polyline");
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(nx, sy, 5, 40.0)),
          "strict kappa is NaN on NaN polyline");
    /* 坐标量级溢出：hypot=inf 时 kappa 洗成 0 的形态须被拒 */
    const double hx[] = {0.0, 1e308, 1e308, 1e308, 1e308};
    const double hy[] = {0.0, 0.0, 1e308, 1e308, 1e308};
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(hx, hy, 5, 40.0)),
          "strict kappa NaN on overflowing coordinates");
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
    /* 弯道：两口径一致且为正（5m 名义采样形态；旧夹具
     * 14.1m 对角段已超出 R4 采样密度契约） */
    const double bx[] = {0.0, 5.0, 10.0};
    const double by[] = {0.0, 0.0, 5.0};
    const double ks = flowengine::polyline_max_kappa_strict(bx, by, 3, 10.0);
    CHECK(ks > 0.01 && ks == flowengine::polyline_max_kappa(bx, by, 3, 10.0),
          "curved polyline strict and lenient kappa agree");
    /* 采样密度门（R4）：40m 跳变段凑满覆盖、kappa=0 放行归位
     * 是评审实锤形态；生产者名义 5m，horizon 内单段 >10m 拒 */
    const double jx[] = {0.0, 10.0, 50.0};
    const double jy[] = {0.0, 0.0, 0.0};
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(jx, jy, 3, 40.0)),
          "strict kappa NaN on 40m jump segment inside horizon");
    /* 首段即超 horizon 的稀疏采样同样拒，不靠 evaluated 偶然兜底 */
    const double fx[] = {0.0, 50.0, 55.0, 60.0};
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(fx, jy, 4, 40.0)),
          "strict kappa NaN when first segment exceeds horizon");
    /* 回折点列：回走长度不许计入覆盖 */
    const double rx[] = {0.0, 10.0, 20.0, 10.0, 0.0, -10.0};
    const double ry[] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    CHECK(std::isnan(flowengine::polyline_max_kappa_strict(rx, ry, 6, 40.0)),
          "strict kappa NaN on backtracking polyline");
    /* 名义 5m 采样直道仍真 0；段长恰 10m（2 倍名义）放行 */
    const double dx[] = {0.0, 5.0, 10.0, 15.0, 20.0, 25.0, 30.0, 35.0, 40.0};
    const double dy[] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(flowengine::polyline_max_kappa_strict(dx, dy, 9, 40.0) == 0.0,
          "nominal 5m sampling strict kappa is true zero");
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

static void test_topology_value_domain() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    using flowengine::accel_topology_values_valid;
    /* 合法形态：确认无缩减成对 -1；缩减目标+窗内距离 */
    CHECK(accel_topology_values_valid(-1.0, -1.0), "no-drop pair valid");
    CHECK(accel_topology_values_valid(2.0, 240.0), "drop target valid");
    CHECK(accel_topology_values_valid(0.0, 0.0), "drop to zero valid");
    /* 损坏形态：旧口径只查 IsNumber 全放行 */
    CHECK(!accel_topology_values_valid(999.0, 240.0), "upcoming 999 invalid");
    CHECK(!accel_topology_values_valid(2.9, 240.0),
          "fractional upcoming invalid (no valueint truncation)");
    CHECK(!accel_topology_values_valid(-2.0, -1.0), "upcoming -2 invalid");
    CHECK(!accel_topology_values_valid(2.0, 1e308), "dist 1e308 invalid");
    CHECK(!accel_topology_values_valid(2.0, -5.0), "negative dist invalid");
    CHECK(!accel_topology_values_valid(-1.0, 100.0),
          "unpaired -1 upcoming invalid");
    CHECK(!accel_topology_values_valid(2.0, -1.0),
          "unpaired -1 dist invalid");
    CHECK(!accel_topology_values_valid(nan, -1.0), "NaN upcoming invalid");
    CHECK(!accel_topology_values_valid(-1.0, inf), "Inf dist invalid");
    /* 策略层复核：值损坏/upcoming>=own 按拓扑未知禁外移，
     * 不洗成确认无缩减 */
    auto in = base_out();
    in.current_idx = 5;
    in.upcoming_own_lanes = 999;
    in.dist_to_lane_drop_m = 240.0;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.topology_unknown && d.target_lane == 5,
          "corrupt upcoming blocks outward step as unknown");
    in.upcoming_own_lanes = 4; /* == own_lanes：契约外，不是无缩减 */
    in.dist_to_lane_drop_m = 240.0;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.topology_unknown && d.target_lane == 5,
          "upcoming >= own lanes is out of contract, blocks outward");
    in.upcoming_own_lanes = 2;
    in.dist_to_lane_drop_m = 1e308;
    d = flowengine::decide_accel_lane(in);
    CHECK(d.holding && d.topology_unknown && !d.drop_zone &&
              d.target_lane == 5,
          "corrupt dist blocks outward as unknown, not drop zone");
}

static void test_frenet_failure_policy() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    using flowengine::frenet_fallback_speed_cap;
    /* 失败起始 15m/s：封顶 2.5m/s² 衰减，持续失败受控停车；
     * 旧口径全速 command 直行。 */
    CHECK(frenet_fallback_speed_cap(15.0, 0.0, 15.0) == 15.0,
          "cap starts at failure speed, no acceleration");
    CHECK(frenet_fallback_speed_cap(15.0, 0.0, 20.0) == 15.0,
          "cap never raises above failure start speed");
    CHECK(frenet_fallback_speed_cap(15.0, 2.0, 15.0) == 10.0,
          "cap decays 2.5 m/s^2 with failure duration");
    CHECK(frenet_fallback_speed_cap(15.0, 6.0, 15.0) == 0.0,
          "persistent failure decays cap to stop");
    CHECK(frenet_fallback_speed_cap(15.0, 60.0, 15.0) == 0.0,
          "cap stays at zero, never negative");
    /* 行为层已要求更慢时取更慢者，封顶不抬高 */
    CHECK(frenet_fallback_speed_cap(15.0, 0.0, 5.0) == 5.0,
          "slower command wins over cap");
    /* 输入不可信按 0：起始速度未知停车，command 未知不给速度 */
    CHECK(frenet_fallback_speed_cap(nan, 0.0, 15.0) == 0.0,
          "NaN start speed caps to stop");
    CHECK(frenet_fallback_speed_cap(15.0, 0.0, nan) == 0.0,
          "NaN command gives no speed");
    CHECK(frenet_fallback_speed_cap(15.0, nan, 15.0) == 15.0,
          "NaN elapsed does not decay or accelerate");
    /* 输出有限性：任一 s/d/speed 非有限整帧失败 */
    const double s[] = {0.0, 5.0, 10.0};
    const double dd[] = {0.0, 0.1, 0.2};
    const double v[] = {10.0, 10.0, 10.0};
    CHECK(flowengine::frenet_outputs_finite(s, dd, v, 3),
          "finite frenet outputs pass");
    const double bad_d[] = {0.0, nan, 0.2};
    CHECK(!flowengine::frenet_outputs_finite(s, bad_d, v, 3),
          "NaN lateral output fails whole frame");
    CHECK(!flowengine::frenet_outputs_finite(s, dd, v, 2),
          "too few frenet points fail");
    CHECK(!flowengine::frenet_outputs_finite(nullptr, dd, v, 3),
          "null frenet output fails");
}

static void test_topology_assessment_single_source() {
    using flowengine::assess_topology;
    using flowengine::adj_outward_forbidden_by_topology;
    /* 双向 8 车道 legal 4..7 own=4。upcoming>=own 契约外形态：
     * R3 时 accel 判未知、adj 判无缩减放行、dbg 报 known；
     * 现单源 trusted=false，adj 外移禁、accel 同步未知。 */
    auto a = assess_topology(true, 4, 240.0, 4, 7);
    CHECK(!a.trusted && !a.drop_known,
          "upcoming >= own is untrusted in single-source assessment");
    CHECK(adj_outward_forbidden_by_topology(a, 5, 240.0),
          "adj outward forbidden on out-of-contract upcoming");
    a = assess_topology(true, 7, 240.0, 4, 7);
    CHECK(!a.trusted && adj_outward_forbidden_by_topology(a, 5, 240.0),
          "upcoming far above own also untrusted for adj");
    /* 确认无缩减：可信且 adj 放行 */
    a = assess_topology(true, -1, -1.0, 4, 7);
    CHECK(a.trusted && !a.drop_known &&
              !adj_outward_forbidden_by_topology(a, 5, -1.0),
          "confirmed no drop trusts and allows adj outward");
    /* 已知缩减到 2（幸存 <=5）：窗内目标 6 超幸存集禁，
     * 目标在幸存集内（current 4->5）放行，窗外不钳 */
    a = assess_topology(true, 2, 240.0, 4, 7);
    CHECK(a.trusted && a.drop_known && a.max_surviving_lane == 5,
          "known drop assessment surviving lane");
    CHECK(adj_outward_forbidden_by_topology(a, 5, 240.0),
          "adj outward beyond surviving set forbidden in lookahead");
    CHECK(!adj_outward_forbidden_by_topology(a, 4, 240.0),
          "adj outward within surviving set allowed");
    CHECK(!adj_outward_forbidden_by_topology(a, 5, 301.0),
          "adj outward beyond lookahead window not clamped");
    /* 不新鲜/值损坏：不可信禁外移 */
    a = assess_topology(false, -1, -1.0, 4, 7);
    CHECK(!a.trusted && adj_outward_forbidden_by_topology(a, 5, -1.0),
          "stale topology untrusted for adj");
    a = assess_topology(true, 999, 240.0, 4, 7);
    CHECK(!a.trusted && adj_outward_forbidden_by_topology(a, 5, 240.0),
          "corrupt upcoming untrusted for adj");
    /* 单向路 legal 0..1 own=2：upcoming=1 缩减可信，=2 契约外 */
    a = assess_topology(true, 1, 100.0, 0, 1);
    CHECK(a.trusted && a.drop_known && a.max_surviving_lane == 0,
          "oneway drop assessment");
    a = assess_topology(true, 2, 100.0, 0, 1);
    CHECK(!a.trusted, "oneway upcoming == own untrusted");
    /* accel 与 assessment 同结论（upcoming>=own 形态） */
    auto in = base_out();
    in.current_idx = 5;
    in.upcoming_own_lanes = 4;
    in.dist_to_lane_drop_m = 240.0;
    auto d = flowengine::decide_accel_lane(in);
    CHECK(d.topology_unknown && d.target_lane == 5,
          "accel agrees with assessment on out-of-contract upcoming");
}

static void test_json_int_policy() {
    using flowengine::json_int_in_range;
    using flowengine::json_int_or;
    using flowengine::json_u32_or;
    int out = -7;
    CHECK(json_int_in_range(8.0, 1, 64, out) && out == 8,
          "valid lane_count parses");
    /* 评审实锤形态：1e308 旧口径强转 UB，现量程先行拒绝且
     * 不写 out（调用方保留旧值） */
    out = -7;
    CHECK(!json_int_in_range(1e308, 1, 64, out) && out == -7,
          "1e308 rejected before cast, out untouched");
    CHECK(!json_int_in_range(-1e308, -1, 1000000, out),
          "negative overflow rejected");
    CHECK(!json_int_in_range(2.9, 1, 64, out),
          "fractional value not truncated into validity");
    CHECK(!json_int_in_range(std::numeric_limits<double>::quiet_NaN(),
                             0, 1, out),
          "NaN rejected");
    CHECK(!json_int_in_range(std::numeric_limits<double>::infinity(),
                             0, 1, out),
          "Inf rejected");
    CHECK(json_int_or(1e308, 1, 64, 0) == 0,
          "corrupt ref lane_count falls back to sentinel 0");
    CHECK(json_int_or(2.0, 0, 1, 0) == 0,
          "oneway=2 out of domain falls back");
    CHECK(json_int_or(-1.0, -1, 64, -1) == -1, "target_lane -1 valid");
    CHECK(json_u32_or(42.0, 0) == 42u, "valid obs id parses");
    CHECK(json_u32_or(1e308, 0) == 0u, "overflow obs id falls back");
    CHECK(json_u32_or(-1.0, 0) == 0u, "negative obs id falls back");
    CHECK(json_u32_or(1.5, 0) == 0u, "fractional obs id falls back");
    CHECK(flowengine::json_u64_or(42.0, 0) == 42u,
          "valid lanelet id parses");
    CHECK(flowengine::json_u64_or(1e308, 0) == 0u,
          "overflow lanelet id falls back");
    CHECK(flowengine::json_u64_or(-1.0, 0) == 0u,
          "negative lanelet id falls back");
    CHECK(flowengine::json_u64_or(1.5, 0) == 0u,
          "fractional lanelet id falls back");
}

static void test_frenet_tracker_hysteresis() {
    using flowengine::FrenetFailureTracker;
    /* 间歇失败形态（评审实锤）：90% 失败夹单帧成功，封顶沿
     * 原锚衰减到 0，不因偶发成功回到起始速度。20Hz 帧距
     * 50ms，起始 15m/s，6s 后封顶应为 0。 */
    FrenetFailureTracker tr;
    double cap = tr.on_failure(0, 15.0, 15.0);
    CHECK(tr.degraded && cap == 15.0, "tracker anchors on first failure");
    for (int frame = 1; frame <= 140; ++frame) {
        const uint64_t now_us = (uint64_t)frame * 50000ULL;
        if (frame % 10 == 0) {
            cap = tr.on_success(now_us, 15.0);
            CHECK(cap >= 0.0 && tr.degraded,
                  "single success does not clear degraded state");
        } else {
            cap = tr.on_failure(now_us, 15.0, 15.0);
        }
    }
    CHECK(cap == 0.0, "intermittent failure cap decays to stop");
    CHECK(tr.total_failures > 100, "intermittent failures all counted");
    /* 持续成功达标才恢复：25 帧且跨度 >=1s（先一帧失败清
     * 间歇期残留的恢复计数） */
    tr.on_failure(150ULL * 50000ULL, 15.0, 15.0);
    bool recovered = false;
    uint64_t t = 200ULL * 50000ULL;
    for (int i = 0; i < 24; ++i) {
        cap = tr.on_success(t + (uint64_t)i * 50000ULL, 15.0, &recovered);
        CHECK(cap >= 0.0 && !recovered,
              "recovery observation still caps before threshold");
    }
    cap = tr.on_success(t + 24ULL * 50000ULL, 15.0, &recovered);
    CHECK(cap == -1.0 && recovered && !tr.degraded &&
              tr.consecutive_failures == 0,
          "sustained success recovers and clears counters");
    /* 恢复后未降级成功帧不压速 */
    CHECK(tr.on_success(t + 30ULL * 50000ULL, 15.0) == -1.0,
          "clean success frame uncapped");
    /* 帧数达标但跨度不足（高频突发）不恢复 */
    FrenetFailureTracker burst;
    burst.on_failure(0, 10.0, 10.0);
    for (int i = 0; i < 30; ++i)
        cap = burst.on_success(1000ULL + (uint64_t)i * 1000ULL, 10.0);
    CHECK(burst.degraded && cap >= 0.0,
          "burst successes without time span do not recover");
    /* 观察期内再失败清恢复计数、锚点不重置 */
    FrenetFailureTracker tr2;
    tr2.on_failure(0, 15.0, 15.0);
    for (int i = 1; i <= 10; ++i)
        tr2.on_success((uint64_t)i * 50000ULL, 15.0);
    CHECK(tr2.recovery_successes == 10, "recovery successes counted");
    cap = tr2.on_failure(600000ULL, 15.0, 15.0);
    CHECK(tr2.recovery_successes == 0 && cap == 13.5,
          "failure during observation keeps original anchor decay");
    /* 跨模式 clear 后再失败重新打锚 */
    tr2.clear();
    CHECK(!tr2.degraded && tr2.cap_mps == -1.0, "clear resets degraded");
    cap = tr2.on_failure(1000000ULL, 8.0, 15.0);
    CHECK(cap == 8.0, "failure after clear re-anchors at current speed");
    /* 降级剖面：cap=0 停车剖面空间衰减，低速段不蠕行 */
    using flowengine::frenet_fallback_profile_speed;
    CHECK(frenet_fallback_profile_speed(0.0, 15.0, 0.0) == 15.0,
          "profile starts at ego speed");
    CHECK(frenet_fallback_profile_speed(0.0, 15.0, 45.0) == 0.0,
          "profile reaches stop within braking distance");
    CHECK(frenet_fallback_profile_speed(0.0, 2.0, 5.0) == 0.0,
          "low speed profile stops short, no creep");
    CHECK(frenet_fallback_profile_speed(10.0, 15.0, 100.0) == 10.0,
          "profile settles at cap");
    CHECK(frenet_fallback_profile_speed(15.0, 10.0, 50.0) == 15.0,
          "unbound cap does not force deceleration");
    CHECK(frenet_fallback_profile_speed(
              std::numeric_limits<double>::quiet_NaN(), 10.0, 0.0) == 10.0,
          "NaN cap treated as stop profile");
    /* 剖面恒减速度（R5，架构 H1）：cap 接近 v0 时隐含时间
     * 减速度 v*dv/ds 不得超过 2.5。旧公式 v0=10/cap=9 在
     * s=0 处约 -25m/s2、0.2m 内压到 cap。 */
    {
        const double v0 = 10.0, cap9 = 9.0;
        CHECK(frenet_fallback_profile_speed(cap9, v0, 0.0) == 10.0,
              "profile near cap starts at ego speed");
        /* 到达 cap 的距离 (v0^2-cap^2)/(2a)=3.8m */
        CHECK(frenet_fallback_profile_speed(cap9, v0, 3.8) <= 9.001 &&
                  frenet_fallback_profile_speed(cap9, v0, 3.8) >= 9.0,
              "profile near cap reaches cap at constant-decel distance");
        CHECK(frenet_fallback_profile_speed(cap9, v0, 0.2) > 9.9,
              "profile near cap does not slam to cap within 0.2m");
        bool decel_bounded = true;
        for (double s = 0.0; s < 3.8; s += 0.05) {
            const double va = frenet_fallback_profile_speed(cap9, v0, s);
            const double vb =
                frenet_fallback_profile_speed(cap9, v0, s + 0.05);
            const double a_impl = (vb * vb - va * va) / (2.0 * 0.05);
            if (a_impl < -2.501 || a_impl > 0.001) decel_bounded = false;
        }
        CHECK(decel_bounded,
              "profile implied decel bounded by 2.5 near cap");
    }
    /* 时钟回退（R5，两席 G1）：封顶只降不升，恢复计数清零 */
    {
        FrenetFailureTracker rb;
        rb.on_failure(10000000ULL, 15.0, 15.0); /* anchor t=10s */
        cap = rb.on_failure(15000000ULL, 15.0, 15.0);
        CHECK(cap == 2.5, "cap decays with elapsed before rollback");
        cap = rb.on_failure(0ULL, 15.0, 15.0); /* 回退到 0 */
        CHECK(cap == 2.5 && rb.clock_rollbacks == 1,
              "clock rollback does not restore anchor speed cap");
        cap = rb.on_failure(1000000ULL, 15.0, 15.0);
        CHECK(cap == 2.5, "cap stays latched after rollback epoch");
        /* 回退清恢复计数：先攒 10 帧成功，再回退一帧成功 */
        for (int i = 1; i <= 10; ++i)
            rb.on_success(1000000ULL + (uint64_t)i * 50000ULL, 15.0);
        CHECK(rb.recovery_successes == 10,
              "recovery successes counted before rollback");
        cap = rb.on_success(0ULL, 15.0);
        CHECK(rb.recovery_successes == 1 && cap == 2.5 && rb.degraded,
              "rollback resets recovery count, cap stays latched");
        /* 新 epoch 持续成功仍可恢复（跨度按新 epoch 起算） */
        bool rec = false;
        for (int i = 1; i <= 30 && !rec; ++i)
            cap = rb.on_success((uint64_t)i * 50000ULL, 15.0, &rec);
        CHECK(rec && !rb.degraded,
              "sustained success in new epoch recovers");
    }
    /* 模式抖动不清锚（R5）：一帧非 Frenet 不清，持续/停稳才清 */
    {
        FrenetFailureTracker mf;
        mf.on_failure(0, 15.0, 15.0);
        CHECK(!mf.on_non_frenet(50000ULL, 15.0) && mf.degraded,
              "single non-frenet frame does not clear anchor");
        cap = mf.on_failure(100000ULL, 15.0, 15.0);
        CHECK(cap == 14.75, "anchor survives mode flicker");
        bool cleared = false;
        for (int i = 1; i <= 30 && !cleared; ++i)
            cleared = mf.on_non_frenet(100000ULL + (uint64_t)i * 50000ULL,
                                       15.0);
        CHECK(cleared && !mf.degraded,
              "sustained non-frenet mode clears degraded");
        FrenetFailureTracker ms;
        ms.on_failure(0, 15.0, 15.0);
        CHECK(ms.on_non_frenet(50000ULL, 0.0) && !ms.degraded,
              "stopped in non-frenet mode clears immediately");
    }
    /* ST 重算有界（R6，两席）：近停 dt/t_rel、陡降小 ds 的
     * a/jerk、饱和单调、非有限输入，输出恒有限。 */
    {
        using flowengine::FrenetFallbackRecompute;
        /* 正常段不被钳改：ds=5、10->9，a=-1.9、dt=5/9.5 */
        FrenetFallbackRecompute rc;
        auto seg = rc.next(5.0, 10.0, 9.0);
        CHECK(std::fabs(seg.a_mps2 + 1.9) < 1e-9 &&
                  std::fabs(seg.dt_s - 5.0 / 9.5) < 1e-9 &&
                  seg.jerk_mps3 == 0.0 &&
                  seg.t_rel_us == (uint32_t)(5.0 / 9.5 * 1e6),
              "recompute normal segment unchanged, first jerk zero");
        seg = rc.next(5.0, 9.0, 7.894736842105263);
        CHECK(std::fabs(seg.jerk_mps3) < 1.0,
              "recompute steady decel jerk near zero");
        /* 近停蠕行（可靠性 G1 形态）：ds=5.5556、0.002->0，
         * 旧 dt=5555.6s、t_rel 强转溢出；现 dt 钳 2s。 */
        FrenetFallbackRecompute creep;
        seg = creep.next(5.5556, 0.002, 0.0);
        CHECK(seg.dt_s == flowengine::kFrenetFallbackDtMaxS &&
                  seg.t_rel_us == 2000000u &&
                  std::isfinite(seg.a_mps2) &&
                  std::isfinite(seg.jerk_mps3),
              "recompute near-stop dt bounded, t_rel no overflow");
        const uint32_t t1 = seg.t_rel_us;
        seg = creep.next(5.5556, 0.0, 0.0);
        CHECK(seg.t_rel_us > t1 && seg.a_mps2 == 0.0,
              "recompute stopped segments t_rel monotonic");
        /* 陡降 + 小 ds（架构形态）：a/jerk 钳到平滑口径界 */
        FrenetFallbackRecompute steep;
        seg = steep.next(0.01, 10.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2 &&
                  seg.dt_s == flowengine::kFrenetFallbackDtMinS &&
                  std::isfinite(seg.jerk_mps3),
              "recompute steep drop small ds accel bounded");
        seg = steep.next(0.01, 0.0, 10.0);
        CHECK(seg.a_mps2 == flowengine::kFrenetFallbackAccelMaxMps2 &&
                  seg.jerk_mps3 == flowengine::kFrenetFallbackJerkMaxMps3,
              "recompute jerk bounded on accel reversal");
        /* 长跑饱和：t_rel 钳 uint32 上限、单调不回绕 */
        FrenetFallbackRecompute sat;
        uint32_t prev_t = 0;
        bool monotonic = true;
        for (int i = 0; i < 3000; ++i) {
            seg = sat.next(5.5556, 0.0, 0.0);
            if (seg.t_rel_us < prev_t) monotonic = false;
            prev_t = seg.t_rel_us;
        }
        CHECK(monotonic && prev_t == 4294967295u,
              "recompute t_rel saturates monotonic no wrap");
        /* 非有限/负输入：输出恒有限 */
        FrenetFallbackRecompute bad;
        seg = bad.next(std::numeric_limits<double>::quiet_NaN(),
                       std::numeric_limits<double>::infinity(), -3.0);
        CHECK(std::isfinite(seg.a_mps2) &&
                  std::isfinite(seg.jerk_mps3) && seg.dt_s > 0.0,
              "recompute nonfinite inputs finite outputs");
        seg = bad.next(1e308, 1e308, 0.0);
        CHECK(std::isfinite(seg.a_mps2) &&
                  std::isfinite(seg.jerk_mps3) &&
                  seg.dt_s <= flowengine::kFrenetFallbackDtMaxS,
              "recompute huge inputs bounded");
        /* 零长段速度跳变显形（R7 可靠性）：ds=0 内 10->0
         * 是最陡段，旧口径报 a=0/jerk=0 假平静；现按
         * 方向取钳界，v 不变才 a=0。 */
        FrenetFallbackRecompute zero_dec;
        seg = zero_dec.next(0.0, 10.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2 &&
                  seg.dt_s == 0.1 && seg.jerk_mps3 == 0.0,
              "recompute zero-ds decel jump at decel bound");
        FrenetFallbackRecompute zero_acc;
        seg = zero_acc.next(0.0, 0.0, 10.0);
        CHECK(seg.a_mps2 == flowengine::kFrenetFallbackAccelMaxMps2,
              "recompute zero-ds accel jump at accel bound");
        FrenetFallbackRecompute neg_ds;
        seg = neg_ds.next(-5.0, 10.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2,
              "recompute negative-ds decel jump at decel bound");
        FrenetFallbackRecompute tiny_ds;
        seg = tiny_ds.next(1e-7, 10.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2,
              "recompute tiny-ds decel jump at decel bound");
        FrenetFallbackRecompute nan_ds;
        seg = nan_ds.next(std::numeric_limits<double>::quiet_NaN(),
                          10.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2 &&
                  std::isfinite(seg.jerk_mps3),
              "recompute nan-ds decel jump at decel bound");
        FrenetFallbackRecompute zero_flat;
        seg = zero_flat.next(0.0, 5.0, 5.0);
        CHECK(seg.a_mps2 == 0.0 && seg.jerk_mps3 == 0.0,
              "recompute zero-ds unchanged speed stays zero");
        /* 零长跳变作后续段：jerk 按名义 dt 重算显形且有界 */
        FrenetFallbackRecompute mid_jump;
        seg = mid_jump.next(5.0, 10.0, 9.0);
        seg = mid_jump.next(0.0, 9.0, 0.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2 &&
                  std::fabs(seg.jerk_mps3 + 21.0) < 1e-9,
              "recompute mid zero-ds jump jerk visible bounded");
        /* 首段 a/jerk 自洽（R7 可靠性）：首段陡降 a 钳 -4、
         * jerk 字段 0，首点回填 first_a 后发布序列隐含
         * jerk (a1-a0)/dt=0 不超 ±25；旧 a0=0 隐含 -38。 */
        FrenetFallbackRecompute first_steep;
        seg = first_steep.next(1.0, 10.0, 9.0);
        CHECK(seg.a_mps2 == -flowengine::kFrenetFallbackDecelMaxMps2 &&
                  seg.jerk_mps3 == 0.0 &&
                  first_steep.first_a_mps2 == seg.a_mps2 &&
                  std::fabs((seg.a_mps2 -
                             first_steep.first_a_mps2) /
                            seg.dt_s) <=
                      flowengine::kFrenetFallbackJerkMaxMps3,
              "recompute first segment a backfill jerk consistent");
        const double a0 = first_steep.first_a_mps2;
        const double a1 = seg.a_mps2;
        const double dt1 = seg.dt_s;
        seg = first_steep.next(5.0, 9.0, 8.0);
        CHECK(std::fabs((a1 - a0) / dt1) <=
                      flowengine::kFrenetFallbackJerkMaxMps3 &&
                  std::fabs(seg.jerk_mps3) <=
                      flowengine::kFrenetFallbackJerkMaxMps3,
              "recompute published a sequence implied jerk bounded");
    }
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
    test_topology_value_domain();
    test_frenet_failure_policy();
    test_topology_assessment_single_source();
    test_json_int_policy();
    test_frenet_tracker_hysteresis();
    if (g_fails) {
        std::fprintf(stderr, "FAIL accel lane (%d)\n", g_fails);
        return 1;
    }
    std::printf("PASS accel lane\n");
    return 0;
}
