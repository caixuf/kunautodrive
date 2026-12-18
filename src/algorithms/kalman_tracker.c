/**
 * kalman_tracker.c — Multi-object Kalman tracker with Hungarian assignment.
 *
 * Core: 4D constant-velocity Kalman filter per track.
 * Association: Hungarian algorithm on Mahalanobis distance cost matrix.
 *
 * 失败语义（2026-12-18 ⑮第五块 kalman 第一刀）：
 *   - dt/参数/检测入口门：非法整帧或逐检测拒绝计数，不建轨迹、
 *     不毒化状态（旧实现 NaN 检测建 NaN 轨迹、dt=NaN predict
 *     全轨迹 NaN 后仍按 CONFIRMED 发布）；
 *   - kf_update 失败（S 非正定/更新后出域）返回失败、状态原样
 *     保留，调用方不计 hit 不确认（旧实现 det 近零静默 return，
 *     调用方照常 hits++/确认，假成功）；
 *   - 协方差 Joseph 形式 + 对称化（旧 (I-KH)P 长跑丢对称）；
 *   - COASTING 轨迹照常 predict（旧实现只 predict
 *     CONFIRMED/TENTATIVE，丢失轨迹位置冻结、重捕获门按陈旧
 *     位置算，age 也不增）；
 *   - 状态毒化/出域轨迹清除计数，不以陈旧确认轨迹继续发布；
 *   - 轨迹表满新建丢弃计数（旧实现静默 break）。
 */

#include "kalman_tracker.h"
#include "../../modules/adas_nodes/hungarian_tracker.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <float.h>
#include <limits.h>

/* ── 输入量程（目标跟踪域；量程外拒绝不毒化） ── */
#define KT_POS_MAX     1.0e6   /* 世界坐标 m */
#define KT_VEL_MAX     200.0   /* m/s */
#define KT_SIZE_MAX    50.0f   /* 包围盒/高度 m */
#define KT_Z_MAX       1000.0f /* 高程 m */
#define KT_HEADING_MAX 1.0e4f  /* 航向 rad 量级帽（同 EKF 口径） */
#define KT_DT_MAX      1.0     /* s */
#define KT_NOISE_MAX   1.0e6   /* q/r 方差上界（跟踪域：位置方差
                                * 1e6 m² 已是 1km σ；旧 1e12 使
                                * Mahalanobis 门被天文协方差稀释） */
#define KT_P_DIAG_MAX  1.0e9   /* P 对角帽（同 EKF trace 口径） */

/* 诊断计数饱和：坏数据洪水下 int 溢出即 UB */
static void kt_sat_add(int* counter, int delta) {
    if (delta <= 0) return;
    if (*counter > INT_MAX - delta) *counter = INT_MAX;
    else *counter += delta;
}

static int kt_params_valid(const KalmanTracker* kt) {
    return isfinite(kt->dt) && kt->dt > 0.0 && kt->dt <= KT_DT_MAX &&
           kt->tent_hits_to_confirm >= 1 &&
           kt->tent_hits_to_confirm <= 1000 &&
           kt->max_misses_before_delete >= 1 &&
           kt->max_misses_before_delete <= 100000 &&
           isfinite(kt->max_assoc_dist) &&
           kt->max_assoc_dist > 0.0f && kt->max_assoc_dist <= 1000.0f &&
           isfinite(kt->max_assoc_dist_init) &&
           kt->max_assoc_dist_init > 0.0f &&
           kt->max_assoc_dist_init <= 1000.0f &&
           isfinite(kt->q_pos) && kt->q_pos >= 0.0 &&
           kt->q_pos <= KT_NOISE_MAX &&
           isfinite(kt->q_vel) && kt->q_vel >= 0.0 &&
           kt->q_vel <= KT_NOISE_MAX &&
           isfinite(kt->r_pos) && kt->r_pos > 0.0 &&
           kt->r_pos <= KT_NOISE_MAX;
}

