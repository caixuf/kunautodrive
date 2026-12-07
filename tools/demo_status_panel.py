#!/usr/bin/env python3
"""demo_status_panel — demo 终端呈现渲染器（纯函数，无副作用）。

demo.sh 只负责取数与清屏，**所有**"给人看的文案"都在这里渲染，好处：
  1. 横幅/状态行/摘要的字段来源可单测（tests/test_demo_status_panel.py）；
  2. 口径只在一处定义——横幅/状态行/摘要共用同一渲染器与 perc_src；但 MPC 的配置口径与运行时口径本就不同，两处可能合法地不一致（详见 scripts/demo.sh 注释）。

三个子命令：
  stack   <pipeline.json>                     → 五行栈行盒（含上下边框）
  status  <topology.json> <perc_src> [width]  → 一行实时状态
  summary <topology.json> <perc_src>          → 收尾证据块

口径铁律（改代码前先读）：
  * 感知源标签来自 pipeline 里 perception 的 `mode` 参数，**不是** 拓扑里的
    `scene.source`——后者是前端渲染数据源开关（monitor_node.c:1819-1821），
    默认恒为 ground_truth，与感知是否走真点云无关。
  * 总线延迟取核心链 topic 的 `topics[].lat_us` **最大值**；`metrics.latency` 是
    fusion 的 GPS 路径延迟（fusion_node.cpp:659-663，无 GPS 样本时恒 0），
    拿它当总线延迟会把"没有 GPS 样本"显示成"零延迟"。标签写 `bus max`，
    不写 `p50`——本仓库里 p50 一律指百分位，最大值不能挂 p50 的名字。
  * 拓扑未导出的量（如 TTC）不派生、不显示，宁可少一个字段也不给假数。
  * 配置里没声明的参数，标签写"节点默认"，不冒充配置写了该键。
  * 盒宽按**终端显示宽度**算（中文全角算 2 列），不按字符数——按字符数算会
    让右边框在终端里歪 6~8 列。
"""

from __future__ import annotations

import json
import sys
import unicodedata

CORE_TOPICS = ("vehicle/state", "perception/obstacles", "planning/trajectory", "control/cmd")

# 栈行盒的上边框文案；盒宽自适应，保证各行等宽且真实配置值不被截断。
STACK_TOP_TEXT = "─ FlowSim ─→ Perception ─→ Behavior ─→ Planning ─→ Control "

# 配置里没声明该键时生效的节点默认值（与各节点 param_register 的默认值一致）。
DEFAULTS = {
    ("perception", "mode"): "ground_truth",
    ("control", "ltv_mpc_enable"): 0,
    ("sensor_model", "enable_radar"): 0,
    ("flowsim", "physics_model"): "kinematic",
}


def display_width(text):
    """终端显示宽度：CJK 全角/宽字符算 2 列，其余算 1 列。"""
    return sum(2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
               for ch in text)


def _pad(text, width):
    """按显示宽度右侧补空格，使文本在终端里占满 width 列。"""
    return text + " " * max(0, width - display_width(text))


def _params(cfg, name):
    for proc in cfg.get("processes") or []:
        if proc.get("name") == name:
            raw = proc.get("params")
            if not raw:
                return {}
            try:
                return json.loads(raw)
            except (TypeError, ValueError):
                return {}
    return {}


def _declared(params, key, default):
    """返回 (有效值, 是否由配置声明)。"""
    if key in params:
        return params[key], True
    return default, False


def _num(value, nd=1, dash="--"):
    try:
        return f"{float(value):.{nd}f}"
    except (TypeError, ValueError):
        return dash


def _get(dct, key, dash="--"):
    value = (dct or {}).get(key)
    return dash if value is None else value


def _truthy(value):
    return str(value).lower() in ("1", "true", "yes")


