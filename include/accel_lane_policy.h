#pragma once

namespace flowengine {

/** 高架入口加速车道。behavior 与单测共用，不要在节点里再写一份。 */
struct AccelLaneInput {
    int lane_count{0};
    bool oneway{false};
    /* Lane indices are already expressed in the travel-direction reference
     * frame (road/ref_path is reversed on the return leg), so there is no
     * separate return-side mapping: outer is always lane_count-1 and inward
     * is always current_idx-1. Keeping an on_return switch here was the bug:
     * the caller clamps current_idx to the same right half on both legs, so
     * the "return" branch could never be reached. */
    int current_idx{0};
    double speed_mps{0.0};
    double cruise_mps{0.0};          /* 当前这条路生效的巡航，不是管线回退 15 */
    bool inner_lane_empty{false};
    double inner_lead_mps{0.0};
    bool carriageway_stop_ahead{false};
    bool cooldown_active{false};
    /* 前方车道缩减拓扑（flowsim road/geometry）：缩减后本向车道数与
     * 距缩减起点距离。-1 = 无缩减信息。启发式不得在缩减禁区内把车
     * 往即将消失的外侧车道赶（lane_drop_8_to_2 实测赶到 lane6 再逐条
     * 并回，路缘余量 0.619->0.243m）。显式变道（route/lane_drop 并线/
     * 转弯）不走本策略，不受此门影响。 */
    int upcoming_own_lanes{-1};
    double dist_to_lane_drop_m{-1.0};
};

struct AccelLaneDecision {
    bool active{false};
    bool holding{false};
    bool merge_inward{false};
    int target_lane{-1};
    /* 本帧落在车道缩减禁区（缩减 250m 内）：holding 不再外移，
     * target_lane 钳到当前车道。供 behavior/debug 观测与单测断言。 */
    bool drop_zone{false};
};

/* 缩减禁区半径：250m。flowsim upcoming 前视须 >= 此值（现 300m），
 * 否则禁区外圈拿不到缩减信息、门形同虚设。 */
inline constexpr double kAccelLaneDropForbiddenM = 250.0;

inline int accel_outer_lane(int lane_count) {
    if (lane_count <= 0) return 0;
    return lane_count - 1;
}

/**
 * 双向至少 8 车道：
 * 低于生效巡航的 85% 时，停在或每次一条地靠向最外侧加速车道，不向内并。
 * 达到 85% 后，内侧空着或前车不低于巡航的 70% 才向内一步；慢车不并。
 */
inline AccelLaneDecision decide_accel_lane(const AccelLaneInput& in) {
    AccelLaneDecision d;
    if (in.oneway || in.lane_count < 8 || in.cruise_mps <= 0.5) return d;
    const int legal_first = in.lane_count / 2;
    if (in.current_idx < legal_first || in.current_idx >= in.lane_count) return d;
    d.active = true;
    const int outer = accel_outer_lane(in.lane_count);
    const int own_lanes = in.lane_count - legal_first;
    /* upcoming 表明本向车道将变少且距离不在禁区外（距离未知/NaN 时
     * !(dist>250) 为真，按禁区处理，fail-closed）即禁外移。upcoming
     * 不小于当前本向车道数不是缩减，不触发。 */
    const bool drop_known = in.upcoming_own_lanes > 0 &&
                            in.upcoming_own_lanes < own_lanes;
    d.drop_zone = drop_known &&
                  !(in.dist_to_lane_drop_m > kAccelLaneDropForbiddenM);
    /* 缩减后幸存的最外车道：已知前方缩减时（lookahead 内），目标
     * 车道超出幸存集的外移一律禁止，不等进 250m——lane_drop 场景
     * 起步距缩减 280m，250m 门放行了 lane5->6 一格，随后还要逐条
     * 并回。250m 门管幸存集内的外移，幸存集外是拓扑禁区。 */
    const int max_surviving_lane = drop_known
        ? legal_first + in.upcoming_own_lanes - 1 : outer;
    if (in.speed_mps < in.cruise_mps * 0.85) {
        d.holding = true;
        int toward = outer;
        if (in.current_idx < outer) toward = in.current_idx + 1;
        else if (in.current_idx > outer) toward = in.current_idx - 1;
        /* 禁区内只许保持当前车道（或已在外侧时不继续外移）；向内并线
         * 由显式 lane_drop 分支在 120m 内接管，这里不抢。 */
        if (toward > in.current_idx &&
            (d.drop_zone || toward > max_surviving_lane))
            toward = in.current_idx;
        d.target_lane = toward;
        return d;
    }
    if (in.carriageway_stop_ahead || in.cooldown_active) return d;
    const bool gap_ok = in.inner_lane_empty ||
                        (in.inner_lead_mps >= in.cruise_mps * 0.70);
    if (!gap_ok) return d;
    const int inward = in.current_idx - 1;
    if (inward < legal_first || inward < 0) return d;
    d.merge_inward = true;
    d.target_lane = inward;
    return d;
}

}  // namespace flowengine
