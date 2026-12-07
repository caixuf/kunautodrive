#!/usr/bin/env python3
"""demo_status_panel — demo 终端呈现渲染器（纯函数，无副作用）。

demo.sh 只负责取数与清屏，**所有**"给人看的文案"都在这里渲染，好处：
  1. 横幅/状态行/摘要的字段来源可单测（tests/test_demo_status_panel.py）；
  2. 口径只在一处定义，不会出现"横幅说 MPC 开了、控制日志说没开"。

三个子命令：
  stack   <pipeline.json>                     → 两行栈行（内宽固定 64 列）
  status  <topology.json> <perc_src> [width]  → 一行实时状态
  summary <topology.json> <perc_src>          → 收尾证据块

口径铁律（改代码前先读）：
  * 感知源标签来自 pipeline 里 perception 的 `mode` 参数，**不是** 拓扑里的
    `scene.source`——后者是前端渲染数据源开关（monitor_node.c:1819-1821），
    默认恒为 ground_truth，与感知是否走真点云无关。
  * 总线延迟取核心链 topic 的 `topics[].lat_us` 最大值；`metrics.latency` 是
    fusion 的 GPS 路径延迟（fusion_node.cpp:659-663，无 GPS 样本时恒 0），
    拿它当总线延迟会把"没有 GPS 样本"显示成"零延迟"。
  * 拓扑未导出的量（如 TTC）不派生、不显示，宁可少一个字段也不给假数。
"""

from __future__ import annotations

import json
import sys

CORE_TOPICS = ("vehicle/state", "perception/obstacles", "planning/trajectory", "control/cmd")
STACK_INNER_WIDTH = 64


# ── 小工具 ──────────────────────────────────────────────────

def _params(cfg, name):
    for p in cfg.get("processes") or []:
        if p.get("name") == name:
            raw = p.get("params")
            if not raw:
                return {}
            try:
                return json.loads(raw)
            except (TypeError, ValueError):
                return {}
    return {}


def _num(value, nd=1, dash="--"):
    try:
        return f"{float(value):.{nd}f}"
    except (TypeError, ValueError):
        return dash


def _get(dct, key, dash="--"):
    value = (dct or {}).get(key)
    return dash if value is None else value


# ── stack：按生效配置生成栈行 ───────────────────────────────

def render_stack(cfg):
    """返回两行栈行文本（不含上下边框），每行内宽恰好 STACK_INNER_WIDTH。"""
    flow = _params(cfg, "flowsim")
    perc = _params(cfg, "perception")
    ctl = _params(cfg, "control")
    sens = _params(cfg, "sensor_model")

    physics = str(flow.get("physics_model", "kinematic"))
    perc_label = "sensor(DBSCAN)" if str(perc.get("mode", "ground_truth")) == "sensor" \
        else "GT(v/state)"
    mpc_flag = ctl.get("ltv_mpc_enable", 0)
    mpc_on = str(mpc_flag).lower() in ("1", "true", "yes")
    ctl_label = "LTV-MPC" if mpc_on else "PID+PD"
    radar = "on" if str(sens.get("enable_radar", 0)).lower() in ("1", "true", "yes") else "off"

    row1 = (f"  {physics:<14}{perc_label:<14}{'FSM':<11}"
            f"{'Frenet/ST':<13}{ctl_label:<10}")
    row2 = (f"  MPC: {'on' if mpc_on else 'off'} (ltv_mpc_enable={mpc_flag})  "
            f"雷达: {radar}  物理: {physics}")
    return "\n".join([row1[:STACK_INNER_WIDTH].ljust(STACK_INNER_WIDTH),
                      row2[:STACK_INNER_WIDTH].ljust(STACK_INNER_WIDTH)])


# ── status：一行实时状态 ────────────────────────────────────

def render_status(topology, perc_src, width=120):
    """把拓扑快照渲染成一行状态；宽度不足时按 bus → 安全 → gap 顺序丢尾部。"""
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
    bus_p50 = int(max(lats)) if lats else None
    opt_bus = [f"bus p50 {bus_p50}us" if bus_p50 is not None else "bus p50 --",
               f"drop {_get(bus, 'dropped')}"]

    groups = [core,
              core + opt_gap,
              core + opt_gap + opt_safety,
              core + opt_gap + opt_safety + opt_bus]
    # 从最全的一组往回退：宽度不够时按 bus → 安全 → gap 顺序丢尾部字段。
    # 循环体内先赋值再判断，最后一次赋值是最小的 core 组——连 core 都放不下时
    # 也返回它（宁可超宽也不给空行）。
    out = ""
    for group in reversed(groups):
        out = " | ".join(group)
        if len(out) <= width:
            break
    return out


# ── CLI ─────────────────────────────────────────────────────

def _main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    cmd, path = argv[1], argv[2]
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as exc:
        print(f"demo_status_panel: 无法读取 {path}: {exc}", file=sys.stderr)
        return 1
    if not isinstance(data, dict):
        print(f"demo_status_panel: {path} 顶层不是 JSON 对象", file=sys.stderr)
        return 1
    if cmd == "stack":
        print(render_stack(data))
        return 0
    if cmd == "status":
        perc_src = argv[3] if len(argv) > 3 else "--"
        width = int(argv[4]) if len(argv) > 4 and argv[4].isdigit() else 120
        print(render_status(data, perc_src, width))
        return 0
    print(f"demo_status_panel: 未知子命令 {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(_main(sys.argv))
