#pragma once

namespace flowengine {

/**
 * 超车后归位（merge back 到内侧道）拓扑门。behavior 与单测共用。
 *
 * 归位动机是直道语义（回到红绿灯管辖的内侧道）。右转场景实测：
 * turn-ahead 检测在车头转过约 70°、仍在 fillet 内时就释放，归位
 * 无曲率门、无出弯稳定期，约 7m 后即发起变道，正落在 worst
 * offset 位置（intersection_right_turn 21% 帧压线）。本门要求：
 * 前方无左右转、 ahead 曲率足够小、且距上次 turn-ahead 释放
 * （出弯）至少 3s，才允许启发式归位。显式变道（route/lane_drop/
 * 转弯并线）不走本门。
 *
 * ahead_kappa 必须是严格口径（polyline_max_kappa_strict）：参考线
 * 点数不足/含非有限点/无可评估段时返回 NaN，本门 fail-closed。
 * 旧口径 polyline_max_kappa 把这些形态洗成 0.0（直道），策略层
 * 的 NaN fail-closed 被生产者抵消。kappa 是曲率幅值，负值是
 * 非法输入，同样按曲率不通过处理。
 * 已知系统性低估约 2 倍（登记待第二刀修分母）；0.01 的门在低估
 * 口径下约对应真实 kappa<0.02（R>50m），仍能挡住 R~20m 路口弯。
 *
 * inputs_fresh 是新鲜度契约：调用方只有在 road/ref_path 帧新鲜时
 * 才置 true（turn-ahead 与 kappa 都源自 ref_path）。默认 false
 * fail-closed——ref 断流时旧参考线冻结、kappa 恒为旧直道值，
 * 旧口径门全开。陈旧时其余字段不可信，kStaleInput 优先于其它
 * 阻断原因上报，方便归因计数区分「门挡住」与「没数据」。
 */
struct MergeBackInput {
    bool inputs_fresh{false};
    bool left_turn_ahead{false};
    bool right_turn_ahead{false};
    double ahead_kappa{0.0};
    /* 距 turn-ahead 由 true 变 false 的秒数（sim 时钟域）；从未
     * 转弯时给大值。调用方须锚时钟计算，不得按 tick 计数冒充秒。 */
    double sec_since_turn_end{1e9};
};

enum class MergeBackBlock {
    kAllowed = 0,
    kTurnAhead,
    kCurvature,
    kTurnEndCooldown,
    kStaleInput,
};

inline constexpr double kMergeBackMaxKappa = 0.01;
inline constexpr double kMergeBackTurnEndCooldownS = 3.0;

inline MergeBackBlock merge_back_block(const MergeBackInput& in) {
    if (!in.inputs_fresh) return MergeBackBlock::kStaleInput;
    if (in.left_turn_ahead || in.right_turn_ahead) return MergeBackBlock::kTurnAhead;
    if (!(in.ahead_kappa >= 0.0 && in.ahead_kappa < kMergeBackMaxKappa))
        return MergeBackBlock::kCurvature;
    if (!(in.sec_since_turn_end >= kMergeBackTurnEndCooldownS))
        return MergeBackBlock::kTurnEndCooldown;
    return MergeBackBlock::kAllowed;
}

inline bool merge_back_allowed(const MergeBackInput& in) {
    return merge_back_block(in) == MergeBackBlock::kAllowed;
}

}  // namespace flowengine