def perception_source(cfg):
    """感知源标签：GT（ground_truth 直读 vehicle/state）或 SENSOR（真点云）。

    这是感知源标签的**唯一来源**：横幅（render_stack 的 perc_label）与状态栏
    （render_status 的 `perc N GT|SENSOR`）都从这里派生。demo.sh 不自己解析
    `perception.mode`——两处各写一份，节点默认值一改就会漂移。

    取自 pipeline 里 perception 的 `mode` 参数，**不是** 拓扑里的 `scene.source`
    （后者是前端渲染数据源开关，默认恒为 ground_truth）。
    """
    if not isinstance(cfg, dict):
        raise TypeError("pipeline 顶层必须是对象")
    mode, _declared_flag = _declared(_params(cfg, "perception"), "mode",
                                      DEFAULTS[("perception", "mode")])
    return "SENSOR" if str(mode) == "sensor" else "GT"


# ── stack：按生效配置生成栈行盒 ─────────────────────────────

def render_stack(cfg):
    """渲染五行栈行盒：上边框 + 三行内容 + 下边框，各行显示宽度相等。

    盒宽自适应（取上边框文案与最长内容行的显示宽度较大值），所以真实配置值
    （physics_model=kinematic、mode=sensor 等）永远不会被截断。
    """
    if not isinstance(cfg, dict):
        raise TypeError("pipeline 顶层必须是对象")

    flow = _params(cfg, "flowsim")
    perc = _params(cfg, "perception")
    ctl = _params(cfg, "control")
    sens = _params(cfg, "sensor_model")

    physics, physics_declared = _declared(flow, "physics_model",
                                           DEFAULTS[("flowsim", "physics_model")])
    _mode, mode_declared = _declared(perc, "mode", DEFAULTS[("perception", "mode")])
    mpc_flag, mpc_declared = _declared(ctl, "ltv_mpc_enable",
                                        DEFAULTS[("control", "ltv_mpc_enable")])
    radar, radar_declared = _declared(sens, "enable_radar",
                                       DEFAULTS[("sensor_model", "enable_radar")])

    perc_label = ("sensor(DBSCAN)" if perception_source(cfg) == "SENSOR"
                  else "GT(v/state)")
    ctl_label = "LTV-MPC" if _truthy(mpc_flag) else "PID+PD"

    content1 = (f"{str(physics):<12} {perc_label:<15} {'FSM':<8} "
                f"{'Frenet/ST':<12} {ctl_label:<8}")
    content2 = (f"MPC: {'on' if _truthy(mpc_flag) else 'off'} "
                f"({f'ltv_mpc_enable={mpc_flag}' if mpc_declared else '节点默认'})"
                f"   雷达: {'on' if _truthy(radar) else 'off'} "
                f"({f'enable_radar={radar}' if radar_declared else '节点默认'})")
    content3 = (f"物理: {physics} "
                f"({'physics_model' if physics_declared else '节点默认'})"
                f"   感知: {perc_label} ({'mode' if mode_declared else '节点默认'})")

    width = max(display_width(STACK_TOP_TEXT),
                display_width(content1), display_width(content2), display_width(content3))
    return "\n".join([
        "  ┌" + _pad(STACK_TOP_TEXT, width) + "┐",
        "  │" + _pad(content1, width) + "│",
        "  │" + _pad(content2, width) + "│",
        "  │" + _pad(content3, width) + "│",
        "  └" + "─" * width + "┘",
    ])


# ── status：一行实时状态 ────────────────────────────────────

