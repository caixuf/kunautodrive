/**
 * ekf_fusion.c — Extended Kalman Filter implementation.
 *
 * 所有矩阵运算均内联展开以适配 5×5 的小维度，
 * 无需 BLAS/LAPACK 等外部库。
 *
 * 失败语义（2026-12-18 ⑮第四块 EKF 第一刀）：
 *   - 量测/R/dt/x0/seed 有限性+量程门在入口：非法输入整帧
 *     拒绝（rejected_count 饱和计数），状态与协方差原样保留，
 *     update_count 不增——旧实现 NaN 量测穿 χ² 门（md2=NaN
 *     比较恒假）把 x/P 永久毒化且 update_count 照增冒充成功；
 *   - 协方差更新用 Joseph 形式 + 对称化，保 PSD（旧 (I-KH)P
 *     长跑丢对称/负对角）；
 *   - heading 归一化用 fmod（旧 while 循环对 inf/1e308 死循环）；
 *   - reset 清 update_count 恢复收敛期免检（旧实现 reset 后
 *     χ² 门立即生效，大 innovation 被拒、重锚后仍无法收敛）。
 */

#include "ekf_fusion.h"
#define _USE_MATH_DEFINES
#include <math.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 诊断/生命周期计数饱和：长跑/坏数据洪水下 int 溢出即 UB
 * （累计计数 update/gated/chi2/rejected 与本轮计数同口径） */
static void ekf_sat_inc(int* counter) {
    if (*counter < INT_MAX) (*counter)++;
}

/* ── 默认噪声参数 ────────────────────────────────────────────── */

/* 过程噪声: 加速度方差 9.0 m²/s⁴ (σa=3 m/s²), 偏航角加速度方差 0.01。
 * σa 必须覆盖整车机动包线：planning max_accel=4 m/s²、MRM 实测
 * 持续减速 5.4 m/s²。旧值 2.0 (σa=1.41) 在长巡航后 P 过小，
 * 持续减速段 innovation 系统性偏大、χ² 连拒 >10 置 diverged
 * 重置（2026-12-20 l3_odd_exit_timeout_mrm 每趟 t≈16.9s
 * v≈14.5m/s 实锤，离线同 profile 复现）。9.0 是同 profile
 * 扫描中 gated 清零的最小档（2/4/6 仍 diverged）。 */
#define DEFAULT_Q_ACCEL_VAR      9.0
#define DEFAULT_Q_YAWRATE_VAR    0.01

/* LiDAR 位置测量噪声: 0.25 m² */
#define DEFAULT_R_LIDAR_VAR      0.25

/* GPS 速度噪声: 1.0 m²/s², 航向噪声: 0.02 rad² */
#define DEFAULT_R_GPS_V_VAR      1.0
#define DEFAULT_R_GPS_H_VAR      0.02

/* GPS 位置噪声 (用于 full update): 9.0 m² */
#define DEFAULT_R_GPS_POS_VAR    9.0

/* 初始协方差对角值 */
#define INIT_P_POS_VAR           100.0   /* 位置 */
#define INIT_P_VEL_VAR           25.0    /* 速度 */
#define INIT_P_HEAD_VAR          1.0     /* 航向 (rad²) */
#define INIT_P_YR_VAR            0.1     /* 偏航角速度 */

/* χ² innovation gating 阈值 (ALGORITHM_REFACTOR_PLAN §6) */
#define CHI2_THRESHOLD_1DOF      3.841   /* α=0.05, 1-DOF */
#define CHI2_THRESHOLD_2DOF      5.991   /* α=0.05, 2-DOF */
#define CHI2_THRESHOLD_4DOF      9.488   /* α=0.05, 4-DOF */
#define CHI2_MAX_CONSECUTIVE     10      /* 连续失败上限 → diverged */


/* χ² 门通道：位置量测与 GPS 速度/航向是两个独立量测通道，
 * 连续失败必须分通道记（理由见 ekf_fusion.h 分通道计数注释）。 */
enum { EKF_CH_POS = 0, EKF_CH_GPS = 1 };

static void ekf_chi2_fail(EkfFusion* ekf, int channel) {
    ekf_sat_inc(&ekf->chi2_fail_count);
    if (channel == EKF_CH_GPS)
        ekf_sat_inc(&ekf->chi2_fail_gps_count);
    else
        ekf_sat_inc(&ekf->chi2_fail_pos_count);
    if (ekf->chi2_fail_pos_count > CHI2_MAX_CONSECUTIVE ||
        ekf->chi2_fail_gps_count > CHI2_MAX_CONSECUTIVE)
        ekf->diverged = 1;
}

