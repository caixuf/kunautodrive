#pragma once

#include <cmath>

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
     * 距缩减起点距离。启发式不得在缩减禁区内把车往即将消失的外侧
     * 车道赶（lane_drop_8_to_2 实测赶到 lane6 再逐条并回，路缘余量
     * 0.619->0.243m）。显式变道（route/lane_drop 并线/转弯）不走本
     * 策略，不受此门影响。
     *
     * topology_known 是新鲜度契约：调用方只有在 road/geometry 帧新鲜
     * 且 upcoming/dist 字段齐全时才置 true。此时 upcoming=-1 表示
     * 「前视窗内确认无缩减」，upcoming=0 表示缩减后本向无幸存车道。
     * topology_known=false（从未收到/超龄/字段缺失）时 holding 禁止
     * 外移——旧口径把「没有数据」和「确认无缩减」都编码成 -1 并
     * fail-open，geometry 断流后旧值冻结或默认 -1 照常外赶。 */
    bool topology_known{false};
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
    /* 本帧拓扑未知（geometry 缺失/超龄/字段不全）：holding 外移被
     * fail-closed 钳住。供 behavior/debug 观测与单测断言。 */
    bool topology_unknown{false};
};

/* 缩减禁区半径：250m。flowsim upcoming 前视须 >= 此值（现 300m，
 * flowsim_node.cpp kLookaheadM 与此常量交叉引用），否则禁区外圈
 * 拿不到缩减信息、门形同虚设。 */
inline constexpr double kAccelLaneDropForbiddenM = 250.0;

inline int accel_outer_lane(int lane_count) {
    if (lane_count <= 0) return 0;
    return lane_count - 1;
}

/**
 * 双向至少 8 车道：
 * 低于生效巡航的 85% 时，停在或每次一条地靠向最外侧加速车道，不向内并。
 * 达到 85% 后，内侧空着或前车不低于巡航的 70% 才向内一步；慢车不并。
 *
 * 输入有限性：speed/cruise 非有限整帧不决策（active=false）——NaN
 * 速度旧口径落入 merge_inward 分支发起向内变道，NaN cruise 让
 * gap 比较全 false 靠 inner_lane_empty 蒙混。拓扑未知只禁外移，
 * 向内并线（脱离外侧）不受影响。
 */
inline AccelLaneDecision decide_accel_lane(const AccelLaneInput& in) {
    AccelLaneDecision d;
    if (in.oneway || in.lane_count < 8) return d;
    if (!std::isfinite(in.speed_mps) || !std::isfinite(in.cruise_mps) ||
        in.cruise_mps <= 0.5)
        return d;
    const int legal_first = in.lane_count / 2;
    if (in.current_idx < legal_first || in.current_idx >= in.lane_count) return d;
    d.active = true;
    d.topology_unknown = !in.topology_known;
    const int outer = accel_outer_lane(in.lane_count);
    const int own_lanes = in.lane_count - legal_first;
    /* upcoming 表明本向车道将变少（含缩到 0 条）且距离不在禁区外
     * （距离未知/NaN 时 !(dist>250) 为真，按禁区处理，fail-closed）
     * 即禁外移。upcoming 不小于当前本向车道数不是缩减，不触发；
     * upcoming=-1 且拓扑已知是确认无缩减。拓扑未知时 upcoming/dist
     * 不可信，drop_zone 不置位，靠 topology_unknown 单独钳外移。 */
    const bool drop_known = in.topology_known &&
                            in.upcoming_own_lanes >= 0 &&
                            in.upcoming_own_lanes < own_lanes;
    d.drop_zone = drop_known &&
                  !(in.dist_to_lane_drop_m > kAccelLaneDropForbiddenM);
    /* 缩减后幸存的最外车道：已知前方缩减时（lookahead 内），目标
     * 车道超出幸存集的外移一律禁止，不等进 250m——lane_drop 场景
     * 起步距缩减 280m，250m 门放行了 lane5->6 一格，随后还要逐条
     * 并回。250m 门管幸存集内的外移，幸存集外是拓扑禁区。
     * upcoming=0 时幸存集为空，max_surviving_lane=legal_first-1，
     * 任何外移目标都超出。
     * 拓扑假设（登记）：幸存集按「内侧连续集」推算，只数个数不认
     * 身份。内侧车道消失（左缩减）或车道 id 不连续时钳制位置
     * 可能偏一格；flowsim upcoming 只报个数，身份信息不在契约内，
     * 修此项须先扩 geometry 契约。已在消失车道上时 holding 只
     * 保持不内移，内移靠显式 lane_drop 分支（120m）接管。 */
    const int max_surviving_lane = drop_known
        ? legal_first + in.upcoming_own_lanes - 1 : outer;
    if (in.speed_mps < in.cruise_mps * 0.85) {
        d.holding = true;
        int toward = outer;
        if (in.current_idx < outer) toward = in.current_idx + 1;
        else if (in.current_idx > outer) toward = in.current_idx - 1;
        /* 禁区/拓扑未知内只许保持当前车道（或已在外侧时不继续
         * 外移）；向内并线由显式 lane_drop 分支在 120m 内接管，
         * 这里不抢。 */
        if (toward > in.current_idx &&
            (d.topology_unknown || d.drop_zone ||
             toward > max_surviving_lane))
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
