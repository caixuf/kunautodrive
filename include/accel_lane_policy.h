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

/* 拓扑值域契约（生产者 flowsim infer_road_geometry_snapshot）：
 * upcoming=-1 且 dist=-1 表示前视窗内确认无缩减；upcoming>=0 表示
 * 缩减后本向剩 upcoming 条（生产者只在 seg_own<cur_own 时发，
 * dist 为 [0, 前视窗] 内距离）。字段在场 != 值可信：旧消费口径
 * 只查 IsNumber，upcoming=999/2.9（valueint 截断）/dist=1e308
 * 全被当拓扑已知，drop_known=false 直接 fail-open 外移。
 * 本校验是消费方唯一值域门，behavior 解析与策略层共用：
 * upcoming 须整数值且在 [-1, 64]，dist 须有限；-1 必须成对；
 * upcoming>=0 时 dist 须在 [0, 1000]（前视窗现 300m，1000 给
 * 生产者扩窗留余量，超出即数据损坏按未知处理）。 */
inline constexpr int kTopologyMaxOwnLanes = 64;
inline constexpr double kTopologyMaxDropDistM = 1000.0;
inline bool accel_topology_values_valid(double upcoming_raw, double dist_m) {
    if (!std::isfinite(upcoming_raw) || !std::isfinite(dist_m)) return false;
    if (upcoming_raw != std::floor(upcoming_raw)) return false;
    if (upcoming_raw < -1.0 || upcoming_raw > (double)kTopologyMaxOwnLanes)
        return false;
    if (upcoming_raw == -1.0) return dist_m == -1.0;
    return dist_m >= 0.0 && dist_m <= kTopologyMaxDropDistM;
}

/**
 * 拓扑可信判定单源（accel/adj 超车门/debug 共用，R4）。
 *
 * R3 前三处各判各的：accel 把 upcoming>=own_lanes（契约外）
 * 按未知钳外移，adj 门却要求 upcoming<own 才算缩减、同一
 * 形态判「无缩减」放行外移，dbg_topology_known 还报 true
 * ——同一帧三个结论。现收成一次 assessment：
 * - trusted：新鲜且字段齐（known）+ 值域合法 + upcoming<own
 *   （-1 确认无缩减或 0..own-1 缩减目标）。upcoming>=own 是
 *   生产者契约外数据，不是「确认无缩减」，trusted=false，
 *   一切启发式外移 fail-closed。显式 lane_drop 并线/路线
 *   靠右不走本判定（既有例外，见 behavior）。
 * - drop_known：trusted 且 upcoming>=0（前方确有缩减）。
 * - max_surviving_lane：drop_known 时幸存集最外车道（内侧
 *   连续集假设，见 decide_accel_lane 登记），否则 legal_last。
 * legal_first/legal_last 由调用方按当前路段模型给出（双向
 * lc/2..lc-1，单向 0..lc-1），own=legal_last-legal_first+1
 * 与 accel 内部 lane_count-legal_first 同口径。
 */
struct TopologyAssessment {
    bool trusted{false};
    bool drop_known{false};
    int max_surviving_lane{-1};
};

inline TopologyAssessment assess_topology(bool known, int upcoming_own_lanes,
                                          double dist_to_lane_drop_m,
                                          int legal_first, int legal_last) {
    TopologyAssessment a;
    a.max_surviving_lane = legal_last;
    const int own_lanes = legal_last - legal_first + 1;
    if (own_lanes <= 0) return a;
    a.trusted = known &&
        accel_topology_values_valid((double)upcoming_own_lanes,
                                    dist_to_lane_drop_m) &&
        upcoming_own_lanes < own_lanes;
    a.drop_known = a.trusted && upcoming_own_lanes >= 0;
    if (a.drop_known)
        a.max_surviving_lane = legal_first + upcoming_own_lanes - 1;
    return a;
}

/* adj 超车外移拓扑门：与 accel holding 同一禁区。拓扑不可信
 * （含 upcoming>=own 契约外形态）禁外移；已知缩减且在前视窗
 * 内、目标超出幸存集禁外移。窗外（dist>300，生产者前视上限）
 * 幸存集内/外都不钳——缩减信息本身只覆盖 300m。 */
inline constexpr double kAdjDropLookaheadM = 300.0;
inline bool adj_outward_forbidden_by_topology(
        const TopologyAssessment& a, int current_idx,
        double dist_to_lane_drop_m) {
    if (!a.trusted) return true;
    return a.drop_known && !(dist_to_lane_drop_m > kAdjDropLookaheadM) &&
           (current_idx + 1) > a.max_surviving_lane;
}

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
    const int outer = accel_outer_lane(in.lane_count);
    /* 拓扑可信单源判定（assess_topology）：值域复核（解析层
     * 已查一遍，策略层不信任调用方）+ upcoming>=own 契约外
     * 一律按拓扑未知 fail-closed，与 adj 门/dbg 同一结论。 */
    const TopologyAssessment topo = assess_topology(
        in.topology_known, in.upcoming_own_lanes,
        in.dist_to_lane_drop_m, legal_first, outer);
    d.topology_unknown = !topo.trusted;
    /* upcoming 表明本向车道将变少（含缩到 0 条）且距离不在禁区外
     * （距离未知/NaN 时 !(dist>250) 为真，按禁区处理，fail-closed）
     * 即禁外移。upcoming 不小于当前本向车道数不是缩减，不触发；
     * upcoming=-1 且拓扑已知是确认无缩减。拓扑未知时 upcoming/dist
     * 不可信，drop_zone 不置位，靠 topology_unknown 单独钳外移。 */
    const bool drop_known = topo.drop_known;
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
    const int max_surviving_lane = topo.max_surviving_lane;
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