static void ekf_chi2_pass(EkfFusion* ekf, int channel) {
    /* 只清本通道：另一通道的连续失败不被本次成功掩盖。 */
    if (channel == EKF_CH_GPS)
        ekf->chi2_fail_gps_count = 0;
    else
        ekf->chi2_fail_pos_count = 0;
    ekf->chi2_fail_count =
        ekf->chi2_fail_pos_count + ekf->chi2_fail_gps_count;
}

/* ── 输入量程（车辆定位域；量程外整帧拒绝不毒化状态） ── */
#define EKF_POS_MAX     1.0e7   /* 局部坐标 m */
#define EKF_VEL_MAX     200.0   /* m/s */
#define EKF_YAWRATE_MAX 10.0    /* rad/s */
#define EKF_DT_MAX      1.0     /* s */
#define EKF_R_MAX       1.0e12  /* 测量噪声方差上界 */
#define EKF_HEADING_MAX 1.0e4   /* 航向 rad 量级帽：1e308 的 fmod 结果由
                                 * 浮点表示误差决定、与真航向无关，物理上
                                 * 与 NaN 同级不可信，整帧拒绝不洗白 */

static int ekf_state_finite(const EkfFusion* ekf) {
    for (int i = 0; i < 5; i++)
        if (!isfinite(ekf->x[i])) return 0;
    for (int i = 0; i < 25; i++)
        if (!isfinite(ekf->P[i])) return 0;
    return 1;
}

/* fmod 归一化到 [-π,π]：有限大角度 O(1) 完成，
 * 旧 while 逐圈减对 inf 死循环、对 1e308 近乎死循环。 */
static double ekf_wrap_angle(double a) {
    double w = fmod(a + M_PI, 2.0 * M_PI);
    if (w < 0.0) w += 2.0 * M_PI;
    return w - M_PI;
}

/* 状态出域显形：入口门只守量测，predict-only 长跑可把位置
 * 推到 3e7、协方差 trace 2.5e14 而 diverged 仍 0（两席亲跑），
 * 下游拿 30000km 坐标当正常定位。predict/update 后同口径查。 */
static void ekf_check_diverged(EkfFusion* ekf) {
    if (!ekf_state_finite(ekf)) { ekf->diverged = 1; return; }
    double trace = 0;
    for (int i = 0; i < 5; i++) {
        /* 负对角：trace 为负大值不触发 >1e9，滤波器已不可用
         * 而 diverged 不显形（两席探针 P[0]=P[6]=-1e6） */
        if (ekf->P[i*5 + i] < 0.0) { ekf->diverged = 1; return; }
        trace += ekf->P[i*5 + i];
    }
    if (!isfinite(trace) || trace > 1e9 ||
        fabs(ekf->x[0]) > EKF_POS_MAX || fabs(ekf->x[1]) > EKF_POS_MAX ||
        fabs(ekf->x[2]) > EKF_VEL_MAX ||
        fabs(ekf->x[4]) > EKF_YAWRATE_MAX)
        ekf->diverged = 1;
}

static void ekf_symmetrize_P(EkfFusion* ekf) {
    for (int i = 0; i < 5; i++)
        for (int j = i + 1; j < 5; j++) {
            double avg = 0.5 * (ekf->P[i*5 + j] + ekf->P[j*5 + i]);
            ekf->P[i*5 + j] = avg;
            ekf->P[j*5 + i] = avg;
        }
}

/* R 须有限、半正定（对角 >=0 且 |off| <= sqrt(d0*d1)）、有界。
 * 负方差/不定 R 旧实现照常算 K，P 对角可变负冒充收敛。 */
static int ekf_R_valid_2d(const double R[4]) {
    for (int i = 0; i < 4; i++)
        if (!isfinite(R[i]) || fabs(R[i]) > EKF_R_MAX) return 0;
    if (R[0] < 0.0 || R[3] < 0.0) return 0;
    double off = 0.5 * (R[1] + R[2]);
    if (off * off > R[0] * R[3]) return 0;
    return 1;
}

/* ══════════════════════════════════════════════════════════ */
/*  内部: 小型矩阵运算                                        */
/* ══════════════════════════════════════════════════════════ */

/* F = Jacobian of state transition, 5×5 */
static void compute_jacobian_F(double* F, const double x[5], double dt) {
    double v   = x[2];
    double psi = x[3];
    double sin_psi = sin(psi);
    double cos_psi = cos(psi);

    /* Identity */
    memset(F, 0, 25 * sizeof(double));
    for (int i = 0; i < 5; i++) F[i*5 + i] = 1.0;

    F[0*5 + 2] = cos_psi * dt;           /* ∂x'/∂v */
    F[0*5 + 3] = -v * sin_psi * dt;      /* ∂x'/∂ψ */
    F[1*5 + 2] = sin_psi * dt;           /* ∂y'/∂v */
    F[1*5 + 3] =  v * cos_psi * dt;      /* ∂y'/∂ψ */
    F[3*5 + 4] = dt;                     /* ∂ψ'/∂ψ̇ */
}