def render_status(topology, perc_src, width=120):
    """把拓扑快照渲染成一行状态；宽度不足时按 bus → 安全 → gap 顺序丢尾部。

    丢完可选字段仍超宽时截断并以 "…" 标注——绝不让终端悄悄折行，
    也不让被截掉的字段看起来还在。
    """
    if not isinstance(topology, dict):
        raise TypeError("topology 顶层必须是对象")

    metrics = topology.get("metrics") or {}
    veh = metrics.get("vehicle") or {}
    beh = metrics.get("behavior") or {}
    plan = metrics.get("planning_debug") or {}
    ctl = metrics.get("control_debug") or {}
    scene = metrics.get("scene") or {}
    odd = metrics.get("odd") or {}
    tor = metrics.get("tor") or {}
    deg = metrics.get("degrade") or {}
    bus = metrics.get("bus") or {}

    core = [
        f"v {_num(veh.get('speed'))}m/s",
        f"beh {_get(beh, 'state')} L{_get(beh, 'committed_lane')}",
        f"perc {len(scene.get('perceived') or [])} {perc_src}",
        f"trk {len(scene.get('perception_entities') or [])}",
        f"pred {len(scene.get('predictions') or [])}",
        f"plan {_get(plan, 'active_scenario')}/{_get(plan, 'n_wp')}wp"
        f" v*{_num(plan.get('command_speed'))}",
        f"ctl {_get(ctl, 'mode')} mpc={'on' if ctl.get('mpc_used') else 'off'}"
        f" cte={_num(ctl.get('lat_error'), 2)}",
    ]
    opt_gap = [f"gap {_num(beh.get('best_gap'))}"]
    opt_safety = [f"odd {'IN' if odd.get('in_odd') else 'OUT'}",
                  f"tor {_get(tor, 'state')}",
                  f"deg{_get(deg, 'level')}"]
    lats = [t.get("lat_us") for t in (metrics.get("topics") or [])
            if t.get("topic") in CORE_TOPICS and isinstance(t.get("lat_us"), (int, float))]
    bus_max = int(max(lats)) if lats else None
    opt_bus = [f"bus max {bus_max}us" if bus_max is not None else "bus max --",
               f"drop {_get(bus, 'dropped')}"]

    # 从最宽到最窄依次尝试：先保留全部，宽度不够再按 bus → 安全 → gap 丢尾部。
    groups = [core + opt_gap + opt_safety + opt_bus,
              core + opt_gap + opt_safety,
              core + opt_gap,
              core]
    out = ""
    for group in groups:
        out = " | ".join(group)
        if display_width(out) <= width:
            return out
    if width <= 0:
        return ""
    # 截断按**显示宽度**回退到安全边界（全角字符占 2 列，按字符数切会超预算）。
    # 末尾的 "…" 自己占 1 列，计入 width。
    cut = ""
    used = 0
    for ch in out:
        ch_cols = display_width(ch)
        if used + ch_cols > width - 1:
            break
        cut += ch
        used += ch_cols
    return cut + "…"


# ── summary：收尾证据块 ────────────────────────────────────