static int kt_det_valid(const KTrackDetection* d) {
    return isfinite(d->x) && fabsf(d->x) <= (float)KT_POS_MAX &&
           isfinite(d->y) && fabsf(d->y) <= (float)KT_POS_MAX &&
           isfinite(d->vx) && fabsf(d->vx) <= (float)KT_VEL_MAX &&
           isfinite(d->vy) && fabsf(d->vy) <= (float)KT_VEL_MAX &&
           isfinite(d->width) && d->width >= 0.0f &&
           d->width <= KT_SIZE_MAX &&
           isfinite(d->length) && d->length >= 0.0f &&
           d->length <= KT_SIZE_MAX &&
           d->cls >= 0 && d->cls <= 64 &&
           isfinite(d->confidence) && d->confidence >= 0.0f &&
           d->confidence <= 1.0f &&
           isfinite(d->z) && fabsf(d->z) <= KT_Z_MAX &&
           isfinite(d->height) && d->height >= 0.0f &&
           d->height <= KT_SIZE_MAX &&
           isfinite(d->heading) && fabsf(d->heading) <= KT_HEADING_MAX;
}

static int kt_track_healthy(const KTrack* t) {
    if (t->state != TRACK_TENTATIVE && t->state != TRACK_CONFIRMED &&
        t->state != TRACK_COASTING) return 0;
    for (int i = 0; i < 4; i++)
        if (!isfinite(t->x[i])) return 0;
    for (int i = 0; i < 16; i++)
        if (!isfinite(t->P[i])) return 0;
    /* 发布字段全覆盖：width/length/cls/confidence/z/height/heading
     * 毒化同样清除（旧只查 x/P，NaN 宽度/航向照常发布） */
    return fabs(t->x[0]) <= KT_POS_MAX && fabs(t->x[1]) <= KT_POS_MAX &&
           fabs(t->x[2]) <= KT_VEL_MAX && fabs(t->x[3]) <= KT_VEL_MAX &&
           t->P[0] >= 0.0 && t->P[0] <= KT_P_DIAG_MAX &&
           t->P[5] >= 0.0 && t->P[5] <= KT_P_DIAG_MAX &&
           t->P[10] >= 0.0 && t->P[10] <= KT_P_DIAG_MAX &&
           t->P[15] >= 0.0 && t->P[15] <= KT_P_DIAG_MAX &&
           isfinite(t->width) && t->width >= 0.0f &&
           t->width <= KT_SIZE_MAX &&
           isfinite(t->length) && t->length >= 0.0f &&
           t->length <= KT_SIZE_MAX &&
           t->cls >= 0 && t->cls <= 64 &&
           isfinite(t->confidence) && t->confidence >= 0.0f &&
           t->confidence <= 1.0f &&
           isfinite(t->z) && fabsf(t->z) <= KT_Z_MAX &&
           isfinite(t->height) && t->height >= 0.0f &&
           t->height <= KT_SIZE_MAX &&
           isfinite(t->heading) && fabsf(t->heading) <= KT_HEADING_MAX &&
           t->id >= 1 && t->hits >= 0 && t->hits_streak >= 0 &&
           t->misses >= 0 && t->age >= 0;
}

/* 清除毒化轨迹并计数；n_tracks 本身被写坏时钳回合法域 */
static void kt_purge_poisoned(KalmanTracker* kt) {
    if (kt->n_tracks < 0) kt->n_tracks = 0;
    if (kt->n_tracks > KTRACKER_MAX_TRACKS)
        kt->n_tracks = KTRACKER_MAX_TRACKS;
    int write = 0;
    for (int i = 0; i < kt->n_tracks; i++) {
        if (!kt_track_healthy(&kt->tracks[i])) {
            kt_sat_add(&kt->dropped_tracks, 1);
            continue;
        }
        if (i != write) kt->tracks[write] = kt->tracks[i];
        write++;
    }
    kt->n_tracks = write;
}

/* ══════════════════════════════════════════════════════════ */
/*  内部: Kalman Filter (单轨迹, 4D CV model)                  */
/* ══════════════════════════════════════════════════════════ */

/* 状态转移矩阵 F (4×4): x'=x+vx*dt, y'=y+vy*dt, vx'=vx, vy'=vy。
 * 返回 0 表示预测后出域/非有限（调用方清除该轨迹）。 */