/* H = Jacobian of measurement function; R = measurement noise covariance */
/* Variant: LiDAR position (2D measurement → partial 5D state) */
typedef struct {
    double H[2 * 5];  /* 2×5, row-major */
    double R[2 * 2];  /* 2×2 */
    double K[5 * 2];  /* 5×2 Kalman gain */
    double S[2 * 2];  /* 2×2 innovation covariance */
    double y[2];      /* innovation vector */
} EkfUpdate2D;

/* Variant: GPS velocity+heading (2D measurement) */
typedef struct {
    double H[2 * 5];
    double R[2 * 2];
    double K[5 * 2];
    double S[2 * 2];
    double y[2];
} EkfUpdateGps2D;

/* Variant: GPS full (4D: x, y, v, heading) */
typedef struct {
    double H[4 * 5];
    double R[4 * 4];
    double K[5 * 4];
    double S[4 * 4];
    double y[4];
} EkfUpdate4D;

/* ── 通用 EKF 更新: z = h(x), H = dh/dx, dim z = m ── */
static void ekf_update_generic(EkfFusion* ekf,
                                const double* y,    /* innovation: z - h(x),  size m */
                                const double* H,    /* jacobian, m×5 row-major */
                                const double* R,    /* noise cov, m×m row-major */
                                int m, int channel) {
    /* 入口门：维度/innovation/R/状态任一非法整帧拒绝，
     * 状态原样保留、update_count 不增（不冒充成功更新） */
    if (m != 2 && m != 4) { ekf_sat_inc(&ekf->rejected_count); return; }
    if (!ekf_state_finite(ekf)) {
        ekf->diverged = 1;
        ekf_sat_inc(&ekf->rejected_count);
        return;
    }
    for (int i = 0; i < m; i++) {
        if (!isfinite(y[i]) || fabs(y[i]) > EKF_POS_MAX) {
            /* 波6双记账：⑮ rejected（非法输入整帧拒绝）+ ⑫ gated/
             * chi2（坏量测进 gated 窗与连续失败计数，持续 NaN
             * 超上限置 diverged，不许靠坏帧把滤波器喂成假健康） */
            ekf_sat_inc(&ekf->rejected_count);
            ekf_sat_inc(&ekf->gated_count);
            ekf_sat_inc(&ekf->gated_since_reset);
            ekf_chi2_fail(ekf, channel);
            return;
        }
    }
    for (int i = 0; i < m * m; i++) {
        if (!isfinite(R[i]) || fabs(R[i]) > EKF_R_MAX) {
            ekf_sat_inc(&ekf->rejected_count);
            return;
        }
    }
    if (m == 2 && !ekf_R_valid_2d(R)) { ekf_sat_inc(&ekf->rejected_count); return; }
    /* R 对称化副本：非对称 R 直接进 S/Joseph 会破坏 P 对称性 */
    double R_sym[16];
    memcpy(R_sym, R, (size_t)(m * m) * sizeof(double));
    for (int i = 0; i < m; i++)
        for (int j = i + 1; j < m; j++) {
            double avg = 0.5 * (R_sym[i*m + j] + R_sym[j*m + i]);
            R_sym[i*m + j] = avg;
            R_sym[j*m + i] = avg;
        }
    R = R_sym;

    /* ── S = H*P*Hᵀ + R ── */
    /* 计算 P*Hᵀ → 5×m, 存在 K 里临时 */
    double PHT[5 * 4]; /* max m=4 */
    memset(PHT, 0, sizeof(PHT));
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < m; j++)
            for (int k = 0; k < 5; k++)
                PHT[i*m + j] += ekf->P[i*5 + k] * H[j*5 + k]; /* H[j*5+k] = H[j][k] */

    double S[4 * 4] = {0};
    for (int i = 0; i < m; i++)
        for (int j = 0; j < m; j++) {
            for (int k = 0; k < 5; k++)
                S[i*m + j] += H[i*5 + k] * PHT[k*m + j];
            S[i*m + j] += R[i*m + j];
        }

    /* ── Sinv = S⁻¹ (小矩阵解析求逆) ── */
    double Sinv[4 * 4] = {0};
    if (m == 1) {
        Sinv[0] = 1.0 / S[0];
    } else if (m == 2) {
        double det = S[0]*S[3] - S[1]*S[2];
        /* 相对阈值：绝对 1e-12 对大尺度 S 形同虚设、对小尺度
         * 合法 S 误杀；det<=0 说明 S 非正定（P 已坏或 R 不定） */
        if (!isfinite(det) || det <= 1e-12 * (S[0] * S[3]) ||
            S[0] <= 0.0 || S[3] <= 0.0) {
            ekf_sat_inc(&ekf->rejected_count);
            return;
        }
        Sinv[0] =  S[3] / det;
        Sinv[1] = -S[1] / det;
        Sinv[2] = -S[2] / det;
        Sinv[3] =  S[0] / det;
    } else if (m == 4) {
        /* 4×4 block inverse via cofactors (for small well-conditioned S) */
        /* 用 Gauss-Jordan 消元 (augmented matrix) */
        double A[4 * 8] = {0};
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j++) A[i*8 + j] = S[i*4 + j];
            A[i*8 + 4 + i] = 1.0;
        }
        for (int col = 0; col < 4; col++) {
            /* partial pivoting: 在 col 列的 [col,4) 行范围内找绝对值最大的主元 */
            int piv_row = col;
            double max_abs = fabs(A[col*8 + col]);
            for (int row = col + 1; row < 4; row++) {
                double a = fabs(A[row*8 + col]);
                if (a > max_abs) { max_abs = a; piv_row = row; }
            }
            if (!(max_abs >= 1e-10) || !isfinite(max_abs)) {
                /* 主元接近 0/非有限，矩阵奇异，整体 abort 本次更新 */
                fprintf(stderr, "ekf_fusion: 4x4 S matrix near-singular at col %d "
                                "(pivot=%.3e), update aborted\n", col, max_abs);
                ekf_sat_inc(&ekf->rejected_count);
                return;
            }
            /* 交换 piv_row 与 col 行（含右侧单位矩阵部分） */
            if (piv_row != col) {
                for (int j = 0; j < 8; j++) {
                    double tmp = A[piv_row*8 + j];
                    A[piv_row*8 + j] = A[col*8 + j];
                    A[col*8 + j] = tmp;
                }
            }
            double piv = A[col*8 + col];
            for (int j = 0; j < 8; j++) A[col*8 + j] /= piv;
            for (int row = 0; row < 4; row++) {
                if (row == col) continue;
                double factor = A[row*8 + col];
                for (int j = 0; j < 8; j++) A[row*8 + j] -= factor * A[col*8 + j];
            }
        }
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                Sinv[i*4 + j] = A[i*8 + 4 + j];
    }

    /* ── χ² innovation gating：计算马氏距离平方 yᵀ·S⁻¹·y ── */
    {
        double md2 = 0.0;
        for (int i = 0; i < m; i++)
            for (int j = 0; j < m; j++)
                /* Sinv 的布局是 stride-m（每个分支各自 packed）：m==1 写
                 * Sinv[0]；m==2 写 Sinv[0..3] 为 2×2；m==4 分支里的
                 * Sinv[i*4+j] 恰好 4==m。故此处必须用 i*m+j。
                 * 注意：不要"看到 :170 是 i*4+j 就跟着改成 i*4+j" ——
                 * 那行在 m==4 分支内，改了会让 m==2 读到零元素。 */
                md2 += y[i] * Sinv[i*m + j] * y[j];
        if (!isfinite(md2) || md2 < -1e-9) {
            /* md2 非有限/显著为负 = S 非正定，拒绝而非穿门：
             * 旧实现 md2=NaN 时 md2>threshold 恒假，NaN 量测
             * 直达 K*y 毒化状态 */
            ekf_sat_inc(&ekf->rejected_count);
            return;
        }
        if (md2 < 0.0) md2 = 0.0;
        double threshold = (m == 1) ? CHI2_THRESHOLD_1DOF :
                          (m == 2) ? CHI2_THRESHOLD_2DOF :
                          (m == 4) ? CHI2_THRESHOLD_4DOF : 5.991;
        /* ── 收敛期免检 ──
         * updates_since_reset < 100（~5s, 20Hz）为初始收敛阶段，跳过 χ² gating。
         * 此时 P 大、innovation 大是正常现象，gating 会阻止滤波器建立正确的
         * 状态估计，导致 EKF 永远无法收敛（见 §7.2.3 的 bug 复盘）。 */
        if (!isfinite(md2) ||
            (ekf->updates_since_reset >= 100 && md2 > threshold)) {
            ekf_chi2_fail(ekf, channel);
            ekf_sat_inc(&ekf->gated_since_reset);
            /* gated_count 与 update_count 分开计：被拒的观测不是一次成功更新。
             * 混在一起会让"所有观测都被拒"在统计上完全不可见 —— 这正是上面
             * 那个维度 bug 能潜伏下来的原因。fusion_node 应把它发布出去。 */
            ekf_sat_inc(&ekf->gated_count);
            /* skip update — 观测与预测不一致，保持预测状态 */
            return;
        }
        ekf_chi2_pass(ekf, channel);  /* 通过检验，只清本通道计数 */
    }

    /* K = PHT * Sinv */
    double K[5 * 4] = {0};
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < m; j++)
            for (int k = 0; k < m; k++)
                K[i*m + j] += PHT[i*m + k] * Sinv[k*m + j];

    /* ── x̂' = x̂ + K*y ── */
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < m; j++)
            ekf->x[i] += K[i*m + j] * y[j];

    /* ── P' = (I - K*H) * P ── */
    /* I - K*H */
    double IKH[5 * 5];
    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < 5; j++) {
            double s = (i == j) ? 1.0 : 0.0;
            for (int k = 0; k < m; k++)
                s -= K[i*m + k] * H[k*5 + j];
            IKH[i*5 + j] = s;
        }
    }

    /* Joseph 形式 P' = IKH*P*IKHᵀ + K*R*Kᵀ：数值上保对称半正定。
     * 旧 (I-KH)P 长跑丢对称、对角可变负，下游把负方差当收敛。 */
    double Pnew[25] = {0};
    double IKH_P[25] = {0};
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 5; j++)
                IKH_P[i*5 + j] += IKH[i*5 + k] * ekf->P[k*5 + j];
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 5; j++)
                Pnew[i*5 + j] += IKH_P[i*5 + k] * IKH[j*5 + k];
    /* K*R*Kᵀ */
    double KR[5 * 4] = {0};
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < m; k++)
            for (int j = 0; j < m; j++)
                KR[i*m + j] += K[i*m + k] * R[k*m + j];
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < m; k++)
            for (int j = 0; j < 5; j++)
                Pnew[i*5 + j] += KR[i*m + k] * K[j*m + k];
    memcpy(ekf->P, Pnew, sizeof(Pnew));
    ekf_symmetrize_P(ekf);

    /* innovation norm */
    double inno_norm = 0;
    for (int i = 0; i < m; i++) inno_norm += y[i] * y[i];
    ekf->last_innovation = sqrt(inno_norm);

    if (ekf_state_finite(ekf)) ekf->x[3] = ekf_wrap_angle(ekf->x[3]);
    ekf_check_diverged(ekf);

    ekf_sat_inc(&ekf->update_count);
    ekf_sat_inc(&ekf->updates_since_reset);
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

