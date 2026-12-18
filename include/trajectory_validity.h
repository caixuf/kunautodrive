#pragma once

#include <cmath>

namespace flowengine {

/**
 * 轨迹发布边界有限性门。planning 与单测共用。
 *
 * 轨迹点全部 float 字段（x/y/s/l/heading/kappa/v/a/jerk/z/grade，
 * 见 msg/planning.msg TrajectoryPoint）任一非有限，整条轨迹不得
 * 标 valid=1 下发。旧门只挂在 Frenet 路径（n_wp>1）且只查
 * x/y/v/kappa/heading：掉头/泊车路径 n_wp=0 整门跳过，含 NaN
 * 的轨迹照样 valid=1，正是假成功换个入口。有限性与机动类型
 * 无关，必须在 publish 边界无条件执行；kappa/a_lat/v 范围检查
 * 与机动相关（掉头/泊车倒车 v 为负），仍留在 Frenet 作用域。
 *
 * n<=0（空轨迹）返回 false：没有点的轨迹标 valid 是假成功，
 * control 应走 park 兜底。first_bad 非空时回填首个坏点下标
 * （空轨迹回填 -1），供日志定位。
 *
 * Point 为鸭子类型：须有上述 float 字段（生成代码 TrajectoryPoint
 * 与单测本地结构体共用一份实现，不复制字段清单）。
 */
template <typename Point>
inline bool trajectory_points_finite(const Point* points, int n,
                                     int* first_bad = nullptr) {
    if (first_bad) *first_bad = -1;
    if (!points || n <= 0) return false;
    for (int i = 0; i < n; ++i) {
        const Point& p = points[i];
        if (!std::isfinite((double)p.x) || !std::isfinite((double)p.y) ||
            !std::isfinite((double)p.s) || !std::isfinite((double)p.l) ||
            !std::isfinite((double)p.heading) ||
            !std::isfinite((double)p.kappa) || !std::isfinite((double)p.v) ||
            !std::isfinite((double)p.a) || !std::isfinite((double)p.jerk) ||
            !std::isfinite((double)p.z) || !std::isfinite((double)p.grade)) {
            if (first_bad) *first_bad = i;
            return false;
        }
    }
    return true;
}

}  // namespace flowengine
