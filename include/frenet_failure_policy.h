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
 * 起始速度（不加速），与车辆运动同域。时钟回退（bag loop
 * 重播/seek/sim 重置未重新 init，R5）：elapsed 取本降级段
 * 历史最大值锁存，封顶只降不升，绝不因时间倒流回锚速；
 * 回退同时清恢复计数（回退前的成功帧不跨 epoch 计数），
 * 回退次数进 debug 显形。恢复完成或 clear 后锁存清零，
 * 下一降级段重新打锚。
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
 * 掉头）由调用方 on_non_frenet()（R5）：模式须持续
 * kFrenetRecoverySuccessFrames 帧或车辆已停稳才 clear，
 * 一帧模式抖动不清锚（旧口径一帧清锚，模式判定抖动可
 * 借切换绕过迟滞、回 Frenet 按当前速度重锚回速）；替代
 * 规划器持续在工作时不让降级标志跨模式残留恒 -1，回
 * Frenet 再失败重新打锚。clear() 保留给 init/硬重置。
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
    uint64_t max_elapsed_us{0};   /* 本降级段 elapsed 历史最大值（回退锁存） */
    uint64_t last_now_us{0};      /* 上一帧时刻（回退检测） */
    bool has_last_now{false};
    uint64_t clock_rollbacks{0};  /* 累计回退次数（debug 显形，不清零） */
    uint32_t non_frenet_frames{0}; /* 连续非 Frenet 模式帧数 */

    double on_failure(uint64_t now_us, double ego_v_mps,
                      double command_speed_mps) {
        if (!degraded) {
            degraded = true;
            anchor_us = now_us;
            anchor_speed_mps = ego_v_mps;
            consecutive_failures = 0;
            max_elapsed_us = 0;
            has_last_now = false;
        }
        non_frenet_frames = 0;
        observe_clock(now_us);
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
        non_frenet_frames = 0;
        if (observe_clock(now_us)) {
            /* 时钟回退：回退前成功帧不跨 epoch 计数，恢复
             * 跨度从本帧重新起算（封顶仍按锁存 elapsed）。 */
            recovery_successes = 0;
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
            max_elapsed_us = 0;
            has_last_now = false;
            cap_mps = -1.0;
            if (just_recovered) *just_recovered = true;
            return -1.0;
        }
        cap_mps = frenet_fallback_speed_cap(
            anchor_speed_mps, elapsed_s(now_us), command_speed_mps);
        return cap_mps;
    }

    /* 非 Frenet 模式帧（泊车/掉头替代规划器）：持续达标或
     * 停稳才清降级，返回本帧是否已清。未降级时恒 true。 */
    bool on_non_frenet(uint64_t now_us, double ego_v_mps) {
        if (!degraded) return true;
        observe_clock(now_us);
        non_frenet_frames++;
        const bool stopped = std::isfinite(ego_v_mps) &&
                             ego_v_mps <= 0.5 && ego_v_mps >= -0.5;
        if (stopped ||
            non_frenet_frames >= kFrenetRecoverySuccessFrames) {
            clear();
            return true;
        }
        return false;
    }

    void clear() {
        degraded = false;
        consecutive_failures = 0;
        recovery_successes = 0;
        max_elapsed_us = 0;
        has_last_now = false;
        non_frenet_frames = 0;
        cap_mps = -1.0;
    }

    /* 本降级段已锁存的 elapsed（秒）：on_failure/on_success/
     * on_non_frenet 已 observe 过本帧时刻后调用即为本帧值，
     * 时钟回退后不回落。 */
    double elapsed_s(uint64_t /*now_us*/) const {
        return (double)max_elapsed_us / 1e6;
    }

