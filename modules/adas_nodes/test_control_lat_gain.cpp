#include "control_lat_gain.h"

#include <cmath>
#include <cstdio>

static int g_fails = 0;
static void expect_near(double got, double want, const char* msg) {
    if (std::fabs(got - want) <= 1e-9) return;
    std::fprintf(stderr, "FAIL: %s got=%.6f want=%.6f\n", msg, got, want);
    g_fails++;
}

int main() {
    using adas_control::lat_kd_for_speed;
    /* Shipped base=1.5: low-speed floor 1.0 (roundabout v~7.3 -> 1.075),
       unchanged at/above the 9m/s reference, capped at 3.0. */
    expect_near(lat_kd_for_speed(1.5, 0.0), 1.0, "standstill floor");
    expect_near(lat_kd_for_speed(1.5, 7.0), 1.0, "floor reached at 7");
    expect_near(lat_kd_for_speed(1.5, 7.3), 1.075, "roundabout speed");
    expect_near(lat_kd_for_speed(1.5, -7.3), 1.075, "reverse uses |v|");
    expect_near(lat_kd_for_speed(1.5, 9.0), 1.5, "reference speed = base");
    expect_near(lat_kd_for_speed(1.5, 12.0), 2.25, "city curve unchanged");
    expect_near(lat_kd_for_speed(1.5, 15.0), 3.0, "cap");
    expect_near(lat_kd_for_speed(1.5, 30.0), 3.0, "cap holds");
    /* Degenerate bases pass through / keep their own ceiling. */
    expect_near(lat_kd_for_speed(0.0, 7.0), 0.0, "zero base");
    expect_near(lat_kd_for_speed(4.0, 30.0), 4.0, "base above cap");
    if (g_fails) return 1;
    std::printf("control_lat_gain: all pass\n");
    return 0;
}
