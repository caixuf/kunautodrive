#!/usr/bin/env python3
"""定位完整性交叉校验 Python 仿真先行（L3-P2，方向六）。

为什么存在：P2 要求「冗余（雷达模型、**定位交叉校验**、看门狗）」。当前
`fusion_node` 有 **GPS + LiDAR/SLAM 双源**，但两者之间**没有任何互校**：
  · 只有一个 `diverged` 单标志（χ² 连续失败 >10 或协方差 trace>1e9 才置位）；
  · `EkfFusion.gated_count` 被算出来却**从未发布**（源码注释自己写了
    "fusion_node 应把它发布出去"）；
  · `DEGRADE_REASON_LOCALIZATION` 在 `degrade_ladder.h` 里定义、在
    `degrade_reason_name()` 里有名字，但**全仓没有任何地方 set 它** —— 死原因码。
于是"定位还准不准"在遥测里完全不可见，门禁也无从断言。本文件按 CLAUDE.md
铁律先定判定规则（纯函数 + 自检），再逐条移植到 C++。

模型边界（KISS）：
  · 只建判定"定位是否可信"所需的量，不建 EKF 内部矩阵运算。
  · 交叉校验的两个独立源（默认编排里实际存在的）：
      1. LiDAR 位置 (x,y)   —— sensor_model 发的位置
      2. GPS 速度/航向      —— sensor_model 发的 speed_mps / heading_deg
    同一物理量的两个独立测量 → 不一致即完整性下降（经典双源互校）。
  · SLAM `sensor/pose` 在默认编排里**无发布者**（见 pipeline.json 的
    allow_hung_subs），故不作前置要求；有则加分，无则不判失败。

运行：
  python3 tools/localization_integrity_sim.py --run-all    # 场景 + 自检
  python3 tools/localization_integrity_sim.py --check-rules # 规则自洽性
退出码 = 失败断言数（可作 ctest 入口）。
"""

import argparse
import math
import sys

# ── 与 C 侧一致的阈值（写进 include/localization_integrity.h，勿在别处再写一份）──
P = {
    # 源陈旧阈值（ms）：超过即认为该源不可用
    "source_stale_ms":            500.0,
    # 位置-速度一致性：LiDAR 位置差分算出的速度 vs GPS 速度
    "speed_agree_tol_mps":        3.0,    # 绝对差 > 此值 → 两源不一致
    "speed_agree_rel":            0.35,   # 或相对差 > 35%
    # 位置-航向一致性：LiDAR 位移方向 vs GPS 航向
    "heading_agree_tol_rad":      math.radians(25.0),
    # 航向互校最小位移（与 C LOC_HEADING_MIN_DISPLACEMENT_M 同值）：
    # 差分噪声 σ≈0.21m，1.5m 时航向噪声 σ≈8°，25° 容差约 3σ
    "heading_min_displacement_m": 1.5,
    # 需要多快速度以上才做航向/速度比对（低速时方向噪声大，比了没意义）
    "min_speed_for_check_mps":     3.0,
    # EKF χ² 拒绝率上限（被拒观测占比）
    "gated_ratio_max":             0.50,
    # 协方差 trace 上限（滤波发散前兆）
    "cov_trace_max":               100.0,
    # 连续不一致多久才升级为降级（去抖，抗单帧噪声）
    "disagree_dwell_s":            1.0,
    # 交叉校验差分基线（s）：互校必须用约 0.25~0.6s 前的位置样本
    # + 消息发布时间戳差差分，不许相邻帧差分、更不许用处理时刻
    # 间隔当 dt（负载下帧合并/突发处理算出幻影速度，2026-12-20
    # l3 场景偶发 L2 localization_lost 实锤）。基线样本龄期
    # > max = 中间有长停顿，弃权等新样本攒满。
    "check_baseline_min_s":        0.25,
    "check_baseline_max_s":        0.6,
}

