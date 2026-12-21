/**
 * ekf_fusion.h — Extended Kalman Filter for Multi-Sensor Fusion
 *
 * State vector (5D): [x, y, v, heading, yaw_rate]
 *   x, y      — world-frame position (m)
 *   v         — longitudinal velocity (m/s)
 *   heading   — yaw angle (rad, 0=east, CCW positive)
 *   yaw_rate  — turn rate (rad/s)
 *
 * Prediction:  bicycle kinematic model (constant steer & velocity)
 *   x'      = x  + v * cos(heading) * dt
 *   y'      = y  + v * sin(heading) * dt
 *   v'      = v  + a * dt  (a from process noise)
 *   ψ'      = ψ  + yaw_rate * dt
 *   ψ̇'      = ψ̇  (nearly constant turn rate)
 *
 * Updates (partial, sensor-dependent):
 *   LiDAR position:  z = [x_obj - x_ego,  y_obj - y_ego]  →  ego position
 *   GPS:             z = [lat→x, lon→y, v, heading]
 *
 * All matrix ops are hardcoded for 5x5 (or smaller) — no external deps.
 *
 * Usage:
 *   EkfFusion ekf;
 *   ekf_fusion_init(&ekf, dt);
 *   ekf_fusion_predict(&ekf);                        // dead-reckoning step
 *   ekf_fusion_update_lidar(&ekf, lx, ly);           // LiDAR position fix
 *   ekf_fusion_update_gps(&ekf, gx, gy, gv, gh);     // GPS fix
 *   ekf_fusion_get_state(&ekf, &x, &y, &v, &heading); // read fused state
 *
 * Reference:
 *   Thrun, Burgard, Fox. "Probabilistic Robotics". Ch.3, Ch.7.
 */

#ifndef EKF_FUSION_H
#define EKF_FUSION_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── EKF 状态维度 ──────────────────────────────────────────── */
#define EKF_STATE_DIM  5   /* [x, y, v, heading, yaw_rate] */

/* ── EKF 实例 ───────────────────────────────────────────────── */
typedef struct {
    /* 状态均值 */
    double x[EKF_STATE_DIM];

    /* 协方差矩阵 (5×5, row-major) */
    double P[EKF_STATE_DIM * EKF_STATE_DIM];

    /* 过程噪声协方差 Q (5×5) */
    double Q[EKF_STATE_DIM * EKF_STATE_DIM];

    /* 时间步长 (s) */
    double dt;

    /* 诊断 */
    int    predict_count;
    int    update_count;     /* 累计成功更新数（生命周期诊断，reset 不清） */
    double last_innovation;  /* 最后一次更新的新息范数 */
    int    diverged;         /* 协方差是否发散 */

    /* χ² innovation gating (ALGORITHM_REFACTOR_PLAN §6) */
    int    chi2_fail_count;  /* 连续 χ² 检验失败次数（两通道未清零者之和，
                              * 诊断口径；发散判定看下面分通道计数） */
    /* 分通道连续 χ² 失败计数（2026-12-22 p2p 卡死实锤）：
     * 位置通道（lidar/pose/gps_full）与 GPS 速度/航向通道交替更新时，
     * 单一全局计数会被另一通道的成功更新清零——位置量测被门锁死
     * （gated 占比 ~96%、持续数分钟）却永远攒不满连续失败上限、
     * 永不 diverged、永不重锚，EKF 纯航位推算漂移 → 定位 L2 →
     * MRM 爬行/碰撞锁死。发散判定必须分通道：任一通道连续失败
     * 超上限即 diverged，由 fusion 层重锚恢复（显式，非静默）。 */
    int    chi2_fail_pos_count;  /* 位置通道连续 χ² 失败 */
    int    chi2_fail_gps_count;  /* GPS 速度/航向通道连续 χ² 失败 */
    int    gated_count;      /* 累计被 χ² 拒绝的观测数。与 update_count 分开计：
                              * 混在一起会让"所有观测都被拒"在统计上不可见。 */
    int    rejected_count;   /* 累计被入口门拒绝的非法输入数（非有限/量程外
                              * 量测、非法 R/dt/x0/seed、毒化状态下 predict）。
                              * 被拒时状态原样保留、update_count 不增。 */
    int    updates_since_reset; /* 本轮（init/reset 后）成功更新数：收敛期
                              * χ² 免检只看它。update_count 是累计诊断、
                              * reset 不清——旧实现一字段三用（免检+诊断
                              * +gated_ratio 分母），reset 清零后历史
                              * gated 使 gated_ratio 假 critical。 */
    int    gated_since_reset;   /* 本轮被 χ² 拒绝数：gated_ratio 须用
                              * gated_since_reset/(updates_since_reset+
                              * gated_since_reset) 分账，gated_count
                              * 累计值只作生命周期诊断。 */
} EkfFusion;