/* 过程噪声 Q 按步长重建（init 与变步长 predict 共用一份公式，
 * 不许两处漂移）。dt=0（init 非法路径）时 Q 近零，与旧行为一致。 */
static void ekf_build_Q(EkfFusion* ekf, double dt) {
    memset(ekf->Q, 0, sizeof(ekf->Q));
    /* 加速度噪声通过 dt 影响位置和速度 */
    double dt2 = dt * dt;
    double dt3 = dt2 * dt / 2.0;
    double dt4 = dt2 * dt2 / 4.0;
    /* x 方差来自加速度噪声 */
    ekf->Q[0*5 + 0] = dt4 * DEFAULT_Q_ACCEL_VAR;
    ekf->Q[0*5 + 2] = dt3 * DEFAULT_Q_ACCEL_VAR;
    ekf->Q[2*5 + 0] = dt3 * DEFAULT_Q_ACCEL_VAR;
    ekf->Q[2*5 + 2] = dt2 * DEFAULT_Q_ACCEL_VAR;
    /* y 同上 */
    ekf->Q[1*5 + 1] = dt4 * DEFAULT_Q_ACCEL_VAR;
    ekf->Q[1*5 + 2] = dt3 * DEFAULT_Q_ACCEL_VAR;
    ekf->Q[2*5 + 1] = dt3 * DEFAULT_Q_ACCEL_VAR;
    /* heading 来自 yaw rate 噪声 */
    ekf->Q[3*5 + 3] = dt2 * DEFAULT_Q_YAWRATE_VAR;
    ekf->Q[3*5 + 4] = dt  * DEFAULT_Q_YAWRATE_VAR;
    ekf->Q[4*5 + 3] = dt  * DEFAULT_Q_YAWRATE_VAR;
    ekf->Q[4*5 + 4] =       DEFAULT_Q_YAWRATE_VAR;
}

