#pragma once

#include <cmath>

namespace flowengine {

/** 航向差绝对值，归一化到 [0, π]。route 桥接与单测共用。 */
inline double heading_delta_abs(double a, double b) {
    constexpr double kPi = 3.14159265358979323846;
    double d = a - b;
    while (d > kPi) d -= 2.0 * kPi;
    while (d < -kPi) d += 2.0 * kPi;
    return std::fabs(d);
}

/**
 * 匝道停在主路端点旁的加速车道上：横向分开、航向接近、沿路方向仍在端点附近。
 * 这种接口不生成横切主路的虚拟桥。
 */
inline bool beside_accel_join(double gap_m, double heading_delta_rad, double along_m) {
    /* Must be predominantly lateral. A 6-24m longitudinal gap (missing OSM
     * link / ramp stopping short of the mainline) is a bridge case: treating
     * it as "beside" skips the fillet and makes align_ref_path_step translate
     * the whole far side by the longitudinal jump. */
    if (gap_m <= 6.0 || gap_m >= 24.0 || heading_delta_rad >= 0.55) return false;
    if (std::fabs(along_m) > 0.5 * gap_m) return false;
    return std::fabs(along_m) < 35.0;
}

/**
 * 消除 beside_accel_join 接口在 road/ref_path 中产生的横向台阶跳变，
 * 避免 Catmull-Rom / Frenet 拟合在接口前生成虚假大曲率尖峰。
 *
 * 根据自车当前位置所在侧平移另一侧折线，消除平行 beside-join 的横向
 * 台阶。仅处理道路/匝道级别的接口（gap > 9m）；泊车位到车道 ~6.5m 的
 * 横向跳变不是道路接口，若按接口平移会把整条返程路线横移一个车位
 * 宽度（实测 office park-out 后西行路线整体南移 6.5m，卡在高架边缘）。
 */
inline bool align_ref_path_step(double* x, double* y, int n,
                                double ego_x, double ego_y,
                                bool taper_far_side = false,
                                bool force_far_side = false,
                                double* out_shift_d = nullptr) {
    if (out_shift_d) {
        for (int i = 0; i < n; ++i) out_shift_d[i] = 0.0;
    }
    if (!x || !y || n < 4) return false;
    int jump_k = -1;
    /* k 从 0 扫到最后一条边：参考路径是「从自车当前 route_s 向前采样」，
     * 接缝会随车前进从中间一路滑到 index 0↔1；旧循环从 k=1 开始且要求
     * k+2<n，车一到缝前就检测不到 jump → align 静默失效 → 原始 12m
     * 台阶重新出现，规划/行为在接缝处左右摇摆。首/尾边缺一侧邻段时
     * 只做另一侧（或免检）连续性判定。 */
    for (int k = 0; k + 1 < n; ++k) {
        const double dx = x[k + 1] - x[k];
        const double dy = y[k + 1] - y[k];
        const double gap = std::hypot(dx, dy);
        /* Only road/ramp beside-joins (≈12m lane-group offset). A parking
         * slot-to-aisle hop is ~6.5m; treating that as a join shifts the
         * entire return route sideways (observed: office park-out shifted
         * the westbound route 6.5m south, ego wedged at the viaduct edge). */
        if (gap <= 9.0 || gap >= 24.0) continue;
        bool have_before = false, have_after = false;
        double h0 = 0.0, h1 = 0.0;
        if (k >= 1) {
            h0 = std::atan2(y[k] - y[k - 1], x[k] - x[k - 1]);
            have_before = true;
        }
        if (k + 2 < n) {
            h1 = std::atan2(y[k + 2] - y[k + 1], x[k + 2] - x[k + 1]);
            have_after = true;
        }
        const bool smooth = (!have_before || !have_after) ||
                            heading_delta_abs(h0, h1) < 0.55;
        if (smooth) {
            jump_k = k;
            break;
        }
    }
    if (jump_k < 0) return false;

    /* jump_k==0 时没有前一段：旧代码无条件读 x[-1]（UB，现有单测
     * x6 用例正走此路径靠运气过）。此时 shift_far 恒为真、along
     * 不参与判侧，用跳变段本身方向占位即可，绝不越界读。 */
    const double tx = (jump_k >= 1) ? (x[jump_k] - x[jump_k - 1])
                                    : (x[jump_k + 1] - x[jump_k]);
    const double ty = (jump_k >= 1) ? (y[jump_k] - y[jump_k - 1])
                                    : (y[jump_k + 1] - y[jump_k]);
    const double along = (ego_x - x[jump_k]) * tx + (ego_y - y[jump_k]) * ty;

    const double shift_x = x[jump_k + 1] - x[jump_k];
    const double shift_y = y[jump_k + 1] - y[jump_k];
    /* 接缝在 index 0↔1 时点 0 就是本车前方采样起点，ego 通常略在其后/前；
     * 用 along 符号判侧会把「刚过头一点」误判成已在接缝之后而平移近侧
     * （近侧只剩 index0 一个点 → 参考线拱起 12m）。jump_k==0 恒按远侧
     * （未来路段）对齐。 */
    const bool shift_far = force_far_side || jump_k == 0 || along <= 0.0;
    if (shift_far) {
        for (int i = jump_k + 1; i < n; ++i) {
            x[i] -= shift_x;
            y[i] -= shift_y;
        }
        /* Return leg: the raw route jumps from the ramp lane to the viaduct
         * westbound lane. Aligning the far side keeps the path continuous at
         * the join, but staying on the entry carriageway is wrong-way. Blend
         * back to the true far-side lane over the next ~40m so the ego merges
         * across instead of taking a 12m step (which it cannot track at
         * speed and ends in an off-rails U-turn). */
        if (taper_far_side && !force_far_side) {
            constexpr int kTaperPoints = 8;
            for (int t = 1; t <= kTaperPoints && jump_k + 1 + t < n; ++t) {
                const double w = static_cast<double>(t) / static_cast<double>(kTaperPoints);
                x[jump_k + 1 + t] += shift_x * w;
                y[jump_k + 1 + t] += shift_y * w;
            }
        }
    } else {
        for (int i = 0; i <= jump_k; ++i) {
            x[i] += shift_x;
            y[i] += shift_y;
        }
    }
    /* 记录每个点经历的平移在所在点参考线**左法向**上的分量（d 坐标）。
     * 平移后该点不再是原路段参考中心线，但 lane_topology 仍按原路段下发；
     * planning 计算车道中心时须用 `lane_center_d - shift_d` 把偏移折回
     * 平移后的坐标系，否则会把 8 车道中心误当车道 7 中心再叠一次 -12.25。 */
    if (out_shift_d) {
        const bool far_shifted = shift_far;
        for (int i = 0; i < n; ++i) {
            double dx = 0.0, dy = 0.0;
            if (far_shifted) {
                if (i > jump_k) {
                    double scale = 1.0;
                    if (taper_far_side && !force_far_side) {
                        const int t = i - (jump_k + 1);
                        scale = (t >= 1 && t <= 8) ? (1.0 - (double)t / 8.0) : (t == 0 ? 1.0 : 0.0);
                    }
                    dx = -shift_x * scale;
                    dy = -shift_y * scale;
                }
            } else if (i <= jump_k) {
                dx = shift_x;
                dy = shift_y;
            }
            if (dx == 0.0 && dy == 0.0) continue;
            const int ip = (i > 0) ? i - 1 : i;
            const int in = (i + 1 < n) ? i + 1 : i;
            double tx = x[in] - x[ip], ty = y[in] - y[ip];
            if (tx == 0.0 && ty == 0.0) { tx = 1.0; }
            const double len = std::sqrt(tx * tx + ty * ty);
            if (len < 1e-9) continue;
            const double nx = -ty / len, ny = tx / len;
            out_shift_d[i] = dx * nx + dy * ny;
        }
    }
    return true;
}

}  // namespace flowengine
