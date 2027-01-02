#pragma once

#include <cmath>
#include <cstring>
#include <limits>

namespace flowengine {

/** 与 tools/json_to_xodr.py posted_speed_mps 同一张表。改一边必须改另一边。 */
inline constexpr double kUrbanKph = 50.0;
inline constexpr double kViaductKph = 100.0;
inline constexpr double kRampKph = 60.0;
inline constexpr double kSkillAy = 2.0;       /* 车技能稳住的侧向加速度 m/s² */
inline constexpr double kSkillMaxMps = 36.0;  /* 车技/车辆绝对上限，约 130 km/h */
inline constexpr double kVehicleMaxMps = 36.0;
inline constexpr double kNoCameraOvertakeMult = 1.5; /* 无摄像头超车最多高于限速 50% */

inline double kph_to_mps(double kph) { return kph / 3.6; }

inline bool road_type_is(const char* type, const char* name) {
    return type && name && std::strcmp(type, name) == 0;
}

/** 道路类型的巡航限速（m/s）。authored 是场景里写的值。 */
inline double posted_speed_mps(const char* type, double authored) {
    /* Authored limits win. The park_to_park_city viaduct is authored at
     * 15.5 m/s but the old table forced every viaduct to 100 km/h (27.8 m/s);
     * ego then entered the 12m-offset exit ramp at 22 m/s, missed the turn and
     * wedged on the elevated deck. Scenarios are scaled worlds, not real
     * highways — honor the number the scenario author wrote. */
    if (road_type_is(type, "viaduct_highway") || road_type_is(type, "highway")) {
        if (authored > 0.5) return authored;
        return kph_to_mps(kViaductKph);
    }
    if (road_type_is(type, "ramp_curve")) {
        if (authored > 0.5) return authored;
        return kph_to_mps(kRampKph);
    }
    if (road_type_is(type, "urban")) {
        if (authored >= 5.0 && authored <= 16.7) return authored;
        return kph_to_mps(kUrbanKph);
    }
    if (authored > 0.5) return authored;
    return kph_to_mps(kUrbanKph);
}

inline double skill_speed_mps(double kappa_abs) {
    if (!(kappa_abs > 1e-4)) return kSkillMaxMps;
    const double v = std::sqrt(kSkillAy / kappa_abs);
    return v < kSkillMaxMps ? v : kSkillMaxMps;
}

/**
 * 本帧速度上限。
 * 不超车：该路限速，急弯再被车技按住。
 * 超车且有摄像头：最多 1.2 倍，仍不超车技。
 * 超车且没有摄像头：最多 1.5 倍。旧实现直接给车技上限（36 m/s），
 * 在城市 15 m/s 道路上会把 behavior 目标拉到 130 km/h；虽然 planning
 * 的曲率/限速还会再压，target_speed 本身已经失真。
 */
inline double command_cap_mps(double posted, bool overtaking, bool speed_camera,
                              double kappa_abs) {
    const double skill = skill_speed_mps(kappa_abs);
    double cap = posted > 0.5 ? posted : kph_to_mps(kUrbanKph);
    if (overtaking) {
        cap = speed_camera ? cap * 1.2 : cap * kNoCameraOvertakeMult;
    }
    if (cap > skill) cap = skill;
    if (cap > kVehicleMaxMps) cap = kVehicleMaxMps;
    return cap;
}

/**
 * 前方 horizon_m 内折线的最大 |kappa|，两种口径共用一份实现：
 *
 * - polyline_max_kappa（宽容，速度上限用）：点不够/含非有限点时
 *   按已有有限段的最大值（无则 0）返回。速度帽在参考线缺失时
 *   回退到限速口径，不因 kappa 未知把车压停。
 * - polyline_max_kappa_strict（严格，拓扑门用）：输入不可信时
 *   返回 NaN，让调用方 fail-closed。不可信 = 空指针、点数 <3、
 *   horizon 非有限/<=0、任一点非有限、horizon 内没有一段可
 *   评估（段长 >=0.5m 的三点组）、折线总覆盖长度 < horizon
 *   （ref 近路端/采样失败时只剩十余米，旧口径一段可评估就
 *   给出「前方 40m 曲率」结论，覆盖外弯道完全不可见却放行
 *   归位）、horizon 内单段超过 kStrictKappaMaxSegmentM（生产
 *   者名义 5m 采样，40m 跳变段内弯道不可见却凑满覆盖）、或
 *   horizon 内折线回折（相邻段方向反转 >90°，回走长度不许
 *   计入覆盖）。首段即超 horizon 同样不可信（采样契约：5m
 *   名义、10m 上限，换地图采样密度须先改此契约）。旧实现只有宽容
 *   口径，归位门拿它当曲率证据：NaN 参考线被洗成 kappa=0
 *   （直道）放行归位，策略层的 NaN fail-closed 形同虚设。
 *
 * 已知分母取两段和、kappa 系统性低估约 2 倍（登记待修，修时
 * 须复核 merge_back_policy.h 的 0.01 门值）。
 */
/* 严格 kappa 采样密度契约：flowsim ref_path 名义 5m 采样
 * （sample_ahead 100m/5m），horizon 内单段上限取 2 倍名义。 */
inline constexpr double kStrictKappaMaxSegmentM = 10.0;

inline double polyline_max_kappa_impl(const double* xs, const double* ys,
                                      int n, double horizon_m, bool strict) {
    constexpr double kPi = 3.14159265358979323846;
    const double invalid = strict
        ? std::numeric_limits<double>::quiet_NaN() : 0.0;
    if (!xs || !ys || n < 3 || !std::isfinite(horizon_m) || horizon_m <= 0.0)
        return invalid;
    double acc = 0.0;
    double total_len = 0.0;
    double max_k = 0.0;
    bool evaluated = false;
    for (int i = 1; i + 1 < n; ++i) {
        if (!std::isfinite(xs[i - 1]) || !std::isfinite(ys[i - 1]) ||
            !std::isfinite(xs[i]) || !std::isfinite(ys[i]) ||
            !std::isfinite(xs[i + 1]) || !std::isfinite(ys[i + 1])) {
            /* 非有限段无法证明在 horizon 之外，严格口径直接判不可信 */
            if (strict) return invalid;
            continue;
        }
        const double ds0 = std::hypot(xs[i] - xs[i - 1], ys[i] - ys[i - 1]);
        const double ds1 = std::hypot(xs[i + 1] - xs[i], ys[i + 1] - ys[i]);
        /* 坐标量级溢出时 hypot=inf、kappa=|dh|/inf=0 会洗成直道，
         * 严格口径直接判不可信（宽容口径保持旧行为给速度帽）。 */
        if (strict && (!std::isfinite(ds0) || !std::isfinite(ds1)))
            return invalid;
        if (strict) {
            /* 采样密度门：段起点在 horizon 内时段长有帽。首段
             * 即超 horizon 的稀疏采样在此被拒（ds0>帽），不靠
             * evaluated=false 偶然兜底。 */
            if (acc < horizon_m && ds0 > kStrictKappaMaxSegmentM)
                return invalid;
            if (acc + ds0 < horizon_m && ds1 > kStrictKappaMaxSegmentM)
                return invalid;
            /* 回折门：horizon 内相邻段方向反转（点积<0）说明
             * 折线在回走，回走长度计入覆盖会虚报前方已探明。
             * 合法急弯 5m 采样单步转角远小于 90°，不误伤。 */
            if (acc < horizon_m && ds0 > 1e-9 && ds1 > 1e-9) {
                const double dot =
                    (xs[i] - xs[i - 1]) * (xs[i + 1] - xs[i]) +
                    (ys[i] - ys[i - 1]) * (ys[i + 1] - ys[i]);
                if (dot < 0.0) return invalid;
            }
        }
        acc += ds0;
        total_len = acc + ds1;
        if (acc > horizon_m) break;
        double h0 = std::atan2(ys[i] - ys[i - 1], xs[i] - xs[i - 1]);
        double h1 = std::atan2(ys[i + 1] - ys[i], xs[i + 1] - xs[i]);
        double dh = h1 - h0;
        while (dh > kPi) dh -= 2.0 * kPi;
        while (dh < -kPi) dh += 2.0 * kPi;
        const double ds = ds0 + ds1;
        if (ds < 0.5) continue;
        evaluated = true;
        const double k = std::fabs(dh) / ds;
        if (k > max_k) max_k = k;
    }
    if (strict && !evaluated) return invalid;
    /* 覆盖门：折线没伸到 horizon 就不能证明 horizon 内无弯。
     * total_len 在 break 时已 >horizon（acc>horizon），未 break
     * 时为全长；非有限段长（坐标量级溢出 hypot=inf）同样不可信。 */
    if (strict && !(total_len >= horizon_m)) return invalid;
    return max_k;
}

inline double polyline_max_kappa(const double* xs, const double* ys, int n,
                                 double horizon_m) {
    return polyline_max_kappa_impl(xs, ys, n, horizon_m, false);
}

/** 舒适刹车减速度（m/s²）：曲率帽的距离剖面用。 */
inline constexpr double kCurveBrakeMps2 = 2.0;

/**
 * 距离感知曲率速度帽：前方每个折线点的曲率先换成该点允许速度
 * v_curve = sqrt(kSkillAy/kappa)，再按舒适刹车剖面折回当前位置
 * v_allow = sqrt(v_curve² + 2·a_brake·d)，取 horizon 内最小值。
 *
 * 旧口径把 horizon 内最大 kappa 直接当当前帽：左转 fillet（R=12m）
 * 一进 40m horizon，command_speed 立刻从巡航 15 压到 ~5.5 并一路
 * 爬行到弯心（unprotected_left_turn stagnation 13.8s，baseline
 * 1.5s）。弯道限速本身没降——到弯心仍是 v_curve——只是不再提前
 * 40m 全程爬行。宽容口径同 polyline_max_kappa：非有限段跳过，
 * 无可评估段返回 kSkillMaxMps（不因 kappa 未知压停）。
 */
inline double polyline_curve_speed_cap(const double* xs, const double* ys,
                                       int n, double horizon_m,
                                       double a_brake = kCurveBrakeMps2) {
    constexpr double kPi = 3.14159265358979323846;
    if (!xs || !ys || n < 3 || !std::isfinite(horizon_m) || horizon_m <= 0.0)
        return kSkillMaxMps;
    if (!(a_brake > 0.0) || !std::isfinite(a_brake)) a_brake = kCurveBrakeMps2;
    double acc = 0.0;
    double cap = kSkillMaxMps;
    for (int i = 1; i + 1 < n; ++i) {
        if (!std::isfinite(xs[i - 1]) || !std::isfinite(ys[i - 1]) ||
            !std::isfinite(xs[i]) || !std::isfinite(ys[i]) ||
            !std::isfinite(xs[i + 1]) || !std::isfinite(ys[i + 1]))
            continue;
        const double ds0 = std::hypot(xs[i] - xs[i - 1], ys[i] - ys[i - 1]);
        const double ds1 = std::hypot(xs[i + 1] - xs[i], ys[i + 1] - ys[i]);
        acc += ds0;
        if (acc > horizon_m) break;
        const double ds = ds0 + ds1;
        if (ds < 0.5) continue;
        double dh = std::atan2(ys[i + 1] - ys[i], xs[i + 1] - xs[i]) -
                    std::atan2(ys[i] - ys[i - 1], xs[i] - xs[i - 1]);
        while (dh > kPi) dh -= 2.0 * kPi;
        while (dh < -kPi) dh += 2.0 * kPi;
        const double k = std::fabs(dh) / ds;
        if (!(k > 1e-4)) continue;
        const double v_curve2 = kSkillAy / k;
        /* 曲率在点 i 处生效，刹车距离从点 i-1 起算（保守一格）。 */
        const double d = acc > ds0 ? acc - ds0 : 0.0;
        const double v_allow = std::sqrt(v_curve2 + 2.0 * a_brake * d);
        if (v_allow < cap) cap = v_allow;
    }
    return cap;
}

inline double polyline_max_kappa_strict(const double* xs, const double* ys,
                                        int n, double horizon_m) {
    return polyline_max_kappa_impl(xs, ys, n, horizon_m, true);
}

}  // namespace flowengine