void ekf_fusion_init(EkfFusion* ekf, double dt, const double x0[EKF_STATE_DIM]) {
    if (!ekf) return;
    memset(ekf, 0, sizeof(*ekf));
    /* dt 非法：dt 置 0 + diverged，predict/update 全拒绝，
     * reset 不修复 dt（须重新 init），不静默按坏 dt 推演 */
    if (!isfinite(dt) || dt <= 0.0 || dt > EKF_DT_MAX) {
        ekf->dt = 0.0;
        ekf->diverged = 1;
        ekf_sat_inc(&ekf->rejected_count);
        dt = 0.0;
    } else {
        ekf->dt = dt;
    }

    /* 初始状态：x0 任一分量非有限/量程外整组回退默认值并
     * diverged 显形，不把 NaN 种子埋进状态等下游发现 */
    int x0_valid = x0 &&
        isfinite(x0[0]) && fabs(x0[0]) <= EKF_POS_MAX &&
        isfinite(x0[1]) && fabs(x0[1]) <= EKF_POS_MAX &&
        isfinite(x0[2]) && fabs(x0[2]) <= EKF_VEL_MAX &&
        isfinite(x0[3]) && fabs(x0[3]) <= EKF_HEADING_MAX &&
        isfinite(x0[4]) && fabs(x0[4]) <= EKF_YAWRATE_MAX;
    if (x0 && !x0_valid) {
        ekf->diverged = 1;
        ekf_sat_inc(&ekf->rejected_count);
    }
    if (x0_valid) {
        memcpy(ekf->x, x0, EKF_STATE_DIM * sizeof(double));
        ekf->x[3] = ekf_wrap_angle(ekf->x[3]);
    } else {
        ekf->x[0] = 0.0;   /* x */
        ekf->x[1] = 0.0;   /* y */
        ekf->x[2] = 5.0;   /* v = 5 m/s */
        ekf->x[3] = 0.0;   /* heading = 0 rad (east) */
        ekf->x[4] = 0.0;   /* yaw_rate = 0 */
    }

    /* 初始协方差 (对角, 大值表示初始不确定性) */
    memset(ekf->P, 0, sizeof(ekf->P));
    ekf->P[0*5 + 0] = INIT_P_POS_VAR;
    ekf->P[1*5 + 1] = INIT_P_POS_VAR;
    ekf->P[2*5 + 2] = INIT_P_VEL_VAR;
    ekf->P[3*5 + 3] = INIT_P_HEAD_VAR;
    ekf->P[4*5 + 4] = INIT_P_YR_VAR;

    ekf_build_Q(ekf, dt);
}

