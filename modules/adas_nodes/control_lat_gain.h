#pragma once

#include <cmath>

namespace adas_control {

/**
 * Heading-damping gain kd scheduled by speed.
 *
 * kd(v) = clamp(base + 0.25 * (|v| - 9), 2/3 * base, max(3, base))
 *
 * The high-speed half is the pre-existing schedule (exit-of-curve
 * overshoot grows with speed, so damping must grow too; values at
 * |v| >= 9 are unchanged). The low-speed half used to floor at
 * `base`, which over-damped sustained low-speed curves: in the
 * roundabout (R~35m, v~7.3m/s) kd=1.5 held a -0.09rad heading lag
 * and the car settled 0.6-0.73m inside the lane centre
 * (min_road_margin ~0.02m). Letting kd fall to 2/3*base at low
 * speed (1.0 for the shipped base=1.5, reached at |v|<=7) lets the
 * heading align with the reference instead of steering off the lag.
 * tools/control_sim.py mirrors this schedule exactly.
 */
inline double lat_kd_for_speed(double base, double speed_mps) {
    if (!(base > 0.0)) return base;
    const double kd = base + 0.25 * (std::fabs(speed_mps) - 9.0);
    const double lo = base * (2.0 / 3.0);
    const double hi = base > 3.0 ? base : 3.0;
    if (kd < lo) return lo;
    if (kd > hi) return hi;
    return kd;
}

}  // namespace adas_control
