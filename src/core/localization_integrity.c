/*
 * 定位完整性交叉校验实现 — 见 include/localization_integrity.h。
 *
 * 纯函数、无全局状态、无时钟依赖（调用方传龄期），故可被单测完全覆盖，
 * 也可在 fusion_node 的每帧热路径上廉价调用。
 */

#include "localization_integrity.h"

#include <math.h>
#include <string.h>

static double loc_angle_diff(double a, double b) {
    /* 归一化到 (-pi, pi] */
    double d = fmod(a - b, 2.0 * M_PI);
    if (d > M_PI) d -= 2.0 * M_PI;
    if (d <= -M_PI) d += 2.0 * M_PI;
    return d;
}

bool localization_check_speed(double lidar_x, double lidar_y,
                              double prev_x, double prev_y, double dt,
                              double other_speed_mps, bool* ok,
                              double* out_lidar_speed) {
    if (!ok || dt <= 0.0) return false;
    /* 任一源缺失 → 无法判定（不是"通过"） */
    if (!isfinite(prev_x) || !isfinite(prev_y) || !isfinite(other_speed_mps))
        return false;

    const double other = fabs(other_speed_mps);
    const double lidar_speed = hypot(lidar_x - prev_x, lidar_y - prev_y) / dt;
    /* 低速时位置差分被噪声主导，比了没意义 */
    if (fmax(lidar_speed, other) < LOC_MIN_SPEED_FOR_CHECK_MPS) return false;

    const double diff = fabs(lidar_speed - other);
    const double denom = fmax(fmax(lidar_speed, other), 1e-6);
    const double rel = diff / denom;
    *ok = (diff <= LOC_SPEED_AGREE_TOL_MPS) || (rel <= LOC_SPEED_AGREE_REL);
    if (out_lidar_speed) *out_lidar_speed = lidar_speed;
    return true;
}

bool localization_check_heading(double lidar_x, double lidar_y,
                                double prev_x, double prev_y,
                                double other_heading_rad, bool* ok,
                                double* out_diff_rad) {
    if (!ok) return false;
    if (!isfinite(prev_x) || !isfinite(prev_y) || !isfinite(other_heading_rad))
        return false;

    const double dx = lidar_x - prev_x;
    const double dy = lidar_y - prev_y;
    /* 位移过小，方向不可信 */
    if (hypot(dx, dy) < 0.2) return false;

    const double lidar_heading = atan2(dy, dx);
    const double diff = fabs(loc_angle_diff(lidar_heading, other_heading_rad));
    *ok = (diff <= LOC_HEADING_AGREE_TOL_RAD);
    if (out_diff_rad) *out_diff_rad = diff;
    return true;
}

void localization_assess(LocalizationIntegrity* out) {
    if (!out) return;

    out->reason_count = 0;
    out->critical = false;
    out->reasons[0] = LOC_REASON_OK;

    const bool gps_ok   = (out->gps_age_ms   >= 0.0 &&
                           out->gps_age_ms   <= LOC_SOURCE_STALE_MS);
    const bool lidar_ok = (out->lidar_age_ms >= 0.0 &&
                           out->lidar_age_ms <= LOC_SOURCE_STALE_MS);

    /* 原因收集顺序 = 优先级：源全丢 > 源不一致 > 滤波器不健康 */
#define LOC_ADD_REASON(r)                                                    \
    do {                                                                     \
        if (out->reason_count < LOC_MAX_REASONS)                             \
            out->reasons[out->reason_count++] = (r);                         \
    } while (0)

    if (!gps_ok && !lidar_ok) {
        LOC_ADD_REASON(LOC_REASON_ALL_SOURCES_LOST);
        out->critical = true;
    } else {
        if (!gps_ok)   LOC_ADD_REASON(LOC_REASON_GPS_STALE);
        if (!lidar_ok) LOC_ADD_REASON(LOC_REASON_LIDAR_STALE);
    }

    /* 交叉校验只在两源都可用时才有意义（单源无从互校） */
    if (gps_ok && lidar_ok) {
        if (out->has_speed_check && !out->speed_ok) {
            LOC_ADD_REASON(LOC_REASON_SPEED_MISMATCH);
            out->critical = true;
        }
        if (out->has_heading_check && !out->heading_ok) {
            LOC_ADD_REASON(LOC_REASON_HEADING_MISMATCH);
            out->critical = true;
        }
    }

    if (out->has_gated_ratio && out->gated_ratio > LOC_GATED_RATIO_MAX) {
        LOC_ADD_REASON(LOC_REASON_FILTER_GATED);
        out->critical = true;
    }
    if (out->has_cov_trace && out->cov_trace > LOC_COV_TRACE_MAX) {
        LOC_ADD_REASON(LOC_REASON_COVARIANCE_GROWN);
        out->critical = true;
    }

#undef LOC_ADD_REASON

    /* trustworthy = 定位结果仍可用于驾驶（单源陈旧不算失败：冗余正在生效）*/
    out->trustworthy = !out->critical;

    if (out->reason_count == 0) {
        out->reasons[0] = LOC_REASON_OK;
        out->reason_count = 1;
    }
}