# ── 完整性原因码（与 C 侧 LOCALIZATION_* 宏逐条对应）──
REASON_OK              = "ok"
REASON_GPS_STALE       = "gps_stale"
REASON_LIDAR_STALE     = "lidar_stale"
REASON_ALL_SOURCES_LOST = "all_sources_lost"
REASON_SPEED_MISMATCH  = "speed_mismatch"
REASON_HEADING_MISMATCH = "heading_mismatch"
REASON_FILTER_GATED    = "filter_gated"
REASON_COVARIANCE_GROWN = "covariance_grown"
REASON_INVALID_INPUT    = "invalid_input"
# 弃权原因（非 critical，与 C 侧 LOC_REASON_*_ABSTAIN 同名）：两源都在但
# 交叉校验无法判定，或 gated 窗内观测不足。弃权 != 通过，不得报 ok；
# gated_ratio 缺席 = 弃权，不得按 0 读。
REASON_SPEED_CHECK_ABSTAIN   = "speed_check_abstain"
REASON_HEADING_CHECK_ABSTAIN = "heading_check_abstain"
REASON_GATED_RATIO_ABSTAIN   = "gated_ratio_abstain"
REASON_COVARIANCE_ABSTAIN    = "covariance_abstain"

# 会导致"定位不可信"的原因（→ 应触发 DEGRADE_REASON_LOCALIZATION）
CRITICAL_REASONS = (
    REASON_ALL_SOURCES_LOST,
    REASON_LIDAR_STALE,  # 无可用 pose 时由 assess 显式判 critical（见下）
    REASON_INVALID_INPUT,
    REASON_SPEED_MISMATCH,
    REASON_HEADING_MISMATCH,
    REASON_FILTER_GATED,
    REASON_COVARIANCE_GROWN,
)


def _angle_diff(a, b):
    """两角之差，归一化到 (-pi, pi]。"""
    d = (a - b) % (2.0 * math.pi)
    if d > math.pi:
        d -= 2.0 * math.pi
    return d


def check_speed_agreement(lidar_x, lidar_y, prev_x, prev_y, dt,
                          gps_speed_mps, p=P):
    """交叉校验 ①：LiDAR 位置差分速度 vs GPS 速度。

    两个独立源测同一物理量。任一源缺失（prev 为 None 或 gps 为 None）→ 返回
    None（无法判定，**不等于通过** —— 与仓库 require 语义一致）。

    低速时位置差分被噪声主导（|Δpos| 的量化误差 /dt 会放大），故低于
    min_speed_for_check_mps 时不判。
    """
    if prev_x is None or prev_y is None or gps_speed_mps is None or dt <= 0.0:
        return None
    lidar_speed = math.hypot(lidar_x - prev_x, lidar_y - prev_y) / dt
    if max(lidar_speed, abs(gps_speed_mps)) < p["min_speed_for_check_mps"]:
        return None
    diff = abs(lidar_speed - abs(gps_speed_mps))
    rel = diff / max(lidar_speed, abs(gps_speed_mps), 1e-6)
    ok = (diff <= p["speed_agree_tol_mps"]) or (rel <= p["speed_agree_rel"])
    return {"ok": ok, "lidar_speed": lidar_speed, "gps_speed": abs(gps_speed_mps),
            "diff": diff, "rel": rel}


def check_heading_agreement(lidar_x, lidar_y, prev_x, prev_y,
                            gps_heading_rad, p=P):
    """交叉校验 ②：LiDAR 位移方向 vs GPS 航向。

    同样需要足够速度（低速时位移方向不可靠），且位移要够大才免于量化噪声。
    """
    if prev_x is None or prev_y is None or gps_heading_rad is None:
        return None
    dx, dy = lidar_x - prev_x, lidar_y - prev_y
    if math.hypot(dx, dy) < p["heading_min_displacement_m"]:
        return None   # 位移过小，方向被位置噪声主导，显式弃权
    lidar_heading = math.atan2(dy, dx)
    diff = abs(_angle_diff(lidar_heading, gps_heading_rad))
    return {"ok": diff <= p["heading_agree_tol_rad"],
            "lidar_heading": lidar_heading, "gps_heading": gps_heading_rad,
            "diff": diff}