private:
    /* 记录本帧时刻并锁存 elapsed 最大值；返回是否检测到
     * 时钟回退（now < 上一帧）。 */
    bool observe_clock(uint64_t now_us) {
        const bool rollback = has_last_now && now_us < last_now_us;
        if (rollback) clock_rollbacks++;
        last_now_us = now_us;
        has_last_now = true;
        if (degraded && now_us >= anchor_us) {
            const uint64_t raw = now_us - anchor_us;
            if (raw > max_elapsed_us) max_elapsed_us = raw;
        }
        return rollback;
    }
};

/**
 * 降级速度剖面（沿轨迹弧长 s_ahead 处的速度上限）。
 *
 * 旧口径降级帧 spd_out 是 v0->cap 线性斜坡铺满 50m，ST 图
 * 失败时原样发布：每帧重生成使实际减速度约 -v²/50，cap=0
 * 时低速段近乎不减速、停车距离无界（蠕行）。本剖面是恒
 * 减速度空间剖面 v(s)=sqrt(max(cap², v0²-2as))：隐含时间
 * 减速度 v·dv/ds 恒为 -kFrenetFallbackDecelMps2（到达 cap
 * 后为 0），cap=0 时即停车剖面，每帧重生成仍持续以约
 * 2.5m/s² 减速到停。R4 公式 cap+sqrt((v0-cap)²-2as) 只在
 * cap=0 时成立，cap 接近 v0 时隐含减速度失控（v0=10、
 * cap=9 时 s=0 处约 -25m/s²），R5 换恒减速度口径。cap>=v0
 * 时不额外压速（封顶未绑定不强迫减速）。输入不可信按 0。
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
    const double rest = v0 * v0 -
                        2.0 * kFrenetFallbackDecelMps2 * s;
    const double floor_sq = cap * cap;
    return std::sqrt(rest > floor_sq ? rest : floor_sq);
}

/**
 * 降级帧钳后 v(s) 的 a/jerk/t_rel 重算（R6 有界化）。
 *
 * R5 重算无界：a=(v_i^2-v_{i-1}^2)/(2ds) 对 ds 只设 1e-6
 * 下限，ST 剖面陡降/点距异常小时 a/jerk 可冲到极大甚至
 * 非有限，降级帧被发布边界有限性门整条判 invalid；
 * dt=ds/v_avg 只在 v_avg<=1e-3 时回退 0.1s，近停蠕行
 * （v_avg 刚过阈值、ds=5.56m 失败帧真实点距）dt 可达
 * 数千秒，t_rel_us 的 uint32 强转溢出是 UB 且回绕后不再
 * 单调。现全部有界且与 ST 平滑剖面同口径：
 * - a 钳 [-kFrenetFallbackDecelMax, kFrenetFallbackAccelMax]
 *   （smooth_speed_profile 的减/加速上限 4.0/3.0）；
 * - dt 钳 [kFrenetFallbackDtMinS, kFrenetFallbackDtMaxS]：
 *   近停段 dt 取上限（点在前方但近乎不可达，t_rel 大而
 *   有界、单调），点距异常小段 dt 取下限防 jerk 爆炸；
 * - jerk 钳 ±kFrenetFallbackJerkMax（降级减速度 2.5 在
 *   名义 0.1s 点周期内建立即 25，取此为界）；首段无前段
 *   a，jerk=0，且首点 a 须由调用方回填首段 a
 *   （first_a_mps2，与 smooth a_out[0]=a_out[1] 真同口径；
 *   R6 首点 a 写死 0 而首段 jerk=0，发布序列隐含 jerk
 *   (a1-0)/dt 可达 -38 超宣称界，R7 收口）；
 * - t_rel_us 饱和到 uint32 上限，强转前钳制、永不回绕。
 * 输入非有限/负速度按 0；ds 非正/非有限/极小按零长段
 * （dt 名义 0.1s），但零距离内速度跳变是最陡段而非
 * 平静段（R7）：v 跳变时 a 按方向取钳界（降速
 * -kFrenetFallbackDecelMax、升速 +kFrenetFallbackAccelMax），
 * v 不变才 a=0。输出恒有限、t_rel 单调不减。
 */