bool localization_should_escalate(double disagree_s) {
    return disagree_s >= LOC_DISAGREE_DWELL_S;
}

LocDwellAction loc_degrade_dwell_assess(LocDegradeDwell* dwell,
                                        bool critical,
                                        bool indoor_slam_healthy,
                                        uint64_t now_us) {
    if (!dwell) return LOC_DWELL_NONE;
    /* 时间倒退守卫：now_us 契约是 monotonic 墙钟。倒退说明调用方
     * 误接时钟源（仿真重置/混用）——两计时跨度从倒退点重起、本次
     * 不动作，绝不让无符号下溢把健康/不一致时长算成巨大值瞬间
     * 恢复或升级。 */
    if (dwell->last_assess_us != 0 && now_us < dwell->last_assess_us) {
        if (dwell->disagree_since_us != 0)
            dwell->disagree_since_us = now_us;
        if (dwell->healthy_since_us != 0) {
            dwell->healthy_since_us = now_us;
            dwell->healthy_observations = 1;
            dwell->healthy_last_obs_us = now_us;
        }
        dwell->last_assess_us = now_us;
        return LOC_DWELL_NONE;
    }
    /* 稀疏评估只重置健康侧：持续健康须有观测密度；不一致计时跨间隔
     * 保留——间隔不证明 critical 消失，重置它会让 <2Hz 评估下定位
     * 降级永不升级（fail-open，越卡越不降级）。 */
    if (dwell->last_assess_us != 0 &&
        now_us > dwell->last_assess_us &&
        now_us - dwell->last_assess_us >
            (uint64_t)(LOC_SOURCE_STALE_MS * 1000.0)) {
        dwell->healthy_since_us = 0;
        dwell->healthy_observations = 0;
    }
    dwell->last_assess_us = now_us;
    if (critical && !indoor_slam_healthy) {
        dwell->healthy_since_us = 0;
        dwell->healthy_observations = 0;
        if (dwell->disagree_since_us == 0)
            dwell->disagree_since_us = now_us;
        const double disagree_s =
            (double)(now_us - dwell->disagree_since_us) / 1e6;
        return localization_should_escalate(disagree_s)
                   ? LOC_DWELL_ESCALATE
                   : LOC_DWELL_NONE;
    }
    if (dwell->healthy_since_us == 0) {
        dwell->healthy_since_us = now_us;
        dwell->healthy_observations = 1;
        dwell->healthy_last_obs_us = now_us;
    } else if (now_us - dwell->healthy_last_obs_us >=
               LOC_HEALTHY_MIN_OBS_INTERVAL_US) {
        /* 计数观测须分布：簇集/同刻重复评估不计数（R6）。 */
        dwell->healthy_observations++;
        dwell->healthy_last_obs_us = now_us;
    }
    const double healthy_s =
        (double)(now_us - dwell->healthy_since_us) / 1e6;
    const bool healthy_dense =
        dwell->healthy_observations >= LOC_HEALTHY_MIN_OBSERVATIONS;
    /* 健康闪烁不清不一致计时：单帧非 critical 就清零会让 95% 占空
     * 比 critical（900ms critical + 50ms 健康循环）永不升级，与
     * "越卡越不降级"同族。端点两健康观测同理不清（R6 可靠性席
     * G1：中间未观测期可全是 critical）——持续时长与观测密度
     * 双达标才证明 critical 真消失。 */
    if (healthy_s >= LOC_DISAGREE_CLEAR_HEALTHY_S && healthy_dense)
        dwell->disagree_since_us = 0;
    return (healthy_s >= LOC_RECOVERY_DWELL_S && healthy_dense)
               ? LOC_DWELL_RECOVER
               : LOC_DWELL_NONE;
}