/* ── API ────────────────────────────────────────────────────── */

/**
 * 初始化 EKF 融合器。
 * @param ekf     实例（NULL 安全 no-op）
 * @param dt      预测步长 (s)，建议 0.05 (20Hz)；须有限且 ∈(0,1]，
 *                非法时 dt=0+diverged，predict/update 全拒绝，
 *                reset 不修复，须重新 init
 * @param x0      初始状态 [x, y, v, heading, yaw_rate], 或 NULL 用默认值；
 *                任一分量非有限/量程外整组回退默认值 + diverged
 */
void ekf_fusion_init(EkfFusion* ekf, double dt, const double x0[EKF_STATE_DIM]);

/**
 * 预测步: 运动学模型向前推进一步。
 * 每次传感器更新前调用一次。dt 非法/状态非有限时拒绝推演
 * （diverged + rejected_count++），不扩散 NaN。
 */
void ekf_fusion_predict(EkfFusion* ekf);

/**
 * 变步长预测步: 按实际流逝时间 dt_s 推进一步，Q 随 dt_s 重建。
 *
 * 为什么需要：传感器周期只是名义值（usleep+处理+调度抖动），
 * 负载下多帧合并成一帧被消费时，固定 dt 只推一步、真值已走
 * 数步，innovation 系统性偏大 → χ² 连拒 → diverged 重置
 * （2026-12-20 l3 场景偶发 loc_diverged 实锤）。调用方应传
 * 相邻量测消息时间戳差（同源时钟），钳制到合理窗后再调用。
 *
 * dt_s 须有限且 ∈(0,1]，否则整步拒绝（diverged +
 * rejected_count++，状态原样保留）；init 时 dt 非法的实例
 * （ekf->dt==0）不许靠本函数复活，须重新 init。
 */
void ekf_fusion_predict_dt(EkfFusion* ekf, double dt_s);

/**
 * LiDAR 位置更新 — 观测自车相对于参考物的位置。
 * @param z_x  观测的 x 位置 (m)
 * @param z_y  观测的 y 位置 (m)
 * @param R    测量噪声协方差 (2×2, row-major) [var_x, 0, 0, var_y], 或 NULL 用默认
 */
void ekf_fusion_update_lidar(EkfFusion* ekf, double z_x, double z_y,
                              const double R[4]);

/**
 * GPS 速度+航向更新 — 观测速度和航向角。
 * @param z_v       观测速度 (m/s)
 * @param z_heading 观测航向 (rad)
 * @param R         测量噪声协方差 (2×2), 或 NULL 用默认
 *
 * 注意: GPS 位置 (lat/lon) 需要在外部先转换为局部坐标再调用 update_lidar。
 */
void ekf_fusion_update_gps(EkfFusion* ekf, double z_v, double z_heading,
                            const double R[4]);

/**
 * 全 GPS 更新 (位置+速度+航向) — 4维观测。
 * @param z_x,z_y   观测位置 (局部坐标, m)
 * @param z_v       观测速度 (m/s)
 * @param z_heading 观测航向 (rad)
 */
void ekf_fusion_update_gps_full(EkfFusion* ekf,
                                 double z_x, double z_y,
                                 double z_v, double z_heading);

/**
 * 读取融合后的状态。
 * 任意参数可传 NULL。
 */
void ekf_fusion_get_state(const EkfFusion* ekf,
                           double* x, double* y,
                           double* v, double* heading,
                           double* yaw_rate);

/**
 * 获取协方差对角线 (不确定性)。
 */
void ekf_fusion_get_covariance_diag(const EkfFusion* ekf, double diag[EKF_STATE_DIM]);

/**
 * 重置 EKF（协方差恢复到初始值；位置锚定到调用方提供的量测种子，不归零）。
 * @param seed_x, seed_y  位置种子——应传最近一次可用的位置量测（如 lidar 自车
 *                        真值 / SLAM Pose2D）。归零会导致 χ² 门拒绝后续真测量、
 *                        EKF 永远无法重新收敛（2026-07-31 断流修复后暴露的死循环）。
 */
void ekf_fusion_reset(EkfFusion* ekf, double seed_x, double seed_y);

#ifdef __cplusplus
}
#endif

#endif /* EKF_FUSION_H */
