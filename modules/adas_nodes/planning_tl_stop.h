#ifndef PLANNING_TL_STOP_H
#define PLANNING_TL_STOP_H

namespace adas_planning {

/* Decide if an approaching yellow signal permits clearing the stopline.
 * Two legitimate clear cases, everything else must stop:
 *  1. the stopline is reachable before the phase turns red
 *     (dx <= v * remain_s, with a small margin for control lag);
 *  2. dilemma zone: even hard braking (a=6 m/s^2 after 0.4 s reaction)
 *     cannot stop before the line, so stopping would strand the car
 *     inside the intersection / overshoot the line anyway.
 * The old rule used a *comfortable* stop distance (0.8 s + v^2/8) as the
 * clear threshold: at 22.3 m/s that is 82 m, larger than the 80 m TL
 * lookahead, so a yellow first seen at the lookahead edge was always
 * "clearable" regardless of remain_s. The car held cruise through the
 * whole yellow, met red 50 m out, and full braking (measured 5.4 m/s^2)
 * still overshot the stopline by ~3 m (multi_light, 2026-12-20).
 * A stopped or creeping vehicle (v < 0.5 m/s) must hold. */
inline bool yellow_light_can_clear(double dx_tl_m, double ego_speed_mps,
                                   double remain_s) {
    if (dx_tl_m <= 0.0) return true;
    const double v = (ego_speed_mps > 0.0) ? ego_speed_mps : 0.0;
    if (v < 0.5) return false;
    if (remain_s > 0.2 && dx_tl_m <= v * (remain_s - 0.2)) return true;
    const double hard_stop_dist = v * 0.4 + v * v / 12.0 + 2.0;
    return dx_tl_m < hard_stop_dist;
}
inline bool yellow_light_can_clear(double dx_tl_m, double ego_speed_mps) {
    return yellow_light_can_clear(dx_tl_m, ego_speed_mps, 0.0);
}

/* Compute ego-relative ST stop distance from stopline distance and safety margin.
 * Clamps positive stopline distances inside [0, wall_margin] to 0.0 so a vehicle
 * creeping right behind the stopline holds stopped rather than dropping the wall. */
inline double tl_effective_stop_s(double stopline_s_m, double wall_margin_m) {
    if (stopline_s_m < 0.0) return -1.0;
    const double d = stopline_s_m - wall_margin_m;
    return (d > 0.0) ? d : 0.0;
}

/* Merge a candidate non-negative stop distance into an optional min stop_s (<0 unset). */
inline double merge_min_stop_s(double current_stop_s, double candidate_stop_s) {
    if (candidate_stop_s < 0.0) return current_stop_s;
    if (current_stop_s < 0.0 || candidate_stop_s < current_stop_s) {
        return candidate_stop_s;
    }
    return current_stop_s;
}

}  // namespace adas_planning

#endif /* PLANNING_TL_STOP_H */