static int kf_predict(KTrack* t, double dt,
                      double q_pos, double q_vel) {
    double x_new[4];
    x_new[0] = t->x[0] + t->x[2] * dt;
    x_new[1] = t->x[1] + t->x[3] * dt;
    x_new[2] = t->x[2];
    x_new[3] = t->x[3];

    double F[16] = {
        1, 0, dt, 0,
        0, 1, 0, dt,
        0, 0, 1,  0,
        0, 0, 0,  1,
    };

    /* P' = F * P * Fᵀ + Q（临时量算完验健康才提交） */
    double FP[16] = {0};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++)
            for (int j = 0; j < 4; j++)
                FP[i*4 + j] += F[i*4 + k] * t->P[k*4 + j];

    double Pnew[16] = {0};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++)
            for (int j = 0; j < 4; j++)
                Pnew[i*4 + j] += FP[i*4 + k] * F[j*4 + k];

    double dt2 = dt * dt;
    double dt3 = dt2 * dt / 2.0;
    double dt4 = dt2 * dt2 / 4.0;
    Pnew[0*4 + 0] += dt4 * q_pos;
    Pnew[0*4 + 2] += dt3 * q_pos;
    Pnew[2*4 + 0] += dt3 * q_pos;
    Pnew[2*4 + 2] += dt2 * q_pos;
    Pnew[1*4 + 1] += dt4 * q_pos;
    Pnew[1*4 + 3] += dt3 * q_pos;
    Pnew[3*4 + 1] += dt3 * q_pos;
    Pnew[3*4 + 3] += dt2 * q_pos;
    Pnew[2*4 + 2] += dt2 * q_vel;
    Pnew[3*4 + 3] += dt2 * q_vel;

    /* 对称化 */
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++) {
            double avg = 0.5 * (Pnew[i*4 + j] + Pnew[j*4 + i]);
            Pnew[i*4 + j] = avg;
            Pnew[j*4 + i] = avg;
        }

    KTrack probe = *t;
    memcpy(probe.x, x_new, sizeof(x_new));
    memcpy(probe.P, Pnew, sizeof(Pnew));
    if (!kt_track_healthy(&probe)) return 0;
    memcpy(t->x, x_new, sizeof(x_new));
    memcpy(t->P, Pnew, sizeof(Pnew));
    if (t->age < INT_MAX) t->age++;
    return 1;
}

/* 用位置测量 [zx, zy] 更新。返回 1 成功、0 失败（状态原样保留）。
 * 旧实现 det 近零静默 return，调用方照常计 hit/确认。 */
static int kf_update(KTrack* t, double zx, double zy, double r_pos) {
    double y[2] = {
        zx - t->x[0],
        zy - t->x[1],
    };

    /* P*Hᵀ = columns 0,1 of P → 4×2 */
    double PHT[8] = {
        t->P[0], t->P[1],
        t->P[4], t->P[5],
        t->P[8], t->P[9],
        t->P[12],t->P[13],
    };

    /* S = H P Hᵀ + R = [[P00, P01], [P10, P11]] + rI。
     * PHT 是 4×2 行主序，下行须取 PHT[2]/PHT[3]（即 P[4]/P[5]）；
     * 旧实现误取 PHT[4]/PHT[5]（速度交叉项 P[8]/P[9]），P 交叉项
     * 长大后 det 转负、S 正定门大面积拒绝更新（完美检测连喂
     * 40 帧仅 6 帧 confirmed、28 次 update_rejected 实锤），
     * 与 mahalanobis_dist 的 S 口径也不一致。 */
    double S[4] = {
        PHT[0] + r_pos,  PHT[1],
        PHT[2],           PHT[3] + r_pos,
    };

    /* S 须正定：对角 >0 且 det 相对阈值（旧 fabs(det)<1e-12
     * 对不定 S 的负大 det 照常求逆算 K） */
    double det = S[0]*S[3] - S[1]*S[2];
    if (!isfinite(det) || S[0] <= 0.0 || S[3] <= 0.0 ||
        det <= 1e-12 * (S[0] * S[3])) return 0;
    double Sinv[4] = {
         S[3]/det, -S[1]/det,
        -S[2]/det,  S[0]/det,
    };

    /* K = PHT * Sinv (4×2) */
    double K[8] = {0};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 2; j++)
            for (int k = 0; k < 2; k++)
                K[i*2 + j] += PHT[i*2 + k] * Sinv[k*2 + j];

    double x_new[4];
    for (int i = 0; i < 4; i++)
        x_new[i] = t->x[i] + K[i*2]*y[0] + K[i*2+1]*y[1];

    /* Joseph 形式 P' = (I-KH)P(I-KH)ᵀ + K R Kᵀ + 对称化，
     * 保 PSD（旧 (I-KH)P 长跑丢对称/负对角） */
    double IminusKH[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    IminusKH[0] -= K[0]; IminusKH[1] -= K[1];
    IminusKH[4] -= K[2]; IminusKH[5] -= K[3];
    IminusKH[8] -= K[4]; IminusKH[9] -= K[5];
    IminusKH[12]-= K[6]; IminusKH[13]-= K[7];

    double IKH_P[16] = {0};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++)
            for (int j = 0; j < 4; j++)
                IKH_P[i*4 + j] += IminusKH[i*4 + k] * t->P[k*4 + j];
    double Pnew[16] = {0};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++)
            for (int j = 0; j < 4; j++)
                Pnew[i*4 + j] += IKH_P[i*4 + k] * IminusKH[j*4 + k];
    /* K R Kᵀ，R = r_pos * I2 */
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            Pnew[i*4 + j] += r_pos * (K[i*2]*K[j*2] + K[i*2+1]*K[j*2+1]);
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++) {
            double avg = 0.5 * (Pnew[i*4 + j] + Pnew[j*4 + i]);
            Pnew[i*4 + j] = avg;
            Pnew[j*4 + i] = avg;
        }

    KTrack probe = *t;
    memcpy(probe.x, x_new, sizeof(x_new));
    memcpy(probe.P, Pnew, sizeof(Pnew));
    if (!kt_track_healthy(&probe)) return 0;
    memcpy(t->x, x_new, sizeof(x_new));
    memcpy(t->P, Pnew, sizeof(Pnew));
    return 1;
}

