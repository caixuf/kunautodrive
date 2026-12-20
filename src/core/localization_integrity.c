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
    if (!ok || !isfinite(dt) || dt <= 0.0) return false;
    /* 任一源缺失 → 无法判定（不是"通过"） */
    if (!isfinite(prev_x) || !isfinite(prev_y) || !isfinite(other_speed_mps))
        return false;
    /* 当前帧位置非有限 = 量测本身坏了，已判定为不一致（不是弃权） */
    if (!isfinite(lidar_x) || !isfinite(lidar_y)) { *ok = false; return true; }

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
    if (!isfinite(lidar_x) || !isfinite(lidar_y)) { *ok = false; return true; }

    const double dx = lidar_x - prev_x;
    const double dy = lidar_y - prev_y;
    /* 位移过小，方向被位置噪声主导（见 LOC_HEADING_MIN_DISPLACEMENT_M
     * 的噪声账），显式弃权不硬判 */
    if (hypot(dx, dy) < LOC_HEADING_MIN_DISPLACEMENT_M) return false;

    const double lidar_heading = atan2(dy, dx);
    const double diff = fabs(loc_angle_diff(lidar_heading, other_heading_rad));
    *ok = (diff <= LOC_HEADING_AGREE_TOL_RAD);
    if (out_diff_rad) *out_diff_rad = diff;
    return true;
}

void loc_check_history_push(LocCheckHistory* h, double x, double y,
                            uint64_t ts_us) {
    if (!h || !isfinite(x) || !isfinite(y)) return;
    if (h->count > 0) {
        const LocPosSample* last =
            &h->buf[(h->head + LOC_CHECK_HISTORY_CAP - 1) %
                    LOC_CHECK_HISTORY_CAP];
        if (ts_us == last->ts_us) return;  /* 同帧重复推送不入窗 */
        if (ts_us < last->ts_us) {         /* 时间回退：整窗作废 */
            h->head = 0;
            h->count = 0;
        }
    }
    h->buf[h->head].x = x;
    h->buf[h->head].y = y;
    h->buf[h->head].ts_us = ts_us;
    h->head = (h->head + 1) % LOC_CHECK_HISTORY_CAP;
    if (h->count < LOC_CHECK_HISTORY_CAP) h->count++;
}

bool loc_check_history_anchor(const LocCheckHistory* h, uint64_t now_ts_us,
                              LocPosSample* out_anchor) {
    if (!h || !out_anchor) return false;
    /* 由新到旧找第一个龄期 >= MIN 的样本；更旧的只会更超 MAX，
     * 故它超 MAX 即弃权，不再往旧找。未来样本（ts > now）跳过：
     * 同源时间戳下不应出现，出现说明时钟源已混，宁弃权不硬算。 */
    for (int i = 0; i < h->count; i++) {
        const LocPosSample* s = &h->buf[
            (h->head + LOC_CHECK_HISTORY_CAP - 1 - i) %
            LOC_CHECK_HISTORY_CAP];
        if (s->ts_us > now_ts_us) continue;
        const uint64_t age_us = now_ts_us - s->ts_us;
        if (age_us < LOC_CHECK_BASELINE_MIN_US) continue;
        if (age_us > LOC_CHECK_BASELINE_MAX_US) return false;
        *out_anchor = *s;
        return true;
    }
    return false;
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

    /* 位置源 = lidar 或可用 SLAM pose；GPS 不提供位置量测 */
    const bool position_ok = lidar_ok || out->pose_usable;
    if (!gps_ok && !position_ok) {
        LOC_ADD_REASON(LOC_REASON_ALL_SOURCES_LOST);
        out->critical = true;
    } else {
        if (!gps_ok)   LOC_ADD_REASON(LOC_REASON_GPS_STALE);
        if (!lidar_ok) LOC_ADD_REASON(LOC_REASON_LIDAR_STALE);
        /* lidar 丢且无可用 pose：只剩 GPS 速度/航向，位置纯漂移 → critical。
         * pose 可用时 lidar_stale 只是冗余切换，不 critical。 */
        if (!position_ok) out->critical = true;
    }
    if (out->input_invalid) {
        LOC_ADD_REASON(LOC_REASON_INVALID_INPUT);
        out->critical = true;
    }

    /* 交叉校验只在两源都可用时才有意义（单源无从互校）。
     * 两源都在却没判成（低速/位移过小/缺前帧）= 弃权，如实进 reasons
     * 且不再报 ok（⑫ R3：低速恒弃权曾让 reasons 恒为 ok，互校证据
     * 缺席被读成互校通过）。弃权非 critical，不动 trustworthy。 */
    if (gps_ok && lidar_ok) {
        if (!out->has_speed_check) {
            LOC_ADD_REASON(LOC_REASON_SPEED_CHECK_ABSTAIN);
        } else if (!out->speed_ok) {
            LOC_ADD_REASON(LOC_REASON_SPEED_MISMATCH);
            out->critical = true;
        }
        if (!out->has_heading_check) {
            LOC_ADD_REASON(LOC_REASON_HEADING_CHECK_ABSTAIN);
        } else if (!out->heading_ok) {
            LOC_ADD_REASON(LOC_REASON_HEADING_MISMATCH);
            out->critical = true;
        }
    }

    /* NaN 比较恒假会把坏滤波器判成健康，必须显式查有限性。
     * 负 cov / 负 gated_ratio 同理：协方差为负 = 滤波器已坏（数值发散/
     * 内存踩踏），不是「协方差很小」；占比为负是记账已坏。两者都
     * critical，不许以「小于上限」放行（⑫ R2 可靠性席 G1 亲跑实锤
     * cov_trace=-5 曾判 trustworthy）。 */
    if (!out->has_gated_ratio) {
        /* 窗内观测不足：弃权显形，发布面字段缺席不得读成占比 0。
         * 全源丢失时不报（⑫ R4）：critical 已定案，弃权是噪声，
         * 与交叉弃权「单源不报」同口径。 */
        if (gps_ok || position_ok)
            LOC_ADD_REASON(LOC_REASON_GATED_RATIO_ABSTAIN);
    } else if (!isfinite(out->gated_ratio) || out->gated_ratio < 0.0 ||
               out->gated_ratio > LOC_GATED_RATIO_MAX) {
        LOC_ADD_REASON(LOC_REASON_FILTER_GATED);
        out->critical = true;
    }
    if (!out->has_cov_trace) {
        /* cov 缺席 = 健康度证据缺席，弃权显形不冒充协方差小（⑫ R4，
         * 与 gated 弃权对称；全源丢失时同理不报噪声） */
        if (gps_ok || position_ok)
            LOC_ADD_REASON(LOC_REASON_COVARIANCE_ABSTAIN);
    } else if (!isfinite(out->cov_trace) || out->cov_trace < 0.0 ||
               out->cov_trace > LOC_COV_TRACE_MAX) {
        LOC_ADD_REASON(LOC_REASON_COVARIANCE_GROWN);
        out->critical = true;
    }

#undef LOC_ADD_REASON

    /* trustworthy = 定位结果仍可用于驾驶（GPS 单丢=冗余；位置源丢=critical）*/
    out->trustworthy = !out->critical;

    if (out->reason_count == 0) {
        out->reasons[0] = LOC_REASON_OK;
        out->reason_count = 1;
    }
}