inline constexpr double kFrenetFallbackAccelMaxMps2 = 3.0;
inline constexpr double kFrenetFallbackDecelMaxMps2 = 4.0;
inline constexpr double kFrenetFallbackJerkMaxMps3 = 25.0;
inline constexpr double kFrenetFallbackDtMinS = 0.01;
inline constexpr double kFrenetFallbackDtMaxS = 2.0;

struct FrenetFallbackSegment {
    double a_mps2{0.0};
    double jerk_mps3{0.0};
    double dt_s{0.1};
    uint32_t t_rel_us{0};
};

struct FrenetFallbackRecompute {
    double t_acc_s{0.0};
    double prev_a_mps2{0.0};
    bool has_prev{false};
    /* 首段 a：调用方回填 points[0].a 用（首点 jerk=0 与
     * 发布 a 序列隐含 jerk 同口径，见上）。无段时 0。 */
    double first_a_mps2{0.0};

    FrenetFallbackSegment next(double ds_m, double v_prev_mps,
                               double v_cur_mps) {
        const double v_prev = std::isfinite(v_prev_mps) && v_prev_mps > 0.0
                                  ? v_prev_mps : 0.0;
        const double v_cur = std::isfinite(v_cur_mps) && v_cur_mps > 0.0
                                 ? v_cur_mps : 0.0;
        FrenetFallbackSegment seg;
        if (std::isfinite(ds_m) && ds_m > 1e-6) {
            double a = (v_cur * v_cur - v_prev * v_prev) / (2.0 * ds_m);
            if (!std::isfinite(a)) a = v_cur >= v_prev
                ? kFrenetFallbackAccelMaxMps2
                : -kFrenetFallbackDecelMaxMps2;
            if (a > kFrenetFallbackAccelMaxMps2)
                a = kFrenetFallbackAccelMaxMps2;
            if (a < -kFrenetFallbackDecelMaxMps2)
                a = -kFrenetFallbackDecelMaxMps2;
            seg.a_mps2 = a;
            const double v_avg = 0.5 * (v_prev + v_cur);
            double dt = v_avg > 1e-9 ? ds_m / v_avg
                                     : kFrenetFallbackDtMaxS;
            if (!std::isfinite(dt) || dt > kFrenetFallbackDtMaxS)
                dt = kFrenetFallbackDtMaxS;
            if (dt < kFrenetFallbackDtMinS) dt = kFrenetFallbackDtMinS;
            seg.dt_s = dt;
        } else if (v_cur < v_prev) {
            /* 零长/负/非有限 ds 内降速跳变：最陡段显形，
             * 不报 a=0 的假平静（R7）。dt 名义 0.1s。 */
            seg.a_mps2 = -kFrenetFallbackDecelMaxMps2;
        } else if (v_cur > v_prev) {
            seg.a_mps2 = kFrenetFallbackAccelMaxMps2;
        }
        if (has_prev) {
            double jerk = (seg.a_mps2 - prev_a_mps2) / seg.dt_s;
            if (!std::isfinite(jerk))
                jerk = seg.a_mps2 >= prev_a_mps2
                           ? kFrenetFallbackJerkMaxMps3
                           : -kFrenetFallbackJerkMaxMps3;
            if (jerk > kFrenetFallbackJerkMaxMps3)
                jerk = kFrenetFallbackJerkMaxMps3;
            if (jerk < -kFrenetFallbackJerkMaxMps3)
                jerk = -kFrenetFallbackJerkMaxMps3;
            seg.jerk_mps3 = jerk;
        }
        if (!has_prev) first_a_mps2 = seg.a_mps2;
        prev_a_mps2 = seg.a_mps2;
        has_prev = true;
        t_acc_s += seg.dt_s;
        const double t_us = t_acc_s * 1e6;
        seg.t_rel_us = t_us >= 4294967295.0
                           ? 4294967295u
                           : (uint32_t)t_us;
        return seg;
    }
};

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