void ekf_fusion_predict(EkfFusion* ekf) {
    if (!ekf) return;
    ekf_fusion_predict_dt(ekf, ekf->dt);
}

void ekf_fusion_predict_dt(EkfFusion* ekf, double dt_s) {
    if (!ekf) return;
    if (ekf->dt <= 0.0 || !isfinite(dt_s) || dt_s <= 0.0 ||
        dt_s > EKF_DT_MAX || !ekf_state_finite(ekf)) {
        /* dt 非法或状态已毒化：拒绝推演、保留现场等 reset/init，
         * 不把 NaN 扩散进 P 后假装 predict 成功。init dt 非法的
         * 实例（ekf->dt==0）不许靠变步长入口复活。 */
        ekf->diverged = 1;
        ekf_sat_inc(&ekf->rejected_count);
        return;
    }
    double  v     = ekf->x[2];
    double  psi   = ekf->x[3];
    double  yr    = ekf->x[4];
    double  dt    = dt_s;
    /* Q 随实际步长重建：合并帧一步推 0.15s 时过程噪声须按
     * 0.15s 计，按名义 0.05s 计会让 P 过小、χ² 门误拒真量测 */
    ekf_build_Q(ekf, dt);

    /* ── 运动学预测 ── */
    double x_pred[5];
    x_pred[0] = ekf->x[0] + v * cos(psi) * dt;
    x_pred[1] = ekf->x[1] + v * sin(psi) * dt;
    x_pred[2] = v;                        /* v 恒定 (加速度通过 Q 注入) */
    if (fabs(v) < 0.25) {
        /* 静止约束：非完整约束车辆驻停时不会自发偏航，防止 LiDAR 位置噪声通过
         * 残余协方差耦合在驻车/等红灯期间累积虚假 yaw_rate 导致航向持续漂移。 */
        x_pred[3] = psi;
        x_pred[4] = 0.0;
    } else {
        x_pred[3] = psi + yr * dt;
        x_pred[4] = yr;                   /* yaw_rate 恒定 */
    }

    /* Jacobian F = ∂f/∂x */
    double F[25];
    compute_jacobian_F(F, ekf->x, dt);

    /* ── P' = F·P·Fᵀ + Q ── */
    /* P_temp = F * P */
    double FP[25] = {0};
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 5; j++)
                FP[i*5 + j] += F[i*5 + k] * ekf->P[k*5 + j];

    /* P_new = FP * Fᵀ + Q */
    memset(ekf->P, 0, sizeof(ekf->P));
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 5; j++)
                ekf->P[i*5 + j] += FP[i*5 + k] * F[j*5 + k]; /* F[j*5+k] = Fᵀ[k][j] */

    for (int i = 0; i < 25; i++) ekf->P[i] += ekf->Q[i];
    ekf_symmetrize_P(ekf);

    /* ── 更新状态 ── */
    memcpy(ekf->x, x_pred, sizeof(x_pred));
    ekf->predict_count++;

    /* 航向归一化到 [-π, π]（fmod，inf/大角度不死循环） */
    if (isfinite(ekf->x[3])) ekf->x[3] = ekf_wrap_angle(ekf->x[3]);
    /* predict-only 发散显形：trace 爆炸/状态出域置 diverged，
     * 与 update 路径同口径（旧实现只 update 查 trace） */
    ekf_check_diverged(ekf);
}