bool loc_gated_window_ratio(LocGatedWindow* w, uint64_t now_us,
                            uint64_t update_count, uint64_t gated_count,
                            double* out_ratio) {
    if (!w || !out_ratio) return false;
    const uint64_t total_now = update_count + gated_count;

    if (!w->init) {
        memset(w, 0, sizeof(*w));
        w->init = true;
        w->bucket_start_us = now_us;
        w->last_total = total_now;
        w->last_gated = gated_count;
        return false;  /* 只建基线，窗内尚无观测 */
    }

    /* 计数回退（EKF 重建/换实例）：旧窗作废，重新建基线 */
    if (total_now < w->last_total || gated_count < w->last_gated) {
        memset(w->total, 0, sizeof(w->total));
        memset(w->gated, 0, sizeof(w->gated));
        w->idx = 0;
        w->bucket_start_us = now_us;
        w->last_total = total_now;
        w->last_gated = gated_count;
        return false;
    }

    /* 推进桶：过期桶清零。now 回退（单调钟不应发生）则不推进。 */
    if (now_us > w->bucket_start_us) {
        const uint64_t adv = (now_us - w->bucket_start_us) /
                             LOC_GATED_WINDOW_BUCKET_US;
        if (adv >= LOC_GATED_WINDOW_BUCKETS) {
            memset(w->total, 0, sizeof(w->total));
            memset(w->gated, 0, sizeof(w->gated));
            w->idx = 0;
            w->bucket_start_us = now_us;
        } else if (adv > 0) {
            for (uint64_t i = 0; i < adv; i++) {
                w->idx = (w->idx + 1) % LOC_GATED_WINDOW_BUCKETS;
                w->total[w->idx] = 0;
                w->gated[w->idx] = 0;
            }
            w->bucket_start_us += adv * LOC_GATED_WINDOW_BUCKET_US;
        }
    }

    uint64_t d_total = total_now - w->last_total;
    uint64_t d_gated = gated_count - w->last_gated;
    if (d_gated > d_total) d_gated = d_total;  /* 记账不一致时钳制 */
    w->total[w->idx] += d_total;
    w->gated[w->idx] += d_gated;
    w->last_total = total_now;
    w->last_gated = gated_count;

    uint64_t sum_total = 0, sum_gated = 0;
    for (int i = 0; i < LOC_GATED_WINDOW_BUCKETS; i++) {
        sum_total += w->total[i];
        sum_gated += w->gated[i];
    }
    if (sum_total < LOC_GATED_WINDOW_MIN_OBS) return false;
    *out_ratio = (double)sum_gated / (double)sum_total;
    return true;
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