def pick_check_anchor(samples, now_ts_s, p=P):
    """交叉校验基线锚点：samples 为 [(x, y, ts_s), ...]（时间戳
    单调递增、与 now_ts_s 同源，均为传感器发布时间戳）。

    返回最新一个龄期 >= check_baseline_min_s 的样本；其龄期
    > check_baseline_max_s 或无此样本 → None（弃权，无法判定
    不等于通过）。与 C 侧 loc_check_history_anchor 逐条对应。
    """
    for x, y, ts in reversed(samples):
        if ts > now_ts_s:
            continue
        age = now_ts_s - ts
        if age < p["check_baseline_min_s"]:
            continue
        if age > p["check_baseline_max_s"]:
            return None
        return (x, y, ts)
    return None


def assess_integrity(gps_age_ms, lidar_age_ms, speed_check, heading_check,
                     gated_ratio, cov_trace, p=P, pose_usable=False,
                     input_invalid=False):
    """综合判定定位完整性。返回 (trustworthy: bool, reasons: list[str])。

    ⚠️ 返回值语义（关键，勿误读）：``trustworthy`` = **定位结果仍可用于驾驶**，
    而不是"零告警"。两源不对称：GPS 只给速度/航向，lidar/SLAM pose 才给
    位置。GPS 单丢=冗余生效 trustworthy True；lidar 丢且无可用 pose=无位置
    量测 critical（fail-closed，r157 口径）；pose 可用时 lidar_stale 只是
    冗余切换。reasons 如实列出失效源。

    判定顺序即优先级：源全丢 > 源不一致 > 滤波器不健康。
    ``reasons`` 是**全部**命中的原因（便于诊断），不只是第一个。
    """
    reasons = []

    gps_ok = (gps_age_ms is not None and math.isfinite(gps_age_ms)
              and 0.0 <= gps_age_ms <= p["source_stale_ms"])
    lidar_ok = (lidar_age_ms is not None and math.isfinite(lidar_age_ms)
                and 0.0 <= lidar_age_ms <= p["source_stale_ms"])
    position_ok = lidar_ok or pose_usable

    if not gps_ok and not position_ok:
        reasons.append(REASON_ALL_SOURCES_LOST)
    else:
        if not gps_ok:
            reasons.append(REASON_GPS_STALE)
        if not lidar_ok:
            reasons.append(REASON_LIDAR_STALE)
    if input_invalid:
        reasons.append(REASON_INVALID_INPUT)

    # 交叉校验只在两源都可用时才有意义（单源无从互校）；两源都在却
    # 没判成 = 弃权进 reasons（非 critical），不再冒充 ok
    if gps_ok and lidar_ok:
        if speed_check is None:
            reasons.append(REASON_SPEED_CHECK_ABSTAIN)
        elif not speed_check["ok"]:
            reasons.append(REASON_SPEED_MISMATCH)
        if heading_check is None:
            reasons.append(REASON_HEADING_CHECK_ABSTAIN)
        elif not heading_check["ok"]:
            reasons.append(REASON_HEADING_MISMATCH)

    # 负 cov/负占比 = 滤波器/记账已坏，不是"很健康"（与 C 侧同口径；
    # gated_ratio 输入为调用方滑动窗占比，窗记账在 C 侧 loc_gated_window_ratio）
    if gated_ratio is None:
        # 全源丢失时不报弃权噪声，与交叉弃权同口径（⑫ R4）
        if gps_ok or position_ok:
            reasons.append(REASON_GATED_RATIO_ABSTAIN)
    elif (not math.isfinite(gated_ratio) or gated_ratio < 0.0
          or gated_ratio > p["gated_ratio_max"]):
        reasons.append(REASON_FILTER_GATED)
    if cov_trace is None:
        if gps_ok or position_ok:
            reasons.append(REASON_COVARIANCE_ABSTAIN)
    elif (not math.isfinite(cov_trace) or cov_trace < 0.0
          or cov_trace > p["cov_trace_max"]):
        reasons.append(REASON_COVARIANCE_GROWN)

    critical = [r for r in reasons if r in CRITICAL_REASONS]
    # lidar_stale 仅在无可用 pose 时 critical；pose 接管时是冗余切换
    if position_ok:
        critical = [r for r in critical if r != REASON_LIDAR_STALE]
    return (len(critical) == 0), reasons


