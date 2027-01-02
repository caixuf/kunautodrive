#include "road_speed_policy.h"

#include <cmath>
#include <cstdio>

static int g_fails = 0;

#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, msg);    \
            ++g_fails;                                                           \
        }                                                                        \
    } while (0)

static void test_posted_table() {
    const double urban = flowengine::posted_speed_mps("urban", 14.0);
    CHECK(std::fabs(urban - 14.0) < 1e-9, "urban 14 m/s stays in the 40-60 band");
    const double urban_slow = flowengine::posted_speed_mps("urban", 10.0);
    CHECK(std::fabs(urban_slow - 10.0) < 1e-9,
          "authored slow urban (36 km/h riverfront curve) is honored");
    const double urban_default = flowengine::posted_speed_mps("urban", 30.0);
    CHECK(std::fabs(urban_default - 50.0 / 3.6) < 1e-9, "urban outside the band falls to 50 km/h");
    const double via = flowengine::posted_speed_mps("viaduct_highway", 15.5);
    CHECK(std::fabs(via - 15.5) < 1e-9, "authored viaduct speed is honored");
    const double via_default = flowengine::posted_speed_mps("viaduct_highway", 0.0);
    CHECK(std::fabs(via_default - 100.0 / 3.6) < 1e-6,
          "un-authored viaduct defaults to 100 km/h");
    const double ramp = flowengine::posted_speed_mps("ramp_curve", 14.0);
    CHECK(std::fabs(ramp - 14.0) < 1e-9, "authored ramp speed is honored");
    const double ramp_default = flowengine::posted_speed_mps("ramp_curve", 0.0);
    CHECK(std::fabs(ramp_default - 60.0 / 3.6) < 1e-6,
          "un-authored ramp defaults to 60 km/h");
    const double garage = flowengine::posted_speed_mps("garage_hall", 6.5);
    CHECK(std::fabs(garage - 6.5) < 1e-9, "garage keeps its authored low limit");
}

static void test_overtake_caps() {
    const double posted = 100.0 / 3.6;
    const double camera = flowengine::command_cap_mps(posted, true, true, 0.0);
    CHECK(camera <= posted * 1.2 + 1e-9, "camera overtake stays within 20%");
    CHECK(camera > posted, "camera overtake is above the posted limit");
    const double free = flowengine::command_cap_mps(posted, true, false, 0.0);
    CHECK(free > posted * 1.2, "no camera on a straight can exceed 20%");
    CHECK(free <= flowengine::kSkillMaxMps + 1e-9, "skill max holds");
    const double urban_free = flowengine::command_cap_mps(15.0, true, false, 0.0);
    CHECK(urban_free <= 15.0 * flowengine::kNoCameraOvertakeMult + 1e-9,
          "urban overtake stays within 1.5x posted (not 130 km/h)");
    const double hairpin = flowengine::command_cap_mps(posted, false, false, 0.05);
    CHECK(hairpin < posted, "a sharp curve holds the car under the posted limit");
    const double cruise = flowengine::command_cap_mps(14.0, false, false, 0.0);
    CHECK(std::fabs(cruise - 14.0) < 1e-9, "urban cruise stays on the posted limit");
}

static void test_curve_speed_cap_distance_aware() {
    /* 左转 fillet 折线：直道 5m 采样，40m 处起 R=12m 左弯。
     * 旧口径弯道进 horizon 立刻压到弯心速全程爬行；距离感知帽
     * 在弯前 40m 应接近巡航、弯心仍压到 v_curve。 */
    double xs[64], ys[64];
    int n = 0;
    for (int i = 0; i <= 8; ++i) { xs[n] = i * 5.0; ys[n] = 0.0; ++n; }
    const double cx = 40.0, cy = 12.0;
    for (int i = 1; i <= 12; ++i) {
        const double a = -3.141592653589793 / 2.0 + i * (3.141592653589793 / 2.0) / 12.0;
        xs[n] = cx + 12.0 * std::cos(a);
        ys[n] = cy + 12.0 * std::sin(a);
        ++n;
    }
    const double cap_far = flowengine::polyline_curve_speed_cap(xs, ys, n, 80.0);
    CHECK(cap_far > 10.0, "40m before the turn the cap stays near cruise");
    /* 截掉弯前直道使弯心贴近起点：帽应落到弯心速量级。 */
    const double cap_near = flowengine::polyline_curve_speed_cap(
        xs + 7, ys + 7, n - 7, 80.0);
    CHECK(cap_near < cap_far, "cap tightens as the turn approaches");
    CHECK(cap_near > 3.0 && cap_near < 9.0, "at the turn the cap is the curve speed");
    /* 直道无帽；空输入不压停。 */
    double sx[4] = {0, 5, 10, 15}, sy[4] = {0, 0, 0, 0};
    CHECK(flowengine::polyline_curve_speed_cap(sx, sy, 4, 80.0) >=
              flowengine::kSkillMaxMps - 1e-9,
          "straight ref has no curve cap");
    CHECK(flowengine::polyline_curve_speed_cap(nullptr, nullptr, 0, 80.0) >=
              flowengine::kSkillMaxMps - 1e-9,
          "missing ref does not stop the car");
}

int main() {
    test_posted_table();
    test_overtake_caps();
    test_curve_speed_cap_distance_aware();
    if (g_fails) {
        std::fprintf(stderr, "FAIL road speed policy (%d)\n", g_fails);
        return 1;
    }
    std::printf("PASS road speed policy\n");
    return 0;
}
