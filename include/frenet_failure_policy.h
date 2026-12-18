#pragma once

#include <cmath>
#include <cstdint>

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
 * - 恢复须迟滞（R4）：任一帧成功不清锚。失败率 90% 但每
 *   约 1s 成功一帧时，旧口径封顶每轮从当前速度重锚、可
 *   长期近起始速度行驶，health 同步闪烁。现要求连续
 *   kFrenetRecoverySuccessFrames 帧成功且跨度 >=
 *   kFrenetRecoveryMinSpanS 才解除；观察期内仍降级、仍压
 *   封顶（锚点不重置，封顶继续衰减），观察期内再失败只
 *   清恢复计数。失败总数/连续数/恢复计数/降级标志进
 *   planning/debug，health 在降级期返回 -1，日志首帧+周期
 *   重复，不再一生一次。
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

inline constexpr uint32_t kFrenetRecoverySuccessFrames = 25; /* 20Hz≈1.25s */
inline constexpr double kFrenetRecoveryMinSpanS = 1.0;

/**
 * Frenet 失败/恢复状态机（planning 与单测共用）。
 *
 * 锚点（失败起始 sim 时刻+速度）在进入降级时打一次，恢复
 * 观察期内不重置：间歇失败（高失败率夹单帧成功）的封顶
 * 沿原锚点持续衰减到 0，不因偶发成功回到起始速度。
 * on_failure 返回本帧封顶；on_success 在仍降级（观察期）
 * 时返回当前封顶（调用方继续压 command_speed），完成恢复
 * 或本就不降级时返回 -1（不压）。切非 Frenet 模式（泊车/
 * 掉头）由调用方 clear()：替代规划器在工作，不让降级标志
 * 跨模式残留恒 -1；回 Frenet 再失败重新打锚。
 */
struct FrenetFailureTracker {
    uint32_t consecutive_failures{0};
    uint64_t total_failures{0};
    uint32_t recovery_successes{0};
    uint64_t anchor_us{0};
    double anchor_speed_mps{0.0};
    uint64_t recovery_start_us{0};
    bool degraded{false};
    double cap_mps{-1.0}; /* -1=本帧未降级/未封顶 */

    double on_failure(uint64_t now_us, double ego_v_mps,
                      double command_speed_mps) {
        if (!degraded) {
            degraded = true;
            anchor_us = now_us;
            anchor_speed_mps = ego_v_mps;
            consecutive_failures = 0;
        }
        recovery_successes = 0;
        consecutive_failures++;
        total_failures++;
        cap_mps = frenet_fallback_speed_cap(
            anchor_speed_mps, elapsed_s(now_us), command_speed_mps);
        return cap_mps;
    }

    /* 返回 >=0 表示仍降级、本帧须压到该封顶；-1 表示已恢复
     * 或未降级。just_recovered 非空时报告本帧是否完成恢复
     * （供日志），consecutive_failures 在恢复完成时才清零。 */
    double on_success(uint64_t now_us, double command_speed_mps,
                      bool* just_recovered = nullptr) {
        if (just_recovered) *just_recovered = false;
        if (!degraded) {
            cap_mps = -1.0;
            return -1.0;
        }
        if (recovery_successes == 0) recovery_start_us = now_us;
        recovery_successes++;
        const double span_s = now_us >= recovery_start_us
            ? (double)(now_us - recovery_start_us) / 1e6 : 0.0;
        if (recovery_successes >= kFrenetRecoverySuccessFrames &&
            span_s >= kFrenetRecoveryMinSpanS) {
            degraded = false;
            consecutive_failures = 0;
            recovery_successes = 0;
            cap_mps = -1.0;
            if (just_recovered) *just_recovered = true;
            return -1.0;
        }
        cap_mps = frenet_fallback_speed_cap(
            anchor_speed_mps, elapsed_s(now_us), command_speed_mps);
        return cap_mps;
    }

    void clear() {
        degraded = false;
        consecutive_failures = 0;
        recovery_successes = 0;
        cap_mps = -1.0;
    }

    double elapsed_s(uint64_t now_us) const {
        return now_us >= anchor_us
            ? (double)(now_us - anchor_us) / 1e6 : 0.0;
    }
};

/**
 * 降级速度剖面（沿轨迹弧长 s_ahead 处的速度上限）。
 *
 * 旧口径降级帧 spd_out 是 v0->cap 线性斜坡铺满 50m，ST 图
 * 失败时原样发布：每帧重生成使实际减速度约 -v²/50，cap=0
 * 时低速段近乎不减速、停车距离无界（蠕行）。本剖面给时间
 * 域下限：超出封顶的速度差按 kFrenetFallbackDecelMps2 在
 * 空间上衰减到 cap，cap=0 时即 sqrt(v0²-2as) 停车剖面，
 * 每帧重生成仍持续以约 2.5m/s² 减速到停；cap>=v0 时不
 * 额外压速（封顶未绑定不强迫减速）。输入不可信按 0。
 */
inline double frenet_fallback_profile_speed(double cap_mps, double ego_v_mps,
                                            double s_ahead_m) {
    const double cap = std::isfinite(cap_mps) && cap_mps > 0.0
                           ? cap_mps : 0.0;
    const double v0 = std::isfinite(ego_v_mps) && ego_v_mps > 0.0
                          ? ego_v_mps : 0.0;
    const double s = std::isfinite(s_ahead_m) && s_ahead_m > 0.0
                         ? s_ahead_m : 0.0;
    if (v0 <= cap) return cap;
    const double excess = v0 - cap;
    const double rest = excess * excess -
                        2.0 * kFrenetFallbackDecelMps2 * s;
    return cap + (rest > 0.0 ? std::sqrt(rest) : 0.0);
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