def should_escalate(reasons_history, dt_s, p=P):
    """去抖：连续不一致累计超过 disagree_dwell_s 才升级为降级。

    单帧不一致可能是量化噪声 / 消息对齐抖动；直接用会把正常场景打成降级。
    与 degrade_ladder 的心跳去抖（timeout_since + 150ms 确认）同一手法。
    """
    if not reasons_history:
        return False
    return len(reasons_history) * dt_s >= p["disagree_dwell_s"]


# ── 场景 ──────────────────────────────────────────────────────────────
def scenario_healthy():
    """两源一致、滤波健康 → 必须判 ok。"""
    return assess_integrity(
        gps_age_ms=20.0, lidar_age_ms=20.0,
        speed_check={"ok": True}, heading_check={"ok": True},
        gated_ratio=0.0, cov_trace=1.0)


def scenario_gps_lost():
    """GPS 丢、LiDAR 在 → 单源降级（gps_stale），但**不是** all_sources_lost，
    且不应做交叉校验（单源无从互校）→ 不得报 mismatch。"""
    return assess_integrity(
        gps_age_ms=5000.0, lidar_age_ms=20.0,
        speed_check=None, heading_check=None,
        gated_ratio=0.0, cov_trace=1.0)


def scenario_all_sources_lost():
    """两源全丢 → all_sources_lost（critical）。"""
    return assess_integrity(
        gps_age_ms=5000.0, lidar_age_ms=5000.0,
        speed_check=None, heading_check=None,
        gated_ratio=None, cov_trace=None)


def scenario_speed_mismatch():
    """两源都在但速度差得离谱（LiDAR 说 15、GPS 说 3）→ mismatch。"""
    sc = check_speed_agreement(15.0, 0.0, 0.0, 0.0, 1.0, 3.0)
    return assess_integrity(
        gps_age_ms=20.0, lidar_age_ms=20.0,
        speed_check=sc, heading_check=None,
        gated_ratio=0.0, cov_trace=1.0)


def scenario_filter_gated():
    """观测被 χ² 大量拒绝 → 滤波器没在跟踪（_gated_count 那个 TODO）。"""
    return assess_integrity(
        gps_age_ms=20.0, lidar_age_ms=20.0,
        speed_check={"ok": True}, heading_check={"ok": True},
        gated_ratio=0.9, cov_trace=1.0)


# ── 自检 ──────────────────────────────────────────────────────────────
def check_rules():
    """规则自洽性：原因码集合与 critical 集合一致、阈值合法。"""
    fails = []
    for key, val in P.items():
        if not isinstance(val, (int, float)) or val <= 0:
            fails.append(f"threshold '{key}' must be positive, got {val}")
    if not set(CRITICAL_REASONS).issubset({
            REASON_ALL_SOURCES_LOST, REASON_LIDAR_STALE, REASON_INVALID_INPUT,
            REASON_SPEED_MISMATCH, REASON_HEADING_MISMATCH,
            REASON_FILTER_GATED, REASON_COVARIANCE_GROWN}):
        fails.append("CRITICAL_REASONS contains an unknown reason code")
    # GPS 单丢=冗余生效不 critical；lidar 单丢无 pose=无位置量测 critical
    if REASON_GPS_STALE in CRITICAL_REASONS:
        fails.append("gps staleness alone must NOT be critical (lidar redundancy)")
    if REASON_LIDAR_STALE not in CRITICAL_REASONS:
        fails.append("lidar staleness without pose must be critical (fail-closed)")
    return fails