def render_summary(topology, perc_src):
    """九段收尾摘要：评审关心什么就给什么，不派生拓扑没有的量。"""
    if not isinstance(topology, dict):
        raise TypeError("topology 顶层必须是对象")

    metrics = topology.get("metrics") or {}
    veh = metrics.get("vehicle") or {}
    loc = metrics.get("localization") or {}
    plan = metrics.get("planning_debug") or {}
    ctl = metrics.get("control_debug") or {}
    beh = metrics.get("behavior") or {}
    bev = metrics.get("bev") or {}
    scene_all = metrics.get("scene") or {}
    ego = scene_all.get("ego") or {}
    odd = metrics.get("odd") or {}
    tor = metrics.get("tor") or {}
    deg = metrics.get("degrade") or {}
    safe = metrics.get("safety_evidence") or {}
    bus = metrics.get("bus") or {}
    density = scene_all.get("traffic_density") or {}
    npc = scene_all.get("npc") or {}

    reasons = loc.get("loc_reasons")
    if isinstance(reasons, (list, tuple)):
        reasons = ", ".join(str(r) for r in reasons)
    loc_reasons = f", reasons={reasons}" if reasons else ""
    zero_freq = [t.get("topic") for t in (metrics.get("topics") or [])
                 if t.get("freq") == 0 and (t.get("subs") or 0) > 0]

    lines = [
        f"  Simulation : {_num(veh.get('speed', ego.get('speed')))} m/s, "
        f"x={_num(ego.get('x', plan.get('ego_x')), 0)}m z={_num(ego.get('z'), 1)}m "
        f"pitch={_num(ego.get('pitch'), 3)}rad roll={_num(ego.get('roll'), 3)}rad",
        f"  Fusion     : {_get(loc, 'loc_mode')} "
        f"(innovation {_num(loc.get('innovation'), 2)}, "
        f"{'trustworthy' if loc.get('loc_trustworthy') else 'degraded'}{loc_reasons})",
        f"  Perception : source={perc_src} "
        f"raw={len(scene_all.get('perceived') or [])} "
        f"tracks={len(scene_all.get('perception_entities') or [])} "
        f"predictions={len(scene_all.get('predictions') or [])} "
        f"(bev shadow {_get(bev, 'count')})",
        f"  Behavior   : {_get(beh, 'state')}, lane {_get(beh, 'committed_lane')}, "
        f"obs {_get(beh, 'obs_count', 0)}, transitions {len(beh.get('history') or [])}",
        f"  Planning   : {_get(plan, 'seq', 0)} cycles, "
        f"{_get(plan, 'active_scenario')}/{_get(plan, 'active_stage')}, "
        f"v*={_num(plan.get('command_speed'))}m/s, {_get(plan, 'n_wp', 0)} wp, "
        f"d={_num(plan.get('ego_d'), 2)}m, swept_hits={_get(plan, 'traj_swept_hits', 0)}",
        f"  Control    : {_get(ctl, 'seq', 0)} cycles, {_get(ctl, 'mode')}, "
        f"mpc={'on' if ctl.get('mpc_used') else 'off'}, "
        f"lat_err={_num(ctl.get('lat_error'), 2)}m, steer={_num(ctl.get('steer'), 3)}, "
        f"throttle={_num(ctl.get('throttle'), 2)}",
        f"  Safety     : degrade L{_get(deg, 'level', 0)} ({_get(deg, 'reason_name')}), "
        f"odd={'IN' if odd.get('in_odd') else 'OUT'}, tor={_get(tor, 'state')}, "
        f"fault={_get(safe.get('fault') or {}, 'id')}",
        f"  Traffic    : entities={len(scene_all.get('entities') or [])} (含 ego/设施), "
        f"spawned={_get(density, 'spawned', 0)}, "
        f"npc_route_spawned={_get(density, 'npc_route_spawned', 0)}, "
        f"lane_changes_completed={_get(npc, 'lane_changes_completed', 0)}",
        f"  Bus        : pub={_get(bus, 'published', 0)} del={_get(bus, 'delivered', 0)} "
        f"drop={_get(bus, 'dropped', 0)}"
        + (f", 零频(有订阅, 原样列出): {', '.join(zero_freq)}" if zero_freq else ""),
    ]
    return "\n".join(lines)


# ── CLI ─────────────────────────────────────────────────────

def _main(argv):
    if len(argv) < 3:
        print("usage: demo_status_panel.py {stack|status|summary} <input> [args]",
              file=sys.stderr)
        return 2
    cmd, path = argv[1], argv[2]
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as exc:
        print(f"demo_status_panel: 无法读取 {path}: {exc}", file=sys.stderr)
        return 1
    if not isinstance(data, dict):
        print(f"demo_status_panel: {path} 顶层必须是 JSON 对象", file=sys.stderr)
        return 1
    if cmd == "stack":
        try:
            print(render_stack(data))
        except TypeError as exc:
            print(f"demo_status_panel: {exc}", file=sys.stderr)
            return 1
        return 0
    if cmd == "status":
        perc_src = argv[3] if len(argv) > 3 else "--"
        width = int(argv[4]) if len(argv) > 4 and argv[4].isdigit() else 120
        try:
            print(render_status(data, perc_src, width))
        except TypeError as exc:
            print(f"demo_status_panel: {exc}", file=sys.stderr)
            return 1
        return 0
    if cmd == "summary":
        perc_src = argv[3] if len(argv) > 3 else "--"
        try:
            print(render_summary(data, perc_src))
        except TypeError as exc:
            print(f"demo_status_panel: {exc}", file=sys.stderr)
            return 1
        return 0
    print(f"demo_status_panel: 未知子命令 {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(_main(sys.argv))
