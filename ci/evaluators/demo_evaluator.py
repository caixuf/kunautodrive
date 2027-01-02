#!/usr/bin/env python3
"""Run and score the FlowEngine demo from observable runtime data.

The evaluator samples /tmp/flow_topology.json while scripts/demo.sh is running
and turns visual complaints such as collision, lane departure, stuck vehicle,
and missing topic data into repeatable PASS/FAIL checks.
"""

from __future__ import annotations

import argparse
import collections
import contextlib
import json
import math
import os
import re
import select
import signal
import statistics
import subprocess
import sys
import time
import uuid
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]  # ci/evaluators/ → 项目根
DEFAULT_JSON = Path("/tmp/flow_topology.json")
LAUNCHER_STDERR = Path("/tmp/flow_launcher_stderr.txt")
PIPELINE_JSON = ROOT / "config" / "pipeline.json"
EVALUATION_SCHEMA_VERSION = 1

# ⑫ R13：tor 遥测值域单源。状态集与生产者 tor_manager_node.c 的
# tor_state_name / l3_edr_tor_state_code 逐字一致（OFF/ACTIVE/
# TOR_REQUESTED/DRIVER_TAKEOVER/MRM）；生产者从不发 "L3_ACTIVE"，
# 旧健康定义接受它等于接受垃圾状态冒充健康。countdown 生产者
# 钳 >= 0 且仅 TOR_REQUESTED 时非零；mrm.active 与 state==MRM
# 同一 JSON 发布、target_speed 有限非负。提取面与判定面共用
# 本单源，域外值显形 invalid，不 str() 强转入账。
_TOR_STATES = frozenset({
    "OFF", "ACTIVE", "TOR_REQUESTED", "DRIVER_TAKEOVER", "MRM",
})
_TOR_COUNTDOWN_MAX_S = 3600.0
_MRM_TARGET_SPEED_MAX_MPS = 55.0
# ⑫ R14：tor 转移边全集与生产者 TOR_TRANSITIONS 表逐边一致
# （含自环；MRM->ACTIVE / DRIVER_TAKEOVER->ACTIVE 是生产者
# RESET 边，声明终局时另有更严的终态保持判定覆盖）。观测
# 序列出现表外边（OFF->TOR、ACTIVE->TAKEOVER 跳过 TOR、
# TOR->OFF、ACTIVE->OFF 等）= 拼凑/垃圾遥测。首个 tor 帧
# 只许 OFF/ACTIVE（启动形态），中途状态凭空出现同理。
_TOR_EDGES = {
    "OFF": frozenset({"OFF", "ACTIVE"}),
    "ACTIVE": frozenset({"ACTIVE", "TOR_REQUESTED", "MRM"}),
    "TOR_REQUESTED": frozenset(
        {"TOR_REQUESTED", "DRIVER_TAKEOVER", "MRM", "ACTIVE"}),
    "DRIVER_TAKEOVER": frozenset({"DRIVER_TAKEOVER", "ACTIVE"}),
    "MRM": frozenset({"MRM", "OFF", "ACTIVE"}),
}
# TOR->MRM 超时守卫采样容忍：生产者倒计时耗尽同 tick 转移，
# 评估器采样间隔 0.25s，末个 TOR 样本 countdown 本应贴近 0；
# 系统故障（degrade>0）是另一条合法 MRM 入边，不受此限。
# 2.5s 是给稀疏采样/单测夹具的明说容忍，不是超时语义本身。
_TOR_TIMEOUT_GUARD_MAX_CD_S = 2.5
# ⑫ R15 countdown 过程界：采样间隔 0.25s，相邻 TOR 帧
# countdown 降幅超过帧时基 + 稀疏容忍 2.5s（无时基时只
# 容忍 2.5s）= 跳变拼凑（10->2.4 一帧喂满足超时守卫）；
# countdown 精确冻结超过 8 帧（约 2s）= 遥测/生产者冻结，
# 冻结后跳变到低位同样不证明倒计时过程。MRM 完成守卫
# 对齐生产者 settle 口径（|speed|<0.1 保持 mrm_settle_s
# 默认 1.5s）：OFF 前须有 >=4 个连续 MRM 停稳样本
# （0.25s 采样约 0.75-1.0s）且 OFF 帧仍停稳，0.9 一帧
# 即 OFF 是未完成先关机。OFF 后 degrade/odd 内容回退只
# 容忍孤立单帧闪烁（真跑 OFF 段多次非连续单帧闪烁
# 形态），连续多帧回退后末帧恢复是 ever-observed 拼凑。
_TOR_COUNTDOWN_MAX_DROP_S = 2.5
_TOR_COUNTDOWN_FREEZE_MAX_FRAMES = 8
# ⑫ R16 容忍界聚合：单步容忍逐帧顶格 = 聚合无界（每帧
# 降 2.5s、四帧走完 10s 倒计时，采样跨度仅 0.75s）。
# TOR 段总降幅须与时基总跨度对账，聚合容忍固定 2.5s
# 不随帧数放大；时基在场时单步界随 dt 收紧（dt+0.75，
# 稀疏 dt=2.5 降 2.5 合法、密集 dt=0.25 降 2.5 拼凑）；
# 无时基按名义采样 0.25s/帧对账聚合。近冻结按速率判：
# >=3s 窗口降幅 < 窗口时长 15%（epsilon 微漂/0.01 每帧
# 与精确冻结同形）；帧时基间隔 >5s 空洞、整段倒退
# （>=3 步负 dt 或总跨度 <-1s，单帧墙钟抖动除外）
# 判 INCONCLUSIVE。settle 时基在场时停稳样本到 OFF
# 跨度须 >=0.75s（4 样本名义跨度，同刻四帧不算保持）。
_TOR_COUNTDOWN_AGGREGATE_TOL_S = 2.5
_TOR_COUNTDOWN_STEP_TOL_S = 0.75
_TOR_COUNTDOWN_NOMINAL_DT_S = 0.25
_TOR_COUNTDOWN_NEAR_FREEZE_MIN_SPAN_S = 3.0
_TOR_COUNTDOWN_NEAR_FREEZE_RATE = 0.15
_TOR_FRAME_MAX_GAP_S = 5.0
_MRM_SETTLE_SPEED_MAX_MPS = 0.1
_MRM_SETTLE_MIN_FRAMES = 4
_MRM_SETTLE_MIN_SPAN_S = 0.75
_OFF_CONTENT_FLICKER_MAX_FRAMES = 1
# R16 联合闪烁界：真跑 OFF 段 degrade/odd 分通道闪烁可
# 相邻成联合连续 2 帧（r157 frame98/99 实锤），联合段
# 界取 2；交替回退整段靠密度界抓（OFF 段 >=8 帧且
# 联合坏帧占比 >=50%），真实闪烁密度约 6/75。
_OFF_JOINT_FLICKER_MAX_RUN = 2
_OFF_JOINT_FLICKER_MAX_DENSITY = 0.5
# ⑫ R17 容忍界跨段/窗口/区间聚合：聚合容忍按 TOR 段
# 发放时切段即放大（1 帧 ACTIVE 切三段、每段吃满
# +2.5s，10s 倒计时约 3s 走完）；生产者重入 TOR 时
# countdown 重置到配置值，续段入口承接旧值本身即与
# 生产者语义矛盾。OFF 密度按整段算可被尾部好帧稀释
# （局部交替回退 + 40 帧好尾巴），密度须按滑动窗口
# 判；真实闪烁约 6/75、窗口 16 内至多约 4 坏帧，
# 窗口界取 8 帧 >=4 / 16 帧 >=5 留余量，长段整体
# 密度 >15%（真实约 8%）同判。settle 跨度只看首尾
# 端点时同刻样本 + OFF 晚到、中间空洞/时基倒退都
# 能冒充保持时长：停稳证据须区间完整——时基单调
# （单步倒退 >1s 或多次倒退判无据）、相邻间隔
# <=1.0s（名义采样 0.25s 的 4 倍）、覆盖跨度
# （每间隔至多计 0.5s）>=0.75s。
_TOR_COUNTDOWN_REENTRY_TOL_S = 0.5
_MRM_SETTLE_MAX_GAP_S = 1.0
_MRM_SETTLE_COVER_CAP_S = 0.5
_OFF_JOINT_FLICKER_WINDOWS = ((8, 4), (16, 5))
_OFF_JOINT_FLICKER_LONG_MIN_FRAMES = 32
_OFF_JOINT_FLICKER_LONG_MAX_DENSITY = 0.15
# ⑫ R18 容忍界封顶/悬崖/密度：重入容忍随入段间隔
# 无封顶时把 ACTIVE->入口间隔拉到 8s，入口 cd=2.6
# 承接旧值照 PASS，间隔本身成了容忍发放机；容忍
# 封顶 2.5s（超时守卫容忍量级），段界时基须单调
# （前段末帧/入段前帧/入口帧倒退 >0.75s 判无据，
# 0.75 留墙钟抖动余量，实测单帧负抖动约 0.64s）。
# OFF 密度三档悬崖（窗口 8/16、长段 >=32、短段
# 40%）之间 BGGG 29 帧（24%）、BGGGG 31 帧（19%）
# 整段回退照 PASS：改全窗口统一界——任一 >=8 帧
# 窗口坏帧 > 2 + 15% 窗口长（8 帧 >=4、16 帧 >=5
# 与 R17 同界，长窗口连续收紧无悬崖；真实闪烁
# 窗口超额至多约 1.9），整体密度界下探到 >=16 帧
# >15% / >=10 帧坏帧 >=3 且 >20%。settle 覆盖
# 每间隔计 0.5s 时 dt=1.0 稀疏样本（名义密度
# 1/4）照样凑满覆盖：覆盖计 cap 收紧 0.375s
# （名义间隔 1.5 倍）、相邻间隔 <=0.75s、平均
# 间隔 <=0.5s（密度至少名义一半），覆盖按时基
# 高水位推进计（倒退后重走不重复计覆盖），单步
# /累计倒退容忍封顶 0.75s。
_TOR_COUNTDOWN_REENTRY_TOL_MAX_S = 2.5
_TOR_SEGMENT_BOUNDARY_BACK_TOL_S = 0.75
_OFF_JOINT_FLICKER_WINDOW_ALLOWANCE = 2.0
_OFF_JOINT_FLICKER_WINDOW_RATE = 0.15
_OFF_JOINT_FLICKER_MID_MIN_FRAMES = 16
_OFF_JOINT_FLICKER_SHORT_MIN_FRAMES = 10
_MRM_SETTLE_MAX_GAP_R18_S = 0.75
_MRM_SETTLE_COVER_CAP_R18_S = 0.375
_MRM_SETTLE_MAX_MEAN_GAP_S = 0.5
_MRM_SETTLE_BACK_TOL_S = 0.75
# ⑫ R19 容忍叠加总预算/门禁开关/重复样本：聚合容忍
# 2.5s 与超时守卫容忍 2.5s 是同一采样不确定性的两种
# 解释，串联吃满时 cd10 密集帧 5s 走到 2.5 即 MRM、
# 超时提前 5s 照 PASS——聚合超额（总降幅-时基跨度）
# 与出口剩余 countdown 合计不得超过一份 2.5s 预算；
# 出口剩余还须与出口采样间隔对账（prev cd 是倒计时
# 到耗尽的剩余量，密集间隔 0.25s 下 prev=2.5 等于
# MRM 在耗尽前 2.25s 触发，步界 dt+0.75 同口径）。
# OFF 闪烁门禁旧口径只看末帧 loc：整段回退后末帧
# loc 恢复一帧即整段豁免、loc 缺席同样关门禁——改按
# loc 清除后缀切段，清除点之前的回退照常计数，无
# 清除证据（loc 缺席/未恢复）不豁免；坏帧还按时间
# 加权（2 坏帧跨 50s 帧数密度 10% 却回退整段时长）。
# settle 重复时间戳稀释平均间隔：密度/覆盖按去重
# 时间戳另算一份，同刻复制样本不发放密度。
# ⑫ R20 证据缺席/微扰复制封口（评估器容差契约）：
# OFF 时间加权旧口径以整段时基全在场为前提，删任意
# 一帧好帧 t_demo 即整段退回帧数密度放行——与 loc
# 缺席关门禁同型。改保守归属：坏帧覆盖计到下一个
# 在场时基锚点，坏帧自身缺时基按前后锚点整段计，
# 锚点缺席（覆盖时长无界）判 INCONCLUSIVE 点名；
# 全程无时基的登记夹具保留帧数口径。settle 去重
# 只去同刻时 1ms 孪生帧把稀疏三簇平均间隔稀释到
# 界内——distinct 前按 <=0.1s 聚类合并近同刻簇，
# 簇代表取簇首锚点（密集 dt=0.04 阶梯不整段并簇）。
# ⑫ R21 相邻通道封口：eps 取评审建议 0.05-0.1
# 上沿 0.1s，0.06/0.09s 偏移孪生帧同簇（阈值外
# 稀释封口）；簇尾真实采样时长计入 distinct
# 覆盖，dt=0.04 阶梯不因锚点截尾误杀。OFF 时间
# 占比分母旧口径 max-min 可被单帧远未来/远过去
# 时基灌大稀释（坏覆盖 50s 占比压到 <15% 照
# PASS）：分母改按相邻在场锚点间隔逐段记账，
# 每间隔记账帽按段内密集端采样尺度（正间隔
# 10 分位 x4，夹在 2.5-10s：名义 0.25s 采样帽
# 2.5s、均匀稀疏采样帽随尺度放大不误杀，孤立
# 远锚/少数稀疏尾巴抬不高帽），未观测空洞不
# 发放好时长；
# 间隔跳变（>5s 且 >8 倍段内中位正间隔，与 TOR
# 帧空洞界同量级；均匀稀疏采样中位数随之放大
# 不触发）判 INCONCLUSIVE 点名跳变帧，孤立远端
# 锚点不灌大分母、也不证明空洞内内容保持。
_OFF_TIME_BAD_MAX_DUR_S = 2.0
_MRM_SETTLE_CLUSTER_EPS_S = 0.1
_OFF_TIME_CREDIT_CAP_S = 2.5
_OFF_TIME_CREDIT_CAP_MAX_S = 10.0
_OFF_TIME_CREDIT_P10_MULT = 4.0
_OFF_TIME_JUMP_MIN_S = 5.0
_OFF_TIME_JUMP_MEDIAN_MULT = 8.0


def _valid_float_domain(value, lo: float, hi: float) -> float | None:
    """遥测浮点字段值域单源：bool/非数值/非有限/域外一律 None。"""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    fvalue = float(value)
    if not math.isfinite(fvalue) or fvalue < lo or fvalue > hi:
        return None
    return fvalue


def runtime_topology_path() -> Path:
    return Path(os.environ.get("FLOW_TOPOLOGY_FILE", str(DEFAULT_JSON)))


def runtime_launcher_stderr_path() -> Path:
    return Path(os.environ.get("FLOW_LAUNCHER_STDERR", str(LAUNCHER_STDERR)))


def runtime_pipeline_path() -> Path:
    return Path(os.environ.get("FLOW_PIPELINE", str(PIPELINE_JSON)))


def validate_safety_evidence(evidence: object) -> list[str]:
    """Validate the v1 timeout-injection evidence contract for CI."""
    if not isinstance(evidence, dict):
        return ["safety evidence missing"]
    if evidence.get("schema_version") != 1:
        return ["safety evidence schema_version must be 1"]

    # 周期状态快照（L3-P0④，evidence_type="safety_state"）：非故障证据，校验其
    # 自洽性即可，不走 fault 契约。见 include/safety_evidence.h 的 periodic 语义。
    if evidence.get("evidence_type") == "safety_state":
        return validate_safety_state_evidence(evidence)

    fault = evidence.get("fault")
    degrade = evidence.get("degrade")
    action = evidence.get("action")
    if not isinstance(fault, dict) or not isinstance(degrade, dict) or not isinstance(action, dict):
        return ["safety evidence requires fault, degrade, and action objects"]
    if fault.get("id") != "raw_cmd_timeout" or fault.get("type") != "data_timeout":
        return ["safety evidence fault must identify raw_cmd_timeout/data_timeout"]
    if fault.get("component") != "safety_control" or fault.get("injected") is not True:
        return ["safety evidence must identify an injected safety_control fault"]
    if not isinstance(fault.get("injected_at_us"), (int, float)) or \
            not isinstance(fault.get("detected_at_us"), (int, float)) or \
            fault["detected_at_us"] <= fault["injected_at_us"]:
        return ["safety evidence must contain ordered injection/detection timestamps"]
    if degrade.get("level") != 3:
        return ["safety evidence timeout must transition to degrade L3"]
    if action.get("name") != "emergency_stop" or action.get("immediate_stop") is not True:
        return ["safety evidence timeout must record emergency_stop"]
    command = action.get("command")
    if not isinstance(command, dict) or command.get("throttle") != 0.0 or command.get("brake") != 1.0:
        return ["safety evidence emergency_stop must command throttle=0 and brake=1"]
    return []


def validate_safety_state_evidence(evidence: object) -> list[str]:
    """Validate a periodic safety state snapshot (evidence_type="safety_state").

    Non-fault evidence: it must still be self-consistent (schema, fault= none,
    not injected, degrade level in range, action object present with a command),
    but it carries no injection timestamps and is not required to be a fault.
    """
    if not isinstance(evidence, dict):
        return ["safety state evidence missing"]
    if evidence.get("schema_version") != 1:
        return ["safety state evidence schema_version must be 1"]
    fault = evidence.get("fault")
    if not isinstance(fault, dict) or fault.get("id") != "none":
        return ["safety state evidence must carry fault.id == 'none'"]
    if fault.get("injected") is not False:
        return ["safety state evidence must not be injected"]
    degrade = evidence.get("degrade")
    if not isinstance(degrade, dict) or degrade.get("level") not in (0, 1, 2, 3):
        return ["safety state evidence degrade.level must be 0..3"]
    action = evidence.get("action")
    if not isinstance(action, dict) or not isinstance(action.get("command"), dict):
        return ["safety state evidence requires action.command"]
    return []


def _git_revision() -> str | None:
    """Return the evaluated source revision without making git a hard dependency."""
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=ROOT,
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return None
    revision = proc.stdout.strip()
    return revision or None


def build_evaluation_payload(
    *,
    summary: dict,
    result: str,
    failures: list[str],
    warnings: list[str],
    samples: list[dict],
    npc_trajectories: dict[str, list[dict]],
    safety_evidence: dict | None,
    scenario_file: str | None,
    mode: str = "closed_loop",
    run_id: str | None = None,
) -> dict:
    """Build the stable v1 result envelope while preserving legacy fields.

    ``summary`` remains available for existing baselines and ``metrics`` is the
    canonical location for new consumers. The sampled traces stay unchanged so
    incident analysis and model promotion do not need a second data format.
    """
    scenario = str(summary.get("scenario", "") or "")
    scenario_id = Path(scenario_file).stem if scenario_file else scenario
    return {
        "schema_version": EVALUATION_SCHEMA_VERSION,
        "run": {
            "run_id": run_id or uuid.uuid4().hex,
            "mode": mode,
            "scenario_id": scenario_id,
            "scenario_file": scenario_file,
            "git_commit": _git_revision(),
            "generated_at_unix_s": time.time(),
        },
        "scenario": scenario,
        "result": result,
        "failures": failures,
        "warnings": warnings,
        "metrics": summary,
        "summary": summary,
        "safety_evidence": safety_evidence,
        "samples": samples,
        "npc_trajectories": npc_trajectories,
    }


TOPIC_MIN_FREQ = {
    "vehicle/state": 15.0,
    "sensor/lidar": 15.0,
    "sensor/gps": 7.0,
    "fusion/localization": 17.0,  # 名义 20Hz, FlowCoro 协程事件驱动有 ~7% OS 调度抖动,
                                  # 17Hz 给 15% soft real-time 容差（业界标准）。
                                  # 旧值 19Hz (95% 名义) 过严，实测 18.6Hz 即 FAIL。
    "planning/trajectory": 5.0,
    "control/raw_cmd": 10.0,
    "control/cmd": 10.0,
}

# Minimum expected publish frequency for inference/trajectory when inference_node is active.
INFERENCE_TOPIC_MIN_FREQ = 5.0

# Shadow inference output files written by torch_sidecar.py / tiny_sidecar.py.
SHADOW_INFERENCE_FILES = [
    Path("/tmp/flow_torch_inference.json"),
    Path("/tmp/flow_tiny_inference.json"),
]

# Thresholds for shadow_delta = inference_speed - planning_speed (m/s).
SHADOW_DELTA_WARN = 2.0   # |delta| > this → WARN
SHADOW_DELTA_FAIL = 5.0   # |delta| > this → FAIL
SHADOW_SETTLED_MIN_SAMPLES = 20

# ── Task 5：分层识别率 / 预警提前量阈值 ──
# 真值实体（flowsim scene.entities）与感知障碍（scene.obstacles）匹配距离阈值。
# 同帧同位置的 truth 与 perceived 距离 ≤ 此值视为"识别成功"。
PERCEPTION_MATCH_DIST_M = 3.0
# 单类型识别率低于此阈值 → WARN（提示该类型感知能力下降）。
PERCEPTION_RATE_WARN = 0.80
# 单类型识别率低于此阈值 → FAIL（明显漏检，影响安全）。
PERCEPTION_RATE_FAIL = 0.50
# TTC 临界阈值：forward gap / ego_speed 低于此值视为"碰撞风险临界事件"，
# 用于计算预警提前量（系统在临界事件发生前多久就检测到了该障碍）。
TTC_CRITICAL_S = 3.0
# 预警提前量低于此阈值 → WARN（感知/规划反应过晚）。
WARNING_LEAD_WARN_S = 1.0
# 预警提前量低于此阈值 → FAIL（系统几乎无预警，紧急刹车）。
WARNING_LEAD_FAIL_S = 0.3
# ACC 期望间距参数 —— 必须与 behavior_planner_node.cpp 的 acc_* 默认值一致。
# 门禁用它把"跟车间距够不够"变成随车速伸缩的判据，而不是固定 5m。
ACC_STANDOFF_M = 5.0
ACC_TIME_HEADWAY_S = 1.5

# ── 险情 / 舒适性门禁（L3-P0② 落地）：把"险些相撞"与"坐得难受"变成 FAIL ──
# 背景（2026-10-02 现状体检）：min_ttc_s / critical_event_count / comfort_jerk_*
# 都只进报告，没有任何 FAIL 判定 —— 默认 straight_road 实测 min TTC 0.124s、
# 4 次 critical，门禁照样 PASS。"险些相撞"从未阻断过合并。
# 阈值分两层：
#   · 单帧硬线（TTC_MIN_ABS_S）：任一时距跌到 ~0.1s 以下 = 门禁失效前的最后一刻，
#     是法规意义的事故风险，不分场景一律 FAIL，不可被 pass_criteria 放宽。
#   · 场景线（TTC_MIN_WARN_S / CRITICAL_EVENT_MAX_FAIL）：默认编排的正常跟车
#     也会短暂擦到 3s 临界线（实测算出的 critical 含起步/汇入的低速段），
#     故默认只在"高速且极小 TTC"上升级为 FAIL；直道等本应无险情的场景在
#     suite 里用更严的门槛，把体检发现的 0.124s 直接判红。
# 豁免：与跟车间距门禁同源 —— 机动帧（变道/超车/掉头/泊车）横向穿越相邻车道，
# 几何上的 TTC 不是本车道时距指标，且低速换挡期 TTC=（小间距/小速度）无意义。
TTC_MIN_ABS_S = 0.10                 # 单帧硬线，任何场景不可放宽
TTC_MIN_WARN_S = 0.30                # 默认场景告警线
TTC_MIN_FAIL_S = 0.15                # 默认场景 FAIL 线（仅当车速 ≥ 高速门限）
TTC_CRITICAL_SPEED_FLOOR_MPS = 8.0   # 高速门限：低于此车速的极小 TTC 只 WARN
CRITICAL_EVENT_MAX_FAIL = 10         # critical 事件数硬上限，超过了就不是"正常跟车"
WARNING_LEAD_CRITICAL_MIN = 3          # 预警提前量门禁仅在前 N 个 critical 事件上判，
                                       # 消除事件匹配噪声（远处某辆车的首次检测）对
                                       # 最小提前量的污染（见 score() 内注释）
# 舒适性：jerk（m/s³）。ISO 2631 舒适性一般 < 10；实测 straight_road 68.6（无门禁）。
COMFORT_JERK_MAX_WARN_MPS3 = 20.0    # 默认告警线
COMFORT_JERK_MAX_FAIL_MPS3 = 40.0    # 默认 FAIL 线
COMFORT_ACCEL_RMS_MAX_WARN_MPS2 = 3.0

# ── 判据形态：**连续几帧**超阈才算 FAIL，单帧极值只告警 ──────────────────
# 2026-10-24 实测（straight_road 三次 0.25s 采样）：巡航 jerk 的 max 在 9.9~16.1
# 之间抖（阈值 15.0 恰落在抖动中段 → 同一二进制三次跑分居阈值两侧），而 p95 稳定
# 在 0.6~1.1 —— 78 个巡航 jerk 帧里超阈 0~1 帧，且三次的峰值**都落在 t≈43.5s 的
# 减速起点**、每次都只有 1 帧。原因：jerk = |Δa|/Δt 在 0.25s 采样下把 1 m/s 的
# 速度抖动放大成 ~16 m/s³，刹车起点/换挡瞬态这类**单帧**事件轻松越过阈值。
# 而 ISO 2631 关心的是持续数秒的加权量 —— 单帧瞬态不是"坐着颠"。
# 故：FAIL 判**连续**超阈帧数（3 帧 ≈ 0.75s 持续），单帧冒尖只 WARN；
#    另留一条"野尖峰"硬线：单帧超过阈值的 SPIKE_FAIL_FACTOR 倍仍判 FAIL
#    （那不是刹车瞬态的量级，是真出事了）。
# 手法与长跑门禁的 LANE_KEEP_CONSEC_FAIL 同源。
COMFORT_JERK_CONSEC_FAIL_FRAMES = 3      # 连续超阈帧数达到它 → FAIL
COMFORT_JERK_SPIKE_FAIL_FACTOR = 3.0     # 单帧 > 阈值×它 → 仍判 FAIL

# 按场景名（scenario_file 的词干）给出的严门槛。含 None 的键视为"该键用默认值"。
# 例：straight_road 是纯直道，本应无任何险情，故把 TTC/舒适性收到体检发现的
# 数值以下。dict 形式便于后续把更多场景的分级门槛加进来。
SCENARIO_GATE_OVERRIDES: dict[str, dict] = {
    "straight_road": {
        "ttc_min_fail_s": None,          # 用默认 FAIL 线
        "ttc_min_warn_s": None,          # 用默认告警线
        "ttc_critical_speed_floor_mps": None,
        "critical_event_max_fail": 3,    # 直道不该有 4 次险情
        # 巡航 jerk（机动帧已豁免）：实测直道掉头场景 ~9.6 m/s³，ISO 舒适带 ~10。
        # 这里收到 15 作为"直道不该颠"的严线（体检报告的 68.6 是全帧含机动的旧值）。
        "jerk_max_fail_mps3": 15.0,
        "jerk_max_warn_mps3": 12.0,
    },
}


def _scenario_gate(scenario_id: str | None, key: str, default):
    """取某场景某键的门槛：override 里非 None 才覆盖，否则用 default。"""
    if not scenario_id:
        return default
    over = SCENARIO_GATE_OVERRIDES.get(scenario_id)
    if not over:
        return default
    value = over.get(key)
    return default if value is None else value


def resolve_jerk_fail_mps3(criteria: dict | None, scenario_id: str | None) -> float:
    """jerk FAIL 线的**唯一**解析入口（criteria > scenario override > 模块默认）。

    必须同源：门禁判"连续几帧超阈"要用它，compute_formal_metrics 数那个"连续几帧"
    也要用它。两处各写一遍就会重演 2026-10-23 那次"横向判据三处口径不一致"。
    """
    return float((criteria or {}).get(
        "jerk_max_fail_mps3",
        _scenario_gate(scenario_id, "jerk_max_fail_mps3", COMFORT_JERK_MAX_FAIL_MPS3)))


def _lane_idx(value) -> int:
    """车道索引：合法 0 必须保真（旧 int(x or -1) 把 0 变 -1），缺失/整型化失败回退 -1。"""
    if value is None or isinstance(value, bool):
        return -1
    try:
        return int(value)
    except (TypeError, ValueError):
        return -1

# ── 车道保持门禁（D2-06 判据落地）：盯权威车道级定位的越线 ──
# 判据取的是 localization/lane_match 的 (lane_id, offset)——esmini
# world_to_frenet 的权威解算，也是需求规格 D2-06 指定门禁要守的量。
# 评测器自算的 lane_error 是按 scene 几何现推的近似量，无法判定"规划的横向
# 参考改没改好"，故只作回退。
#
# 两条判据并存（实测差异见下）：
#   ① 车心越线（D2-06 原文）：|offset| > lane_width/2 − LANE_KEEP_MARGIN_M
#   ② 车身压线（本门禁主判据）：|offset| > lane_width/2 − LANE_KEEP_BODY_HALF_W_M
# 为什么必须加 ②：3.5 m 车道下 ① 的门限是 1.65 m，而实测"掉头后骑线"的
# |offset| ≈ 1.55 m —— 车心还在车道内，但 1.9 m 宽的车身已经压线。只用 ①
# 会出现"门禁全绿而车明显骑线"的盲区，正是这次要修的故障。
LANE_KEEP_MARGIN_M = 0.1          # 距车道线的安全余量（m，D2-06 原文）
LANE_KEEP_BODY_HALF_W_M = 0.9     # 半车宽（m）：车身贴线判据用
LANE_KEEP_CONSEC_WARN = 10        # 连续越线帧数（0.5s @20Hz）→ WARN
LANE_KEEP_CONSEC_FAIL = 30        # 连续越线帧数（1.5s）→ FAIL（骑线行驶而非过渡）
LANE_KEEP_RATIO_WARN = 0.10       # 越线帧占比 → WARN
LANE_KEEP_RATIO_FAIL = 0.30       # 越线帧占比 → FAIL
LANE_KEEP_MIN_COVERAGE = 0.50     # lane_match 有效帧占比低于此值则不判（只 WARN）

# ── D2-10 max_lane_offset_m gate (FR-CI-02 / NFR-04) ──
# Suite default = lane_width/2 - 0.1 (3.5 → 1.65). Measured offset Prefer
# planning/debug lane_match_offset; invalid lane_match frames do not count.
DEFAULT_LANE_WIDTH_M = 3.5
DEFAULT_MAX_LANE_OFFSET_M = DEFAULT_LANE_WIDTH_M / 2.0 - LANE_KEEP_MARGIN_M  # 1.65

# ── 横向目标跳变门禁（2026-10-22 超车摇摆）──
# 故障实测（straight_road，修复前，真实数据回放）：planning target_lane_offset
# 在相邻车道中心之间跳 63 次/45s = 1.40/s，跳变幅度中位 2.96m（车道宽 3.5m），
# control lat_err 中位 1.58m。修复后：0.11/s、幅度中位 0.03m、lat_err 中位 0.11m。
#
# ⚠ 这个判据**不是**为了替代压线判据，而是补一个更早、更准的定位信号：
#   同一批故障数据回放，压线判据也会 FAIL（554/554 帧压线，worst |off| 1.75m
#   = 车道半宽），但它是**后果**层面的判据 —— 只有当车真骑到线上才红，且无法
#   区分"目标在跳"与"控制器跟不住"。本判据直接指向根因层（planning 输出），
#   故障定位从"车压线"缩短到"规划目标不稳"。
#   注：早先短跑（30s）demo_evaluator 给 PASS 是采样窗口问题（该窗口内车尚未
#   骑到线上，只 3 帧触线 < 30 帧 CONSEC 阈值），不是判据本身失效。
#
# FAIL 阈值取"修复后健康值 ~5×、故障值 ~0.4×"，只拦持续高频阶跃。
TARGET_CHATTER_RATE_WARN = 0.30   # 目标跳变次数/秒 → WARN
TARGET_CHATTER_RATE_FAIL = 0.60   # → FAIL（需同时满足幅度条件）
TARGET_CHATTER_AMP_FAIL = 1.00    # 跳变幅度中位数下限 (m)，佐证"跳的是车道宽不是噪声"
TARGET_CHATTER_MIN_SPEED = 2.0    # 低于此速度不计（起步/停车附近目标本就会变）
TARGET_CHATTER_MIN_FRAMES = 10    # 样本太少不判（避免方差主导）

# ── 横向目标骑线门禁（2026-10-23 掉头/返程参考系反平行）──
# target_lane_offset 的定义就是"相对道路参考线的**车道中心**偏移"，所以任何一帧
# 它都必须落在车道网格上：所有车道中心相差整数倍 lane_width → 对 lane_width 取余
# 的相位恒定。出现骑线值（相位偏离）即说明该帧的横向目标不是一个合法车道中心。
#
# 2026-10-23 实测（straight_road 开场掉头）：planning 巡航分支直接写
# target = ego_d − llt_offset，而该式只在 ref 法向与 lanelet 法向**同向**时成立；
# 双向路返程半幅 / 掉头中段两者反平行，误差恰为 −2·llt_offset → 掉头段 target
# 扫到 +4.09~+4.22 m（该路车道中心只有 ±1.75/±5.25/±8.75/±12.25）。掉头窗口内
# 24/62 帧骑线；整段按本门禁口径（tol 0.5m）16/180 帧 —— 三次运行完全一致
# （确定性，不受 demo 混沌影响）。
#
# ⚠ 与 lateral_target_chatter 的分工：那条判"目标在跳"（只统计巡航帧、要求单次
#   幅度 > 半车道宽）；这条判"目标根本不是车道中心"（**全部帧，含机动帧**）。
#   掉头段的漂移每帧只走 0.07~1.45 m（< 半车道宽），chatter 结构上看不见；骑线
#   判据才抓得住。两条互补，都要留。
#
# ⚠ 本判据假定车道中心与 lane_width 网格对齐（合成 lanelet 场景成立）。真 lanelet
#   地图（map_file）下 lanelet 中心可与网格**有意**偏离 → 场景用
#   `pass_criteria.lateral_grid_tolerance_m: null` 关闭本条（该 key 走
#   `criteria = scenario.get("pass_criteria", {})` 这条既有通路，无需新增管线；
#   scenarioctl 只校验 pass_criteria 是 object，不拒未知 key）。
LATERAL_GRID_TOL_M = 0.5          # 相位偏离上限 (m)
LATERAL_GRID_MAX_RATIO = 0.05     # 骑线帧占比 → FAIL
LATERAL_GRID_MIN_FRAMES = 10      # 样本太少不判

# ── 控制层量化门禁（Phase 1.3）：病理性抖动 FAIL 阻断 ──
# 抓 bang-bang 转向（MPC 每帧翻符号）与 1-2Hz 横向极限环。
# 健康实测（straight_road 30s，2026-08-01）：yaw_rms≈0.02 rad/s、
# steer_flip≈0.0/s、steer_rms≈0.02/s。FAIL 阈值取健康值 ~10×，
# 只拦"每帧翻符号 / 持续高频抖动"这种不可能靠运气过去的现象。
# 旧实现只有 WARN：bang-bang 时 steer_flip≈9-10/s 也照样 PASS，
# 于是"修好后没复发"从没人验证过 —— 门禁抓不住已知故障 = 它的 PASS 不可信。
# WARN 阈值命名成常量，避免与 FAIL 阈值同写一处时漂移。
#
# ⚠️ steer **max 速率**单点无佐证时不构成 FAIL（2026-09-23 校准）：
# 该量测的是 flowsim 的物理前轮角 e.steer，而掉头时它被放开到 ±0.60 rad
# （physics.cpp：正常 0.25 rad/14°，掉头 steer_override 放宽到 0.60 rad/34°），
# 三把方向 lock-to-lock 扫角在一个采样间隔内 Δsteer≈0.9 rad 是机动本身的
# 动力学。实测默认编排 straight_road 同一份代码在 3.76~6.25/s 之间抖
# （sensor 编排峰值 4.53/s），而同期 rms 0.39~0.58（FAIL 线 1.6）、
# flips 0.06（FAIL 线 2.5，真 bang-bang 时 9~10）全程健康 —— 单点擦线
# 会让门禁在 PASS/FAIL 之间摇摆，那和"没门禁"一样不可信。
# 故 max 线保留 WARN，但 FAIL 需 steer_rate_rms > STEER_RATE_RMS_WARN 佐证
# （与 yaw 判据要求 yaw_rms 佐证同一先例，见 HEADING_FLIP_FAIL 注释）。

YAW_RMS_WARN = 0.35         # rad/s
YAW_MAX_WARN = 1.2          # rad/s
HEADING_FLIP_WARN = 1.2     # /s
HEADING_FLIP_WARN_MIN_YAW = 0.1  # rad/s，flip 佐证下界
STEER_RATE_RMS_WARN = 0.9   # /s
STEER_MAX_RATE_WARN = 3.0   # /s
STEER_FLIP_WARN = 1.0       # /s
YAW_RMS_FAIL = 0.6          # rad/s
YAW_MAX_FAIL = 2.0          # rad/s
HEADING_FLIP_FAIL = 3.0     # /s，且需 yaw_rms>0.2 佐证（弯道上 heading 单调变化不算）
STEER_RATE_RMS_FAIL = 1.6   # /s
STEER_MAX_RATE_FAIL = 6.0   # /s，需 steer_rate_rms > STEER_RATE_RMS_WARN 佐证才 FAIL（单点擦线只 WARN）
STEER_FLIP_FAIL = 2.5       # /s
# 实际最小间距低于期望间距的这个比例 → FAIL。取 0.5 是因为 ACC 有超调是
# 正常的，但掉到期望值一半以下意味着间距根本没被控制。
ACC_GAP_FAIL_RATIO = 0.5
# 真值实体 type → 分层类别映射（与 flowsim entity.h::EntityType 对齐）。
TRUTH_TYPE_VEHICLE = {"car", "truck", "suv"}
TRUTH_TYPE_VRU = {"pedestrian"}  # Vulnerable Road User
TRUTH_TYPE_INFRA = {"ego", "tl", "etc_gate"}  # 基础设施，不计入识别率

# 绿灯卡死检测的近邻窗口 (m)：只有 ego 在停止线前后这个范围内，才算"在等这盏灯"。
# 取 60m 与 planning 注入红绿灯虚拟墙的前瞻距离一致（planning_node.cpp dx_tl > 60 跳过）。
GREEN_STOP_NEAR_M = 60.0
TRUTH_LAYER_FOR_TYPE = {
    "car": "vehicle",
    "truck": "vehicle",
    "suv": "vehicle",
    "bus": "vehicle",
    "van": "vehicle",
    "pedestrian": "vru",
    "cyclist": "vru",
    "unknown_static": "static",
    "unknown": "static",
    "construction": "static",
    "cone": "static",
    "bollard": "static",
    "charger": "static",
    "pole": "static",
    "wheel_stop": "static",
}

# ── 感知可观测性：识别率分母的锥内化（2026-09-22）────────────────────
# 识别率的分母 = "这份 pipeline 的感知输入级能知道什么"。
#
# 旧口径（一律全部真值）对真实前向传感器结构性不公平：实测 urban_challenge
# （33 帧样本）真值 9.36 个/帧，落在 ego 前向 FOV + 量程锥内的只有 2.55 个/帧
# = 27.2%，而 ground_truth 模式把背后、800m 外的 actor 也直通 → 拿 1.000，
# sensor 模式无论多准都被压到 ~30% < PERCEPTION_RATE_FAIL，永远 FAIL。
#
# 但**不能无条件锥内化**：ground_truth 模式直接吃 vehicle/state 真值、没有 FOV
# 概念，强行按 120°/120m 筛会让"actor 全程在视锥外"的场景（city_comprehensive /
# multi_light 各只声明 1~2 辆车）分母归零 → 门禁从"虚满分"翻成"无法判定"。
# 故锥只在 perception.mode == "sensor" 时武装（pipeline_perception_spec）。
PERCEPTION_FOV_FALLBACK_DEG = 120.0
PERCEPTION_RANGE_FALLBACK_M = 120.0


def _shadow_inference_files() -> list[Path]:
    """Resolve sidecar files in the worker workspace when one is configured."""
    temp_dir = os.environ.get("FLOWENGINE_TEMP_DIR")
    if temp_dir:
        root = Path(temp_dir)
        return [
            root / "flow_torch_inference.json",
            root / "flow_tiny_inference.json",
        ]
    return SHADOW_INFERENCE_FILES


def _load_shadow_metrics() -> dict:
    """Read the latest shadow_delta and shadow speed MAE from any active sidecar file.

    The settled MAE is a hard gate only after enough settled samples exist.
    A run that never reaches the settled band is reported as inconclusive rather
    than failing on a transient/full-run error that the metric cannot explain.

    Returns a dict with latest delta, full MAE, gate MAE, sample count, and
    whether the gate is supported and has enough evidence.
    Sidecars predating the settled-sample field retain the full-MAE
    compatibility path; current inference_node sidecars are inconclusive
    until the settled sample count is large enough.
    """
    best_path: Path | None = None
    best_mtime = -1.0
    for path in _shadow_inference_files():
        try:
            mtime = path.stat().st_mtime
            if mtime > best_mtime:
                best_mtime = mtime
                best_path = path
        except FileNotFoundError:
            pass
    if best_path is None:
        return {
            "delta": None,
            "full_mae": None,
            "mae": None,
            "settled_n": 0,
            "gate_supported": True,
            "gate_ready": False,
        }
    try:
        with best_path.open("r", encoding="utf-8") as fh:
            data = json.load(fh)
        delta = data.get("shadow_delta")
        full_mae = data.get("shadow_speed_mae")
        settled_mae = data.get("shadow_speed_mae_settled")
        settled_n = data.get("shadow_settled_n")
        settled_n = int(settled_n) if isinstance(settled_n, (int, float)) else None
        gate_supported = data.get("shadow_gate_supported", True)
        gate_supported = bool(gate_supported)
        if settled_mae is not None:
            gate_ready = (
                gate_supported
                and settled_n is not None
                and settled_n >= SHADOW_SETTLED_MIN_SAMPLES
            )
            mae = settled_mae if gate_ready else None
        else:
            # External sidecars may only provide full-run MAE. Keep that
            # compatibility path; inference_node writes settled_n explicitly.
            gate_ready = gate_supported and "shadow_settled_n" not in data
            mae = full_mae if gate_ready else None
        delta_val = float(delta) if delta is not None else None
        full_mae_val = float(full_mae) if full_mae is not None else None
        mae_val = float(mae) if mae is not None else None
        steer_mae = data.get("shadow_steer_mae")
        steer_rmse = data.get("shadow_steer_rmse")
        ade = data.get("shadow_ade") or data.get("shadow_ade_mean")
        fde = data.get("shadow_fde") or data.get("shadow_fde_mean")
        return {
            "delta": delta_val,
            "full_mae": full_mae_val,
            "mae": mae_val,
            "settled_n": settled_n or 0,
            "gate_supported": gate_supported,
            "gate_ready": gate_ready,
            "steer_mae": float(steer_mae) if steer_mae is not None else None,
            "steer_rmse": float(steer_rmse) if steer_rmse is not None else None,
            "ade": float(ade) if ade is not None else None,
            "fde": float(fde) if fde is not None else None,
        }
    except (json.JSONDecodeError, OSError, ValueError):
        return {
            "delta": None,
            "full_mae": None,
            "mae": None,
            "settled_n": 0,
            "gate_supported": True,
            "gate_ready": False,
            "steer_mae": None,
            "steer_rmse": None,
            "ade": None,
            "fde": None,
        }


def _load_shadow_delta() -> tuple[float | None, float | None]:
    """Compatibility wrapper returning (latest_delta, gate_mae)."""
    metrics = _load_shadow_metrics()
    return metrics["delta"], metrics["mae"]


def _shadow_gate_issues(metrics: dict) -> tuple[list[str], list[str]]:
    """Return shadow metric failures and warnings supported by the evidence."""
    failures: list[str] = []
    warnings: list[str] = []
    if not metrics.get("gate_supported", True):
        warnings.append(
            "shadow_speed_mae not gated: model output contract is direct_control, "
            "not target_speed"
        )
        return failures, warnings
    if not metrics["gate_ready"]:
        settled_n = metrics["settled_n"]
        if settled_n > 0:
            warnings.append(
                f"shadow_speed_mae inconclusive: only {settled_n} settled samples "
                f"(need {SHADOW_SETTLED_MIN_SAMPLES})"
            )
        return failures, warnings

    shadow_mae = metrics["mae"]
    if shadow_mae is None:
        return failures, warnings
    if shadow_mae > SHADOW_DELTA_FAIL:
        failures.append(
            f"shadow_speed_mae too large: {shadow_mae:+.2f} m/s "
            f"(threshold {SHADOW_DELTA_FAIL:.1f} m/s)"
        )
    elif shadow_mae > SHADOW_DELTA_WARN:
        warnings.append(
            f"shadow_speed_mae elevated: {shadow_mae:+.2f} m/s "
            f"(warn threshold {SHADOW_DELTA_WARN:.1f} m/s)"
        )
    return failures, warnings


def _pipeline_nodes(pipeline: dict) -> list:
    """Return the node list of a launcher config.

    The launcher schema uses ``processes``; older/simpler configs use ``nodes``.
    Accept either so scenario tooling works across both.
    """
    if not isinstance(pipeline, dict):
        return []
    nodes = pipeline.get("processes")
    if not isinstance(nodes, list):
        nodes = pipeline.get("nodes")
    return nodes if isinstance(nodes, list) else []


def _topic_name(pub_entry) -> str | None:
    if isinstance(pub_entry, str):
        return pub_entry
    if isinstance(pub_entry, dict) and isinstance(pub_entry.get("topic"), str):
        return pub_entry["topic"]
    return None


def expected_edges_from_pipeline(pipeline: dict) -> list[tuple[str, str, str]]:
    publishers: dict[str, list[str]] = {}
    subscribers: list[tuple[str, str]] = []
    for node in _pipeline_nodes(pipeline):
        if not isinstance(node, dict):
            continue
        name = node.get("name")
        if not isinstance(name, str):
            continue
        for pub in node.get("publish", []) or []:
            topic = _topic_name(pub)
            if topic:
                publishers.setdefault(topic, []).append(name)
        for topic in node.get("subscribe", []) or []:
            if isinstance(topic, str):
                subscribers.append((name, topic))

    edges = []
    for sub_node, topic in subscribers:
        for pub_node in publishers.get(topic, []):
            if pub_node != sub_node:
                edges.append((pub_node, topic, sub_node))
    return edges


def load_scenario_criteria_from_pipeline() -> tuple[dict, str | None, bool, dict | None, list]:
    """Load pass_criteria from config/pipeline.json -> flowsim.params.scenario_file.

    Returns:
        (criteria_dict, scenario_name, has_noa_route, road, traffic_lights)

    ``has_noa_route`` is True when the scenario defines a non-empty ``route``
    list, meaning the driving-mode state machine is expected to reach NOA
    and actively change lanes per the navigation route (see docs/book/04_state_machine.md).

    ``road`` is the scenario's optional "road" object (curve_start_x/
    curve_length_m/curve_offset_m), or None for straight-road scenarios —
    used by score()/sample_metrics() to compute lane_error/road_edge_margin
    relative to the (possibly curved) road centerline instead of a fixed y=0.

    ``traffic_lights`` is the scenario's optional "traffic_lights" list
    (each entry: x, y_lane, red_s, yellow_s, green_s, phase_offset_s),
    or [] for scenarios without signalized intersections — used by score()
    to check red-light violations (ego crossing stop line during red phase).
    """
    pipeline = load_json(runtime_pipeline_path()) or {}
    nodes = _pipeline_nodes(pipeline)
    scenario_file = None
    for node in nodes:
        if not isinstance(node, dict):
            continue
        if node.get("name") != "flowsim":
            continue
        params = node.get("params", {})
        if isinstance(params, str):
            try:
                params = json.loads(params)
            except json.JSONDecodeError:
                print("warning: flowsim.params is not valid JSON; skipping scenario_file lookup",
                      file=sys.stderr)
                params = {}
        if isinstance(params, dict):
            scenario_file = params.get("scenario_file")
        break

    if not scenario_file:
        return {}, None, False, None, []

    scenario_path = Path(scenario_file)
    if not scenario_path.is_absolute():
        scenario_path = ROOT / scenario_path

    scenario = load_scenario_json(scenario_path)
    if not isinstance(scenario, dict):
        return {}, None, False, None, []

    criteria = scenario.get("pass_criteria", {})
    if not isinstance(criteria, dict):
        # ⑫ R10：pass_criteria 写成字符串/列表时静默成 {} = 全部判据被
        # 禁用却报 PASS，与 l3_expect 非 dict 同族。保留形状错误标记，
        # score() 据此 FAIL（内部键，与 _inject_topics 同先例）。
        criteria = {"_pass_criteria_invalid": type(criteria).__name__}
    else:
        criteria = dict(criteria)   # 不改调用方持有的原 dict
    # 把场景声明的失效注入规格透给判据：频率门禁据此豁免"该场景自己切断的 topic"
    # （见 score() 的 injected_topics）。否则注入传感器失效的场景必然 FAIL。
    if isinstance(scenario.get("fault_injection"), str):
        criteria["_inject_topics"] = scenario["fault_injection"]
    name = scenario.get("name") if isinstance(scenario.get("name"), str) else None
    has_route = bool(scenario.get("route"))
    road = scenario.get("road")
    if not isinstance(road, dict):
        road = None
    traffic_lights = scenario.get("traffic_lights", [])
    if not isinstance(traffic_lights, list):
        traffic_lights = []
    return criteria, name, has_route, road, traffic_lights


def road_network_from_map_file(scenario: dict, scenario_path: Path) -> dict | None:
    """Build a road_network dict from the scenario's external OSM map file.

    City-map scenarios (e.g. osm_lujiazui) carry no inline ``road_network``;
    their static geometry lives in ``map_file`` (roads[].centerline polylines,
    junction connector roads included). Without it the evaluator falls back to
    the straight-road y≈0 heuristic and reports 400m+ bogus road departures
    for a car legally driving the map (2026-08-15 陆家嘴实测).
    """
    if not isinstance(scenario, dict):
        return None
    inline = scenario.get("road_network")
    if isinstance(inline, dict) and isinstance(inline.get("edges"), list):
        return inline
    map_file = scenario.get("map_file")
    if not isinstance(map_file, str) or not map_file:
        return None
    map_path = Path(map_file)
    if not map_path.is_absolute():
        map_path = scenario_path.parent / map_path
    data = load_json(map_path)
    if not isinstance(data, dict):
        return None
    roads = data.get("roads", [])
    route_file = scenario.get("route_file")
    route_id = scenario.get("route_id")
    if route_file and route_id and len(roads) > 3000:
        route_path = Path(route_file)
        if not route_path.is_absolute():
            route_path = scenario_path.parent / route_path
        rdata = load_json(route_path)
        if isinstance(rdata, dict):
            sel = next((r for r in rdata.get("routes", []) if r.get("id") == route_id), None)
            if sel and sel.get("road_chain"):
                chain = set(sel["road_chain"])
                by_id = {str(rd.get("id")): rd for rd in roads}
                corridor_ids = set(chain)
                for _hop in range(2):
                    pts = set()
                    for cid in corridor_ids:
                        if cid in by_id:
                            cl = by_id[cid].get("centerline", [])
                            if cl:
                                pts.add((round(cl[0][0], 1), round(cl[0][1], 1)))
                                pts.add((round(cl[-1][0], 1), round(cl[-1][1], 1)))
                    for rd in roads:
                        cl = rd.get("centerline", [])
                        if cl:
                            p0 = (round(cl[0][0], 1), round(cl[0][1], 1))
                            p1 = (round(cl[-1][0], 1), round(cl[-1][1], 1))
                            if p0 in pts or p1 in pts:
                                corridor_ids.add(str(rd.get("id")))
                roads = [rd for rd in roads if str(rd.get("id")) in corridor_ids]
    edges: list[dict] = []
    for road in roads:
        if not isinstance(road, dict):
            continue
        centerline = road.get("centerline")
        if not isinstance(centerline, list) or len(centerline) < 2:
            continue
        lanes = road.get("lanes")
        lane_count = len(lanes) if isinstance(lanes, list) and lanes else 1
        # OSM map.json 的 centerline 已经是车道组几何中线，无需额外 side_offset 偏移
        edges.append({
            "id": road.get("id", f"edge_{len(edges)}"),
            "nodes": centerline,
            "lane_width": float(road.get("lane_width", 3.5) or 3.5),
            "lanes": lane_count,
            "speed_limit": float(road.get("speed_limit", 0.0) or 0.0),
        })
    if not edges:
        return None
    return {"edges": edges}


def load_pipeline_expected_edges() -> list[tuple[str, str, str]]:
    pipeline = load_json(runtime_pipeline_path()) or {}
    return expected_edges_from_pipeline(pipeline)


def _pipeline_flowsim_scenario_file() -> str | None:
    """Return config/pipeline.json's flowsim ``scenario_file`` (fallback only).

    demo.sh's DEFAULT_SCENARIO is the authoritative user-facing scene now;
    pipeline.json keeps straight_road as a neutral bootstrap default and is
    only consulted when demo.sh is missing/unparsable."""
    pipeline = load_json(runtime_pipeline_path()) or {}
    for node in _pipeline_nodes(pipeline):
        if not isinstance(node, dict) or node.get("name") != "flowsim":
            continue
        params = node.get("params", {})
        if isinstance(params, str):
            try:
                params = json.loads(params)
            except json.JSONDecodeError:
                return None
        if isinstance(params, dict):
            return params.get("scenario_file")
        return None
    return None


def _default_demo_scenario_path() -> str | None:
    """Return demo.sh's DEFAULT_SCENARIO (the scene a user actually sees).

    Handles the shell form ``${FLOWENGINE_SCENARIO:-scenarios/x.json}`` by
    taking the ``:-`` default. The evaluator used to pass
    config/pipeline.json's stale flowsim ``scenario_file`` (straight_road)
    instead, so a no-`--scenario` run loaded pass_criteria from demo.sh's
    default while executing a different scene. Keep pipeline.json only as a
    fallback for exotic configs.
    """
    demo_sh = ROOT / "scripts" / "demo.sh"
    if demo_sh.exists():
        try:
            for line in demo_sh.read_text().splitlines():
                if not line.strip().startswith("DEFAULT_SCENARIO="):
                    continue
                val = line.split("=", 1)[1].strip()
                if len(val) >= 2 and val[0] in ("\"", "'") and val[-1] == val[0]:
                    val = val[1:-1].strip()
                if val.startswith("${") and val.endswith("}"):
                    body = val[2:-1]
                    val = body.split(":-", 1)[1] if ":-" in body else ""
                val = val.strip().strip('"').strip("'")
                if val:
                    return val
        except OSError:
            pass
    return _pipeline_flowsim_scenario_file()


def _node_params(pipeline: dict, node_name: str) -> dict:
    """Return a launcher node's params as a dict (params is a JSON string)."""
    for node in _pipeline_nodes(pipeline):
        if not isinstance(node, dict) or node.get("name") != node_name:
            continue
        params = node.get("params", {})
        if isinstance(params, str):
            try:
                params = json.loads(params)
            except json.JSONDecodeError:
                return {}
        return params if isinstance(params, dict) else {}
    return {}


def pipeline_node_presence(node_name: str) -> bool | None:
    """pipeline 是否包含某节点：True/False/None(读不到)。

    ⑩ R2: 缺文件 / 坏 JSON / 结构非法返回 None，与"成功解析且确认
    没有该节点"(False) 严格区分。旧 pipeline_has_node 把两者都折成
    False，marker 门前置条件随之 fail-open——FLOW_PIPELINE 指向
    不存在文件即可整门卸掉。需要 fail-closed 的调用方用本函数。
    """
    pipeline = load_json(runtime_pipeline_path())
    if not isinstance(pipeline, dict):
        return None
    nodes = _pipeline_nodes(pipeline)
    if not isinstance(nodes, list) or not nodes:
        return None
    return any(isinstance(node, dict) and node.get("name") == node_name
               for node in nodes)


def pipeline_has_node(node_name: str) -> bool:
    """运行中的 pipeline 是否包含某节点（判据"适不适用"的显式声明）。

    与 `pipeline_perception_spec()` 同源：读 `FLOW_PIPELINE` 指向的配置。
    缺文件 / 坏 JSON → False（调用方据此判"该判据不适用"，而不是默认通过）。
    ⚠ fail-open 语义：安全/完整性门禁用 pipeline_node_presence 三态版。
    """
    return pipeline_node_presence(node_name) is True


def pipeline_perception_spec() -> tuple[bool, float, float]:
    """Perception observability spec from the running config.

    Returns ``(is_sensor_mode, hfov_deg, max_range_m)``.

    识别率的分母 = **这份 pipeline 的感知输入级能知道什么**：

    - `perception.mode == "sensor"`：感知吃的是 `sensor/lidar_points`，只能看到
      ego 前向 FOV + 量程锥内的东西 → 分母必须锥内化。规格从生产者 sensor_model
      读 `lidar_fov_deg`（也读 perception 的同名字段作兜底）；量程对两处取 **min**
      —— 生产/消费各有一份 `lidar_max_range_m`，链路实际能看到的是较小者
      （分歧本身由 `ci/gates/sensor_wiring_check.py` 拦下）。
    - 其它模式（`ground_truth`）：感知直接吃 `vehicle/state` 真值、没有 FOV/量程
      概念，能"看到"的就是全部真值 → 分母保持全部真值。此时若强行锥内化，
      那些"actor 全程在视锥外"的场景（city_comprehensive / multi_light 各只声明
      1~2 辆车）分母会变成 0，门禁从"虚满分"翻成"无法判定"，两者都是错的。
    """
    pipeline = load_json(runtime_pipeline_path()) or {}
    sensor = _node_params(pipeline, "sensor_model")
    perception = _node_params(pipeline, "perception")

    is_sensor_mode = perception.get("mode") == "sensor"
    fov = sensor.get("lidar_fov_deg", perception.get("lidar_fov_deg"))
    if not (isinstance(fov, (int, float)) and fov > 0):
        fov = PERCEPTION_FOV_FALLBACK_DEG
    ranges = [
        v for v in (sensor.get("lidar_max_range_m"), perception.get("lidar_max_range_m"))
        if isinstance(v, (int, float)) and v > 0
    ]
    range_m = float(min(ranges) if ranges else PERCEPTION_RANGE_FALLBACK_M)
    return is_sensor_mode, float(fov), range_m


def pipeline_bev_sensor_spec() -> tuple[bool, float, float]:
    """BEV observability spec from the running config.

    Returns ``(use_sensor_input, hfov_deg, max_range_m)``.

    When ``bev_detection.use_sensor_input`` is True, BEV rasterizes
    ``sensor/lidar_points`` from ``sensor_model`` (forward ``lidar_fov_deg``
    cone within ``lidar_max_range_m``) rather than 360-degree ground truth.
    """
    pipeline = load_json(runtime_pipeline_path()) or {}
    bev = _node_params(pipeline, "bev_detection")
    use_sensor_input = bool(bev.get("use_sensor_input", False))
    sensor = _node_params(pipeline, "sensor_model")
    fov = sensor.get("lidar_fov_deg", PERCEPTION_FOV_FALLBACK_DEG)
    if not (isinstance(fov, (int, float)) and fov > 0):
        fov = PERCEPTION_FOV_FALLBACK_DEG
    rmax = sensor.get("lidar_max_range_m")
    if not (isinstance(rmax, (int, float)) and rmax > 0):
        rmax = 60.0
    return use_sensor_input, float(fov), float(rmax)


def _count_bev_observable_truth(
    truth_obs: object,
    ego_m: object,
    *,
    use_sensor_input: bool = False,
    fov_deg: float = PERCEPTION_FOV_FALLBACK_DEG,
    range_m: float = 60.0,
) -> int:
    """Count truth obstacles physically observable by ``bev_detection``.

    Always clips to the BEV grid with 10% boundary margin (``|xb|<=54``,
    ``|yb|<=18``). When ``use_sensor_input`` is True, additionally restricts
    to ``sensor_model``'s forward LiDAR cone (``xb > 0``, range & half-FOV
    with 10% boundary margin) because behind-ego / out-of-cone targets
    receive zero LiDAR points.
    """
    if not isinstance(truth_obs, list) or not isinstance(ego_m, dict):
        return 0
    ex, ey = ego_m.get("x"), ego_m.get("y")
    eh = ego_m.get("heading", 0.0)
    if not isinstance(ex, (int, float)) or not isinstance(ey, (int, float)):
        return 0
    ch, sh = math.cos(float(eh)), math.sin(float(eh))
    eff_range = min(54.0, float(range_m) * 0.9)
    half_fov = math.radians(float(fov_deg)) * 0.5 * 0.9
    covered = 0
    for o in truth_obs:
        if not isinstance(o, dict):
            continue
        ox, oy = o.get("x"), o.get("y")
        if not isinstance(ox, (int, float)) or not isinstance(oy, (int, float)):
            continue
        dx, dy = float(ox) - float(ex), float(oy) - float(ey)
        xb = dx * ch + dy * sh
        yb = -dx * sh + dy * ch
        if abs(xb) > 54.0 or abs(yb) > 18.0:
            continue
        if use_sensor_input:
            if xb <= 0.0 or math.hypot(xb, yb) > eff_range:
                continue
            if abs(math.atan2(yb, xb)) > half_fov:
                continue
        covered += 1
    return covered


def count_bev_scene_observable_truth(
    scene_m: object,
    *,
    use_sensor_input: bool = False,
    fov_deg: float = PERCEPTION_FOV_FALLBACK_DEG,
    range_m: float = 60.0,
) -> int:
    """Count observable BEV ground truth from a `metrics.scene` snapshot.

    `monitor_node` publishes `scene.obstacles` in ego-relative ENU
    (`rx = ox - ego_x, ry = oy - ego_y`), whereas `scene.facilities` uses
    world ENU and overlaps `oid >= 8000` facilities already in `obstacles`.
    Convert obstacles back to world ENU and deduplicate same-layer facilities
    within 0.5m before applying BEV / LiDAR-cone visibility checks.
    """
    if not isinstance(scene_m, dict):
        return 0
    ego_m = scene_m.get("ego") or {}
    if not isinstance(ego_m, dict):
        return 0
    ex, ey = ego_m.get("x"), ego_m.get("y")
    if not isinstance(ex, (int, float)) or not isinstance(ey, (int, float)):
        return 0
    ex_f, ey_f = float(ex), float(ey)
    ez_raw = ego_m.get("z")
    ez_f = float(ez_raw) if isinstance(ez_raw, (int, float)) else None

    world_obs: list[dict] = []
    for o in (scene_m.get("obstacles") or []):
        if not isinstance(o, dict):
            continue
        rx, ry = o.get("x"), o.get("y")
        if not isinstance(rx, (int, float)) or not isinstance(ry, (int, float)):
            continue
        world_obs.append({"x": ex_f + float(rx), "y": ey_f + float(ry)})

    for f in (scene_m.get("facilities") or []):
        if not isinstance(f, dict):
            continue
        # WorldEngine decorative props (building/pier/wall/tree/pole/...) are
        # rendered and used as colliders, but `sensor_model` explicitly does
        # NOT raycast world OBBs (see its header) — so no LiDAR point ever
        # comes back from them and BEV cannot see them. Counting them as
        # "observable truth" made any built-up scene fail the dead-head check
        # (truth>1, BEV count 0). Keep legacy kind-less facility records
        # (static-obstacle mirrors) only.
        if str(f.get("kind") or "").strip():
            continue
        if float(f.get("height", 0.0) or 0.0) < 0.4:
            continue
        if ez_f is not None and isinstance(f.get("z"), (int, float)):
            if abs(float(f["z"]) - ez_f) > 2.5:
                continue
        fx, fy = f.get("x"), f.get("y")
        if not isinstance(fx, (int, float)) or not isinstance(fy, (int, float)):
            continue
        fx_f, fy_f = float(fx), float(fy)
        if any((wo["x"] - fx_f) ** 2 + (wo["y"] - fy_f) ** 2 < 0.25 for wo in world_obs):
            continue
        world_obs.append({"x": fx_f, "y": fy_f})

    return _count_bev_observable_truth(
        world_obs,
        ego_m,
        use_sensor_input=use_sensor_input,
        fov_deg=fov_deg,
        range_m=range_m,
    )


def load_scenario_for_duration(scenario_override: str | None = None) -> dict:
    """Load scenario JSON to read duration_s for auto-detection."""
    scenario_path = scenario_override or _default_demo_scenario_path()
    if scenario_path:
        path = Path(scenario_path)
        if not path.is_absolute():
            path = ROOT / path
        return load_json(path) or {}
    return {}


def load_json(path: Path) -> dict | None:
    try:
        with path.open("r", encoding="utf-8") as f:
            return json.load(f)
    except (FileNotFoundError, json.JSONDecodeError, OSError):
        return None


def parse_scenario_json_text(text: str) -> dict | None:
    """⑩ R8: 解析场景 JSON 并记录重复键。

    重复键在普通 dict 解析时已被末个覆盖，声明检查无从看见；
    loader 侧 cJSON 取首个、Python 取末个，两边读到的是不同声明
    （density 窗重复键 R7 已在 loader 拒绝，evaluator 侧旧口径
    宣称同步拒绝却查不到——可靠性席亲跑）。此处用
    object_pairs_hook 在解析期收集任意层级的重复键，挂到
    ``_duplicate_keys`` 哨兵，scenario_declaration_issues 据此
    INCONCLUSIVE，不再靠 loader 单侧兜底冒充双侧同口径。
    """
    _dups: list[str] = []

    def _hook(pairs):
        obj = {}
        for _k, _v in pairs:
            if _k in obj and _k not in _dups:
                _dups.append(_k)
            obj[_k] = _v
        return obj

    try:
        data = json.loads(text, object_pairs_hook=_hook)
    except json.JSONDecodeError:
        return None
    if isinstance(data, dict) and _dups:
        data["_duplicate_keys"] = _dups
    return data


def load_scenario_json(path: Path) -> dict | None:
    try:
        return parse_scenario_json_text(
            path.read_text(encoding="utf-8"))
    except OSError:
        return None


@contextlib.contextmanager
def pipeline_scenario_override(scenario_file: str | None):
    """Temporarily point config/pipeline.json's scenario-aware nodes at ``scenario_file``.

    Node ``params`` is a JSON-encoded string; we patch the embedded
    ``scenario_file`` key, yield, then restore the original file byte-for-byte.
    Passing ``None`` is a no-op so callers can use this unconditionally.
    planning and navigation also reading scenario_file lets route-driven
    lane changes / branch selection use the same scene as flowsim during
    evaluator runs, instead of mixing actor placement from one scenario
    with navigation steps from another.
    """
    if not scenario_file:
        yield None
        return

    pipeline_path = runtime_pipeline_path()
    original_text = pipeline_path.read_text(encoding="utf-8")
    pipeline = json.loads(original_text)
    patched_nodes = []
    # odd_monitor / tor_manager 也读 scenario_file（L3-P1 的 `odd` / `driver` 注入块），
    # 漏掉它们会让 L3 场景静默退化成"无 ODD 退出"，判据必然 FAIL。
    _scenario_aware = ("flowsim", "planning", "navigation", "control",
                       "odd_monitor", "tor_manager")
    for node in _pipeline_nodes(pipeline):
        if not isinstance(node, dict) or node.get("name") not in _scenario_aware:
            continue
        params = node.get("params")
        # params may be a JSON string (launcher format) or a plain dict.
        if isinstance(params, str):
            params_obj = json.loads(params)
            params_obj["scenario_file"] = scenario_file
            node["params"] = json.dumps(params_obj)
        elif isinstance(params, dict):
            params["scenario_file"] = scenario_file
        else:
            continue
        patched_nodes.append(node["name"])

    if "flowsim" not in patched_nodes:
        raise RuntimeError("flowsim node with params not found in config/pipeline.json")
    if "planning" not in patched_nodes:
        print("warning: planning node not patched with scenario_file (missing/malformed "
              "params?) — route-driven planning will not be exercised this run",
              file=sys.stderr)
    if "navigation" not in patched_nodes:
        print("warning: navigation node not patched with scenario_file (missing/malformed "
              "params?) — route steps may come from a different scenario this run",
              file=sys.stderr)

    try:
        pipeline_path.write_text(json.dumps(pipeline, indent=2, ensure_ascii=False) + "\n",
                                 encoding="utf-8")
        yield scenario_file
    finally:
        pipeline_path.write_text(original_text, encoding="utf-8")


def topic_map(sample: dict) -> dict:
    topics = sample.get("metrics", {}).get("topics", [])
    return {t.get("topic"): t for t in topics if t.get("topic")}


def node_topic_roles(sample: dict) -> tuple[set[tuple[str, str]], set[tuple[str, str]]]:
    pubs: set[tuple[str, str]] = set()
    subs: set[tuple[str, str]] = set()
    for node in sample.get("nodes", []):
        name = node.get("name")
        for topic in node.get("topics", []):
            topic_name = topic.get("topic")
            role = topic.get("role")
            if not name or not topic_name:
                continue
            if role == "pub":
                pubs.add((name, topic_name))
            elif role == "sub":
                subs.add((name, topic_name))
    return pubs, subs


def road_center_y(x: float, road: dict | None) -> float:
    """Mirror of include/road_geometry.h::road_center_y() — must stay in sync
    with the C implementation shared by flowsim/planning/control nodes.
    Returns 0.0 (straight road) when ``road`` is None/absent or the curve is
    disabled (curve_length_m <= 0 or curve_offset_m == 0), matching every
    existing scenario file that has no "road" section."""
    if not road:
        return 0.0
    curve_start_x = float(road.get("curve_start_x", 0.0) or 0.0)
    curve_length_m = float(road.get("curve_length_m", 0.0) or 0.0)
    curve_offset_m = float(road.get("curve_offset_m", 0.0) or 0.0)
    if curve_length_m <= 0.0 or curve_offset_m == 0.0:
        return 0.0
    if x <= curve_start_x:
        return 0.0
    t = (x - curve_start_x) / curve_length_m
    if t >= 1.0:
        return curve_offset_m
    return curve_offset_m * (3.0 * t * t - 2.0 * t * t * t)


def lane_center_y(lane_idx: int, lane_count: int, lane_width: float, road_c: float = 0.0,
                  side_offset: float = 0.0) -> float:
    """Mirror of include/road_geometry.h::lane_center_y() — 靠右行驶 v2。
    lane_idx: 0=最左, lane_count-1=最右；road_c=道路中心 y 坐标。
    side_offset: 车道组整体偏移（0=关于 road_c 对称，负值=向 -y 偏移）。"""
    if lane_count <= 1:
        return road_c
    return road_c + side_offset - (lane_idx - (lane_count - 1) * 0.5) * lane_width


def lane_idx_from_y(y: float, lane_count: int, lane_width: float, road_c: float = 0.0,
                    side_offset: float = 0.0) -> int:
    """Mirror of include/road_geometry.h::lane_idx_from_y() — 反推车道索引，
    clamp 到 [0, lane_count-1]。
    side_offset: 与 lane_center_y 相同的 side_offset 值。"""
    if lane_count <= 1:
        return 0
    offset = (road_c + side_offset - y) / lane_width + (lane_count - 1) * 0.5
    idx = int(round(offset))
    if idx < 0:
        idx = 0
    if idx >= lane_count:
        idx = lane_count - 1
    return idx


def nearest_lane_error(y: float, lane_width: float = 3.5, lane_count: int = 2, road_c: float = 0.0,
                       side_offset: float = 0.0) -> float:
    """ego 横向位置 y（相对道路中心 road_c）到最近车道中心的最小距离。
    N 车道模型：lane_count=2 时退化为 [-lane_width*0.5, +lane_width*0.5]，与旧实现一致。
    side_offset: 车道组整体偏移（单向路为 -N*w/2，双向路为 0）。"""
    if lane_count <= 1:
        return abs(y - road_c - side_offset)
    lane_centers = [lane_center_y(i, lane_count, lane_width, road_c, side_offset) for i in range(lane_count)]
    return min(abs(y - c) for c in lane_centers)


def _road_network_projection(scene: dict, x: float, y: float) -> tuple[float, float, int, float, float, float, int] | None:
    """Project a world point onto the nearest road-network polyline segment.

    Returns cumulative arc length, signed lateral offset, lane count, lane
    width, road-edge margin, local heading, and the source edge index.
    """
    road_network = scene.get("road_network")
    if not isinstance(road_network, dict):
        return None
    edges = road_network.get("edges")
    if not isinstance(edges, list):
        return None

    best: tuple[float, float, int, float, float, float, float, int] | None = None
    px = float(x)
    py = float(y)
    edge_s_base = 0.0
    for edge_index, edge in enumerate(edges):
        if not isinstance(edge, dict):
            continue
        nodes = edge.get("nodes")
        if not isinstance(nodes, list) or len(nodes) < 2:
            continue
        lane_width = float(edge.get("lane_width", 3.5) or 3.5)
        lane_count = int(edge.get("lanes", 2) or 2)
        if lane_width <= 0.0 or lane_count <= 0:
            continue
        oneway = bool(edge.get("oneway", False))
        # One-way lanes sit on the right of the reference line; a single-lane
        # one-way edge still has its centre at -w/2 (not 0). Keep this in sync
        # with include/road_geometry.h::lane_group_side_offset.
        side_offset = -lane_count * lane_width * 0.5 if oneway else 0.0
        local_s = 0.0
        for i in range(len(nodes) - 1):
            a = nodes[i]
            b = nodes[i + 1]
            if not (isinstance(a, list) and isinstance(b, list) and len(a) >= 2 and len(b) >= 2):
                continue
            ax, ay = float(a[0]), float(a[1])
            bx, by = float(b[0]), float(b[1])
            dx = bx - ax
            dy = by - ay
            seg_len2 = dx * dx + dy * dy
            if seg_len2 <= 1e-9:
                continue
            seg_len = math.sqrt(seg_len2)
            t = ((px - ax) * dx + (py - ay) * dy) / seg_len2
            t = max(0.0, min(1.0, t))
            cx = ax + t * dx
            cy = ay + t * dy
            nx = -dy / seg_len
            ny = dx / seg_len
            signed_offset = (px - cx) * nx + (py - cy) * ny
            dist = math.hypot(px - cx, py - cy)
            margin = lane_width * lane_count * 0.5 - abs(signed_offset - side_offset) - 1.0
            seg_heading = math.atan2(dy, dx)
            candidate = (
                dist, edge_s_base + local_s + t * seg_len, signed_offset,
                lane_count, lane_width, margin, seg_heading, edge_index,
            )
            # Road membership is geometric: prefer an edge whose corridor
            # actually contains the point over a nearer edge whose corridor
            # does not. At the viaduct→ramp gore the ego is inside the 8-lane
            # viaduct but closer to the ramp's start node; picking the ramp
            # reported a 3.6m "road departure" while the ego was on asphalt.
            # If several edges contain the point, the nearest still wins; if
            # none does, fall back to the nearest (genuine off-road frames).
            contains = margin >= 0.0
            best_contains = best is not None and best[5] >= 0.0
            if (best is None
                    or (contains and not best_contains)
                    or (contains == best_contains and dist < best[0] - 1e-9)):
                best = candidate
            local_s += seg_len
        edge_s_base += local_s

    if best is None:
        return None
    _, s, signed_offset, lane_count, lane_width, margin, road_heading, edge_index = best
    return s, signed_offset, lane_count, lane_width, margin, road_heading, edge_index


def _road_network_cross_track(scene: dict, x: float, y: float) -> tuple[float, float, float, float] | None:
    """Return (lane_error, road_edge_margin) from scene.road_network if present.

    The legacy evaluator only mirrored ``road_center_y(x)`` for single-curve
    scenarios. Multi-edge road-network scenes publish sampled polyline nodes in
    ``scene.road_network.edges[].nodes``; use the nearest segment's local normal
    to measure lateral offset against the actual routed road geometry.
    """
    projection = _road_network_projection(scene, x, y)
    if projection is None:
        return None
    _, signed_offset, lane_count, lane_width, margin, road_heading, edge_index = projection
    side_offset = 0.0
    road_network = scene.get("road_network")
    if isinstance(road_network, dict):
        edges = road_network.get("edges")
        if isinstance(edges, list) and 0 <= edge_index < len(edges) and isinstance(edges[edge_index], dict):
            edge = edges[edge_index]
            if edge.get("oneway", False):
                side_offset = -lane_count * lane_width * 0.5
    return (
        nearest_lane_error(signed_offset, lane_width, lane_count, 0.0, side_offset),
        margin,
        road_heading,
        signed_offset,
    )


def angle_diff(a: float, b: float) -> float:
    d = a - b
    while d > math.pi:
        d -= 2.0 * math.pi
    while d < -math.pi:
        d += 2.0 * math.pi
    return d


def sample_metrics(sample: dict, road: dict | None = None,
                   scenario_road_network: dict | None = None) -> dict:
    metrics = sample.get("metrics", {})
    vehicle = metrics.get("vehicle", {})
    scene = metrics.get("scene", {})
    # The selected scenario is authoritative for offline scoring. Historical
    # monitor samples can contain an empty or stale road_network from a prior
    # run; using it makes a curved route look like lane weaving.
    if scenario_road_network is not None:
        scene = {**scene, "road_network": scenario_road_network}
    ego = scene.get("ego", {})
    obstacles = scene.get("obstacles", [])
    lane = scene.get("lane", {})
    scn_entities = scene.get("entities", [])
    # 感知原始输出（monitor 的 scene.perceived = perception/obstacles 经 ego 位姿
    # 逆变换到世界 ENU）。注意与 scene.perception_entities（object_tracker 的已确认
    # 航迹，还叠加 KF 确认门限/静态动态分类）不是一回事：诊断感知链路要用这一路。
    scn_perceived = scene.get("perceived", [])
    behavior = metrics.get("behavior", {})
    behavior_state = str(behavior.get("state", "") or "").upper()
    _pd_early = metrics.get("planning_debug", {})
    active_scenario = (
        str(_pd_early.get("active_scenario", "") or "")
        if isinstance(_pd_early, dict) else ""
    )
    active_stage = (
        str(_pd_early.get("active_stage", "") or "")
        if isinstance(_pd_early, dict) else ""
    )
    _sel_raw = _pd_early.get("selected_slot_index") if isinstance(_pd_early, dict) else None
    selected_slot_index = (
        int(_sel_raw)
        if isinstance(_sel_raw, (int, float)) and not isinstance(_sel_raw, bool)
        else None
    )
    _fl = metrics.get("fusion_localization", {})
    loc_mode = str(_fl.get("loc_mode", "") or "") if isinstance(_fl, dict) else ""
    # 归一化后再匹配：behavior_planner 的真实状态名带下划线（U_TURN /
    # LEFT_CHANGE / RIGHT_CHANGE），而 token 表用的是无下划线形式，直接子串
    # 匹配会让 "UTURN" 永远匹配不上 "U_TURN" → 掉头帧被当成巡航帧，横向偏差
    # 被误判（既有 bug，加车道保持门禁时暴露）。
    behavior_state_norm = behavior_state.replace("_", "")
    maneuver_active = any(token in behavior_state_norm for token in (
        "CHANGE", "OVERTAKE", "UTURN", "PARK",
    )) or ("PARK" in active_scenario.upper())
    # 导航选路变道（planning 按 route_step 提前移到出口车道）不一定经过
    # behavior 的 LEFT/RIGHT_CHANGE 状态；用 planning/debug 的「目标车道中心
    # vs 当前车道中心」差值识别机动窗口，否则跨车道本身会被误判成骑线。
    if isinstance(_pd_early, dict):
        _route_lane = _pd_early.get("route_lane")
        _tgt_d = _pd_early.get("target_lane_offset")
        _ego_d = _pd_early.get("ego_d")
        _lm_metric = metrics.get("lane_match", {})
        _lm_off_d = None
        if isinstance(_lm_metric, dict):
            _lm_off_d = _lm_metric.get("llt_offset")
            if _lm_off_d is None:
                _lm_off_d = _lm_metric.get("offset")
        if (isinstance(_route_lane, (int, float)) and _route_lane >= 0
                and all(isinstance(v, (int, float)) and not isinstance(v, bool)
                        for v in (_tgt_d, _ego_d, _lm_off_d))):
            _cur_center_d = float(_ego_d) - float(_lm_off_d)
            if abs(float(_tgt_d) - _cur_center_d) > 0.35:
                maneuver_active = True
            # planning/debug 的 lane_match_offset 与门禁判据同源；偏离当前
            # 车道中心 >0.9m 说明仍在跨车道过程中（lane_match 可能已提前
            # 切到目标车道，此时 target≈current center，上式看不出机动）。
            _lm_gate_off = _pd_early.get("lane_match_offset")
            if (isinstance(_lm_gate_off, (int, float))
                    and not isinstance(_lm_gate_off, bool)
                    and abs(float(_lm_gate_off)) > 0.9):
                maneuver_active = True

    # D2-10 Prefer: planning/debug lane_match_offset first; fallback
    # localization/lane_match offset (alias llt_offset). ok=false / missing →
    # invalid — do not count toward max_lane_offset_m (A11).
    lane_match = metrics.get("lane_match", {})
    lm_valid = False
    lm_offset = None
    lm_lane_id = None
    _lm_off = None
    if isinstance(_pd_early, dict) and _pd_early.get("lane_match_offset") is not None:
        try:
            _cand = float(_pd_early.get("lane_match_offset"))
            if math.isfinite(_cand):
                _lm_off = _cand
        except (TypeError, ValueError):
            _lm_off = None
    if _lm_off is None and isinstance(lane_match, dict) and lane_match.get("ok", True):
        for _key in ("offset", "llt_offset", "lane_match_offset"):
            if lane_match.get(_key) is None:
                continue
            try:
                _cand = float(lane_match.get(_key))
            except (TypeError, ValueError):
                continue
            if math.isfinite(_cand):
                _lm_off = _cand
                break
    if _lm_off is not None:
        lm_valid = True
        lm_offset = _lm_off
        try:
            lm_lane_id = int(
                (lane_match.get("lane_id") if isinstance(lane_match, dict) else None)
                or (_pd_early.get("lane_id") if isinstance(_pd_early, dict) else None)
                or 0
            )
        except (TypeError, ValueError):
            lm_lane_id = 0

    # planning 下发的横向目标（metrics.planning_debug.target_lane_offset）。
    # 门禁"横向目标跳变"用它：2026-10-22 超车摇摆故障里，这个值在相邻车道
    # 中心之间每 0.6s 阶跃一个车道宽（直接指向 planning 层根因）。
    planning_target_offset = None
    _pd = metrics.get("planning_debug", {})
    if isinstance(_pd, dict):
        try:
            _pto = float(_pd.get("target_lane_offset"))
            if math.isfinite(_pto):
                planning_target_offset = _pto
        except (TypeError, ValueError):
            planning_target_offset = None

    # ⑫ R10：speed 缺失/NaN/非数值曾被 `or 0.0` 读成停稳，末速/MRM
    # 停稳断言在速度遥测死亡时假过。speed 数值面保持旧口径（无效取
    # 0.0 供既有门禁），另出 speed_valid 供停稳断言判遥测真伪；
    # vehicle 无效时回退 ego，两处都无效才判无效。
    speed = 0.0
    speed_valid = False
    for _src in (vehicle, ego):
        if not isinstance(_src, dict):
            continue
        _raw_speed = _src.get("speed")
        if isinstance(_raw_speed, (int, float)) \
                and not isinstance(_raw_speed, bool) \
                and math.isfinite(float(_raw_speed)):
            speed = float(_raw_speed)
            speed_valid = True
            break
    # Obstacles in ``scene.obstacles`` are published relative to the monitor's
    # scene ego (see monitor_node.c: ox - ego_x), so the forward-gap geometry
    # must use the same pose. ``vehicle.x`` is a different topic sample and can
    # lag by ~1-2m; mixing the origins moves a building ahead of the ego.
    x = float(ego.get("x", vehicle.get("x", 0.0)) or 0.0)
    y = float(ego.get("y", 0.0) or 0.0)
    z = float(ego.get("z", 0.0) or 0.0)
    heading = float(ego.get("heading", 0.0) or 0.0)
    steer = abs(float(ego.get("steer", 0.0) or 0.0))
    steer_signed = float(ego.get("steer", 0.0) or 0.0)
    lane_width = float(lane.get("width", 3.5) or 3.5)
    lane_count = int(lane.get("count", 2) or 2)

    # 优先按 scene.road_network 的真实 polyline 几何计算横向偏差；旧场景仍回退
    # 到 road_center_y(x) 的单段弯道镜像，保持既有行为不变。
    center = road_center_y(x, road)
    y_rel = y - center
    cross_track = _road_network_cross_track(scene, x, y)
    road_heading = None
    road_signed_offset = None
    road_segment = None
    if cross_track is not None:
        lane_error, road_edge_margin, road_heading, road_signed_offset = cross_track
        projection = _road_network_projection(scene, x, y)
        if projection is not None:
            road_segment = projection[6]
    else:
        lane_error = nearest_lane_error(y_rel, lane_width, lane_count, 0.0)
        road_edge_margin = lane_width * lane_count * 0.5 - abs(y_rel) - 1.0

    min_forward_gap = math.inf
    min_abs_gap = math.inf
    obs_world = []
    perceived_world = []
    if isinstance(scn_perceived, list):
        for p_ent in scn_perceived:
            if not isinstance(p_ent, dict):
                continue
            try:
                px = float(p_ent.get("x", math.inf))
                py = float(p_ent.get("y", math.inf))
            except (TypeError, ValueError):
                continue
            if not math.isfinite(px) or not math.isfinite(py):
                continue
            # id 必须带上：预警提前量按 id 跨帧跟踪同一个目标（perception 侧用
            # flowsim 实体 id / 跟踪器 id，不再是每帧递增的帧内 id）。
            perceived_world.append({
                "id": int(p_ent.get("id", 0) or 0),
                "x": px,
                "y": py,
            })
    ego_projection = _road_network_projection(scene, x, y)
    road_s = ego_projection[0] if ego_projection is not None else None
    for obs in obstacles:
        rel_x = float(obs.get("x", math.inf))
        rel_y_signed = float(obs.get("y", math.inf))
        if not math.isfinite(rel_x) or not math.isfinite(rel_y_signed):
            continue
        # ACC headway is about the lead vehicle/VRU, not roadside scenery.
        # The city scenes publish buildings/walls/bollards in the same list;
        # a 16m-wide building just behind the ego then projects into the
        # forward cone and reports a negative gap (city_comprehensive did).
        obs_type = str(obs.get("type", "")).lower()
        if obs_type in ("building", "wall", "bollard", "static",
                        "unknown_static", "sign", "tree", "facility"):
            continue
        # Only near-field leads can produce a meaningful ACC headway gap.
        # On a multi-edge route a far obstacle can project onto another edge
        # with a small along-s and fake a negative gap; bound the candidate
        # set to the 80m ACC range (plus margin) before projecting.
        if abs(rel_x) > 120.0 or abs(rel_y_signed) > 60.0:
            continue
        rel_y = abs(rel_y_signed)
        length = float(obs.get("len", 4.6) or 4.6)
        width = float(obs.get("wid", 2.0) or 2.0)
        obs_world.append({
            "id": int(obs.get("id", len(obs_world)) or len(obs_world)),
            "x": x + rel_x,
            "y": y + rel_y_signed,
        })
        gap_x = abs(rel_x) - (4.6 + length) * 0.5
        gap_y = rel_y - (2.0 + width) * 0.5
        min_abs_gap = min(min_abs_gap, max(gap_x, gap_y))
        if ego_projection is not None:
            obs_projection = _road_network_projection(scene, x + rel_x, y + rel_y_signed)
            # Same-edge only: on multi-edge routes two points on different
            # edges can share an s coordinate (city_comprehensive car id 7
            # projected to s=501.7 vs ego 501.6 while 43m away) and fake a
            # -4.5m headway gap. ACC headway is defined within the ego's road.
            if obs_projection is not None and obs_projection[6] == ego_projection[6]:
                ego_s, ego_d = ego_projection[0], ego_projection[1]
                obs_s, obs_d = obs_projection[0], obs_projection[1]
                route_forward = math.cos(angle_diff(heading, ego_projection[5])) >= 0.0
                along = (obs_s - ego_s) * (1.0 if route_forward else -1.0)
                lateral_overlap = abs(obs_d - ego_d) < (2.0 + width) * 0.5
                # Route-s is ambiguous on looped/self-overlapping edges: a car
                # 43m east can land on s+0.14 on the same edge. An arc length
                # is never tiny compared with the chord; reject that case so
                # it cannot fake a negative 4.5m ACC gap.
                euclid = math.hypot(rel_x, rel_y_signed)
                # Near-field (route-s <=15m) must agree with the physical
                # body frame; route-s is ambiguous on looped/curved edges.
                # Car id 7 was 47m ahead / 0.3m lateral physically but the
                # loop projected it to along=10m, faking a 5.4m ACC gap.
                phys_along = (rel_x * math.cos(heading) +
                              rel_y_signed * math.sin(heading))
                phys_lat = abs(-rel_x * math.sin(heading) +
                               rel_y_signed * math.cos(heading))
                # If the obstacle is physically inside the ego's lane corridor,
                # use the body-frame forward distance. Route-s is ambiguous on
                # looped/curved edges: car id 7 was 50m ahead / 0.07m lateral
                # physically, but the loop projected it to along=17m and faked
                # a 12.6m ACC gap. A genuinely curved lead sits outside the
                # 2.5m corridor and falls back to route-s.
                if phys_lat <= (2.0 + width) * 0.5 + 0.5 and phys_along > 0.0:
                    along = phys_along
                if along > 0.0 and lateral_overlap and along >= 0.2 * euclid - 1.0:
                    min_forward_gap = min(
                        min_forward_gap, along - (4.6 + length) * 0.5)
        else:
            lateral_overlap = rel_y < (2.0 + width) * 0.5
            if rel_x > 0 and lateral_overlap:
                min_forward_gap = min(
                    min_forward_gap, rel_x - (4.6 + length) * 0.5)

    # P3: 提取每个 truth entity 的 tp_cycle（last_teleport_cycle），供 NPC teleport
    # 检查区分合法 recycle（设计内瞬移）vs id-collision pollution。entity id 与
    # obstacle id 都是 pool index（flowsim entity.id），可直接关联。
    tp_cycle_by_id: dict[int, int] = {}
    if isinstance(scn_entities, list):
        for ent in scn_entities:
            if not isinstance(ent, dict):
                continue
            eid = ent.get("id")
            if eid is None:
                continue
            try:
                tp_cycle_by_id[int(eid)] = int(ent.get("tp_cycle", 0) or 0)
            except (TypeError, ValueError):
                continue

    # L3-P1：ODD / TOR / MRM 遥测（monitor 透传 metrics.odd / metrics.tor）。
    # 缺失时一律取 None/空，门禁按"无法判定"处理而不是静默当成"通过"——
    # 与 safety_evidence 的 require 语义一致（门禁抓不住已知故障 = PASS 不可信）。
    odd_metrics = metrics.get("odd") if isinstance(metrics.get("odd"), dict) else None
    tor_metrics = metrics.get("tor") if isinstance(metrics.get("tor"), dict) else None
    odd_in_odd = None
    odd_in_odd_invalid = False
    odd_violations: tuple[str, ...] = ()
    odd_violations_invalid = False
    if odd_metrics is not None:
        # ⑫ R14 提取守卫：非 bool/非字符串元素不 str() 强转入账
        # （123 -> "123" 曾冒充 violation/reason），一律 invalid
        # 显形，判定面据标记 FAIL。
        raw_in = odd_metrics.get("in_odd")
        if isinstance(raw_in, bool):
            odd_in_odd = raw_in
        elif raw_in is not None:
            odd_in_odd_invalid = True
        raw_viol = odd_metrics.get("violations")
        if isinstance(raw_viol, list) and all(
                isinstance(v, str) for v in raw_viol):
            odd_violations = tuple(raw_viol)
        elif raw_viol is not None:
            odd_violations_invalid = True
    # ⑫ r157：降级 / 定位完整性 / 注入回读遥测（monitor 透传
    # metrics.degrade / metrics.localization / metrics.fault_inject）。
    # 同样缺失取 None/空，声明了对应 l3_expect 时按无法判定 FAIL，
    # 不把"没测到降级"渲染成"降级已确认"。
    degrade_metrics = metrics.get("degrade") if isinstance(metrics.get("degrade"), dict) else None
    degrade_level = None
    degrade_level_invalid = False
    degrade_reason_name = ""
    degrade_reason_invalid = False
    if degrade_metrics is not None:
        raw_lv = degrade_metrics.get("level")
        if raw_lv is not None:
            # ⑫ R10：等级域 0..3 整数。99 曾直达等级断言、2.9 截断成
            # L2，垃圾遥测与真降级同形；域外一律无效并显形。
            if isinstance(raw_lv, (int, float)) and not isinstance(raw_lv, bool) \
                    and math.isfinite(float(raw_lv)) \
                    and float(raw_lv).is_integer() and 0 <= raw_lv <= 3:
                degrade_level = int(raw_lv)
            else:
                degrade_level_invalid = True
        raw_reason = degrade_metrics.get("reason_name")
        if isinstance(raw_reason, str):
            degrade_reason_name = raw_reason
        elif raw_reason is not None:
            degrade_reason_invalid = True
    loc_metrics = metrics.get("localization") if isinstance(metrics.get("localization"), dict) else None
    loc_trustworthy = None
    loc_trustworthy_invalid = False
    loc_critical = None
    loc_critical_invalid = False
    loc_reasons: tuple[str, ...] = ()
    loc_reasons_invalid = False
    if loc_metrics is not None:
        if isinstance(loc_metrics.get("loc_trustworthy"), bool):
            loc_trustworthy = loc_metrics["loc_trustworthy"]
        elif loc_metrics.get("loc_trustworthy") is not None:
            loc_trustworthy_invalid = True
        if isinstance(loc_metrics.get("loc_critical"), bool):
            loc_critical = loc_metrics["loc_critical"]
        elif loc_metrics.get("loc_critical") is not None:
            loc_critical_invalid = True
        raw_reasons = loc_metrics.get("loc_reasons")
        if isinstance(raw_reasons, list) and all(
                isinstance(v, str) for v in raw_reasons):
            loc_reasons = tuple(raw_reasons)
        elif raw_reasons is not None:
            loc_reasons_invalid = True
    fault_metrics = metrics.get("fault_inject") if isinstance(metrics.get("fault_inject"), dict) else None
    fault_inject_enabled = None
    fault_inject_enabled_invalid = False
    fault_inject_dropped = None
    fault_inject_dropped_invalid = False
    fault_inject_topics: tuple[str, ...] = ()
    fault_inject_topics_invalid = False
    if fault_metrics is not None:
        if isinstance(fault_metrics.get("enabled"), bool):
            fault_inject_enabled = fault_metrics["enabled"]
        elif fault_metrics.get("enabled") is not None:
            fault_inject_enabled_invalid = True
        raw_dropped = fault_metrics.get("dropped")
        if raw_dropped is not None:
            # ⑫ R10：dropped 是非负整数计数。负值/小数截断入账会让
            # 注入回读与垃圾遥测同形；域外一律无效并显形。
            if isinstance(raw_dropped, (int, float)) \
                    and not isinstance(raw_dropped, bool) \
                    and math.isfinite(float(raw_dropped)) \
                    and float(raw_dropped).is_integer() and raw_dropped >= 0:
                fault_inject_dropped = int(raw_dropped)
            else:
                fault_inject_dropped_invalid = True
        raw_rules = fault_metrics.get("rules")
        if isinstance(raw_rules, list) and all(
                isinstance(r, dict) and isinstance(r.get("topic"), str)
                and r.get("topic") for r in raw_rules):
            fault_inject_topics = tuple(r["topic"] for r in raw_rules)
        elif raw_rules is not None:
            # 规则 topic 非字符串曾被静默过滤：第二条垃圾规则
            # 消失后多规则归因检查只剩一条，凑数归因照样成立。
            fault_inject_topics_invalid = True
    tor_state = ""
    tor_state_invalid = False
    tor_countdown_s = None
    tor_countdown_invalid = False
    mrm_active = None
    mrm_active_invalid = False
    mrm_target_speed = None
    mrm_target_speed_invalid = False
    if tor_metrics is not None:
        # ⑫ R13：tor 值域。旧提取 str() 强转任意 state（123/dict
        # 都入账）、countdown NaN/负值直通、active 非 bool 静默
        # None——垃圾遥测与真终态同形。域外一律 invalid 显形，
        # 数值面压 None/空，判定面据 invalid 标记 FAIL。
        raw_state = tor_metrics.get("state")
        if raw_state is not None and raw_state != "":
            if isinstance(raw_state, str) and raw_state in _TOR_STATES:
                tor_state = raw_state
            else:
                tor_state_invalid = True
        raw_cd = tor_metrics.get("countdown_s")
        if raw_cd is not None:
            tor_countdown_s = _valid_float_domain(
                raw_cd, 0.0, _TOR_COUNTDOWN_MAX_S)
            tor_countdown_invalid = tor_countdown_s is None
        mrm = tor_metrics.get("mrm")
        if mrm is not None and not isinstance(mrm, dict):
            mrm_active_invalid = True
        if isinstance(mrm, dict):
            raw_act = mrm.get("active")
            if raw_act is not None:
                if isinstance(raw_act, bool):
                    mrm_active = raw_act
                else:
                    mrm_active_invalid = True
            raw_tgt = mrm.get("target_speed")
            if raw_tgt is not None:
                mrm_target_speed = _valid_float_domain(
                    raw_tgt, 0.0, _MRM_TARGET_SPEED_MAX_MPS)
                mrm_target_speed_invalid = mrm_target_speed is None

    return {
        "speed": speed,
        "speed_valid": speed_valid,
        "x": x,
        "y": y,
        "z": z,
        "heading": heading,
        "steer": steer,
        "steer_signed": steer_signed,
        "odd_in_odd": odd_in_odd,
        "odd_in_odd_invalid": odd_in_odd_invalid,
        "odd_violations": odd_violations,
        "odd_violations_invalid": odd_violations_invalid,
        "tor_state": tor_state,
        "tor_state_invalid": tor_state_invalid,
        "tor_countdown_s": tor_countdown_s,
        "tor_countdown_invalid": tor_countdown_invalid,
        "mrm_active": mrm_active,
        "mrm_active_invalid": mrm_active_invalid,
        "mrm_target_speed": mrm_target_speed,
        "mrm_target_speed_invalid": mrm_target_speed_invalid,
        "degrade_level": degrade_level,
        "degrade_level_invalid": degrade_level_invalid,
        "degrade_reason_name": degrade_reason_name,
        "degrade_reason_invalid": degrade_reason_invalid,
        "loc_trustworthy": loc_trustworthy,
        "loc_trustworthy_invalid": loc_trustworthy_invalid,
        "loc_critical": loc_critical,
        "loc_critical_invalid": loc_critical_invalid,
        "loc_reasons": loc_reasons,
        "loc_reasons_invalid": loc_reasons_invalid,
        "fault_inject_enabled": fault_inject_enabled,
        "fault_inject_enabled_invalid": fault_inject_enabled_invalid,
        "fault_inject_dropped": fault_inject_dropped,
        "fault_inject_dropped_invalid": fault_inject_dropped_invalid,
        "fault_inject_topics": fault_inject_topics,
        "fault_inject_topics_invalid": fault_inject_topics_invalid,
        "lane_error": lane_error,
        "road_edge_margin": road_edge_margin,
        "road_heading": road_heading,          # road_network 局部道路朝向（rad）或 None
        "road_s": road_s,                      # road_network 全局弧长（m）或 None
        "road_signed_offset": road_signed_offset,  # road_network 横向偏移（m）或 None
        "road_segment": road_segment,
        "lane_count": lane_count,
        "y_rel": y_rel,
        "min_forward_gap": min_forward_gap,
        "min_abs_gap": min_abs_gap,
        "obs_world": obs_world,        # 真值障碍（scene.obstacles）：物理安全校验/覆盖率分母
        "perceived_world": perceived_world,  # 感知原始输出：识别率 + 预警提前量用
        "driver_mode": str(metrics.get("driver_mode", "") or ""),
        "route_lane": int(metrics.get("route_lane", -1)),
        "entities": scn_entities if isinstance(scn_entities, list) else [],
        "tp_cycle_by_id": tp_cycle_by_id,
        "behavior_state": behavior_state,
        "active_scenario": active_scenario,
        "active_stage": active_stage,
        "selected_slot_index": selected_slot_index,
        "loc_mode": loc_mode,
        "maneuver_active": maneuver_active,
        "lane_width": lane_width,
        "lane_match_valid": lm_valid,
        "lane_match_offset": lm_offset,
        "lane_match_lane_id": lm_lane_id,
        "planning_target_offset": planning_target_offset,
    }


def _finite_number(value) -> float | None:
    """有限数值（bool/字符串/巨 int 不算），否则 None，不抛异常。"""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    try:
        out = float(value)
    except (OverflowError, ValueError):
        return None
    return out if math.isfinite(out) else None


def _sample_time_seconds(sample: dict) -> float:
    """Normalize evaluator timestamps without changing the legacy summary path."""
    demo_time = _finite_number(sample.get("t_demo"))
    if demo_time is not None:
        return demo_time
    raw = _finite_number(sample.get("timestamp"))
    if raw is None:
        return 0.0
    # Dashboard samples use Unix seconds; low-level message timestamps use
    # monotonic/realtime microseconds. Only the latter reach this magnitude.
    return raw / 1_000_000.0 if abs(raw) > 100_000_000_000.0 else raw


def _sample_time_identity(sample: dict) -> float | None:
    """⑩ R14: fault 证据样本的时间身份，损坏返回 None 不回退。

    `_sample_time_seconds` 的回退（t_demo 坏 → timestamp → 0）对
    汇总路径无害，对证据判定是删证据通道：尾窗增长样本
    t_demo=inf/nan/字符串被静默搬到 t=0，证据整条消失、fault
    判发生成立（可靠性席亲跑）。证据口径：t_demo 在场（非
    None）必须有限数值，坏了不许拿 timestamp 顶替；t_demo
    缺席/None 才认 timestamp，同样必须有限数值；两者皆无
    时间身份同样损坏。None = 缺席语义（既有代码以
    `get("t_demo") is not None` 判在场），不误杀。

    ⑩ R15: 符号维同属定义域——t_demo 是 demo 启动后已历
    秒数、timestamp 是 unix/单调微秒或已历秒数，两者都
    >= 0。负时间身份把尾窗增长样本搬到触发前整条消失
    （t_demo=-11/-0.5、timestamp=-11，两席亲跑），与
    inf 搬到 t=0 同一删证据通道。不设负容忍窗：容忍内
    的负落点同样能藏任意 pub 证据（-0.5 探针已实锤），
    容忍窗本身就是未登记的证据删除通道；时钟原点小负
    偏的样本整条规则 INCONCLUSIVE 显形，不静默定位。

    ⑩ R16: 上界/尺度维同属定义域，判定在 fault 收集期
    按运行时长域对账（见 `_fault_runtime_domain_s`）——
    本函数只给身份值与来源：t_demo 是已历秒数、绝对域；
    timestamp 原点未知（已历秒/unix 秒/单调微秒），须与
    样本集时间轴同尺度对账后才判越界，均匀 unix 轴不
    因原点大被误杀、elapsed 轴混入 unix 样本则整条
    INCONCLUSIVE。⑩ R17: 相对化同时进证据定位——
    offset 轴 _pubs 存相对值，基线/尾窗/段扫描与越界
    判定同用相对轴，只归一判定面不归一定位面照样删
    证据。⑩ R18: 相对化锚绑 fault epoch（marker
    fault_start_unix_s/mono_s），不取首样本原点——
    monitor 首帧滞后无界，首样本当原点会把证据窗口
    整体平移滞后量；offset 轴锚缺失/矛盾整条
    INCONCLUSIVE。⑩ R19: 锚匹配绑轴的时钟身份——
    只认 timestamp 来源轴，t_demo 绝对域不参与锚
    匹配/集群平移；非 offset 轴锚晚于首样本与
    elapsed 轴同量级歧义（小 mono 锚误匹配），
    不选锚、保持 elapsed 绝对域。首帧落在尾窗内
    时尾窗段扫描独立判增长，不靠尾窗起点前样本。
    """
    return _sample_time_identity_source(sample)[0]


def _sample_time_identity_source(
        sample: dict) -> tuple[float | None, str | None]:
    """时间身份值 + 来源（t_demo 绝对域 / timestamp 待对账）。"""
    if not isinstance(sample, dict):
        return None, None
    if sample.get("t_demo") is not None:
        demo_time = _finite_number(sample.get("t_demo"))
        if demo_time is None or demo_time < 0:
            return None, None
        return demo_time, "t_demo"
    raw = _finite_number(sample.get("timestamp"))
    if raw is None or raw < 0:
        return None, None
    return (raw / 1_000_000.0 if raw > 100_000_000_000.0
            else raw), "timestamp"


# ⑩ R16: 运行时长域余量——采样轮询/cleanup 收尾可越过
# 声明时长少许（collect interval 0.25s + monitor 收尾），
# 2s 覆盖收尾抖动；余量外的时间身份不是本趟运行的样本。
_FAULT_TIME_DOMAIN_MARGIN_S = 2.0
# 无声明时长域时的轴断裂界：monitor 采样 0.25s 量级，
# 证据时间轴出现 >30s 空洞即与样本集主轴脱节（远期
# 搬移形态），不靠 86400 绝对帽放行 t=999。
_FAULT_AXIS_GAP_S = 30.0


def _fault_runtime_domain_s(
        scenario: dict | None, criteria: dict | None,
        expected_duration_s: float | None) -> tuple[float, bool]:
    """⑩ R16: fault 证据时间身份的运行时长定义域上界。

    有限时长 fault 下，尾窗增长样本把时间身份搬到远超
    场景时长处（t_demo=25/999/1e308、混入 unix 量级
    timestamp，duration 20s），证据整条落到 fault 窗外
    被段扫描忽略、判发生成立——与 R15 负时间搬到触发
    前同一删证据通道，只是换了方向（架构席亲跑）。
    定义域取声明运行时长，与声明完整性 `_run_s` 同
    层级：duration_s > pass_criteria.max_duration_s
    （r157 形态 duration_s=0、max=60）> criteria
    max_duration_s > expected_duration_s；量程与声明
    检查同口径 (0,86400]，bool/非有限不算声明。无
    声明时退回声明量程绝对帽 86400 并标记未声明，
    收集期再以样本轴断裂对账兜底。返回 (上界, 是否
    有声明)。
    """
    def _declared(value) -> float | None:
        num = _finite_number(value)
        return num if num is not None and 0 < num <= 86400.0 \
            else None

    if isinstance(scenario, dict):
        bound = _declared(scenario.get("duration_s"))
        if bound is not None:
            return bound, True
        crit = scenario.get("pass_criteria")
        if isinstance(crit, dict):
            bound = _declared(crit.get("max_duration_s"))
            if bound is not None:
                return bound, True
    if isinstance(criteria, dict):
        bound = _declared(criteria.get("max_duration_s"))
        if bound is not None:
            return bound, True
    bound = _finite_number(expected_duration_s)
    if bound is not None and bound > 0:
        return min(bound, 86400.0), True
    return 86400.0, False


def _timestamp_delta_seconds(value: float, origin: float) -> float:
    """Return a relative duration for either seconds or microsecond timestamps."""
    delta = value - origin
    scale = 1_000_000.0 if max(abs(value), abs(origin)) > 100_000_000_000.0 else 1.0
    return delta / scale


def _p95(values: list[float]) -> float:
    if not values:
        return 0.0
    values = sorted(values)
    index = (len(values) - 1) * 0.95
    low = math.floor(index)
    high = math.ceil(index)
    if low == high:
        return values[low]
    return values[low] + (values[high] - values[low]) * (index - low)


def compute_formal_metrics(series: list[dict], samples: list[dict],
                           jerk_fail_mps3: float | None = None) -> dict:
    """Compute grouped, data-backed metrics for the unified result protocol.

    The trajectory ADE/FDE names are deliberately qualified as lane-tracking
    errors: they compare ego against the nearest lane center, not a prediction
    ground truth that the closed-loop evaluator does not possess.

    `jerk_fail_mps3`：数"连续几帧超阈"用的阈值（见 COMFORT_JERK_CONSEC_FAIL_FRAMES）。
    由调用方经 resolve_jerk_fail_mps3() 解析后传入 —— 门禁与这里必须同一个数。
    """
    if not series:
        return {
            "trajectory_metric_type": "closed_loop_lane_tracking",
            "trajectory_ade_m": None,
            "trajectory_fde_m": None,
            "comfort_accel_rms_mps2": None,
            "comfort_jerk_p95_mps3": None,
            "comfort_jerk_max_mps3": None,
            "comfort_jerk_max_run_frames": 0,
            "timing_sample_period_mean_s": None,
            "timing_sample_period_p99_s": None,
            "timing_sample_count": 0,
            "timing_clock": "wall",
        }
    times, used_sim_clock = _sample_clock_seconds(samples)
    lane_errors = [
        abs(float(metric.get("lane_error", 0.0) or 0.0)) for metric in series
    ]
    speeds = [float(metric.get("speed", 0.0) or 0.0) for metric in series]
    # 巡航 jerk：排除机动帧（变道/超车/掉头/泊车）。机动期转向 lock-to-lock、
    # 换挡、掉头跨道都会产生大 jerk，那是机动本身的动力学，不是"坐着颠"。
    # 与车道保持/跟车间距门禁同源：机动期横向穿越相邻车道，纵向动力学不代表
    # 舒适性问题。专项兜底由 safety_control 近场 TTC + 各机动门禁负责。
    maneuver = [bool(metric.get("maneuver_active")) for metric in series]

    # ── accel/jerk 的时间基：必须"逐对对齐 + 剔伪影"，否则会炸出假尖峰 ──
    # 两个真实故障（2026-10-09 实测 live probe 定位）：
    #   (1) 仿真结束后 collect_samples 每 interval 重复 append **冻结**的拓扑
    #       JSON → 一长串 dt=0 重复帧；dt 作分母 → 除法爆炸。
    #   (2) 墙钟（t_demo）在 CI 负载下非单调（实测 dt=−0.64s / 0.0192s），
    #       微小 dt 作分母同样爆炸。
    #   (3) 旧实现 `periods` 先过滤非正 dt（列表变短），却仍按 periods[index-1] /
    #       period_index=index 取 → 丢一个 period 就错位后面**所有** accel/jerk。
    # 修法：把 (dt, a, i0, i1) 打成**一个对齐的 pair 列表**，索引永不漂移；
    # dt 用**自相对下限**（本 run 正 dt 中位数的一半）剔掉重复帧与抖动微样本。
    # 下限自相对 → 自适应任意采样率，不写死 0.25s。
    raw_dts = [times[i] - times[i - 1] for i in range(1, len(times))]
    positive_dts = [dt for dt in raw_dts if dt > 0.0]
    dt_floor = 0.5 * statistics.median(positive_dts) if positive_dts else 0.0

    accel_pairs: list[dict] = []  # {"dt","a","i0","i1"}；i0/i1 为样本索引
    for i in range(1, len(times)):
        dt = times[i] - times[i - 1]
        if dt <= 0.0 or (dt_floor > 0.0 and dt < dt_floor):
            continue  # 重复帧 / 非单调 / 抖动微样本 → 不进分母
        accel_pairs.append(
            {
                "dt": dt,
                "a": (speeds[i] - speeds[i - 1]) / dt if i < len(speeds) else 0.0,
                "i0": i - 1,
                "i1": i,
            }
        )
    periods = [pair["dt"] for pair in accel_pairs]  # timing_* 用清洗后的正 dt 集

    jerk: list[float] = []
    # jerk 由相邻两个 accel 估计作差得到。要求两对在**样本上邻接**（丢帧/被守卫
    # 剔除的间隔会制造假尖峰，跳过）；maneuver 掩码作用于本对两端样本（原语义：
    # 机动期纵向动力学不代表舒适性问题）。
    for prev, cur in zip(accel_pairs, accel_pairs[1:]):
        if cur["i0"] != prev["i1"]:
            continue  # 样本不邻接 → 中间有被剔除的帧，不据此作差
        if maneuver[cur["i0"]] or maneuver[cur["i1"]]:
            continue
        jerk.append(abs((cur["a"] - prev["a"]) / cur["dt"]))

    # 连续超阈帧数（最长段）：判据用"持续几帧"而不是单帧极值 —— 0.25s 采样下刹车
    # 起点/换挡瞬态都会给出单帧大 jerk，见常量处注释。
    _jf = COMFORT_JERK_MAX_FAIL_MPS3 if jerk_fail_mps3 is None else float(jerk_fail_mps3)
    _run = _run_max = 0
    for _value in jerk:
        _run = _run + 1 if _value > _jf else 0
        _run_max = max(_run_max, _run)
    accel_rms = (
        math.sqrt(statistics.fmean(value * value for value in
                                   (pair["a"] for pair in accel_pairs)))
        if accel_pairs else 0.0
    )
    return {
        "trajectory_metric_type": "closed_loop_lane_tracking",
        "trajectory_ade_m": statistics.fmean(lane_errors),
        "trajectory_fde_m": lane_errors[-1],
        "comfort_accel_rms_mps2": accel_rms,
        "comfort_jerk_p95_mps3": _p95(jerk),
        "comfort_jerk_max_mps3": max(jerk) if jerk else 0.0,
        "comfort_jerk_max_run_frames": _run_max,
        "timing_sample_period_mean_s": statistics.fmean(periods) if periods else 0.0,
        "timing_sample_period_p99_s": _p95(periods),
        "timing_sample_count": len(series),
        "timing_clock": "sim" if used_sim_clock else "wall",
    }


def sign_flips(values: list[float], deadband: float) -> int:
    flips = 0
    prev = 0
    for value in values:
        sign = 1 if value > deadband else -1 if value < -deadband else 0
        if sign == 0:
            continue
        if prev and sign != prev:
            flips += 1
        prev = sign
    return flips


def _compute_perception_metrics(series: list[dict], timestamps: list[float]) -> dict:
    """Task 5：分层识别率 + 预警提前量。

    分层识别率（layered recognition rate）：
        把 truth 实体（flowsim scene.entities）按 type 分两层 — vehicle
        (car/truck/suv) 与 vru (pedestrian)。对每帧每层每个 truth 实体，
        在同帧 **感知输出**（scene.perceived → perceived_world）中查找距离
        ≤ PERCEPTION_MATCH_DIST_M 的最近一个；命中即视为"识别成功"。
        聚合所有帧得 vehicle / vru / overall 三档识别率。

        ⚠️ 历史坑（2026-09-21 修正）：perceived 曾经用 obs_world，而 obs_world 是
        monitor 从 vehicle/state **真值**构造的 —— 真值自比，识别率恒 1.0，感知链路
        坏掉也测不出来（实测 ground_truth 与 sensor 两种编排跑出一模一样的 1.000）。
        换成 scene.perceived（perception/obstacles 原始输出）需要两个前置修复，否则会被
        度量伪影压到 0.85/0.0：monitor 侧按障碍物时间戳就近取 ego 位姿（消一个感知周期
        的滞后），perception 侧带跨帧稳定 id（预警提前量要跨帧跟踪）。

    可观测性锥内化（2026-09-22）：
        分母 = **这份 pipeline 的感知输入级能知道什么**。`perception.mode=="sensor"`
        时感知只吃 `sensor/lidar_points`，看不到 ego 背后/超量程的东西 —— 把它们计入
        分母等于把"物理不可见"判成"漏检"（实测 urban_challenge 只有 27.2% 的真值在
        锥内，于是 sensor 模式无论多准都被压到 ~30% < PERCEPTION_RATE_FAIL）。
        其它模式（ground_truth 直通 `vehicle/state` 真值）不做锥内化：强行筛会让
        "actor 全程在视锥外"的场景分母归零、门禁从虚满分翻成无法判定。
        规格由 pipeline_perception_spec() 从在跑的 config 读；sensor 模式下若缺 ego
        的 y/heading，则退回"全部真值"旧口径并把 `perception_observability_applied`
        置 False，由 score() 打 WARN —— 不允许静默退回旧口径。

    预警提前量（warning lead time）：
        跟踪的键是**真值实体的身份**（flowsim entity id，跨帧天然稳定）。对每个前方
        真值实体：本帧只要有感知输出落在 PERCEPTION_MATCH_DIST_M 内即记 first_detect_ts；
        TTC = 该实体的前向距离 / ego 车速，首次跌破 TTC_CRITICAL_S 记 first_critical_ts。
        预警提前量 = first_critical_ts - first_detect_ts，对所有发生临界事件的实体取
        平均与最小值。

        ⚠️ 历史坑（2026-09-22 定位并修掉，sensor 模式唯一剩余的 FAIL）：早先按感知
        输出自己的 id 跨帧跟踪，而 perception/obstacles 的 id 是帧内局部的
        （perception_points.c 的 frame_id*100+ci），每帧都变 → 提前量恒 0 且凭空伪造
        出 11~16 个 critical event。改用 object_tracker 的航迹 id 也不行：实测同一辆
        车在 14m 处才首次出现（首次检测与临界同帧 → 提前量 0），12 个航迹 id 对应
        9 个 actor。按障碍（而非按某个内部 id）定义"何时检测到"才稳定。
        （代价：幻影感知不再能造出 critical event —— 本指标按真值定义障碍；感知
        假阳性导致的幽灵刹车属于另一个指标范畴，需要单独的正精度门禁。）
        反之，真值障碍变成临界却从未被命中 → 提前量 0，即"完全没预警"，要 FAIL。

    返回 dict，所有字段空数据时返回 0/空，不抛异常。
    """
    match_d2 = PERCEPTION_MATCH_DIST_M * PERCEPTION_MATCH_DIST_M
    frames_with_truth = 0
    frames_with_perceived = 0
    perceived_total = 0

    # 可观测性锥：仅在 sensor 模式下武装（见 pipeline_perception_spec 的 docstring）
    obs_sensor_mode, obs_fov_deg, obs_range_m = pipeline_perception_spec()
    obs_half_fov = math.radians(obs_fov_deg) * 0.5
    observability_applied = False
    truth_total_all = 0        # 全部真值（含锥外），仅用于算可观测性比例
    truth_total_observable = 0

    # ── 分层识别率累积器 ──
    # key = 'vehicle' / 'vru' / 'overall'；value = [matched, total]
    layer_counts: dict[str, list[int]] = {
        "vehicle": [0, 0],
        "vru": [0, 0],
        "static": [0, 0],
        "overall": [0, 0],
    }
    # 同时按细粒度 type 累积（car/truck/suv/pedestrian），用于诊断输出
    type_counts: dict[str, list[int]] = collections.defaultdict(lambda: [0, 0])

    # ── 预警提前量累积器 ──
    # obs_id → first detection ts（同 id 跨帧去重）
    first_detect_ts: dict[int, float] = {}
    # obs_id → first critical TTC ts（首次跌破 TTC_CRITICAL_S）
    first_critical_ts: dict[int, float] = {}
    # obs_id → 最小 TTC（用于报告 min_ttc_s）
    obs_min_ttc: dict[int, float] = {}
    # 已经记录过 first_critical 的 obs_id 集合，避免重复触发
    critical_recorded: set[int] = set()

    for i, m in enumerate(series):
        ts_i = timestamps[i] if i < len(timestamps) else 0.0
        ego_x = m["x"]
        # 可观测性锥需要 ego 的 y 与 heading（缺任一或非有限值 → 本帧退回旧口径）
        raw_ego_y = m.get("y")
        raw_ego_h = m.get("heading")
        pose_valid = obs_sensor_mode and all(
            isinstance(v, (int, float)) and math.isfinite(v)
            for v in (raw_ego_y, raw_ego_h)
        )
        if pose_valid:
            observability_applied = True
        # truth 实体：跳过 ego/tl/etc_gate 等基础设施
        truth = []       # 可观测子集（识别率的分母）
        truth_all = []   # 全部真值（预警提前量用；不筛锥，见下面的注释）
        for ent in m.get("entities", []):
            if not isinstance(ent, dict):
                continue
            etype = str(ent.get("type", "") or "")
            if etype in TRUTH_TYPE_INFRA or not etype:
                continue
            try:
                t = {
                    "id": ent.get("id"),
                    "type": etype,
                    "x": float(ent.get("x", 0.0) or 0.0),
                    "y": float(ent.get("y", 0.0) or 0.0),
                }
            except (TypeError, ValueError):
                continue
            truth_all.append(t)
            if pose_valid:
                truth_total_all += 1
                dx = t["x"] - float(ego_x)
                dy = t["y"] - float(raw_ego_y)
                if (math.hypot(dx, dy) > obs_range_m
                        or abs(angle_diff(math.atan2(dy, dx), float(raw_ego_h)))
                        > obs_half_fov):
                    continue  # 锥外：传感器物理上看不到，不计入分母
                truth_total_observable += 1
            truth.append(t)
        # perceived 障碍：感知输出（世界坐标，见函数 docstring 的"历史坑"）
        perceived = m.get("perceived_world", []) or []
        # 覆盖率的分母同样要锥内化：感知只可能"看不到物理不可见的东西"。
        # 用与识别率同一套可观测性（只在 sensor 模式武装）。否则"真值障碍全程在
        # 视锥外"的场景（city_comprehensive / multi_light）会把 coverage 打到 0.0%
        # 并报 perception dropout FAIL —— 那是把物理不可见判成感知掉线。
        obs_visible = False
        for o in (m.get("obs_world") or []):
            ox, oy = o.get("x"), o.get("y")
            if not pose_valid or not isinstance(ox, (int, float)) or not isinstance(oy, (int, float)):
                obs_visible = True   # 非 sensor 模式 / 缺位姿 / 缺坐标 → 退回旧口径
                break
            odx = float(ox) - float(ego_x)
            ody = float(oy) - float(raw_ego_y)
            if (math.hypot(odx, ody) <= obs_range_m
                    and abs(angle_diff(math.atan2(ody, odx), float(raw_ego_h))) <= obs_half_fov):
                obs_visible = True
                break
        if obs_visible:
            frames_with_truth += 1
        if perceived:
            frames_with_perceived += 1
        perceived_total += len(perceived)

        # 1) 分层识别率
        for t in truth:
            layer = TRUTH_LAYER_FOR_TYPE.get(t["type"], "static")
            layer_counts[layer][1] += 1
            layer_counts["overall"][1] += 1
            type_counts[t["type"]][1] += 1
            best_d2 = match_d2
            for p in perceived:
                dx = p["x"] - t["x"]
                dy = p["y"] - t["y"]
                d2 = dx * dx + dy * dy
                if d2 <= best_d2:
                    best_d2 = d2
            if best_d2 < match_d2:
                layer_counts[layer][0] += 1
                layer_counts["overall"][0] += 1
                type_counts[t["type"]][0] += 1

        # 2) 预警提前量：按**真值身份**跟踪 + TTC 监测。
        #    "检测到" = 本帧有感知输出落在该真值的匹配半径内；TTC 用该真值的前向距离。
        #    "前方" = 沿**车头方向**投影（与前一段视锥检查同一套朝向）。
        #    不用世界 +x：`rel_x = t.x − ego_x > 0` 只在 ego 朝 +x 时等价于"车头前方"。
        #    2026-09-24 实测 straight_road：ego 起步 heading=π（朝 −x）、中途掉头转 +x，
        #    接掉头前那 286 帧里 x 口径判"前方"的车其实都在车尾；而朝 −x 段真正在
        #    车头前方的车（x < ego.x）整段被漏掉 → TTC/提前量算在错的一侧、甚至
        #    零临界事件（city_comprehensive 那种"空集报 0.000"由此被误读成感知失效）。
        #    为什么不跟踪感知/航迹自己的 id：perception/obstacles 的 id 是帧内局部的
        #    （perception_points.c 的 frame_id*100+ci，每帧都变 → 提前量恒 0 且伪造
        #    critical event）；换成 object_tracker 的航迹 id 也不行 —— 实测同一辆车会在
        #    14m 处才首次出现（首次检测与临界同帧 → 提前量 0），且 12 个航迹 id 对应
        #    9 个 actor。仿真的真值身份天然稳定，而"系统何时检测到该障碍"本就是按
        #    障碍（而非按某个内部 id）定义的问题。
        ego_speed = m["speed"]
        # 缺 heading/y 的最小样本（单测与旧调用）退回世界 +x 口径 —— 与修复前等价，
        # 不改变那些路径的语义；真实采样里 heading 恒存在（见上方 sample 组装处）。
        _hdg = m.get("heading")
        if isinstance(_hdg, (int, float)):
            fwd_x, fwd_y = math.cos(_hdg), math.sin(_hdg)
        else:
            fwd_x, fwd_y = 1.0, 0.0
        ego_y_f = (float(raw_ego_y) if isinstance(raw_ego_y, (int, float))
                   else float(m.get("y") or 0.0))
        for t in truth_all:
            tid = t["id"]
            if tid is None:
                continue
            if any((p["x"] - t["x"]) ** 2 + (p["y"] - t["y"]) ** 2 <= match_d2
                   for p in perceived):
                if tid not in first_detect_ts:
                    first_detect_ts[tid] = ts_i
            along = (t["x"] - ego_x) * fwd_x + (t["y"] - ego_y_f) * fwd_y
            if along <= 0:
                continue  # 仅前方障碍纳入 TTC / 预警
            if ego_speed > 0.5 and not m.get("maneuver_active"):
                ttc = along / ego_speed
                if ttc < obs_min_ttc.get(tid, math.inf):
                    obs_min_ttc[tid] = ttc
                if ttc < TTC_CRITICAL_S and tid not in critical_recorded:
                    first_critical_ts[tid] = ts_i
                    critical_recorded.add(tid)

    # 汇总识别率 (无样本时为 0.0，避免虚假 100% 满分误导)
    def _rate(counts: list[int]) -> float:
        return counts[0] / counts[1] if counts[1] > 0 else 0.0

    rate_vehicle = _rate(layer_counts["vehicle"])
    rate_vru = _rate(layer_counts["vru"])
    rate_static = _rate(layer_counts["static"])
    rate_overall = _rate(layer_counts["overall"])
    rate_by_type = {t: _rate(c) for t, c in type_counts.items()}

    # 汇总预警提前量（秒）
    lead_times: list[float] = []
    for pid, crit_ts in first_critical_ts.items():
        det_ts = first_detect_ts.get(pid, crit_ts)
        lead = crit_ts - det_ts
        if lead >= 0:  # 异常负值（感知先于真值出现）跳过
            lead_times.append(lead)
    avg_lead = statistics.fmean(lead_times) if lead_times else 0.0
    min_lead = min(lead_times) if lead_times else 0.0
    # 预警提前量门禁只用"发生得最早"的前若干次 critical 事件：lead 由真值身份
    # 跟踪算出，远车/身后车的首次检测会污染最小值（见上面历史坑注释）。体检
    # 报告的 min_lead 正是被它压到 0.12s 而门禁判不了。排序取前 N 次取最小。
    lead_times.sort()
    min_lead_gate = min(lead_times[:WARNING_LEAD_CRITICAL_MIN]) if lead_times else 0.0
    min_ttc_overall = min(obs_min_ttc.values()) if obs_min_ttc else math.inf
    crit_event_count = len(lead_times)
    # 门禁用的 TTC 采用**同一条时间线**口径：逐帧取 ego 前方最近真值障碍的时距，
    # 只统计非机动帧且 ego 在运动（>0.5 m/s）的样本。critical_event_count 依赖
    # 真值身份匹配（受感知跟踪质量影响），不可回归，故不做门禁输入。
    ttc_gate_min = math.inf
    ttc_gate_min_speed = 0.0
    for m in series:
        if m.get("maneuver_active"):
            continue
        ego_speed = float(m.get("speed", 0.0) or 0.0)
        if ego_speed <= 0.5:
            continue
        ego_x = float(m.get("x", 0.0) or 0.0)
        ego_y = float(m.get("y", 0.0) or 0.0)
        best = math.inf
        # obs_world = 真值障碍（scene.obstacles 的 ego 相对位姿展成世界坐标），
        # 与 min_forward_gap / 覆盖率同源，不依赖 scene.entities 是否填充。
        for obs in m.get("obs_world", []) or []:
            if not isinstance(obs, dict):
                continue
            along = float(obs.get("x", 0.0) or 0.0) - ego_x
            if along <= 0.0:
                continue  # 仅前方障碍纳入 TTC
            if abs(float(obs.get("y", 0.0) or 0.0) - ego_y) > 1.75:
                continue  # 仅同车道
            best = min(best, along / max(ego_speed, 1e-6))
        if math.isfinite(best) and best < ttc_gate_min:
            ttc_gate_min = best
            ttc_gate_min_speed = ego_speed

    return {
        "recognition_rate_vehicle": rate_vehicle,
        "recognition_rate_vru": rate_vru,
        "recognition_rate_static": rate_static,
        "recognition_rate_overall": rate_overall,
        "recognition_rate_by_type": {t: round(r, 3) for t, r in rate_by_type.items()},
        "truth_count_vehicle": layer_counts["vehicle"][1],
        "truth_count_vru": layer_counts["vru"][1],
        "truth_count_static": layer_counts["static"][1],
        "truth_count_overall": layer_counts["overall"][1],
        "warning_lead_avg_s": avg_lead,
        "warning_lead_min_s": min_lead,
        "warning_lead_min_gate_s": min_lead_gate,
        "critical_event_count": crit_event_count,
        "min_ttc_s": min_ttc_overall if math.isfinite(min_ttc_overall) else None,
        "min_ttc_gate_s": ttc_gate_min if math.isfinite(ttc_gate_min) else None,
        "min_ttc_gate_speed_mps": ttc_gate_min_speed,
        "perceived_track_count": len(first_detect_ts),
        # 真值有障碍的帧里感知也有输出的比例（感知链路可用性）。
        # 分母 = "有**可观测**真值障碍"的帧（sensor 模式锥内化，见上面的注释）。
        "perception_coverage": (frames_with_perceived / frames_with_truth
                                if frames_with_truth else 1.0),
        "perceived_count_avg": perceived_total / len(series) if series else 0.0,
        # 可观测性：分母里锥内真值占全部真值的比例（解释识别率上限用），
        # 以及"锥内化是否真的生效"（False = 缺 ego y/heading，退回旧口径）。
        "perception_observable_ratio": (truth_total_observable / truth_total_all
                                        if truth_total_all else None),
        "perception_observability_applied": observability_applied,
        "perception_mode": "sensor" if obs_sensor_mode else "ground_truth",
        "perception_fov_deg": obs_fov_deg,
        "perception_range_m": obs_range_m,
    }


def collect_samples(duration: int, json_file: Path, interval: float,
                    scenario: str | None = None,
                    start_s: float | None = None,
                    start_d: float | None = None,
                    diag: dict | None = None) -> tuple[list[dict], int]:
    """采样循环。`diag` 非空时回填诊断计数（见下方 stat 累加）供 0 样本时定位：
    文件一直缺失 / 文件存在但 mtime 早于启动被判陈旧 / 文件在但解析不出内容。
    """
    if diag is not None:
        diag.update({"polls": 0, "missing": 0, "stale": 0, "invalid": 0, "valid": 0,
                     "duplicate": 0})

    try:
        json_file.unlink()
    except FileNotFoundError:
        pass

    started_wall = time.time()
    # 传 --scenario 给 demo.sh，确保 demo.sh 不会用 DEFAULT_SCENARIO（infinite_straight，
    # 无 route）覆盖 pipeline.json 的 scenario_file。否则 planning 运行时加载的是
    # infinite_straight，route_count=0，NOA guard 永远拒绝，模式停在 NP。
    cmd = [str(ROOT / "scripts" / "demo.sh"), "--no-browser"]
    if scenario:
        cmd += ["--scenario", scenario]
    if start_s is not None:
        cmd += ["--start-s", str(start_s)]
    if start_d is not None:
        cmd += ["--start-d", str(start_d)]
    cmd += [str(duration)]
    # 非交互调用方：topology 等不到就让 demo.sh 退出非零，评估器随即判"没采到样本"
    # 并打印采集层现场（而非静默空跑）。见 scripts/demo.sh 的 FLOW_REQUIRE_TOPOLOGY。
    run_env = os.environ.copy()
    run_env.setdefault("FLOW_REQUIRE_TOPOLOGY", "1")
    proc = subprocess.Popen(
        cmd,
        cwd=ROOT,
        env=run_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
        start_new_session=True,
    )

    # 兜底：评估器被 kill（SIGTERM/SIGINT，如 CI 超时）时不留孤儿 demo.sh ——
    # demo.sh 是 start_new_session 的独立会话，默认信号传播不到它。
    # 处理完清理后恢复默认处置并重发，保证进程按原语义终止（如 SIGTERM→143）。
    _demo_pgid = proc.pid

    def _kill_demo_session(sig, _frm):
        try:
            os.killpg(_demo_pgid, 15)
        except (ProcessLookupError, PermissionError, OSError):
            pass
        signal.signal(sig, signal.SIG_DFL)
        os.kill(os.getpid(), sig)

    _prev_sigterm = signal.signal(signal.SIGTERM, _kill_demo_session)
    _prev_sigint = signal.signal(signal.SIGINT, _kill_demo_session)

    samples: list[dict] = []
    started = time.monotonic()
    # 缓冲时间：demo.sh 自身总时长 = 构建(0-5s) + wait-for-JSON(最多 40s，见
    # scripts/demo.sh FLOW_TOPO_WAIT_STEPS；CI 并行 worker 下 monitor 首帧可 >15s)
    # + sleep 1+2 + 监控循环(duration + 每帧 fork python3 ~10s) + cleanup(3-5s)。
    # 旧值 duration+30s 在冷启动/CI 上经常不够，导致 SIGTERM 截断 demo.sh
    # 且孤儿进程残留。改为 duration+90s 覆盖最坏情况（40s wait + 余量）。
    deadline = started + duration + 90.0
    first_sample_seen = False
    while proc.poll() is None and time.monotonic() < deadline:
        if diag is not None:
            diag["polls"] += 1
        try:
            if json_file.stat().st_mtime < started_wall:
                if diag is not None:
                    diag["stale"] += 1
                time.sleep(interval)
                continue
        except FileNotFoundError:
            if diag is not None:
                diag["missing"] += 1
            time.sleep(interval)
            continue
        sample = load_json(json_file)
        if sample:
            # 仿真结束到 demo.sh 退出之间，monitor 已停写但本循环仍在轮询 →
            # 反复读到**同一份冻结 JSON**。若原样 append，会在尾部堆出一长串
            # dt=0 的重复帧，污染 jerk/accel/timing（2026-10-09 实测连续 18 帧
            # dt=0，把一次正常减速炸成 jerk 100+）。与上一帧完全相同即视为冻结
            # 重复，跳过 append（诊断计数 duplicate 便于回溯采集质量）。
            if samples and sample == samples[-1]:
                if diag is not None:
                    diag["duplicate"] += 1
                time.sleep(interval)
                continue
            samples.append(sample)
            if diag is not None:
                diag["valid"] += 1
            if not first_sample_seen:
                first_sample_seen = True
                # 收到首个有效样本后再给运行时长 + 30s 收尾缓冲，
                # 覆盖 demo.sh 监控循环的 python3 fork 开销 + cleanup。
                deadline = max(deadline, time.monotonic() + duration + 30.0)
        elif diag is not None:
            diag["invalid"] += 1
        time.sleep(interval)

    if diag is not None:
        # 收尾取文件终态：0 样本时这三条足以区分
        # 「monitor 没写」/「写了但被判陈旧（mtime 早于启动）」/「写了但内容是空的」。
        try:
            st = json_file.stat()
            diag["final_exists"] = True
            diag["final_size"] = st.st_size
            diag["final_mtime_delta_s"] = round(st.st_mtime - started_wall, 3)
        except FileNotFoundError:
            diag["final_exists"] = False
        diag["elapsed_s"] = round(time.monotonic() - started, 1)

    if proc.poll() is None:
        print(f"warning: demo.sh still running after {time.monotonic() - started:.1f}s, terminating",
              file=sys.stderr)
        # 用进程组信号确保 demo.sh 的子孙进程（flow_launcher / flowmond /
        # foxglove_bridge / flow_node_host）也被一并清理，避免孤儿残留。
        try:
            os.killpg(os.getpgid(proc.pid), 15)  # SIGTERM
            proc.wait(timeout=10.0)
        except (subprocess.TimeoutExpired, ProcessLookupError, PermissionError):
            try:
                os.killpg(os.getpgid(proc.pid), 9)  # SIGKILL
            except (ProcessLookupError, PermissionError):
                pass
            try:
                proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                pass
    # 读 demo.sh 输出仅用于展示（评估数据源是 /tmp/flow_topology.json 采样）。
    # 不能 read() 等 EOF：demo.sh 的后台 tail/grep 泄漏进程可能持有本管道写端
    # （stderr=STDOUT 继承），read() 将无限阻塞 → 评估挂死。用 select 限时读取，
    # 3s 无新数据即止，泄漏进程持管也不会阻塞评估。
    output = ""
    if proc.stdout:
        fd = proc.stdout.fileno()
        while True:
            try:
                ready, _, _ = select.select([fd], [], [], 3.0)
            except (OSError, ValueError):
                break  # 管道已关闭
            if not ready:
                break  # 3s 空闲 → 停止（可能仍有泄漏进程持有写端，不等待）
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break  # 真 EOF
            output += chunk.decode("utf-8", errors="replace")
        proc.stdout.close()
    signal.signal(signal.SIGTERM, _prev_sigterm)
    signal.signal(signal.SIGINT, _prev_sigint)
    if output:
        print(output.rstrip())
    return samples, proc.returncode or 0


# P3 诊断辅助：dump 单帧 sample 到 /tmp，供分析 NPC 瞬移根因。
class _DbgDumped:
    done = False

_dbg_dumped = _DbgDumped()


def _dbg_dump_sample(filename: str, sample: dict) -> None:
    """把单帧 entities 写到 /tmp/<filename>，仅保留 NPC 车辆 + ego，按 id 排序。
    sample 可以是 sample_metrics() 输出（entities 在顶层）或原始 topology JSON
    （entities 在 metrics.scene.entities）。"""
    import json as _json
    ents = sample.get("entities") if isinstance(sample, dict) else None
    if ents is None:
        scn = sample.get("scene", {}) if isinstance(sample, dict) else {}
        ents = scn.get("entities", []) if isinstance(scn, dict) else []
    rows = []
    for e in ents:
        if not isinstance(e, dict):
            continue
        t = e.get("type")
        if t in TRUTH_TYPE_VEHICLE or t == "ego":
            rows.append({
                "id": e.get("id"), "type": t,
                "x": e.get("x"), "y": e.get("y"),
                "vx": e.get("vx"), "tp_cycle": e.get("tp_cycle", 0),
                "heading": e.get("heading"),
            })
    rows.sort(key=lambda r: (r.get("type") != "ego", r.get("id", 0)))
    with open(f"/tmp/{filename}", "w") as fh:
        _json.dump({"entity_count": len(ents), "vehicles": rows}, fh, indent=2)


"""── 门禁有效性层 (liveness gate) ──────────────────────────────

本项目的门禁被静默绕过至少六次，每次机制不同：
  1. 分母为 0 → 比率算出满分   (truth_count_vru=0 → recognition_rate 1.000)
  2. 被检查量恒为 0 → 上界永满足 (kappa≡0 → `|kappa|>0.25` 永假)
  3. 判据写进 warnings → 可忽略  (steer_flip_rate)
  4. 上游欠采样 → 目标频率混叠
  5. 场景不含该情形 → 判据空跑
  6. 指标与事实错配        (warning_lead=51s 却发生碰撞)

逐条补特例永远落后一个，因为它们共享同一个结构缺陷：
**门禁不知道自己有没有真的测到东西。**

下面两个函数把「测到了吗」变成一等判据：

- `liveness_report()` —— 统计每个进入判据的量在整个 run 里的取值分布。
  恒为初值/恒为单值 = 该量结构性死掉，依赖它的判据全部无效。
  这一条不需要枚举「哪些量可能为零」，覆盖上面 1/2/5 三种。
- `require()` —— 判据显式声明前置条件；不满足时记为 INCONCLUSIVE
  并计入 failures，而不是 `continue` 掉。无法判定 ≠ 通过。
"""

# 必须"活着"的量：run 结束时若恒为单一值，说明上游链路断了。
# (字段名, 人类可读名, 允许恒定?) —— 允许恒定的量不参与死值判定。
LIVENESS_FIELDS = [
    ("speed",           "ego speed",        False),
    ("x",               "ego x",            False),
    # y/heading/steer may legitimately stay constant in straight-lane scenarios
    # (multi_light/oncoming cruise on a straight road). Scenario-specific gates
    # still validate them when curvature, lane change, or maneuver behavior is
    # expected; treating them as global hard liveness signals makes straight
    # scenarios fail despite a healthy pipeline.
    ("y",               "ego y",            True),
    ("heading",         "ego heading",      True),
    ("steer_signed",    "steer command",    True),
    ("lane_count",      "lane count",       True),   # 场景固定即合法
]



def resolve_max_lane_offset_m(criteria: dict | None = None,
                              lane_width_m: float | None = None,
                              explicit: float | None = None) -> float:
    """Resolve max_lane_offset_m Prefer: explicit CLI > criteria > width/2-0.1."""
    if explicit is not None:
        try:
            v = float(explicit)
            if math.isfinite(v) and v > 0.0:
                return v
        except (TypeError, ValueError):
            pass
    crit = criteria or {}
    raw = crit.get("max_lane_offset_m")
    if raw is not None:
        try:
            v = float(raw)
            if math.isfinite(v) and v > 0.0:
                return v
        except (TypeError, ValueError):
            pass
    width = float(lane_width_m) if lane_width_m is not None else DEFAULT_LANE_WIDTH_M
    if not math.isfinite(width) or width <= 0.0:
        width = DEFAULT_LANE_WIDTH_M
    return width / 2.0 - LANE_KEEP_MARGIN_M


def max_lane_offset_gate(series: list[dict], max_lane_offset_m: float) -> dict:
    """D2-10 gate: max abs(lane_match_offset) over cruise/follow valid frames vs threshold.

    Prefer A (老法师): skip maneuver_active frames (LEFT_CHANGE / RIGHT_CHANGE /
    UTURN / same spirit as lane_keep). Mid-LC |llt_offset| ≈ lane_width/2 is
    geometry before llt_id hysteresis, not tracking lag — gate owns cruise hold.
    Invalid / missing lane_match frames are skipped (A11). Returns a dict with
    verdict in {pass, fail, skip}, max_abs_llt_offset_m, frames_counted.
    score() maps fail→WARN by default; FAIL only under enforce_max_lane_offset.
    """
    counted = 0
    max_abs = 0.0
    for m in series or []:
        if m.get("maneuver_active"):
            continue
        if not m.get("lane_match_valid"):
            continue
        try:
            off = float(m.get("lane_match_offset"))
        except (TypeError, ValueError):
            continue
        if not math.isfinite(off):
            continue
        counted += 1
        max_abs = max(max_abs, abs(off))
    if counted == 0:
        return {
            "verdict": "skip",
            "max_abs_llt_offset_m": 0.0,
            "frames_counted": 0,
            "max_lane_offset_m": float(max_lane_offset_m),
        }
    fail = max_abs > float(max_lane_offset_m)
    return {
        "verdict": "fail" if fail else "pass",
        "max_abs_llt_offset_m": max_abs,
        "frames_counted": counted,
        "max_lane_offset_m": float(max_lane_offset_m),
    }


def lateral_target_chatter(series: list[dict]) -> dict:
    """统计 planning 横向目标（target_lane_offset）的跳变率与幅度。

    2026-10-22 超车摇摆故障的直接量化：故障时该值在相邻车道中心之间每帧
    阶跃一个车道宽（真实数据回放：1.40 次/s，幅度中位 2.96m，而同批数据的
    压线判据也会 FAIL —— 那是后果层判据）。本判据的价值在于直接指向
    planning 层的输出不稳，是根因层信号，不必等到车真骑到线上才红。

    抽成纯函数的原因：demo_evaluator 的门禁与 ci/gates/long_run_lane_keep.py
    的 Rule 要共用同一套口径（仓库铁律：同一判据不得有第二份实现）。

    只统计巡航帧（非机动、速度 > TARGET_CHATTER_MIN_SPEED）——显式变道/掉头
    本来就会让目标跳一个车道宽。

    返回 dict：
      frames      参与统计的帧数
      span_s      这些帧的时间跨度（s）
      jumps       跳变次数（相邻采样变化 > 0.5·lane_width）
      rate        跳变率（次/秒）
      amp_median  跳变幅度中位数（m）
      verdict     "fail" / "warn" / "ok" / "insufficient_data"
    """
    frames = [
        m for m in series
        if m.get("planning_target_offset") is not None
        and not m.get("maneuver_active")
        and float(m.get("speed", 0.0) or 0.0) > TARGET_CHATTER_MIN_SPEED
    ]
    out = {"frames": len(frames), "span_s": 0.0, "jumps": 0, "rate": 0.0,
           "amp_median": 0.0, "verdict": "insufficient_data"}
    if len(frames) < TARGET_CHATTER_MIN_FRAMES:
        return out
    span = _sample_time_seconds(frames[-1]) - _sample_time_seconds(frames[0])
    jumps: list[float] = []
    for prev, cur in zip(frames, frames[1:]):
        lane_w = float(cur.get("lane_width") or 3.5)
        delta = abs(float(cur["planning_target_offset"])
                    - float(prev["planning_target_offset"]))
        if delta > 0.5 * lane_w:
            jumps.append(delta)
    amp = statistics.median(jumps) if jumps else 0.0
    # span <= 0 说明样本没有可用时间戳 —— 此时 rate 无意义，**不能**据此判 ok。
    # 实测踩过：long_run_lane_keep 采样漏记时间戳 → span=0 → rate=0 →
    # 门禁对任何数据都返回 ok（永远绿的假门禁）。没有时间基准就明确报
    # insufficient_data，让调用方知道"这条没判"，而不是"A 这条通过了"。
    if span <= 0.0:
        out.update(span_s=0.0, jumps=len(jumps), amp_median=amp)
        return out
    rate = len(jumps) / span
    out.update(span_s=span, jumps=len(jumps), rate=rate, amp_median=amp)
    if rate >= TARGET_CHATTER_RATE_FAIL and amp >= TARGET_CHATTER_AMP_FAIL:
        out["verdict"] = "fail"
    elif rate >= TARGET_CHATTER_RATE_WARN:
        out["verdict"] = "warn"
    else:
        out["verdict"] = "ok"
    return out


def _grid_phase_distance(a: float, b: float, period: float) -> float:
    """环形距离：车道中心对 lane_width 取余后落在周长为 period 的圆上。"""
    d = abs(a - b) % period
    return min(d, period - d)


def lateral_target_offgrid(series: list[dict],
                           tol_m: float = LATERAL_GRID_TOL_M) -> dict:
    """判 planning 横向目标是否落在**合法车道中心**上（骑线检测）。

    见上方 LATERAL_GRID_TOL_M 注释块：target_lane_offset 是车道中心偏移，任何帧
    都必须与车道网格同相位；相位偏离 = 该帧目标不是车道中心。

    相位用**众数**估计（取邻域内样本最多的候选残差），避免被少数骑线帧带偏。

    ⚠ 众数法有盲区：若**全部**帧被系统性地偏了同一个量（例如车道中心公式本身
    被改错），众数会把那个偏掉的值当成相位而放行。故再对相位做一次**合法性**
    检查：车道中心相对道路参考线只能是半整数倍车道宽 → 相位必为 `w/2`
    （N 偶 / 单向路）或 `0`（N 奇双向路）。众数相位不落在二者之一即判 fail。

    抽成纯函数的原因同 lateral_target_chatter：demo_evaluator 与
    ci/gates/long_run_lane_keep.py 共用同一份口径（仓库铁律：不得有第二份实现）。

    返回 dict：
      frames     参与统计的帧数（有 target 且 lane_width 可用）
      offgrid    相位偏离 > tol_m 的帧数
      ratio      骑线帧占比
      max_dev_m  最大相位偏离 (m)
      phase_m    估计出的网格相位（target mod lane_width）
      phase_legal 众数相位是否落在 {0, w/2} 上
      verdict    "fail" / "ok" / "insufficient_data"
    """
    frames = [
        m for m in series
        if m.get("planning_target_offset") is not None
        and float(m.get("lane_width") or 0.0) > 1.0
    ]
    out = {"frames": len(frames), "offgrid": 0, "ratio": 0.0, "max_dev_m": 0.0,
           "phase_m": None, "phase_legal": True, "verdict": "insufficient_data"}
    if len(frames) < LATERAL_GRID_MIN_FRAMES:
        return out

    w_ref = statistics.median(float(m["lane_width"]) for m in frames)
    if w_ref <= 1.0:
        return out
    res = [float(m["planning_target_offset"]) % w_ref for m in frames]

    best_phase, best_n = res[0], -1
    for cand in res:
        n = sum(1 for r in res if _grid_phase_distance(r, cand, w_ref) <= tol_m)
        if n > best_n:
            best_n, best_phase = n, cand
    inliers = [r for r in res
               if _grid_phase_distance(r, best_phase, w_ref) <= tol_m]
    phase = statistics.median(inliers)

    devs = [_grid_phase_distance(r, phase, w_ref) for r in res]
    offgrid = sum(1 for d in devs if d > tol_m)
    ratio = offgrid / len(frames)
    # 相位合法性（防"全部帧被系统性带偏"骗过众数法）
    phase_legal = min(_grid_phase_distance(phase, w_ref * 0.5, w_ref),
                      _grid_phase_distance(phase, 0.0, w_ref)) <= tol_m
    out.update(frames=len(frames), offgrid=offgrid, ratio=ratio,
               max_dev_m=max(devs), phase_m=phase, phase_legal=phase_legal)
    out["verdict"] = ("fail" if (ratio > LATERAL_GRID_MAX_RATIO
                                 or not phase_legal) else "ok")
    return out


def liveness_report(series: list[dict]) -> dict:
    """统计每个受监控量的取值分布，识别结构性死值。

    返回 {field: {"unique": n, "min": .., "max": .., "dead": bool}}。
    dead=True 表示整个 run 只有一个取值 —— 依赖它的判据无意义。
    """
    report: dict[str, dict] = {}
    for field, label, may_be_const in LIVENESS_FIELDS:
        vals = [m[field] for m in series
                if field in m and isinstance(m[field], (int, float))
                and math.isfinite(m[field])]
        if not vals:
            report[field] = {"label": label, "unique": 0, "min": None,
                             "max": None, "dead": True, "reason": "no data"}
            continue
        uniq = len(set(round(v, 6) for v in vals))
        dead = (uniq <= 1) and not may_be_const
        report[field] = {
            "label": label, "unique": uniq,
            "min": min(vals), "max": max(vals),
            "dead": dead,
            "reason": "constant" if dead else "",
        }
    return report


def require(failures: list[str], gate_name: str, conditions: dict) -> bool:
    """判据前置条件检查。

    conditions: {人类可读的前置描述: bool}。任一为 False → 该判据无法判定，
    记为 INCONCLUSIVE 并计入 failures。**无法判定不等于通过** —— 这是与
    旧 `if n < MIN: continue` 的关键区别，后者把"没测到"渲染成 PASS。

    返回 True 表示前置齐备、调用方可以继续做实际判定。
    """
    unmet = [desc for desc, ok in conditions.items() if not ok]
    if unmet:
        failures.append(
            f"INCONCLUSIVE [{gate_name}]: cannot evaluate — " + "; ".join(unmet)
        )
        return False
    return True


def _valid_int_domain(value, lo: int, hi: int | None = None) -> int | None:
    """遥测整数字段值域单源：bool/小数/域外一律 None，不截断入账。"""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if not math.isfinite(float(value)) or not float(value).is_integer():
        return None
    ivalue = int(value)
    if ivalue < lo or (hi is not None and ivalue > hi):
        return None
    return ivalue


def _frame_degrade_level(frame: dict) -> int | None:
    return _valid_int_domain(frame.get("degrade_level"), 0, 3)


def _frame_dropped(frame: dict) -> int | None:
    return _valid_int_domain(frame.get("fault_inject_dropped"), 0)


def _frame_speed(frame: dict) -> float | None:
    """停稳断言用的速度：缺失/NaN/非数值/speed_valid=False 一律 None。

    sample_metrics 已把无效速度数值面压成 0.0 并置 speed_valid=False；
    直构 series（单测/探针）无 speed_valid 时按 speed 本身判。
    """
    if frame.get("speed_valid") is False:
        return None
    value = frame.get("speed")
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if not math.isfinite(float(value)):
        return None
    return float(value)


def _frame_time_seconds(frame: dict) -> float | None:
    """帧时基（t_demo/timestamp 秒）；缺失/bool/非有限一律 None。

    与 _sample_time_seconds 同口径（微秒级 timestamp 归一），
    但缺失不回退 0.0——时基缺席与时基为零是两回事，
    countdown/settle 过程判定靠它区分。
    """
    for _key in ("t_demo", "timestamp"):
        _v = frame.get(_key)
        if isinstance(_v, (int, float)) \
                and not isinstance(_v, bool) \
                and math.isfinite(float(_v)):
            return _sample_time_seconds(frame)
    return None


def _telemetry_invalid(frame: dict, key: str, valid) -> bool:
    if frame.get(f"{key}_invalid") is True:
        return True
    return key in frame and frame.get(key) is not None and valid(frame) is None


_L3_EXPECT_BOOL_KEYS = frozenset({
    "odd_exit", "tor_requested", "driver_takeover", "tor_timeout_mrm",
    "mrm_stop", "loc_untrustworthy", "loc_untrustworthy_final",
    "inject_causal",
})
_L3_EXPECT_STR_KEYS = frozenset({
    "odd_violation", "degrade_reason", "loc_reason", "inject_topic",
})
_L3_EXPECT_INT_KEYS = frozenset({"degrade_level_min", "inject_dropped_min"})
_L3_EXPECT_FLOAT_KEYS = frozenset({"final_speed_max_mps"})


def _evaluate_l3_expectations(series: list[dict], l3_expect) -> dict:
    """L3-P1 行为断言：ODD 退出 / TOR 请求 / 接管 / 超时 MRM / MRM 停稳。

    ⑫ r157 扩展：降级等级/原因、定位不可信/原因、注入回读与因果顺序、
    末速停稳 —— 传感器失效场景的判据必须断言"注入真生效 → 定位判不可信
    → 降级 → 停稳"这条链本身，而不是用均速/里程把降级停车判成失败，
    也不是把阈值调低凑绿。

    只在场景 ``pass_criteria.l3_expect`` 声明了期望时判定（默认场景零影响）。
    设计遵循仓库既有的 **require 语义**：遥测缺失 = 无法判定 ≠ 通过。
    未知键/类型错一律 FAIL：拼错的判据键静默忽略 = 判据不存在却报 PASS。

    ``series`` 是 ``sample_metrics`` 的逐帧输出（含 odd_*/tor_*/mrm_* /
    degrade_*/loc_*/fault_inject_* 字段）。
    返回 ``{"failures": [...], "warnings": [...]}``；同时把观测到的 L3 事实
    写进 summary（见 score() 的 l3_* 键），供回归对比与 FlowBoard 消费。
    """
    failures: list[str] = []
    warnings: list[str] = []
    # ⑫ R10：形状判定先于空集——声明写成字符串/列表/None 时旧序
    # `if not l3_expect` 把空列表/None 静默成无声明，score() 入口又
    # 把非 dict 过滤成 {}，整段断言被禁用却报 PASS。空 dict 才是
    # 合法的"未声明"。
    if isinstance(l3_expect, dict) and not l3_expect:
        return {"failures": failures, "warnings": warnings}
    if not isinstance(l3_expect, dict):
        return {"failures": [f"L3 expect must be an object, got {type(l3_expect).__name__}"],
                "warnings": warnings}

    # ── 判据本身先校验：未知键/类型错/空转阈值不许静默放行 ──
    known = (_L3_EXPECT_BOOL_KEYS | _L3_EXPECT_STR_KEYS
             | _L3_EXPECT_INT_KEYS | _L3_EXPECT_FLOAT_KEYS)
    for key in sorted(set(l3_expect) - known):
        failures.append(f"L3 expect: unknown key {key!r} (typo would silently "
                        f"disable the assertion; known: {sorted(known)})")
    for key in sorted(set(l3_expect) & _L3_EXPECT_BOOL_KEYS):
        if not isinstance(l3_expect[key], bool):
            failures.append(f"L3 expect: {key} must be bool, got {l3_expect[key]!r}")
    for key in sorted(set(l3_expect) & _L3_EXPECT_STR_KEYS):
        if not isinstance(l3_expect[key], str) or not l3_expect[key]:
            failures.append(f"L3 expect: {key} must be a non-empty string, "
                            f"got {l3_expect[key]!r}")
    for key in sorted(set(l3_expect) & _L3_EXPECT_INT_KEYS):
        v = l3_expect[key]
        if not isinstance(v, int) or isinstance(v, bool):
            failures.append(f"L3 expect: {key} must be int, got {v!r}")
    if isinstance(l3_expect.get("degrade_level_min"), int) \
            and not isinstance(l3_expect.get("degrade_level_min"), bool) \
            and not 1 <= l3_expect["degrade_level_min"] <= 3:
        failures.append("L3 expect: degrade_level_min must be in 1..3, "
                        f"got {l3_expect['degrade_level_min']!r}")
    if isinstance(l3_expect.get("inject_dropped_min"), int) \
            and not isinstance(l3_expect.get("inject_dropped_min"), bool) \
            and l3_expect["inject_dropped_min"] < 1:
        failures.append("L3 expect: inject_dropped_min must be >= 1 "
                        "(0 would assert nothing), "
                        f"got {l3_expect['inject_dropped_min']!r}")
    if "final_speed_max_mps" in l3_expect:
        v = l3_expect["final_speed_max_mps"]
        if not isinstance(v, (int, float)) or isinstance(v, bool) \
                or not math.isfinite(float(v)) or float(v) <= 0 or float(v) > 5.0:
            failures.append(f"L3 expect: final_speed_max_mps must be a finite "
                            f"positive number <= 5.0 (a stopped-ego bound; "
                            f"larger asserts nothing), got {v!r}")
    # 空转声明：bool 键全 false 且无其它键 = 声明了却什么都没断言。
    if not failures and not any(
            l3_expect.get(k) is True for k in _L3_EXPECT_BOOL_KEYS) and not (
            set(l3_expect) & (_L3_EXPECT_STR_KEYS | _L3_EXPECT_INT_KEYS
                              | _L3_EXPECT_FLOAT_KEYS)):
        failures.append("L3 expect: declaration asserts nothing "
                        "(all bool keys false, no other keys)")
    if failures:
        return {"failures": failures, "warnings": warnings}
    # ⑫ R14 入口守卫：series 形状坏（非 list / 帧非 dict）曾
    # 直接抛 AttributeError，门禁崩溃与 FAIL 不是一回事——
    # 垃圾输入必须显形 FAIL，不许靠异常把判定打没。
    if not isinstance(series, list) or any(
            not isinstance(f, dict) for f in series):
        return {"failures": [
            "L3 series must be a list of frame objects, got "
            f"{type(series).__name__}"], "warnings": warnings}
    _odd_relevant = bool(l3_expect.get("odd_exit")
                         or l3_expect.get("odd_violation")
                         or l3_expect.get("inject_causal"))
    _degrade_relevant = bool(l3_expect.get("degrade_level_min")
                             or l3_expect.get("degrade_reason")
                             or l3_expect.get("inject_causal"))
    _loc_relevant = bool(l3_expect.get("loc_untrustworthy")
                         or l3_expect.get("loc_reason")
                         or l3_expect.get("loc_untrustworthy_final")
                         or l3_expect.get("inject_causal"))
    _inject_relevant = bool(l3_expect.get("inject_dropped_min")
                            or l3_expect.get("inject_topic")
                            or l3_expect.get("inject_causal"))

    # ── 前置：声明了哪类断言，哪类遥测就必须真的存在 ──
    # monitor 未透传对应 metrics 时一律 None → INCONCLUSIVE，而不是"没观测到
    # 降级所以通过"。这正是 P0 那条教训（门禁判不准时 PASS 不可信）的延续。
    conditions: dict[str, bool] = {}
    if (l3_expect.get("odd_exit") or l3_expect.get("odd_violation")
            or l3_expect.get("inject_causal")):
        conditions["metrics.odd telemetry absent (odd_monitor not wired?)"] = \
            any(f.get("odd_in_odd") is not None for f in series)
    if (l3_expect.get("tor_requested") or l3_expect.get("driver_takeover")
            or l3_expect.get("tor_timeout_mrm") or l3_expect.get("mrm_stop")
            or l3_expect.get("inject_causal")):
        # ⑫ R12：inject_causal 的健康定义含 TOR/MRM 状态（注入前
        # 已 TOR 的系统不算健康），tor 遥测缺席时健康无据，
        # 与 degrade/loc/odd 同为因果前置，不以声明 tor 键为条件。
        conditions["metrics.tor telemetry absent (tor_manager not wired?)"] = \
            any(f.get("tor_state") or f.get("tor_state_invalid")
                or f.get("tor_countdown_invalid")
                or f.get("mrm_active_invalid")
                or f.get("mrm_target_speed_invalid") for f in series)
    if (l3_expect.get("degrade_level_min") or l3_expect.get("degrade_reason")
            or l3_expect.get("inject_causal")):
        conditions["metrics.degrade telemetry absent (monitor not exporting?)"] = \
            any(_frame_degrade_level(f) is not None for f in series)
    if (l3_expect.get("loc_untrustworthy") or l3_expect.get("loc_reason")
            or l3_expect.get("loc_untrustworthy_final")
            or l3_expect.get("inject_causal")):
        conditions["metrics.localization telemetry absent (monitor not caching?)"] = \
            any(f.get("loc_trustworthy") is not None for f in series)
    if (l3_expect.get("inject_dropped_min") or l3_expect.get("inject_topic")
            or l3_expect.get("inject_causal")):
        conditions["metrics.fault_inject telemetry absent (injection not enabled?)"] = \
            any(f.get("fault_inject_dropped") is not None for f in series)
    if conditions and not require(failures, "l3_telemetry_present", conditions):
        return {"failures": failures, "warnings": warnings}

    # ⑫ R10：遥测值域。等级 99/2.9、dropped 负值/小数曾被截断入账
    # 与真遥测同形；声明了对应断言时域外值一律 FAIL，不静默忽略。
    if (l3_expect.get("degrade_level_min") or l3_expect.get("degrade_reason")
            or l3_expect.get("inject_causal")) and any(
            _telemetry_invalid(f, "degrade_level", _frame_degrade_level)
            for f in series):
        failures.append(
            "L3 degrade: level telemetry invalid (must be int 0..3) "
            f"(seen: {sorted({repr(f.get('degrade_level')) for f in series if _telemetry_invalid(f, 'degrade_level', _frame_degrade_level)})})")
    if (l3_expect.get("inject_dropped_min") or l3_expect.get("inject_topic")
            or l3_expect.get("inject_causal")):
        if any(_telemetry_invalid(f, "fault_inject_dropped", _frame_dropped)
               for f in series):
            failures.append(
                "L3 fault injection: dropped telemetry invalid "
                "(must be a non-negative int count) "
                f"(seen: {sorted({repr(f.get('fault_inject_dropped')) for f in series if _telemetry_invalid(f, 'fault_inject_dropped', _frame_dropped)})})")
        _dropped_seq = [_frame_dropped(f) for f in series]
        _dropped_seq = [v for v in _dropped_seq if v is not None]
        if any(b < a for a, b in zip(_dropped_seq, _dropped_seq[1:])):
            failures.append(
                "L3 fault injection: dropped counter decreased "
                f"({_dropped_seq}) — counter reset/restart breaks "
                "injection attribution")

    # ⑫ R14 字段守卫：提取面 invalid 标记与直构 series 的
    # 类型/一致性同口径。非 bool 的 in_odd/loc/enabled、非
    # 字符串的 reason/violations/topics 曾被强转或静默过滤后
    # 与真遥测同形；loc_trustworthy 与 loc_critical 生产者
    # 恒互反（trustworthy = !critical），同值是拼凑；in_odd
    # 与 violations 非空、degrade>=L1 与 reason=none/空同理。
    def _str_seq_bad(value) -> bool:
        return value is not None and (
            not isinstance(value, (list, tuple))
            or any(not isinstance(v, str) or not v for v in value))

    if _odd_relevant:
        _bad = [i for i, f in enumerate(series)
                if f.get("odd_in_odd_invalid") is True
                or f.get("odd_violations_invalid") is True
                or (f.get("odd_in_odd") is not None
                    and not isinstance(f.get("odd_in_odd"), bool))
                or _str_seq_bad(f.get("odd_violations"))
                or (f.get("odd_in_odd") is True
                    and bool(f.get("odd_violations")))]
        if _bad:
            failures.append(
                "L3 ODD: odd telemetry invalid/inconsistent at "
                f"frames {_bad} (in_odd must be bool, violations "
                "a list of non-empty strings, and in-odd frames "
                "carry no violations)")
    if _degrade_relevant:
        _bad = [i for i, f in enumerate(series)
                if f.get("degrade_reason_invalid") is True
                or (f.get("degrade_reason_name") is not None
                    and not isinstance(f.get("degrade_reason_name"), str))
                or ((_frame_degrade_level(f) or 0) >= 1
                    and f.get("degrade_reason_name") in (None, "", "none"))]
        if _bad:
            failures.append(
                "L3 degrade: reason telemetry invalid/inconsistent "
                f"at frames {_bad} (reason must be a string, and "
                "level >= L1 must carry a stated reason)")
    if _loc_relevant:
        _bad = [i for i, f in enumerate(series)
                if f.get("loc_trustworthy_invalid") is True
                or f.get("loc_critical_invalid") is True
                or f.get("loc_reasons_invalid") is True
                or (f.get("loc_trustworthy") is not None
                    and not isinstance(f.get("loc_trustworthy"), bool))
                or (f.get("loc_critical") is not None
                    and not isinstance(f.get("loc_critical"), bool))
                or _str_seq_bad(f.get("loc_reasons"))
                or (isinstance(f.get("loc_trustworthy"), bool)
                    and isinstance(f.get("loc_critical"), bool)
                    and f.get("loc_trustworthy") is f.get("loc_critical"))]
        if _bad:
            failures.append(
                "L3 localization: loc telemetry invalid/inconsistent "
                f"at frames {_bad} (trustworthy/critical must be "
                "bool and opposite, reasons a list of non-empty "
                "strings)")
    if _inject_relevant:
        _bad = [i for i, f in enumerate(series)
                if f.get("fault_inject_enabled_invalid") is True
                or f.get("fault_inject_topics_invalid") is True
                or (f.get("fault_inject_enabled") is not None
                    and not isinstance(f.get("fault_inject_enabled"), bool))
                or _str_seq_bad(f.get("fault_inject_topics"))]
        if _bad:
            failures.append(
                "L3 fault injection: enabled/topics telemetry "
                f"invalid at frames {_bad} (enabled must be bool, "
                "rule topics non-empty strings — a garbage rule "
                "must not vanish from attribution)")

    # ⑫ R13：tor 值域 + 状态/执行一致性。旧判据只认四个状态名
    # 的 ever-observed：垃圾状态（FOO/123/dict 强转）、countdown
    # NaN/负值、mrm.active 非 bool、MRM 状态下 active 熄火、
    # active=true 挂在 ACTIVE/OFF 上，全照样 PASS。状态集与
    # 生产者 tor_state_name 单源（_TOR_STATES）；countdown 仅
    # TOR_REQUESTED 时可非零（生产者其余状态钳 0）；mrm.active
    # 与 state 同一 JSON 发布，只容忍 R12 的 1 帧采样偏差
    # （active 早一帧于 MRM 状态、或 MRM 状态首帧 active 未跟上
    # 且下一帧跟上），其余不一致是拼凑/垃圾遥测。
    _tor_relevant = bool(
        l3_expect.get("tor_requested") or l3_expect.get("driver_takeover")
        or l3_expect.get("tor_timeout_mrm") or l3_expect.get("mrm_stop")
        or l3_expect.get("inject_causal"))
    if _tor_relevant:
        _bad_states = sorted({
            repr(f.get("tor_state")) for f in series
            if f.get("tor_state_invalid") is True
            or (f.get("tor_state") not in (None, "")
                and f.get("tor_state") not in _TOR_STATES)})
        if _bad_states:
            failures.append(
                "L3 TOR: tor_state telemetry invalid (must be one of "
                f"{sorted(_TOR_STATES)}) (seen: {_bad_states})")
        _bad_cd = [i for i, f in enumerate(series)
                   if f.get("tor_countdown_invalid") is True
                   or (f.get("tor_countdown_s") is not None
                       and _valid_float_domain(
                           f.get("tor_countdown_s"), 0.0,
                           _TOR_COUNTDOWN_MAX_S) is None)
                   or (f.get("tor_state") in _TOR_STATES
                       and _valid_float_domain(
                           f.get("tor_countdown_s"), 0.0,
                           _TOR_COUNTDOWN_MAX_S) is None)
                   or (f.get("tor_state") in _TOR_STATES
                       and f.get("tor_state") != "TOR_REQUESTED"
                       and (_valid_float_domain(
                           f.get("tor_countdown_s"), 0.0,
                           _TOR_COUNTDOWN_MAX_S) or 0.0) > 0.0)]
        if _bad_cd:
            failures.append(
                "L3 TOR: countdown_s telemetry invalid/inconsistent "
                f"at frames {_bad_cd} (must be finite 0.."
                f"{_TOR_COUNTDOWN_MAX_S:g}s, present on tor frames, "
                "and 0 outside TOR_REQUESTED)")
        _bad_act = [i for i, f in enumerate(series)
                    if f.get("mrm_active_invalid") is True
                    or (f.get("mrm_active") is not None
                        and not isinstance(f.get("mrm_active"), bool))
                    or (f.get("tor_state") in _TOR_STATES
                        and not isinstance(f.get("mrm_active"), bool))]
        if _bad_act:
            failures.append(
                "L3 TOR: mrm.active telemetry invalid/missing at "
                f"frames {_bad_act} (must be bool on tor frames)")
        _bad_tgt = [i for i, f in enumerate(series)
                    if f.get("mrm_target_speed_invalid") is True
                    or (f.get("mrm_target_speed") is not None
                        and _valid_float_domain(
                            f.get("mrm_target_speed"), 0.0,
                            _MRM_TARGET_SPEED_MAX_MPS) is None)
                    or (f.get("tor_state") in _TOR_STATES
                        and _valid_float_domain(
                            f.get("mrm_target_speed"), 0.0,
                            _MRM_TARGET_SPEED_MAX_MPS) is None)
                    # ⑫ R14：生产者 target_speed 恒 0.0（MRM 停车
                    # 目标）；55 m/s 在值域内却不是停车目标，末帧
                    # 内容曾以此冒充 MRM 执行。
                    or (f.get("mrm_target_speed") is not None
                        and _valid_float_domain(
                            f.get("mrm_target_speed"), 0.0,
                            _MRM_TARGET_SPEED_MAX_MPS) not in (None, 0.0))]
        if _bad_tgt:
            failures.append(
                "L3 MRM: mrm.target_speed telemetry invalid/missing "
                f"at frames {_bad_tgt} (must be present on tor "
                "frames and 0 m/s — the producer MRM stop target)")
        _first_mrm_state = next(
            (i for i, f in enumerate(series)
             if f.get("tor_state") == "MRM"), None)
        for _i, _f in enumerate(series):
            _st, _act = _f.get("tor_state"), _f.get("mrm_active")
            if _st not in _TOR_STATES or not isinstance(_act, bool):
                continue
            _next_st = (series[_i + 1].get("tor_state")
                        if _i + 1 < len(series) else None)
            _next_act = (series[_i + 1].get("mrm_active")
                         if _i + 1 < len(series) else None)
            if _act and _st != "MRM" and not (
                    _st == "TOR_REQUESTED" and _next_st == "MRM"):
                failures.append(
                    "L3 terminal state: mrm.active=true at frame "
                    f"{_i} while tor_state={_st!r} — MRM execution "
                    "without the MRM state (beyond 1-frame sampling "
                    "tolerance) is spliced telemetry")
                break
            if not _act and _st == "MRM" and not (
                    _i == _first_mrm_state and _next_act is True):
                failures.append(
                    "L3 terminal state: tor_state=MRM at frame "
                    f"{_i} but mrm.active is not true — MRM state "
                    "without execution, or execution died while "
                    "the state stayed MRM")
                break
        # ⑫ R14 转移边全集 + 初始态 + tor 连续性 + 边守卫。
        # 旧判据只查终态回退/互斥：OFF->TOR、ACTIVE->TAKEOVER
        # 跳过 TOR、TOR->OFF、ACTIVE->OFF、首帧凭空 MRM/
        # TAKEOVER、终段 tor 空洞后末帧恢复，全是 ever-observed
        # 拼凑。边集与生产者 TOR_TRANSITIONS 逐边一致
        # （_TOR_EDGES）；首个 tor 帧只许 OFF/ACTIVE 启动形态，
        # 首现之后每帧都须有合法 tor_state（空洞 = 遥测死亡
        # 拼终局）。守卫按生产者 tick 语义：ACTIVE->TOR 须
        # ODD 已退出，TOR->ACTIVE/TAKEOVER->ACTIVE 须 ODD
        # 已回域，TOR->MRM 须倒计时贴近耗尽或系统故障
        # （degrade>0），TOR->TAKEOVER 须倒计时未耗尽，
        # MRM->OFF 须已停稳。⑫ R15 守卫证据 fail-closed：
        # 守卫须正证据在场（odd/degrade 转移两帧遥测齐全且
        # 方向成立），证据缺席不得整段跳过——odd 全程 None
        # 的 TOR 链、degrade 全程缺席的 ACTIVE->MRM 曾因
        # all() 在 None 上为假而整段放行，声明面没有别处
        # 补这格。证据缺失 = 守卫无据 = INCONCLUSIVE FAIL，
        # 与 require 语义一致。
        _tor_idx = [i for i, f in enumerate(series)
                    if f.get("tor_state") in _TOR_STATES]
        if _tor_idx:
            _first_tor = _tor_idx[0]
            if series[_first_tor].get("tor_state") not in ("OFF", "ACTIVE"):
                failures.append(
                    "L3 TOR: first tor_state "
                    f"{series[_first_tor].get('tor_state')!r} at frame "
                    f"{_first_tor} — series must start from OFF/ACTIVE, "
                    "a terminal/TOR state cannot appear from nowhere")
            _holes = [i for i in range(_first_tor, len(series))
                      if series[i].get("tor_state") not in _TOR_STATES]
            if _holes:
                failures.append(
                    "INCONCLUSIVE [l3_tor_continuity]: tor_state "
                    f"telemetry hole at frames {_holes} after first "
                    f"tor frame {_first_tor} — state continuity to "
                    "the end is unproven")
            for _i in range(_first_tor + 1, len(series)):
                _prev, _cur = series[_i - 1], series[_i]
                _ps, _cs = _prev.get("tor_state"), _cur.get("tor_state")
                if _ps not in _TOR_STATES or _cs not in _TOR_STATES:
                    continue
                if _cs not in _TOR_EDGES[_ps]:
                    # 采样混叠有界容忍（R14 真跑实锤）：启动期
                    # ODD 已退出时 OFF->ACTIVE->TOR 两边可落
                    # 在同一采样间隔，ACTIVE 从未被采到
                    # （takeover/timeout 真跑 frame8 OFF->TOR、
                    # countdown 9.9/9.7 新鲜、此前 odd 持续
                    # 退出 7 帧）。只容忍首个非 OFF 转移且
                    # odd 此前持续退出 >=3 帧、countdown 新鲜
                    # 的形态；其余表外边一律 FAIL。
                    _aliased = (
                        _ps == "OFF" and _cs == "TOR_REQUESTED"
                        and all(f.get("tor_state") == "OFF"
                                for f in series[_first_tor:_i])
                        and _i - _first_tor >= 3
                        and all(f.get("odd_in_odd") is False
                                for f in series[_i - 3:_i + 1])
                        and isinstance(
                            _cur.get("tor_countdown_s"),
                            (int, float))
                        and not isinstance(
                            _cur.get("tor_countdown_s"), bool)
                        and float(_cur["tor_countdown_s"])
                        > _TOR_TIMEOUT_GUARD_MAX_CD_S)
                    if not _aliased:
                        failures.append(
                            f"L3 TOR: illegal transition {_ps} -> "
                            f"{_cs} at frame {_i} — not an edge in "
                            "the producer TOR state machine, "
                            "spliced telemetry")
                        break
                    continue
                _odd_now = (_prev.get("odd_in_odd"),
                            _cur.get("odd_in_odd"))
                _deg_now = (_frame_degrade_level(_prev),
                            _frame_degrade_level(_cur))
                _guard = None
                _odd_evidence = all(
                    isinstance(v, bool) for v in _odd_now)
                _deg_evidence = all(v is not None for v in _deg_now)
                _fault_evidence = _deg_evidence and any(
                    v > 0 for v in _deg_now)
                if (_ps, _cs) == ("ACTIVE", "TOR_REQUESTED") \
                        and not (_odd_evidence
                                 and _cur.get("odd_in_odd") is False):
                    _guard = (
                        "TOR requested without proven ODD exit "
                        f"(odd_in_odd prev/cur={_odd_now}) — guard "
                        "evidence missing or still in ODD")
                elif (_ps, _cs) in (("TOR_REQUESTED", "ACTIVE"),
                                    ("DRIVER_TAKEOVER", "ACTIVE")) \
                        and not (_odd_evidence
                                 and _cur.get("odd_in_odd") is True):
                    _guard = (
                        "returned to ACTIVE without proven ODD "
                        f"re-entry (odd_in_odd prev/cur={_odd_now}) "
                        "— guard evidence missing or still out "
                        "of ODD")
                elif (_ps, _cs) == ("ACTIVE", "MRM") \
                        and not _fault_evidence:
                    _guard = (
                        "MRM from ACTIVE without proven system "
                        f"fault (degrade prev/cur={_deg_now}) — "
                        "guard evidence missing or degrade L0")
                elif (_ps, _cs) == ("TOR_REQUESTED", "MRM"):
                    _cd = _valid_float_domain(
                        _prev.get("tor_countdown_s"), 0.0,
                        _TOR_COUNTDOWN_MAX_S)
                    _timeout_evidence = (
                        _cd is not None
                        and _cd <= _TOR_TIMEOUT_GUARD_MAX_CD_S)
                    if not (_timeout_evidence or _fault_evidence):
                        _guard = (
                            f"MRM at countdown {_cd} remaining "
                            f"with degrade prev/cur={_deg_now} — "
                            "neither TOR timeout nor system-fault "
                            "guard evidence is present")
                elif (_ps, _cs) == ("TOR_REQUESTED", "DRIVER_TAKEOVER"):
                    _cd = _valid_float_domain(
                        _prev.get("tor_countdown_s"), 0.0,
                        _TOR_COUNTDOWN_MAX_S)
                    if _cd is None or _cd <= 0.0:
                        _guard = ("takeover after countdown already "
                                  "exhausted or countdown evidence "
                                  "missing — timeout MRM guard "
                                  "fires first")
                elif (_ps, _cs) == ("MRM", "OFF"):
                    # 生产者 MRM_COMPLETE 须 |speed|<0.1 保持
                    # settle 1.5s；旧守卫 prev+cur <=1.0 比
                    # 生产者松一格，0.9 一帧即 OFF 照样 PASS。
                    _settle_run = 0
                    _j = _i - 1
                    while _j >= 0 and series[_j].get(
                            "tor_state") == "MRM":
                        _v = _frame_speed(series[_j])
                        if _v is None or abs(_v) \
                                > _MRM_SETTLE_SPEED_MAX_MPS:
                            break
                        _settle_run += 1
                        _j -= 1
                    _cur_spd = _frame_speed(_cur)
                    # ⑫ R16 settle 跨度：帧数只在采样间隔恒定
                    # 时等价时长，四帧同一时间戳证明不了保持
                    # 1.0s。时基全在场时停稳首帧到 OFF 跨度
                    # 须 >=0.75s；时基半缺席 = 过程无据；
                    # 全缺席保留帧数口径（名义采样假设明说）。
                    _settle_times = [
                        _frame_time_seconds(series[_k])
                        for _k in range(
                            _i - _settle_run, _i)] + [
                        _frame_time_seconds(_cur)]
                    _settle_span = None
                    _settle_time_bad = False
                    _settle_cluster_detail = ""
                    if all(t is not None
                           for t in _settle_times):
                        _settle_span = (
                            _settle_times[-1]
                            - _settle_times[0])
                        # ⑫ R17 区间完整性：首尾跨度不证明
                        # 保持——同刻样本 + OFF 晚到 0.75s、
                        # 中间 100s 空洞、内点时基倒退曾
                        # 全 PASS。时基须单调（单步倒退
                        # >1s 或 >=2 步倒退判无据，单帧
                        # 墙钟抖动容忍）、相邻间隔
                        # <=1.0s、覆盖跨度（每间隔至多计
                        # 0.5s，空洞不计入保持时长）
                        # >=0.75s。
                        _settle_dts = [
                            b - a for a, b in zip(
                                _settle_times,
                                _settle_times[1:])]
                        # ⑫ R18 覆盖密度/倒退容忍：覆盖按
                        # 时基高水位推进计，倒退后重走同一
                        # 段时间不重复计覆盖；每间隔至多计
                        # 0.375s、相邻间隔 <=0.75s、平均
                        # 间隔 <=0.5s，dt=1.0 稀疏样本凑
                        # 不满密度；单步/累计倒退 >0.75s
                        # 判无据（墙钟抖动余量）。
                        _settle_cover = 0.0
                        _settle_hw = _settle_times[0]
                        for _t in _settle_times[1:]:
                            if _t > _settle_hw:
                                _settle_cover += min(
                                    _t - _settle_hw,
                                    _MRM_SETTLE_COVER_CAP_R18_S)
                                _settle_hw = _t
                        _settle_back = -sum(
                            d for d in _settle_dts if d < 0)
                        # ⑫ R19 去重密度：同刻复制样本把
                        # 平均间隔稀释到界内时， distinct
                        # 时间戳的真实采样密度仍是稀疏/
                        # 振荡形态（[0,.75,.75,.75]+OFF
                        # 1.5 帧数密度过关、distinct 间隔
                        # 0.75）。distinct 平均间隔与覆盖
                        # 另算一份同界判定。
                        # ⑫ R20 epsilon 簇稀释：只去同刻
                        # 时 1ms 孪生帧（[20,20.001,20.75,
                        # 20.751,21.5,21.501]）把 0.75s
                        # 稀疏三簇的平均间隔稀释到界内、
                        # 覆盖帽恰过线。distinct 前按
                        # <0.1s 聚类合并近同刻簇（R21：
                        # eps 上沿封 0.06/0.09s 偏移
                        # 稀释），密度按簇代表（簇首
                        # 锚点）另算；锚点聚类使密集
                        # dt=0.04 阶梯逐簇推进、不整段
                        # 并成一簇，簇尾真实采样时长
                        # 计入覆盖防锚点截尾误杀阶梯。
                        _cluster_times = []
                        _cluster_last = None
                        for _t in sorted(set(_settle_times)):
                            # 含界聚类：恰 eps 整点孪生同簇
                            # （浮点 20.1-20.0=0.1000...014，
                            # 容差 1e-9 防整点漏簇；合法
                            # dt=0.5 与密集 dt=0.1 阶梯锚点
                            # 逐簇推进不误杀）
                            if not _cluster_times or (
                                    _t - _cluster_times[-1]
                                    > _MRM_SETTLE_CLUSTER_EPS_S
                                    + 1e-9):
                                _cluster_times.append(_t)
                            _cluster_last = _t
                        _distinct_dts = [
                            b - a for a, b in zip(
                                _cluster_times,
                                _cluster_times[1:])]
                        _distinct_cover = sum(min(
                            d, _MRM_SETTLE_COVER_CAP_R18_S)
                            for d in _distinct_dts)
                        if _cluster_times \
                                and _cluster_last is not None:
                            _distinct_cover += min(
                                _cluster_last
                                - _cluster_times[-1],
                                _MRM_SETTLE_CLUSTER_EPS_S)
                        _distinct_bad = bool(
                            _distinct_dts and (
                                sum(_distinct_dts)
                                / len(_distinct_dts)
                                > _MRM_SETTLE_MAX_MEAN_GAP_S
                                or _distinct_cover
                                < _MRM_SETTLE_MIN_SPAN_S))
                        if _distinct_bad:
                            _settle_cluster_detail = (
                                "; near-duplicate settle "
                                "timestamps (<="
                                f"{_MRM_SETTLE_CLUSTER_EPS_S:g}"
                                "s apart) count as one "
                                "sampling epoch: "
                                f"{len(_cluster_times)} epochs, "
                                "mean epoch gap "
                                f"{sum(_distinct_dts) / len(_distinct_dts):.3f}s"
                                " — provide genuinely sampled "
                                "stopped MRM frames (nominal "
                                "0.25s sampling, mean epoch "
                                "gap <= "
                                f"{_MRM_SETTLE_MAX_MEAN_GAP_S:g}"
                                "s) before OFF")
                        if _distinct_bad or (_settle_dts and (
                                min(_settle_dts)
                                < -_MRM_SETTLE_BACK_TOL_S
                                or _settle_back
                                > _MRM_SETTLE_BACK_TOL_S
                                or sum(1 for d in _settle_dts
                                       if d < 0) >= 2
                                or max(_settle_dts)
                                > _MRM_SETTLE_MAX_GAP_R18_S
                                or sum(max(d, 0.0)
                                       for d in _settle_dts)
                                / len(_settle_dts)
                                > _MRM_SETTLE_MAX_MEAN_GAP_S
                                or _settle_cover
                                < _MRM_SETTLE_MIN_SPAN_S)):
                            _settle_time_bad = True
                    elif any(t is not None
                             for t in _settle_times):
                        _settle_time_bad = True
                    # 时长优先：负载下采样可只采到 3 个停稳
                    # 帧（r157 真跑实锤），3 帧 + 时基跨度
                    # >=0.75s 同样证明停稳时长；无时基仍须
                    # >=4 帧名义采样口径。同刻拼凑跨度 0
                    # 仍 FAIL。
                    _settle_frames_ok = (
                        _settle_run >= _MRM_SETTLE_MIN_FRAMES
                        or (_settle_run
                            >= _MRM_SETTLE_MIN_FRAMES - 1
                            and _settle_span is not None
                            and _settle_span
                            >= _MRM_SETTLE_MIN_SPAN_S))
                    if not _settle_frames_ok \
                            or _cur_spd is None \
                            or abs(_cur_spd) \
                            > _MRM_SETTLE_SPEED_MAX_MPS \
                            or _settle_time_bad \
                            or (_settle_span is not None
                                and _settle_span
                                < _MRM_SETTLE_MIN_SPAN_S):
                        _guard = (
                            "MRM completed to OFF without proven "
                            f"settle (stopped MRM frames before "
                            f"OFF={_settle_run}, settle span="
                            f"{_settle_span}, OFF speed="
                            f"{_cur_spd}) — MRM-complete guard "
                            "requires |speed| <= "
                            f"{_MRM_SETTLE_SPEED_MAX_MPS:g} m/s "
                            f"held for >= "
                            f"{_MRM_SETTLE_MIN_FRAMES} sampled "
                            "MRM frames spanning >= "
                            f"{_MRM_SETTLE_MIN_SPAN_S:g}s when "
                            "timestamps are present"
                            f"{_settle_cluster_detail} "
                            "(评估器容差契约 "
                            "docs/EVALUATOR_CONTRACT.md"
                            "#settle-density)")
                elif _ps == _cs == "TOR_REQUESTED":
                    _cd = _valid_float_domain(
                        _prev.get("tor_countdown_s"), 0.0,
                        _TOR_COUNTDOWN_MAX_S)
                    if _cd is not None and _cd <= 0.0:
                        _guard = ("countdown exhausted but state "
                                  "stayed TOR_REQUESTED — timeout "
                                  "transition overdue")
                if _guard:
                    failures.append(
                        f"L3 TOR guard: {_ps} -> {_cs} at frame "
                        f"{_i}: {_guard}")
                    break

    odd_exit_frames = [f for f in series if f.get("odd_in_odd") is False]
    # ⑫ R11：ODD 退出按连续段计（段起点 = 真实退出起点，violation
    # 后换入不重置起点）；inject_causal 时 ODD 断言与因果锚同定义——
    # 注入后持续退出（连续 3 帧）才算，注入前闪烁/两帧退出拼凑不算。
    causal = bool(l3_expect.get("inject_causal"))
    first_drop = next((i for i, f in enumerate(series)
                       if (_frame_dropped(f) or 0) > 0), None)
    odd_segments: list[tuple[int, int]] = []
    _seg_start = None
    for _i, _f in enumerate(series):
        if _f.get("odd_in_odd") is False:
            if _seg_start is None:
                _seg_start = _i
        elif _seg_start is not None:
            odd_segments.append((_seg_start, _i - 1))
            _seg_start = None
    if _seg_start is not None:
        odd_segments.append((_seg_start, len(series) - 1))
    sustained_post_odd = [
        seg for seg in odd_segments
        if seg[1] - seg[0] >= 2
        and first_drop is not None and seg[0] >= first_drop]
    tor_states = [f.get("tor_state", "") for f in series]
    tor_req_frames = [f for f in series if f.get("tor_state") == "TOR_REQUESTED"]
    takeover_frames = [f for f in series if f.get("tor_state") == "DRIVER_TAKEOVER"]
    mrm_frames = [f for f in series if f.get("tor_state") == "MRM"]
    mrm_active_frames = [f for f in series if f.get("mrm_active") is True]

    # ── ① ODD 必须真的退出（由分类器判定，非强制标记）──
    if l3_expect.get("odd_exit") and causal:
        # ⑫ R11：因果声明下断言与锚同定义。旧口径断言只查"曾经
        # 退出"、锚取持续退出，注入前两帧退出即可拼凑整链而注入后
        # ODD 从未退出照样 PASS。
        if not sustained_post_odd:
            failures.append(
                "L3 ODD: inject_causal requires a sustained out-of-ODD "
                "excursion (3+ consecutive frames) starting at/after "
                f"the first injection drop (frame {first_drop}); "
                f"out-of-ODD segments seen: {odd_segments or 'none'}")
        elif not any(v for seg in sustained_post_odd
                     for j in range(seg[0], seg[1] + 1)
                     for v in (series[j].get("odd_violations") or ())):
            failures.append(
                "L3 ODD: sustained post-injection exit but violations[] "
                "was empty — classifier marked out-of-ODD without a "
                "stated reason")
    elif l3_expect.get("odd_exit"):
        if not odd_exit_frames:
            failures.append(
                "L3 ODD: expected an out-of-ODD excursion but odd.in_odd was never false "
                f"(states seen: {sorted({f.get('odd_in_odd') for f in series}, key=str)})"
            )
        else:
            viol = sorted({v for f in odd_exit_frames for v in (f.get("odd_violations") or ())})
            if not viol:
                failures.append(
                    "L3 ODD: in_odd became false but violations[] was empty "
                    "— classifier marked out-of-ODD without a stated reason"
                )

    # ── ② TOR 请求必须发出 ──
    if l3_expect.get("tor_requested") and not tor_req_frames:
        failures.append(
            f"L3 TOR: expected state TOR_REQUESTED but never observed (states: {sorted({str(s) for s in tor_states})})"
        )

    # ── ③ 驾驶员接管必须被观察到 ──
    if l3_expect.get("driver_takeover") and not takeover_frames:
        failures.append(
            "L3 TOR: expected DRIVER_TAKEOVER but never observed "
            f"(states: {sorted({str(s) for s in tor_states})})"
        )

    # ── ④ TOR 超时 → MRM ──
    if l3_expect.get("tor_timeout_mrm") and not mrm_frames:
        failures.append(
            "L3 MRM: expected TOR timeout to escalate into MRM but MRM never observed "
            f"(states: {sorted({str(s) for s in tor_states})})"
        )
    # TOR_REQUESTED 段内 countdown 过程（⑫ R14 单调按段 +
    # R15 跳变/冻结）：ODD 回域后再次退出是新一轮 TOR，
    # countdown 合法重置，全局单调曾误杀合法第二轮；但
    # 只查不回涨挡不住 10->2.4 一帧跳变喂满足超时守卫、
    # 9.9 冻结 20 帧后跳到低位——倒计时过程本身无据。
    # 降幅界与帧时基对账：t_demo/timestamp 在场时容忍
    # dt + 2.5s 稀疏容忍，无时基时容忍 2.5s；精确冻结
    # 超过 8 帧或时基跨度 >2s 判冻结遥测。
    _frame_time = _frame_time_seconds

    _freeze_cd = None
    _freeze_len = 0
    _freeze_start_t = None
    for _i in range(1, len(series)):
        prev, cur = series[_i - 1], series[_i]
        if prev.get("tor_state") != "TOR_REQUESTED" \
                or cur.get("tor_state") != "TOR_REQUESTED":
            _freeze_cd, _freeze_len, _freeze_start_t = None, 0, None
            continue
        a = _valid_float_domain(
            prev.get("tor_countdown_s"), 0.0, _TOR_COUNTDOWN_MAX_S)
        b = _valid_float_domain(
            cur.get("tor_countdown_s"), 0.0, _TOR_COUNTDOWN_MAX_S)
        if a is None or b is None:
            _freeze_cd, _freeze_len, _freeze_start_t = None, 0, None
            continue
        if b > a + 1e-6:
            failures.append(
                f"L3 TOR: countdown increased ({a:.2f}s → {b:.2f}s) — expected monotonic decrease"
            )
            break
        _t_prev, _t_cur = _frame_time(prev), _frame_time(cur)
        _dt = (_t_cur - _t_prev) if (
            _t_prev is not None and _t_cur is not None) else None
        # ⑫ R16：时基在场时单步界随 dt 收紧——旧界 dt+2.5
        # 在密集帧下给 10 倍速率上限；负 dt 单帧墙钟抖动
        # 按 dt=0 计（整段倒退由聚合判定把关）。
        _drop_bound = (max(_dt, 0.0)
                       + _TOR_COUNTDOWN_STEP_TOL_S
                       if _dt is not None
                       else _TOR_COUNTDOWN_MAX_DROP_S)
        if a - b > _drop_bound + 1e-6:
            failures.append(
                f"L3 TOR: countdown jumped {a:.2f}s → {b:.2f}s "
                f"at frame {_i} (drop {a - b:.2f}s exceeds "
                f"{_drop_bound:.2f}s bound for the sampling "
                "interval) — countdown process is spliced, "
                "timeout is unproven")
            break
        if _freeze_cd is not None and abs(b - _freeze_cd) <= 1e-9:
            _freeze_len += 1
        else:
            _freeze_cd, _freeze_len = b, 1
            _freeze_start_t = _t_cur
        _freeze_span = (_t_cur - _freeze_start_t) if (
            _t_cur is not None and _freeze_start_t is not None) else None
        if _freeze_len > _TOR_COUNTDOWN_FREEZE_MAX_FRAMES or (
                _freeze_len >= 3 and _freeze_span is not None
                and _freeze_span > 2.0):
            failures.append(
                f"L3 TOR: countdown frozen at {b:.2f}s for "
                f"{_freeze_len} consecutive TOR frames ending "
                f"at frame {_i} — countdown telemetry/process "
                "is frozen, timeout is unproven")
            break
    # ⑫ R16 countdown 聚合过程界：单步/单通道容忍组合后
    # 整段仍可拼凑——每帧顶格降 2.5s 四帧走完 10s、epsilon
    # 微漂绕过精确冻结、dt 一帧跳 100s 把采样缺席读成倒计
    # 时走完、时基整段倒退回退无时基容忍。按 TOR 连续段
    # 聚合对账：总降幅 vs 时基总跨度（容忍固定不随帧数
    # 放大）、近冻结窗口速率、时基空洞/倒退。无时基按
    # 名义采样 0.25s/帧对账（稀疏采样须带时基证明，
    # 否则与密集拼凑不可分）；时基半缺席判过程无据。
    _seg_bounds = []
    _seg_lo = None
    for _i, _f in enumerate(series):
        if _f.get("tor_state") == "TOR_REQUESTED":
            if _seg_lo is None:
                _seg_lo = _i
        elif _seg_lo is not None:
            _seg_bounds.append((_seg_lo, _i - 1))
            _seg_lo = None
    if _seg_lo is not None:
        _seg_bounds.append((_seg_lo, len(series) - 1))
    for _lo, _hi in _seg_bounds:
        if _hi <= _lo:
            continue
        _cds = [_valid_float_domain(
            series[_k].get("tor_countdown_s"), 0.0,
            _TOR_COUNTDOWN_MAX_S) for _k in range(_lo, _hi + 1)]
        if any(c is None for c in _cds):
            continue  # 值域判定已显形，不重复判过程
        _times = [_frame_time(series[_k])
                  for _k in range(_lo, _hi + 1)]
        _total_drop = _cds[0] - _cds[-1]
        _agg = None
        if all(t is not None for t in _times):
            _dts = [b - a for a, b in zip(_times, _times[1:])]
            _span = _times[-1] - _times[0]
            if max(_dts) > _TOR_FRAME_MAX_GAP_S:
                _agg = (
                    "INCONCLUSIVE [l3_tor_countdown_process]: "
                    f"TOR frame time gap {max(_dts):.2f}s in "
                    f"segment frames {_lo}-{_hi} exceeds "
                    f"{_TOR_FRAME_MAX_GAP_S:g}s — countdown "
                    "process during the sampling hole is "
                    "unproven")
            elif sum(1 for d in _dts if d < 0) >= 3 \
                    or _span < -1.0 or min(_dts) \
                    < -_TOR_SEGMENT_BOUNDARY_BACK_TOL_S:
                _agg = (
                    "INCONCLUSIVE [l3_tor_countdown_process]: "
                    "TOR frame timebase runs backwards in "
                    f"segment frames {_lo}-{_hi} (span "
                    f"{_span:.2f}s) — countdown rate against "
                    "a reversed timebase is unproven")
            elif _total_drop > max(_span, 0.0) \
                    + _TOR_COUNTDOWN_AGGREGATE_TOL_S + 1e-6:
                _agg = (
                    "L3 TOR: countdown aggregate drop "
                    f"{_total_drop:.2f}s over {_span:.2f}s "
                    f"timebase span in segment frames "
                    f"{_lo}-{_hi} exceeds span + "
                    f"{_TOR_COUNTDOWN_AGGREGATE_TOL_S:g}s "
                    "tolerance — per-step tolerance composed "
                    "into an aggregate rate splice, timeout "
                    "is unproven")
            else:
                for _k in range(len(_times)):
                    _j = max(
                        (j for j in range(_k)
                         if _times[_k] - _times[j] >=
                         _TOR_COUNTDOWN_NEAR_FREEZE_MIN_SPAN_S),
                        default=None)
                    if _j is None:
                        continue
                    _wspan = _times[_k] - _times[_j]
                    _wdrop = _cds[_j] - _cds[_k]
                    if _wdrop < _TOR_COUNTDOWN_NEAR_FREEZE_RATE \
                            * _wspan:
                        _agg = (
                            "L3 TOR: countdown near-frozen "
                            f"(drop {_wdrop:.3f}s over "
                            f"{_wspan:.2f}s window ending at "
                            f"frame {_lo + _k}) — countdown "
                            "rate far below the timebase, "
                            "timeout process is unproven")
                        break
        elif any(t is not None for t in _times):
            _agg = (
                "INCONCLUSIVE [l3_tor_countdown_process]: "
                f"TOR segment frames {_lo}-{_hi} carry "
                "timestamps on only some frames — countdown "
                "rate is unproven")
        else:
            _intervals = _hi - _lo
            if _total_drop > _TOR_COUNTDOWN_NOMINAL_DT_S \
                    * _intervals \
                    + _TOR_COUNTDOWN_AGGREGATE_TOL_S + 1e-6:
                _agg = (
                    "L3 TOR: countdown aggregate drop "
                    f"{_total_drop:.2f}s over {_intervals} "
                    f"untimestamped TOR intervals in segment "
                    f"frames {_lo}-{_hi} exceeds nominal "
                    f"{_TOR_COUNTDOWN_NOMINAL_DT_S:g}s/frame "
                    f"+ {_TOR_COUNTDOWN_AGGREGATE_TOL_S:g}s "
                    "tolerance — sparse sampling must carry "
                    "timestamps to prove its rate, timeout "
                    "is unproven")
            else:
                _win = 12
                for _k in range(_win, len(_cds)):
                    if _cds[_k - _win] - _cds[_k] < \
                            _TOR_COUNTDOWN_NEAR_FREEZE_RATE \
                            * _TOR_COUNTDOWN_NOMINAL_DT_S \
                            * _win:
                        _agg = (
                            "L3 TOR: countdown near-frozen "
                            f"(drop "
                            f"{_cds[_k - _win] - _cds[_k]:.3f}s "
                            f"over {_win} untimestamped TOR "
                            f"intervals ending at frame "
                            f"{_lo + _k}) — countdown rate far "
                            "below nominal sampling, timeout "
                            "process is unproven")
                        break
        if _agg:
            failures.append(_agg)
            break
    # ⑫ R17 countdown 跨段聚合 + 重入重置语义：聚合
    # 容忍只给一份，不按 TOR 段数重复发放——1 帧
    # ACTIVE 切开三段、每段总降幅吃满跨度+2.5s 时
    # 10s 倒计时约 3s 走完曾 PASS。全部 TOR 段总降幅
    # 与首末 TOR 帧总跨度（无时基按名义采样间隔数）
    # 对账；时基跨段半缺席判过程无据。生产者重入
    # TOR 时 countdown 重置到配置值：后续段入口不得
    # 低于首段入口减容忍（容忍随入段采样间隔放大，
    # 稀疏采样首样本可已走掉一个间隔），续段承接
    # 旧值继续走与生产者语义矛盾，慢速续走同判。
    if len(_seg_bounds) > 1:
        _seg_cds = []
        _seg_times = []
        _cds_ok = True
        for _lo, _hi in _seg_bounds:
            _cds = [_valid_float_domain(
                series[_k].get("tor_countdown_s"), 0.0,
                _TOR_COUNTDOWN_MAX_S)
                for _k in range(_lo, _hi + 1)]
            if any(c is None for c in _cds):
                _cds_ok = False
                break
            _seg_cds.append(_cds)
            _seg_times.append([
                _frame_time(series[_k])
                for _k in range(_lo, _hi + 1)])
        if _cds_ok:
            _cross = None
            _first_entry = _seg_cds[0][0]
            for _s in range(1, len(_seg_bounds)):
                _lo = _seg_bounds[_s][0]
                _gap_allow = _TOR_COUNTDOWN_REENTRY_TOL_S
                _t_entry = _frame_time(series[_lo])
                _t_before = _frame_time(series[_lo - 1]) \
                    if _lo > 0 else None
                _t_prev_end = _seg_times[_s - 1][-1]
                # ⑫ R18 段界单调：前段末帧 -> 入段前帧
                # -> 入口帧时基倒退超抖动容忍，段界
                # 本身即拼凑（把入段前帧时间戳挪早
                # 还能放大下面的重入间隔容忍）。
                _boundary = [_t_prev_end, _t_before,
                             _t_entry]
                _between = [
                    _frame_time(series[_k])
                    for _k in range(
                        _seg_bounds[_s - 1][1], _lo + 1)]
                _between = [t for t in _between
                            if t is not None]
                if all(t is not None for t in _boundary) \
                        and (_boundary[1] < _boundary[0]
                             - _TOR_SEGMENT_BOUNDARY_BACK_TOL_S
                             or _boundary[2] < _boundary[1]
                             - _TOR_SEGMENT_BOUNDARY_BACK_TOL_S
                             or _boundary[2] < _boundary[0]
                             - _TOR_SEGMENT_BOUNDARY_BACK_TOL_S
                             or any(
                                 b < a
                                 - _TOR_SEGMENT_BOUNDARY_BACK_TOL_S
                                 for a, b in zip(
                                     _between,
                                     _between[1:]))):
                    _cross = (
                        "INCONCLUSIVE "
                        "[l3_tor_countdown_process]: TOR "
                        f"segment boundary at frame {_lo} "
                        "timebase runs backwards (previous "
                        f"segment end {_boundary[0]:.2f}s, "
                        f"pre-entry {_boundary[1]:.2f}s, "
                        f"entry {_boundary[2]:.2f}s) — "
                        "cross-segment countdown process "
                        "is unproven")
                    break
                if _t_entry is not None \
                        and _t_before is not None:
                    # 重入容忍封顶：间隔再大容忍至多
                    # 2.5s，采样空洞不发放容忍。
                    _gap_allow = min(
                        max(_gap_allow,
                            _t_entry - _t_before),
                        _TOR_COUNTDOWN_REENTRY_TOL_MAX_S)
                if _seg_cds[_s][0] < _first_entry \
                        - _gap_allow - 1e-6:
                    _cross = (
                        "L3 TOR: TOR segment starting at "
                        f"frame {_lo} entered at countdown "
                        f"{_seg_cds[_s][0]:.2f}s, below the "
                        f"first TOR entry {_first_entry:.2f}s "
                        f"minus {_gap_allow:.2f}s tolerance — "
                        "producer resets countdown to the "
                        "configured value on TOR re-entry, a "
                        "segment continuing the previous "
                        "countdown is spliced telemetry")
                    break
            if _cross is None:
                _sum_drop = sum(c[0] - c[-1]
                                for c in _seg_cds)
                _all_times = [t for seg in _seg_times
                              for t in seg]
                if all(t is not None for t in _all_times):
                    _total_span = (_seg_times[-1][-1]
                                   - _seg_times[0][0])
                    if _sum_drop > max(_total_span, 0.0) \
                            + _TOR_COUNTDOWN_AGGREGATE_TOL_S \
                            + 1e-6:
                        _cross = (
                            "L3 TOR: countdown aggregate "
                            f"drop {_sum_drop:.2f}s across "
                            f"{len(_seg_bounds)} TOR "
                            f"segments over {_total_span:.2f}s "
                            "total timebase span exceeds span "
                            f"+ {_TOR_COUNTDOWN_AGGREGATE_TOL_S:g}s "
                            "single tolerance — aggregate "
                            "tolerance must not be re-issued "
                            "per segment, timeout is unproven")
                elif any(t is not None for t in _all_times):
                    _cross = (
                        "INCONCLUSIVE "
                        "[l3_tor_countdown_process]: TOR "
                        "segments carry timestamps on only "
                        "some segments — cross-segment "
                        "countdown rate is unproven")
                else:
                    _intervals = (_seg_bounds[-1][1]
                                  - _seg_bounds[0][0])
                    if _sum_drop > \
                            _TOR_COUNTDOWN_NOMINAL_DT_S \
                            * _intervals \
                            + _TOR_COUNTDOWN_AGGREGATE_TOL_S \
                            + 1e-6:
                        _cross = (
                            "L3 TOR: countdown aggregate "
                            f"drop {_sum_drop:.2f}s across "
                            f"{len(_seg_bounds)} "
                            "untimestamped TOR segments over "
                            f"{_intervals} intervals exceeds "
                            "nominal "
                            f"{_TOR_COUNTDOWN_NOMINAL_DT_S:g}s"
                            "/frame + "
                            f"{_TOR_COUNTDOWN_AGGREGATE_TOL_S:g}s "
                            "single tolerance — aggregate "
                            "tolerance must not be re-issued "
                            "per segment, timeout is "
                            "unproven")
            if _cross:
                failures.append(_cross)
    # ⑫ R15 tor_timeout 语义绑倒计时证据：声明超时进 MRM
    # 须有 TOR->MRM 转移、转移前 countdown 近耗尽、且该
    # TOR 段自新鲜 countdown（>2.5s）连续走完（跳变/冻结
    # 已由过程守卫把关）。degrade>0 系统故障边是合法 MRM
    # 入边，但证明不了超时——cd=9 + degrade L1 曾冒充
    # tor_timeout_mrm PASS；只声明 mrm_stop 时故障边合法。
    if l3_expect.get("tor_timeout_mrm") and mrm_frames:
        _mrm_entry = next(
            (i for i in range(1, len(series))
             if series[i].get("tor_state") == "MRM"
             and series[i - 1].get("tor_state") != "MRM"), None)
        if _mrm_entry is None or series[_mrm_entry - 1].get(
                "tor_state") != "TOR_REQUESTED":
            failures.append(
                "L3 MRM: tor_timeout_mrm declared but MRM was "
                "not entered from TOR_REQUESTED — a system-fault "
                "or direct MRM entry does not prove TOR timeout")
        else:
            _prev_cd = _valid_float_domain(
                series[_mrm_entry - 1].get("tor_countdown_s"),
                0.0, _TOR_COUNTDOWN_MAX_S)
            _seg_start = _mrm_entry - 1
            while _seg_start > 0 and series[_seg_start - 1].get(
                    "tor_state") == "TOR_REQUESTED":
                _seg_start -= 1
            _entry_cd = _valid_float_domain(
                series[_seg_start].get("tor_countdown_s"),
                0.0, _TOR_COUNTDOWN_MAX_S)
            if _prev_cd is None or _prev_cd \
                    > _TOR_TIMEOUT_GUARD_MAX_CD_S:
                failures.append(
                    "L3 MRM: tor_timeout_mrm declared but MRM "
                    f"entered at countdown {_prev_cd} remaining "
                    f"(frame {_mrm_entry}) — countdown was not "
                    "near exhaustion, timeout is unproven "
                    "(a system-fault edge does not prove timeout)")
            elif _entry_cd is None or _entry_cd \
                    <= _TOR_TIMEOUT_GUARD_MAX_CD_S:
                failures.append(
                    "L3 MRM: tor_timeout_mrm declared but the "
                    "TOR segment began at countdown "
                    f"{_entry_cd} (frame {_seg_start}) — no "
                    "fresh-countdown TOR duration is proven, "
                    "timeout is unproven")
            else:
                # ⑫ R19 容忍叠加总预算：聚合容忍与超时
                # 守卫容忍串联吃满时 cd10 密集帧 5s 走到
                # 2.5 即 MRM（聚合超额 2.5 + 出口剩余
                # 2.5，超时提前 5s）。超额（段总降幅 -
                # 时基跨度，无时基按名义采样跨度）与
                # 出口剩余合计只给一份 2.5s 预算；出口
                # 剩余另与出口采样间隔对账（步界
                # dt+0.75 同口径，密集间隔下 prev=2.5
                # 是耗尽前触发，稀疏间隔下合法）。
                _seg_times = [
                    _frame_time(series[_k])
                    for _k in range(
                        _seg_start, _mrm_entry)]
                _span = None
                if all(t is not None for t in _seg_times):
                    _span = (_seg_times[-1]
                             - _seg_times[0])
                elif not any(t is not None
                             for t in _seg_times):
                    _span = (_TOR_COUNTDOWN_NOMINAL_DT_S
                             * max(len(_seg_times) - 1, 0))
                _excess = None
                if _span is not None:
                    _excess = ((_entry_cd - _prev_cd)
                               - _span)
                _t_prev = _seg_times[-1] if _seg_times \
                    else None
                _t_mrm = _frame_time(series[_mrm_entry])
                _exit_dt = None
                if _t_prev is not None \
                        and _t_mrm is not None:
                    _exit_dt = _t_mrm - _t_prev
                elif len(_seg_times) >= 2 and all(
                        t is not None
                        for t in _seg_times[-2:]):
                    _exit_dt = (_seg_times[-1]
                                - _seg_times[-2])
                if _excess is not None and _excess \
                        + _prev_cd \
                        > _TOR_COUNTDOWN_AGGREGATE_TOL_S \
                        + 1e-6:
                    failures.append(
                        "L3 MRM: tor_timeout_mrm countdown "
                        f"tolerance stacking (aggregate "
                        f"excess {_excess:.2f}s + exit "
                        f"remaining {_prev_cd:.2f}s exceeds "
                        f"the single "
                        f"{_TOR_COUNTDOWN_AGGREGATE_TOL_S:g}s "
                        "budget, segment frames "
                        f"{_seg_start}-{_mrm_entry - 1}) — "
                        "aggregate and timeout-guard "
                        "tolerances composed into an early "
                        "timeout, timeout is unproven — "
                        "fix: let the countdown actually "
                        "run down in sampled time (denser "
                        "sampling or a longer TOR segment) "
                        "so aggregate excess plus exit "
                        "remaining fits the single budget "
                        "(评估器容差契约 "
                        "docs/EVALUATOR_CONTRACT.md"
                        "#evaluator-tolerance-budget)")
                elif _exit_dt is not None and (
                        _exit_dt
                        < -_TOR_SEGMENT_BOUNDARY_BACK_TOL_S
                        or _prev_cd > min(
                            _TOR_TIMEOUT_GUARD_MAX_CD_S,
                            max(_exit_dt, 0.0)
                            + _TOR_COUNTDOWN_STEP_TOL_S)
                        + 1e-6):
                    failures.append(
                        "L3 MRM: tor_timeout_mrm MRM "
                        f"entered at countdown "
                        f"{_prev_cd:.2f}s remaining over a "
                        f"{_exit_dt:.2f}s exit sampling "
                        "interval — countdown could not "
                        "have exhausted between the last "
                        "TOR sample and MRM at this "
                        "sampling density, timeout is "
                        "unproven — fix: enter MRM only "
                        "after a sampled TOR frame shows "
                        "the countdown within one sampling "
                        "interval of exhaustion "
                        "(评估器容差契约 "
                        "docs/EVALUATOR_CONTRACT.md"
                        "#evaluator-tolerance-budget)")

    # ── ⑤ MRM 必须真的把车停住（执行，而非只发请求）──
    if l3_expect.get("mrm_stop"):
        if not mrm_active_frames:
            failures.append(
                "L3 MRM: expected mrm.active=true (MRM execution) but never observed"
            )
        else:
            # MRM 生效后速度必须收敛到怠速以下 —— 只看请求不看执行会漏掉
            # "tor_manager 发了 MRM 但 control 没降速"这类跨模块断链。
            first_mrm = series.index(mrm_active_frames[0])
            tail = series[first_mrm:]
            # ⑫ R10：速度遥测缺失/NaN 不许读成停稳（旧 `or 0.0` +
            # NaN 比较恒假，tail 全 NaN 照样 PASS）。
            # ⑫ R11：只证"曾经慢过一帧"也不够——停稳后速度遥测
            # 死亡、或重新加速，旧 min 口径照样 PASS。停稳须保持
            # 到末段：首次 ≤1 m/s 之后速度须持续有效且 ≤1 m/s，
            # 且末 3 帧真实存在并停稳（与 final_speed 同新鲜度口径）。
            tail_speeds = [_frame_speed(f) for f in tail]
            valid_speeds = [abs(v) for v in tail_speeds if v is not None]
            stopped_at = next(
                (i for i, v in enumerate(tail_speeds)
                 if v is not None and abs(v) <= 1.0), None)
            if not valid_speeds:
                failures.append(
                    "INCONCLUSIVE [l3_mrm_stop]: speed telemetry absent/"
                    "invalid on every frame after mrm.active — cannot "
                    "prove MRM stopped the ego")
            elif stopped_at is None:
                failures.append(
                    f"L3 MRM: mrm.active engaged but ego never slowed below 1 m/s "
                    f"(min {min(valid_speeds):.2f} m/s over {len(valid_speeds)} frames) "
                    "— MRM request not honoured by control")
            else:
                after_stop = tail_speeds[stopped_at:]
                if any(v is None for v in after_stop):
                    failures.append(
                        "INCONCLUSIVE [l3_mrm_stop]: speed telemetry "
                        "died after MRM first slowed the ego below "
                        "1 m/s — cannot prove ego stayed stopped")
                elif any(abs(v) > 1.0 for v in after_stop):
                    failures.append(
                        "L3 MRM: ego re-accelerated above 1 m/s after "
                        f"MRM stop (max {max(abs(v) for v in after_stop):.2f} "
                        "m/s after first stop) — MRM did not hold the stop")
                last3 = [_frame_speed(f) for f in series[-3:]]
                if len(series) < 3 or any(
                        v is None or abs(v) > 1.0 for v in last3):
                    failures.append(
                        "L3 MRM: last 3 frames must carry valid speed "
                        f"telemetry at <= 1 m/s (got {last3}) — "
                        "end-of-run stop is unproven")

    # ── ⑤b 终态状态机序 / 互斥 / 回退（⑫ R12）──
    # R11 环节间序只铺了因果模式下声明环节对 first_drop/loc 的序：
    # MRM 状态与 mrm.active 无序、接管与 MRM 不互斥、MRM 后回退
    # TOR、非因果存量组合（timeout/takeover）整链逆序，全是
    # ever-observed 拼凑。终态是状态机不是集合：接管与 MRM 是
    # 互斥终局（takeover 场景明说不得进入 MRM），MRM 无出边，
    # mrm.active 是 MRM 状态的执行面不得先于状态本身（容忍
    # 1 帧采样偏差：两路遥测不同 topic，active 早一帧是采样
    # 形态，早停稳数帧后状态才变是拼凑）。
    def _first_idx(pred) -> int | None:
        return next((i for i, f in enumerate(series) if pred(f)), None)

    _tor_first = _first_idx(lambda f: f.get("tor_state") == "TOR_REQUESTED")
    _takeover_first = _first_idx(
        lambda f: f.get("tor_state") == "DRIVER_TAKEOVER")
    _mrm_state_first = _first_idx(lambda f: f.get("tor_state") == "MRM")
    _mrm_active_first = _first_idx(lambda f: f.get("mrm_active") is True)
    _odd_first = _first_idx(lambda f: f.get("odd_in_odd") is False)
    _terminal_declared = bool(
        l3_expect.get("driver_takeover") or l3_expect.get("tor_timeout_mrm")
        or l3_expect.get("mrm_stop"))
    _mrm_declared = bool(
        l3_expect.get("tor_timeout_mrm") or l3_expect.get("mrm_stop"))
    if _terminal_declared and takeover_frames and (
            mrm_frames or mrm_active_frames):
        failures.append(
            "L3 terminal state: DRIVER_TAKEOVER and MRM both observed "
            f"(takeover frame {_takeover_first}, MRM state frame "
            f"{_mrm_state_first}, mrm.active frame {_mrm_active_first}) "
            "— takeover and MRM are mutually exclusive terminal "
            "outcomes, one of them is spliced")
    if _mrm_declared and _mrm_state_first is not None \
            and _mrm_active_first is not None \
            and _mrm_active_first < _mrm_state_first - 1:
        failures.append(
            "L3 terminal state: mrm.active first observed at frame "
            f"{_mrm_active_first}, before MRM state at frame "
            f"{_mrm_state_first} (beyond 1-frame sampling tolerance) "
            "— MRM execution cannot precede the MRM state")
    # ⑫ R13 终态存在性配对：声明任一 MRM 终局键（超时进 MRM
    # 或 MRM 停稳），状态与执行必须双双存在。旧判据
    # tor_timeout_mrm 只查状态（active 从未 true 照样 PASS）、
    # mrm_stop 只查 active（MRM 状态从未出现、TOR+active 拼凑
    # 照样 PASS）——终态只证一半等于没证。
    if _mrm_declared and (not mrm_frames or not mrm_active_frames):
        failures.append(
            "L3 terminal state: MRM terminal outcome declared but "
            f"MRM state frames={len(mrm_frames)}, "
            f"mrm.active frames={len(mrm_active_frames)} — both the "
            "MRM state and its execution must be observed")
    if _terminal_declared and _mrm_state_first is not None:
        # MRM 完成 → OFF 是真链路终局（r157 真跑 MRM frame30 →
        # OFF frame50、停稳保持），不算回退；但 MRM 后回
        # ACTIVE/TOR_REQUESTED/DRIVER_TAKEOVER、或 OFF 后再
        # 激活，都是终态回退（旧判据只查 TOR_REQUESTED，
        # MRM→ACTIVE 整段放行）。OFF 后只许 OFF。
        _seen_off = False
        _rollback = None
        for _i in range(_mrm_state_first + 1, len(series)):
            _st = series[_i].get("tor_state")
            if _st == "OFF":
                _seen_off = True
            elif _st in _TOR_STATES and (_seen_off or _st != "MRM"):
                _rollback = _i
                break
        if _rollback is not None:
            failures.append(
                "L3 terminal state: tor_state rolled back to "
                f"{series[_rollback].get('tor_state')!r} at frame "
                f"{_rollback} after MRM at frame {_mrm_state_first} "
                "— MRM is a terminal state whose only outgoing "
                "edge is MRM-complete to OFF, and OFF is final")
    if _terminal_declared and _takeover_first is not None:
        # 接管是互斥终局且须保持到末段：接管后回 ACTIVE/OFF/
        # TOR 都是终态回退（旧判据 ever-observed 接管一帧即
        # PASS，终局实际已复驶/关机无据）。
        _rollback = next(
            (i for i in range(_takeover_first + 1, len(series))
             if series[i].get("tor_state") in _TOR_STATES
             and series[i].get("tor_state") != "DRIVER_TAKEOVER"),
            None)
        if _rollback is not None:
            failures.append(
                "L3 terminal state: tor_state left DRIVER_TAKEOVER "
                f"for {series[_rollback].get('tor_state')!r} at "
                f"frame {_rollback} after takeover at frame "
                f"{_takeover_first} — takeover is a terminal "
                "outcome and must hold to the end")
    if not causal:
        # 非因果存量组合同样查链序：odd → TOR → 终态。只查
        # ever-observed 时 MRM/停稳在最前、ODD/TOR 在最后的
        # 逆序拼凑照样 PASS。
        _declared_first = {}
        if l3_expect.get("odd_exit") or l3_expect.get("odd_violation"):
            _declared_first["ODD exit"] = _odd_first
        if l3_expect.get("tor_requested"):
            _declared_first["TOR_REQUESTED"] = _tor_first
        if l3_expect.get("driver_takeover"):
            _declared_first["DRIVER_TAKEOVER"] = _takeover_first
        if l3_expect.get("tor_timeout_mrm"):
            _declared_first["MRM state"] = _mrm_state_first
        if l3_expect.get("mrm_stop"):
            _declared_first["mrm.active"] = _mrm_active_first
        for _a, _b in (("ODD exit", "TOR_REQUESTED"),
                       ("ODD exit", "DRIVER_TAKEOVER"),
                       ("ODD exit", "MRM state"),
                       ("ODD exit", "mrm.active"),
                       ("TOR_REQUESTED", "DRIVER_TAKEOVER"),
                       ("TOR_REQUESTED", "MRM state"),
                       ("TOR_REQUESTED", "mrm.active")):
            _ia, _ib = _declared_first.get(_a), _declared_first.get(_b)
            if _ia is not None and _ib is not None and _ia > _ib:
                failures.append(
                    "L3 chain order: "
                    f"{_b} first observed at frame {_ib} before {_a} "
                    f"at frame {_ia} — terminal chain is out of order")

    # ── ⑥ ODD 退出原因必须命中声明项（不是任意 violation 都算）──
    want_viol = l3_expect.get("odd_violation")
    if want_viol and causal:
        # ⑫ R11：violation 须出现在注入后持续退出段内，注入前
        # 闪烁段的 violation 不得拼凑（断言与锚同定义）。
        viol = sorted({v for seg in sustained_post_odd
                       for j in range(seg[0], seg[1] + 1)
                       for v in (series[j].get("odd_violations") or ())})
        if want_viol not in viol:
            failures.append(
                f"L3 ODD: expected violation {want_viol!r} on a sustained "
                f"post-injection out-of-ODD segment, seen {viol or ['none']}")
    elif want_viol:
        viol = sorted({v for f in odd_exit_frames
                       for v in (f.get("odd_violations") or ())})
        if want_viol not in viol:
            failures.append(
                f"L3 ODD: expected violation {want_viol!r} on out-of-ODD frames, "
                f"seen {viol or ['none']}")

    # ── ⑦ 降级等级/原因（等级与原因须同帧命中，不许拼凑）──
    level_min = l3_expect.get("degrade_level_min")
    levels = [v for f in series if (v := _frame_degrade_level(f)) is not None]
    if level_min and (not levels or max(levels) < level_min):
        failures.append(
            f"L3 degrade: expected level >= L{level_min}, "
            f"max observed {max(levels) if levels else 'none'} "
            f"(reasons: {sorted({f.get('degrade_reason_name') for f in series if f.get('degrade_reason_name') and f.get('degrade_reason_name') != 'none'}) or ['none']})")
    want_reason = l3_expect.get("degrade_reason")
    if want_reason:
        hit = any(f.get("degrade_reason_name") == want_reason
                  and _frame_degrade_level(f) is not None
                  and _frame_degrade_level(f) >= max(1, level_min or 1)
                  for f in series)
        if not hit:
            failures.append(
                f"L3 degrade: reason {want_reason!r} never observed"
                + (f" at level >= L{level_min}" if level_min else "")
                + f" (seen: {sorted({f.get('degrade_reason_name') for f in series if f.get('degrade_reason_name') and f.get('degrade_reason_name') != 'none'}) or ['none']})")

    # ── ⑧ 定位不可信/原因（原因须与不可信同帧）+ 末帧仍不可信 ──
    loc_false_frames = [f for f in series if f.get("loc_trustworthy") is False]
    if l3_expect.get("loc_untrustworthy") and not loc_false_frames:
        failures.append(
            "L3 localization: loc_trustworthy was never false "
            f"(reasons seen: {sorted({r for f in series for r in (f.get('loc_reasons') or ())}) or ['none']})")
    want_loc_reason = l3_expect.get("loc_reason")
    if want_loc_reason and not any(
            want_loc_reason in (f.get("loc_reasons") or ())
            for f in loc_false_frames):
        failures.append(
            f"L3 localization: reason {want_loc_reason!r} never observed on "
            f"loc_trustworthy=false frames (seen: "
            f"{sorted({r for f in loc_false_frames for r in (f.get('loc_reasons') or ())}) or ['none']})")
    if l3_expect.get("loc_untrustworthy_final"):
        # ⑫ R10：末帧就是末帧。旧口径取"最后一个有 loc 的帧"，遥测
        # 末段死亡（tail 全 None）时拿陈旧 false 冒充末帧仍不可信。
        final_loc = series[-1].get("loc_trustworthy") if series else None
        if final_loc is not False:
            failures.append(
                "L3 localization: final frame loc_trustworthy must stay "
                "false (fault never cleared, telemetry alive at the "
                f"end), got {final_loc!r}")

    # ── ⑨ 注入真生效：回读计数 + 规则 topic（配置声明不算证据）──
    dropped_vals = [v for f in series if (v := _frame_dropped(f)) is not None]
    dropped_max = max(dropped_vals) if dropped_vals else 0
    inject_enabled = any(f.get("fault_inject_enabled") is True for f in series)
    dropped_min = l3_expect.get("inject_dropped_min")
    want_topic = l3_expect.get("inject_topic")
    if dropped_min or want_topic:
        if not inject_enabled:
            failures.append(
                "L3 fault injection: metrics.fault_inject.enabled never true "
                "— injection not enabled, degrade assertions would be vacuous")
        need = dropped_min if dropped_min else 1
        if dropped_max < need:
            failures.append(
                f"L3 fault injection: dropped={dropped_max} < {need} "
                "— injection rule matched no publish (ineffective)")
        if want_topic:
            topics_seen = sorted({
                t for f in series
                if isinstance(f.get("fault_inject_topics"),
                              (list, tuple))
                for t in f["fault_inject_topics"]
                if isinstance(t, str) and t})
            if want_topic not in topics_seen:
                failures.append(
                    f"L3 fault injection: no rule for topic {want_topic!r} "
                    f"(rules seen: {topics_seen or ['none']})")
            elif len(topics_seen) > 1:
                # dropped 是全局计数（无 per-topic 回读），多规则时别
                # 的 topic 的丢弃能替声明 topic 凑数，归因不成立。
                failures.append(
                    "L3 fault injection: dropped is a global counter "
                    f"but {len(topics_seen)} rules seen {topics_seen} — "
                    f"cannot attribute drops to {want_topic!r}")

    # ⑫ R14：dropped 增长守卫不只因果声明——非因果声明
    # inject_dropped_min/topic 时，计数在 enabled=false 或
    # 规则缺席时增长同样归因不一致（定时关闭后不再增长
    # 合法）。因果面同检查在 ⑩ 内，口径一致不重复报。
    if not causal and (dropped_min or want_topic):
        _prev_dropped = None
        for _i, _f in enumerate(series):
            _d = _frame_dropped(_f)
            if _d is None:
                continue
            if _prev_dropped is not None and _d > _prev_dropped:
                _topics_then = tuple(
                    _f.get("fault_inject_topics") or ()) \
                    if isinstance(_f.get("fault_inject_topics"),
                                  (list, tuple)) else ()
                if _f.get("fault_inject_enabled") is not True or (
                        want_topic and want_topic not in _topics_then) \
                        or (not want_topic and len(_topics_then) != 1):
                    failures.append(
                        "L3 fault injection: dropped grew to "
                        f"{_d} at frame {_i} while "
                        "fault_inject.enabled/topics were not in "
                        f"place (enabled="
                        f"{_f.get('fault_inject_enabled')!r}, "
                        f"rules={list(_topics_then) or 'none'}) — "
                        "drop growth is not attributable to the "
                        "declared injection")
                    break
            _prev_dropped = _d

    # ── ⑩ 因果顺序：注入前健康 → 注入丢弃 → 整条声明链 ──
    # 只断言"最终降级了"挡不住"开局就坏/与注入无关的降级"冒充注入
    # 效果。⑫ R10 把锚从 loc 一环铺满整链（两席 8.9 差项）：
    #   * 健康帧必须在 first_drop 之前（loc 可信 + degrade L0 + 在
    #     ODD 内），注入后才出现的健康帧不算"注入前健康"；
    #   * 声明了 degrade 时，注入前已 degrade>0 = 系统注入前已
    #     不健康，降级归因不成立（原因是不是声明项都一样）；
    #     ODD 锚取持续退出，loc 闪烁连带的 odd 假退出不误杀；
    #   * 每个声明环节（degrade 命中 / ODD 退出命中 / TOR / 接管 /
    #     MRM）的首次出现不得早于 first_drop，注入前发生的环节
    #     不许拼凑进链；
    #   * loc 单帧闪烁（speed_mismatch 类、非声明原因、degrade L0
    #     且在 ODD 内）仍不误杀，但闪烁后必须在 first_drop 帧前
    #     （含该帧）恢复健康，否则注入时刻健康无据。
    # ⑫ R11 补三维（两席 8.9 差项）：
    #   * 环节间序（同帧合法）：loc 转假先于 degrade/TOR/MRM
    #     （ODD 分类器可先于 loc 转假退出，真跑段起点 frame21 <
    #     loc frame23，不强加 loc≤ODD），
    #     degrade/ODD 命中先于 MRM，TOR 先于接管/MRM；TOR 可先于
    #     degrade 命中（真链路 TOR 由 loc/ODD 触发、L2 去抖在后，
    #     R9 真跑 TOR t=2.06 / L2 t=2.80），不强加 degrade≤TOR。
    #     每环只锚 first_drop 下界挡不住 TOR/MRM 在 loc/degrade
    #     之前执行的拼凑链；
    #   * 健康证据新鲜度：最后健康帧须贴近 first_drop（≤2 帧），
    #     其后 loc/degrade/odd 遥测空洞使健康证据过期；
    #   * 归因证据时序：first_drop 帧 enabled 须已为真、规则 topic
    #     须已就位（未声明 topic 时须恰一条规则），dropped 上涨
    #     的来源证据与时序绑进归因，不只查"曾经为真"。
    #   * ODD 持续退出段起点按真实段起点计，violation 后换入不
    #     重置；注入前持续退出未在注入前回域，归因不成立。
    if causal:
        # 因果锚 = 声明的 loc_reason 首次与 loc 不可信同帧（未声明原因时
        # 退化为首次 loc 不可信）。加速期 speed_mismatch 之类单帧闪烁
        # loc=false 不是注入要证明的失效形态，不拿它当锚误杀；
        # 反过来，声明原因在注入前就出现仍判因果不成立。
        if want_loc_reason:
            first_loc_false = next(
                (i for i, f in enumerate(series)
                 if f.get("loc_trustworthy") is False
                 and want_loc_reason in (f.get("loc_reasons") or ())), None)
        else:
            first_loc_false = next((i for i, f in enumerate(series)
                                    if f.get("loc_trustworthy") is False), None)

        def _healthy(frame) -> bool:
            # ⑫ R12：健康含 TOR/MRM 状态——loc 可信/L0/在 ODD 内
            # 但已 TOR_REQUESTED/MRM 的系统不是"注入前健康"，
            # 未声明 tor 键时同样不算（与 degrade>0 无条件查
            # 同口径）。tor 遥测缺席已由前置条件 INCONCLUSIVE。
            return (frame.get("loc_trustworthy") is True
                    and _frame_degrade_level(frame) == 0
                    and frame.get("odd_in_odd") is True
                    and frame.get("tor_state") == "ACTIVE"
                    and frame.get("mrm_active") is not True)

        if first_drop is None:
            failures.append(
                "L3 fault injection causality: dropped never > 0, "
                "cannot attribute localization loss to the injection")
        elif first_loc_false is None:
            failures.append(
                "L3 fault injection causality: loc_trustworthy never turned "
                "false"
                + (f" with reason {want_loc_reason!r}" if want_loc_reason else "")
                + " after injection drops began")
        elif first_drop > first_loc_false:
            failures.append(
                "L3 fault injection causality: localization turned "
                f"untrustworthy at frame {first_loc_false} before any "
                f"injection drop (first drop frame {first_drop}) "
                "— degrade is not attributable to the injection")
        else:
            pre = series[:first_drop]
            healthy_pre = [i for i, f in enumerate(pre) if _healthy(f)]
            if not healthy_pre:
                failures.append(
                    "L3 fault injection causality: no healthy frame "
                    "(loc_trustworthy=true, degrade L0, in ODD) before "
                    f"injection drops began (frame {first_drop}) — "
                    "cannot prove the injection caused it")
            else:
                # ⑫ R11 健康证据新鲜度：最后健康帧（含 first_drop 帧
                # 本身的闪烁恢复）须贴近注入时刻，其后遥测空洞
                # （loc/degrade/odd 任一 None）使证据过期——健康帧后
                # 遥测全死 5 帧再注入，注入时刻状态无据。
                last_healthy = max(
                    i for i in range(first_drop + 1)
                    if _healthy(series[i]))
                if first_drop - last_healthy > 2:
                    failures.append(
                        "L3 fault injection causality: last healthy "
                        f"frame {last_healthy} is stale at injection "
                        f"time (first drop frame {first_drop}) — "
                        "health at injection time is unproven")
                # 空洞按注入前最后健康帧计：drop 帧本身健康不能
                # 洗掉空洞——丢弃可能在空洞期间已经开始。
                hole = [i for i in range(healthy_pre[-1] + 1, first_drop + 1)
                        if series[i].get("loc_trustworthy") is None
                        or _frame_degrade_level(series[i]) is None
                        or series[i].get("odd_in_odd") is None
                        or not series[i].get("tor_state")]
                if hole:
                    failures.append(
                        "L3 fault injection causality: loc/degrade/odd/tor "
                        f"telemetry hole at frames {hole} after the "
                        "last healthy frame — health at injection "
                        "time is unproven")
            if any((_frame_degrade_level(f) or 0) > 0 for f in pre):
                failures.append(
                    "L3 fault injection causality: degrade level > 0 "
                    "before injection drops began — system was already "
                    "degraded, degrade is not attributable to the "
                    "injection")
            # ⑫ R12：注入前已 TOR/接管/MRM 无条件查（不以声明
            # tor 键为条件，与 degrade>0 同口径）——注入前一帧
            # TOR_REQUESTED、未声明 tor 时旧判据把已请求接管的
            # 系统算健康，整链拼凑 PASS。
            _pre_tor = next(
                (i for i, f in enumerate(pre)
                 if f.get("tor_state") in (
                     "TOR_REQUESTED", "DRIVER_TAKEOVER", "MRM")
                 or f.get("mrm_active") is True), None)
            if _pre_tor is not None:
                failures.append(
                    "L3 fault injection causality: TOR/takeover/MRM "
                    f"already present at frame {_pre_tor} before "
                    f"injection drops began (frame {first_drop}) — "
                    "system was not healthy at injection time, chain "
                    "is not attributable to the injection")
            # ⑫ R11 归因证据时序：enabled/topic 须在 first_drop 帧
            # 已就位。enabled 全程 false、或 drop 之后才翻 true，
            # dropped 上涨来源无据，归因不成立（未声明
            # dropped_min/topic 时因果本身同样要求）。
            drop_frame = series[first_drop]
            if drop_frame.get("fault_inject_enabled") is not True:
                failures.append(
                    "L3 fault injection causality: fault_inject.enabled "
                    f"was not true at the first drop frame {first_drop} "
                    f"(got {drop_frame.get('fault_inject_enabled')!r}) "
                    "— drops cannot be attributed to the injection")
            topics_at_drop = tuple(
                drop_frame.get("fault_inject_topics") or ())
            if want_topic:
                if want_topic not in topics_at_drop:
                    failures.append(
                        "L3 fault injection causality: rule for topic "
                        f"{want_topic!r} not in place at the first drop "
                        f"frame {first_drop} (rules then: "
                        f"{list(topics_at_drop) or 'none'})")
            elif len(topics_at_drop) != 1:
                failures.append(
                    "L3 fault injection causality: exactly one "
                    "injection rule must be in place at the first drop "
                    f"frame {first_drop} (rules then: "
                    f"{list(topics_at_drop) or 'none'}) — drops "
                    "cannot be attributed")
            # ⑫ R12 归因证据绑增长过程：enabled/topic 只查
            # first_drop 一帧挡不住"首帧就位、随后关闭、dropped
            # 继续涨满量级"与"链在 dropped=1 时 firing、停稳后
            # 才凑满 dropped_min"。定时注入凑满后关闭合法，
            # 关闭后计数再涨 = 归因不一致；量级阈值须在链
            # 完成（停稳）之前或同帧凑满，链完成之后凑满
            # 证明不了链由足量注入引起。
            _prev_dropped = None
            for _i, _f in enumerate(series):
                _d = _frame_dropped(_f)
                if _d is None:
                    continue
                if _prev_dropped is not None and _d > _prev_dropped:
                    _topics_then = tuple(
                        _f.get("fault_inject_topics") or ())
                    if _f.get("fault_inject_enabled") is not True or (
                            want_topic and want_topic not in _topics_then) \
                            or (not want_topic
                                and len(_topics_then) != 1):
                        failures.append(
                            "L3 fault injection causality: dropped "
                            f"grew to {_d} at frame {_i} while "
                            "fault_inject.enabled/topics were not in "
                            f"place (enabled="
                            f"{_f.get('fault_inject_enabled')!r}, "
                            f"rules={list(_topics_then) or 'none'}) "
                            "— drop growth is not attributable to "
                            "the declared injection")
                        break
                _prev_dropped = _d
            if dropped_min:
                _reach = next(
                    (i for i, f in enumerate(series)
                     if (_frame_dropped(f) or 0) >= dropped_min), None)
                _degrade_hit = next(
                    (i for i, f in enumerate(series)
                     if (not want_reason
                         or f.get("degrade_reason_name") == want_reason)
                     and _frame_degrade_level(f) is not None
                     and _frame_degrade_level(f)
                     >= max(1, level_min or 1)), None) \
                    if (level_min or want_reason) else None
                # 量级截止锚停稳帧（声明 mrm_stop 时）：loc 在
                # dropped≈10 就转假、degrade 命中时 dropped≈29
                # （r157 真跑），min=100 是累计有效量、loc/degrade
                # 前凑满是假口径会误杀真链；但停稳后才凑满
                # （链在 dropped=1 时 firing、停稳后跳 500）
                # 证明不了链由足量注入引起。未声明 mrm_stop 时
                # 截止锚 degrade/loc 命中。
                _stopped = next(
                    (i for i in range(_mrm_active_first or 0,
                                      len(series))
                     if (v := _frame_speed(series[i])) is not None
                     and abs(v) <= 1.0), None) \
                    if l3_expect.get("mrm_stop") else None
                _deadline = _stopped if _stopped is not None else max(
                    first_loc_false,
                    _degrade_hit if _degrade_hit is not None
                    else first_loc_false)
                if _reach is not None and _reach > _deadline:
                    failures.append(
                        "L3 fault injection causality: "
                        f"inject_dropped_min={dropped_min} only "
                        f"reached at frame {_reach}, after the "
                        f"chain completed (deadline frame "
                        f"{_deadline}: loc untrustworthy frame "
                        f"{first_loc_false}"
                        + (f", degrade hit frame {_degrade_hit}"
                           if _degrade_hit is not None else "")
                        + (f", ego stopped frame {_stopped}"
                           if _stopped is not None else "")
                        + ") — the chain fired before the declared "
                        "injection volume was delivered")
            # ⑫ R11 ODD 持续退出段起点：注入前开始的持续退出若未在
            # 注入前回域（段后、first_drop 前有健康帧），注入时刻
            # 已在域外，violation 后换入不重置段起点。
            for seg_start, seg_end in odd_segments:
                if seg_end - seg_start >= 2 and seg_start < first_drop \
                        and not any(_healthy(series[j])
                                    for j in range(seg_end + 1, first_drop)):
                    failures.append(
                        "L3 fault injection causality: sustained "
                        f"out-of-ODD segment frames {seg_start}-{seg_end} "
                        "began before injection and never returned to "
                        "a healthy in-ODD frame before the first drop "
                        f"(frame {first_drop}) — ODD exit is not "
                        "attributable to the injection")
                    break
            # loc 闪烁恢复：注入前最后一次 loc 不可信（非声明原因的
            # 闪烁）之后、first_drop 帧（含）之前必须恢复健康。
            last_pre_loc_false = max(
                (i for i, f in enumerate(pre)
                 if f.get("loc_trustworthy") is False), default=None)
            if last_pre_loc_false is not None and not any(
                    _healthy(f)
                    for f in series[last_pre_loc_false + 1:first_drop + 1]):
                failures.append(
                    "L3 fault injection causality: loc_trustworthy was "
                    "false before injection and never recovered to a "
                    "healthy frame by the first drop — health at "
                    "injection time is unproven")
            # 声明环节首次出现锚定 first_drop（同帧命中合法：采样
            # 粒度内注入与反应可同帧），且环节间有序（⑫ R11，
            # precedence 对见下；TOR 先于 degrade 命中是真链路序）。
            # ODD 环节取注入后持续退出段的真实段起点（与断言同
            # 定义；闪烁段不算环节，持续段在注入前开始已由上文
            # 段起点检查判归因不成立）。
            link_first: dict[str, tuple[int | None, int]] = {
                "loc untrustworthy": (first_loc_false, 0)}
            if l3_expect.get("odd_exit") or want_viol:
                odd_link = next(
                    (seg[0] for seg in sustained_post_odd
                     if not want_viol or any(
                         want_viol in (series[j].get("odd_violations") or ())
                         for j in range(seg[0], seg[1] + 1))),
                    None)
                link_first["ODD exit"] = (odd_link, 1)
            # ⑫ R12：终态环节按声明终局铺满——只声明 mrm_stop
            # 时 MRM 状态同样进 precedence（loc/degrade/ODD/TOR
            # 先于 MRM 状态），只声明 tor_timeout_mrm 时
            # mrm.active 同样进链，不因少声明一键漏一环。
            if l3_expect.get("tor_requested") or _terminal_declared:
                link_first["TOR_REQUESTED"] = (_tor_first, 2)
            if l3_expect.get("driver_takeover"):
                link_first["DRIVER_TAKEOVER"] = (_takeover_first, 3)
            if _mrm_declared:
                link_first["MRM state"] = (_mrm_state_first, 3)
                link_first["mrm.active"] = (_mrm_active_first, 3)
            if level_min or want_reason:
                link_first["degrade hit"] = (next(
                    (i for i, f in enumerate(series)
                     if (not want_reason
                         or f.get("degrade_reason_name") == want_reason)
                     and _frame_degrade_level(f) is not None
                     and _frame_degrade_level(f) >= max(1, level_min or 1)),
                    None), 1)
            for link, (idx, _rank) in sorted(link_first.items()):
                if idx is not None and idx < first_drop:
                    failures.append(
                        f"L3 fault injection causality: {link} first "
                        f"observed at frame {idx}, before injection "
                        f"drops began (frame {first_drop}) — chain "
                        "pre-dates the injection")
            _idx = {name: idx for name, (idx, _r) in link_first.items()
                    if idx is not None}
            _precedence = [
                ("loc untrustworthy", "degrade hit"),
                ("loc untrustworthy", "TOR_REQUESTED"),
                ("loc untrustworthy", "DRIVER_TAKEOVER"),
                ("loc untrustworthy", "MRM state"),
                ("loc untrustworthy", "mrm.active"),
                ("degrade hit", "MRM state"),
                ("degrade hit", "mrm.active"),
                ("ODD exit", "MRM state"),
                ("ODD exit", "mrm.active"),
                ("TOR_REQUESTED", "DRIVER_TAKEOVER"),
                ("TOR_REQUESTED", "MRM state"),
                ("TOR_REQUESTED", "mrm.active"),
            ]
            for name_a, name_b in _precedence:
                if name_a in _idx and name_b in _idx \
                        and _idx[name_a] > _idx[name_b]:
                    failures.append(
                        "L3 fault injection causality: chain order "
                        f"violated — {name_b} first observed at frame "
                        f"{_idx[name_b]} before {name_a} at frame "
                        f"{_idx[name_a]}")
            # 多规则时 dropped 全局计数无法归因（与 inject_topic
            # 同口径；未声明 topic 时因果同样不成立）。
            topics_seen = sorted({
                t for f in series
                if isinstance(f.get("fault_inject_topics"),
                              (list, tuple))
                for t in f["fault_inject_topics"]
                if isinstance(t, str) and t})
            if len(topics_seen) > 1 and not want_topic:
                failures.append(
                    "L3 fault injection causality: dropped is a global "
                    f"counter but {len(topics_seen)} rules seen "
                    f"{topics_seen} — cannot attribute drops")

    # ── ⑩b 终态完整性（⑫ R12）──
    # 环节只证曾经出现挡不住终态全回退：degrade/ODD/TOR/MRM
    # 全部出现后 degrade 回 L0、ODD 回域内、TOR 回 ACTIVE，
    # 仅 loc 末帧 false + 速度 0，旧判据照样 PASS。故障未清
    # （loc 末帧仍不可信）时降级/出域/接管请求不得清零——
    # 清零与 loc 终态不一致，链的终局是拼凑的。故障真清
    # （loc 末帧恢复可信）时回退合法，不在此列。
    if series and series[-1].get("loc_trustworthy") is False:
        _final = series[-1]
        if (level_min or want_reason) and levels \
                and max(levels) >= max(1, level_min or 1) \
                and _frame_degrade_level(_final) == 0:
            failures.append(
                "L3 terminal state: degrade cleared to L0 on the "
                "final frame while loc_trustworthy is still false "
                "— degrade rollback is inconsistent with the "
                "uncleared localization fault")
        if (l3_expect.get("odd_exit") or want_viol) \
                and odd_exit_frames \
                and _final.get("odd_in_odd") is True:
            failures.append(
                "L3 terminal state: ODD returned in-odd on the "
                "final frame while loc_trustworthy is still false "
                "— ODD rollback is inconsistent with the uncleared "
                "localization fault")
        # tor 终态 OFF 是 MRM 完成真序（见 ⑤b），不判回退；
        # MRM→TOR_REQUESTED 由 ⑤b 回退判定覆盖。

    # ── ⑩c 终态新鲜度（⑫ R13）──
    # 环节 ever-observed + 末帧回退检查挡不住终态遥测末段死亡：
    # MRM/接管出现后 tor_state 变空、degrade/odd/loc 末帧 None，
    # 旧判据拿历史帧拼终局照样 PASS。声明了哪类断言，末帧
    # 就必须仍有该类遥测且终态仍成立——末帧就是末帧（与
    # loc_untrustworthy_final / final_speed 同口径）。
    if series:
        _final = series[-1]
        if _tor_relevant and _final.get("tor_state") not in _TOR_STATES:
            failures.append(
                "INCONCLUSIVE [l3_terminal_freshness]: final frame "
                f"tor_state={_final.get('tor_state')!r} is absent/"
                "invalid — terminal state at the end is unproven")
        if _terminal_declared and _final.get("tor_state") in _TOR_STATES:
            _want_final = (
                {"DRIVER_TAKEOVER"}
                if l3_expect.get("driver_takeover") else {"MRM", "OFF"})
            if _final.get("tor_state") not in _want_final:
                failures.append(
                    "L3 terminal state: final frame tor_state="
                    f"{_final.get('tor_state')!r}, expected terminal "
                    f"{sorted(_want_final)} — the declared terminal "
                    "outcome does not hold at the end")
            _want_active = _final.get("tor_state") == "MRM"
            if _final.get("mrm_active") is not _want_active:
                failures.append(
                    "L3 terminal state: final frame mrm.active="
                    f"{_final.get('mrm_active')!r} inconsistent with "
                    f"final tor_state={_final.get('tor_state')!r}")
        if (l3_expect.get("odd_exit") or want_viol or causal) \
                and not isinstance(_final.get("odd_in_odd"), bool):
            failures.append(
                "INCONCLUSIVE [l3_terminal_freshness]: final frame "
                f"odd_in_odd={_final.get('odd_in_odd')!r} — ODD "
                "state at the end is unproven")
        if (level_min or want_reason or causal) \
                and _frame_degrade_level(_final) is None:
            failures.append(
                "INCONCLUSIVE [l3_terminal_freshness]: final frame "
                f"degrade_level={_final.get('degrade_level')!r} — "
                "degrade state at the end is unproven")
        if (l3_expect.get("loc_untrustworthy") or want_loc_reason
                or l3_expect.get("loc_untrustworthy_final") or causal) \
                and not isinstance(_final.get("loc_trustworthy"), bool):
            failures.append(
                "INCONCLUSIVE [l3_terminal_freshness]: final frame "
                f"loc_trustworthy={_final.get('loc_trustworthy')!r} "
                "— localization state at the end is unproven")
        if (dropped_min or want_topic or causal) and (
                _frame_dropped(_final) is None
                or not isinstance(
                    _final.get("fault_inject_enabled"), bool)):
            failures.append(
                "INCONCLUSIVE [l3_terminal_freshness]: final frame "
                "fault_inject dropped/enabled absent/invalid "
                f"(dropped={_final.get('fault_inject_dropped')!r}, "
                f"enabled={_final.get('fault_inject_enabled')!r}) — "
                "injection readback at the end is unproven")

    # ── ⑩d 终段连续性 + 末帧内容（⑫ R14）──
    # 终态 ever-observed + 末帧新鲜度挡不住终段中途空洞/回退
    # 后末帧恢复：MRM 后 tor/degrade/odd/loc 遥测死三帧再
    # 回来、degrade L2->L0->L2、odd 回域再出域、loc 恢复再
    # 转假，旧判据全 PASS。终段（首个终态帧到末帧）声明类
    # 遥测须逐帧在场；因果/末帧不可信声明下 degrade/odd/loc
    # 内容须自命中帧连续保持到终局（MRM->OFF 完成且故障
    # 未声明末帧未清时，OFF 后恢复合法，内容段止于 OFF）。
    # 末帧只查遥测在场同样不够：末帧 degrade 掉到 L1、原因
    # 换名、violations 清空、loc 原因换成 ok，终局内容已
    # 不是声明的故障形态。
    if series:
        _term_candidates = [
            i for i in (_takeover_first, _mrm_state_first,
                        _mrm_active_first) if i is not None]
        _term_start = min(_term_candidates) \
            if _terminal_declared and _term_candidates else None
        _off_after_mrm = next(
            (i for i in range((_mrm_state_first or 0), len(series))
             if _mrm_state_first is not None
             and series[i].get("tor_state") == "OFF"), None)
        # degrade/odd 内容段止于 MRM->OFF 完成：OFF 后系统已
        # 退出 L3，degrade 单帧闪烁清零是真链路形态（R14 真
        # 跑 frame47/106/153 OFF 后 L0 闪烁、loc 仍不可信），
        # 末帧内容仍查故障未清时 degrade/odd 不得清。loc
        # 连续性在声明末帧未清时保持到末帧。
        _content_end = _off_after_mrm \
            if _off_after_mrm is not None else len(series)
        _loc_end = len(series) \
            if l3_expect.get("loc_untrustworthy_final") \
            else _content_end
        if _term_start is not None:
            _presence = []
            if _odd_relevant:
                _presence.append((
                    "odd_in_odd",
                    lambda f: isinstance(f.get("odd_in_odd"), bool)))
            if _degrade_relevant:
                _presence.append((
                    "degrade_level",
                    lambda f: _frame_degrade_level(f) is not None))
            if _loc_relevant:
                _presence.append((
                    "loc_trustworthy",
                    lambda f: isinstance(
                        f.get("loc_trustworthy"), bool)))
            if _inject_relevant:
                _presence.append((
                    "fault_inject",
                    lambda f: _frame_dropped(f) is not None
                    and isinstance(
                        f.get("fault_inject_enabled"), bool)))
            for _name, _present in _presence:
                _holes = [i for i in range(_term_start, len(series))
                          if not _present(series[i])]
                if _holes:
                    failures.append(
                        "INCONCLUSIVE [l3_terminal_continuity]: "
                        f"{_name} telemetry hole at frames {_holes} "
                        f"in the terminal segment (from frame "
                        f"{_term_start}) — terminal state continuity "
                        "is unproven")
        _deg_hit = next(
            (i for i, f in enumerate(series)
             if (not want_reason
                 or f.get("degrade_reason_name") == want_reason)
             and _frame_degrade_level(f) is not None
             and _frame_degrade_level(f) >= max(1, level_min or 1)),
            None) if (level_min or want_reason) else None
        if (level_min or want_reason) and (
                _deg_hit is not None or _term_start is not None):
            # ⑫ R16：连续性自命中帧起算，不以 causal/
            # loc_final/终段为条件——命中后终段前 reason
            # 漂移再于终段恢复，曾靠终段恢复洗白。
            _start = _deg_hit if _deg_hit is not None \
                else _term_start
            if _start is not None:
                _bad = [i for i in range(_start, _content_end)
                        if _frame_degrade_level(series[i]) is None
                        or _frame_degrade_level(series[i])
                        < max(1, level_min or 1)
                        or (want_reason
                            and series[i].get("degrade_reason_name")
                            != want_reason)]
                if _bad:
                    failures.append(
                        "L3 terminal continuity: degrade dropped "
                        f"below L{max(1, level_min or 1)}"
                        + (f" or reason left {want_reason!r}"
                           if want_reason else "")
                        + f" at frames {_bad} after the degrade "
                        "hit — terminal degrade does not hold "
                        "continuously")
        if (l3_expect.get("odd_exit") or want_viol) and (
                causal or _term_start is not None):
            _start = sustained_post_odd[0][0] \
                if causal and sustained_post_odd else _term_start
            if _start is not None:
                _bad = [i for i in range(_start, _content_end)
                        if series[i].get("odd_in_odd") is not False
                        or not series[i].get("odd_violations")
                        or (want_viol and want_viol not in (
                            series[i].get("odd_violations") or ()))]
                if _bad:
                    failures.append(
                        "L3 terminal continuity: ODD returned "
                        "in-odd or violations cleared/changed at "
                        f"frames {_bad} after the ODD exit — "
                        "terminal ODD exit does not hold "
                        "continuously")
        if causal or l3_expect.get("loc_untrustworthy_final") or (
                _term_start is not None
                and (l3_expect.get("loc_untrustworthy")
                     or want_loc_reason)):
            # ⑫ R15 非因果终态同口径：声明 loc 时终段内容
            # 连续性不以 causal/loc_final 为条件——接管终段
            # loc 恢复一帧再转假曾靠末帧恢复洗白。非因果
            # 段界为终段（终段前恢复合法），内容段止于
            # MRM->OFF（OFF 后恢复是完成终局）。
            _loc_hit = next(
                (i for i, f in enumerate(series)
                 if f.get("loc_trustworthy") is False
                 and (not want_loc_reason or want_loc_reason in (
                     f.get("loc_reasons") or ()))), None)
            if causal or l3_expect.get("loc_untrustworthy_final"):
                _start = _loc_hit if _loc_hit is not None \
                    else _term_start
                _end = _loc_end
            else:
                _start = _term_start if (
                    series[_term_start].get("loc_trustworthy")
                    is False or (_term_start > 0 and series[
                        _term_start - 1].get("loc_trustworthy")
                        is False)) else next(
                        (i for i in range(_term_start, _content_end)
                         if series[i].get("loc_trustworthy")
                         is False), None)
                _end = _content_end
            if _start is not None:
                _bad = [i for i in range(_start, _end)
                        if series[i].get("loc_trustworthy") is not False
                        or (want_loc_reason and want_loc_reason not in (
                            series[i].get("loc_reasons") or ()))]
                if _bad:
                    failures.append(
                        "L3 terminal continuity: loc recovered or "
                        f"reason left {want_loc_reason!r} at frames "
                        f"{_bad} after loc turned untrustworthy — "
                        "terminal localization fault does not hold "
                        "continuously")
        # ⑫ R15 OFF 段豁免绑闪烁形态：内容段止于 OFF 的
        # 依据是 OFF 后 degrade 单帧 L0 闪烁真跑形态，豁免
        # 没绑形态时 OFF 后整段回退再末帧恢复与终段空洞
        # 复活同形。故障未清（loc 末帧不可信）时 OFF 后
        # degrade/odd 回退只容忍孤立单帧闪烁（非连续多次
        # 单帧闪烁是真跑形态 r157 frame84/96/109/132，
        # 连续回退才判终段不连续，不按总量判死）。
        def _max_bad_run(bad):
            run = best = 0
            prev = None
            for b in bad:
                run = run + 1 if prev is not None \
                    and b == prev + 1 else 1
                best = max(best, run)
                prev = b
            return best

        if _off_after_mrm is not None:
            # ⑫ R16 联合判定：回退按 degrade/odd 联合坏帧
            # 算连续段——两通道交替单帧回退时每通道恒为
            # 孤立闪烁、任一帧联合终态内容都不成立，分
            # 通道容忍组合成整段 ever-observed。
            def _off_bad(i):
                if (level_min or want_reason) and (
                        _frame_degrade_level(series[i]) is None
                        or _frame_degrade_level(series[i])
                        < max(1, level_min or 1)
                        or (want_reason and series[i].get(
                            "degrade_reason_name") != want_reason)):
                    return True
                if (l3_expect.get("odd_exit") or want_viol) and (
                        series[i].get("odd_in_odd") is not False
                        or not series[i].get("odd_violations")
                        or (want_viol and want_viol not in (
                            series[i].get("odd_violations")
                            or ()))):
                    return True
                return False

            if (level_min or want_reason
                    or l3_expect.get("odd_exit") or want_viol):
                # ⑫ R19 门禁开关收口：旧口径只看末帧
                # loc，整段回退后末帧 loc 恢复一帧即
                # 整段豁免、loc 缺席同样关门禁。改按
                # loc 清除后缀切段：loc 持续恢复的后缀
                # 是故障已清的合法恢复，清除点之前的
                # 回退照常计数；无清除证据（loc 缺席/
                # 未恢复/只恢复末帧）不豁免其余段。
                _clear_start = len(series)
                while _clear_start > _off_after_mrm \
                        and series[_clear_start - 1].get(
                            "loc_trustworthy") is True:
                    _clear_start -= 1
                _bad = [i for i in range(
                    _off_after_mrm, _clear_start)
                    if _off_bad(i)]
                _off_len = _clear_start - _off_after_mrm
                # ⑫ R19 时间加权密度：帧数密度下 2 坏
                # 帧跨 50s（密度 2/20）与孤立闪烁同形，
                # 回退时长却占整段。坏帧覆盖时长（到
                # 下一帧）>2s 且占比 >15% 同判；真实
                # 闪烁约 6 帧 x0.25s 覆盖约 1.5s、占比
                # 约 8% 不触发，短段坏帧 2/5 名义采样
                # 覆盖 0.5s 保留登记容忍。
                # ⑫ R20 缺时基不关门禁：旧口径以整段
                # 时基全在场为前提，删任意一帧好帧
                # t_demo 即整段退回帧数密度放行。改
                # 保守归属——坏帧覆盖计到下一个在场
                # 时基锚点（中间缺时基帧整段计入坏
                # 覆盖），坏帧自身缺时基按前一锚点到
                # 下一锚点整段计；任一端锚点缺席使
                # 覆盖时长无界时判 INCONCLUSIVE 点名
                # 缺时基帧，不退回帧数密度。全程无时
                # 基（登记无时基夹具）保留帧数口径；
                # 无坏帧时缺时基不判（内容逐帧成立）。
                _off_times = [
                    _frame_time_seconds(series[_k])
                    for _k in range(
                        _off_after_mrm, _clear_start)]
                _time_bad = False
                _time_unknown = False
                _time_jump = None
                _credit_cap = _OFF_TIME_CREDIT_CAP_S
                _bad_dur = 0.0
                _total_dur = 0.0
                _missing_t = [
                    _off_after_mrm + _k
                    for _k, _t in enumerate(_off_times)
                    if _t is None]
                if _bad and any(
                        _frame_time_seconds(_f) is not None
                        for _f in series):
                    _intervals = []
                    for _i in _bad:
                        _t_bad = _frame_time_seconds(
                            series[_i])
                        _t_start = _t_bad
                        if _t_start is None:
                            for _k in range(_i - 1, -1, -1):
                                _t_start = \
                                    _frame_time_seconds(
                                        series[_k])
                                if _t_start is not None:
                                    break
                        _t_end = None
                        for _k in range(
                                _i + 1, len(series)):
                            _t_end = _frame_time_seconds(
                                series[_k])
                            if _t_end is not None:
                                break
                        if _t_start is None or (
                                _t_end is None
                                and _i + 1 < len(series)) or (
                                _t_bad is None
                                and _t_end is not None
                                and _t_end <= _t_start):
                            _time_unknown = True
                            continue
                        if _t_end is not None \
                                and _t_end > _t_start:
                            _intervals.append(
                                (_t_start, _t_end))
                    _cur_s = _cur_e = None
                    for _s, _e in sorted(_intervals):
                        if _cur_s is None:
                            _cur_s, _cur_e = _s, _e
                        elif _s <= _cur_e:
                            _cur_e = max(_cur_e, _e)
                        else:
                            _bad_dur += _cur_e - _cur_s
                            _cur_s, _cur_e = _s, _e
                    if _cur_s is not None:
                        _bad_dur += _cur_e - _cur_s
                    # ⑫ R21 分母记账：旧口径 max-min
                    # 被单帧远未来/远过去锚点灌大，
                    # 坏覆盖占比被稀释。改按相邻在
                    # 场锚点间隔逐段记账，记账帽按
                    # 密集端采样尺度（正间隔 10 分
                    # 位 x4 夹 2.5-10s，均匀稀疏不
                    # 误杀、孤立远锚抬不高帽），未
                    # 观测空洞不发放好时长；间隔跳
                    # 变（绝对 >5s 且 >8 倍中位正间
                    # 隔，均匀稀疏不触发）另判
                    # INCONCLUSIVE 点名最大跳变帧。
                    _known_idx = [
                        _k for _k, _t in enumerate(
                            _off_times) if _t is not None]
                    _gaps = [
                        (_off_after_mrm + _a,
                         _off_after_mrm + _b,
                         _off_times[_b] - _off_times[_a])
                        for _a, _b in zip(
                            _known_idx, _known_idx[1:])]
                    _pos_gaps = sorted(
                        _g for _, _, _g in _gaps if _g > 0)
                    _credit_cap = _OFF_TIME_CREDIT_CAP_S
                    if _pos_gaps:
                        _p10_gap = _pos_gaps[int(
                            0.1 * (len(_pos_gaps) - 1))]
                        _credit_cap = min(
                            _OFF_TIME_CREDIT_CAP_MAX_S, max(
                                _OFF_TIME_CREDIT_CAP_S,
                                _OFF_TIME_CREDIT_P10_MULT
                                * _p10_gap))
                    _total_dur = sum(
                        min(max(_g, 0.0), _credit_cap)
                        for _, _, _g in _gaps)
                    if _pos_gaps:
                        _jump_thr = max(
                            _OFF_TIME_JUMP_MIN_S,
                            _OFF_TIME_JUMP_MEDIAN_MULT
                            * statistics.median(_pos_gaps))
                        _jumps = [
                            (_a, _b, _g)
                            for _a, _b, _g in _gaps
                            if abs(_g) > _jump_thr]
                        if _jumps:
                            _time_jump = max(
                                _jumps,
                                key=lambda _j: abs(_j[2]))
                    _time_bad = bool(
                        _bad_dur > _OFF_TIME_BAD_MAX_DUR_S
                        and (_total_dur <= 0
                             or _bad_dur / _total_dur
                             > _OFF_JOINT_FLICKER_WINDOW_RATE))
                _time_detail = ""
                if _time_jump is not None:
                    _time_detail = (
                        "; INCONCLUSIVE timebase jump: "
                        f"OFF frames {_time_jump[0]}->"
                        f"{_time_jump[1]} timestamp gap "
                        f"{_time_jump[2]:.2f}s around "
                        f"rollback frames {_bad} is an "
                        "isolated far anchor / unobserved "
                        "hole — it does not inflate the "
                        "OFF duration denominator and "
                        "cannot prove terminal content "
                        "held across the hole; restore "
                        "continuous per-frame timestamps "
                        "(nominal 0.25s sampling) or "
                        "remove the isolated far "
                        "timestamp")
                elif _time_unknown:
                    _time_detail = (
                        "; INCONCLUSIVE timebase: OFF "
                        f"frames {_missing_t} have no "
                        "t_demo/timestamp around rollback "
                        f"frames {_bad}, so rollback "
                        "duration cannot be proven within "
                        "tolerance — restore per-frame "
                        "timestamps for every OFF frame; "
                        "missing timestamps do not waive "
                        "the time-weighted check")
                elif _time_bad:
                    _time_detail = (
                        "; rollback time coverage "
                        f"{_bad_dur:.2f}s of "
                        f"{_total_dur:.2f}s credited OFF "
                        "segment duration (per-gap "
                        "credit capped at "
                        f"{_credit_cap:g}s; "
                        "isolated far anchors do not "
                        "inflate the denominator) "
                        "exceeds "
                        f"{_OFF_TIME_BAD_MAX_DUR_S:g}s and "
                        f"{_OFF_JOINT_FLICKER_WINDOW_RATE:.0%}"
                        " — keep terminal degrade/ODD "
                        "content holding continuously "
                        "after OFF, only isolated flicker "
                        "is tolerated")
                # ⑫ R17 密度窗口化：整段密度可被尾部好帧
                # 稀释（局部交替回退 + 40 帧好尾巴曾
                # PASS），联合坏帧密度按滑动窗口判
                # （8 帧 >=4 / 16 帧 >=5，真实闪烁约
                # 6/75 且窗口 16 内至多约 4）；长段整体
                # 密度 >20% 同判，短段坏帧占比 >=40%
                # 不靠段长门槛放行。
                _bad_set = set(_bad)
                # ⑫ R18 全窗口统一界：任一 >=8 帧窗口
                # 坏帧 > 2 + 15% 窗口长（与 R17 的
                # 8>=4/16>=5 同界，长窗口连续收紧，
                # 三档悬崖之间的整段回退不再放行）。
                _prefix = [0]
                for _k in range(_off_len):
                    _prefix.append(_prefix[-1] + (
                        1 if _off_after_mrm + _k
                        in _bad_set else 0))
                _window_bad = any(
                    _prefix[_w0 + _wlen] - _prefix[_w0]
                    > _OFF_JOINT_FLICKER_WINDOW_ALLOWANCE
                    + _OFF_JOINT_FLICKER_WINDOW_RATE
                    * _wlen + 1e-9
                    for _wlen in range(8, _off_len + 1)
                    for _w0 in range(
                        0, _off_len - _wlen + 1))
                if _max_bad_run(_bad) \
                        > _OFF_JOINT_FLICKER_MAX_RUN \
                        or _window_bad or _time_bad \
                        or _time_unknown \
                        or _time_jump is not None \
                        or (len(_bad) >= 3 and _off_len
                            and len(_bad) / _off_len >= 0.4) \
                        or (_off_len
                            >= _OFF_JOINT_FLICKER_MID_MIN_FRAMES
                            and len(_bad) / _off_len
                            > _OFF_JOINT_FLICKER_LONG_MAX_DENSITY) \
                        or (_off_len
                            >= _OFF_JOINT_FLICKER_SHORT_MIN_FRAMES
                            and len(_bad) >= 3
                            and len(_bad) / _off_len >= 0.2):
                    failures.append(
                        "L3 terminal continuity: degrade/ODD "
                        f"content rolled back at frames {_bad} "
                        "after MRM->OFF while loc is still "
                        "untrustworthy — beyond the "
                        "OFF flicker tolerance (joint "
                        "degrade/ODD bad-frame run/density), "
                        "terminal content does not hold "
                        f"continuously{_time_detail} "
                        "(评估器容差契约 "
                        "docs/EVALUATOR_CONTRACT.md"
                        "#off-flicker-gate)")
        # ⑫ R15 终段 inject 保持：定时注入凑满后关闭合法，
        # 但终段 enabled/topics 消失后恢复是拼凑形态
        # （在场判定只查 dropped+enabled 是 bool 不查保持）。
        if _term_start is not None and _inject_relevant:
            _phase = 0  # 0 未见 true / 1 true / 2 关闭后
            _topic_phase = 0
            for _i in range(_term_start, len(series)):
                _en = series[_i].get("fault_inject_enabled")
                if _en is True:
                    if _phase == 2:
                        failures.append(
                            "L3 terminal continuity: "
                            "fault_inject.enabled returned true "
                            f"at frame {_i} after disappearing "
                            "in the terminal segment — injection "
                            "readback does not hold continuously")
                        break
                    _phase = 1
                elif _en is False and _phase == 1:
                    _phase = 2
                if want_topic:
                    _topics = series[_i].get("fault_inject_topics")
                    _present = isinstance(
                        _topics, (list, tuple)) \
                        and want_topic in _topics
                    if _present:
                        if _topic_phase == 2:
                            failures.append(
                                "L3 terminal continuity: "
                                f"inject rule {want_topic!r} "
                                f"returned at frame {_i} after "
                                "disappearing in the terminal "
                                "segment — injection readback "
                                "does not hold continuously")
                            break
                        _topic_phase = 1
                    elif _topic_phase == 1:
                        _topic_phase = 2
        # 末帧内容：故障未清（loc 末帧不可信）或终态仍在
        # MRM/接管时，末帧 degrade/odd 内容须仍是声明形态；
        # MRM->OFF 且故障已清的恢复终局不在此列。
        _final = series[-1]
        _holding = _final.get("tor_state") in (
            "MRM", "DRIVER_TAKEOVER")
        _uncleared = _final.get("loc_trustworthy") is False
        if (level_min or want_reason) and (_holding or _uncleared):
            if _frame_degrade_level(_final) is None \
                    or _frame_degrade_level(_final) \
                    < max(1, level_min or 1) \
                    or (want_reason and _final.get(
                        "degrade_reason_name") != want_reason):
                failures.append(
                    "L3 terminal state: final frame degrade "
                    f"level={_final.get('degrade_level')!r} "
                    f"reason={_final.get('degrade_reason_name')!r}, "
                    f"expected >= L{max(1, level_min or 1)}"
                    + (f" with reason {want_reason!r}"
                       if want_reason else "")
                    + " — declared degrade does not hold on the "
                    "final frame")
        if (l3_expect.get("odd_exit") or want_viol) \
                and (_holding or _uncleared):
            if _final.get("odd_in_odd") is not False \
                    or not _final.get("odd_violations") \
                    or (want_viol and want_viol not in (
                        _final.get("odd_violations") or ())):
                failures.append(
                    "L3 terminal state: final frame odd "
                    f"in_odd={_final.get('odd_in_odd')!r} "
                    f"violations={_final.get('odd_violations')!r}, "
                    "expected out-of-ODD"
                    + (f" with violation {want_viol!r}"
                       if want_viol else "")
                    + " — declared ODD exit does not hold on the "
                    "final frame")
        if want_loc_reason and _uncleared \
                and want_loc_reason not in (
                    _final.get("loc_reasons") or ()):
            failures.append(
                "L3 terminal state: final frame loc_reasons="
                f"{_final.get('loc_reasons')!r}, expected "
                f"{want_loc_reason!r} — declared localization "
                "fault does not hold on the final frame")
        if dropped_min and (_frame_dropped(_final) or 0) < dropped_min:
            failures.append(
                "L3 fault injection: final frame dropped="
                f"{_final.get('fault_inject_dropped')!r} < "
                f"inject_dropped_min={dropped_min} — injection "
                "readback does not hold on the final frame")
        if _final.get("tor_state") == "TOR_REQUESTED":
            _cd = _valid_float_domain(
                _final.get("tor_countdown_s"), 0.0,
                _TOR_COUNTDOWN_MAX_S)
            if _cd is not None and _cd <= 0.0:
                failures.append(
                    "L3 TOR: final frame still TOR_REQUESTED with "
                    "countdown exhausted — timeout transition "
                    "never fired")

    # ── ⑪ 末速停稳（末 5 帧都须停住，不许停一下又窜）──
    # ⑫ R10：tail 帧速度必须真实存在且有限。缺失/None/NaN 曾被
    # `or 0.0` 与 NaN 比较恒假读成停稳，速度遥测死亡即假过。
    if "final_speed_max_mps" in l3_expect:
        limit = float(l3_expect["final_speed_max_mps"])
        tail = series[-5:] if series else []
        tail_speeds = [_frame_speed(f) for f in tail]
        if len(tail) < 5 or any(v is None for v in tail_speeds):
            failures.append(
                "INCONCLUSIVE [l3_final_speed]: speed telemetry "
                f"absent/invalid in the last {len(tail)} frames "
                f"({tail_speeds}) — cannot prove ego stayed stopped")
        else:
            tail_max = max(abs(v) for v in tail_speeds)
            if tail_max > limit:
                failures.append(
                    f"L3 final speed: max |speed| over last {len(tail)} "
                    f"frames {tail_max:.2f} m/s > {limit:.2f} m/s — "
                    "ego did not stay stopped")

    # ── 反向断言：未声明接管/超时时不应自发进入 MRM 或 TOR ──
    if not l3_expect.get("tor_requested") and tor_req_frames:
        warnings.append(
            "L3 TOR: TOR_REQUESTED observed although the scenario did not expect a TOR "
            f"({len(tor_req_frames)} frames)"
        )
    if not l3_expect.get("mrm_stop") and mrm_active_frames:
        warnings.append(
            f"L3 MRM: mrm.active observed ({len(mrm_active_frames)} frames) although the "
            "scenario did not expect an MRM"
        )
    return {"failures": failures, "warnings": warnings}


def _evaluate_parking_goal_expectations(
    series: list[dict],
    parking_goal: dict,
    parking_goal_expect: dict,
    collision_count: int = 0,
    parking_slots: list | None = None,
    home_slot: dict | None = None,
) -> dict:
    """Evaluate open-space parking terminal accuracy and constraints (Milestone M3)."""
    failures: list[str] = []
    warnings: list[str] = []
    observed_slot = None
    for frame in series or ():
        idx = frame.get("selected_slot_index")
        if isinstance(idx, int) and not isinstance(idx, bool) and idx >= 0:
            observed_slot = idx

    if not parking_goal_expect or not parking_goal or not series:
        return {
            "failures": failures,
            "warnings": warnings,
            "pos_err": 0.0,
            "heading_err_deg": 0.0,
            "final_v": 0.0,
            "selected_slot_index": observed_slot,
        }

    goal_x = float(parking_goal.get("x", 0.0))
    goal_y = float(parking_goal.get("y", 0.0))
    goal_h = float(parking_goal.get("heading", 0.0))

    if "expected_slot_index" in parking_goal_expect:
        exp_slot = int(parking_goal_expect["expected_slot_index"])
        if observed_slot != exp_slot:
            failures.append(
                f"parking slot selection {observed_slot} != expected slot {exp_slot}"
            )
        if (isinstance(parking_slots, list) and 0 <= exp_slot < len(parking_slots)
                and isinstance(parking_slots[exp_slot], dict)):
            target_slot = parking_slots[exp_slot]
            goal_x = float(target_slot.get("x", goal_x))
            goal_y = float(target_slot.get("y", goal_y))
            goal_h = float(target_slot.get("heading", goal_h))

    max_pos_err = float(parking_goal_expect.get("max_pos_err_m", 0.40))
    max_heading_err_deg = float(parking_goal_expect.get("max_heading_err_deg", 6.0))
    max_heading_err_rad = math.radians(max_heading_err_deg)

    final_frame = series[-1]
    final_x = float(final_frame.get("x", 0.0) or 0.0)
    final_y = float(final_frame.get("y", 0.0) or 0.0)
    final_h = float(final_frame.get("heading", 0.0) or 0.0)
    final_v = abs(float(final_frame.get("speed", 0.0) or 0.0))

    pos_err = math.hypot(final_x - goal_x, final_y - goal_y)
    heading_err = abs(math.atan2(math.sin(final_h - goal_h), math.cos(final_h - goal_h)))
    heading_err_deg = math.degrees(heading_err)

    # 通勤闭环：终态可以是公司车位（还停着）、家里车位（已经回来），
    # 或两者之间的返程。短跑没泊进公司仍然失败。
    commute = isinstance(home_slot, dict) and home_slot.get("commute_return")
    commute_en_route = False
    if commute:
        tol = max(2.5, max_pos_err)

        def _away(frame: dict, x: float, y: float) -> float:
            return math.hypot(float(frame.get("x", 0.0) or 0.0) - x,
                               float(frame.get("y", 0.0) or 0.0) - y)

        stopped_office = any(
            _away(frame, goal_x, goal_y) <= tol
            and abs(float(frame.get("speed", 0.0) or 0.0)) <= 0.4
            for frame in series
        )
        if not stopped_office:
            failures.append(
                f"commute never stopped at the office "
                f"(goal=({goal_x:.2f}, {goal_y:.2f}))"
            )
        else:
            hx = float(home_slot.get("x", 0.0))
            hy = float(home_slot.get("y", 0.0))
            home_err = _away(final_frame, hx, hy)
            if pos_err <= tol:
                pass
            elif home_err <= tol:
                goal_x, goal_y = hx, hy
                goal_h = float(home_slot.get("heading", goal_h))
                pos_err = home_err
                heading_err = abs(math.atan2(math.sin(final_h - goal_h),
                                              math.cos(final_h - goal_h)))
                heading_err_deg = math.degrees(heading_err)
            else:
                commute_en_route = True

    if commute_en_route:
        if collision_count > 0:
            failures.append(
                f"parking collision count {collision_count} > 0 (hit boundary or obstacles during maneuver)"
            )
        return {
            "failures": failures,
            "warnings": warnings,
            "pos_err": pos_err,
            "heading_err_deg": heading_err_deg,
            "final_v": final_v,
            "selected_slot_index": observed_slot,
        }

    if pos_err > max_pos_err:
        failures.append(
            f"parking goal position error {pos_err:.3f} m > threshold {max_pos_err:.3f} m "
            f"(final=({final_x:.2f}, {final_y:.2f}), goal=({goal_x:.2f}, {goal_y:.2f}))"
        )
    if heading_err > max_heading_err_rad:
        failures.append(
            f"parking goal heading error {heading_err_deg:.2f}° > threshold {max_heading_err_deg:.2f}° "
            f"(final={math.degrees(final_h):.2f}°, goal={math.degrees(goal_h):.2f}°)"
        )
    if final_v > 0.2:
        failures.append(
            f"parking final speed {final_v:.2f} m/s > 0.2 m/s (vehicle not stopped in slot)"
        )
    if collision_count > 0:
        failures.append(
            f"parking collision count {collision_count} > 0 (hit boundary or obstacles during maneuver)"
        )

    return {
        "failures": failures,
        "warnings": warnings,
        "pos_err": pos_err,
        "heading_err_deg": heading_err_deg,
        "final_v": final_v,
        "selected_slot_index": observed_slot,
    }


def scenario_actor_layer_counts(scenario: dict | None) -> dict[str, int]:
    """场景 JSON 声明的各感知层 actor 数量。

    这是"本应被感知到什么"的权威来源。识别率判据拿它做前置：场景里有
    行人却没有 vru 真值样本 = 感知链路漏了整个类别，而不是"该层没数据、
    跳过判定"。旧实现缺这个对照，所以 truth_count_vru=0 被当成正常。
    """
    counts: dict[str, int] = {"vehicle": 0, "vru": 0, "static": 0}
    if not isinstance(scenario, dict):
        return counts
    for actor in scenario.get("actors", []) or []:
        if not isinstance(actor, dict):
            continue
        atype = str(actor.get("type", "")).lower()
        if not atype:
            continue
        layer = TRUTH_LAYER_FOR_TYPE.get(atype, "static")
        if layer in counts:
            counts[layer] += 1
    return counts


def scenario_declared_actor_ids(scenario: dict | None) -> dict[str, list[int]]:
    """场景声明 actor 按层的业务 id 清单（身份对账用）。

    存量 51 场景 actor 全部带 id 且文件内不重复（2026-12-18 实测）。
    无 id 的 actor 不进清单——该层退回计数对账（见 score 世界完整性）。
    """
    out: dict[str, list[int]] = {"vehicle": [], "vru": [], "static": []}
    if not isinstance(scenario, dict):
        return out
    for actor in scenario.get("actors", []) or []:
        if not isinstance(actor, dict):
            continue
        atype = str(actor.get("type", "")).lower()
        if not atype:
            continue
        aid = actor.get("id")
        if isinstance(aid, bool) or not isinstance(aid, (int, float)):
            continue
        layer = TRUTH_LAYER_FOR_TYPE.get(atype, "static")
        if layer in out:
            out[layer].append(int(aid))
    return out


def scenario_declaration_issues(scenario: dict | None) -> list[str]:
    """声明完整性（⑩ R3）：混合 id/无 type/string id 曾静默卸门。

    存量 52 场景 actor 全带 int id + 已知 type、name 无空白（实测），
    故严格口径不误伤存量；新场景漏写 id/type 或 name 含空白时，
    身份对账无从成立，必须 INCONCLUSIVE 而不是退回计数冒充。
    """
    issues: list[str] = []
    if not isinstance(scenario, dict):
        return issues
    _dup_keys = scenario.get("_duplicate_keys")
    if _dup_keys:
        issues.append(
            f"duplicate JSON keys {_dup_keys!r} in scenario file "
            "— loader (cJSON, first wins) and evaluator (last wins) "
            "read different declarations")
    name = scenario.get("name")
    if not isinstance(name, str) or not name or len(name) >= 64 or \
            any(ch.isspace() or ord(ch) < 0x20 or ord(ch) == 0x7f
                for ch in name):
        issues.append(
            f"scenario name {name!r} is missing or unbindable "
            "(must be a non-empty string without whitespace, <64 chars)")
    actors = scenario.get("actors", [])
    if actors is None:
        actors = []
    if not isinstance(actors, list):
        issues.append(f"scenario actors is not a list: {type(actors).__name__}")
        return issues
    for idx, actor in enumerate(actors):
        if not isinstance(actor, dict):
            issues.append(f"actor[{idx}] is not an object")
            continue
        atype = actor.get("type")
        if not isinstance(atype, str) or \
                atype.lower() not in TRUTH_LAYER_FOR_TYPE:
            issues.append(f"actor[{idx}] type {atype!r} is missing/unknown "
                          "— cannot assign a truth layer")
        aid = actor.get("id")
        if isinstance(aid, bool) or not isinstance(aid, int):
            issues.append(f"actor[{idx}] id {aid!r} is not an integer "
                          "— identity reconciliation cannot cover it")
        elif aid < 0 or aid > 1000000:
            # ⑩ R4: 负 id 与 traffic_density 补给命名空间相撞、巨 id
            # 在 loader (int) 强转 UB；与 loader 量程门同口径。
            issues.append(f"actor[{idx}] id {aid} out of range [0,1000000]")
        for _k, _lo, _hi in (("vx", -55.0, 55.0), ("vy", -55.0, 55.0),
                             ("x", -1e6, 1e6), ("y", -1e6, 1e6)):
            _v = actor.get(_k)
            if _v is not None and (isinstance(_v, bool) or
                                   not isinstance(_v, (int, float)) or
                                   not (_lo <= float(_v) <= _hi)):
                issues.append(f"actor[{idx}] {_k} {_v!r} out of range "
                              f"[{_lo},{_hi}]")
    # ⑩ R4: ego/duration/fault 声明量程与窗口——声明本身不成立时
    # 场景不可能按声明运行（loader 已拒绝同口径），INCONCLUSIVE。
    _ego = scenario.get("ego")
    if isinstance(_ego, dict):
        # ⑩ R5: ego 全字段与 loader 同口径（旧只查速度，heading=1e308
        # 声明检查零 issue、靠 loader 拒绝兜底，两侧口径不对齐）。
        for _k, _lo, _hi in (("init_speed", 0.0, 55.0),
                             ("target_speed", 0.0, 55.0),
                             ("heading", -1e4, 1e4),
                             ("x", -1e6, 1e6), ("y", -1e6, 1e6)):
            _v = _ego.get(_k)
            if _v is not None and (isinstance(_v, bool) or
                                   not isinstance(_v, (int, float)) or
                                   not (_lo <= float(_v) <= _hi)):
                issues.append(f"ego.{_k} {_v!r} out of range [{_lo},{_hi}]")
    _dur = scenario.get("duration_s")
    if _dur is not None and (isinstance(_dur, bool) or
                             not isinstance(_dur, (int, float)) or
                             not (0.0 <= float(_dur) <= 86400.0)):
        issues.append(f"duration_s {_dur!r} out of range [0,86400]")
    # ⑩ R5: pass_criteria / traffic_density 数值残面与 loader 同口径。
    # max_duration_s=1e308 旧口径直接 defeats fault 窗口门（run_s 巨值
    # 使远期 fault 照常放行）；density 五字段 1e308 钳 INT_MAX 进 spawn。
    _crit0 = scenario.get("pass_criteria")
    if "pass_criteria" in scenario:  # ⑩ R6: null 在场与 loader 同拒，不当缺失
        if not isinstance(_crit0, dict):
            issues.append("pass_criteria is not an object")
        else:
            for _k, _lo, _hi in (("max_duration_s", 0.0, 86400.0),
                                 ("min_avg_speed_mps", 0.0, 55.0),
                                 ("min_distance_m", 0.0, 1e6)):
                _v = _crit0.get(_k)
                if _k in _crit0 and (isinstance(_v, bool) or
                                       not isinstance(_v, (int, float)) or
                                       not (_lo < float(_v) <= _hi
                                            if _k == "max_duration_s"
                                            else _lo <= float(_v) <= _hi)):
                    issues.append(f"pass_criteria.{_k} {_v!r} out of "
                                  f"range ({_lo},{_hi}]" if _k ==
                                  "max_duration_s" else
                                  f"pass_criteria.{_k} {_v!r} out of "
                                  f"range [{_lo},{_hi}]")
    _td = scenario.get("traffic_density")
    if "traffic_density" in scenario:  # ⑩ R6: null 在场与 loader 同拒
        if not isinstance(_td, dict):
            issues.append("traffic_density is not an object")
        else:
            # ⑩ R7: lane_spread 与 loader 同口径只认 bool——null/"yes"
            # 旧 evaluator 放行、loader 拒绝，声明预检与真实加载分叉。
            if "lane_spread" in _td and \
                    not isinstance(_td.get("lane_spread"), bool):
                issues.append(
                    f"traffic_density.lane_spread "
                    f"{_td.get('lane_spread')!r} is not a bool")
            for _k, _lo, _hi, _int in (
                    ("cars_per_km", 0, 1000, True),
                    ("max_npcs", 0, 512, True),
                    ("random_seed_offset", 0, 1000000, True),
                    ("spawn_jitter_m", 0.0, 100.0, False),
                    ("npc_speed_mps", 0.0, 55.0, False),
                    ("pedestrian_ratio", 0.0, 1.0, False)):
                _v = _td.get(_k)
                if _k not in _td:
                    continue
                if isinstance(_v, bool) or not isinstance(_v, (int, float)) \
                        or not (_lo <= float(_v) <= _hi) \
                        or (_int and float(_v) != int(float(_v))):
                    issues.append(f"traffic_density.{_k} {_v!r} out of "
                                  f"range [{_lo},{_hi}]"
                                  + (" (integer)" if _int else ""))
        # ⑩ R6: density 窗数值面与 loader/traffic_density_window_valid
        # 同口径——multiplier=1e308、zone start=-1e308/end=1e308 旧口径
        # 照常进配置，combined scale 相乘溢出 inf。帽：start/end
        # [0,1e6]（时段 s / 区域 m 共用）、multiplier [0,100]。
        if isinstance(_td, dict):
            for _wk in ("time_windows", "zones"):
                if _wk not in _td:
                    continue
                _wins = _td.get(_wk)
                if not isinstance(_wins, list):
                    issues.append(f"traffic_density.{_wk} is not an array")
                    continue
                # ⑩ R7: 容量与 loader SCENARIO_MAX_DENSITY_WINDOWS=8
                # 同口径（9 条旧 evaluator 零 issue、loader 拒绝）；
                # 窗内未知键定案拒绝（拼错 multiplier 的近亲键不再
                # 静默忽略），loader 同步拒绝。
                if len(_wins) > 8:
                    issues.append(
                        f"traffic_density.{_wk} has {len(_wins)} windows, "
                        f"capacity is 8")
                for _wi, _w in enumerate(_wins):
                    if not isinstance(_w, dict):
                        issues.append(
                            f"traffic_density.{_wk}[{_wi}] is not an object")
                        continue
                    for _uk in _w:
                        if _uk not in ("start", "end", "multiplier"):
                            issues.append(
                                f"traffic_density.{_wk}[{_wi}] unknown "
                                f"key {_uk!r}")
                    _vals = {}
                    for _k, _hi in (("start", 1e6), ("end", 1e6),
                                    ("multiplier", 100.0)):
                        _v = _w.get(_k)
                        if _k not in _w or isinstance(_v, bool) or \
                                not isinstance(_v, (int, float)) or \
                                not (0.0 <= float(_v) <= _hi):
                            issues.append(
                                f"traffic_density.{_wk}[{_wi}].{_k} {_v!r} "
                                f"out of range [0,{_hi:g}]")
                        else:
                            _vals[_k] = float(_v)
                    if len(_vals) == 3 and _vals["end"] < _vals["start"]:
                        issues.append(
                            f"traffic_density.{_wk}[{_wi}] end < start")
    _fault = scenario.get("fault_injection")
    if _fault is not None:
        # ⑩ R5: 空/纯空白串与 loader/flowsim 同口径 = 未声明（旧
        # evaluator 判 INCONCLUSIVE、loader 当无声明，口径分叉）。
        if not isinstance(_fault, str):
            issues.append(f"fault_injection {_fault!r} is not a spec string")
        elif not _fault.strip():
            pass
        else:
            _rules, _ferr = parse_fault_spec(_fault)
            if _ferr:
                issues.append(f"fault_injection {_fault!r} invalid: {_ferr}")
            else:
                _run_s = float(_dur) if isinstance(_dur, (int, float)) \
                    and float(_dur) > 0 else 0.0
                if _run_s <= 0:
                    _crit = scenario.get("pass_criteria")
                    if isinstance(_crit, dict) and isinstance(
                            _crit.get("max_duration_s"), (int, float)) \
                            and 0 < float(_crit["max_duration_s"]) <= 86400.0:
                        _run_s = float(_crit["max_duration_s"])
                for _r in _rules:
                    if _run_s > 0 and _r["after_ms"] >= _run_s * 1000.0:
                        issues.append(
                            f"fault_injection on {_r['topic']} triggers at "
                            f"{_r['after_ms']}ms, at/after scenario "
                            f"duration {_run_s:.1f}s — declared fault "
                            "would never occur")
                    elif _run_s > 0 and _r["duration_ms"] > 0 and \
                            _r["after_ms"] + _r["duration_ms"] > \
                            _run_s * 1000.0:
                        # ⑩ R5: 有限时长 fault 被场景结束截断 = 声明的
                        # 失效窗口没有完整行使，发生证据不完整。
                        issues.append(
                            f"fault_injection on {_r['topic']} window "
                            f"{_r['after_ms']}.."
                            f"{_r['after_ms'] + _r['duration_ms']}ms "
                            f"extends past scenario duration "
                            f"{_run_s:.1f}s — declared fault window "
                            "would be truncated")
    return issues


def parse_fault_spec(spec: str) -> tuple[list[dict], str | None]:
    """解析 fault_injection 规格（与 flowsim fault_spec_valid 同语法）。

    `topic:after_ms[:duration_ms]`，`;` 分隔多条，段首尾空白容忍。
    ⑩ R5 严格对齐：topic 无空白/控制字符且 <64、timing 纯数字
    （无符号/空格）且 ≤86400000、段数 ≤8、空段非法——旧口径
    `sensor / lidar:8000`、`after=10**20` evaluator 接受而
    flowsim 拒绝，声明完整性检查对这两形态不报。
    返回 (rules, error)。
    """
    rules: list[dict] = []
    for seg in spec.split(";"):
        seg = seg.strip(" \t")
        if not seg:
            return [], "empty rule segment"
        parts = seg.split(":")
        if len(parts) not in (2, 3):
            return [], f"rule {seg!r} is not topic:after_ms[:duration_ms]"
        topic = parts[0]
        if not topic or len(topic) >= 64 or \
                any(ord(c) <= 0x20 or ord(c) == 0x7f for c in topic):
            return [], f"rule {seg!r} has an invalid topic"
        timing = []
        for _p in parts[1:]:
            # ⑩ R6: ASCII 数字集——str.isdigit() 放行 Unicode 数字
            # （阿拉伯-印度数字 int() 照转），与 C 侧两处口径分叉。
            if not _p or len(_p) > 10 or \
                    any(c not in "0123456789" for c in _p) or \
                    int(_p) > 86400000:
                return [], f"rule {seg!r} has invalid timing {_p!r} " \
                           "(want digits, <=86400000)"
            timing.append(int(_p))
        rules.append({"topic": topic, "after_ms": timing[0],
                      "duration_ms": timing[1] if len(timing) > 1 else 0})
        if len(rules) > 8:
            return [], "more than 8 fault rules"
    return rules, None


def _sim_timestamps(samples: list[dict]) -> list[float]:
    """从样本提取**仿真钟**（`metrics.scene.t_us` → 秒）；不可用则返回空列表。

    仿真钟是"这一趟跑了多久"的权威量：墙钟跨度包含 demo.sh 启动/收尾与机器负载，
    会随负载漂移（同一场景本机 59.9→63.3s），拿它当"是否跑满"的判据必然误报。
    要求 ≥5 个样本且整体递增，否则视为不可用（调用方回退墙钟）。
    """
    out: list[float] = []
    for s in samples:
        metrics = s.get("metrics") if isinstance(s, dict) else None
        scene = metrics.get("scene") if isinstance(metrics, dict) else None
        t_us = scene.get("t_us") if isinstance(scene, dict) else None
        if isinstance(t_us, bool) or not isinstance(t_us, (int, float)):
            return []
        out.append(float(t_us) / 1e6)
    if len(out) < 5 or out[-1] <= out[0]:
        return []
    return out


def _sample_clock_seconds(samples: list[dict]) -> tuple[list[float], bool]:
    """每样本的秒级时间 + 是否用仿真钟，专供微分（accel/jerk）用。

    优先 `metrics.scene.t_us`（仿真钟，单调、与机器负载无关）；缺失/不可用
    才回退墙钟（`_sample_time_seconds`，t_demo/timestamp）。

    ⚠ 仿真钟**不保证**逐点单调：`_sim_timestamps` 只在"端到端递增"上判可用
    （`out[-1] > out[0]`），仿真结束后轮询追加的**重复冻结帧**会让中段出现
    dt=0（实测 50 样本里连续 18 个 dt=0）。故调用方必须**逐对守卫 dt<=0**——
    不能靠本函数的返回值本身是干净序列。

    Returns: (times_seconds, used_sim_clock)
    """
    sim = _sim_timestamps(samples)
    if sim and len(sim) == len(samples):
        return sim, True
    return [_sample_time_seconds(s) for s in samples], False


def bev_shadow_failure(bev_counts: list[int], bev_truths: list[int]) -> str | None:
    """BEV shadow accuracy verdict over paired per-frame samples.

    Returns a failure message (naming the branch that fired and the
    paired-frame evidence) or None. Three branches, in order:

    1. Dead head (paired, ratio-based): at least 3 frames have
       observable truth > 1 and BEV reported count 0 on >= 80% of
       those frames. Ratio, not all(): one rescued frame must not
       revive a near-dead head (19 zero + 1 count=1 is dead), and a
       city run where truth > 1 on a minority of frames legitimately
       has median count 0/1 while BEV sees targets on truth frames
       (CI flake 2027-01-02: median 0, max truth 3, hz 9.99).
       Fewer than 3 truth>1 frames is insufficient evidence for a
       dead verdict -- the standalone bev_shadow_check injected-zero
       A/B on a dense scene is the backstop for that case.
    2. Paired tolerance (only when >= 3 truth>1 frames): median
       count vs median truth over those same frames must agree
       within max(7, 50% of median truth). Catches systematic
       under/over-counting on frames that actually have targets,
       including large-truth minority stretches.
    3. Global tolerance: median count vs median truth over all
       frames within max(7, 50% of max truth). Median-vs-median
       (paired frame set), NOT median-vs-max: the old unpaired
       form false-fired when large truth appeared on a minority of
       frames. The +-7 floor is the measured roadside static-return
       envelope (static-only scenes observed 7 returns); the 50%
       term scales it for busy scenes. This branch is what catches
       hallucinated counts on empty frames.

    BEV 10Hz vs monitor sampling has <=100ms skew and static
    returns add ~5-7; medians absorb both. Keep the tolerance
    envelope in sync with ci/gates/bev_shadow_check.py (single
    snapshot form of the same max(7, 50%) window).
    """
    if not bev_counts or not bev_truths:
        return None
    paired = [(c, t) for c, t in zip(bev_counts, bev_truths) if t > 1]
    n_paired = len(paired)
    n_zero = sum(1 for c, _ in paired if c < 1)
    median_count = int(statistics.median(bev_counts))
    max_truth = max(bev_truths)
    # Integer ratio test: n_zero / n_paired >= 80%.
    if n_paired >= 3 and n_zero * 5 >= n_paired * 4:
        return (
            f"BEV shadow dead head (dead branch): {n_zero}/{n_paired} "
            f"truth>1 frames reported count 0 "
            f"(zero ratio {100 * n_zero // n_paired}% >= 80%, "
            f"paired frames >= 3); median count {median_count} vs "
            f"max truth {max_truth} -- bev/obstacles is publishing "
            f"wrong targets"
        )
    if n_paired >= 3:
        paired_median_count = int(statistics.median([c for c, _ in paired]))
        paired_median_truth = int(statistics.median([t for _, t in paired]))
        paired_tol = max(7, int(0.5 * paired_median_truth))
        if abs(paired_median_count - paired_median_truth) > paired_tol:
            return (
                f"BEV shadow count mismatch (paired tolerance branch): "
                f"median count {paired_median_count} vs median truth "
                f"{paired_median_truth} over {n_paired} truth>1 frames "
                f"(zero-count {n_zero}/{n_paired}), tolerance "
                f"+/-{paired_tol} -- bev/obstacles is publishing "
                f"wrong targets"
            )
    median_truth = int(statistics.median(bev_truths))
    tol = max(7, int(0.5 * max_truth))
    if abs(median_count - median_truth) > tol:
        return (
            f"BEV shadow count mismatch (global tolerance branch): "
            f"median count {median_count} vs median truth "
            f"{median_truth} over {len(bev_counts)} frames "
            f"(max truth {max_truth}, truth>1 frames {n_paired}, "
            f"zero-count {n_zero}/{n_paired}), tolerance +/-{tol} -- "
            f"bev/obstacles is publishing wrong targets"
        )
    return None


def score(samples: list[dict], launcher_log: Path, criteria: dict | None = None, scenario_name: str | None = None, expected_edges: list[tuple[str, str, str]] | None = None, has_noa_route: bool = False, road: dict | None = None, traffic_lights: list | None = None, scenario: dict | None = None, expected_duration_s: float | None = None, scenario_declared: bool | None = None) -> tuple[list[str], list[str], dict]:
    failures: list[str] = []
    warnings: list[str] = []
    # ⑫ R10：pass_criteria 形状入口。非 dict 曾被 `criteria or {}`
    # / isinstance 过滤静默成空集，全部判据禁用却报 PASS（字符串
    # 形态甚至在 criteria.get 处崩）。形状错误显形 FAIL，其余门禁
    # 照常跑，不拿崩溃当判定。
    if criteria is None:
        criteria = {}
    elif not isinstance(criteria, dict):
        failures.append(
            f"pass_criteria must be an object, got "
            f"{type(criteria).__name__} — criteria silently dropped "
            "would disable every gate")
        criteria = {}
    elif "_pass_criteria_invalid" in criteria:
        failures.append(
            f"pass_criteria must be an object, got "
            f"{criteria['_pass_criteria_invalid']} — criteria silently "
            "dropped would disable every gate")
        criteria = {k: v for k, v in criteria.items()
                    if k != "_pass_criteria_invalid"}
    if isinstance(scenario, dict) and "pass_criteria" in scenario \
            and not isinstance(scenario["pass_criteria"], dict):
        failures.append(
            f"scenario pass_criteria must be an object, got "
            f"{type(scenario['pass_criteria']).__name__}")
    if not samples:
        return failures + ["no topology samples collected"], warnings, {}

    # ── E: 从场景配置读取限速（NPC 速度 spike 门禁联动） ──
    # speed_limit 来自场景的 road_network.edges[0].speed_limit（m/s）
    speed_limit = 22.0  # 默认限速（直路场景 typical 值）
    if scenario:
        edges = scenario.get("road_network", {}).get("edges", [])
        if edges:
            sl = edges[0].get("speed_limit", 0.0)
            if sl and sl > 0:
                speed_limit = float(sl)

    last = samples[-1]
    scenario_road_network = (
        scenario.get("road_network") if isinstance(scenario, dict) else None
    )
    # 🔴 必须把**采样时刻**带进 series：sample_metrics() 的返回 dict 不含任何时间
    # 字段，而 lateral_target_chatter() 用 `_sample_time_seconds(frames[-1]) -
    # _sample_time_seconds(frames[0])` 算 span → 全为 0.0 → span<=0 → 恒返回
    # `insufficient_data` → 该门禁在真实路径上**永不 fail/warn**（假绿）。
    # 2026-10-23 实测：14 次 run 的告警数全为 0，包括 target_lane_offset 摆动
    # 5.85 m 的那次。此处补上时间基准后判据才真正生效。
    series = []
    for s in samples:
        _m = sample_metrics(s, road, scenario_road_network)
        _m["t_demo"] = _sample_time_seconds(s)
        series.append(_m)

    # ── 停止线让行门禁（场景 stop_lines 显式声明时才生效）──
    # 只认"停在停止线 ±tol 内 + 连续保持 ≥hold_s + 之后继续通过"三件事，
    # 防止只把 stop_lines 写进场景、车却直接冲过去也算 PASS（假绿）。
    stop_lines = scenario.get("stop_lines") if isinstance(scenario, dict) else None
    if isinstance(stop_lines, list) and stop_lines:
        hold_need = float(criteria.get("stop_line_hold_s", 1.5) or 1.5)
        tol_m = float(criteria.get("stop_line_tol_m", 4.0) or 4.0)
        stop_speed = float(criteria.get("stop_line_speed_mps", 0.5) or 0.5)
        for si, sl in enumerate(stop_lines):
            if not isinstance(sl, dict):
                continue
            sx, sy = sl.get("x"), sl.get("y", 0.0)
            if not isinstance(sx, (int, float)) or not isinstance(sy, (int, float)):
                continue
            stopped_t = [
                m["t_demo"] for m in series
                if m.get("t_demo") is not None
                and abs(m["x"] - float(sx)) <= tol_m
                and abs(m["y"] - float(sy)) <= 2.5
                and m["speed"] < stop_speed
            ]
            best_hold = 0.0
            hold = 0.0
            prev = None
            for t in sorted(stopped_t):
                if prev is not None and (t - prev) <= 0.75:
                    hold += t - prev
                else:
                    hold = 0.0
                best_hold = max(best_hold, hold)
                prev = t
            if best_hold < hold_need:
                failures.append(
                    f"stop line {si} at x={float(sx):.1f}: held {best_hold:.1f}s "
                    f"< {hold_need:.1f}s (ego must stop within ±{tol_m:.1f} m)")
            final_x = series[-1]["x"] if series else 0.0
            if final_x <= float(sx) + 5.0:
                failures.append(
                    f"stop line {si} at x={float(sx):.1f}: ego did not proceed "
                    f"past the line (final x={final_x:.1f})")
    # ── 环道让行门禁（场景显式声明 roundabout_yield 时生效）──
    # 只看三件事：在入口等待区停/慢（<2 m/s）保持 ≥hold_s、之后真正进入环道。
    # 防止"没让行直接冲进去"也 PASS（假绿）。
    yield_cfg = criteria.get("roundabout_yield")
    if "roundabout_yield" in criteria and not isinstance(yield_cfg, dict):
        failures.append(
            f"pass_criteria.roundabout_yield must be an object, got "
            f"{type(yield_cfg).__name__}")
    if isinstance(yield_cfg, dict):
        hold_need = float(yield_cfg.get("hold_s", 1.0))
        zx = float(yield_cfg.get("x", -33.5))
        zdx = float(yield_cfg.get("dx", 3.0))
        zy0 = float(yield_cfg.get("y_min", -2.0))
        zy1 = float(yield_cfg.get("y_max", 18.0))
        entry_y = float(yield_cfg.get("entry_y", -5.0))
        best_hold = 0.0
        hold = 0.0
        prev_t = None
        for m in series:
            if (abs(m["x"] - zx) <= zdx and zy0 <= m["y"] <= zy1
                    and m["speed"] < 2.0 and m.get("t_demo") is not None):
                t = m["t_demo"]
                if prev_t is not None and (t - prev_t) <= 0.5:
                    hold += t - prev_t
                else:
                    hold = 0.0
                best_hold = max(best_hold, hold)
                prev_t = t
        if best_hold < hold_need:
            failures.append(
                f"roundabout yield: held {best_hold:.1f}s < {hold_need:.1f}s "
                f"in entry zone (x {zx:+.1f}±{zdx:.1f}, y {zy0:.1f}..{zy1:.1f})")
        if series and series[-1]["y"] > entry_y:
            failures.append(
                f"roundabout yield: ego did not enter the ring "
                f"(final y={series[-1]['y']:.1f}, need <{entry_y:.1f})")

    speeds = [m["speed"] for m in series]
    xs = [m["x"] for m in series]
    ys = [m["y"] for m in series]
    lane_errors = [m["lane_error"] for m in series]
    road_margins = [m["road_edge_margin"] for m in series]
    steer_values = [m["steer"] for m in series]
    steer_signed = [m["steer_signed"] for m in series]
    headings = [m["heading"] for m in series]
    timestamps = [(_finite_number(s.get("timestamp")) or 0.0)
                  for s in samples]
    # 仿真时间戳（metrics.scene.t_us，flowsim 的仿真钟）。判"这一趟跑了多久"必须
    # 用它而不是墙钟：墙钟跨度含 demo.sh 启动/收尾 + 机器负载，2026-09-23 实测
    # curve_road 墙钟 63.3s 而仿真只有 59.3s（场景声明 60s）→ 被 +1.0s 容差判
    # "exceeded max duration"，属于度量伪影（run 本身完全正常）。
    # 取不到（老 series / 单测构造的样本）→ 空列表，调用方回退墙钟并在 summary 标注。
    sim_timestamps = _sim_timestamps(samples)
    # 门槛必须先解析出来再算 metrics：metrics 里那个"连续几帧超阈"要用同一个数。
    _jerk_fail_mps3 = resolve_jerk_fail_mps3(criteria, scenario_name)
    formal_metrics = compute_formal_metrics(series, samples, _jerk_fail_mps3)
    scenario_layer_counts = scenario_actor_layer_counts(scenario)

    # ── 掉头检测（防巡航向门禁对合法掉头误报）──
    # 掉头三把方向：车头横穿路面（heading 扫过 ±π/2）、返程沿 −x 行驶、
    # 机动期满舵。以下门禁都是"巡航假设"（x 只前进、y 不跨路、steer 不
    # 满舵），掉头场景下必然误报。检测到掉头（任一帧 heading 越过 ±90°）
    # 后：
    #   - x_delta 用累计路径长而非净 x 位移（返程 −x 合法）
    #   - y_range 降为 WARN（掉头合法横穿整条路）
    #   - steer 饱和只在非机动帧（|heading|<90°）统计
    # 掉头自身的正确性由 wrong-way + uturn-oscillation 门禁（下方）兜底，
    # 巡航向门禁只为巡航行为服务。
    heading_norm = [math.atan2(math.sin(h), math.cos(h)) for h in headings]
    has_parking_goal = bool(scenario.get("parking_goal", {}).get("enabled", False)) if isinstance(scenario, dict) else False
    has_park_out = bool(scenario.get("park_out", {}).get("enabled", False)) if isinstance(scenario, dict) else False
    if has_park_out:
        po_cfg = scenario.get("park_out") if isinstance(scenario, dict) and isinstance(scenario.get("park_out"), dict) else {}
        pg_cfg = scenario.get("parking_goal") if isinstance(scenario, dict) and isinstance(scenario.get("parking_goal"), dict) else {}
        ps_cfg = scenario.get("parking_slots") if isinstance(scenario, dict) and isinstance(scenario.get("parking_slots"), list) else []
        anchors: list[tuple[float, float]] = []
        for src, kx, ky in (
            (po_cfg, "slot_x", "slot_y"),
            (po_cfg, "exit_x", "exit_y"),
            (pg_cfg, "x", "y"),
        ):
            if src and isinstance(src.get(kx), (int, float)) and isinstance(src.get(ky), (int, float)):
                anchors.append((float(src[kx]), float(src[ky])))
        for slot in ps_cfg:
            if isinstance(slot, dict) and isinstance(slot.get("x"), (int, float)) and isinstance(slot.get("y"), (int, float)):
                anchors.append((float(slot["x"]), float(slot["y"])))
        parking_window_mask = [
            (
                str(m.get("active_scenario", "")).upper() in ("PARK_OUT", "VALET_PARKING")
                or float(m.get("z", 0.0) or 0.0) < -0.25
                or any(math.hypot(float(m.get("x", 0.0) or 0.0) - ax, float(m.get("y", 0.0) or 0.0) - ay) < 65.0
                       for ax, ay in anchors)
            )
            for m in series
        ]
    elif has_parking_goal:
        parking_window_mask = [True] * len(series)
    else:
        parking_window_mask = [False] * len(series)

    uturn_detected = any(abs(h) > math.pi / 2.0 for h in heading_norm) or (has_parking_goal and not has_park_out)
    maneuver_mask = [(abs(heading_norm[i]) > math.pi / 2.0 or parking_window_mask[i]) for i in range(len(heading_norm))]
    # 掉头是连续机动：三把方向（倒车/停车回正/前进满舵）中 heading 已进入
    # ±90° 以内但仍未回正（实测 -88°→-11° 段满舵 0.60 是执行掉头弧的唯一
    # 方式）。从 |heading|>90° 帧向前后邻帧扩散掩码，直到 heading 回正
    # （|h|<10°）——掉头没回正就不算巡航。掉头自身正确性仍由 wrong-way +
    # uturn-oscillation 门禁兜底。
    if uturn_detected:
        realigned = math.radians(10.0)
        for rng in (range(1, len(maneuver_mask)), range(len(maneuver_mask) - 2, -1, -1)):
            for i in rng:
                prev = i - 1 if i >= 1 and rng.step == 1 else i + 1
                if maneuver_mask[prev] and abs(heading_norm[i]) > realigned:
                    maneuver_mask[i] = True

    # ── 逆行检测（防回归：2026-08-03 掉头死锁把 ego 定格在对向车道朝东行驶）──
    # 直路双向车道约定：y_rel<0 侧朝东（heading≈0），y_rel>0 侧朝西（|heading|≈π）。
    # 运动中（speed>1.0）且车头与所在侧车道方向夹角 >120°、持续 >5s → FAIL。
    # 掉头/变道横穿期 heading≈±π/2（夹角≈90°<120°）不会误报。
    # road_network 场景（弯道）：lane_dir 用节点段的局部道路朝向，不能再用
    # y_rel 符号猜——S 弯的 ego y 可正可负而 heading 始终朝东（2026-08-04 实测
    # curve_road 误报 WRONG-WAY 9s）。无 road_network 时退回 y_rel 符号启发。
    wrong_way_run = 0.0
    wrong_way_max = 0.0
    for i in range(1, len(series)):
        m = series[i]
        dt_s = max(0.0, timestamps[i] - timestamps[i - 1]) if i < len(timestamps) else 0.5
        # 机动帧（掉头执行期）跳过逆行计时：掉头过程中 heading 穿越 ±π/2，
        # 加之 y_rel 仍在对向侧，会触发假阳性。真正的掉头死锁持续远超掉头正常
        # 时间，非机动帧累计 >5s 仍能被抓住。
        if maneuver_mask[i]:
            wrong_way_run = 0.0
            continue
        hn = math.atan2(math.sin(m["heading"]), math.cos(m["heading"]))
        rh = m.get("road_heading")
        if rh is not None:
            lane_dir = rh  # 弯道：局部道路朝向
        else:
            lane_dir = 0.0 if m["y_rel"] < 0 else math.pi
        # 掉头场景过渡帧豁免：掉头检测到后，heading 已回正（朝东 |hn|<π/4）但
        # y_rel 还在西行侧（>0）——车已经完成转向但物理上尚未归位到东行车道，
        # 这是合法过渡状态，不是逆行。
        if uturn_detected and m["y_rel"] > 0 and abs(hn) < math.pi / 4.0:
            wrong_way_run = 0.0
            continue
        dev = abs(math.atan2(math.sin(hn - lane_dir), math.cos(hn - lane_dir)))
        if m["speed"] > 1.0 and dev > math.radians(120.0) and abs(m["y_rel"]) < 20.0:
            wrong_way_run += dt_s
            wrong_way_max = max(wrong_way_max, wrong_way_run)
        else:
            wrong_way_run = 0.0
    if wrong_way_max > 5.0:
        failures.append(
            f"WRONG-WAY: ego drove against lane direction for {wrong_way_max:.1f}s "
            f"(>5s) — u-turn deadlock or lane-model regression "
            f"(2026-08-03 known failure mode)"
        )

    # ── run 完整性门禁：截断的 run 不许冒充 PASS ──
    # 请求跑 N 秒但样本跨度 < 50% → INCONCLUSIVE → FAIL。触发场景：monitor
    # 写 /tmp/flow_topology.json 中途静默停止（back-to-back demo 瞬态），
    # 评估器只采到开头几秒。没有这个门禁，截断 run 会：
    #   1) 行为指标"正常" → 误报 PASS（60s 只测了 8s）；
    #   2) x_delta 骤降 → 误报对 baseline 的数值回归。
    # 两者都让"PASS 可信"破产 —— 判定不了就该 FAIL，不是 PASS。
    # span 优先用**仿真钟**（"跑了多久"的权威量），取不到才回退墙钟。
    span_ref = sim_timestamps if sim_timestamps else timestamps
    if expected_duration_s is not None and expected_duration_s > 0 and len(span_ref) >= 5:
        span = span_ref[-1] - span_ref[0]
        if span < expected_duration_s * 0.5:
            failures.append(
                f"run truncated: sample span {span:.1f}s < 50% of requested "
                f"{expected_duration_s:.0f}s — demo did not produce data for the "
                f"full run, result is INCONCLUSIVE (likely monitor JSON writer "
                f"stopped mid-run)"
            )

    # ── 门禁有效性：量的活性检查 ──────────────────────────────
    # 在任何判据之前跑。一个恒为初值的量意味着上游链路断了，
    # 而所有依赖它的判据都会"通过"——这正是本项目反复翻车的机制
    # (ego_v 恒 0 / obs 恒空 / kappa 恒 0)。死值直接 FAIL，
    # 并且要先报出来，否则后面几十条 PASS 会掩盖它。
    liveness = liveness_report(series)
    for field, info in liveness.items():
        if info["dead"]:
            detail = (info["reason"] if info["reason"] != "constant"
                      else f"constant at {info['min']}")
            failures.append(
                f"DEAD SIGNAL [{info['label']}]: {detail} across all "
                f"{len(series)} samples — every check reading this quantity "
                f"is vacuous"
            )

    # ── 行为决策活性：behavior/state 不能全程 "NA" ──────────────
    # 2026-09-23 复盘（sensor 编排 straight_road）：perception 发**空**障碍物
    # 列表时 behavior 的 on_raw_obstacles 直接 return（"空 = 没就绪"），
    # has_obs 恒 0 → run() 前置守卫把**整个决策块**（含路端掉头触发）跳过 30s。
    # ego 仍在动，所以上面的量活性门禁（speed/x/…）全绿，没有任何判据看见它。
    # 判据：behavior_planner 在跑 且 behavior/state 全程 "NA"/空 → FAIL；
    # 半数以上样本为 "NA" → WARN（启动慢/上游稀疏，不足以阻断）。
    # 不适用：series 不带 metrics.behavior（单测构造 / 无 behavior 的 profile）
    # ——此时判据静默跳过（该情形由节点拓扑与 topic 频率门禁覆盖）。
    behavior_samples = [
        s for s in samples
        if isinstance(s, dict)
        and isinstance((s.get("metrics") or {}).get("behavior"), dict)
    ]
    if behavior_samples and pipeline_has_node("behavior_planner"):
        states = [
            str(((s.get("metrics") or {}).get("behavior") or {}).get("state", "") or "")
            .strip().upper()
            for s in behavior_samples
        ]
        silent = sum(1 for st in states if st in ("", "NA"))
        if silent == len(states):
            failures.append(
                f"behavior planner never decided: behavior/state == \"NA\" in all "
                f"{len(states)} samples — its decision block is being skipped "
                f"(likely an empty perception list treated as \"not ready\")"
            )
        elif silent * 2 > len(states):
            warnings.append(
                f"behavior planner silent in {silent}/{len(states)} samples — "
                f"decisions (incl. route-end U-turn trigger) skipped for most of the run"
            )

    topics = topic_map(last)
    # ── 方向一：BEV 影子检测必须真的在跑（原先只有零消费者、零门禁）──
    # BEV 默认是直通影子（只发 bev/obstacles，不污染控制）。这不代表它可以
    # 静默停摆：节点在编排里却没有该 topic = 视觉半边断链，先前任何门禁都看不见。
    bev_obstacles_hz = 0.0
    bev_shadow_count = 0
    bev_truth_count = 0
    if pipeline_has_node("bev_detection"):
        st = topics.get("bev/obstacles")
        if require(failures, "bev_shadow", {
            "bev_detection node is in the pipeline but bev/obstacles never "
            "appeared in metrics.topics (BEV shadow path is dead)": st is not None,
        }):
            try:
                bev_obstacles_hz = float(st.get("freq", 0.0) or 0.0)
            except (TypeError, ValueError):
                bev_obstacles_hz = 0.0
            if bev_obstacles_hz < 1.0:
                failures.append(
                    f"bev/obstacles publishing at {bev_obstacles_hz:.2f} Hz "
                    f"(< 1 Hz) — BEV shadow detection is not running"
                )
        # 影子精度（passthrough 模式）：BEV 目标数必须与 scene 真值目标数一致。
        # 此前只有频率门禁 —— "在发垃圾"也能绿。允许 ±2 或 20%（模型模式放宽），
        # 直通模式实测应完全相等。
        # Use the maximum over the sampled window, not the last frame: the
        # ego's last pose can legitimately see 0 BEV targets while scene truth
        # has 2 (congestion_merge nightly flapped on that single sample). A
        # genuinely dead BEV head still has max=0, so the truth>1 && count<1
        # branch below keeps its teeth.
        bev_shadow_count = 0
        bev_truth_count = 0
        bev_seen = False
        bev_counts: list[int] = []
        bev_truths: list[int] = []
        bev_use_sensor, bev_fov_deg, bev_range_m = pipeline_bev_sensor_spec()
        for _s in samples:
            _m = _s.get("metrics") or {}
            _bm = _m.get("bev") or {}
            if not _bm:
                continue
            bev_seen = True
            try:
                _c = int(_bm.get("count", 0) or 0)
            except (TypeError, ValueError):
                _c = 0
            _t = count_bev_scene_observable_truth(
                _m.get("scene") or {},
                use_sensor_input=bev_use_sensor,
                fov_deg=bev_fov_deg,
                range_m=bev_range_m,
            )
            bev_counts.append(_c)
            bev_truths.append(_t)
        if bev_seen:
            # Median count is robust to both a late empty frame (count 0) and
            # a static-return spike (count 13); max truth keeps the "dead
            # head" branch meaningful even when most frames have 0 truth.
            bev_shadow_count = int(statistics.median(bev_counts))
            bev_truth_count = max(bev_truths)
        else:
            bev_metrics = (last.get("metrics") or {}).get("bev") or {}
            try:
                bev_shadow_count = int(bev_metrics.get("count", 0) or 0)
            except (TypeError, ValueError):
                bev_shadow_count = 0
            scene_m = (last.get("metrics") or {}).get("scene") or {}
            bev_truth_count = count_bev_scene_observable_truth(
                scene_m,
                use_sensor_input=bev_use_sensor,
                fov_deg=bev_fov_deg,
                range_m=bev_range_m,
            )
        # 判定口径见 bev_shadow_failure：dead 分支配对比例制
        # （truth>1 帧 >=3 且零占比 >=80%），容差分支配对中位数
        # （paired 中位 + 全局中位对中位），不再 median-vs-max
        # 非配对比较。failure 文案带分支名与配对帧证据。
        if bev_seen and not has_parking_goal:
            bev_failure = bev_shadow_failure(bev_counts, bev_truths)
            if bev_failure:
                failures.append(bev_failure)
    pubs, subs = node_topic_roles(last)
    expected_edges = expected_edges if expected_edges is not None else load_pipeline_expected_edges()
    for pub_node, topic, sub_node in expected_edges:
        if (pub_node, topic) not in pubs or (sub_node, topic) not in subs:
            failures.append(f"missing topology edge {pub_node} --{topic}--> {sub_node}")

    # 场景**声明**的注入豁免：`fault_injection` 里被显式切断的 topic，频率门禁
    # 必须让位 —— 否则"注入传感器失效"的法规场景永远不可能 PASS（门禁与场景
    # 意图互相矛盾）。只豁免**该场景自己声明要断**的 topic，其余仍照常判。
    injected_topics = {
        r.split(":")[0].strip()
        for r in str(criteria.get("_inject_topics", "") or "").split(";") if r.strip()
    }
    # 注入的**级联**下游：切断某模态后，其直接消费者频率下降是**正确**后果
    # （例：切断 sensor/lidar → fusion 只能靠 GPS 慢速更新 → localization 掉频）。
    # 若不给级联豁免，"注入传感器失效"的场景永远无法 PASS —— 门禁会拦下它本应
    # 记录的那个行为。级联映射只覆盖**直接**消费者，不做传递闭包（避免一次注入
    # 把整条链的判据全豁免掉）。
    INJECT_CASCADE = {
        "sensor/lidar": {"fusion/localization"},
        "sensor/gps": {"fusion/localization"},
    }
    cascade_topics: set[str] = set()
    for t in list(injected_topics):
        cascade_topics |= INJECT_CASCADE.get(t, set())
    injected_topics |= cascade_topics
    for topic, min_freq in TOPIC_MIN_FREQ.items():
        actual = float(topics.get(topic, {}).get("freq", 0.0) or 0.0)
        if topic in injected_topics:
            # 只对**直接**注入的 topic 断言"应当停发"；级联下游本就该继续发，
            # 只是频率降低，对它只安静放行（不发误导性 WARN）。
            # 注入回读 dropped>0 且规则命中本 topic 时，注入已被实测证明
            # 生效：topic freq 是发布侧统计口径（r157 实测 dropped=736 时
            # sensor/lidar 仍报 19.4Hz），再 WARN"可能没生效"是误报。
            inject_proven = any(
                topic in (f.get("fault_inject_topics") or ())
                and isinstance(f.get("fault_inject_dropped"), int)
                and f["fault_inject_dropped"] > 0
                for f in series)
            if actual > 0.0 and topic not in cascade_topics and not inject_proven:
                warnings.append(
                    f"topic {topic} still publishing at {actual:.1f} Hz although the "
                    f"scenario declares fault_injection on it — injection may not "
                    f"have taken effect")
            continue
        if actual < min_freq:
            failures.append(f"topic {topic} freq too low: {actual:.1f} Hz < {min_freq:.1f} Hz")

    collision_pub = int(topics.get("sim/collision", {}).get("pub", 0) or 0)
    log_text = launcher_log.read_text(encoding="utf-8", errors="ignore") if launcher_log.exists() else ""
    # 提取碰撞对象 ID（LOG_ERROR 格式 "COLLISION ego↔entityN"），便于定位是哪个 NPC
    collision_entity_ids = re.findall(r"COLLISION ego.*?entity(\d+)", log_text)
    collision_log_count = len(collision_entity_ids)
    no_collision_required = bool(criteria.get("no_collision", True))
    if no_collision_required and (collision_pub > 0 or collision_log_count > 0):
        entity_ids_str = ", ".join(f"entity{eid}" for eid in collision_entity_ids[:5]) if collision_entity_ids else "n/a"
        failures.append(f"collision detected: topic_pub={collision_pub}, log_count={collision_log_count}"
                        f", entities=[{entity_ids_str}]")

    # P2-7 + ⑩: flowsim invariant marker 门（fail-closed + 场景绑定）。
    # flowsim cleanup 打印 [INV] summary total=N scenario=<name> actors=<n>
    # roads=<n>。取**末**匹配（同日志多趟/残留时以最后一趟为准）。
    # 声明了场景（scenario_declared，缺省由 scenario dict 推导；合成样本
    # 显式传 False 豁免）时：
    #   - scenario dict 读不到（坏 JSON）→ INCONCLUSIVE，不再双门不武装；
    #   - pipeline 读不到 → INCONCLUSIVE（旧版整门卸掉，亲跑实锤）；
    #   - pipeline 确认无 flowsim → FAIL（声明世界没跑）；
    #   - marker 缺失/无绑定字段/name 或 actors 与声明不符 → FAIL；
    #   - 声明了路网（road_network.edges 或 map_file）而 roads=0 → FAIL
    #     （0-actor 场景靠这条证明路网真加载，不是空世界 cleanup）。
    _declared = scenario_declared if scenario_declared is not None else isinstance(scenario, dict)
    if _declared and isinstance(scenario, dict):
        for _issue in scenario_declaration_issues(scenario):
            failures.append(
                f"INCONCLUSIVE [world integrity]: declared scenario is "
                f"not reconcilable — {_issue}")
    _inv_matches = list(re.finditer(
        r"\[INV\]\s*summary\s*total=(\d+)"
        r"(?:\s+scenario=(\S+)\s+actors=(\d+)\s+roads=(\d+)"
        r"(?:\s+fault_declared=(\d+)\s+fault_applied=(\d+)"
        r"\s+fault_source=(\w+)\s+fault_dropped=(\d+)"
        r"\s+dump_declared=(\d+)\s+dump_failed=(\d+)\s+dump_rows=(\d+)"
        r"(?:\s+fault_dropped_by_rule=([0-9]+(?:,[0-9]+)*))?"
        # ⑩ R18: fault 计时起点墙钟锚（flowsim 提交点同刻
        # 捕获 realtime/monotonic 秒）——offset 轴相对化
        # 的原点绑 fault epoch，不再取样本集最早样本。
        r"(?:\s+fault_start_unix_s=([0-9]+(?:\.[0-9]+)?)"
        r"\s+fault_start_mono_s=([0-9]+(?:\.[0-9]+)?))?)?)?",
        log_text))
    invariant_match = _inv_matches[-1] if _inv_matches else None
    if not invariant_match:
        _legacy = list(re.finditer(r"\[INVARIANT_FAILED\]\s*total=(\d+)", log_text))
        invariant_match = _legacy[-1] if _legacy else None
    if _declared and not isinstance(scenario, dict):
        failures.append(
            "INCONCLUSIVE [flowsim_invariant_marker]: scenario declared but "
            "scenario JSON unreadable — declared world cannot be verified")
    elif _declared:
        _presence = pipeline_node_presence("flowsim")
        if _presence is None:
            failures.append(
                "INCONCLUSIVE [flowsim_invariant_marker]: pipeline config "
                "unreadable — cannot confirm flowsim ran the declared scenario")
        elif _presence is False:
            failures.append(
                "world integrity: scenario declared but pipeline has no flowsim "
                "node — declared world never ran")
        elif not invariant_match:
            failures.append(
                "INCONCLUSIVE [flowsim_invariant_marker]: [INV] summary marker "
                "missing from launcher log — flowsim may not have run, init may "
                "have been refused, start may have failed, or the log was lost; "
                "world integrity is unverified")
        elif invariant_match.re.groups < 4 or invariant_match.group(2) is None:
            failures.append(
                "INCONCLUSIVE [flowsim_invariant_marker]: [INV] summary marker "
                "carries no scenario binding (scenario=/actors=/roads=) — "
                "cannot prove the declared scenario is the world that ran")
        else:
            _exp_name = scenario.get("name") if isinstance(scenario.get("name"), str) else scenario_name
            _exp_actors = len(scenario.get("actors") or [])
            if _exp_name and invariant_match.group(2) != _exp_name:
                failures.append(
                    f"world integrity: flowsim ran scenario "
                    f"'{invariant_match.group(2)}' but '{_exp_name}' was declared "
                    f"— wrong world")
            if int(invariant_match.group(3)) != _exp_actors:
                failures.append(
                    f"world integrity: flowsim loaded {invariant_match.group(3)} "
                    f"declared actor(s), scenario declares {_exp_actors}")
            _rn = scenario.get("road_network")
            _declares_road = bool(
                (isinstance(_rn, dict) and (_rn.get("edges") or _rn.get("nodes")))
                or scenario.get("map_file") or scenario.get("map_id"))
            if _declares_road and int(invariant_match.group(4)) == 0:
                failures.append(
                    "world integrity: scenario declares a road network but "
                    "flowsim marker reports roads=0 — empty world")
            # ⑩ R4: dump 写失败进场景判定（旧口径 /dev/full rc=0 正常
            # marker，确定性证据丢了没人判）。
            if invariant_match.group(10) is not None and \
                    int(invariant_match.group(10)) == 1:
                failures.append(
                    "deterministic dump write failed during the run "
                    "(marker dump_failed=1) — determinism evidence lost")
            # ⑩ R5: 声明了 dump 却一行没写（execute 未真正推进）——
            # 旧口径只查 failed，rows=0 照常过判定。plant gate 有
            # rows 下限，场景侧同口径要求 rows>0。
            if invariant_match.group(9) is not None and \
                    int(invariant_match.group(9)) == 1 and \
                    invariant_match.group(11) is not None and \
                    int(invariant_match.group(11)) == 0:
                failures.append(
                    "deterministic dump declared but wrote 0 rows "
                    "(marker dump_declared=1 dump_rows=0) — "
                    "determinism evidence is empty")
            # ⑩ R4: 声明 fault 必须证明发生。marker 绑 source/段数/
            # 本进程丢弃计数；跨进程（multi sensor 独立进程）发生证据
            # 用样本 topic 累计 pub 在触发窗口内停滞——topic 拼错或
            # multi 未生效时 pub 照常增长，判 FAIL 不再静默 PASS。
            _fault_spec = scenario.get("fault_injection")
            if isinstance(_fault_spec, str) and _fault_spec.strip():
                _rules, _ferr = parse_fault_spec(_fault_spec)
                if invariant_match.group(5) is None:
                    failures.append(
                        "INCONCLUSIVE [fault occurrence]: scenario declares "
                        "fault_injection but [INV] marker carries no "
                        "fault_declared/fault_source binding — occurrence "
                        "unverified")
                elif invariant_match.group(7) != "scenario":
                    failures.append(
                        "INCONCLUSIVE [fault occurrence]: declared fault "
                        f"was not the applied one (fault_source="
                        f"{invariant_match.group(7)}) — env override ran "
                        "instead of the declared fault")
                elif int(invariant_match.group(5)) != len(_rules) or \
                        int(invariant_match.group(6)) != len(_rules):
                    failures.append(
                        "fault occurrence: marker fault_declared="
                        f"{invariant_match.group(5)} fault_applied="
                        f"{invariant_match.group(6)} but scenario declares "
                        f"{len(_rules)} rule(s)")
                else:
                    # ⑩ R5: 逐规则发生证明，三证据分工——
                    # (a) per-rule dropped>0：本进程确有该 topic 发布被
                    #     丢，沉默 topic 的规则 dropped=0 冒充不了；
                    # (b) pub 尾窗停滞 + 触发前基线增长：跨进程
                    #     （multi）证据。旧口径只查窗口内不增长，声明
                    #     一个本来就沉默的 topic 即可假过（两席亲跑）；
                    # (c) 尾窗 pub 增长 → FAIL，即使 dropped>0（双写者
                    #     另一进程照常发布正是要抓的形态，旧单规则
                    #     dropped 捷径绕过 pub 对账）。
                    # 窗口自适应：尾窗起点 after+min(2s, duration/2)
                    # （永久 2s），终点 duration 末端/末样本；1s 短时
                    # fault 尾窗 [after+0.5, after+1] 不再恒空。
                    _by_rule = None
                    if invariant_match.group(12) is not None:
                        _by_rule = [int(x) for x in
                                    invariant_match.group(12).split(",")]
                        if sum(_by_rule) != int(invariant_match.group(8)):
                            # ⑩ R6: 总和与 fault_dropped 对账——
                            # by_rule=5,5 而总数 0 时沉默 topic 靠
                            # 伪造归因假过（架构席亲跑）。
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: marker "
                                "fault_dropped_by_rule sums to "
                                f"{sum(_by_rule)} but fault_dropped="
                                f"{invariant_match.group(8)} — per-rule "
                                "attribution contradicts the total")
                            _by_rule = None
                        elif len(_by_rule) != len(_rules):
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: marker "
                                "fault_dropped_by_rule has "
                                f"{len(_by_rule)} entries but scenario "
                                f"declares {len(_rules)} rule(s) — "
                                "per-rule attribution unverified")
                            _by_rule = None
                    # ⑩ R16: 时间身份上界/尺度对账——定义域
                    # 上界取声明运行时长 + 2s 收尾余量。t_demo
                    # 是已历秒数、绝对域直接判；timestamp 原点
                    # 未知，先与样本集时间轴对账：全集原点本身
                    # 超出定义域（均匀 unix/单调轴）时按相对
                    # 轴长判，不因原点大误杀真实 monitor 路径；
                    # 原点在域内（elapsed 轴）时混入 unix 量级
                    # 样本相对值即其本身，越界判损坏。反向混排
                    # （unix 轴混入 elapsed 样本）原点被拉回
                    # 域内、unix 样本整批越界，同样显形。无
                    # 声明时长时绝对帽 86400 之外再查轴断裂：
                    # 主轴首个 >30s 空洞之后的证据与样本集
                    # 脱节，不靠绝对帽放行 t=999。
                    # ⑩ R17: 相对化须覆盖全部消费面——R16
                    # 只把 _tm_rel 喂越界判定，_pubs 仍存
                    # 原始值，offset 轴尾窗增长整段落到
                    # fault 窗外、dropped>0 判发生成立（双
                    # 写者形态换原点），stall+baseline 路径
                    # 恒死（两席亲跑）。生产路径 score() 在
                    # t_demo 回填前跑，monitor 样本正是
                    # timestamp-only offset 轴。现 _pubs 存
                    # 相对值，基线/尾窗/段扫描与越界判定
                    # 同用相对轴。原点口径钉死：样本集最早
                    # 样本（全来源，含非证据样本）即 demo
                    # 起点锚，与 main 首帧 t_demo 归一化同
                    # 口径；含 t_demo 来源使混合轴原点被拉
                    # 回域内、timestamp 证据整批越界
                    # INCONCLUSIVE，不跨帧对齐冒充。
                    # ⑩ R18: 原点=最早样本仍是假锚——fault
                    # 计时起点是 flowsim 提交点，monitor 首
                    # 帧滞后无界（CI 冷启动可 >15s），首帧
                    # 滞后 3s 时尾窗增长整段平移到触发前、
                    # dropped>0 照常判发生成立，elapsed 对照
                    # 同数据判 FAIL（架构席亲跑）。相对化锚
                    # 改绑 fault epoch：marker 带提交点同刻
                    # 捕获的 realtime/monotonic 墙钟秒
                    # （fault_start_unix_s/mono_s，monitor
                    # timestamp 是 unix 秒、单调源同理），
                    # offset 轴按锚相对化，首帧滞后只让证据
                    # 起点后移、不再平移窗口。锚缺失或与样
                    # 本轴尺度矛盾（无候选能把样本落进运行
                    # 域、或轴内混入异尺度身份）整条
                    # INCONCLUSIVE，不退回首样本原点冒充。
                    # 非 offset 轴（elapsed/t_demo 已历秒数）
                    # 无锚匹配时保持绝对域；锚与轴尺度匹配
                    # 时（平移 elapsed 轴）同样按锚相对化。
                    _run_domain, _domain_declared = \
                        _fault_runtime_domain_s(
                            scenario, criteria, expected_duration_s)
                    _domain_cap = (_run_domain
                                   + _FAULT_TIME_DOMAIN_MARGIN_S)
                    # ⑩ R19: 锚匹配绑轴的时钟身份——只认
                    # timestamp 来源轴。t_demo 是已历秒数
                    # 绝对域，不参与锚匹配/集群平移：旧
                    # 口径 t_demo 轴 + 小 mono 锚（uptime
                    # 15s）被选为轴锚、集群整体平移 -15，
                    # t_demo 证据不平移却拿平移后的集群
                    # 端判越界，真停滞整条 INCONCLUSIVE
                    # （架构席亲跑）。
                    _axis_pairs = [
                        (_v, _src) for _v, _src in
                        (_sample_time_identity_source(_s)
                         for _s in samples) if _v is not None]
                    _axis_ts_ids = [_v for _v, _src in _axis_pairs
                                    if _src == "timestamp"]
                    _axis_td_ids = [_v for _v, _src in _axis_pairs
                                    if _src == "t_demo"]
                    _axis_origin = min(_axis_ts_ids) \
                        if _axis_ts_ids else None
                    _axis_offset = bool(
                        _axis_origin is not None
                        and _axis_origin > _domain_cap)
                    # ⑩ R18: 锚候选（unix/mono 双墙钟）按尺度
                    # 匹配选一：候选须把至少一个样本落进运行
                    # 域 [-cap, cap]（锚前样本是 monitor 先于
                    # 提交点启动的预启动帧，定位仍按锚），且
                    # 轴内不得混入异尺度身份（相对值超出
                    # ±86400 量级是另一时钟尺度，如 unix 轴
                    # 混入 elapsed 身份）。offset 轴无
                    # 匹配锚即锚缺失/矛盾，整条 INCONCLUSIVE。
                    # ⑩ R19: 「能把样本落进运行域」只是量级
                    # 相容，不是同一时钟的证据——elapsed
                    # timestamp 轴（原点 0）会被真实 marker
                    # 的小 mono 锚（开机不久 uptime 1/5/15s）
                    # 误匹配整体平移，尾窗增长落到触发前
                    # 判发生成立、真停滞反被误杀（架构席
                    # 亲跑，双向都错）。非 offset 轴上锚
                    # 必须不晚于首样本（锚在轴原点之后与
                    # elapsed 轴不可区分，不选锚、保持
                    # elapsed 绝对域）；mono 小轴 epoch=5
                    # 首样本 8、小偏移 epoch=0.5 首样本 3.5
                    # 锚在原点之前，照常相对化。
                    _anchor_candidates = []
                    for _ag in (13, 14):
                        _raw_anchor = invariant_match.group(_ag)
                        if _raw_anchor is None:
                            continue
                        try:
                            _anchor_val = float(_raw_anchor)
                        except ValueError:
                            continue
                        if math.isfinite(_anchor_val) and \
                                _anchor_val > 0:
                            _anchor_candidates.append(_anchor_val)
                    _axis_anchor = None
                    if _axis_ts_ids and _anchor_candidates:
                        _best_anchor = None
                        for _cand in _anchor_candidates:
                            if not _axis_offset and \
                                    _cand > _axis_origin:
                                # R19: 非 offset 轴锚晚于首
                                # 样本即与 elapsed 轴同量级
                                # 歧义（小 mono 锚误匹配），
                                # 不选锚平移证据。
                                continue
                            _rels = [_v - _cand
                                     for _v in _axis_ts_ids]
                            if any(_x < -86400.0 or
                                   _x > 86400.0 + _domain_cap
                                   for _x in _rels):
                                continue
                            _in_domain = sum(
                                1 for _x in _rels
                                if -_domain_cap <= _x
                                <= _domain_cap)
                            if not _in_domain:
                                continue
                            _score = (_in_domain,
                                      -abs(_axis_origin - _cand))
                            if _best_anchor is None or \
                                    _score > _best_anchor[0]:
                                _best_anchor = (_score, _cand)
                        if _best_anchor is not None:
                            _axis_anchor = _best_anchor[1]
                    _anchor_bad = bool(_axis_offset
                                       and _axis_anchor is None)
                    _axis_cluster_end = None
                    if not _domain_declared and _axis_pairs:
                        # R19: 集群只认 timestamp 轴（锚相对
                        # 化同口径）；纯 t_demo 轴认绝对域
                        # 集群、不被小 mono 锚平移。混合
                        # 来源时 t_demo 证据仍与 timestamp
                        # 集群端对账（远期 t_demo 搬移不
                        # 因来源不同放行，R16 口径不变）。
                        _cluster_ids = _axis_ts_ids or _axis_td_ids
                        _axis_rel = sorted(
                            _v - _axis_anchor
                            if _axis_anchor is not None else _v
                            for _v in _cluster_ids)
                        # 锚前预启动帧不定义主轴起点（R18）：
                        # 集群从锚前余量内的首样本起算，远期
                        # 脱节样本仍被 >30s 空洞断裂拦下。
                        _axis_rel = [
                            _x for _x in _axis_rel
                            if _x >= -_FAULT_TIME_DOMAIN_MARGIN_S]
                        if _axis_rel:
                            _axis_cluster_end = _axis_rel[0]
                            for _prev_t, _cur_t in zip(
                                    _axis_rel, _axis_rel[1:]):
                                if _cur_t - _prev_t > \
                                        _FAULT_AXIS_GAP_S:
                                    break
                                _axis_cluster_end = _cur_t
                    for _ri, _r in enumerate(_rules):
                        if _anchor_bad:
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: "
                                "sample time axis is offset "
                                "(unix/monotonic scale) but the "
                                "[INV] marker carries no fault "
                                "epoch anchor matching the axis "
                                "(fault_start_unix_s/"
                                "fault_start_mono_s missing or "
                                "contradicting the sample axis) — "
                                "evidence cannot be localized to "
                                "the fault window, and the first "
                                "sample is not the fault epoch "
                                "(monitor first-frame lag is "
                                "unbounded)")
                            break
                        _after = _r["after_ms"] / 1000.0
                        _dur_s = _r["duration_ms"] / 1000.0
                        _dropped_rule = None
                        if _by_rule is not None:
                            _dropped_rule = _by_rule[_ri]
                        elif len(_rules) == 1:
                            _dropped_rule = int(invariant_match.group(8))
                        _pubs: list[tuple[float, float]] = []
                        _pub_bad = False
                        for _s in samples:
                            _tm, _tm_src = \
                                _sample_time_identity_source(_s)
                            # ⑩ R16: 上界/尺度——相对轴长超
                            # 定义域（或无声明时脱离主轴
                            # 断裂点）即损坏身份，与负值同
                            # 口径整条 INCONCLUSIVE，不让
                            # 远期搬移把尾窗增长证据落到
                            # fault 窗外删掉。
                            _tm_rel = _tm
                            if _tm is not None and \
                                    _tm_src == "timestamp" and \
                                    _axis_anchor is not None:
                                # ⑩ R18: 按 fault epoch 锚相对
                                # 化，不按首样本原点——首帧滞
                                # 后不再平移证据窗口。
                                _tm_rel = _tm - _axis_anchor
                            _tm_bad = _tm is None or \
                                _tm_rel > _domain_cap or \
                                _tm_rel < -86400.0 or \
                                (_axis_cluster_end is not None
                                 and _tm_rel > _axis_cluster_end
                                 + _FAULT_TIME_DOMAIN_MARGIN_S)
                            _topics = (_s.get("metrics", {})
                                       .get("topics", [])
                                       if isinstance(_s, dict) else [])
                            for _tp in _topics or []:
                                if isinstance(_tp, dict) and \
                                        _tp.get("name") == _r["topic"]:
                                    # ⑩ R13: pub 是累计计数，负值/
                                    # 非有限/非数值是损坏数据——
                                    # 旧口径下降到 -80 再回到 +2
                                    # 记合格增长 82、pub=inf 同样
                                    # 抬高豁免上限判发生成立（可
                                    # 靠性席亲跑）。损坏证据整条
                                    # 规则 INCONCLUSIVE，不给额度、
                                    # 不靠 dropped 捷径假过。
                                    # ⑩ R14: 域再收两格——小数/
                                    # 超 2^53 巨值同样是损坏计数
                                    # （2.5 基线、80.5 合格增长、
                                    # 1e308 旧口径全判发生成立，
                                    # 可靠性席亲跑），pub 须有限
                                    # 非负整数且在精确整数域内；
                                    # 样本时间身份损坏（t_demo/
                                    # timestamp 非有限/非数值/
                                    # bool/皆缺席/负值，R15 符号
                                    # 维；超运行时长定义域/异尺
                                    # 度混排，R16 上界维）同口径，
                                    # 不回退搬移样本删证据。
                                    _raw_pub = _tp.get("pub", 0)
                                    # ⑩ R15: 上界查强转前原值——
                                    # int 型 2^53+1 经 float 强转
                                    # 舍入成 2^53，强转后再查
                                    # >2^53 永远查不到，精确整数
                                    # 域边界差一格（架构席亲跑）。
                                    _pub_over = \
                                        isinstance(_raw_pub, int) and \
                                        not isinstance(_raw_pub, bool) \
                                        and _raw_pub > 2 ** 53
                                    _pub_val = _finite_number(_raw_pub)
                                    if _pub_over or \
                                            _pub_val is None or \
                                            _pub_val < 0 or \
                                            _pub_val > 2 ** 53 or \
                                            not _pub_val.is_integer() or \
                                            _tm_bad:
                                        _pub_bad = True
                                        continue
                                    # ⑩ R17/R18: 存相对值——
                                    # offset 轴证据定位与越界
                                    # 判定同用锚相对轴（见上
                                    # fault epoch 口径），原始
                                    # 值进 _pubs 会让基线/尾窗/
                                    # 段扫描整段落到 fault 窗
                                    # 外删证据。
                                    _pubs.append((_tm_rel, _pub_val))
                        _pubs.sort()
                        if _pub_bad:
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: topic "
                                f"{_r['topic']} pub samples contain "
                                "corrupt cumulative counts (negative/"
                                "non-finite/non-numeric/fractional/"
                                "beyond exact-integer domain) or "
                                "corrupt sample time identity "
                                "(t_demo/timestamp non-finite/"
                                "non-numeric/bool/absent/negative/"
                                "beyond the declared runtime domain "
                                "or off the sample time axis) — "
                                "occurrence evidence is corrupt and "
                                "cannot prove the declared fault")
                            continue
                        if _axis_anchor is not None and _pubs and \
                                _pubs[-1][0] < 0:
                            # ⑩ R18: 证据整批在 fault epoch
                            # 锚前——锚与样本轴矛盾（锚晚于
                            # 全部证据），尾窗增长无从定位，
                            # 不靠 dropped 捷径假过。锚前个
                            # 别预启动帧不触发此门。
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: "
                                f"topic {_r['topic']} pub evidence "
                                "lies entirely before the fault "
                                "epoch anchor — anchor contradicts "
                                "the sample axis, occurrence "
                                "unverified")
                            continue
                        # 尾窗端点：起点样本取 <= 尾窗起点之末样本
                        # （不早于触发前 0.26s，防触发前增长误判），
                        # 终点取 <= fault 末端之末样本（永久取末样本）。
                        _tail_start = _after + (min(2.0, _dur_s / 2.0)
                                                if _dur_s > 0 else 2.0)
                        _tail_end = (_after + _dur_s if _dur_s > 0
                                     else (_pubs[-1][0] if _pubs else 0.0))
                        # 基线临近性（⑩ R6+R7）：证明死于 fault 须
                        # 触发前紧邻仍在发布。R6 只绑增长区间终点
                        # （触发前 2.5s 内），两席亲跑三残口：
                        # (a) 沉默 2s 仍过（2.5s 固定窗与 cadence
                        #     无关）；(b) 稀疏采样 t=0->7.9 的旧增长
                        #     区间起点无界冒充临近；(c) pub 计数重置
                        #     （发布者重启换代）后停滞证据跨计数域。
                        # R7 判据：增长区间两端都在触发前 2.5s 窗内、
                        # 终点在自适应窗 max(1.5s, 2×中位采样间隔)
                        # （封顶 2.5s）内、增长后到末个触发前样本的
                        # 平坦沉默 < max(1s, 2×中位间隔)；单区间微
                        # 增长 +1 不算基线（须单区间 ≥2 或 ≥2 个
                        # 增长区间，低频 topic 靠后者）；基线区间
                        # 起点之前最后一次 pub 下降（重置）之后才
                        # 计数，尾窗内重置使停滞证据失效（per-rule
                        # dropped 证据不受影响，仍可独立成立）。
                        _pre = [(t, pub) for t, pub in _pubs
                                if t <= _after]
                        # ⑩ R8: cadence 只取触发前样本——触发后采样
                        # 变稀会回溯放宽基线容忍（架构席登记）。
                        # ⑩ R9: cadence 只取基线窗（触发前 2.5s）内
                        # 结束的间隔——稀疏历史样本拉高全程中位间隔
                        # 同样回溯放宽 flat/覆盖容忍（可靠性席亲跑：
                        # 历史 2s 间隔 + 触发前密集采样，沉默 1.25s
                        # 仍判基线成立）。
                        # ⑩ R10: 间隔两端都须落在基线窗内——只绑
                        # 终点时跨窗长间隔全长计入：双峰形态
                        # (3.6,4.6,5.6,6.6,6.75,7.0 触发 8s) 两个
                        # 1s 间隔终点在窗内把中位拉到 1.0，触发前
                        # 已沉默 1.25s 仍判基线成立；跨窗 7.9s
                        # 间隔同理把 flat_max 拉到 15.8s（两席亲
                        # 跑）。起点下界与增长区间两端绑窗同口径
                        # （>= 触发-2.5）。不再退回全程间隔：无窗
                        # 内间隔即无两端在窗内的增长区间，基线本
                        # 就不成立，退回只会把稀疏历史请回来。
                        _diffs = sorted(
                            _pre[_j][0] - _pre[_j - 1][0]
                            for _j in range(1, len(_pre))
                            if _pre[_j][0] > _pre[_j - 1][0]
                            and _pre[_j - 1][0] >= _after - 2.5)
                        # ⑩ R13: cadence 取下中位数——上中位数
                        # 可被待判区间之后的单个采样空洞抬高：
                        # 间隔集 [0.1, 1.4] 上中位 1.4 把
                        # flat_max 抬到 2.8，陈旧 +80 区间变
                        # 合格；多一个 flat 样本间隔集变
                        # [0.1, 0.5, 0.9] 反而判 FAIL，证据更
                        # 少结论更强、单调性破了（可靠性席
                        # F/G 对照亲跑）。下中位使单个空洞抬
                        # 不动容忍，真稀疏 cadence（多数间隔
                        # 都大）仍自适应放宽。
                        _med = (_diffs[(len(_diffs) - 1) // 2]
                                if _diffs else 1.0)
                        _end_win = min(2.5, max(1.5, 2.0 * _med))
                        _flat_max = max(1.0, 2.0 * _med)
                        _last_reset = max(
                            (_pubs[_j][0] for _j in range(1, len(_pubs))
                             if _pubs[_j][1] < _pubs[_j - 1][1]
                             and _pubs[_j][0] <= _tail_end + 1e-9),
                            default=float("-inf"))
                        _qual = []
                        for _j in range(1, len(_pre)):
                            _t0, _p0 = _pre[_j - 1]
                            _t1, _p1 = _pre[_j]
                            if _p1 <= _p0 or _t1 <= _t0:
                                # 零时长区间（同时间戳重复条目
                                # 0->50 瞬时跳变）不是发布基线。
                                continue
                            if _t0 < _after - 2.5 or \
                                    _t1 < _after - _end_win or \
                                    _t0 < _last_reset:
                                continue
                            # 增长后平坦到触发：沉默 >= _flat_max 的
                            # 不算紧邻基线。⑩ R8: 对所有区间判定
                            # ——旧口径只查终点 pub 等于末样本的
                            # 区间，渐进增长的更早区间全跳过 flat
                            # 检查。⑩ R9: flat 量到触发点而非末个
                            # 触发前样本——旧口径 flat（增长止于
                            # 6.75s、flat 样本到 7.0s 记 0.25s）与
                            # 覆盖容忍（末样本到触发 1.0s）首尾
                            # 相接，沉默 1.25s > flat_max 1.0s 仍
                            # 判基线成立（可靠性席亲跑）。两容忍
                            # 共用 flat_max 预算，不再叠加；真临近
                            # 增长的最近区间 flat 时长小，不误杀。
                            if _after - _t1 >= _flat_max:
                                continue
                            # ⑩ R13: 合格区间须绑时长——只绑两
                            # 端位置时 2.3s 长区间整段 +80 全额
                            # 给额度，增长可能全在区间开头爆发
                            # 完再沉默，端点在窗内不等于临近
                            # 发布；同一时间线加密采样就 FAIL、
                            # 抽掉中间样本就 PASS（两席 E/E2
                            # 亲跑）。时长上界取 flat_max 与
                            # cadence 同源：真稀疏采样间隔大、
                            # flat_max 随之放宽，不误杀。
                            if _t1 - _t0 > _flat_max:
                                continue
                            _qual.append(_p1 - _p0)
                        # 触发点样本覆盖：末个触发前样本距触发
                        # > max(1s, 2×cadence) 时触发前状态无
                        # 样本证明（增长止于 6.5s、6.5->8.1s
                        # 空洞、触发 8s 旧口径照判发生，架构席
                        # 登记），基线不成立。
                        _baseline = bool(
                            _pre
                            and _after - _pre[-1][0]
                            <= max(1.0, 2.0 * _med)
                            and (any(_g >= 2 for _g in _qual)
                                 or len(_qual) >= 2))
                        _a_cand = [(t, pub) for t, pub in _pubs
                                   if _after - 0.26 <= t <= _tail_start]
                        _b_cand = [(t, pub) for t, pub in _pubs
                                   if t <= _tail_end + 1e-9]
                        _span_need = (min(1.0, _dur_s / 2.0)
                                      if _dur_s > 0 else 1.0)
                        _win_ok = bool(_a_cand and _b_cand
                                       and _b_cand[-1][0] > _a_cand[-1][0]
                                       and _b_cand[-1][0] - _a_cand[-1][0]
                                       >= _span_need
                                       and (_dur_s <= 0 or _b_cand[-1][0]
                                            >= _tail_end
                                            - max(0.51, _dur_s / 2.0)))
                        # ⑩ R8: 尾窗增长查单调段，不只比端点。
                        # pub 尾窗内重置（100->0）后重涨到 90 时
                        # 端点 90<100 不报增长、重置失效只作用于
                        # 基线侧，dropped>0 时 topic 明明在 fault
                        # 窗口内发布 90 条却判发生成立（可靠性席
                        # 亲跑）。任一单调段内增长即仍在发布；
                        # 重置后停在 0 的对照段增长为 0，不误杀。
                        # ⑩ R9: 下降样本值本身计入段增长——重置
                        # 在采样间隔内完成且已重涨时（100->50 后
                        # 停滞）下降证明计数换代，新值 50 即重置
                        # 后已发布数，旧口径把下降样本当新段起点
                        # 记增长 0（可靠性席亲跑）。段起点按 0 计，
                        # 重置后停在 0 的对照增长仍为 0。
                        # 同族：重置+重涨全程落在宽限窗内（触发后
                        # 2s 内重置 0、尾窗起点前已重涨 90 后停滞）
                        # 段扫描起点在尾窗起点同样吞掉——宽限容忍
                        # 普通增长在途排空，不容忍换代重涨，触发
                        # 后下降样本到尾窗起点的峰值计入段增长。
                        # ⑩ R10: 下降样本恰落触发点或触发前紧邻
                        # （整秒触发 + 1Hz 采样下是常态形态）同样
                        # 是换代——旧口径宽限扫描只认触发后下降，
                        # 7s pub=70、8s pub=0、9s pub=90 后停滞
                        # 与 9s 重置同为触发后新一代发布 90 条，
                        # 却整段逃逸（架构席亲跑）。判据改按触发
                        # 后增长：触发前最后一次变化若是下降（其
                        # 后到触发点无增长，含等值样本），新一代
                        # 在触发点的值 v 为基数，宽限窗峰值超过
                        # v 的部分即触发后换代重涨；峰值恰为 v
                        # （下降已重涨部分发生在触发前）不误杀。
                        # ⑩ R11: 下降后触发前微增长不能洗白换代
                        # ——7.9s pub=0、7.95s pub=1、9s pub=90
                        # 与无微增长形态同为新一代在 fault 窗口
                        # 发布约 90 条，旧口径 all(等值) 一破即
                        # 整段跳过换代检查（可靠性席亲跑，+2
                        # 同族）。豁免只给已确立写者：下降至少
                        # 在触发前 1s、下降后增长区间本身合格
                        # 基线（单区间 >=2 或 >=2 个区间，窗口/
                        # flat/覆盖同基线口径），且宽限增长不
                        # 超过豁免上限——低频确立后宽限爆发同样
                        # 不豁免。未确立时宽限增长整段计，触发
                        # 前微增长不抵扣；宽限零增长（微增长后
                        # 触发即停）不误杀。
                        # ⑩ R12: 豁免上限只认合格区间增长之和，
                        # 不认下降后总重涨量——旧口径不合格大
                        # 增长（增长后沉默 >= flat_max、零时长
                        # 跳变、区间起点在基线窗外）也能抬高
                        # 上限，小合格区间确立写者后宽限爆发
                        # 80 被整段豁免（两席亲跑）。确立证据
                        # 与豁免额度同源：只有证明了临近发布
                        # 的区间才给额度。
                        # ⑩ R20: 增长判定整体独立于 _win_ok
                        # ——R19 只把尾窗内段扫描独立出来，
                        # _a_cand 端点增长与宽限重置/确立
                        # 写者段扫描仍只在 _win_ok 时计算：
                        # 短证据形态（9.99s pub=90 ->
                        # 10.4s pub=130 -> 10.6s 平坦）跨度
                        # <1s 或 coverage 不足时同一增长被
                        # span/coverage 门整段删掉、dropped>0
                        # 判发生成立，多一个平坦样本反而
                        # FAIL，少一个样本结论变强（架构席
                        # 亲跑，有限/永久/unix 三轴同逃，
                        # 宽限重置重涨短证据同族）。_win_ok
                        # 只管停滞证明（stall+baseline）；
                        # 增长证据短跨度同样 FAIL，确立写者
                        # 豁免口径不变。
                        _seg_best = (0.0, 0.0, 0.0)
                        if _a_cand and _b_cand:
                            _a_idx = max(
                                _j for _j, (_t, _p) in enumerate(_pubs)
                                if _after - 0.26 <= _t <= _tail_start)
                            _b_idx = max(
                                _j for _j, (_t, _p) in enumerate(_pubs)
                                if _t <= _tail_end + 1e-9)
                            _seg_start = _pubs[_a_idx][1]
                            _seg_best = (0.0, _seg_start, _seg_start)
                            for _j in range(1, _a_idx + 1):
                                if _pubs[_j][0] > _after and \
                                        _pubs[_j][1] < _pubs[_j - 1][1]:
                                    _grace_peak = max(
                                        _p for _t, _p in
                                        _pubs[_j:_a_idx + 1])
                                    if _grace_peak > _seg_best[0]:
                                        _seg_best = (_grace_peak, 0.0,
                                                     _grace_peak)
                            _pre_idx = max(
                                (_j for _j, (_t, _p) in
                                 enumerate(_pubs) if _t <= _after),
                                default=-1)
                            if 1 <= _pre_idx < _a_idx:
                                _decl = max(
                                    (_j for _j in range(1, _pre_idx + 1)
                                     if _pubs[_j][1]
                                     < _pubs[_j - 1][1]),
                                    default=-1)
                                if _decl >= 1:
                                    _pre_value = _pubs[_pre_idx][1]
                                    _peak = max(
                                        _p for _t, _p in
                                        _pubs[_pre_idx + 1:_a_idx + 1])
                                    _grace_growth = max(
                                        0.0, _peak - _pre_value)
                                    _decl_qual = []
                                    for _j in range(_decl + 1,
                                                    _pre_idx + 1):
                                        _t0, _p0 = _pubs[_j - 1]
                                        _t1, _p1 = _pubs[_j]
                                        if _p1 <= _p0 or _t1 <= _t0:
                                            continue
                                        if _t0 < _after - 2.5 or \
                                                _t1 < _after - _end_win:
                                            continue
                                        if _after - _t1 >= _flat_max:
                                            continue
                                        # ⑩ R13: 与基线 _qual 同
                                        # 口径绑时长（同一身份定
                                        # 义两处共用，避免分叉）。
                                        if _t1 - _t0 > _flat_max:
                                            continue
                                        _decl_qual.append(_p1 - _p0)
                                    _established = bool(
                                        _pubs[_decl][0]
                                        <= _after - 1.0 + 1e-9
                                        and _after - _pubs[_pre_idx][0]
                                        <= max(1.0, 2.0 * _med)
                                        and (any(_g >= 2
                                                 for _g in _decl_qual)
                                             or len(_decl_qual) >= 2))
                                    if _established:
                                        # 上限 = 合格区间增长之和
                                        # （下降后无再下降，合格
                                        # 区间互不重叠，和不超过
                                        # 总重涨量）。
                                        _excess = (_grace_growth
                                                   - sum(_decl_qual))
                                        if _excess > _seg_best[0]:
                                            _seg_best = (
                                                _excess,
                                                _peak - _excess, _peak)
                                    elif _grace_growth > _seg_best[0]:
                                        _seg_best = (_grace_growth,
                                                     _pre_value, _peak)
                            for _j in range(_a_idx + 1, _b_idx + 1):
                                if _pubs[_j][1] < _pubs[_j - 1][1]:
                                    _seg_start = 0.0
                                _seg_g = _pubs[_j][1] - _seg_start
                                if _seg_g > _seg_best[0]:
                                    _seg_best = (_seg_g, _seg_start,
                                                 _pubs[_j][1])
                        # ⑩ R19: 首帧落在尾窗内时段扫描照常
                        # 判增长——_win_ok 要求尾窗起点前有
                        # 样本（_a_cand 非空），首帧滞后超过
                        # 尾窗起点（永久 fault 触发 8s、尾窗
                        # 起点 10s、首帧 11s/15s，CI 冷启动
                        # 可 >15s）时尾窗内 pub 持续增长整段
                        # 不扫，dropped>0 判发生成立，正是
                        # R5 双写者形态换了首帧位置（可靠性
                        # 席亲跑，有限 fault 同逃）。尾窗内
                        # 单调段增长不依赖 _win_ok 的覆盖/
                        # 跨度要求：增长区间整段在宽限之后，
                        # 即 fault 窗口内仍在发布。平坦形态
                        # 不变（dropped>0 成立、dropped=0 无
                        # 基线 INCONCLUSIVE，不误杀）。尾窗
                        # 起点恰有样本时以其为段起点（增长
                        # 区间自宽限末端起，同样无歧义）。
                        # ⑩ R20: seed 认 _a_cand[-1] 不只恰
                        # 在 tail_start——差 0.01s（9.99s
                        # 样本）旧口径换结论，与端点增长同
                        # 口径。
                        _tail_pubs = [(t, pub) for t, pub in _pubs
                                      if _tail_start < t
                                      <= _tail_end + 1e-9]
                        _tail_seg_best = (0.0, 0.0, 0.0)
                        if _tail_pubs:
                            _tail_seed = _tail_pubs[0][1]
                            if _a_cand:
                                _tail_seed = _a_cand[-1][1]
                                _tail_scan = _tail_pubs
                            else:
                                _tail_scan = _tail_pubs[1:]
                            _tail_seg_start = _tail_seed
                            _tail_prev = _tail_seed
                            for _t, _p in _tail_scan:
                                if _p < _tail_prev:
                                    _tail_seg_start = 0.0
                                _tail_g = _p - _tail_seg_start
                                if _tail_g > _tail_seg_best[0]:
                                    _tail_seg_best = (
                                        _tail_g, _tail_seg_start, _p)
                                _tail_prev = _p
                            if _tail_seg_best[0] > _seg_best[0]:
                                _seg_best = _tail_seg_best
                        _tail_flat = bool(
                            len(_tail_pubs) >= 2
                            and _tail_seg_best[0] == 0)
                        _growth = bool(
                            (_a_cand and _b_cand
                             and _b_cand[-1][1] > _a_cand[-1][1])
                            or _seg_best[0] > 0
                            or _tail_seg_best[0] > 0)
                        _stall = _win_ok and not _growth
                        if _growth:
                            _growth_from = (_a_cand[-1][1]
                                            if _a_cand
                                            else _tail_pubs[0][1])
                            failures.append(
                                "fault occurrence: topic "
                                f"{_r['topic']} kept publishing in the "
                                f"fault window (pub {_growth_from:.0f} "
                                f"-> {_b_cand[-1][1]:.0f}, max in-window "
                                f"segment {_seg_best[1]:.0f} -> "
                                f"{_seg_best[2]:.0f}) — declared "
                                "fault did not take effect (topic typo, "
                                "multi-process rule never reached the "
                                "publisher, or a second writer kept "
                                "publishing)")
                        elif _dropped_rule:
                            pass  # per-rule dropped>0，发生成立
                        elif _stall and _baseline:
                            pass  # 基线在动 + 尾窗停滞，发生成立
                        elif _stall or (_tail_flat
                                        and not _baseline):
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: topic "
                                f"{_r['topic']} was silent in the fault "
                                "window but showed no publishing baseline "
                                "immediately before the trigger — a topic "
                                "that never published, had already gone "
                                "silent before the trigger, or whose pub "
                                "counter reset (publisher restart) across "
                                "the evidence window cannot prove the "
                                "declared fault occurred from stall alone")
                        else:
                            failures.append(
                                "INCONCLUSIVE [fault occurrence]: no "
                                f"sample evidence for topic {_r['topic']} "
                                "in the fault window — occurrence "
                                "unverified")
    if invariant_match and int(invariant_match.group(1)) > 0:
        # 可观测性：把 [INV] 明细行带进 failure（CI 日志只打 failures，
        # 明细留在 runner /tmp 时 nightly 红了无法定位，2026-12-20~01-01
        # park invariant total=3 连红 12 天即此因）。截断防刷屏。
        _inv_detail_lines = []
        _lines = log_text.splitlines()
        for _i, _ln in enumerate(_lines):
            if re.search(r"\[INV\]\s+(spatial_invariant|motion_direction|temporal_invariant)\b", _ln):
                _inv_detail_lines.append(_ln.strip())
                for _follow in _lines[_i + 1:_i + 21]:
                    if _follow.startswith("  FAIL") or _follow.startswith("  WARN"):
                        _inv_detail_lines.append(_follow.strip())
                    else:
                        break
            if len(_inv_detail_lines) >= 40:
                break
        _detail_suffix = ""
        if _inv_detail_lines:
            _detail_suffix = " | details: " + " ;; ".join(_inv_detail_lines[:40])
            if len(_detail_suffix) > 3000:
                _detail_suffix = _detail_suffix[:3000] + "...(truncated)"
        failures.append(
            f"flowsim invariant failed: total={invariant_match.group(1)} "
            f"(spatial+motion+temporal checks){_detail_suffix}"
        )
    # ⑩ R3: legacy [INVARIANT_FAILED] total>0 不被后续 summary total=0
    # 吞掉——旧失败是这趟（或拼接日志里某趟）的真实失败证据。
    _legacy_failed = [int(m.group(1)) for m in re.finditer(
        r"\[INVARIANT_FAILED\]\s*total=(\d+)", log_text)
        if int(m.group(1)) > 0]
    if _legacy_failed and not (invariant_match and
                               invariant_match.re.groups < 4):
        failures.append(
            f"flowsim invariant failed: legacy [INVARIANT_FAILED] "
            f"total={max(_legacy_failed)} present in log "
            f"(not superseded by a later summary)")

    # ── 掉头卡死检测（防回归：2026-08-03 U_TURN 触发→safety 全刹→v=0
    # 转不动→15s TIMEOUT→CRUISE→再触发 的振荡死锁）。
    # 一次 uturn timeout 可能是场景边界问题（WARN），两次以上=振荡（FAIL）。
    uturn_timeouts = len(re.findall(r"uturn timeout", log_text))
    if uturn_timeouts >= 2:
        failures.append(
            f"U-TURN oscillation: behavior hit 'uturn timeout' {uturn_timeouts} times "
            f"— u-turn cannot complete (deadlock between planner/safety), "
            f"ego likely stranded mid-turn"
        )
    elif uturn_timeouts == 1:
        warnings.append("u-turn timed out once (single occurrence — check if scenario expects a completed u-turn)")

    max_lane_index = max(range(len(series)), key=lambda i: lane_errors[i])
    max_lane_error = lane_errors[max_lane_index]
    min_road_margin_index = min(range(len(series)), key=lambda i: road_margins[i])
    min_road_margin = road_margins[min_road_margin_index]
    # road departure 检测：区分"持续偏出"与"短暂过渡"。
    # ego 从多车道进入单车道 ramp 时，横向位置需要从 ±1.6m 收敛到 0m，
    # 必然有短暂帧 |y| 超出单车道半宽（1.75m - 1.0m body = 0.75m）。
    # 单帧极值检测会把这种过渡误报为 road departure。
    # 修复：只检测以下情况为 road departure：
    #   1. 严重偏出：margin < -1.5m（ego body 超出路面 1.5m，绝非过渡）
    #   2. 持续偏出：连续 ≥10 帧（0.5s @20Hz）margin < 0
    road_departure_consecutive = 0
    road_departure_max_consecutive = 0
    cruise_road_margins = [
        road_margins[i] for i in range(len(road_margins)) if not parking_window_mask[i]
    ]
    for m in cruise_road_margins:
        if m < 0.0:
            road_departure_consecutive += 1
            if road_departure_consecutive > road_departure_max_consecutive:
                road_departure_max_consecutive = road_departure_consecutive
        else:
            road_departure_consecutive = 0
    min_cruise_road_margin = min(cruise_road_margins) if cruise_road_margins else 0.0
    if not (has_parking_goal and not has_park_out) and cruise_road_margins and (
        min_cruise_road_margin < -1.5 or road_departure_max_consecutive >= 10
    ):
        failures.append(f"road departure: ego body exceeded road edge by {-min_cruise_road_margin:.2f} m"
                        f" (consecutive={road_departure_max_consecutive} frames)")
    elif not (has_parking_goal and not has_park_out) and cruise_road_margins and min_cruise_road_margin < 0.0:
        warnings.append(f"brief road edge excursion during lane-count transition: {-min_cruise_road_margin:.2f} m"
                        f" (consecutive={road_departure_max_consecutive} frames, < 10 threshold)")
    if max_lane_error > 2.0:
        warnings.append(f"large lane-center deviation during maneuver: {max_lane_error:.2f} m")

    # ── 车道保持门禁（D2-06 判据）：权威车道级定位的越线检测 ──
    # 与上面 max_lane_error 互补：max_lane_error 是评测器按 scene 几何现推的近似量，
    # 这里盯的是 lane_match 的权威解算（esmini world_to_frenet）。两者不一致时，
    # "标线/几何来源"与"定位口径"必有其一不对——掉头后骑线（规划目标
    # target_lane_offset=-1.75 而自车停在 -3.3）那类故障正是要靠它暴露。
    # 排除：机动帧（变道/超车/掉头/泊车）、近静止帧（起步瞬间的 offset 无意义）、
    # lane_match 失效帧（ok=false / 字段缺失）。覆盖率不足只 WARN，不判 FAIL。
    lm_valid_frames = [m for m in series if m.get("lane_match_valid")]
    lm_coverage = (len(lm_valid_frames) / len(series)) if series else 0.0
    lane_keep_frames = [
        m for m in lm_valid_frames
        if not m.get("maneuver_active") and float(m.get("speed", 0.0) or 0.0) > 0.5
    ]
    lane_straddle_frames = 0        # 车身压线帧数（主判据）
    lane_center_cross_frames = 0    # 车心越线帧数（D2-06 原文判据）
    lane_keep_max_excess = 0.0
    lane_straddle_consec = 0
    lane_straddle_consec_max = 0
    lane_keep_worst_offset = 0.0
    for m in lane_keep_frames:
        half_width = float(m.get("lane_width") or 3.5) / 2.0
        offset_abs = abs(float(m.get("lane_match_offset") or 0.0))
        if offset_abs > lane_keep_worst_offset:
            lane_keep_worst_offset = offset_abs
        straddle_limit = half_width - LANE_KEEP_BODY_HALF_W_M
        if offset_abs > straddle_limit:
            lane_straddle_frames += 1
            lane_keep_max_excess = max(lane_keep_max_excess, offset_abs - straddle_limit)
            lane_straddle_consec += 1
            lane_straddle_consec_max = max(lane_straddle_consec_max, lane_straddle_consec)
        else:
            lane_straddle_consec = 0
        if offset_abs > half_width - LANE_KEEP_MARGIN_M:
            lane_center_cross_frames += 1
    lane_keep_frames_n = len(lane_keep_frames)
    lane_straddle_ratio = (lane_straddle_frames / lane_keep_frames_n) if lane_keep_frames_n else 0.0
    lane_center_cross_ratio = (lane_center_cross_frames / lane_keep_frames_n) if lane_keep_frames_n else 0.0
    if not lm_valid_frames:
        warnings.append(
            "lane-keeping gate skipped: no valid localization/lane_match samples "
            "(authoritative lane offset unavailable — cannot tell whether ego rides the line)"
        )
    elif lm_coverage < LANE_KEEP_MIN_COVERAGE:
        warnings.append(
            f"lane-keeping gate skipped: lane_match coverage {lm_coverage:.0%} "
            f"< {LANE_KEEP_MIN_COVERAGE:.0%}"
        )
    elif lane_keep_frames_n:
        _lane_keep_tail = (
            f"(of {lane_keep_frames_n} cruise frames, worst |offset| "
            f"{lane_keep_worst_offset:.2f} m, lane_width "
            f"{float(lane_keep_frames[0].get('lane_width') or 3.5):.1f} m)"
        )
        if (lane_center_cross_frames
                and (lane_center_cross_ratio >= LANE_KEEP_RATIO_FAIL
                     or lane_center_cross_frames >= LANE_KEEP_CONSEC_FAIL)):
            failures.append(
                f"lane keeping: ego lane CENTER crossed the lane line in "
                f"{lane_center_cross_frames} frames ({lane_center_cross_ratio:.0%}) "
                f"{_lane_keep_tail}"
            )
        elif lane_center_cross_frames:
            warnings.append(
                f"lane keeping: ego lane center crossed the lane line briefly in "
                f"{lane_center_cross_frames} frames {_lane_keep_tail}"
            )
        if (lane_straddle_consec_max >= LANE_KEEP_CONSEC_FAIL
                or lane_straddle_ratio >= LANE_KEEP_RATIO_FAIL):
            failures.append(
                f"lane keeping: ego body rides the lane line in {lane_straddle_frames} "
                f"frames ({lane_straddle_ratio:.0%}, max consecutive "
                f"{lane_straddle_consec_max}, max excess "
                f"{lane_keep_max_excess:.2f} m) {_lane_keep_tail}"
            )
        elif (lane_straddle_consec_max >= LANE_KEEP_CONSEC_WARN
                or lane_straddle_ratio >= LANE_KEEP_RATIO_WARN):
            warnings.append(
                f"lane keeping: ego body touches the lane line in {lane_straddle_frames} "
                f"frames ({lane_straddle_ratio:.0%}, max consecutive "
                f"{lane_straddle_consec_max}) {_lane_keep_tail}"
            )

    # ── D2-10 max_lane_offset_m gate (FR-CI-02) ──
    # Always record max_abs_llt_offset_m. Over threshold → WARN by default
    # (北极星: do not CI-block until 4×3 closeout). FAIL only when
    # criteria.enforce_max_lane_offset / --enforce-max-lane-offset is set
    # (scenario_regression --d2-10-scenes turns that on for closeout).
    # Threshold Prefer: criteria.max_lane_offset_m (suite/CLI injected) else width/2-0.1.
    _lw_for_gate = DEFAULT_LANE_WIDTH_M
    for _m in lm_valid_frames:
        try:
            _lw = float(_m.get("lane_width") or 0.0)
        except (TypeError, ValueError):
            _lw = 0.0
        if _lw > 0.0:
            _lw_for_gate = _lw
            break
    max_lane_offset_m = resolve_max_lane_offset_m(
        criteria, lane_width_m=_lw_for_gate)
    _mlo = max_lane_offset_gate(series, max_lane_offset_m)
    max_abs_llt_offset_m = float(_mlo["max_abs_llt_offset_m"])
    _enforce_mlo = bool((criteria or {}).get("enforce_max_lane_offset"))
    if _mlo["verdict"] == "fail":
        _mlo_msg = (
            f"max lane offset: max |llt_offset| {max_abs_llt_offset_m:.3f} m "
            f"> max_lane_offset_m {max_lane_offset_m:.3f} m "
            f"(over {_mlo['frames_counted']} valid lane_match frames)"
        )
        if _enforce_mlo:
            failures.append(_mlo_msg)
        else:
            warnings.append(
                _mlo_msg + " [WARN only; pass --enforce-max-lane-offset to FAIL]"
            )
    elif _mlo["verdict"] == "skip":
        warnings.append(
            "max_lane_offset_m gate skipped: no valid lane_match frames "
            "(invalid match ≠ out-of-lane; other gates still apply)"
        )

    # ── 横向目标跳变门禁（2026-10-22 超车摇摆故障的直接判据）──
    # 判据本体在 lateral_target_chatter()（纯函数，long_run_lane_keep 复用同一份，
    # 仓库铁律：同一判据不得有第二份实现）。这里只做 verdict → 门禁结果映射。
    tb = lateral_target_chatter(series)
    if tb["verdict"] in ("fail", "warn"):
        _tb_tail = (
            f"({tb['jumps']} target jumps > 0.5×lane_width over {tb['span_s']:.1f}s "
            f"= {tb['rate']:.2f}/s, median jump {tb['amp_median']:.2f} m, of "
            f"{tb['frames']} cruise frames)"
        )
        if tb["verdict"] == "fail":
            failures.append(
                f"lateral target chatter: planning target_lane_offset keeps "
                f"stepping between lane centers {_tb_tail}"
            )
        else:
            warnings.append(f"lateral target chatter: planning target jumps often {_tb_tail}")
    elif tb["verdict"] == "insufficient_data":
        # 仓库铁律「无法判定≠通过」：这条判据没判出来就要**显式可见**，
        # 否则样本不足/时间基准丢失会表现为静默通过（本次假绿事故的成因）。
        warnings.append(
            f"lateral target chatter: 无法判定（有效巡航帧 {tb['frames']} 帧，"
            f"时间跨度 {tb['span_s']:.1f}s —— 样本不足或无时间基准）"
        )

    # ── 横向目标骑线门禁（2026-10-23 掉头/返程参考系反平行）──
    # 判据本体在 lateral_target_offgrid()（纯函数，long_run_lane_keep 复用同一份，
    # 仓库铁律：同一判据不得有第二份实现）。这里只做 verdict → 门禁结果映射。
    # 场景可用 `pass_criteria.lateral_grid_tolerance_m: null` 显式关闭（真 lanelet
    # 地图下 lanelet 中心可与网格**有意**偏离，本条前提不成立）。
    _grid_tol = (criteria or {}).get("lateral_grid_tolerance_m",
                                     LATERAL_GRID_TOL_M)
    if _grid_tol is not None:
        og = lateral_target_offgrid(series, tol_m=float(_grid_tol))
        if og["verdict"] == "fail":
            failures.append(
                f"lateral target off-grid: planning target_lane_offset 取到非车道"
                f"中心值 {og['offgrid']}/{og['frames']} 帧 "
                f"({og['ratio']:.0%} > {LATERAL_GRID_MAX_RATIO:.0%})，最大相位偏离 "
                f"{og['max_dev_m']:.2f} m（网格相位 {og['phase_m']:.2f} m）—— "
                f"横向目标不是合法车道中心（根因层：参考系法向不一致）"
            )
        elif og["verdict"] == "insufficient_data":
            # 「无法判定≠通过」：没判出来要显式可见，不能静默绿。
            warnings.append(
                f"lateral target off-grid: 无法判定（有效帧 {og['frames']} 帧 —— 样本不足）"
            )

    # 掉头返程合法沿 −x 行驶：净 x 位移≈0，用累计路径长代替"前进距离"。
    # 城市路网（map_file 多 edge）路线转弯，净 x 位移同样不代表行驶里程。
    _multi_edge_net = (
        isinstance(scenario_road_network, dict)
        and len(scenario_road_network.get("edges", [])) > 1
    )
    if uturn_detected or _multi_edge_net:
        progress = sum(math.hypot(xs[i] - xs[i - 1], ys[i] - ys[i - 1])
                       for i in range(1, len(xs)))
    else:
        progress = xs[-1] - xs[0] if len(xs) >= 2 else 0.0
    min_distance = float(criteria.get("min_distance_m", 0.0) or 0.0)
    required_distance = min_distance if min_distance > 0.0 else 10.0
    if progress < required_distance:
        failures.append(f"vehicle stuck or no progress: x delta {progress:.1f} m < {required_distance:.1f} m")

    avg_speed = (
        statistics.fmean(abs(s) for s in speeds)
        if (uturn_detected or has_parking_goal) and speeds
        else (statistics.fmean(speeds) if speeds else 0.0)
    )
    min_avg_speed = float(criteria.get("min_avg_speed_mps", 0.0) or 0.0)
    required_avg_speed = min_avg_speed if min_avg_speed > 0.0 else 1.0
    if (has_park_out or not has_parking_goal) and avg_speed < required_avg_speed:
        failures.append(f"average speed too low: {avg_speed:.1f} m/s < {required_avg_speed:.1f} m/s")
    if max(speeds) > 35.0:
        failures.append(f"unrealistic speed spike: max speed {max(speeds):.1f} m/s")

    # ── 低速停滞检测（龟速） ──
    low_speed_thresh = 6.0  # m/s, 低于此判为龟速
    low_speed_samples = sum(1 for s in speeds if s < low_speed_thresh)
    low_speed_ratio = low_speed_samples / max(1, len(speeds))
    # 最长连续龟速区间（按实际帧间 dt 累加，对非单调/异常 dt 跳过）
    longest_stagnation = 0.0
    current_stagnation = 0.0
    prev_ts = None
    for i, s in enumerate(speeds):
        ts = timestamps[i] if i < len(timestamps) else 0.0
        if s < low_speed_thresh:
            if prev_ts is not None:
                dt = ts - prev_ts
                if 0.0 < dt <= 2.0:
                    current_stagnation += dt
            if current_stagnation > longest_stagnation:
                longest_stagnation = current_stagnation
        else:
            current_stagnation = 0.0
        prev_ts = ts
    stagnation_duration_s = longest_stagnation

    # ── 变道次数统计（基于 y 量化到车道 idx） ──
    # N 车道模型：用 lane_idx_from_y 把每帧 y_rel 量化到车道索引，
    # 相邻帧 idx 变化即记一次变道。lane_count=2 时与旧实现等价。
    # 注：metrics["lane_count"] 取自 road/geometry topic（flowsim 按 ego road_id
    # 实时发布），中途若切换路段导致 lane_count 变化，按每帧各自的 lane_count 量化。
    lane_width_default = 3.5
    lane_change_count = 0
    prev_lane = None
    for m in series:
        lc = int(m.get("lane_count", 2) or 2)
        yr = float(m.get("y_rel", 0.0) or 0.0)
        lane_idx = lane_idx_from_y(yr, lc, lane_width_default, 0.0)
        if prev_lane is not None and lane_idx != prev_lane:
            lane_change_count += 1
        prev_lane = lane_idx

    # Legacy fallback only: if scenario criteria doesn't specify min_avg_speed_mps,
    # use hardcoded stagnation thresholds to catch deadlocks that pass_criteria
    # can't express. When min_avg_speed_mps IS set, low-speed is governed by that
    # check above (more precise than generic stagnation thresholds).
    if not has_parking_goal and not min_avg_speed and low_speed_ratio > 0.50 and stagnation_duration_s > 5.0:
        failures.append(
            f"low-speed stagnation: {low_speed_ratio*100:.0f}% samples below {low_speed_thresh} m/s, "
            f"longest run {stagnation_duration_s:.1f}s"
        )
    required_lane_changes = int(criteria.get("required_lane_changes", 0) or 0)
    if lane_change_count < required_lane_changes:
        failures.append(f"lane changes too few: {lane_change_count} < {required_lane_changes}")

    # ── NOA (导航领航辅助) 功能校验 ──
    # 场景定义了 route[] 时，模式层状态机预期能升级到 NOA 并按导航路线主动变道
    # (见 docs/book/04_state_machine.md)。仅靠拓扑/频率检查发现不了"模式没升级"或
    # "route_lane 从未被消费"这类功能性回归，因此单独校验驾驶模式序列。
    driver_modes_seen = sorted({m["driver_mode"].split(":")[0] for m in series if m["driver_mode"]})
    reached_noa = "NOA" in driver_modes_seen
    route_lane_active = any(m["route_lane"] >= 0 for m in series)
    if has_noa_route:
        if not reached_noa:
            failures.append(
                f"NOA scenario defines a navigation route but driving mode never reached NOA "
                f"(modes observed: {driver_modes_seen or ['(none)']})"
            )
        if not route_lane_active:
            warnings.append("NOA route defined but route_lane target was never set by planning")
        if lane_change_count < 1:
            warnings.append("NOA route defined but no lane change was observed during the run")

    # ── 红绿灯违章检测 ──
    # 当场景定义了 traffic_lights 且 pass_criteria.no_red_light_violation 为真时：
    #   FAIL: ego 在红灯期间越过停止线（闯红灯）
    #   WARN: ego 在绿灯期间不必要地长时间停留（误判/过度保守，planning 可能在
    #         绿灯时仍注入了虚拟停止墙）
    # 红绿灯状态来自 monitor 透传的 scene.entities（flowsim 真值发布，世界坐标）。
    # 若某帧缺少状态数据，沿用上一已知状态（灯相位切换周期远大于采样间隔）。
    scenario_lights = traffic_lights if traffic_lights else []
    has_red_light_check = bool(criteria.get("no_red_light_violation", False))
    red_light_violation = False
    red_light_violation_details = []
    green_phase_max_stop_s = 0.0
    has_signal_data = False

    # 有灯就扫。闯红灯判定仍受 no_red_light_violation 控制，但"绿灯下卡死"是
    # 通用死锁检测，不该被无关开关关掉 —— straight_road.json 没声明该 flag，
    # 整块被跳过，ego 绿灯下静止 30s 仍报 0.000，放行了 planning 的闭锁。
    if scenario_lights:
        for tl_def in scenario_lights:
            if not isinstance(tl_def, dict):
                continue
            stop_x = float(tl_def.get("x", 0.0) or 0.0)
            signal_lane_y = float(tl_def.get("y_lane", -1.75) or -1.75)
            signal_s = None
            signal_id = tl_def.get("id")
            signal_world_x = stop_x
            signal_world_y = signal_lane_y

            prev_ego_x = None
            prev_ego_y = None
            prev_state = "unknown"
            prev_approach_h = None
            prev_travel_sign = None
            green_stop_start_ts = None

            # Determine once whether ego makes a left turn downstream of this signal.
            ego_turns_left_at_sig = False
            for j, m_j in enumerate(series):
                if math.hypot(m_j["x"] - stop_x, m_j["y"] - signal_lane_y) > 30.0:
                    continue
                base_h = m_j["heading"]
                for k in range(j + 1, min(len(series), j + 80)):
                    m_k = series[k]
                    if math.hypot(m_k["x"] - m_j["x"], m_k["y"] - m_j["y"]) < 12.0:
                        continue
                    if math.sin(m_k["heading"] - base_h) > 0.45:
                        ego_turns_left_at_sig = True
                        break
                if ego_turns_left_at_sig:
                    break

            for i, m in enumerate(series):
                ego_x_i = m["x"]
                ego_y_i = m["y"]
                ts_i = timestamps[i] if i < len(timestamps) else 0.0

                # 从样本中查找对应红绿灯的当前状态（按 id 或坐标匹配同一盏灯）
                curr_state = None
                curr_approach_h = prev_approach_h
                for s_tl in m.get("entities", []):
                    if isinstance(s_tl, dict) and s_tl.get("type") == "tl":
                        same_id = (
                            signal_id is not None
                            and s_tl.get("scenario_id") is not None
                            and int(s_tl["scenario_id"]) == int(signal_id)
                        )
                        s_x = float(s_tl.get("stop_x", s_tl.get("x", stop_x)) or stop_x)
                        s_y = s_tl.get("stop_y", s_tl.get("y"))
                        same_pos = (
                            abs(s_x - stop_x) < 2.0
                            and (s_y is None or abs(float(s_y) - signal_lane_y) < 3.5)
                        )
                        if same_id or same_pos:
                            if s_tl.get("approach_heading") is not None:
                                curr_approach_h = float(s_tl["approach_heading"])
                                prev_approach_h = curr_approach_h
                            has_left = bool(tl_def.get("has_left_arrow") or s_tl.get("has_left_arrow"))
                            left_state = str(s_tl.get("left_state", "") or "")
                            if has_left and left_state and ego_turns_left_at_sig:
                                curr_state = left_state
                            else:
                                curr_state = str(s_tl.get("state", "") or "")
                            stop_world_y = s_tl.get("stop_y")
                            signal_world_x = s_x
                            if stop_world_y is not None and isinstance(scenario, dict):
                                signal_world_y = float(stop_world_y)
                                signal_projection = _road_network_projection(
                                    scenario, s_x, float(stop_world_y))
                                if signal_projection is not None:
                                    signal_s = signal_projection[0]
                            has_signal_data = True
                            break

                # 缺失帧沿用上一已知状态
                if curr_state is None:
                    curr_state = prev_state

                if curr_approach_h is not None and math.cos(m["heading"] - curr_approach_h) < 0.5:
                    if green_stop_start_ts is not None:
                        stop_dur = ts_i - green_stop_start_ts
                        if stop_dur > green_phase_max_stop_s:
                            green_phase_max_stop_s = stop_dur
                        green_stop_start_ts = None
                    prev_ego_x = ego_x_i
                    prev_ego_y = ego_y_i
                    prev_state = curr_state
                    prev_travel_sign = None
                    continue

                road_offset = m.get("road_signed_offset")
                if road_offset is None:
                    road_offset = m.get("y_rel")
                in_controlled_lane = (
                    road_offset is not None
                    and (
                        abs(signal_lane_y) < 0.25
                        or road_offset * signal_lane_y > 0.0
                        or curr_approach_h is not None
                    )
                )

                # 沿局部道路切线检测双向越线。世界 x 在弯道上不单调，返程
                # 更是反向，因此不能使用 prev_x < stop_x <= x。
                road_heading_i = m.get("road_heading")
                travel_sign = 1.0
                if road_heading_i is not None:
                    heading_delta = m["heading"] - road_heading_i
                    travel_sign = 1.0 if math.cos(heading_delta) >= 0.0 else -1.0
                if prev_ego_x is not None:
                    curr_road_s = m.get("road_s")
                    prev_road_s = series[i - 1].get("road_s") if i > 0 else None
                    if signal_s is not None and curr_road_s is not None and prev_road_s is not None:
                        prev_along = (prev_road_s - signal_s) * travel_sign
                        curr_along = (curr_road_s - signal_s) * travel_sign
                    else:
                        tangent_h = road_heading_i if road_heading_i is not None else m["heading"]
                        ch, sh = math.cos(tangent_h), math.sin(tangent_h)
                        prev_along = (prev_ego_x - stop_x) * ch * travel_sign
                        curr_along = (ego_x_i - stop_x) * ch * travel_sign
                    crossed = (
                        prev_travel_sign == travel_sign
                        and prev_along < 0.0 <= curr_along
                        and in_controlled_lane
                        and math.hypot(
                            ego_x_i - signal_world_x,
                            ego_y_i - signal_world_y
                        ) < 20.0
                    )
                    if crossed and "red" in (prev_state, curr_state):
                        red_light_violation = True
                        red_light_violation_details.append(
                            f"id={signal_id} x={stop_x:.1f} t={ts_i:.1f}s "
                            f"state={prev_state}->{curr_state}"
                        )

                # 绿灯期间不必要停车检测：灯为绿、ego 在停止线前的合理接近范围内、车速极低。
                #
                # 近邻约束不可省：本循环对每盏灯各跑一遍，而场景有 10 盏
                # （x=200..9200）。对远处的灯 "ego_x_i < stop_x" 恒为真，ego 在
                # x=177 等红灯的静止会被记到 1000m 外那盏绿灯头上，误报 5-6.8s。
                curr_road_s = m.get("road_s")
                if signal_s is not None and curr_road_s is not None:
                    distance_to_stop = (signal_s - curr_road_s) * travel_sign
                else:
                    tangent_h = road_heading_i if road_heading_i is not None else m["heading"]
                    distance_to_stop = (
                        (stop_x - ego_x_i) * math.cos(tangent_h)
                    ) * travel_sign
                near_stop_line = -GREEN_STOP_NEAR_M < distance_to_stop <= GREEN_STOP_NEAR_M
                yielding_ahead = False
                if (curr_state in ("green", "flashing_green")
                        and in_controlled_lane and near_stop_line
                        and m["speed"] < 0.5):
                    ch_e = math.cos(m["heading"])
                    sh_e = math.sin(m["heading"])
                    ego_z_i = float(m.get("z", 0.0) or 0.0)
                    for ent in m.get("entities", []):
                        if not isinstance(ent, dict):
                            continue
                        etype = str(ent.get("type", "") or "").lower()
                        if etype in ("", "ego", "tl", "traffic_light"):
                            continue
                        ent_z = float(ent.get("z", ego_z_i) or 0.0)
                        if abs(ent_z - ego_z_i) > 2.5:
                            continue
                        dx = float(ent.get("x", 0.0) or 0.0) - ego_x_i
                        dy = float(ent.get("y", 0.0) or 0.0) - ego_y_i
                        lon = dx * ch_e + dy * sh_e
                        lat = -dx * sh_e + dy * ch_e
                        if 1.0 <= lon <= 16.0 and abs(lat) <= 4.5:
                            if etype in ("pedestrian", "cyclist", "bicycle", "motorcycle", "vru"):
                                yielding_ahead = True
                                break
                            if etype in ("car", "truck", "bus", "van", "vehicle"):
                                if float(ent.get("speed", 0.0) or 0.0) < 3.5:
                                    yielding_ahead = True
                                    break
                if (curr_state in ("green", "flashing_green")
                        and in_controlled_lane and near_stop_line
                        and m["speed"] < 0.5 and not yielding_ahead):
                    if green_stop_start_ts is None:
                        green_stop_start_ts = ts_i
                else:
                    if green_stop_start_ts is not None:
                        stop_dur = ts_i - green_stop_start_ts
                        if stop_dur > green_phase_max_stop_s:
                            green_phase_max_stop_s = stop_dur
                        green_stop_start_ts = None

                prev_ego_x = ego_x_i
                prev_ego_y = ego_y_i
                prev_state = curr_state
                prev_travel_sign = travel_sign

            # 样本序列结束时仍在绿灯期停车
            if green_stop_start_ts is not None and len(timestamps) > 0:
                stop_dur = timestamps[-1] - green_stop_start_ts
                if stop_dur > green_phase_max_stop_s:
                    green_phase_max_stop_s = stop_dur

        if not has_signal_data:
            # 措辞跟着 has_red_light_check 走：这段现在对任何有灯的场景都跑，
            # 对没声明 no_red_light_violation 的场景说"check enabled"是错的。
            what = "red-light check" if has_red_light_check else "green-stall check"
            warnings.append(
                f"{what} has no traffic_light state data in samples "
                "(scene.entities may not include tl type)"
            )
        elif red_light_violation and has_red_light_check:
            detail = "; ".join(red_light_violation_details[:3])
            failures.append(
                "red light violation: ego crossed stop line during red phase"
                + (f" ({detail})" if detail else "")
            )
        if green_phase_max_stop_s > 5.0:
            # FAIL 而非 WARN：绿灯下长时间不动是功能性死锁。只报 WARN 时，
            # 45s 里静止 30s 的 run 照样 PASS，只靠 avg_speed 偶然兜底 ——
            # 而 avg_speed 在长 run 里会被摊薄。
            failures.append(
                f"stuck during green: ego stopped {green_phase_max_stop_s:.1f}s "
                f"while light was green (>5s — planning/control deadlock)"
            )

    # P2-7: steer 饱和阈值从 0.219 降到 0.17。
    # 旧值 0.219 按 max_steer=0.22 定，但实际生效限幅是 low_speed_steer=0.18
    # （pipeline.json:220 → safety_control_node.cpp:383，速度<3.0 分支）。
    # 差 0.039 完美漏检 0.18 饱和——98% 帧死贴 0.18 时旧门禁看不到。
    # 掉头机动期满舵（0.60）是执行掉头弧的唯一方式，不是巡航饱和。
    # 只在非机动帧（|heading|<90°）统计饱和，机动帧交给 wrong-way 门禁。
    cruise_steer = [s for s, m in zip(steer_values, maneuver_mask) if not m]
    steer_saturation_ratio = sum(1 for s in cruise_steer if s > 0.17) / max(1, len(cruise_steer))
    if steer_saturation_ratio > 0.45:
        warnings.append(f"steer saturated often: {steer_saturation_ratio * 100:.0f}% samples")
    elif steer_saturation_ratio > 0.10:
        # P2-7: 10% 以上饱和即告警，>45% 升级为 warning（上方分支）。
        # 验收标准要求饱和帧占比 < 10%（P0-1 修复前 98%）。
        failures.append(f"steer saturation too high: {steer_saturation_ratio * 100:.0f}% samples > 10% threshold")

    # P2-7: heading 健全性断言 —— garbage-in 防御。
    # flowsim_node.cpp:1196 在 kinematic 模式下把 ego.heading 钉死为 wp.h（直道=0），
    # 旧门禁读 ego.heading 算 yaw_rate_rms / heading_flip_rate，恒为 0 → 永不触发。
    # 这类"字段恒定"应视为门禁自身失效。判据：heading 方差≈0 且 steer 非 0
    # → 必然 garbage-in（车在动方向却不变，物理不可能）。
    if len(headings) >= 10:
        heading_mean = statistics.fmean(headings)
        heading_var = statistics.fmean([(h - heading_mean) ** 2 for h in headings])
        steer_nonzero = sum(1 for s in steer_values if abs(s) > 0.01)
        if heading_var < 1e-12 and steer_nonzero > len(steer_values) * 0.1:
            failures.append(
                f"heading invariant garbage-in: heading variance={heading_var:.2e} ≈ 0 "
                f"while {steer_nonzero}/{len(steer_values)} frames have non-zero steer "
                f"(field pinned constant, gate invalid)"
            )

    # P2-7: 横向偏离真实幅度检查 —— 旧 max_lane_error 取最近车道中心距离，
    # 4m 蛇形跨车道时车总"接近某条车道中心"，该值反而不大，度量选择错误。
    # 补充直接检查 y 坐标的峰峰值，>4.5m 即横向大幅扫动跨越多条车道；
    # >4.0m 为 WARN（多车道道路变道 y 范围天然可达 3.5m，含 overshoot 约 4.0m）。
    # road_network 弯道场景：绝对 y 随道路走向扫动（S 弯 y 从 -3 到 +103），
    # 必须改用 road_signed_offset（相对参考线的横向偏移）的峰峰值，否则弯道
    # 合法行驶被误报为蛇形（2026-08-04 实测 curve_road）。直路仍用绝对 y。
    offsets = [
        float(offset) for offset in (m.get("road_signed_offset") for m in series)
        if isinstance(offset, (int, float)) and math.isfinite(offset)
    ]
    if len(ys) >= 10:
        # Scene data may be unavailable during monitor startup while the rest of
        # the run already has authoritative road geometry. Do not downgrade a
        # curved route to raw world-y merely because of those transient frames.
        if len(offsets) >= 10:
            segment_offsets: dict[int, list[float]] = {}
            for metric in series:
                offset = metric.get("road_signed_offset")
                segment = metric.get("road_segment")
                if (isinstance(offset, (int, float)) and math.isfinite(offset)
                        and isinstance(segment, int)):
                    segment_offsets.setdefault(segment, []).append(float(offset))
            # A ramp-to-viaduct route legitimately changes its lane reference
            # between edges. Detect weaving within a continuous road edge,
            # while road-edge margin remains the cross-edge safety authority.
            ranges = [
                max(values) - min(values)
                for values in segment_offsets.values() if len(values) >= 10
            ]
            y_range = max(ranges) if ranges else max(offsets) - min(offsets)
        else:
            y_range = max(ys) - min(ys)
        if y_range > 4.5:
            if uturn_detected:
                # 掉头合法横穿整条路（本侧车道 y=-1.75 → 对向车道 y=+5.25），
                # y 范围 7m+ 是机动路径本身。横向安全由 road_margin 门禁兜底
                # （车没飞出路面边沿），这里只对巡航蛇形降级告警。
                warnings.append(
                    f"lateral excursion {y_range:.2f} m spans the road during u-turn "
                    f"(expected for cross-road maneuver, y_min={min(ys):.2f} y_max={max(ys):.2f})"
                )
            else:
                # 单向多车道合法连续变道（lane 2→1→0）的 offset 范围可达 7m+，
                # 但方向单调（符号翻转 ≤1 次）；蛇形才会来回翻转。用方向翻转
                # 次数区分：翻转 ≥3 次（来回 ≥2 趟）才是真蛇形，否则降级 WARN。
                # （2026-09 W1：Frenet 参考线改目标车道中心后，FOT 避障/超车
                #  行为更接近真实驾驶员，合法连续超车不应被横向范围门禁误杀。）
                # 无 road_network 时 offsets 为空，回退用绝对 y 检测翻转。
                flip_values = offsets if len(offsets) >= 10 else [float(y) for y in ys]
                flips = 0
                prev_sign = 0
                for v in flip_values:
                    s = 1 if v > 0.5 else (-1 if v < -0.5 else 0)
                    if s != 0:
                        if prev_sign != 0 and s != prev_sign:
                            flips += 1
                        prev_sign = s
                if flips >= 3:
                    failures.append(
                        f"lateral excursion too large: y range={y_range:.2f} m > 4.5 m "
                        f"with {flips} direction flips (snaking across lanes, "
                        f"y_min={min(ys):.2f} y_max={max(ys):.2f})"
                    )
                else:
                    warnings.append(
                        f"lateral excursion {y_range:.2f} m spans multiple lanes "
                        f"({flips} direction flip(s), monotonic lane changes, "
                        f"y_min={min(ys):.2f} y_max={max(ys):.2f})"
                    )
        elif y_range > 4.0:
            warnings.append(f"lateral wobble: y range={y_range:.2f} m > 4.0 m")

    yaw_rates: list[float] = []
    steer_rates: list[float] = []
    npc_speed_spikes: list[float] = []
    npc_lateral_spikes: list[float] = []
    # argmax 定位：只记 max 时 nightly spike 无法归因到 entity
    # （park 70.5m/s 与 invariant 是否同车 12 天未证实即此因）。
    npc_speed_argmax: tuple = (None, 0.0, 0.0, 0.0)  # id, t, x, y
    npc_lateral_argmax: tuple = (None, 0.0, 0.0, 0.0)
    _npc_speed_max_so_far = -1.0
    _npc_lateral_max_so_far = -1.0
    # P2-7: 记录超大位移（千米级瞬移），不再静音。
    # 旧逻辑 `if disp > 30.0: continue` 把最严重的瞬移直接跳过，
    # 1000m 级瞬移连样本都不进 → P0-2 漏检。
    npc_teleport_displacements: list[tuple[int, float]] = []
    # P3: NPC 跟踪改用 ground-truth entities（scene_frame，绝对坐标 + tp_cycle），
    # 不再用 scene.obstacles（vehicle_state，由 monitor 从多个独立缓存的 buffer
    # 非原子拼装，ego/obstacles 可能来自不同 sim cycle → 同一 id 出现 +200m 伪位移）。
    # entities 是 flowsim scene_frame 单帧快照，自洽且携带 tp_cycle，可直接判定
    # 合法瞬移（recycle / 碰撞分离）。
    for i in range(1, len(series)):
        dt = timestamps[i] - timestamps[i - 1]
        if dt <= 1e-3 or dt > 2.0:
            continue
        yaw_rates.append(abs(angle_diff(headings[i], headings[i - 1])) / dt)
        steer_rates.append(abs(steer_signed[i] - steer_signed[i - 1]) / dt)

        prev_ents = {
            e.get("id"): e for e in series[i - 1].get("entities", [])
            if e.get("type") in TRUTH_TYPE_VEHICLE and "x" in e
        }
        for e in series[i].get("entities", []):
            if e.get("type") not in TRUTH_TYPE_VEHICLE:
                continue
            eid = e.get("id")
            pe = prev_ents.get(eid)
            if not pe or "x" not in pe:
                continue
            dx = float(e["x"]) - float(pe["x"])
            dy = float(e["y"]) - float(pe["y"])
            disp = math.hypot(dx, dy)
            if disp > 30.0:
                # tp_cycle 增大 ⇒ 本区间内发生过 recycle/碰撞分离 ⇒ 合法瞬移
                curr_tp = int(e.get("tp_cycle", 0) or 0)
                prev_tp = int(pe.get("tp_cycle", 0) or 0)
                is_legitimate = curr_tp > prev_tp
                # DEBUG: 临时打印每个 >30m 位移的 tp_cycle 详情
                import os as _os
                if _os.environ.get("EVAL_DEBUG_TELEPORT"):
                    print(f"[DBG] teleport i={i} id={eid} disp={disp:.1f} "
                          f"curr_tp={curr_tp} prev_tp={prev_tp} legit={is_legitimate} "
                          f"x_prev={float(pe['x']):.1f} x_curr={float(e['x']):.1f} "
                          f"t_prev={timestamps[i-1]:.2f} t_curr={timestamps[i]:.2f}",
                          file=sys.stderr)
                    # P3 诊断：第一次出现 >200m 位移时，dump 前后两帧的全部 NPC 实体，
                    # 用于判断是"整帧坐标平移/ID 错位"还是"单车真实瞬移"。
                    if disp > 200.0 and not getattr(_dbg_dumped, "done", False):
                        _dbg_dumped.done = True
                        _dbg_dump_sample("frame_dump_prev.json", series[i - 1])
                        _dbg_dump_sample("frame_dump_curr.json", series[i])
                # 30-200m 且非合法: 可能是 respawn 残差，记录但不 FAIL。
                # >200m 且非合法: 几乎必然是 P0-2 类 id 撞车污染，直接 FAIL。
                npc_teleport_displacements.append((eid if isinstance(eid, int) else -1, disp))
                if disp > 200.0 and not is_legitimate:
                    failures.append(
                        f"npc teleport: id={eid} displaced {disp:.1f} m "
                        f"in one frame (>200m threshold, likely id-collision pollution)"
                    )
                continue
            speed = disp / dt
            npc_speed_spikes.append(speed)
            npc_lateral_spikes.append(abs(dy) / dt)
            if speed > _npc_speed_max_so_far:
                _npc_speed_max_so_far = speed
                npc_speed_argmax = (eid, timestamps[i],
                                    float(e["x"]), float(e["y"]))
            if abs(dy) / dt > _npc_lateral_max_so_far:
                _npc_lateral_max_so_far = abs(dy) / dt
                npc_lateral_argmax = (eid, timestamps[i],
                                      float(e["x"]), float(e["y"]))

    yaw_rate_rms = math.sqrt(statistics.fmean([r * r for r in yaw_rates])) if yaw_rates else 0.0
    max_yaw_rate = max(yaw_rates) if yaw_rates else 0.0
    steer_rate_rms = math.sqrt(statistics.fmean([r * r for r in steer_rates])) if steer_rates else 0.0
    max_steer_rate = max(steer_rates) if steer_rates else 0.0
    steer_flip_rate = sign_flips(steer_signed, 0.03) / max(1e-6, (timestamps[-1] - timestamps[0]))
    heading_flip_rate = sign_flips([angle_diff(headings[i], headings[i - 1]) for i in range(1, len(headings))], 0.003) / max(1e-6, (timestamps[-1] - timestamps[0]))
    max_npc_speed = max(npc_speed_spikes) if npc_speed_spikes else 0.0
    max_npc_lateral_speed = max(npc_lateral_spikes) if npc_lateral_spikes else 0.0

    yaw_max_spike = (max_yaw_rate > YAW_MAX_FAIL
                     and yaw_rate_rms > YAW_RMS_WARN)
    if (yaw_rate_rms > YAW_RMS_FAIL or yaw_max_spike or
            (heading_flip_rate > HEADING_FLIP_FAIL and yaw_rate_rms > 0.2)):
        failures.append(
            f"ego yaw limit cycle: yaw_rms={yaw_rate_rms:.2f} rad/s, max={max_yaw_rate:.2f}, "
            f"flips={heading_flip_rate:.2f}/s (1-2Hz lateral limit cycle, FAIL > "
            f"{YAW_RMS_FAIL}/{YAW_MAX_FAIL})"
        )
    elif (yaw_rate_rms > YAW_RMS_WARN or max_yaw_rate > YAW_MAX_WARN or
            (heading_flip_rate > HEADING_FLIP_WARN and yaw_rate_rms > HEADING_FLIP_WARN_MIN_YAW)):
        warnings.append(
            f"ego yaw wobble: yaw_rms={yaw_rate_rms:.2f} rad/s, max={max_yaw_rate:.2f}, flips={heading_flip_rate:.2f}/s"
        )
    # max 仅一项时需 rms 佐证：掉头 lock-to-lock 扫角（物理前轮角 ±0.60 rad 是
    # 合法量程）天然能把单点速率顶过 6/s，而真 bang-bang（每帧翻符号）的
    # rms 与 flips 一定同时抬高。see 上方常量块的 2026-09-23 校准说明。
    steer_max_spike = (max_steer_rate > STEER_MAX_RATE_FAIL
                       and steer_rate_rms > STEER_RATE_RMS_WARN)
    if (steer_rate_rms > STEER_RATE_RMS_FAIL or steer_flip_rate > STEER_FLIP_FAIL or
            steer_max_spike):
        failures.append(
            f"steer bang-bang oscillation: steer_rate_rms={steer_rate_rms:.2f}/s, "
            f"max={max_steer_rate:.2f}/s, flips={steer_flip_rate:.2f}/s "
            f"(control dithering every frame, FAIL: rms>{STEER_RATE_RMS_FAIL}/s "
            f"or flips>{STEER_FLIP_FAIL}/s or max>{STEER_MAX_RATE_FAIL}/s 且 "
            f"rms>{STEER_RATE_RMS_WARN}/s)"
        )
    elif (steer_rate_rms > STEER_RATE_RMS_WARN or max_steer_rate > STEER_MAX_RATE_WARN or
            steer_flip_rate > STEER_FLIP_WARN):
        warnings.append(
            f"steer oscillation: steer_rate_rms={steer_rate_rms:.2f}/s, max={max_steer_rate:.2f}/s, flips={steer_flip_rate:.2f}/s"
        )
    if max_npc_lateral_speed > 12.0:
        warnings.append(
            f"npc motion spike: max_speed={max_npc_speed:.1f} m/s "
            f"(id={npc_speed_argmax[0]} t={npc_speed_argmax[1]:.1f}s "
            f"pos=({npc_speed_argmax[2]:.1f},{npc_speed_argmax[3]:.1f})), "
            f"max_lateral={max_npc_lateral_speed:.1f} m/s "
            f"(id={npc_lateral_argmax[0]} t={npc_lateral_argmax[1]:.1f}s "
            f"pos=({npc_lateral_argmax[2]:.1f},{npc_lateral_argmax[3]:.1f}))"
        )
    elif max_npc_speed > speed_limit * 1.5:
        warnings.append(
            f"npc respawn jump: max_speed={max_npc_speed:.1f} m/s "
            f"({speed_limit*1.5:.0f}=1.5×speed_limit={speed_limit:.0f} m/s) "
            f"(id={npc_speed_argmax[0]} t={npc_speed_argmax[1]:.1f}s "
            f"pos=({npc_speed_argmax[2]:.1f},{npc_speed_argmax[3]:.1f})), "
            f"max_lateral={max_npc_lateral_speed:.1f} m/s "
            f"(id={npc_lateral_argmax[0]} t={npc_lateral_argmax[1]:.1f}s "
            f"pos=({npc_lateral_argmax[2]:.1f},{npc_lateral_argmax[3]:.1f}))")

    drops = sum(int(t.get("drop", 0) or 0) for t in topics.values())
    total_pub = sum(int(t.get("pub", 0) or 0) for t in topics.values())
    drop_rate = drops / total_pub if total_pub > 0 else 0.0
    if drops > 50 or drop_rate > 0.01:
        failures.append(f"message drops detected: {drops} (rate {drop_rate*100:.2f}%)")
    elif drops > 0:
        warnings.append(f"message drops detected: {drops} (rate {drop_rate*100:.2f}%)")

    # ── min_forward_gap 近距/碰撞 FAIL ──
    # 前方有车但 gap <= 0 → 追尾/碰撞，直接 FAIL（无论是否触发 COLLISION 正则）
    #
    # 判据必须与 ACC 的期望间距挂钩，而不是一个固定 5m。理由：ego 以 12 m/s
    # 跟车时 desired_gap = 5 + 1.5*12 = 23m，此时 gap=6m 是"差点撞上"而非
    # "安全"。旧实现把 4.66m 记为 WARN（可忽略），于是"追尾是运气问题"这件事
    # 从未阻断过合并 —— 而 min_forward_gap 在 -0.69m 和 4.66m 之间随机漂移，
    # 两次 run 的差别只是运气。用 desired_gap 的比例做阈值，判据随车速伸缩。
    #
    # 机动窗口豁免：掉头执行期（heading 扫过
    # ±90°）及其前 12s 减速接近段 + 后 8s 回正段不判 FAIL；变道/超车/泊车
    # 状态同样跳过。机动中横向穿越相邻车道，几何上的最小纵向 gap 不是
    # ACC 本车道时距指标，应由机动安全门禁和 TTC 证据链负责。
    # 理由：① "施工前掉头"的触发障碍就是掉头刺激源（实测第一次掉头触发时
    # 前方障碍 10.3-16.5m，掉头即对它的响应，gap 小是机动语义而非 ACC 失守）；
    # ② 掉头弧内 ego 横穿路面/低速换挡，感知障碍的沿向距离在弧内无意义。
    # 实测 4 轮 540s 长跑 dip（4.05/4.29/4.69/9.52m）全部落在窗口内，
    # 窗口外真值 gap 全程 ≥15m（样本级核验）。掉头自身的近距安全由
    # safety_control 近场 TTC + min_ttc 门禁兜底。
    uturn_window = [False] * len(series)
    if uturn_detected:
        sweep_idx = [i for i, h in enumerate(heading_norm) if abs(h) > math.pi / 2.0]
        if sweep_idx:
            t_first = timestamps[min(sweep_idx)] if timestamps else 0.0
            t_last = timestamps[max(sweep_idx)] if timestamps else 0.0
            for i in range(len(series)):
                t = timestamps[i] if i < len(timestamps) else i * 0.5
                if t_first - 12.0 <= t <= t_last + 8.0:
                    uturn_window[i] = True
    valid_gap_records = [
        (m["min_forward_gap"], m["speed"])
        for i, m in enumerate(series)
        if (not uturn_window[i] and not m.get("maneuver_active", False)
            and not math.isinf(m["min_forward_gap"]))
    ]
    if valid_gap_records:
        min_gap_all = min(gap for gap, _speed in valid_gap_records)
        moving_gaps = [(gap, speed) for gap, speed in valid_gap_records if abs(speed) > 1.0]
        _speeds_sorted = sorted(speeds)
        v_med = _speeds_sorted[len(_speeds_sorted) // 2] if _speeds_sorted else 0.0

        def _desired_gap(v: float) -> float:
            """该速度下的期望间距 —— 与 behavior 的跟车策略**同式同参**
            （`desired_gap = acc_standoff + acc_time_headway * ego_v`，见
            behavior_planner_node.cpp 的 acc_standoff/acc_time_headway）。"""
            return ACC_STANDOFF_M + ACC_TIME_HEADWAY_S * abs(v)

        # 逐帧判据：每帧与**它自己车速**下的期望间距比（"判据随车速伸缩"的本意）。
        # 旧实现用整段中位速度 v_med 当唯一参考，于是"低速逼近 / 排队停下"的帧
        # 被高速帧的期望间距误判：2026-09-23 lane_change_traffic 最差帧
        # gap=4.96m @ ego 1.0 m/s（期望 6.5m，安全）被判 FAIL，三次实测里
        # 按 v_med 判据共 28 帧误报、按逐帧判据 0 帧违规；而同一场景另一次 run
        # v_med 16.99（全程没被压到低速）→ 判据更严却 PASS —— 结论在"这一趟
        # 有没有低速段"之间摇摆。高速贴近照样抓得住：20 m/s 时期望 35m，
        # 50% 阈值 17.5m，贴到 10m 依旧 FAIL。
        violations = [
            (gap, speed) for gap, speed in moving_gaps
            if gap < _desired_gap(speed) * ACC_GAP_FAIL_RATIO
        ]
        desired_med = _desired_gap(v_med)
        if min_gap_all <= 0.0:
            failures.append(f"min_forward_gap <= 0 (min={min_gap_all:.2f}m): rear-end collision risk")
        elif violations:
            gap, speed = min(violations, key=lambda r: r[0] / max(_desired_gap(r[1]), 1e-6))
            failures.append(
                f"min_forward_gap {gap:.2f}m < {_desired_gap(speed) * ACC_GAP_FAIL_RATIO:.2f}m "
                f"({ACC_GAP_FAIL_RATIO:.0%} of desired {_desired_gap(speed):.1f}m at its own "
                f"ego speed {speed:.1f} m/s): ACC is not holding headway — "
                f"collision avoided by margin, not by control"
            )
        elif min_gap_all < desired_med:
            warnings.append(
                f"min_forward_gap {min_gap_all:.2f}m below {desired_med:.1f}m "
                f"({ACC_STANDOFF_M:.0f} + {ACC_TIME_HEADWAY_S:.1f}×{v_med:.1f} m/s "
                f"run-median speed; per-frame criterion passes)"
            )

    # ── 上游 dead 专项断言 ──
    # DATA_TIMEOUT / EKF_NOT_CONVERGED 出现频率过高 → 上游定位/感知已死
    data_timeout_frames = sum(1 for m in series if m["driver_mode"] == "DATA_TIMEOUT")
    ekf_timeout_frames = sum(1 for m in series if m["driver_mode"] == "EKF_NOT_CONVERGED")
    total_frames = len(series)
    if total_frames > 0:
        dt_ratio = data_timeout_frames / total_frames
        ekf_ratio = ekf_timeout_frames / total_frames
        if dt_ratio > 0.1:
            failures.append(f"upstream DATA_TIMEOUT: {dt_ratio*100:.1f}% frames ({data_timeout_frames}/{total_frames})")
        elif dt_ratio > 0.02:
            warnings.append(f"upstream DATA_TIMEOUT: {dt_ratio*100:.1f}% frames")
        if ekf_ratio > 0.1:
            failures.append(f"EKF not converged: {ekf_ratio*100:.1f}% frames ({ekf_timeout_frames}/{total_frames})")
        elif ekf_ratio > 0.02:
            warnings.append(f"EKF not converged: {ekf_ratio*100:.1f}% frames")

    # ── inference/trajectory frequency check (only when topic is present in runtime data) ──
    inference_freq = float(topics.get("inference/trajectory", {}).get("freq", 0.0) or 0.0)
    inference_topic_active = "inference/trajectory" in topics
    if inference_topic_active and inference_freq < INFERENCE_TOPIC_MIN_FREQ:
        failures.append(
            f"topic inference/trajectory freq too low: {inference_freq:.1f} Hz "
            f"< {INFERENCE_TOPIC_MIN_FREQ:.1f} Hz"
        )

    # ── shadow delta check ──
    # 仅在 settled 样本达到证据下限时用 shadow_speed_mae 做阈值；证据不足
    # 报 INCONCLUSIVE，不用 |单帧 delta| 冒充长期模型误差。单帧 delta 和
    # 全量 MAE 在起步/急刹瞬态会被拉爆（-14~-19），不具代表性。
    shadow_metrics = _load_shadow_metrics()
    shadow_mae = shadow_metrics["mae"]
    shadow_failures, shadow_warnings = _shadow_gate_issues(shadow_metrics)
    failures.extend(shadow_failures)
    warnings.extend(shadow_warnings)

    # ── Task 5：分层识别率 / 预警提前量 ──
    # truth（flowsim scene.entities）vs perceived（scene.obstacles 转世界坐标）
    # 的匹配率，按 vehicle / vru 分层；预警提前量 = TTC 跌破临界时刻 - 首次检测时刻。
    perception = _compute_perception_metrics(series, timestamps)
    if (perception["perception_mode"] == "sensor"
            and perception["truth_count_overall"]
            and not perception["perception_observability_applied"]):
        warnings.append(
            "perception observability filter unavailable (samples carry no ego y/heading): "
            "recognition_rate denominator falls back to ALL truth entities — a forward "
            "sensor cannot pass this gate"
        )
    # 分层识别率 FAIL/WARN。
    #
    # 旧实现 `if n < REC_MIN_SAMPLES: continue` 是本项目"虚假满分"的来源：
    # 场景里有行人，但行人从未进入真值统计（truth_count_vru=0），于是
    # recognition_rate_vru 被算成 1.000 且判据被 continue 跳过 —— 报告打印
    # "感知 100%" 而实际那一层根本没测。现在改为：该层在场景中存在
    # (scenario_expects) 但真值样本不足 → INCONCLUSIVE（计 FAIL）。
    REC_MIN_SAMPLES = 5
    for layer_name, rate_key, count_key in [
        ("vehicle", "recognition_rate_vehicle", "truth_count_vehicle"),
        ("vru", "recognition_rate_vru", "truth_count_vru"),
        ("static", "recognition_rate_static", "truth_count_static"),
    ]:
        rate = perception[rate_key]
        n = perception[count_key]
        expected_in_scene = scenario_layer_counts.get(layer_name, 0) > 0
        if not require(failures, f"recognition_rate_{layer_name}", {
            f"scenario declares {scenario_layer_counts.get(layer_name, 0)} "
            f"{layer_name} actor(s) but only {n} truth samples reached the "
            f"evaluator (>= {REC_MIN_SAMPLES} required) — "
            f"the {layer_name} sensing path is not being measured":
                (not expected_in_scene) or n >= REC_MIN_SAMPLES,
        }):
            continue
        if n < REC_MIN_SAMPLES:
            continue  # 场景本身没有该类 actor，跳过属正常
        if rate < PERCEPTION_RATE_FAIL:
            failures.append(
                f"{layer_name} recognition rate too low: {rate*100:.1f}% "
                f"({n} observable truth samples, FAIL < {PERCEPTION_RATE_FAIL*100:.0f}%)"
            )
        elif rate < PERCEPTION_RATE_WARN:
            warnings.append(
                f"{layer_name} recognition rate degraded: {rate*100:.1f}% "
                f"({n} observable truth samples, WARN < {PERCEPTION_RATE_WARN*100:.0f}%)"
            )
    # ── D3-2: traffic_density 自动补给必须真的落到世界里 ──
    # 场景声明 traffic_density.cars_per_km > 0 ⇒ flowsim 启动时应沿 ego route
    # 自动 spawn NPC。此前这个结论只存在于一条 `if (spawned > 0) LOG_INFO`
    # 里：spawn 数为 0（route 没建好 / pool 满 / spacing 算错）时**完全静默**，
    # 场景写了密度而世界空空如也，没有任何门禁抓得住。现在 flowsim 把结论
    # 经 scene/frame 静态段 → monitor → /tmp/flow_topology.json 的
    # metrics.scene.traffic_density 送出来，这里做两级断言：
    #   1) 声明了就必须有块可读（没有块 = spawn 路径压根没跑 → INCONCLUSIVE）
    #   2) spawned >= 1，且世界里的车辆数必须超过 actors[] 能解释的数量
    #      （交叉校验：只有 spawned 数字自说自话不算"真进了世界"）
    declared_td = scenario.get("traffic_density") if isinstance(scenario, dict) else None
    declared_cars_per_km = 0
    if isinstance(declared_td, dict):
        try:
            declared_cars_per_km = int(declared_td.get("cars_per_km", 0) or 0)
        except (TypeError, ValueError):
            declared_cars_per_km = 0
    reported_td = None
    for s in reversed(samples):
        scene_m = (s.get("metrics") or {}).get("scene") if isinstance(s, dict) else None
        cand = scene_m.get("traffic_density") if isinstance(scene_m, dict) else None
        if isinstance(cand, dict):
            reported_td = cand
            break
    traffic_density_spawned = 0
    if reported_td is not None:
        try:
            traffic_density_spawned = int(reported_td.get("spawned", 0) or 0)
        except (TypeError, ValueError):
            traffic_density_spawned = 0
    # 世界侧交叉校验：整个 run 里出现过的最大车辆实体数（scene/frame 真值快照，
    # 不含 ego —— ego 的 type 是 "ego"）。取 max 而非末帧：NPC 会被 recycle，
    # 末帧数量可能因回收而偏低，用峰值问"到底有没有多出来的车"。
    observed_vehicle_max = 0
    for m in series:
        ents = m.get("entities") or []
        n_veh = sum(1 for e in ents
                    if isinstance(e, dict) and e.get("type") in TRUTH_TYPE_VEHICLE)
        observed_vehicle_max = max(observed_vehicle_max, n_veh)
    declared_actor_vehicles = scenario_layer_counts.get("vehicle", 0)
    if declared_cars_per_km > 0:
        if require(failures, "traffic_density_spawn", {
            f"scenario declares traffic_density.cars_per_km={declared_cars_per_km} "
            f"but no traffic_density block ever reached the evaluator "
            f"(scene/frame→monitor passthrough broken, or flowsim never ran "
            f"the auto-spawn path)":
                reported_td is not None,
        }):
            if traffic_density_spawned < 1:
                failures.append(
                    f"traffic_density declared cars_per_km={declared_cars_per_km} "
                    f"but flowsim spawned 0 NPCs "
                    f"(route_segs={reported_td.get('route_segs')}, "
                    f"pool_full={reported_td.get('pool_full')}) — "
                    f"the scenario asks for density and the world has none"
                )
            elif observed_vehicle_max <= declared_actor_vehicles:
                failures.append(
                    f"traffic_density reports spawned={traffic_density_spawned} "
                    f"but the world never held more vehicles than actors[] explains "
                    f"(max observed {observed_vehicle_max} vehicle entities vs "
                    f"{declared_actor_vehicles} declared actors) — the spawn count "
                    f"is not corroborated by scene/frame truth"
                )
    # ── ⑩ 世界完整性：声明 actor 必须真的进世界（entities 身份对账）──
    # R2: 计数对账可被同 id 重复条目凑数、traffic_density 补给顶替
    # 从未 spawn 的声明 actor（两席亲跑/结构实锤）。现在：
    #   - 峰值按 (layer, id) 去重计数，重复条目不凑数；
    #   - 声明 actor 按 scenario_id 身份对账：每个声明 id 必须在
    #     scene/frame 真值中出现（补给车 scenario_id 在声明 id 之后
    #     分配、动态交通为负，顶替不了）；长跑（≥10 样本）要求出现
    #     ≥2 个样本，单帧瞬时凑数不算进世界；
    #   - 声明 id 重复 = 声明本身歧义，FAIL；
    #   - 实体全程不带 scenario_id（旧二进制/构造样本）且有声明 id
    #     → INCONCLUSIVE，不退回计数冒充身份；
    #   - 无 id 声明的层退回去重计数对账。
    observed_entity_max_by_layer: dict[str, int] = {"vehicle": 0, "vru": 0, "static": 0}
    _sid_frames: dict[str, dict[int, int]] = {"vehicle": {}, "vru": {}, "static": {}}
    _any_scenario_id = False
    for m in series:
        _seen: dict[str, set] = {"vehicle": set(), "vru": set(), "static": set()}
        _anon: dict[str, int] = {"vehicle": 0, "vru": 0, "static": 0}
        _frame_sids: dict[str, set] = {"vehicle": set(), "vru": set(), "static": set()}
        for e in m.get("entities") or []:
            if not isinstance(e, dict):
                continue
            layer = TRUTH_LAYER_FOR_TYPE.get(str(e.get("type", "")).lower())
            if layer not in _seen:
                continue
            eid = e.get("id")
            if isinstance(eid, bool) or not isinstance(eid, (int, float)):
                _anon[layer] += 1
            else:
                _seen[layer].add(int(eid))
            sid = e.get("scenario_id")
            if isinstance(sid, (int, float)) and not isinstance(sid, bool):
                _any_scenario_id = True
                _frame_sids[layer].add(int(sid))
        for layer in _seen:
            n = len(_seen[layer]) + _anon[layer]
            if n > observed_entity_max_by_layer[layer]:
                observed_entity_max_by_layer[layer] = n
            for sid in _frame_sids[layer]:
                _sid_frames[layer][sid] = _sid_frames[layer].get(sid, 0) + 1
    if isinstance(scenario, dict):
        _declared_ids = scenario_declared_actor_ids(scenario)
        _min_frames = 2 if len(series) >= 10 else 1
        for layer in ("vehicle", "vru", "static"):
            declared_n = scenario_layer_counts.get(layer, 0)
            observed_n = observed_entity_max_by_layer[layer]
            ids = _declared_ids.get(layer, [])
            if len(ids) != len(set(ids)):
                failures.append(
                    f"world integrity: scenario declares duplicate {layer} "
                    f"actor id(s) {sorted(ids)} — identity is ambiguous")
                continue
            if ids and not _any_scenario_id:
                failures.append(
                    f"INCONCLUSIVE [world integrity]: scene/frame entities "
                    f"carry no scenario_id — cannot verify declared {layer} "
                    f"actor identity {sorted(ids)}")
                continue
            if ids:
                missing = [i for i in ids
                           if _sid_frames[layer].get(i, 0) < _min_frames]
                if missing:
                    failures.append(
                        f"world integrity: declared {layer} actor id(s) "
                        f"{sorted(missing)} never entered the world "
                        f"(seen in <{_min_frames} sample(s); traffic_density "
                        f"supply cannot substitute for declared actors)")
                # ⑩ R3 混合声明防御：无 id 部分不能被身份分支 continue
                # 跳过——声明总数仍须由去重峰值覆盖（声明完整性门已
                # INCONCLUSIVE，这里再给计数下限，不单靠一层）。
                if declared_n > len(ids) and observed_n < declared_n:
                    failures.append(
                        f"world integrity: scenario declares {declared_n} "
                        f"{layer} actor(s) ({len(ids)} with id) but "
                        f"scene/frame truth never held more than "
                        f"{observed_n} distinct {layer} entities — "
                        f"unidentified declared actors did not all enter "
                        f"the world")
                continue
            if declared_n > 0 and observed_n < declared_n:
                failures.append(
                    f"world integrity: scenario declares {declared_n} {layer} actor(s) "
                    f"but scene/frame truth never held more than {observed_n} distinct "
                    f"{layer} entit{'y' if observed_n == 1 else 'ies'} — declared "
                    f"actors did not all enter the world (degraded/empty world?)"
                )

    # ── 方向三：NPC 变道/加塞完成可观测 ──
    # 场景声明 expect_npc_lane_change ⇒ 必须看到 scene.npc.lane_changes_completed>=1。
    # 只看 ai_state 曾经等于 LaneChange 会漏掉"置了状态但一帧中止"的旧缺陷
    # （2026-11 修复前 MOBIL 正是如此），所以判据必须落在**完成计数**上。
    expect_npc_lc = bool(criteria.get("expect_npc_lane_change", False))
    reported_npc = None
    for s in reversed(samples):
        scene_m = (s.get("metrics") or {}).get("scene") if isinstance(s, dict) else None
        cand = scene_m.get("npc") if isinstance(scene_m, dict) else None
        if isinstance(cand, dict):
            reported_npc = cand
            break
    npc_lane_changes_completed = 0
    if reported_npc is not None:
        try:
            npc_lane_changes_completed = int(
                reported_npc.get("lane_changes_completed", 0) or 0)
        except (TypeError, ValueError):
            npc_lane_changes_completed = 0
    if expect_npc_lc:
        if require(failures, "npc_lane_change", {
            "scenario expects an NPC lane change but no scene.npc block ever "
            "reached the evaluator (scene/frame→monitor passthrough broken)":
                reported_npc is not None,
        }):
            if npc_lane_changes_completed < 1:
                failures.append(
                    f"scenario expects an NPC lane change but none completed "
                    f"(scene.npc.lane_changes_completed={npc_lane_changes_completed}) "
                    f"— MOBIL/choreography set the state but the change never finished"
                )

    # ── 方向三：无保护左转必须真完成（不是"直行通过"）──
    left_turn_completed = False
    if criteria.get("left_turn_completed"):
        final_ego = (((last or {}).get("metrics") or {}).get("scene") or {}).get("ego") or {}
        ego_cfg = scenario.get("ego") if isinstance(scenario, dict) else {}
        try:
            y0 = float((ego_cfg or {}).get("y", 0.0))
            yf = float(final_ego.get("y", y0))
            hf = float(final_ego.get("heading", 0.0))
        except (TypeError, ValueError):
            y0 = yf = hf = 0.0
        dh = (hf - math.pi / 2.0 + math.pi) % (2.0 * math.pi) - math.pi
        left_turn_completed = (yf - y0 >= 10.0) and (abs(dh) <= 0.35)
        if not left_turn_completed:
            failures.append(
                f"left turn not completed: final y={yf:.1f} (start {y0:.1f}), "
                f"heading={hf:.2f} rad (expected ≈{math.pi/2:.2f}) — "
                f"ego drove through instead of turning left"
            )

    # ── 方向三：声明 npc_routes ⇒ 多 OD 链上必须真分到 NPC ──
    declared_npc_routes = scenario.get("npc_routes") if isinstance(scenario, dict) else None
    npc_route_spawned = 0
    if isinstance(reported_td, dict):
        try:
            npc_route_spawned = int(reported_td.get("npc_route_spawned", 0) or 0)
        except (TypeError, ValueError):
            npc_route_spawned = 0
    if isinstance(declared_npc_routes, list) and declared_npc_routes:
        if require(failures, "npc_multi_route", {
            "scenario declares npc_routes but no traffic_density block reached the "
            "evaluator": reported_td is not None,
        }):
            if npc_route_spawned < 1:
                failures.append(
                    f"scenario declares npc_routes={declared_npc_routes} but flowsim "
                    f"spawned no NPC on those chains (npc_route_spawned=0) — "
                    f"multi-OD route assignment did not happen"
                )

    # ── 方向三：声明 pedestrian_ratio ⇒ 世界里必须出现行人 ──
    declared_ped_ratio = 0.0
    if isinstance(declared_td, dict):
        try:
            declared_ped_ratio = float(declared_td.get("pedestrian_ratio", 0.0) or 0.0)
        except (TypeError, ValueError):
            declared_ped_ratio = 0.0
    pedestrian_max = 0
    for m in series:
        ents = m.get("entities") or []
        n_ped = sum(1 for e in ents
                    if isinstance(e, dict) and e.get("type") == "pedestrian")
        pedestrian_max = max(pedestrian_max, n_ped)
    if declared_ped_ratio > 0.0:
        if require(failures, "pedestrian_spawn", {
            "scenario declares traffic_density.pedestrian_ratio but no scene "
            "samples were collected to check pedestrian entities":
                bool(series),
        }):
            if pedestrian_max < 1:
                failures.append(
                    f"scenario declares pedestrian_ratio={declared_ped_ratio:.2f} "
                    f"but no pedestrian entity ever appeared in scene/frame"
                )

    # 预警提前量 FAIL/WARN（仅当发生过临界事件时才判定）
    if perception["critical_event_count"] > 0:
        min_lead = perception["warning_lead_min_gate_s"]
        if min_lead < WARNING_LEAD_FAIL_S:
            failures.append(
                f"warning lead time too short: min={min_lead:.2f}s "
                f"({perception['critical_event_count']} critical events, "
                f"FAIL < {WARNING_LEAD_FAIL_S:.1f}s)"
            )
        elif min_lead < WARNING_LEAD_WARN_S:
            warnings.append(
                f"warning lead time short: min={min_lead:.2f}s "
                f"({perception['critical_event_count']} critical events, "
                f"WARN < {WARNING_LEAD_WARN_S:.1f}s)"
            )

    # ── 险情门禁（L3-P0②）：把"险些相撞"从报告项升级为 FAIL ──
    # 判据取逐帧同车道最近前车时距（min_ttc_gate_s），已排除机动帧与近静止帧。
    # 单帧硬线（TTC_MIN_ABS_S）任何场景不可放宽；场景线可被 pass_criteria 覆盖
    # （键 ttc_min_fail_s / ttc_min_warn_s / ttc_critical_speed_floor_mps）。
    scenario_id = scenario_name
    ttc_min_fail = float(criteria.get("ttc_min_fail_s",
                                       _scenario_gate(scenario_id, "ttc_min_fail_s", TTC_MIN_FAIL_S)))
    ttc_min_warn = float(criteria.get("ttc_min_warn_s",
                                       _scenario_gate(scenario_id, "ttc_min_warn_s", TTC_MIN_WARN_S)))
    ttc_speed_floor = float(criteria.get(
        "ttc_critical_speed_floor_mps",
        _scenario_gate(scenario_id, "ttc_critical_speed_floor_mps", TTC_CRITICAL_SPEED_FLOOR_MPS)))
    ttc_gate = perception.get("min_ttc_gate_s")
    ttc_gate_speed = float(perception.get("min_ttc_gate_speed_mps", 0.0) or 0.0)
    crit_max_fail = int(criteria.get(
        "critical_event_max_fail",
        _scenario_gate(scenario_id, "critical_event_max_fail", CRITICAL_EVENT_MAX_FAIL)))
    if ttc_gate is not None:
        if ttc_gate < TTC_MIN_ABS_S:
            failures.append(
                f"collision risk: min same-lane TTC {ttc_gate:.3f}s at {ttc_gate_speed:.1f} m/s "
                f"(imminent contact — hard limit {TTC_MIN_ABS_S:.2f}s, no scenario may loosen)"
            )
        elif ttc_gate < ttc_min_fail and ttc_gate_speed >= ttc_speed_floor:
            failures.append(
                f"collision risk: min same-lane TTC {ttc_gate:.2f}s at {ttc_gate_speed:.1f} m/s "
                f"(FAIL < {ttc_min_fail:.2f}s at speed >= {ttc_speed_floor:.0f} m/s)"
            )
        elif ttc_gate < ttc_min_warn:
            warnings.append(
                f"collision risk: min same-lane TTC {ttc_gate:.2f}s at {ttc_gate_speed:.1f} m/s "
                f"(WARN < {ttc_min_warn:.2f}s)"
            )
    if perception["critical_event_count"] > crit_max_fail:
        warnings.append(
            f"many critical proximity events: {perception['critical_event_count']} "
            f"(WARN > {crit_max_fail}) — sustained close following"
        )

    # ── 舒适性门禁（L3-P0②）：jerk 与加速度 RMS 超限 FAIL ──
    # 判据形态：**连续** COMFORT_JERK_CONSEC_FAIL_FRAMES 帧超阈才算 FAIL，
    # 单帧极值只 WARN（理由见常量处实测注释；p95 ≤ WARN 时记 spike-only）；
    # 另有单帧野尖峰硬线（COMFORT_JERK_SPIKE_FAIL_FACTOR × 阈值）。
    jerk_max = float(formal_metrics.get("comfort_jerk_max_mps3", 0.0) or 0.0)
    jerk_p95_raw = formal_metrics.get("comfort_jerk_p95_mps3")
    jerk_p95 = float(jerk_p95_raw) if isinstance(jerk_p95_raw, (int, float)) else None
    jerk_run = int(formal_metrics.get("comfort_jerk_max_run_frames", 0) or 0)
    jerk_fail = resolve_jerk_fail_mps3(criteria, scenario_id)
    jerk_warn = float(criteria.get("jerk_max_warn_mps3",
                                    _scenario_gate(scenario_id, "jerk_max_warn_mps3", COMFORT_JERK_MAX_WARN_MPS3)))
    jerk_spike = jerk_fail * COMFORT_JERK_SPIKE_FAIL_FACTOR
    accel_rms = float(formal_metrics.get("comfort_accel_rms_mps2", 0.0) or 0.0)
    if jerk_run >= COMFORT_JERK_CONSEC_FAIL_FRAMES:
        failures.append(
            f"comfort: jerk sustained — {jerk_run} consecutive cruise frames > "
            f"{jerk_fail:.1f} m/s³ (peak {jerk_max:.1f}); sustained harshness, "
            f"not a one-frame brake onset (ISO 2631 comfort band ~10)"
        )
    elif jerk_max > jerk_spike:
        failures.append(
            f"comfort: jerk spike {jerk_max:.1f} m/s³ single-frame exceeds "
            f"{COMFORT_JERK_SPIKE_FAIL_FACTOR:g}× the {jerk_fail:.1f} line "
            f"(not a brake-onset transient — something is wrong physically)"
        )
    elif jerk_max > jerk_fail:
        spike_only = (
            jerk_p95 is not None
            and jerk_p95 <= jerk_warn
            and jerk_max <= COMFORT_JERK_MAX_FAIL_MPS3
        )
        if spike_only:
            warnings.append(
                f"comfort: jerk max {jerk_max:.1f} m/s³ exceeds {jerk_fail:.1f} "
                f"but p95 {jerk_p95:.2f} ≤ warn {jerk_warn:.1f} (spike-only → WARN)"
            )
        else:
            failures.append(
                f"comfort: jerk max {jerk_max:.1f} m/s³ exceeds {jerk_fail:.1f} "
                f"(ISO 2631 comfort band ~10; accelerometer-grade ride)"
            )
    elif jerk_max > jerk_warn:
        warnings.append(
            f"comfort: jerk max {jerk_max:.1f} m/s³ (WARN > {jerk_warn:.1f}; "
            f"longest consecutive over-{jerk_fail:.1f} run = {jerk_run} frame(s), "
            f"FAIL needs {COMFORT_JERK_CONSEC_FAIL_FRAMES})"
        )
    if accel_rms > COMFORT_ACCEL_RMS_MAX_WARN_MPS2:
        warnings.append(
            f"comfort: accel RMS {accel_rms:.2f} m/s² (WARN > {COMFORT_ACCEL_RMS_MAX_WARN_MPS2:.1f})"
        )
    jerk_p95_fail = float(criteria.get("jerk_p95_fail_mps3", max(jerk_warn, 12.0)))
    if jerk_p95 is not None and jerk_p95 > jerk_p95_fail:
        failures.append(
            f"comfort: jerk p95 {jerk_p95:.2f} m/s³ exceeds {jerk_p95_fail:.1f} m/s³ "
            f"(sustained longitudinal roughness)"
        )

    # ── 感知降频检测 ──
    # 场景有 entities 但 obstacles 长期为空 → 感知链路降频/掉线。
    # ⚠️ 这里**不再自己重算**覆盖率（旧实现是第二份实现，且分母没锥内化）：直接复用
    # _compute_perception_metrics 的口径 —— 它对 sensor 模式只统计"有**可观测**真值
    # 障碍"的帧，否则"真值全程在视锥外"的场景会被判成感知掉线（物理不可见≠掉线）。
    perception_coverage = perception["perception_coverage"]
    # 只有在真值里真的出现过（可观测的）障碍物时才做检测
    # （空场景无 NPC 时不应触发感知告警）
    has_seen_obs = perception["truth_count_overall"] > 0
    if has_seen_obs and perception_coverage < 0.3:
        failures.append(f"perception dropout: truth obstacles present but perception "
                        f"output in only {perception_coverage*100:.1f}% of those frames")
    elif has_seen_obs and perception_coverage < 0.7:
        warnings.append(f"perception degradation: perception output in "
                        f"{perception_coverage*100:.1f}% of truth-obstacle frames")

    # ── L3-P1：ODD / TOR / MRM 行为门禁（方向六）──
    # 只在场景声明了 l3_expect 时启用（默认场景零影响）。声明即要求：
    #   * odd_exit          — ODD 必须真的退出过（分类器判 out，非强制）
    #   * tor_requested     — TOR 状态机必须进入过 TOR_REQUESTED
    #   * driver_takeover   — 必须观察到驾驶员接管（DMS 按时接管）
    #   * tor_timeout_mrm   — 必须 TOR 超时 → MRM → 停稳
    #   * mrm_stop          — MRM 必须真的把车停住（速度收敛到 ~0 且保持）
    #   * degrade_level_min / degrade_reason — 降级等级与原因同帧命中
    #   * loc_untrustworthy / loc_reason / loc_untrustworthy_final
    #   * inject_dropped_min / inject_topic / inject_causal — 注入真生效且
    #     因果顺序成立（注入前健康 → 丢弃 → 定位转不可信）
    #   * odd_violation     — ODD 退出原因命中声明项
    #   * final_speed_max_mps — 末数帧停稳
    # 缺失遥测 = 无法判定 → FAIL（require 语义），不能静默 PASS。
    # ⑫ R10：原值透传，非 dict 声明由 _evaluate_l3_expectations
    # FAIL；旧 isinstance 过滤让 "mrm_stop" 这类声明整段不进判定。
    l3_expect = criteria.get("l3_expect", {})
    l3_summary = _evaluate_l3_expectations(series, l3_expect)
    failures.extend(l3_summary["failures"])
    warnings.extend(l3_summary["warnings"])

    # ── 开放空间泊车终态门禁 (Milestone M3: parking_goal_expect) ──
    parking_goal = scenario.get("parking_goal") if isinstance(scenario, dict) and isinstance(scenario.get("parking_goal"), dict) else {}
    parking_slots = scenario.get("parking_slots") if isinstance(scenario, dict) and isinstance(scenario.get("parking_slots"), list) else []
    parking_goal_expect = criteria.get("parking_goal_expect", {})
    if not isinstance(parking_goal_expect, dict):
        failures.append(
            f"pass_criteria.parking_goal_expect must be an object, got "
            f"{type(parking_goal_expect).__name__}")
        parking_goal_expect = {}
    pg_summary = None
    if parking_goal_expect and parking_goal:
        home_slot = None
        park_out = scenario.get("park_out") if isinstance(scenario, dict) else None
        if isinstance(scenario, dict) and scenario.get("commute_return") and isinstance(park_out, dict):
            home_slot = {
                "commute_return": True,
                "x": park_out.get("slot_x", 0.0),
                "y": park_out.get("slot_y", 0.0),
                "heading": park_out.get("slot_heading", 0.0),
            }
        pg_summary = _evaluate_parking_goal_expectations(
            series,
            parking_goal,
            parking_goal_expect,
            collision_count=collision_pub + collision_log_count,
            parking_slots=parking_slots,
            home_slot=home_slot,
        )
        failures.extend(pg_summary["failures"])
        warnings.extend(pg_summary["warnings"])

    time_axis = sim_timestamps if len(sim_timestamps) == len(series) else [
        _sample_time_seconds(s) if "t_demo" in s
        else (_finite_number(s.get("timestamp")) or 0.0)
        for s in samples
    ]
    # Sum only intervals whose two endpoints are both moving. The old
    # first-to-last moving-frame span counted every stop in between: 1s moving
    # + 600s stopped + 1s moving reported 601s and passed min_active_duration.
    # Both-moving intervals also keep sparse moving samples (10s apart) valid
    # while excluding long parked tails.
    active_duration_s = 0.0
    speeds_all = [abs(float(s.get("speed", 0.0) or 0.0)) for s in series]
    for i in range(1, len(time_axis)):
        if speeds_all[i - 1] > 0.20 and speeds_all[i] > 0.20:
            dt = time_axis[i] - time_axis[i - 1]
            if dt > 0.0:
                active_duration_s += dt
    active_duration_s = round(active_duration_s, 2)

    summary = {
        "scenario": scenario_name or "(unknown)",
        "parking_goal_pos_err_m": pg_summary["pos_err"] if pg_summary else None,
        "parking_goal_heading_err_deg": pg_summary["heading_err_deg"] if pg_summary else None,
        "selected_slot_index": pg_summary["selected_slot_index"] if pg_summary else None,
        "samples": len(samples),
        "duration_s": max(0.0, (_finite_number(samples[-1].get("timestamp")) or 0.0) - (_finite_number(samples[0].get("timestamp")) or 0.0)),
        # 仿真钟跨度（权威）；None = 样本里没有 metrics.scene.t_us（回退墙钟）
        "sim_duration_s": (sim_timestamps[-1] - sim_timestamps[0]) if sim_timestamps else None,
        "active_duration_s": active_duration_s,
        "x_delta_m": progress,
        "avg_speed_mps": avg_speed,
        "max_speed_mps": max(speeds),
        "max_lane_error_m": max_lane_error,
        "max_lane_error_at_s": max(0.0, (_finite_number(samples[max_lane_index].get("timestamp")) or 0.0) - (_finite_number(samples[0].get("timestamp")) or 0.0)),
        "max_lane_error_y": series[max_lane_index]["y"],
        "max_lane_error_speed_mps": series[max_lane_index]["speed"],
        "lane_match_coverage": lm_coverage,
        "lane_keep_worst_offset_m": lane_keep_worst_offset,
        "lane_keep_straddle_frames": lane_straddle_frames,
        "lane_keep_straddle_ratio": lane_straddle_ratio,
        "lane_keep_straddle_max_consecutive": lane_straddle_consec_max,
        "lane_keep_center_cross_frames": lane_center_cross_frames,
        "lane_keep_center_cross_ratio": lane_center_cross_ratio,
        "lane_keep_max_excess_m": lane_keep_max_excess,
        "max_abs_llt_offset_m": max_abs_llt_offset_m,
        "max_lane_offset_m": max_lane_offset_m,
        "min_road_margin_m": min_road_margin,
        "min_road_margin_at_s": max(0.0, (_finite_number(samples[min_road_margin_index].get("timestamp")) or 0.0) - (_finite_number(samples[0].get("timestamp")) or 0.0)),
        "steer_saturation_ratio": steer_saturation_ratio,
        "yaw_rate_rms_radps": yaw_rate_rms,
        "max_yaw_rate_radps": max_yaw_rate,
        "heading_flip_rate_hz": heading_flip_rate,
        "low_speed_ratio": low_speed_ratio,
        "stagnation_duration_s": stagnation_duration_s,
        "lane_change_count": lane_change_count,
        "has_noa_route": has_noa_route,
        "driver_modes_seen": driver_modes_seen,
        "reached_noa": reached_noa,
        "route_lane_active": route_lane_active,
        "steer_rate_rms_per_s": steer_rate_rms,
        "max_steer_rate_per_s": max_steer_rate,
        "steer_flip_rate_hz": steer_flip_rate,
        "max_npc_speed_mps": max_npc_speed,
        "max_npc_lateral_speed_mps": max_npc_lateral_speed,
        "collision_topic_pub": collision_pub,
        "topic_freq_hz": {topic: float(topics.get(topic, {}).get("freq", 0.0) or 0.0) for topic in TOPIC_MIN_FREQ},
        "inference_topic_active": inference_topic_active,
        "inference_freq_hz": inference_freq,
        "shadow_speed_mae_settled": shadow_mae,
        "shadow_speed_mae_full": shadow_metrics["full_mae"],
        "shadow_settled_samples": shadow_metrics["settled_n"],
        "shadow_gate_supported": shadow_metrics["gate_supported"],
        "shadow_gate_ready": shadow_metrics["gate_ready"],
        "shadow_steer_mae": shadow_metrics.get("steer_mae"),
        "shadow_steer_rmse": shadow_metrics.get("steer_rmse"),
        "shadow_ade": shadow_metrics.get("ade"),
        "shadow_fde": shadow_metrics.get("fde"),
        "has_traffic_lights": bool(scenario_lights),
        "red_light_violation": red_light_violation,
        "red_light_violation_details": red_light_violation_details,
        "green_phase_max_stop_s": green_phase_max_stop_s,
        # Task 5：分层识别率 + 预警提前量
        "recognition_rate_vehicle": round(perception["recognition_rate_vehicle"], 3),
        "recognition_rate_vru": round(perception["recognition_rate_vru"], 3),
        "recognition_rate_static": round(perception.get("recognition_rate_static", 1.0), 3),
        "recognition_rate_overall": round(perception["recognition_rate_overall"], 3),
        "recognition_rate_by_type": perception["recognition_rate_by_type"],
        "truth_count_vehicle": perception["truth_count_vehicle"],
        "truth_count_vru": perception["truth_count_vru"],
        "truth_count_static": perception.get("truth_count_static", 0),
        "truth_count_overall": perception["truth_count_overall"],
        "warning_lead_avg_s": round(perception["warning_lead_avg_s"], 3),
        "warning_lead_min_s": round(perception["warning_lead_min_s"], 3),
        "warning_lead_min_gate_s": round(perception["warning_lead_min_gate_s"], 3),
        "critical_event_count": perception["critical_event_count"],
        "min_ttc_s": perception["min_ttc_s"],
        "min_ttc_gate_s": (round(perception["min_ttc_gate_s"], 3)
                           if perception["min_ttc_gate_s"] is not None else None),
        "min_ttc_gate_speed_mps": round(perception["min_ttc_gate_speed_mps"], 3),
        "perceived_track_count": perception["perceived_track_count"],
        "perception_coverage": round(perception["perception_coverage"], 3),
        "perceived_count_avg": round(perception["perceived_count_avg"], 3),
        "perception_metric_source": "scene.perceived (perception/obstacles)",
        "liveness": {k: {"unique": v["unique"], "dead": v["dead"]}
                     for k, v in liveness.items()},
        "scenario_actor_counts": scenario_layer_counts,
        # ⑩ 世界完整性对账的观测侧（全程峰值，按层）。
        "observed_entity_max_by_layer": observed_entity_max_by_layer,
        # D3-2: traffic_density 自动补给结果（0 = 场景未声明，或声明了但没落进世界）。
        # 记进 summary 使 baseline/回归能覆盖"密度场景真的补给了 NPC"这件事。
        "traffic_density_cars_per_km": declared_cars_per_km,
        "traffic_density_spawned": traffic_density_spawned,
        "npc_lane_changes_completed": npc_lane_changes_completed,
        "pedestrian_max": pedestrian_max,
        "npc_route_spawned": npc_route_spawned,
        "left_turn_completed": left_turn_completed,
        "bev_obstacles_hz": bev_obstacles_hz,
        "bev_shadow_count": bev_shadow_count,
        "bev_truth_count": bev_truth_count,
        # behavior 指标（从最后一个 sample 的 metrics.behavior 提取，
        # 仅在 behavior/state 已发布时可用）
        "behavior_state": last.get("metrics", {}).get("behavior", {}).get("state", ""),
        "behavior_obs_count": int(last.get("metrics", {}).get("behavior", {}).get("obs_count", 0) or 0),
        "best_gap_m": float(last.get("metrics", {}).get("behavior", {}).get("best_gap", -1.0) or -1.0),
        "lead_speed_mps": float(last.get("metrics", {}).get("behavior", {}).get("lead_speed", 0.0) or 0.0),
        "desired_gap_m": float(last.get("metrics", {}).get("behavior", {}).get("desired_gap", 0.0) or 0.0),
        # 车道索引直接取 int(...)：旧写法 int(x or -1) 会把**合法车道 0** 误判成 -1
        # （0 是 falsy），于是"压线时 committed_lane=-1"的判读有一半是显示 bug。
        # 缺失/非数值才回退 -1。
        "committed_lane": _lane_idx(last.get("metrics", {}).get("behavior", {}).get("committed_lane")),
        "target_lane": _lane_idx(last.get("metrics", {}).get("behavior", {}).get("target_lane")),
        "blocked": bool(last.get("metrics", {}).get("behavior", {}).get("blocked", False)),
        "worthwhile": bool(last.get("metrics", {}).get("behavior", {}).get("worthwhile", False)),
        "formal_metrics": formal_metrics,
    }

    # ── 门禁有效性：指标交叉一致性 ────────────────────────────
    # 发生了碰撞，却报出 51s 的预警提前量 —— 这两个数不可能同时成立，
    # 说明 warning_lead 算的是另一个目标（远处某辆车的首次检测），
    # 与真正撞上的那个无关。指标与事实错配时，漂亮数字比没有数字更糟：
    # 它让"感知 100% 却撞了"看起来像个谜，而不是一个 bug。
    if collision_pub > 0 or collision_log_count > 0:
        lead = perception["warning_lead_min_s"]
        if perception["critical_event_count"] <= 0:
            failures.append(
                "METRIC MISMATCH: collision occurred but critical_event_count=0 "
                "— the TTC/critical-event detector never saw the object that "
                "was actually hit"
            )
        elif math.isfinite(lead) and lead > 5.0:
            failures.append(
                f"METRIC MISMATCH: collision occurred yet warning_lead_min="
                f"{lead:.1f}s — the reported lead time is computed against a "
                f"different target than the collision partner"
            )

    # ── max_duration_s 超时检查 ──
    # 场景声明了 max_duration_s (>0) 时，实际运行时长不能超过它。
    # 这捕获"demo 卡住但 ego 仍在微小前进、碰撞数为 0"的退化场景——
    # 之前评估器从不检查此字段，所有场景的"超时即 FAIL"语义在 CI 中失效。
    #
    # 度量改用**仿真钟**（fallback 墙钟）：墙钟跨度含 demo.sh 启动/收尾与机器负载，
    # 同一场景本机 59.9→63.3s 随负载漂移，60s 场景被 +1.0s 容差反复误判 FAIL；
    # 仿真相同时长只有 59.3s（2026-09-23 实测 curve_road，A/B 证明与本批改动无关）。
    # 墙钟超了而仿真没超 → WARN（保留可见性：那是机器慢/启动开销，不是"没跑完"）。
    max_duration = float(criteria.get("max_duration_s", 0.0) or 0.0)
    # 允许 1.0s 采样周期与调度抖动容限（sample interval 0.25s，避免 60.001s > 60.0s 误报）
    wall_span = float(summary["duration_s"])
    sim_span = summary.get("sim_duration_s")
    span_checked = float(sim_span) if isinstance(sim_span, (int, float)) else wall_span
    span_label = "simulation time" if isinstance(sim_span, (int, float)) else "wall-clock span"
    if max_duration > 0.0 and span_checked > max_duration + 1.0:
        failures.append(
            f"exceeded max duration: {span_checked:.1f}s > {max_duration:.1f}s"
            f" ({span_label})"
        )
    elif (max_duration > 0.0 and isinstance(sim_span, (int, float))
          and wall_span > max_duration + 1.0):
        warnings.append(
            f"wall-clock span {wall_span:.1f}s exceeds declared {max_duration:.1f}s "
            f"but simulation time is {sim_span:.1f}s — startup/teardown or machine "
            f"load, not a hanging run"
        )

    min_active_duration = float(criteria.get("min_active_duration_s", 0.0) or 0.0)
    if min_active_duration > 0.0 and active_duration_s < min_active_duration:
        failures.append(
            f"active driving duration too short: {active_duration_s:.1f}s < {min_active_duration:.1f}s"
        )

    # ── L3-P1（方向六）：ODD / TOR / MRM 观测事实 ──
    # 场景未声明 l3_expect 时仍如实输出（默认场景 ODD 在域、TOR=ACTIVE），
    # 让"L3 链路还活着"可被回归对比；判据本身在上文的 _evaluate_l3_expectations。
    summary["l3_odd_exit_observed"] = any(f.get("odd_in_odd") is False for f in series)
    summary["l3_odd_violations_seen"] = sorted({
        v for f in series for v in (f.get("odd_violations") or ())})
    summary["l3_tor_states_seen"] = sorted({
        f.get("tor_state", "") for f in series if f.get("tor_state")})
    summary["l3_tor_requested_frames"] = sum(
        1 for f in series if f.get("tor_state") == "TOR_REQUESTED")
    summary["l3_mrm_active_frames"] = sum(1 for f in series if f.get("mrm_active") is True)
    summary["l3_expect"] = sorted(
        k for k, v in l3_expect.items() if v) if isinstance(l3_expect, dict) else []
    # ⑫ r157：降级/定位/注入观测事实（同上，未声明也如实输出供回归对比）
    _levels = [v for f in series if (v := _frame_degrade_level(f)) is not None]
    summary["degrade_max_level"] = max(_levels) if _levels else None
    summary["degrade_reasons_seen"] = sorted({
        f.get("degrade_reason_name") for f in series
        if f.get("degrade_reason_name") and f.get("degrade_reason_name") != "none"})
    summary["loc_untrustworthy_observed"] = any(
        f.get("loc_trustworthy") is False for f in series)
    # 末帧口径与 loc_untrustworthy_final 判定一致：末帧遥测缺失
    # 就如实 None，不拿最后一个观测帧冒充末帧。
    summary["loc_trustworthy_final"] = (
        series[-1].get("loc_trustworthy") if series else None)
    summary["loc_reasons_seen"] = sorted({
        r for f in series for r in (f.get("loc_reasons") or ())})
    # heading_mismatch 偶发采样记账（2027-01-02）：3σ 设计下位移恰在
    # 1.5m 附近时单帧假 mismatch 概率约 0.2%，dwell 1.0s 保护降级不
    # 误升，但上面的并集把单帧瞬态也记进基线，跑次间采到/没采到就
    # 翻转 diff。补帧计数与 sustained 版（>=4 采样帧≈1s dwell）供基线
    # 对比用瞬态过滤口径；并集保留可查，判据不动。
    _loc_counts = {}
    for f in series:
        for r in set(f.get("loc_reasons") or ()):
            _loc_counts[r] = _loc_counts.get(r, 0) + 1
    summary["loc_reasons_frame_counts"] = dict(sorted(_loc_counts.items()))
    summary["loc_reasons_sustained"] = sorted(
        r for r, c in _loc_counts.items() if c >= 4)
    _dropped = [v for f in series if (v := _frame_dropped(f)) is not None]
    summary["fault_inject_dropped_max"] = max(_dropped) if _dropped else None
    summary["fault_inject_topics_seen"] = sorted({
        t for f in series for t in (f.get("fault_inject_topics") or ())})

    return failures, warnings, summary


def main() -> int:
    parser = argparse.ArgumentParser(description="Evaluate FlowEngine demo behavior.")
    parser.add_argument("--duration", type=int, default=0, help="demo run duration in seconds (0=auto-detect from scenario)")
    parser.add_argument("--interval", type=float, default=0.25, help="JSON sample interval in seconds")
    parser.add_argument("--json-file", type=Path, default=None)
    parser.add_argument("--no-run", action="store_true", help="evaluate current JSON/logs without starting demo.sh")
    parser.add_argument("--scenario", type=str, default=None,
                        help="scenario JSON path; temporarily overrides flowsim.scenario_file for this run")
    parser.add_argument("--start-s", type=float, default=None,
                        help="override ego start at route arc length (meters)")
    parser.add_argument("--start-d", type=float, default=None,
                        help="override ego lateral offset from route reference (meters)")
    parser.add_argument("--json-out", type=Path, default=None,
                        help="write the machine-readable evaluation result to this JSON path")
    parser.add_argument("--run-id", type=str, default=None,
                        help="stable caller-supplied evaluation run identifier")
    parser.add_argument("--mode", choices=("open_loop", "closed_loop", "road_test"),
                        default="closed_loop",
                        help="evaluation mode recorded in the result envelope")
    parser.add_argument("--require-safety-evidence", action="store_true",
                        help="require injected raw_cmd timeout evidence with L3 emergency stop")
    parser.add_argument("--max-lane-offset-m", type=float, default=None,
                        help="D2-10 gate threshold (m); overrides suite/criteria; default lane_width/2-0.1")
    parser.add_argument("--enforce-max-lane-offset", action="store_true",
                        help="D2-10: escalate max_lane_offset over-threshold from WARN to FAIL "
                             "(default WARN so CI demo_evaluator stays non-blocking until 4x3)")
    args = parser.parse_args()
    if args.json_file is None:
        args.json_file = runtime_topology_path()

    # Auto-detect duration from scenario if not explicitly given
    duration = args.duration
    if duration <= 0 and not args.no_run:
        scenario_cfg = load_scenario_for_duration(args.scenario)
        if scenario_cfg and scenario_cfg.get("duration_s", 0) > 0:
            duration = int(scenario_cfg["duration_s"])
        if duration <= 0:
            duration = 60  # fallback

    if args.no_run:
        data = load_json(args.json_file)
        if not data:
            samples = []
        else:
            # 如果能从 ring buffer（monitor_node.c samples 数组）读到多帧，
            # 用 ring buffer 重建时序 —— 否则只有 1 帧快照，所有时序检查都无效。
            ring = data.get("samples", [])
            if isinstance(ring, list) and len(ring) >= 3:
                samples = []
                base_scene = data.get("metrics", {}).get("scene", {})
                base_lane = base_scene.get("lane", {})
                base_ego = base_scene.get("ego", {})
                base_metrics = data.get("metrics", {})
                base_vehicle = base_metrics.get("vehicle", {})
                base_driver = base_metrics.get("driver_mode", "NA:READY")
                base_route = base_metrics.get("route_lane", 0)
                base_behavior = base_metrics.get("behavior", {})
                base_safety_evidence = base_metrics.get("safety_evidence")
                base_obstacles = base_scene.get("obstacles", [])
                base_entities = base_scene.get("entities", [])

                for r in ring:
                    rx = float(r.get("x", base_ego.get("x", 0)))
                    ry = float(r.get("y", base_ego.get("y", 0)))
                    rh = float(r.get("heading", base_ego.get("heading", 0)))
                    rs = float(r.get("speed", base_ego.get("speed", 0)))
                    rst = float(r.get("steer", base_ego.get("steer", 0)))

                    ego = dict(base_ego)
                    ego["x"] = rx
                    ego["y"] = ry
                    ego["heading"] = rh
                    ego["speed"] = rs
                    ego["steer"] = rst
                    vehicle = dict(base_vehicle)
                    vehicle["x"] = rx
                    vehicle["y"] = ry
                    vehicle["speed"] = rs

                    samples.append({
                        "timestamp": float(r.get("t", data.get("timestamp", 0))),
                        "t_demo": 0.0,  # filled from the first ring timestamp below
                        "metrics": {
                            "scene": {
                                "ego": ego,
                                "lane": base_lane,
                                "obstacles": base_obstacles,
                                "entities": base_entities,
                            },
                            "vehicle": vehicle,
                            "driver_mode": base_driver,
                            "route_lane": base_route,
                            "behavior": base_behavior,
                            "safety_evidence": base_safety_evidence,
                        },
                    })
                if samples:
                    ring_t0 = float(samples[0].get("timestamp", 0.0) or 0.0)
                    for sample in samples:
                        sample["t_demo"] = _timestamp_delta_seconds(
                            float(sample.get("timestamp", 0.0) or 0.0), ring_t0
                        )
            else:
                samples = [data]
        returncode = 0
        criteria, scenario_name, has_noa_route, road, traffic_lights = load_scenario_criteria_from_pipeline()
    else:
        # 默认场景：从 pipeline.json 的 flowsim.scenario_file 读取（即 city_to_highway_full）。
        # 旧实现不传 --scenario 给 demo.sh，demo.sh 用 DEFAULT_SCENARIO=infinite_straight
        # 覆盖 pipeline.json，导致 planning 运行时加载无 route 的场景，NOA 永远不升级。
        # 这里显式把 pipeline.json 里的 scenario_file 传给 demo.sh，确保 demo.sh 用
        # 该场景而非 DEFAULT_SCENARIO。args.scenario 优先级最高（用户显式指定）。
        effective_scenario = args.scenario
        if not effective_scenario:
            # 与 demo.sh 的 DEFAULT_SCENARIO 对齐（用户实际看到的场景），
            # pipeline.json 的旧 scenario_file 仅作兜底。
            effective_scenario = _default_demo_scenario_path()
        with pipeline_scenario_override(effective_scenario):
            _collect_diag: dict = {}
            samples, returncode = collect_samples(duration, args.json_file, args.interval,
                                                  scenario=effective_scenario,
                                                  start_s=args.start_s,
                                                  start_d=args.start_d,
                                                  diag=_collect_diag)
            if not samples:
                # 0 样本时把采集层的现场打出来，否则这条 FAIL 只能说
                # "no topology samples collected"，排查者无从分辨是
                # monitor 没写、写了被判陈旧（mtime 早于启动），还是内容为空。
                print("[diag] collected 0 samples — " + " ".join(
                    f"{k}={v}" for k, v in sorted(_collect_diag.items())), flush=True)
                print(f"[diag] json_file={args.json_file} demo.sh_returncode={returncode}",
                      flush=True)
                # 2026-10-31 CI flake：夜间偶发 monitor 已 init 但 topology 未写出
                # （demo.sh returncode 4）。一次自动重跑可吃掉启动竞态；仍空则照旧 FAIL。
                # FLOW_TOPO_EMPTY_RETRY=0 可关闭（本地复现时保留）。
                _retry = os.environ.get("FLOW_TOPO_EMPTY_RETRY", "1").strip().lower()
                if _retry not in ("0", "false", "no", "off"):
                    print("[retry] no topology samples; one automatic re-run", flush=True)
                    _collect_diag = {}
                    samples, returncode = collect_samples(
                        duration, args.json_file, args.interval,
                        scenario=effective_scenario,
                        start_s=args.start_s,
                        start_d=args.start_d,
                        diag=_collect_diag,
                    )
                    if not samples:
                        print("[diag] retry collected 0 samples — " + " ".join(
                            f"{k}={v}" for k, v in sorted(_collect_diag.items())),
                              flush=True)
                        print(f"[diag] json_file={args.json_file} "
                              f"demo.sh_returncode={returncode}", flush=True)
                    else:
                        print(f"[retry] recovered with {len(samples)} samples "
                              f"(demo.sh_returncode={returncode})", flush=True)
            # Read pass_criteria/route while the override is still active, otherwise
            # the context manager's restore-on-exit would make this reflect the
            # pre-override (default) scenario instead of the one just run.
            criteria, scenario_name, has_noa_route, road, traffic_lights = load_scenario_criteria_from_pipeline()
        if returncode != 0:
            print(f"demo.sh exited with code {returncode}")

    # 场景 actor 清单：识别率判据的前置对照（"本应感知到什么"）。
    # 与 criteria/road 分开加载，避免改动 load_scenario_criteria_from_pipeline
    # 的返回元组形状（三处调用方）。
    _scn_file = args.scenario or _default_demo_scenario_path()
    _scn_dict = None
    if _scn_file:
        _scn_path = Path(_scn_file)
        if not _scn_path.is_absolute():
            _scn_path = ROOT / _scn_path
        _scn_dict = load_scenario_json(_scn_path)
        if isinstance(_scn_dict, dict):
            # 城市地图场景：从内联 road_network 或外部 map_file 构建评分
            # 用的路网几何，注入 scenario 供 score()/sample_metrics() 使用。
            _map_rn = road_network_from_map_file(_scn_dict, _scn_path)
            if _map_rn is not None:
                _scn_dict["road_network"] = _map_rn

    # D2-10: CLI / env can inject max_lane_offset_m into criteria (suite harness uses CLI).
    if getattr(args, "max_lane_offset_m", None) is not None:
        criteria = dict(criteria or {})
        criteria["max_lane_offset_m"] = float(args.max_lane_offset_m)
    elif "max_lane_offset_m" not in (criteria or {}) and os.environ.get("FLOW_MAX_LANE_OFFSET_M"):
        try:
            criteria = dict(criteria or {})
            criteria["max_lane_offset_m"] = float(os.environ["FLOW_MAX_LANE_OFFSET_M"])
        except ValueError:
            pass
    if getattr(args, "enforce_max_lane_offset", False):
        criteria = dict(criteria or {})
        criteria["enforce_max_lane_offset"] = True
    elif os.environ.get("FLOW_ENFORCE_MAX_LANE_OFFSET", "").strip().lower() in (
            "1", "true", "yes", "on"):
        criteria = dict(criteria or {})
        criteria["enforce_max_lane_offset"] = True


    failures, warnings, summary = score(samples, runtime_launcher_stderr_path(), criteria,
                                         scenario_name, has_noa_route=has_noa_route,
                                         road=road, traffic_lights=traffic_lights,
                                         scenario=_scn_dict,
                                         expected_duration_s=duration if not args.no_run else None,
                                         # ⑩ R2: 声明了场景文件就武装完整性门，
                                         # 哪怕场景 JSON 坏到 dict 读不到。
                                         scenario_declared=bool(_scn_file))

    # 证据选择：优先取最近一条**故障**证据（evidence_type="safety_fault"，
    # --require-safety-evidence 的契约对象），否则回退到最近的周期状态快照
    # （safety_state，L3-P0④）。周期快照与故障证据共用 safety/evidence topic，
    # monitor 只留最后一条，故必须按类型挑，不能盲取最后一条。
    latest_safety_evidence = None
    latest_fault_evidence = None
    for sample in reversed(samples):
        candidate = sample.get("metrics", {}).get("safety_evidence")
        if not isinstance(candidate, dict):
            continue
        if latest_safety_evidence is None:
            latest_safety_evidence = candidate
        if candidate.get("evidence_type") == "safety_fault":
            latest_fault_evidence = candidate
            break
    summary["safety_evidence_present"] = latest_safety_evidence is not None
    summary["safety_fault_evidence_present"] = latest_fault_evidence is not None
    if args.require_safety_evidence:
        failures.extend(validate_safety_evidence(latest_fault_evidence
                                                  or latest_safety_evidence))

    print("\n=== FlowEngine Demo Evaluation ===")
    for key, value in summary.items():
        if key == "topic_freq_hz":
            print("topic_freq_hz:")
            for topic, freq in value.items():
                print(f"  {topic}: {freq:.1f}")
        elif key == "recognition_rate_by_type":
            print("recognition_rate_by_type:")
            for t, r in value.items():
                print(f"  {t}: {r*100:.1f}%")
        elif isinstance(value, float):
            print(f"{key}: {value:.3f}")
        else:
            print(f"{key}: {value}")

    if warnings:
        print("\nWARN:")
        for warning in warnings:
            print(f"  - {warning}")

    result = "FAIL" if failures else "PASS"
    if args.json_out:
        # ── B: NPC 轨迹补全（每帧 NPC 列表，复盘追尾无需推演） ──
        # 从 samples 中提取每帧的 entities 真值（flowsim 发布，含所有活跃 NPC）
        npc_trajectories: dict[int, list[dict]] = {}
        for s in samples:
            ts = float(s.get("timestamp", 0.0) or 0.0)
            for ent in s.get("metrics", {}).get("scene", {}).get("entities", []):
                etype = str(ent.get("type", "")).lower()
                if etype in ("car", "suv", "truck", "pedestrian", "bicycle"):
                    eid = int(ent.get("id", -1))
                    if eid < 0:
                        continue
                    if eid not in npc_trajectories:
                        npc_trajectories[eid] = []
                    npc_trajectories[eid].append({
                        "t": ts,
                        "x": float(ent.get("x", 0.0) or 0.0),
                        "y": float(ent.get("y", 0.0) or 0.0),
                        "speed": float(ent.get("speed", 0.0) or 0.0),
                    })

        # ── C: 时间轴对齐 ──
        # 首帧采样时刻 t0，所有样本输出 t_demo = t - t0（归一化到 demo 启动后秒）
        if samples:
            t0 = float(samples[0].get("timestamp", 0.0) or 0.0)
            for s in samples:
                s["t_demo"] = _timestamp_delta_seconds(
                    float(s.get("timestamp", 0.0) or 0.0), t0
                ) if t0 else 0.0

        payload = build_evaluation_payload(
            summary=summary,
            result=result,
            failures=failures,
            warnings=warnings,
            samples=samples,
            npc_trajectories={str(eid): pts for eid, pts in npc_trajectories.items()},
            safety_evidence=latest_safety_evidence,
            scenario_file=_scn_file,
            mode=args.mode,
            run_id=args.run_id,
        )
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n",
                                 encoding="utf-8")
        print(f"\nwrote evaluation result to {args.json_out}")

    if failures:
        print("\nFAIL:")
        for failure in failures:
            print(f"  - {failure}")
        return 2

    print("\nPASS: demo behavior is within the current regression envelope")
    return 0


if __name__ == "__main__":
    sys.exit(main())