/* Mahalanobis 距离: sqrt(yᵀ * S⁻¹ * y)；S 非正定/m2 非有限返回 1e9 不可匹配 */
static double mahalanobis_dist(const KTrack* t, const KTrackDetection* d,
                               double r_pos) {
    double y[2] = { d->x - t->x[0], d->y - t->x[1] };

    double S[4] = {
        t->P[0] + r_pos, t->P[1],
        t->P[4],          t->P[5] + r_pos,
    };
    double det = S[0]*S[3] - S[1]*S[2];
    if (!isfinite(det) || S[0] <= 0.0 || S[3] <= 0.0 ||
        det <= 1e-12 * (S[0] * S[3])) return 1e9;

    double m2 = (S[3]*y[0]*y[0] - 2.0*S[1]*y[0]*y[1] + S[0]*y[1]*y[1]) / det;
    if (!isfinite(m2) || m2 < 0.0) return 1e9;
    return sqrt(m2);
}

/* ══════════════════════════════════════════════════════════ */
/*  内部: Hungarian Algorithm — 复用 hungarian_tracker.h 单一事实源 */
/* ══════════════════════════════════════════════════════════ */

#define HUNGARIAN_MAX HUNGARIAN_TRACKER_MAX

static void kt_init_track(KalmanTracker* kt, const KTrackDetection* d) {
    KTrack* t = &kt->tracks[kt->n_tracks++];
    memset(t, 0, sizeof(*t));
    /* next_id 溢出回绕到 1（2^31 条轨迹后 id 复用，明说不 UB） */
    t->id = kt->next_id;
    kt->next_id = (kt->next_id == INT_MAX) ? 1 : kt->next_id + 1;
    t->state = TRACK_TENTATIVE;
    t->x[0] = d->x;  t->x[1] = d->y;
    t->x[2] = d->vx; t->x[3] = d->vy;
    memset(t->P, 0, 16 * sizeof(double));
    t->P[0] = kt->r_pos;  t->P[5] = kt->r_pos;
    t->P[10] = 5.0;      t->P[15] = 5.0;
    t->width  = d->width;
    t->length = d->length;
    t->cls    = d->cls;
    t->confidence = d->confidence;
    t->z      = d->z;
    t->height = (d->height > 0.05f) ? d->height : 1.5f;
    t->heading= d->heading;
    t->hits = 1;
    t->hits_streak = 1;
}

