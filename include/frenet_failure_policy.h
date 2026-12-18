#pragma once

#include <cmath>

namespace flowengine {

/**
 * Frenet 规划失败语义（planning 与单测共用）。
 *
 * 旧口径：frenet_plan 返回 <3 点时生成「保持当前横向、全速
 * command_speed 直行 50m」兜底轨迹，日志一生只打一次，轨迹
 * valid=1、health 恒 0——求解失败（参考线未设/障碍封死全部
 * 候选/输出非有限）与规划成功在出口不可区分，是假成功面：
 * 障碍封死时恰恰全速直行。
 *
 * 第一刀语义：
 * - 失败帧是降级帧：横向保持当前偏移（不发起/不继续 quintic
 *   变道剖面、不归零车道保持剖面），纵向目标速度被本策略
 *   封顶——以失败起始速度为锚、按舒适减速度线性衰减到 0，
 *   持续失败即受控停车（MRM 形态），而不是全速直行。
 * - 封顶只压 command_speed（ST 图速度目标），不抬高：行为层
 *   已要求更慢（跟车/红灯）时取更慢者。
 * - 恢复（任一帧规划成功）即解除封顶并清零连续计数；失败
 *   总数/连续数/降级标志进 planning/debug，health 在降级期
 *   返回 -1，日志首帧+周期重复，不再一生一次。
 *
 * 输入不可信（NaN/Inf/负值）一律按 0 处理：起始速度未知时
 * 封顶 0（停车），command 未知时不给速度。elapsed 为 sim
 * 时钟域失败持续秒数；sim 冻结时 elapsed 不增长，封顶停在
 * 起始速度（不加速），与车辆运动同域。
 */
inline constexpr double kFrenetFallbackDecelMps2 = 2.5;

inline double frenet_fallback_speed_cap(double failure_start_speed_mps,
                                        double elapsed_s,
                                        double command_speed_mps) {
    double start = std::isfinite(failure_start_speed_mps) &&
                           failure_start_speed_mps > 0.0
                       ? failure_start_speed_mps
                       : 0.0;
    double elapsed = std::isfinite(elapsed_s) && elapsed_s > 0.0
                         ? elapsed_s
                         : 0.0;
    double command = std::isfinite(command_speed_mps) &&
                             command_speed_mps > 0.0
                         ? command_speed_mps
                         : 0.0;
    double cap = start - kFrenetFallbackDecelMps2 * elapsed;
    if (cap < 0.0) cap = 0.0;
    return cap < command ? cap : command;
}

/* Frenet 输出点有限性：bridge 只在 x_path NaN 处截断，s/d/speed
 * 本身非有限时旧口径照样进轨迹构建（靠发布边界有限性门判
 * invalid，但那时已无降级轨迹、control 走 park）。规划层先验：
 * 任一输出非有限整帧按规划失败走降级语义。 */
inline bool frenet_outputs_finite(const double* s, const double* d,
                                  const double* speed, int n) {
    if (!s || !d || !speed || n < 3) return false;
    for (int i = 0; i < n; ++i) {
        if (!std::isfinite(s[i]) || !std::isfinite(d[i]) ||
            !std::isfinite(speed[i]))
            return false;
    }
    return true;
}

}  // namespace flowengine