/* 波6：坏量测双记账单源（⑮ rejected + ⑫ gated/chi2，见
 * ekf_update_generic 入口注释）。dt 非法是配置病，只记 rejected，
 * 不进 gated 窗冒充量测不一致。 */
static void ekf_reject_bad_measurement(EkfFusion* ekf, int channel) {
    ekf_sat_inc(&ekf->rejected_count);
    ekf_sat_inc(&ekf->gated_count);
    ekf_sat_inc(&ekf->gated_since_reset);
    ekf_chi2_fail(ekf, channel);
}

void ekf_fusion_update_lidar(EkfFusion* ekf,
                              double z_x, double z_y,
                              const double R[4]) {
    if (!ekf) return;
    if (ekf->dt <= 0.0) { ekf_sat_inc(&ekf->rejected_count); return; }
    if (!isfinite(z_x) || !isfinite(z_y) ||
        fabs(z_x) > EKF_POS_MAX || fabs(z_y) > EKF_POS_MAX) {
        ekf_reject_bad_measurement(ekf, EKF_CH_POS);
        return;
    }
    /* h(x) = [x, y]ᵀ → H = [[1,0,0,0,0], [0,1,0,0,0]] */
    double H[2 * 5] = {
        1, 0, 0, 0, 0,
        0, 1, 0, 0, 0,
    };

    double y[2] = {
        z_x - ekf->x[0],
        z_y - ekf->x[1],
    };

    double R_local[4];
    if (R) {
        memcpy(R_local, R, sizeof(R_local));
    } else {
        R_local[0] = DEFAULT_R_LIDAR_VAR;  R_local[1] = 0;
        R_local[2] = 0;                     R_local[3] = DEFAULT_R_LIDAR_VAR;
    }

    ekf_update_generic(ekf, y, H, R_local, 2, EKF_CH_POS);
}

void ekf_fusion_update_gps(EkfFusion* ekf,
                            double z_v, double z_heading,
                            const double R[4]) {
    if (!ekf) return;
    if (ekf->dt <= 0.0) { ekf_sat_inc(&ekf->rejected_count); return; }
    if (!isfinite(z_v) || fabs(z_v) > EKF_VEL_MAX ||
        !isfinite(z_heading) || fabs(z_heading) > EKF_HEADING_MAX) {
        ekf_reject_bad_measurement(ekf, EKF_CH_GPS);
        return;
    }
    /* h(x) = [v, heading]ᵀ → H = [[0,0,1,0,0], [0,0,0,1,0]] */
    double H[2 * 5] = {
        0, 0, 1, 0, 0,
        0, 0, 0, 1, 0,
    };

    double head_err = ekf_wrap_angle(z_heading - ekf->x[3]);
    double y[2] = {
        z_v - ekf->x[2],
        head_err,
    };

    double R_local[4];
    if (R) {
        memcpy(R_local, R, sizeof(R_local));
    } else {
        R_local[0] = DEFAULT_R_GPS_V_VAR;  R_local[1] = 0;
        R_local[2] = 0;                     R_local[3] = DEFAULT_R_GPS_H_VAR;
    }

    ekf_update_generic(ekf, y, H, R_local, 2, EKF_CH_GPS);
}

void ekf_fusion_update_gps_full(EkfFusion* ekf,
                                 double z_x, double z_y,
                                 double z_v, double z_heading) {
    if (!ekf) return;
    if (ekf->dt <= 0.0) { ekf_sat_inc(&ekf->rejected_count); return; }
    if (!isfinite(z_x) || !isfinite(z_y) ||
        fabs(z_x) > EKF_POS_MAX || fabs(z_y) > EKF_POS_MAX ||
        !isfinite(z_v) || fabs(z_v) > EKF_VEL_MAX ||
        !isfinite(z_heading) || fabs(z_heading) > EKF_HEADING_MAX) {
        ekf_reject_bad_measurement(ekf, EKF_CH_POS);
        return;
    }
    /* h(x) = [x, y, v, heading]ᵀ → H = 4×5 */
    double H[4 * 5] = {
        1, 0, 0, 0, 0,
        0, 1, 0, 0, 0,
        0, 0, 1, 0, 0,
        0, 0, 0, 1, 0,
    };

    double head_err = ekf_wrap_angle(z_heading - ekf->x[3]);

    double y[4] = {
        z_x - ekf->x[0],
        z_y - ekf->x[1],
        z_v - ekf->x[2],
        head_err,
    };

    double R[16] = {
        DEFAULT_R_GPS_POS_VAR, 0, 0, 0,
        0, DEFAULT_R_GPS_POS_VAR, 0, 0,
        0, 0, DEFAULT_R_GPS_V_VAR,  0,
        0, 0, 0, DEFAULT_R_GPS_H_VAR,
    };

    ekf_update_generic(ekf, y, H, R, 4, EKF_CH_POS);
}

