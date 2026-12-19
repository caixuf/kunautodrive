#ifndef FUSION_GPS_GATE_H
#define FUSION_GPS_GATE_H

#include <math.h>

#include "content_range_gate.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * GPS 多径/野值跳变前置门控：
 * 在 EKF 收敛初期（updates_since_reset < 100 时内部跳过 χ² gating）防止单帧
 * 70 m/s 级别 GPS 速度尖峰直接污染状态向量。
 *
 * @return 1 表示观测可信、允许喂入 EKF；0 表示野值拒绝。
 */
static inline int fusion_gps_observation_plausible(
    double gps_speed_mps,
    double fused_speed_mps,
    int has_converged_state)
{
    if (!isfinite(gps_speed_mps)) return 0;
    if (gps_speed_mps < GATE_EGO_SPEED_MIN_MPS ||
        gps_speed_mps > GATE_EGO_SPEED_MAX_MPS) return 0;
    if (has_converged_state && fabs(gps_speed_mps - fused_speed_mps) > 10.0) {
        return 0;
    }
    return 1;
}

/** GPS 航向有限性门：heading NaN 曾直入 EKF（速度门不查航向）。 */
static inline int fusion_gps_heading_plausible(double gps_heading_deg)
{
    return isfinite(gps_heading_deg) &&
           gps_heading_deg >= -GATE_GPS_HEADING_ABS_MAX_DEG &&
           gps_heading_deg <= GATE_GPS_HEADING_ABS_MAX_DEG;
}

#ifdef __cplusplus
}
#endif

#endif /* FUSION_GPS_GATE_H */