/* 删除过期轨迹：TENTATIVE 连续 miss>=3 或任一 miss 达上限 */
static void kt_delete_expired(KalmanTracker* kt) {
    int write = 0;
    for (int i = 0; i < kt->n_tracks; i++) {
        if (kt->tracks[i].state == TRACK_TENTATIVE &&
            kt->tracks[i].misses >= 3) continue;
        if (kt->tracks[i].misses >= kt->max_misses_before_delete) continue;
        if (i != write) kt->tracks[write] = kt->tracks[i];
        write++;
    }
    kt->n_tracks = write;
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

void ktracker_init(KalmanTracker* kt, double dt) {
    if (!kt) return;
    memset(kt, 0, sizeof(*kt));
    /* dt 非法置 0：predict/associate 整帧拒绝计数，
     * 不静默按坏 dt 把全轨迹推成 NaN 后照常发布 */
    kt->dt = (isfinite(dt) && dt > 0.0 && dt <= KT_DT_MAX) ? dt : 0.0;
    kt->next_id               = 1;
    kt->tent_hits_to_confirm  = 3;
    kt->max_misses_before_delete = 10;
    kt->max_assoc_dist        = 4.0f;    /* 4m Mahalanobis 门限 (已确认轨迹) */
    kt->max_assoc_dist_init   = 8.0f;    /* 8m (新建) */
    kt->q_pos                 = 0.5;     /* 位置过程噪声 (m²/s⁴) */
    kt->q_vel                 = 1.0;     /* 速度过程噪声 (m²/s²) */
    kt->r_pos                 = 0.25;    /* 位置测量噪声 (m²) */
}

void ktracker_predict(KalmanTracker* kt) {
    if (!kt) return;
    if (!kt_params_valid(kt)) { kt_sat_add(&kt->rejected_frames, 1); return; }
    kt_purge_poisoned(kt);
    int write = 0;
    for (int i = 0; i < kt->n_tracks; i++) {
        /* COASTING 同样 predict：丢失轨迹位置须继续外推，
         * 否则重捕获门按冻结位置算、age 不增冒充静止目标 */
        if (!kf_predict(&kt->tracks[i], kt->dt, kt->q_pos, kt->q_vel)) {
            kt_sat_add(&kt->dropped_tracks, 1);
            continue;
        }
        if (i != write) kt->tracks[write] = kt->tracks[i];
        write++;
    }
    kt->n_tracks = write;
}

void ktracker_associate_and_update(KalmanTracker* kt,
                                   const KTrackDetection* dets, int n_dets) {
    if (!kt) return;
    if (!kt_params_valid(kt) || n_dets < 0 || (n_dets > 0 && !dets)) {
        kt_sat_add(&kt->rejected_frames, 1);
        return;
    }
    kt_purge_poisoned(kt);
    if (n_dets > HUNGARIAN_MAX) {
        kt_sat_add(&kt->rejected_dets, n_dets - HUNGARIAN_MAX);
        n_dets = HUNGARIAN_MAX;
    }

    /* 逐检测入口门：非法检测拒绝计数，不建 NaN 轨迹 */
    KTrackDetection valid[KTRACKER_MAX_DETS];
    int n_valid = 0;
    for (int d = 0; d < n_dets; d++) {
        if (kt_det_valid(&dets[d])) {
            valid[n_valid++] = dets[d];
        } else {
            kt_sat_add(&kt->rejected_dets, 1);
        }
    }
    if (n_dets > 0 && n_valid == 0) {
        /* 全部非法 = 坏数据帧，不等于目标消失：不记 miss、
         * 不删轨迹（rejected_dets 已显形） */
        return;
    }
    dets = valid;
    n_dets = n_valid;

    int n_trk = kt->n_tracks;
    if (n_trk == 0 && n_dets == 0) return;

    /* 如果无轨迹，所有检测都创建新轨迹 */
    if (n_trk == 0) {
        for (int d = 0; d < n_dets; d++) {
            if (kt->n_tracks >= KTRACKER_MAX_TRACKS) {
                kt_sat_add(&kt->dropped_tracks, n_dets - d);
                break;
            }
            kt_init_track(kt, &dets[d]);
        }
        return;
    }

    /* 如果无检测，所有轨迹都记为 miss */
    if (n_dets == 0) {
        for (int t = 0; t < n_trk; t++) {
            if (kt->tracks[t].misses < INT_MAX) kt->tracks[t].misses++;
            kt->tracks[t].hits_streak = 0;
            if (kt->tracks[t].misses > 0 &&
                kt->tracks[t].state == TRACK_CONFIRMED)
                kt->tracks[t].state = TRACK_COASTING;
        }
        kt_delete_expired(kt);
        return;
    }

    /* 代价矩阵: track行 × detection列 */
    double cost[HUNGARIAN_MAX][HUNGARIAN_MAX];
    for (int t = 0; t < n_trk; t++) {
        double max_d = (kt->tracks[t].state == TRACK_TENTATIVE)
                        ? kt->max_assoc_dist_init : kt->max_assoc_dist;
        for (int d = 0; d < n_dets; d++) {
            if (fabsf(kt->tracks[t].z - dets[d].z) > 2.2f) {
                cost[t][d] = 1e9;  /* 高程隔离：跨层（高架/地道）禁止匹配 */
                continue;
            }
            double mdist = mahalanobis_dist(&kt->tracks[t], &dets[d], kt->r_pos);
            if (mdist > max_d) {
                cost[t][d] = 1e9;  /* 不可匹配 */
            } else {
                cost[t][d] = mdist;
            }
        }
    }

    /* Hungarian 求解（复用 hungarian_tracker.h 方形化 + 门限过滤） */
    int assignment[HUNGARIAN_MAX];
    hungarian_solve(n_trk, n_dets, cost, 1e8, assignment);

    /* ── Step 2: 处理匹配对 ── */
    bool det_matched[KTRACKER_MAX_DETS] = {0};

    for (int t = 0; t < n_trk; t++) {
        int d = assignment[t];
        if (d >= 0 && d < n_dets && cost[t][d] < 1e8) {
            det_matched[d] = true;
            if (!kf_update(&kt->tracks[t], dets[d].x, dets[d].y, kt->r_pos)) {
                /* 更新失败不计 hit 不确认，按 miss 处理；
                 * 检测已消费不另建重复轨迹 */
                kt_sat_add(&kt->update_rejected, 1);
                if (kt->tracks[t].misses < INT_MAX) kt->tracks[t].misses++;
                kt->tracks[t].hits_streak = 0;
                if (kt->tracks[t].state == TRACK_CONFIRMED)
                    kt->tracks[t].state = TRACK_COASTING;
                continue;
            }
            kt->tracks[t].width  = 0.7f * kt->tracks[t].width  + 0.3f * dets[d].width;
            kt->tracks[t].length = 0.7f * kt->tracks[t].length + 0.3f * dets[d].length;
            kt->tracks[t].z      = 0.7f * kt->tracks[t].z      + 0.3f * dets[d].z;
            kt->tracks[t].height = (dets[d].height > 0.05f) ? dets[d].height : kt->tracks[t].height;
            kt->tracks[t].heading= dets[d].heading;
            kt->tracks[t].cls    = dets[d].cls;
            kt->tracks[t].confidence = 0.8f * kt->tracks[t].confidence
                                       + 0.2f * dets[d].confidence;
            kt->tracks[t].misses = 0;
            if (kt->tracks[t].hits < INT_MAX) kt->tracks[t].hits++;
            if (kt->tracks[t].hits_streak < INT_MAX) kt->tracks[t].hits_streak++;
            if (kt->tracks[t].hits_streak >= kt->tent_hits_to_confirm)
                kt->tracks[t].state = TRACK_CONFIRMED;
        } else {
            /* 未匹配: miss */
            if (kt->tracks[t].misses < INT_MAX) kt->tracks[t].misses++;
            kt->tracks[t].hits_streak = 0;
            if (kt->tracks[t].state == TRACK_CONFIRMED && kt->tracks[t].misses > 0) {
                kt->tracks[t].state = TRACK_COASTING;
            }
        }
    }

    /* ── Step 3: 删除过期轨迹 ── */
    kt_delete_expired(kt);

    /* ── Step 4: 为新检测创建轨迹 ── */
    for (int d = 0; d < n_dets; d++) {
        if (det_matched[d]) continue;
        if (kt->n_tracks >= KTRACKER_MAX_TRACKS) {
            kt_sat_add(&kt->dropped_tracks, 1);
            continue;
        }
        kt_init_track(kt, &dets[d]);
    }
}

int ktracker_confirmed_count(const KalmanTracker* kt) {
    if (!kt) return 0;
    int count = 0;
    int n = kt->n_tracks;
    if (n < 0) n = 0;
    if (n > KTRACKER_MAX_TRACKS) n = KTRACKER_MAX_TRACKS;
    for (int i = 0; i < n; i++)
        if (kt->tracks[i].state == TRACK_CONFIRMED &&
            kt_track_healthy(&kt->tracks[i])) count++;
    return count;
}

int ktracker_total_count(const KalmanTracker* kt) {
    if (!kt) return 0;
    if (kt->n_tracks < 0) return 0;
    if (kt->n_tracks > KTRACKER_MAX_TRACKS) return KTRACKER_MAX_TRACKS;
    return kt->n_tracks;
}

void ktracker_reset(KalmanTracker* kt) {
    if (!kt) return;
    kt->n_tracks = 0;
    kt->next_id  = 1;
    /* 诊断计数不清：reset 不掩盖拒绝/丢弃历史 */
}