def run_all():
    failures = list(check_rules())

    ok, reasons = scenario_healthy()
    if not ok or reasons:
        failures.append(f"healthy case must be ok with no reasons, got ok={ok} {reasons}")

    ok, reasons = scenario_gps_lost()
    # 单源陈旧 = 冗余生效：定位仍可信（trustworthy），但必须如实报出该源已失效
    if not ok:
        failures.append("GPS loss with LiDAR alive must stay trustworthy "
                        "(redundancy working)")
    if REASON_ALL_SOURCES_LOST in reasons:
        failures.append("GPS loss alone must NOT be all_sources_lost (LiDAR still available)")
    if REASON_GPS_STALE not in reasons:
        failures.append(f"GPS loss must report gps_stale, got {reasons}")
    if REASON_SPEED_MISMATCH in reasons or REASON_HEADING_MISMATCH in reasons:
        failures.append("single source must not be cross-checked (no second source to compare)")

    # lidar 单丢无 pose → critical；有 pose 接管 → 冗余
    ok, reasons = assess_integrity(20.0, 5000.0, None, None, 0.0, 1.0)
    if ok or REASON_LIDAR_STALE not in reasons:
        failures.append(f"lidar loss without pose must be critical, got {ok} {reasons}")
    ok, reasons = assess_integrity(20.0, 5000.0, None, None, 0.0, 1.0,
                                   pose_usable=True)
    if not ok:
        failures.append(f"lidar loss with usable pose must stay trustworthy, got {reasons}")
    ok, reasons = assess_integrity(20.0, 20.0, {"ok": True}, {"ok": True},
                                   float("nan"), float("nan"))
    if ok:
        failures.append("NaN gated/cov must be critical, not healthy")
    ok, reasons = assess_integrity(20.0, 20.0, {"ok": True}, {"ok": True},
                                   -0.1, -5.0)
    if ok:
        failures.append("negative gated/cov must be critical, not healthy")

    ok, reasons = scenario_all_sources_lost()
    if ok or REASON_ALL_SOURCES_LOST not in reasons:
        failures.append(f"both sources lost must be critical, got ok={ok} {reasons}")
    if REASON_GATED_RATIO_ABSTAIN in reasons or REASON_COVARIANCE_ABSTAIN in reasons:
        failures.append(f"all-lost must not report abstain noise, got {reasons}")
    # cov 缺席 = 健康度证据缺席，弃权显形不冒充协方差小
    ok, reasons = assess_integrity(20.0, 20.0, {"ok": True}, {"ok": True}, 0.0, None)
    if not ok or REASON_COVARIANCE_ABSTAIN not in reasons or REASON_OK in reasons:
        failures.append(f"cov abstain must surface, got {ok} {reasons}")

    ok, reasons = scenario_speed_mismatch()
    if ok or REASON_SPEED_MISMATCH not in reasons:
        failures.append(f"speed mismatch must be critical, got ok={ok} {reasons}")

    ok, reasons = scenario_filter_gated()
    if ok or REASON_FILTER_GATED not in reasons:
        failures.append(f"filter gating must be critical, got ok={ok} {reasons}")

    # 弃权进 reasons 且非 critical：两源都在、低速没判成，不得报 ok
    ok, reasons = assess_integrity(20.0, 20.0, None, None, None, 1.0)
    if (not ok or REASON_SPEED_CHECK_ABSTAIN not in reasons
            or REASON_HEADING_CHECK_ABSTAIN not in reasons
            or REASON_GATED_RATIO_ABSTAIN not in reasons
            or REASON_OK in reasons):
        failures.append(f"abstain must surface in reasons, got {ok} {reasons}")
    # 低速时不做速度/航向比对（位置差分被噪声主导）
    if check_speed_agreement(1.0, 0.0, 0.9, 0.0, 1.0, 0.5) is not None:
        failures.append("speed check must abstain below min_speed_for_check_mps")
    # 缺一源 → 无法判定（None），不是"通过"
    if check_speed_agreement(10.0, 0.0, None, None, 1.0, 10.0) is not None:
        failures.append("speed check must abstain when a source is missing")

    # 去抖：单帧不一致不该立刻升级
    if should_escalate([REASON_SPEED_MISMATCH], dt_s=0.05):
        failures.append("a single disagreeing frame must not escalate (debounce)")
    if not should_escalate([REASON_SPEED_MISMATCH] * 25, dt_s=0.05):
        failures.append("sustained disagreement (>1s) must escalate")

    # 基线窗差分：未攒满/停顿过久弃权，锚点取最新合格样本
    hist = [(i * 1.0, 0.0, i * 0.05) for i in range(11)]  # 0..0.5s
    if pick_check_anchor(hist, 0.2) is not None:
        failures.append("baseline under min must abstain")
    anchor = pick_check_anchor(hist, 0.5)
    if anchor is None or abs(anchor[2] - 0.25) > 1e-9:
        failures.append(f"anchor must be newest sample >=min old, got {anchor}")
    if pick_check_anchor(hist, 1.2) is not None:
        failures.append("baseline older than max must abstain")
    # 幻影速度回归：驻停 ±0.15m 噪声，基线差分必须弃权；
    # 相邻帧差分（0.3m / 突发处理 dt 5ms = 60m/s）是旧误报形态
    still = [((0.15 if i % 2 else -0.15), 0.0, i * 0.05) for i in range(11)]
    anchor = pick_check_anchor(still, 0.5)
    if anchor is None or check_speed_agreement(
            0.15, 0.0, anchor[0], anchor[1], 0.5 - anchor[2], 0.0) is not None:
        failures.append("standstill noise over baseline must abstain")
    # 真不一致仍可检：基线差分 15m/s vs GPS 3m/s
    moving = [(i * 0.75, 0.0, i * 0.05) for i in range(11)]
    anchor = pick_check_anchor(moving, 0.5)
    sc = check_speed_agreement(7.5, 0.0, anchor[0], anchor[1],
                               0.5 - anchor[2], 3.0)
    if sc is None or sc["ok"]:
        failures.append("true speed mismatch over baseline must still judge")

    # 角度归一化正确性
    if abs(_angle_diff(0.0, 2.0 * math.pi - 0.1) - 0.1) > 1e-9:
        failures.append("_angle_diff must wrap across the ±pi boundary")
    return failures


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run-all", action="store_true", help="场景 + 自检")
    ap.add_argument("--check-rules", action="store_true", help="仅规则自洽性")
    args = ap.parse_args()

    if args.check_rules:
        fails = check_rules()
        for f in fails:
            print(f"  FAIL {f}")
        print(f"localization rules: {'FAIL' if fails else 'OK'}")
        return len(fails)

    print("── 定位完整性交叉校验（trustworthy = 定位仍可用于驾驶）──")
    for name, fn in (("healthy              ", scenario_healthy),
                     ("gps_lost             ", scenario_gps_lost),
                     ("all_sources_lost     ", scenario_all_sources_lost),
                     ("speed_mismatch       ", scenario_speed_mismatch),
                     ("filter_gated         ", scenario_filter_gated)):
        ok, reasons = fn()
        print(f"  {'ok  ' if ok else 'DEGRADE'} {name} reasons={reasons or ['none']}")

    failures = run_all()
    for f in failures:
        print(f"  FAIL {f}")
    print(f"\n结果: {'PASS' if not failures else 'FAIL'} ({len(failures)} 项失败)")
    return len(failures)


if __name__ == "__main__":
    sys.exit(main())