void ekf_fusion_get_state(const EkfFusion* ekf,
                           double* x, double* y,
                           double* v, double* heading,
                           double* yaw_rate) {
    if (!ekf) return;
    if (x)        *x        = ekf->x[0];
    if (y)        *y        = ekf->x[1];
    if (v)        *v        = ekf->x[2];
    if (heading)  *heading  = ekf->x[3];
    if (yaw_rate) *yaw_rate = ekf->x[4];
}

void ekf_fusion_get_covariance_diag(const EkfFusion* ekf, double diag[EKF_STATE_DIM]) {
    if (!ekf || !diag) return;
    for (int i = 0; i < EKF_STATE_DIM; i++)
        diag[i] = ekf->P[i*5 + i];
}

void ekf_fusion_reset(EkfFusion* ekf, double seed_x, double seed_y) {
    /* 保存速度 (x[2]) 和航向 (x[3])；位置锚定到调用方传入的量测种子而非归零。
     * 归零 + 重初始化协方差(σ=10m)会让下一个真测量（如 lidar 自车真值，可能
     * 已前进数百米）变成大 outlier 被 χ² 门拒绝 → 滤波器永远无法重新收敛，
     * 反复发散→重置→死循环（2026-07-31 实测：EKF trace=325 每秒重发，fusion
     * 位置卡在 x≈0 而真车在 x≈530，下游 tracker/safety 障碍坐标全乱 → 假刹车）。 */
    if (!ekf) return;
    if (!isfinite(seed_x) || !isfinite(seed_y) ||
        fabs(seed_x) > EKF_POS_MAX || fabs(seed_y) > EKF_POS_MAX) {
        /* 坏种子不锚定：保留现场 + diverged，等下一个好种子，
         * 不把 NaN 写进状态冒充已恢复 */
        ekf->diverged = 1;
        ekf_sat_inc(&ekf->rejected_count);
        return;
    }
    double saved_v = ekf->x[2];
    double saved_h = ekf->x[3];
    memset(ekf->x, 0, sizeof(ekf->x));
    ekf->x[0] = seed_x;
    ekf->x[1] = seed_y;
    ekf->x[2] = (isfinite(saved_v) && saved_v > 0.0 && saved_v < 100.0)
                ? saved_v : 5.0;
    ekf->x[3] = (isfinite(saved_h) && fabs(saved_h) <= EKF_HEADING_MAX)
                ? ekf_wrap_angle(saved_h) : 0.0;

    memset(ekf->P, 0, sizeof(ekf->P));
    ekf->P[0*5 + 0] = INIT_P_POS_VAR;
    ekf->P[1*5 + 1] = INIT_P_POS_VAR;
    ekf->P[2*5 + 2] = INIT_P_VEL_VAR;
    ekf->P[3*5 + 3] = INIT_P_HEAD_VAR;
    ekf->P[4*5 + 4] = INIT_P_YR_VAR;
    /* dt 非法时 reset 不清 diverged：病根在配置不在状态。
     * （坏 seed 已在上方 early-return 保持 diverged，⑫ seed_ok
     * 口径在此恒真，不再单设变量。） */
    ekf->diverged = (ekf->dt <= 0.0) ? 1 : 0;
    /* 恢复收敛期免检：只清本轮计数。update_count/gated_count
     * 累计诊断不清——旧实现清 update_count 恢复免检，却让
     * fusion gated_ratio 分母随之重置、历史 gated 制造假
     * critical 窗（reset 本是恢复动作）。 */
    ekf->updates_since_reset = 0;
    ekf->gated_since_reset = 0;
    ekf->last_innovation = 0.0;

    /* χ² 连续失败计数也一并复位，让滤波器从干净的 slate 重启。
     * gated_count 是累计诊断量，不复位 —— 它记录整个生命周期里被拒的
     * 观测总数，复位会掩盖 reset 前的拒绝历史。 */
    ekf->chi2_fail_count = 0;
    ekf->chi2_fail_pos_count = 0;
    ekf->chi2_fail_gps_count = 0;
}
