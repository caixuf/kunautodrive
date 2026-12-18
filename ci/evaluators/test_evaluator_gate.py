#!/usr/bin/env python3
"""门禁自测 —— 证明 demo_evaluator 能抓住已知故障。

**为什么需要这个文件**

FlowEngine 的横向极限环被"修好"过六次而不收敛。2026-07 查明的机制性原因
不是控制律，而是门禁：每次改完评估器都 PASS，但从没人验证过它能不能拦。
一个抓不住已知故障的门禁，不能用来宣布"这次修好了"。

所以门禁自己也要有测试。下面每个用例注入一种**已在本项目真实发生过**的
故障模式，断言评估器必须 FAIL。它们全部来自实际排查记录：

  1. dead signal      ego_v 恒 0（EKF χ² gating 维度 bug 拒了所有 2-DOF 观测）
  2. dead signal      obs 恒空（behavior 订错 topic，看不见任何障碍物）
  3. 虚假满分         场景有行人但 truth_count_vru=0 → recognition_rate 1.000
  4. 指标错配         发生碰撞却报 warning_lead=51s
  5. 恒定量           kappa≡0（scenario_loader 不解析 road_network）
  6. 场景空跑         直道上跑曲率判据

v0.2 追加（2026-08-01，Phase 1.2，对齐新场景矩阵）：
  7. 多红灯闯行       ego 红灯期间越过停止线 → 门禁必须 FAIL
  8. 绿灯卡死         v=0 停在绿灯下 >5s（planning 闭锁）→ 门禁必须 FAIL
  9. 追尾 gap         min_forward_gap ≤ 0 → 门禁必须 FAIL
  10. 过度保守刹停     对向会车场景巡航降到 ~1m/s → min_avg_speed FAIL
  11. 转向 bang-bang   steer 每帧翻符号 → Phase 1.3 FAIL 门禁

v0.3 追加（2026-09-23，sensor 编排 + 度量伪影校准，[12]~[23] 用例标题见运行输出）：
v0.4 追加（2026-09-24，[24]/[25] 预警提前量"前方"口径 —— 世界 +x vs 沿车头投影）：
  12~21 既有用例之外的同类扩展；本版新增的两条度量校准尤其关键：
  22. steer 单点擦线     掉头 lock-to-lock 扫角（±0.60 rad 合法量程）不得误报
  23. steer 佐证条款      max>6/s 且 rms>0.9/s 的尖点仍必须 FAIL（防改成永远 PASS）

运行（两种方式等价）：
  python3 ci/evaluators/test_evaluator_gate.py   # 独立脚本，退出码=失败数
  python3 -m pytest ci/evaluators/test_evaluator_gate.py   # pytest 收集
"""

import importlib.util
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _load_evaluator():
    spec = importlib.util.spec_from_file_location(
        "demo_evaluator", ROOT / "ci" / "evaluators" / "demo_evaluator.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def check(name: str, condition: bool, detail: str = "") -> None:
    """断言单条检查；结果记入模块级计数，供 run_all_checks 汇总。"""
    global _passed, _failed
    if condition:
        _passed += 1
        print(f"  ok   {name}")
    else:
        _failed += 1
        print(f"  FAIL {name}" + (f" — {detail}" if detail else ""))


def _series(n=20, **overrides):
    """构造 n 帧正常行驶的 series，overrides 覆盖指定字段为恒定值。"""
    out = []
    for i in range(n):
        m = {
            "speed": 12.0 + 0.1 * i,
            "x": 5.0 + 12.0 * i,
            "y": -1.75 + 0.01 * (i % 3),
            "heading": 0.001 * (i % 5),
            "steer_signed": 0.002 * ((i % 4) - 2),
            "lane_count": 4,
        }
        m.update({k: v for k, v in overrides.items()})
        out.append(m)
    return out


def run_all_checks() -> int:
    """执行全部门禁自测，打印逐条结果，返回失败数（独立运行与 pytest 共用）。

    pytest 下作为单个 test 收集：任何检查 FAIL 都让整个测试红——
    门禁自己抓不住已知故障 = 它的 PASS 不可信，必须阻断。
    """
    global _passed, _failed
    _passed = 0
    _failed = 0

    de = _load_evaluator()

    # ── 1/2. dead signal：上游链路断了，量恒为初值 ──────────────
    # 实例：EKF 输出恒 (0,0) v=0 时，behavior 看到 v=0.0 obs=0，
    # 而所有速度/横向判据照样"通过"。
    print("\n[1] dead signal — ego speed constant (EKF stuck at zero)")
    rep = de.liveness_report(_series(speed=0.0))
    check("speed flagged dead", rep["speed"]["dead"])
    check("x still alive", not rep["x"]["dead"])

    # ── 2/3. straight-lane constancy is allowed (2026-08-07 修复 34b1c8f 漏更新) ──
    # 34b1c8f 将 y/heading/steer_signed 标为 may_be_const=True：直线车道场景
    # (multi_light/oncoming cruise) 中这些量合法恒定，作为全局硬死信会误报
    # straight-road false positive。故恒定 steer/heading 不再全局判 dead；
    # 死值检测落在 speed/x 等必须动态的量（见 [1]/[6]），
    # steer/heading 的异常由 scenario 级门禁校验（[18] bang-bang 等）。
    print("\n[2] straight-lane — steer constant is allowed (not globally dead)")
    rep = de.liveness_report(_series(steer_signed=0.0))
    check("steer constant NOT globally dead", not rep["steer_signed"]["dead"])

    print("\n[3] straight-lane — heading constant is allowed (not globally dead)")
    rep = de.liveness_report(_series(heading=0.0))
    check("heading constant NOT globally dead", not rep["heading"]["dead"])

    print("\n[4] healthy run must NOT trip the liveness gate")
    rep = de.liveness_report(_series())
    dead = [k for k, v in rep.items() if v["dead"]]
    check("no false positives on healthy series", not dead, f"flagged: {dead}")

    print("\n[5] lane_count may legitimately be constant (scenario-fixed)")
    rep = de.liveness_report(_series(lane_count=4))
    check("lane_count not flagged", not rep["lane_count"]["dead"])

    print("\n[6] empty series → dead, not silently passing")
    rep = de.liveness_report([])
    check("all fields dead on no data", all(v["dead"] for v in rep.values()))

    # ── require()：无法判定 ≠ 通过 ────────────────────────────
    print("\n[7] require() records INCONCLUSIVE as a failure")
    f = []
    ok = de.require(f, "recognition_rate_vru",
                    {"scenario has 1 pedestrian but 0 truth samples": False})
    check("returns False", ok is False)
    check("appends exactly one failure", len(f) == 1, f"got {len(f)}")
    check("message says INCONCLUSIVE", "INCONCLUSIVE" in f[0], f[0] if f else "")

    print("\n[8] require() passes through when preconditions are met")
    f = []
    ok = de.require(f, "gate", {"enough samples": True, "signal alive": True})
    check("returns True", ok is True)
    check("no failure appended", not f)

    # ── 虚假满分：场景有行人，感知层没测到 ────────────────────
    print("\n[9] scenario actor counts drive the recognition-rate precondition")
    counts = de.scenario_actor_layer_counts({
        "actors": [{"type": "car"}] * 41 + [{"type": "pedestrian"}],
    })
    check("41 vehicles counted", counts["vehicle"] == 41, str(counts))
    check("1 vru counted", counts["vru"] == 1, str(counts))
    check("scenario declaring a pedestrian means vru is expected",
          counts["vru"] > 0)

    print("\n[10] scenario with no pedestrian → vru layer legitimately skippable")
    counts = de.scenario_actor_layer_counts({"actors": [{"type": "car"}]})
    check("vru count zero", counts["vru"] == 0)

    print("\n[11] malformed / missing scenario does not crash the gate")
    check("None scenario", de.scenario_actor_layer_counts(None)["vru"] == 0)
    check("no actors key", de.scenario_actor_layer_counts({})["vehicle"] == 0)
    check("junk actors", de.scenario_actor_layer_counts(
        {"actors": [None, 3, {"type": "car"}]})["vehicle"] == 1)

    # ── 真实回归：本项目实际打印过的那份报告必须 FAIL ──────────
    print("\n[12] regression: the actual 2026-07-30 report must not read as PASS")
    # 那份报告：recognition_rate_overall 1.000 / warning_lead_min 51.341
    # / truth_count_vru 0 / critical_event_count 1 / 发生了碰撞。
    # 门禁必须至少抓到 vru 分母为 0 和 指标错配 两条。
    f = []
    ok = de.require(f, "recognition_rate_vru", {
        "scenario declares 1 vru actor(s) but only 0 truth samples reached "
        "the evaluator": False,
    })
    check("vru fake-100% caught", not ok and len(f) == 1)

    # 指标错配的判定逻辑（与 score() 内一致）：碰撞 + lead > 5s
    collision = True
    lead = 51.341
    mismatch = collision and math.isfinite(lead) and lead > 5.0
    check("collision-vs-warning_lead mismatch caught", mismatch)

    # ── v0.2 新场景门禁有效性（Phase 1.2）：每个目标故障注入即红 ──
    # multi_light（红灯闯行/绿灯卡死）、dense_npc（追尾 gap）、oncoming
    # （过度保守刹停）、控制层 bang-bang、run 截断。每个用例注入一种已知故障，
    # 断言对应门禁 FAIL —— 门禁抓不住 = 它的 PASS 不可信。
    # topic 名复用 demo_evaluator.TOPIC_MIN_FREQ（唯一事实源），避免 set 漂移。
    _TOPICS = [{"topic": t, "freq": 20.0} for t in de.TOPIC_MIN_FREQ]

    def _mk(x, y, speed, steer, ts, tl_state=None, obstacles=None, t_us=None):
        ents = [{"id": 0, "type": "tl", "x": 300.0, "state": tl_state}] if tl_state else []
        scene = {
            "ego": {"x": x, "y": y, "speed": speed, "steer": steer, "heading": 0.0},
            "lane": {"width": 3.5, "count": 4},
            "obstacles": obstacles or [],
            "entities": ents,
        }
        # t_us：仿真钟（microseconds）。给了才注入 → 未给时 _sim_timestamps 回退墙钟
        # （保持既有用例走 t_demo/timestamp 路径）。
        if t_us is not None:
            scene["t_us"] = t_us
        return {
            "timestamp": ts,
            "metrics": {
                "topics": _TOPICS,
                "vehicle": {"speed": speed, "x": x},
                "scene": scene,
                "driver_mode": "NOA:CRUISE",
            },
            "nodes": [],
        }

    def _score(label, samples, criteria, lights=None, expected_duration_s=None):
        f, _, _ = de.score(samples, ROOT / "does-not-exist.log", criteria=criteria,
                           scenario_name=label, expected_edges=[], road=None,
                           traffic_lights=lights, expected_duration_s=expected_duration_s)
        return f

    _TL = [{"id": 0, "x": 300.0, "y_lane": -1.75, "green_s": 12.0, "yellow_s": 3.0, "red_s": 10.0}]
    _ZERO_CRIT = {"min_distance_m": 0.0, "min_avg_speed_mps": 0.0}

    print("\n[13] multi_light — red light running (ego crosses stop line during red)")
    _red_cross = [_mk(285 + i * 5, -1.75, 12.0, 0.0, i * 0.25,
                      tl_state=("red" if 285 + i * 5 < 302 else "green")) for i in range(12)]
    _f = _score("red-cross", _red_cross, {**_ZERO_CRIT, "no_red_light_violation": True}, lights=_TL)
    check("red-light violation caught", any("red light violation" in x for x in _f))

    print("\n[14] multi_light — green-stall deadlock (v=0 while light green > 5s)")
    _stall = [_mk(290.0, -1.75, 0.0, 0.0, i * 0.25, tl_state="green") for i in range(60)]
    _f = _score("green-stall", _stall, {**_ZERO_CRIT, "no_red_light_violation": True}, lights=_TL)
    check("green-stall deadlock caught", any("stuck during green" in x for x in _f))

    print("\n[15] multi_light — healthy red-light obey must NOT trip the red gate")
    _obey = [_mk(285 + i * 5, -1.75, 12.0, 0.0, i * 0.25,
                 tl_state="green") for i in range(12)]
    _f = _score("red-obey", _obey, {**_ZERO_CRIT, "no_red_light_violation": True}, lights=_TL)
    check("no false red-light violation on green", not any("red light violation" in x for x in _f))

    print("\n[16] dense_npc — rear-end gap <= 0")
    _gap = [_mk(10 + i * 10, -1.75, 12.0, 0.0, i * 0.25, obstacles=[
        {"id": 1, "x": 8.0, "y": 0.0, "len": 4.6, "wid": 2.0},
        {"id": 2, "x": 2.0, "y": 0.0, "len": 4.6, "wid": 2.0},
    ]) for i in range(10)]
    _f = _score("rear-end", _gap, {**_ZERO_CRIT, "no_collision": False})
    check("min_forward_gap<=0 caught", any("min_forward_gap" in x for x in _f))

    print("\n[17] oncoming — over-conservative brake (avg speed collapses)")
    _slow = [_mk(10 + i * 2, -1.75, 1.0, 0.0, i * 0.25) for i in range(40)]
    _f = _score("oncoming-overbrake", _slow, {"min_distance_m": 100.0, "min_avg_speed_mps": 5.0})
    check("avg-speed collapse caught", any("average speed too low" in x for x in _f))

    print("\n[18] control-layer — bang-bang steer (sign flips every frame) must FAIL")
    _bang = [_mk(10 + i * 10, -1.75, 12.0 + (i % 2) * 0.5, 0.25 if i % 2 == 0 else -0.25, i * 0.25)
             for i in range(60)]
    _f = _score("bang-bang", _bang, _ZERO_CRIT)
    check("steer bang-bang FAIL", any("steer bang-bang" in x for x in _f))

    print("\n[19] run integrity — truncated run (8s of a 60s demo) must be INCONCLUSIVE")
    # monitor 写 /tmp/flow_topology.json 中途停止 → 只采到开头几秒。
    # 没有此门禁，截断 run 会误报 PASS 或触发虚假数值回归。
    _trunc = [_mk(10 + i * 10, -1.75, 12.0, 0.0, i * 0.25) for i in range(32)]  # span ≈ 7.8s
    _f = _score("truncated", _trunc, _ZERO_CRIT, expected_duration_s=60.0)
    check("truncated run caught", any("run truncated" in x for x in _f))
    _full = [_mk(10 + i * 10, -1.75, 12.0, 0.0, i * 1.0) for i in range(32)]  # span ≈ 31s
    _f2 = _score("full-run", _full, _ZERO_CRIT, expected_duration_s=30.0)
    check("full-length run not flagged", not any("run truncated" in x for x in _f2))

    print("\n[20] behavior planner silent — behavior/state 'NA' for the whole run")
    # 2026-09-23 实测（sensor 编排 straight_road）：perception 发**空**障碍物列表
    # 时 behavior 把"空"当"还没就绪"，整个决策块（含路端掉头触发）被跳过 30s，
    # 而车仍在动 → 既有量活性门禁（speed/x/…）全绿，没有任何判据看见它。
    # 这条门禁必须抓住它；健康的 CRUISE run 不得误报。
    def _mk_beh(state, **kw):
        s = _mk(**kw)
        s["metrics"]["behavior"] = {"state": state, "committed_lane": 2, "obs_count": 0}
        return s

    _silent = [_mk_beh("NA", x=10 + i * 10, y=-1.75, speed=12.0, steer=0.0, ts=i * 0.25)
               for i in range(40)]
    _f = _score("behavior-silent", _silent, _ZERO_CRIT)
    check("behavior silent for whole run caught",
          any("behavior planner never decided" in x for x in _f))
    _healthy = [_mk_beh("CRUISE", x=10 + i * 10, y=-1.75, speed=12.0, steer=0.0, ts=i * 0.25)
                for i in range(40)]
    _f2 = _score("behavior-healthy", _healthy, _ZERO_CRIT)
    check("healthy behavior run not flagged",
          not any("behavior planner" in x for x in _f2))

    print("\n[21] 跟车判据逐帧化后仍有牙：高速贴近 FAIL / 低速逼近不误报")
    # 2026-09-23：判据从"整段中位速度"改成"该帧车速"（与 behavior 的跟车策略
    # 同式同参 acc_standoff + acc_time_headway·|v|）。这条自检保证改完不会变成
    # "什么都放过"：20 m/s 贴 10m 必须 FAIL，1 m/s 逼近 4.96m 不得 FAIL。
    _tailgate = [_mk(100 + i * 5, -1.75, 20.0, 0.0, i * 0.25, obstacles=[
        {"id": 1, "x": 14.6, "y": 0.0, "len": 4.6, "wid": 2.0},
    ]) for i in range(10)]  # gap = 14.6 − 4.6 = 10m @ 20 m/s（期望 5+1.5×20 = 35m）
    _f = _score("high-speed-tailgate", _tailgate, _ZERO_CRIT)
    check("high-speed tailgating still caught",
          any("min_forward_gap" in x for x in _f))
    _creep = [_mk(100 + i, -1.75, 1.0, 0.0, i * 0.25, obstacles=[
        {"id": 1, "x": 9.56, "y": 0.0, "len": 4.6, "wid": 2.0},
    ]) for i in range(10)]  # gap = 4.96m @ 1 m/s（期望 5+1.5×1 = 6.5m，安全）
    _f = _score("slow-approach", _creep, _ZERO_CRIT)
    check("low-speed approach is not a false FAIL",
          not any("min_forward_gap" in x for x in _f))

    print("\n[22] steer 速率判据：掉头 lock-to-lock 扫角不得误报（max 单点需 rms 佐证）")
    # 2026-09-23 校准：该量测 flowsim 物理前轮角，掉头时合法放开到 ±0.60 rad
    # （physics.cpp：正常 0.25/掉头 0.60），三把方向扫角单点就能顶过 6/s。
    # 实测默认编排 straight_road 同一份代码在 3.76~6.25/s 抖，而 rms 0.39~0.58、
    # flips 0.06 全程健康 —— 单点擦线导致 PASS/FAIL 摇摆 = 和没门禁一样不可信。
    # 这里一个采样间隔 Δsteer=1.2 rad（rate≈6.7/s）但整段 rms 仅 ~0.61 → 只 WARN。
    _sweep = []
    for i in range(120):
        st = 0.05
        if i == 20:
            st = 0.60
        elif i == 21:
            st = -0.60          # 相邻两样本 Δsteer=1.2 rad，dt=0.18 → 6.67/s
        _sweep.append(_mk(10 + i * 2.16, -1.75, 12.0, st, i * 0.18))
    _f = _score("uturn-sweep", _sweep, _ZERO_CRIT)
    check("u-turn steering sweep is not a false FAIL",
          not any("steer bang-bang" in x for x in _f))

    print("\n[23] steer max 佐证条款仍有牙：max>6/s 且 rms>0.9/s → 必须 FAIL")
    # 只留一个尖点、样本数少到 rms≈1.07（落在 0.9~1.6 之间）→ 只能由
    # "max 线 + rms 佐证"这条新条款判 FAIL，保证它不是把判据改成永远 PASS。
    _corrob = []
    for i in range(40):
        st = 0.05
        if i == 20:
            st = 0.60
        elif i == 21:
            st = -0.60
        _corrob.append(_mk(10 + i * 6.0, -1.75, 12.0, st, i * 0.18))
    _f = _score("steer-max-corroborated", _corrob, _ZERO_CRIT)
    check("max spike corroborated by rms still FAILs",
          any("steer bang-bang" in x for x in _f))

    print("\n[24] 预警提前量：ego 朝 −x（掉头返程）时，车头前方的真值 actor 必须计入")
    # 2026-09-24 实测：判"前方"用世界 +x（rel_x = t.x − ego.x > 0），只在 ego 朝 +x
    # 时才等价于"车头前方"。ego 朝 −x（straight_road 起步段 heading=π、掉头返程）
    # 时真正在前的 actor（x < ego.x）整段被漏掉 → critical_event_count=0、
    # warning_lead 恒 0.000（sensor 编排报 0 的来源之一，非感知失效）。
    # 正确口径 = 沿车头方向投影（与同函数上游视锥检查 atan2(dy,dx) vs heading 同源）。
    def _mk_h(x, y, heading, speed, ts, ents=None, perceived=None):
        s = _mk(x, y, speed, 0.0, ts)
        s["metrics"]["scene"]["ego"]["heading"] = heading
        s["metrics"]["scene"]["entities"] = ents or []
        s["metrics"]["scene"]["perceived"] = perceived or []
        return s

    def _score_full(label, samples, criteria):
        f, _, summ = de.score(samples, ROOT / "does-not-exist.log", criteria=criteria,
                              scenario_name=label, expected_edges=[], road=None)
        return f, summ

    _west = []
    for i in range(40):                      # ego 朝 −x：12 m/s 从 x=100 往 x=0 走
        ex = 100.0 - i * 3.0                 # 0.25s × 12 m/s = 3m/帧
        _west.append(_mk_h(ex, 0.0, math.pi, 12.0, i * 0.25,
                           ents=[{"id": 7, "type": "car", "x": 0.0, "y": 0.0}],
                           perceived=[{"id": 7, "x": 0.0, "y": 0.0}]))
    _f, _s = _score_full("westbound-lead", _west, _ZERO_CRIT)
    check("westbound (heading −x) forward actor tracked for warning lead",
          _s["critical_event_count"] > 0 and _s["warning_lead_avg_s"] > 0.0)

    print("\n[25] 反向对照：车尾后方的 actor 不得被算成\"前方\"（不得伪造提前量）")
    # 旧口径下这辆车（ego 起点后方 30m）rel_x=30 → TTC=2.5s<3 → 伪造一个临界事件；
    # 沿车头投影后 along=−30 → 不得计入。
    _east = []
    for i in range(40):
        ex = 100.0 - i * 3.0
        _east.append(_mk_h(ex, 0.0, math.pi, 12.0, i * 0.25,
                           ents=[{"id": 8, "type": "car", "x": 130.0, "y": 0.0}],
                           perceived=[{"id": 8, "x": 130.0, "y": 0.0}]))
    _f, _s = _score_full("westbound-trailing", _east, _ZERO_CRIT)
    check("actor behind the ego is not counted as forward (no bogus lead)",
          _s["critical_event_count"] == 0 and _s["warning_lead_avg_s"] == 0.0)

    print("\n[26] 险情门禁：同车道极小 TTC 必须 FAIL；正常跟车不得误报")
    # L3-P0② 新门禁。判据 = 逐帧同车道最近前车时距（min_ttc_gate_s）。
    # 注意 scene.obstacles 是 **ego 相对** 位姿（y=0 = 本车道）。
    # 注入：12 m/s，前车纵向 1.0m（车心到车心）→ TTC≈0.08s < 硬线 0.10s → FAIL。
    _close = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25, obstacles=[
        {"id": 1, "x": 1.0, "y": 0.0, "len": 4.6, "wid": 2.0},
    ]) for i in range(20)]
    _f, _s = _score_full("ttc-close", _close, _ZERO_CRIT)
    check("imminent low-TTC caught",
          any("collision risk" in x for x in _f) and _s["min_ttc_gate_s"] is not None
          and _s["min_ttc_gate_s"] < de.TTC_MIN_ABS_S)
    # 健康对照：前车 30m（TTC=2.5s）→ 不得 FAIL。
    _safe = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25, obstacles=[
        {"id": 1, "x": 30.0, "y": 0.0, "len": 4.6, "wid": 2.0},
    ]) for i in range(20)]
    _f2 = _score_full("ttc-safe", _safe, _ZERO_CRIT)[0]
    check("healthy headway not flagged for TTC",
          not any("collision risk" in x for x in _f2))
    # 场景严门槛：同样 2.5s，若场景把 warn 线设为 3.0 则应告警（WARN 非 FAIL）。
    _f3, _w3, _ = de.score(_safe, ROOT / "does-not-exist.log",
                           criteria={**_ZERO_CRIT, "ttc_min_warn_s": 3.0},
                           scenario_name="ttc-strict", expected_edges=[], road=None)
    check("scenario-tightened TTC warn honored",
          any("collision risk" in x for x in _w3))

    print("\n[27] 舒适性门禁：高 jerk 必须 FAIL；平稳 run 不得误报")
    # 注入：速度每帧交替 ±3 m/s（0.25s 周期）→ 加速度 ±24/s → jerk 巨大，远超默认 FAIL 线。
    _jerky = [_mk(10 + i * 3, -1.75, 12.0 + (3.0 if i % 2 else -3.0), 0.0, i * 0.25)
              for i in range(40)]
    _f = _score_full("jerk-bad", _jerky, _ZERO_CRIT)[0]
    check("high jerk caught", any("comfort: jerk" in x for x in _f))
    _smooth = [_mk(10 + i * 3, -1.75, 12.0 + i * 0.002, 0.0, i * 0.25) for i in range(40)]
    _f2 = _score_full("jerk-ok", _smooth, _ZERO_CRIT)[0]
    check("smooth run not flagged for comfort",
          not any("comfort: jerk" in x for x in _f2))

    print("\n[27b] 舒适性门禁：单尖峰 max>FAIL 且 p95≤WARN → WARN（非 FAIL）；持续颠簸仍 FAIL")
    # 复现 2026-10-28/26 夜间 flake：straight_road max≈15–18、p95≈0.95。
    # 构造：几乎匀速巡航 + 中段一帧速度阶跃，使 max 破 15 而 p95 仍低。
    _spike = []
    for i in range(40):
        spd = 12.0
        if i == 20:
            # δ≈0.55 → jerk max ≈ 32*δ ≈ 17.6（对齐 2026-10-28 flake 的 15–18），
            # 低于默认硬顶 40，才能走 spike-only 降级路径。
            spd = 12.0 + 0.55
        elif i == 21:
            spd = 12.0         # 立刻回到巡航
        _spike.append(_mk(10 + i * 3, -1.75, spd, 0.0, i * 0.25))
    _fs, _ws, _ss = de.score(_spike, ROOT / "does-not-exist.log",
                             criteria=dict(_ZERO_CRIT),
                             scenario_name="straight_road",
                             expected_edges=[], road=None)
    _jmax = float((_ss.get("formal_metrics") or {}).get("comfort_jerk_max_mps3") or 0.0)
    _jp95 = (_ss.get("formal_metrics") or {}).get("comfort_jerk_p95_mps3")
    check("spike fixture produces max above straight_road fail line",
          _jmax > 15.0, f"max={_jmax} p95={_jp95}")
    check("spike-only on straight_road is WARN not FAIL",
          not any("comfort: jerk" in x for x in _fs)
          and any("spike-only" in x for x in _ws),
          f"fail={_fs} warn={_ws}")
    # 持续交替颠簸：p95 也会爆 → 仍须 FAIL（守卫没改哑）
    _sust = [_mk(10 + i * 3, -1.75, 12.0 + (3.0 if i % 2 else -3.0), 0.0, i * 0.25)
             for i in range(40)]
    _fs2 = _score_full("straight_road", _sust, _ZERO_CRIT)[0]
    check("sustained jerky straight_road still FAILs",
          any("comfort: jerk" in x for x in _fs2))

    print("\n[28] 舒适性门禁抗抖动：重复时间戳尾巴不得灌爆 jerk；真颠簸仍须 FAIL")
    # 2026-10-09 根因：仿真结束后 collect_samples 每 interval 重复 append 冻结的
    # 拓扑 JSON → 尾部一长串 dt=0 重复帧；dt 进分母 → 正常减速被炸成 jerk 100+。
    # 旧实现还会因 periods 过滤后索引错位放大。修后：(i) 尾巴被剔，平稳 run 不误报；
    # (ii) 真颠簸混尾巴仍 FAIL（证明守卫没把判据改哑）；(iii) 直道严门槛（15.0）不误报。
    _body = [_mk(10 + i * 3, -1.75, 12.0 + i * 0.05, 0.0, i * 0.25) for i in range(20)]
    _tail = [_mk(10 + 19 * 3, -1.75, 12.0 + 19 * 0.05, 0.0, 19 * 0.25)
             for _ in range(30)]                        # 同一 timestamp 重复 30 帧
    _f = _score_full("dup-tail", _body + _tail, _ZERO_CRIT)[0]
    check("duplicate-timestamp tail does not inflate jerk",
          not any("comfort: jerk" in x for x in _f))
    # 真颠簸（±3 m/s 交替）+ 重复尾巴 → 仍须 FAIL
    _jerky_dup = [_mk(10 + i * 3, -1.75, 12.0 + (3.0 if i % 2 else -3.0), 0.0, i * 0.25)
                  for i in range(40)]
    _jerky_dup += [_mk(10 + 39 * 3, -1.75, 12.0, 0.0, 39 * 0.25) for _ in range(20)]
    _f2 = _score_full("jerk-bad-dup", _jerky_dup, _ZERO_CRIT)[0]
    check("genuinely jerky run still FAILs despite duplicate tail",
          any("comfort: jerk" in x for x in _f2))

    print("\n[29] 舒适性门禁形态：单帧瞬态不得 FAIL；连续超阈帧才 FAIL；野尖峰仍 FAIL")
    # 2026-10-24 根因：0.25s 采样下 jerk=|Δa|/Δt 把 1 m/s 的速度抖动放大成 ~16 m/s³，
    # 于是**刹车起点/换挡瞬态**这种单帧（严格说是两帧：加速对 + 回落对）事件
    # 就能越过 15 的直道严线 → 同一二进制三次跑分居阈值两侧（9.6/12.4/16.1）。
    # 判据改为"连续 ≥3 帧"（见 demo_evaluator.COMFORT_JERK_CONSEC_FAIL_FRAMES）。
    _crit_fl_tight = {"jerk_max_fail_mps3": 15.0, "jerk_max_warn_mps3": 12.0}
    # (a) 单次 1 m/s 阶跃 = 一次刹车起点：两帧 jerk=16 → 不足 3 帧 → 只 WARN，不得 FAIL
    _step = [_mk(10 + i * 3, -1.75, 12.0 + (1.0 if i >= 10 else 0.0), 0.0, i * 0.25)
             for i in range(40)]
    _f = _score_full("jerk-step", _step, _crit_fl_tight)[0]
    check("single brake-onset transient does not FAIL (only WARN)",
          not any("comfort: jerk" in x for x in _f))
    # (b) 持续颠簸（±1 m/s 逐帧交替 → 每帧 jerk=16）→ 连续段远超 3 帧 → FAIL
    _osc = [_mk(10 + i * 3, -1.75, 12.0 + (1.0 if i % 2 else 0.0), 0.0, i * 0.25)
            for i in range(40)]
    _f2 = _score_full("jerk-osc", _osc, _crit_fl_tight)[0]
    check("sustained oscillation FAILs on consecutive frames",
          any("comfort: jerk sustained" in x for x in _f2))
    # (c) 野尖峰硬线：一次 8 m/s 的瞬时跳变（32 m/s²）落在**样本末尾**——
    #     单次阶跃本来会产生 2~3 帧 jerk（升沿/反转/降沿），末尾那次只剩升沿，
    #     于是这段只有 1 帧超阈、连续段不到 3 帧：正好把"野尖峰"分支隔离出来测。
    _spike = ([_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(30)]
              + [_mk(100, -1.75, 20.0, 0.0, 30 * 0.25)])
    _f3 = _score_full("jerk-spike", _spike, _crit_fl_tight)[0]
    check("wild single-frame spike still FAILs (3x line)",
          any("comfort: jerk spike" in x for x in _f3))
    # 直道严门槛（straight_road：FAIL 15.0）：平稳 + 尾巴 不得误报
    _f3 = _score_full("straight_road", _body + _tail, _ZERO_CRIT)[0]
    check("straight_road tight jerk gate not tripped by stale tail",
          not any("comfort: jerk" in x for x in _f3))

    print("\n[29] 仿真钟优先：t_us 存在时 dt 用仿真钟，墙钟抖动不影响 jerk")
    # 物理上**恒减速**（−0.5 m/s²）→ 真 jerk = 0。仿真钟 0.1s 均匀；墙钟
    # 被注入一个 0.0192s 微样本（CI 调度抖动的实测形态，见 2026-10-09 probe）。
    # 旧实现用墙钟：dt≈0.0192 作分母 → 把一个恒减速 run 炸成 jerk ~110 → 直道
    # 严门槛（15.0）误 FAIL。修后用仿真钟 → jerk 0，且 summary 记为 sim。
    _jit = []
    for i in range(30):
        wall = i * 0.1
        if i == 15:
            wall = 15 * 0.1 - 0.1 + 0.0192   # 一处微样本
        _jit.append(_mk(10 + i, -1.75, 12.0 - 0.05 * i, 0.0, wall, t_us=int(i * 100_000)))
    _fj, _sj = _score_full("straight_road", _jit, _ZERO_CRIT)
    check("sim clock used over jittery wall clock (no false jerk FAIL)",
          not any("comfort: jerk" in x for x in _fj))
    check("summary records sim clock",
          _sj.get("formal_metrics", {}).get("timing_clock") == "sim")


    print("\n[30] D2-10 max_lane_offset_m — record + WARN by default; FAIL only when enforced")
    # Prefer field path: series already carries lane_match_offset (planning/debug Prefer).
    # Pure gate still reports verdict=fail over threshold; score() maps to WARN unless enforce.
    _over = []
    for i in range(20):
        _over.append({
            "speed": 12.0, "x": 10.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 2.0,
            "maneuver_active": False, "planning_target_offset": 0.0,
        })
    _g = de.max_lane_offset_gate(_over, 1.65)
    check("pure gate verdict=fail over threshold", _g["verdict"] == "fail", str(_g))
    check("records max abs", abs(_g["max_abs_llt_offset_m"] - 2.0) < 1e-9)

    # Through score(): inject localization/lane_match so sample parse fills series.
    def _mk_lm(offset, ok=True, via="lane_match"):
        scene = {
            "ego": {"x": 10.0, "y": -1.75, "speed": 12.0, "steer": 0.0, "heading": 0.0},
            "lane": {"width": 3.5, "count": 4},
            "obstacles": [],
            "entities": [],
        }
        metrics = {
            "topics": _TOPICS,
            "vehicle": {"speed": 12.0, "x": 10.0},
            "scene": scene,
            "driver_mode": "NOA:CRUISE",
        }
        if via == "planning_debug":
            metrics["planning_debug"] = {"lane_match_offset": offset, "target_lane_offset": 0.0}
            metrics["lane_match"] = {"ok": False}  # Prefer planning; invalid loc must not win
        else:
            metrics["lane_match"] = {"ok": ok, "offset": offset, "lane_id": -1}
        return {"timestamp": 0.25, "metrics": metrics, "nodes": []}

    def _score_fw(label, samples, criteria):
        f, w, s = de.score(samples, ROOT / "does-not-exist.log", criteria=criteria,
                           scenario_name=label, expected_edges=[], road=None,
                           traffic_lights=None, expected_duration_s=None)
        return f, w, s

    _bad = [_mk_lm(2.0) for _ in range(16)]
    _f_bad, _w_bad, _s_bad = _score_fw(
        "mlo-over", _bad, {**_ZERO_CRIT, "max_lane_offset_m": 1.65})
    check("default score does NOT FAIL over max_lane_offset_m",
          not any("max lane offset" in x for x in _f_bad), str(_f_bad)[:200])
    check("default score WARNs over max_lane_offset_m",
          any("max lane offset" in x for x in _w_bad), str(_w_bad)[:240])
    check("summary still records max_abs_llt_offset_m",
          abs(float(_s_bad.get("max_abs_llt_offset_m", 0)) - 2.0) < 1e-6, str(_s_bad)[:200])

    _f_enf, _w_enf, _ = _score_fw(
        "mlo-enforce", _bad,
        {**_ZERO_CRIT, "max_lane_offset_m": 1.65, "enforce_max_lane_offset": True})
    check("enforce score FAILs over max_lane_offset_m",
          any("max lane offset" in x for x in _f_enf), str(_f_enf)[:200])

    _ok = [_mk_lm(0.4) for _ in range(16)]
    _f_ok, _w_ok, _ = _score_fw("mlo-ok", _ok, {**_ZERO_CRIT, "max_lane_offset_m": 1.65})
    check("under-threshold does not trip max lane offset",
          not any("max lane offset" in x for x in _f_ok)
          and not any("max lane offset" in x for x in _w_ok),
          str(_f_ok)[:120] + "|" + str(_w_ok)[:120])

    # Invalid lane_match frames must not count (A11) — all ok=false → skip, not FAIL.
    _inv = [_mk_lm(9.0, ok=False) for _ in range(16)]
    _g_inv = de.max_lane_offset_gate(
        [{"lane_match_valid": False, "lane_match_offset": 9.0} for _ in range(16)], 1.65)
    check("invalid frames → skip (not FAIL)", _g_inv["verdict"] == "skip", str(_g_inv))
    _f_inv, _w_inv, _ = _score_fw(
        "mlo-invalid", _inv, {**_ZERO_CRIT, "max_lane_offset_m": 1.65})
    check("score does not FAIL on invalid-only lane_match",
          not any("max lane offset" in x for x in _f_inv), str(_f_inv)[:200])

    # Prefer planning_debug.lane_match_offset even when localization ok=false
    _pref = [_mk_lm(2.2, via="planning_debug") for _ in range(16)]
    _f_pref, _w_pref, _ = _score_fw(
        "mlo-prefer-pd", _pref, {**_ZERO_CRIT, "max_lane_offset_m": 1.65})
    check("Prefer planning_debug drives WARN (default path)",
          not any("max lane offset" in x for x in _f_pref)
          and any("max lane offset" in x for x in _w_pref),
          str(_w_pref)[:240])
    _f_pref_e, _, _ = _score_fw(
        "mlo-prefer-pd-enf", _pref,
        {**_ZERO_CRIT, "max_lane_offset_m": 1.65, "enforce_max_lane_offset": True})
    check("Prefer planning_debug drives FAIL when enforced",
          any("max lane offset" in x for x in _f_pref_e), str(_f_pref_e)[:200])

    # Prefer A: maneuver_active frames excluded from max|llt_offset| FAIL aggregation.
    # Cruise over-thr still FAILs under enforce; maneuver-only over-thr must not FAIL alone.
    _maneuver_only = []
    for i in range(20):
        _maneuver_only.append({
            "speed": 12.0, "x": 10.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 1.75,
            "maneuver_active": True, "planning_target_offset": 1.75,
        })
    _g_man = de.max_lane_offset_gate(_maneuver_only, 1.65)
    check("maneuver-only over-thr → skip (not FAIL)",
          _g_man["verdict"] == "skip" and _g_man["frames_counted"] == 0, str(_g_man))

    _mixed = []
    for i in range(10):
        _mixed.append({
            "speed": 12.0, "x": 10.0 + i, "y": -0.4, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 0.4,
            "maneuver_active": False, "planning_target_offset": 0.0,
        })
    for i in range(10):
        _mixed.append({
            "speed": 12.0, "x": 20.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 1.75,
            "maneuver_active": True, "planning_target_offset": 1.75,
        })
    _g_mix = de.max_lane_offset_gate(_mixed, 1.65)
    check("mixed: cruise under-thr + maneuver over-thr → pass",
          _g_mix["verdict"] == "pass"
          and abs(_g_mix["max_abs_llt_offset_m"] - 0.4) < 1e-9
          and _g_mix["frames_counted"] == 10, str(_g_mix))

    _cruise_fail = []
    for i in range(10):
        _cruise_fail.append({
            "speed": 12.0, "x": 10.0 + i, "y": -2.0, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 2.0,
            "maneuver_active": False, "planning_target_offset": 0.0,
        })
    for i in range(5):
        _cruise_fail.append({
            "speed": 12.0, "x": 20.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 1.80,
            "maneuver_active": True, "planning_target_offset": 1.80,
        })
    _g_cf = de.max_lane_offset_gate(_cruise_fail, 1.65)
    check("cruise over-thr still FAILs under Prefer A (maneuver ignored)",
          _g_cf["verdict"] == "fail"
          and abs(_g_cf["max_abs_llt_offset_m"] - 2.0) < 1e-9, str(_g_cf))


    print("\n[31] 横向目标骑线门禁（lateral_target_offgrid，2026-10-23 掉头参考系反平行）")
    # 故障实测：straight_road 掉头段 target 扫到 +4.08 m，而该路车道中心只有
    # ±1.75/±5.25/±8.75/±12.25 → 16/180 帧骑线（三次运行完全一致，确定性）。
    _og_bad = []
    for i in range(20):
        _og_bad.append({
            "speed": 12.0, "x": 10.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 0.0,
            "maneuver_active": True, "planning_target_offset": 4.08,
        })
    _g_og = de.lateral_target_offgrid(_og_bad)
    check("pure gate: off-grid target → fail", _g_og["verdict"] == "fail", str(_g_og))
    check("pure gate: counts maneuver frames (unlike chatter)",
          _g_og["frames"] == 20, str(_g_og))
    # 全部帧被系统性偏同一个量时众数法会被骗 → 靠相位合法性兜住
    check("pure gate: systematic offset caught by phase legality",
          _g_og["phase_legal"] is False, str(_g_og))

    # 混合形态（真故障实测形状）：多数帧在网格上、少数骑线 → 靠 ratio 判 fail
    _og_mix = []
    for i in range(20):
        _og_mix.append({
            "speed": 12.0, "x": 10.0 + i, "y": -1.75, "heading": 0.0,
            "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
            "lane_match_valid": True, "lane_match_offset": 0.0,
            "maneuver_active": True,
            "planning_target_offset": (4.08 if i % 4 == 0 else -1.75),
        })
    _g_mix2 = de.lateral_target_offgrid(_og_mix)
    check("pure gate: mixed on/off grid → fail by ratio",
          _g_mix2["verdict"] == "fail" and _g_mix2["phase_legal"] is True
          and _g_mix2["offgrid"] > 0, str(_g_mix2))

    _og_ok = [{
        "speed": 12.0, "x": 10.0 + i, "y": -1.75, "heading": 0.0,
        "steer_signed": 0.0, "lane_count": 4, "lane_width": 3.5,
        "lane_match_valid": True, "lane_match_offset": 0.0,
        "maneuver_active": False,
        "planning_target_offset": (-1.75 if i % 2 else -5.25),
    } for i in range(20)]
    check("pure gate: lane centers → ok",
          de.lateral_target_offgrid(_og_ok)["verdict"] == "ok")

    # Through score(): 必须作为 FAIL 冒出来（根因层，不依赖车真骑到线上）。
    def _mk_og(target, state="U_TURN"):
        scene = {
            "ego": {"x": 10.0, "y": -1.75, "speed": 12.0, "steer": 0.0,
                    "heading": 0.0},
            "lane": {"width": 3.5, "count": 4},
            "obstacles": [],
            "entities": [],
        }
        metrics = {
            "topics": _TOPICS,
            "vehicle": {"speed": 12.0, "x": 10.0},
            "scene": scene,
            "driver_mode": "NOA:CRUISE",
            "planning_debug": {"target_lane_offset": target, "lane_width": 3.5},
            "behavior": {"state": state},
        }
        return {"timestamp": 0.25, "metrics": metrics, "nodes": []}

    _f_og, _w_og, _ = _score_fw(
        "offgrid", [_mk_og(4.08) for _ in range(20)], dict(_ZERO_CRIT))
    check("score FAILs on off-grid lateral target",
          any("off-grid" in x for x in _f_og), str(_f_og)[:240])
    _f_og_ok, _, _ = _score_fw(
        "offgrid-ok", [_mk_og(-1.75, state="CRUISE") for _ in range(20)],
        dict(_ZERO_CRIT))
    check("score does not FAIL on lane-center targets",
          not any("off-grid" in x for x in _f_og_ok), str(_f_og_ok)[:240])

    print("\n[32] ⑩ 世界完整性：invariant marker 缺失 / 声明 actor 没进世界必须 FAIL")
    import os as _os
    import tempfile as _tf
    _prev_pipe = _os.environ.get("FLOW_PIPELINE")
    _os.environ["FLOW_PIPELINE"] = str(ROOT / "config" / "pipeline.json")
    _scn32 = {"name": "world-ok",
              "road_network": {"edges": [{"id": 0}]},
              "actors": [{"id": 0, "type": "car"}, {"id": 1, "type": "car"},
                         {"id": 2, "type": "pedestrian"}]}
    _samples32 = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(20)]
    for _s in _samples32:
        _s["metrics"]["scene"]["entities"] = [
            {"id": 1, "scenario_id": 0, "type": "car", "x": 40.0, "y": -1.75},
            {"id": 2, "scenario_id": 1, "type": "car", "x": 60.0, "y": -1.75},
            {"id": 3, "scenario_id": 2, "type": "pedestrian", "x": 30.0, "y": 3.0},
        ]
    with _tf.NamedTemporaryFile("w", suffix=".log", delete=False) as _lf:
        _lf.write("[INV] summary total=0 scenario=world-ok actors=3 roads=2 "
                  "(spatial+motion+temporal)\n")
        _log_ok = Path(_lf.name)
    _f32, _, _s32 = de.score(_samples32, _log_ok, criteria=dict(_ZERO_CRIT),
                             scenario_name="world-ok", expected_edges=[],
                             road=None, scenario=_scn32)
    check("marker present + all declared actors in world → no world-integrity FAIL",
          not any("world integrity" in x or "flowsim_invariant_marker" in x
                  for x in _f32), str(_f32)[:240])
    check("observed entity peak recorded in summary",
          _s32.get("observed_entity_max_by_layer") == {"vehicle": 2, "vru": 1, "static": 0},
          str(_s32.get("observed_entity_max_by_layer")))
    _f32b, _, _ = de.score(_samples32, ROOT / "does-not-exist.log",
                           criteria=dict(_ZERO_CRIT), scenario_name="world-nolog",
                           expected_edges=[], road=None, scenario=_scn32)
    check("missing [INV] marker FAILs (flowsim may not have run)",
          any("flowsim_invariant_marker" in x for x in _f32b), str(_f32b)[:240])
    _samples32c = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(20)]
    for _s in _samples32c:
        _s["metrics"]["scene"]["entities"] = [
            {"id": 1, "scenario_id": 0, "type": "car", "x": 40.0, "y": -1.75},
        ]
    _f32c, _, _ = de.score(_samples32c, _log_ok, criteria=dict(_ZERO_CRIT),
                           scenario_name="world-short", expected_edges=[],
                           road=None, scenario=_scn32)
    check("declared actors missing from world FAIL (vehicle + vru)",
          sum("world integrity" in x for x in _f32c) == 2, str(_f32c)[:300])
    _f32d, _, _ = de.score(_samples32, ROOT / "does-not-exist.log",
                           criteria=dict(_ZERO_CRIT), scenario_name="world-synth",
                           expected_edges=[], road=None, scenario=None)
    check("synthetic samples without declared scenario are exempt from marker gate",
          not any("flowsim_invariant_marker" in x for x in _f32d), str(_f32d)[:240])
    print("\n[33] ⑩ R2 绕过负例：pipeline 卸门/重复 id 凑数/补给顶替/marker 绑定")
    def _log_with(text):
        with _tf.NamedTemporaryFile("w", suffix=".log", delete=False) as _lf2:
            _lf2.write(text)
            return Path(_lf2.name)
    # pipeline 读不到 → INCONCLUSIVE（旧版整门卸掉）
    _os.environ["FLOW_PIPELINE"] = str(ROOT / "does-not-exist-pipeline.json")
    _f33, _, _ = de.score(_samples32, _log_ok, criteria=dict(_ZERO_CRIT),
                          scenario_name="world-ok", expected_edges=[],
                          road=None, scenario=_scn32)
    check("unreadable pipeline is INCONCLUSIVE, not gate-off",
          any("pipeline config unreadable" in x for x in _f33), str(_f33)[:240])
    # pipeline 确认无 flowsim → FAIL
    _noflow = _log_with('{"processes": [{"name": "planning"}]}')
    _os.environ["FLOW_PIPELINE"] = str(_noflow)
    _f33, _, _ = de.score(_samples32, _log_ok, criteria=dict(_ZERO_CRIT),
                          scenario_name="world-ok", expected_edges=[],
                          road=None, scenario=_scn32)
    check("declared scenario without flowsim FAILs",
          any("no flowsim" in x for x in _f33), str(_f33)[:240])
    _os.environ["FLOW_PIPELINE"] = str(ROOT / "config" / "pipeline.json")
    # marker 绑错场景 / roads=0 / 无绑定
    _f33, _, _ = de.score(_samples32, _log_with(
        "[INV] summary total=0 scenario=other actors=3 roads=2\n"),
        criteria=dict(_ZERO_CRIT), scenario_name="world-ok",
        expected_edges=[], road=None, scenario=_scn32)
    check("marker bound to wrong scenario FAILs",
          any("wrong world" in x for x in _f33), str(_f33)[:240])
    _f33, _, _ = de.score(_samples32, _log_with(
        "[INV] summary total=0 scenario=world-ok actors=3 roads=0\n"),
        criteria=dict(_ZERO_CRIT), scenario_name="world-ok",
        expected_edges=[], road=None, scenario=_scn32)
    check("marker roads=0 with declared road network FAILs",
          any("roads=0" in x for x in _f33), str(_f33)[:240])
    _f33, _, _ = de.score(_samples32, _log_with(
        "[INV] summary total=0 (spatial+motion+temporal)\n"),
        criteria=dict(_ZERO_CRIT), scenario_name="world-ok",
        expected_edges=[], road=None, scenario=_scn32)
    check("unbound marker is INCONCLUSIVE",
          any("no scenario binding" in x for x in _f33), str(_f33)[:240])
    # 坏 JSON 场景：声明了但 dict 读不到 → INCONCLUSIVE
    _f33, _, _ = de.score(_samples32, _log_ok, criteria=dict(_ZERO_CRIT),
                          scenario_name="world-bad", expected_edges=[],
                          road=None, scenario=None, scenario_declared=True)
    check("declared-but-unreadable scenario is INCONCLUSIVE",
          any("scenario JSON unreadable" in x for x in _f33), str(_f33)[:240])
    # 同 id 重复条目凑数：声明 vehicle id [0,1]，真值只有 id=1 的两条
    _dup = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(20)]
    for _s in _dup:
        _s["metrics"]["scene"]["entities"] = [
            {"id": 1, "scenario_id": 0, "type": "car", "x": 40.0, "y": -1.75},
            {"id": 1, "scenario_id": 0, "type": "car", "x": 41.0, "y": -1.75},
            {"id": 3, "scenario_id": 2, "type": "pedestrian", "x": 30.0, "y": 3.0},
        ]
    _f33, _, _s33 = de.score(_dup, _log_ok, criteria=dict(_ZERO_CRIT),
                             scenario_name="world-ok", expected_edges=[],
                             road=None, scenario=_scn32)
    check("duplicate entity entries cannot pad the count",
          _s33.get("observed_entity_max_by_layer", {}).get("vehicle") == 1
          and any("actor id(s) [1]" in x for x in _f33), str(_f33)[:300])
    # traffic_density 补给顶替：真值只有补给 scenario_id 5/6
    _td = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(20)]
    for _s in _td:
        _s["metrics"]["scene"]["entities"] = [
            {"id": 7, "scenario_id": 5, "type": "car", "x": 40.0, "y": -1.75},
            {"id": 8, "scenario_id": 6, "type": "car", "x": 60.0, "y": -1.75},
            {"id": 3, "scenario_id": 2, "type": "pedestrian", "x": 30.0, "y": 3.0},
        ]
    _f33, _, _ = de.score(_td, _log_ok, criteria=dict(_ZERO_CRIT),
                          scenario_name="world-ok", expected_edges=[],
                          road=None, scenario=_scn32)
    check("traffic_density supply cannot substitute declared actors",
          any("actor id(s) [0, 1]" in x for x in _f33), str(_f33)[:300])

    print("\n[34] ⑩ R3 绕过负例：混合 id/无 type/string id/legacy 吞失败/无名场景")
    _os.environ["FLOW_PIPELINE"] = str(ROOT / "config" / "pipeline.json")
    def _score34(scn, samples, log):
        return de.score(samples, log, criteria=dict(_ZERO_CRIT),
                        scenario_name=scn.get("name") if isinstance(scn, dict) else None,
                        expected_edges=[], road=None, scenario=scn)[0]
    _one_car = [_mk(10 + i * 3, -1.75, 12.0, 0.0, i * 0.25) for i in range(20)]
    for _s in _one_car:
        _s["metrics"]["scene"]["entities"] = [
            {"id": 1, "scenario_id": 0, "type": "car", "x": 40.0, "y": -1.75}]
    # 混合 id：声明 3 车只有 1 个带 id、真值只进 1 辆
    _mixed = {"name": "mixed", "road_network": {"edges": [{"id": 0}]},
              "actors": [{"id": 0, "type": "car"}, {"type": "car"},
                         {"type": "car"}]}
    _f34 = _score34(_mixed, _one_car,
                    _log_with("[INV] summary total=0 scenario=mixed actors=3 roads=2\n"))
    check("mixed id/no-id declaration cannot silently pass",
          any("not reconcilable" in x for x in _f34)
          and any("unidentified declared actors" in x for x in _f34),
          str(_f34)[:300])
    # 无 type / string id / float id
    for _label, _actor in [("no type", {"id": 0}),
                           ("string id", {"id": "0", "type": "car"}),
                           ("float id", {"id": 0.5, "type": "car"}),
                           ("unknown type", {"id": 0, "type": "hovercraft"})]:
        _scn34 = {"name": "decl", "road_network": {"edges": [{"id": 0}]},
                  "actors": [_actor]}
        _f34 = _score34(_scn34, _one_car,
                        _log_with("[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
        check(f"declaration with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f34), str(_f34)[:240])
    # 无 name / name 含空白
    for _label, _scn34 in [
            ("missing name", {"road_network": {"edges": [{"id": 0}]},
                              "actors": [{"id": 0, "type": "car"}]}),
            ("name with space", {"name": "my world",
                                 "road_network": {"edges": [{"id": 0}]},
                                 "actors": [{"id": 0, "type": "car"}]})]:
        _f34 = _score34(_scn34, _one_car,
                        _log_with("[INV] summary total=0 scenario=x actors=1 roads=2\n"))
        check(f"scenario with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f34), str(_f34)[:240])
    # legacy 失败不被后续 summary total=0 吞
    _f34 = _score34(_scn32, _samples32, _log_with(
        "[INVARIANT_FAILED] total=3\n"
        "[INV] summary total=0 scenario=world-ok actors=3 roads=2\n"))
    check("legacy invariant failure not superseded by later summary",
          any("legacy [INVARIANT_FAILED]" in x for x in _f34), str(_f34)[:300])
    # nodes-only 路网声明 roads=0
    _nodes_only = {"name": "nodes-only",
                   "road_network": {"nodes": [{"id": 0}]},
                   "actors": [{"id": 0, "type": "car"}]}
    _f34 = _score34(_nodes_only, _one_car,
                    _log_with("[INV] summary total=0 scenario=nodes-only actors=1 roads=0\n"))
    check("nodes-only road declaration with roads=0 FAILs",
          any("roads=0" in x for x in _f34), str(_f34)[:240])


    print("\n[35] ⑩ R4 绕过负例：id/速度量程/fault 未发生/dump 写失败")
    _os.environ["FLOW_PIPELINE"] = str(ROOT / "config" / "pipeline.json")
    # 声明量程：巨 id / 负 id / ego 巨速度 / fault 远期触发
    for _label, _scn35 in [
            ("giant actor id", {"name": "decl", "actors": [
                {"id": 10**30, "type": "car"}]}),
            ("negative actor id", {"name": "decl", "actors": [
                {"id": -1, "type": "car"}]}),
            ("ego init_speed 1e308", {"name": "decl",
                "ego": {"init_speed": 1e308},
                "actors": [{"id": 0, "type": "car"}]}),
            ("fault triggers after duration", {"name": "decl",
                "duration_s": 10, "fault_injection": "sensor/lidar:60000",
                "actors": [{"id": 0, "type": "car"}]})]:
        _f35 = _score34(_scn35, _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
        check(f"declaration with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f35), str(_f35)[:300])
    # fault 发生对账：样本 t 0..19s，sensor/lidar pub 窗口内停滞/增长
    def _fault_samples(pub_fn):
        _out = [_mk(10 + i * 3, -1.75, 12.0, 0.0, float(i))
                for i in range(20)]
        for _i, _s in enumerate(_out):
            _s["metrics"]["scene"]["entities"] = [
                {"id": 1, "scenario_id": 0, "type": "car",
                 "x": 40.0, "y": -1.75}]
            _s["metrics"]["topics"] = [
                {"name": "sensor/lidar", "pub": pub_fn(_i), "freq": 10.0}]
        return _out
    _scn_fault = {"name": "faulty", "road_network": {"edges": [{"id": 0}]},
                  "duration_s": 20,
                  "fault_injection": "sensor/lidar:8000",
                  "actors": [{"id": 0, "type": "car"}]}
    _marker = ("[INV] summary total=0 scenario=faulty actors=1 roads=2 "
               "fault_declared=1 fault_applied=1 fault_source={src} "
               "fault_dropped={drop} dump_declared=0 dump_failed={df} "
               "dump_rows=0 (spatial+motion+temporal)\n")
    # topic 拼错/multi 未生效：窗口内 pub 照常增长 → FAIL
    _f35 = _score34(_scn_fault, _fault_samples(lambda i: i * 10),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("declared fault that never stopped the topic FAILs",
          any("did not take effect" in x for x in _f35), str(_f35)[:300])
    # 真停滞（8s 后 pub 不再增长）→ 发生成立，无 fault FAIL
    _f35 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("topic pub stall in fault window proves occurrence",
          not any("fault occurrence" in x for x in _f35), str(_f35)[:300])
    # env 覆盖 → INCONCLUSIVE（声明的失效没跑）
    _f35 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with(_marker.format(src="env", drop=5, df=0)))
    check("env override of declared fault is INCONCLUSIVE",
          any("env override" in x for x in _f35), str(_f35)[:300])
    # marker 无 fault 绑定 → INCONCLUSIVE
    _f35 = _score34(_scn_fault, _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with("[INV] summary total=0 scenario=faulty "
                              "actors=1 roads=2\n"))
    check("declared fault without marker binding is INCONCLUSIVE",
          any("no fault_declared" in x for x in _f35), str(_f35)[:300])
    # dump 写失败 → FAIL
    _f35 = _score34(_scn_fault, _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with(_marker.format(src="scenario", drop=3, df=1)))
    check("dump_failed=1 FAILs the scenario",
          any("dump write failed" in x for x in _f35), str(_f35)[:300])

    print("\n[36] ⑩ R5 绕过负例：沉默 topic/短窗/dropped 捷径/dump rows/数值残面")
    # 沉默 topic 假过：多规则第二条 topic 全程 pub=0、by_rule=5,0
    _scn36 = dict(_scn_fault)
    _scn36["fault_injection"] = "sensor/lidar:8000;sensor/camera:8000"
    _samples36 = _fault_samples(lambda i: min(i, 8) * 10)
    for _s in _samples36:
        _s["metrics"]["topics"].append(
            {"name": "sensor/camera", "pub": 0, "freq": 0.0})
    _marker36 = ("[INV] summary total=0 scenario=faulty actors=1 roads=2 "
                 "fault_declared=2 fault_applied=2 fault_source=scenario "
                 "fault_dropped=5 dump_declared=0 dump_failed=0 "
                 "dump_rows=0 fault_dropped_by_rule=5,0 "
                 "(spatial+motion+temporal)\n")
    _f36 = _score34(_scn36, _samples36, _log_with(_marker36))
    check("silent second topic cannot prove fault occurrence",
          any("no publishing baseline" in x for x in _f36), str(_f36)[:300])
    # 单规则沉默 + dropped=0：停滞无基线 → INCONCLUSIVE
    _f36 = _score34(_scn_fault, _fault_samples(lambda i: 0),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("silent single topic without baseline is INCONCLUSIVE",
          any("no publishing baseline" in x for x in _f36), str(_f36)[:300])
    # 单规则 dropped>0 但 pub 照常增长（双写者）→ FAIL 不走捷径
    _f36 = _score34(_scn_fault, _fault_samples(lambda i: i * 10),
                    _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("dropped>0 does not mask topic still publishing",
          any("kept publishing" in x for x in _f36), str(_f36)[:300])
    # 1s 短时 fault 真停滞（8s 触发、9s 恢复）→ 发生成立
    _scn36s = dict(_scn_fault)
    _scn36s["fault_injection"] = "sensor/lidar:8000:1000"
    _f36 = _score34(
        _scn36s,
        _fault_samples(lambda i: i * 10 if i <= 8 else
                       80 if i == 9 else 80 + (i - 9) * 10),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("1s fault stall proves occurrence (adaptive window)",
          not any("fault occurrence" in x for x in _f36), str(_f36)[:300])
    # 多规则 1s + per-rule dropped 归因 → 发生成立
    _scn36m = dict(_scn_fault)
    _scn36m["fault_injection"] = \
        "sensor/lidar:8000:1000;sensor/camera:8000:1000"
    _samples36m = _fault_samples(
        lambda i: i * 10 if i <= 8 else 80 if i == 9 else 80 + (i - 9) * 10)
    for _i, _s in enumerate(_samples36m):
        _s["metrics"]["topics"].append(
            {"name": "sensor/camera",
             "pub": _i * 10 if _i <= 8 else 80 if _i == 9
             else 80 + (_i - 9) * 10, "freq": 10.0})
    _f36 = _score34(_scn36m, _samples36m, _log_with(
        _marker36.replace("fault_dropped=5", "fault_dropped=80")
                 .replace("fault_dropped_by_rule=5,0",
                          "fault_dropped_by_rule=40,40")))
    check("multi-rule 1s fault with per-rule dropped proves occurrence",
          not any("fault occurrence" in x for x in _f36), str(_f36)[:300])
    # dump 声明但 rows=0 → FAIL
    _f36 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with(_marker.format(src="scenario", drop=3, df=0)
                              .replace("dump_declared=0", "dump_declared=1")))
    check("dump_declared=1 with dump_rows=0 FAILs",
          any("wrote 0 rows" in x for x in _f36), str(_f36)[:300])
    # 数值残面声明：criteria/density/ego heading/语法不对齐/窗口截断
    for _label, _scn36d in [
            ("criteria max_duration 1e308",
             {"name": "decl", "pass_criteria": {"max_duration_s": 1e308},
              "actors": [{"id": 0, "type": "car"}]}),
            ("density cars_per_km 1e308",
             {"name": "decl", "traffic_density": {"cars_per_km": 1e308},
              "actors": [{"id": 0, "type": "car"}]}),
            ("ego heading 1e308",
             {"name": "decl", "ego": {"heading": 1e308},
              "actors": [{"id": 0, "type": "car"}]}),
            ("fault topic with spaces",
             {"name": "decl", "duration_s": 20,
              "fault_injection": "sensor / lidar:8000",
              "actors": [{"id": 0, "type": "car"}]}),
            ("fault after 10^20",
             {"name": "decl", "duration_s": 20,
              "fault_injection": "sensor/lidar:100000000000000000000",
              "actors": [{"id": 0, "type": "car"}]}),
            ("finite fault window truncated",
             {"name": "decl", "duration_s": 10,
              "fault_injection": "sensor/lidar:8000:5000",
              "actors": [{"id": 0, "type": "car"}]})]:
        _f36 = _score34(_scn36d, _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
        check(f"declaration with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f36), str(_f36)[:300])
    # 空 fault 串 = 未声明（与 loader 同口径，不误报）
    _scn36e = dict(_scn_fault)
    _scn36e["fault_injection"] = ""
    _f36 = _score34(_scn36e, _fault_samples(lambda i: i * 10),
                    _log_with("[INV] summary total=0 scenario=faulty "
                              "actors=1 roads=2\n"))
    check("empty fault_injection is no declaration",
          not any("fault occurrence" in x or "not reconcilable" in x
                  for x in _f36), str(_f36)[:300])

    print("\n[37] ⑩ R6 负例：基线临近/by_rule 总和/density 窗/null/语法")
    # 早停 topic：pub 仅 0->1s 增长、触发 8s 前已沉默 7s、dropped=0
    _f37 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 1) * 10),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("topic silent long before trigger cannot prove fault",
          any("no publishing baseline" in x for x in _f37), str(_f37)[:300])
    # 临近增长对照：7->8s 仍增长后停滞 -> 成立
    _f37 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 8) * 10),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("growth immediately before trigger proves fault",
          not any("fault occurrence" in x for x in _f37), str(_f37)[:300])
    # by_rule 总和与总数矛盾：5,5 vs fault_dropped=0，沉默第二条
    _f37 = _score34(_scn36, _samples36, _log_with(
        _marker36.replace("fault_dropped=5", "fault_dropped=0")
                 .replace("fault_dropped_by_rule=5,0",
                          "fault_dropped_by_rule=5,5")))
    check("by_rule sum contradicting total is INCONCLUSIVE",
          any("sums to" in x for x in _f37), str(_f37)[:300])
    # density 窗巨值 / null 字段 / Unicode 数字 timing
    for _label, _scn37 in [
            ("density window multiplier 1e308",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"time_windows": [
                  {"start": 0, "end": 30, "multiplier": 1e308}]}}),
            ("density zone giant span",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"zones": [
                  {"start": -1e308, "end": 1e308, "multiplier": 2.0}]}}),
            ("density window missing multiplier",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"time_windows": [
                  {"start": 0, "end": 30}]}}),
            ("pass_criteria null field",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "pass_criteria": {"max_duration_s": None}}),
            ("traffic_density null field",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"cars_per_km": None}}),
            ("traffic_density null block",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": None}),
            ("fault unicode digits",
             {"name": "decl", "duration_s": 20,
              "fault_injection": "sensor/lidar:\u0668\u0660\u0660\u0660",
              "actors": [{"id": 0, "type": "car"}]})]:
        _f37 = _score34(_scn37, _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
        check(f"declaration with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f37), str(_f37)[:300])
    # 合法 density 窗不误报
    _f37 = _score34(
        {"name": "decl", "actors": [{"id": 0, "type": "car"}],
         "traffic_density": {"cars_per_km": 12,
                             "time_windows": [{"start": 0, "end": 30,
                                               "multiplier": 0.5}],
                             "zones": [{"start": 0, "end": 100,
                                        "multiplier": 2.0}]}},
        _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
    check("legal density windows not flagged",
          not any("not reconcilable" in x for x in _f37), str(_f37)[:300])

    print("\n[38] ⑩ R7 负例：基线双端/沉默2s/计数重置/微增长/声明口径")
    # 沉默 2s：pub 增长到 6s 后平坦、触发 8s（R6 2.5s 窗放行）
    _f38 = _score34(_scn_fault,
                    _fault_samples(lambda i: min(i, 6) * 10),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("topic silent 2s before trigger cannot prove fault",
          any("no publishing baseline" in x for x in _f38), str(_f38)[:300])
    # 计数重置：增长到 7s 的 70、8s 起重置为 0（发布者重启换代）
    _f38 = _score34(_scn_fault,
                    _fault_samples(lambda i: i * 10 if i < 8 else 0),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("pub counter reset invalidates stall evidence",
          any("no publishing baseline" in x for x in _f38), str(_f38)[:300])
    # 重置但 per-rule dropped>0：dropped 证据独立成立，不误杀
    _f38 = _score34(_scn_fault,
                    _fault_samples(lambda i: i * 10 if i < 8 else 0),
                    _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("dropped>0 still proves fault despite pub reset",
          not any("fault occurrence" in x for x in _f38), str(_f38)[:300])
    # 稀疏采样：t=0 pub=0、t=7.9 pub=80 后停滞，增长时机不可知
    def _fault_custom(pairs):
        _out = []
        for _t, _pub in pairs:
            _s = _mk(10 + _t * 3, -1.75, 12.0, 0.0, float(_t))
            _s["metrics"]["scene"]["entities"] = [
                {"id": 1, "scenario_id": 0, "type": "car",
                 "x": 40.0, "y": -1.75}]
            _s["metrics"]["topics"] = [
                {"name": "sensor/lidar", "pub": _pub, "freq": 10.0}]
            _out.append(_s)
        return _out
    _f38 = _score34(_scn_fault,
                    _fault_custom([(0, 0), (7.9, 80), (9, 80),
                                   (12, 80), (15, 80)]),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("sparse-sample old growth cannot prove fault",
          any("no publishing baseline" in x for x in _f38), str(_f38)[:300])
    # 微增长单区间 +1（6->7s）后停滞：不算基线
    _f38 = _score34(_scn_fault,
                    _fault_samples(lambda i: 0 if i < 7 else 1),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("single +1 micro-growth is not a baseline",
          any("no publishing baseline" in x for x in _f38), str(_f38)[:300])
    # 低频 topic 多区间 +1（5s 起每秒 +1 到 8s）后停滞：成立
    _f38 = _score34(
        _scn_fault,
        _fault_samples(lambda i: max(0, min(i, 8) - 5)),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("low-rate topic with repeated +1 growth proves fault",
          not any("fault occurrence" in x for x in _f38), str(_f38)[:300])
    # 声明口径：9 窗超容量 / lane_spread 非 bool / 窗未知键
    for _label, _scn38 in [
            ("density 9 windows over capacity",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"time_windows": [
                  {"start": wi * 10, "end": wi * 10 + 5,
                   "multiplier": 1.0} for wi in range(9)]}}),
            ("lane_spread null",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"lane_spread": None}}),
            ("lane_spread string",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"lane_spread": "yes"}}),
            ("density window unknown key",
             {"name": "decl", "actors": [{"id": 0, "type": "car"}],
              "traffic_density": {"zones": [
                  {"start": 0, "end": 100, "multiplier": 2.0,
                   "multipiler": 3.0}]}})]:
        _f38 = _score34(_scn38, _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
        check(f"declaration with {_label} is INCONCLUSIVE",
              any("not reconcilable" in x for x in _f38), str(_f38)[:300])
    # 合法 lane_spread + 8 窗不误报
    _f38 = _score34(
        {"name": "decl", "actors": [{"id": 0, "type": "car"}],
         "traffic_density": {"lane_spread": True,
                             "time_windows": [
                                 {"start": wi * 10, "end": wi * 10 + 5,
                                  "multiplier": 1.0}
                                 for wi in range(8)]}},
        _one_car, _log_with(
            "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
    check("legal lane_spread and 8 windows not flagged",
          not any("not reconcilable" in x for x in _f38), str(_f38)[:300])

    print("\n[39] ⑩ R8 负例：尾窗重置重涨/flat 全区间/样本覆盖/重复键")
    # 尾窗重置+重涨：pub 涨到 100（尾窗起点 10s）、11s 重置 0、
    # 重涨到 90——端点 90<100 旧口径不报增长，dropped>0 假过
    def _regrow(i):
        if i <= 10:
            return i * 10
        if i == 11:
            return 0
        return min(90, (i - 11) * 30)
    _f39 = _score34(_scn_fault, _fault_samples(_regrow),
                    _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("tail-window reset+regrowth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f39), str(_f39)[:300])
    _f39 = _score34(_scn_fault, _fault_samples(_regrow),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("tail-window reset+regrowth FAILs with dropped=0",
          any("kept publishing" in x for x in _f39), str(_f39)[:300])
    # 对照：尾窗重置后停在 0 + dropped>0，发生成立不误杀
    _f39 = _score34(
        _scn_fault,
        _fault_samples(lambda i: i * 10 if i <= 10 else 0),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("tail-window reset then stall with dropped>0 proves fault",
          not any("fault occurrence" in x for x in _f39), str(_f39)[:300])
    # flat 全区间：渐进增长止于 6.75s、沉默 1.25s（> flat_max
    # 1.0s）触发 8s——旧口径更早区间跳过 flat 检查判基线成立
    _dense39 = [(i * 0.25, round(i * 0.25 / 6.75 * 80) if i * 0.25 < 6.75 else 80)
                for i in range(77)]
    _f39 = _score34(_scn_fault, _fault_custom(_dense39),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("gradual growth silent 1.25s before trigger cannot prove fault",
          any("no publishing baseline" in x for x in _f39), str(_f39)[:300])
    # 样本空洞：增长止于 6.5s、6.5->8.25s 无样本、触发 8s
    _hole39 = [(i * 0.25, round(i * 0.25 / 6.5 * 80) if i * 0.25 < 6.5 else 80)
               for i in range(27)] + [(8.25, 80), (10, 80), (12, 80),
                                      (15, 80), (19, 80)]
    _f39 = _score34(_scn_fault, _fault_custom(_hole39),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("sample hole before trigger cannot prove fault",
          any("no publishing baseline" in x for x in _f39), str(_f39)[:300])
    # 零时长跳变：同时间戳重复条目 0->50 不是发布基线
    _zero39 = [(i * 0.25, 0) for i in range(32)] + \
        [(7.9, 0), (7.9, 50), (9, 50), (12, 50), (15, 50), (19, 50)]
    _f39 = _score34(_scn_fault, _fault_custom(_zero39),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("zero-duration pub jump is not a baseline",
          any("no publishing baseline" in x for x in _f39), str(_f39)[:300])
    # 重复键：解析期收集，声明检查 INCONCLUSIVE（旧 dict 层查不到）
    _dup39 = de.parse_scenario_json_text(
        '{"name": "decl", "actors": [{"id": 0, "type": "car"}],'
        ' "traffic_density": {"zones": [{"start": 0, "start": 5,'
        ' "end": 9, "multiplier": 1.0}]}}')
    _f39 = _score34(_dup39, _one_car, _log_with(
        "[INV] summary total=0 scenario=decl actors=1 roads=2\n"))
    check("duplicate JSON keys in scenario are INCONCLUSIVE",
          any("duplicate JSON keys" in x for x in _f39), str(_f39)[:300])
    _ok39 = de.parse_scenario_json_text(
        '{"name": "decl", "actors": [{"id": 0, "type": "car"}]}')
    check("scenario without duplicate keys parses clean",
          de.scenario_declaration_issues(_ok39) == [],
          str(de.scenario_declaration_issues(_ok39))[:200])

    print("\n[40] ⑩ R9 负例：下降样本已重涨/flat 量到触发点")
    # 重置在采样间隔内完成且已重涨：尾窗 10s pub=100、11s pub=50
    # 后停滞——下降本身证明重置，50 即重置后已发布数，旧段扫描把
    # 下降样本当新段起点记增长 0，dropped>0 假过（可靠性席亲跑）
    _f40 = _score34(
        _scn_fault,
        _fault_samples(lambda i: i * 10 if i <= 10 else 50),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("tail reset already regrown at decline sample FAILs",
          any("kept publishing" in x for x in _f40), str(_f40)[:300])
    # 同族：重置+重涨全程落在宽限窗内（9s 重置 0、10s 已重涨 90
    # 后停滞）——宽限容忍普通增长在途排空，不容忍换代重涨
    _f40 = _score34(
        _scn_fault,
        _fault_samples(lambda i: i * 10 if i <= 8 else
                       0 if i == 9 else 90),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace-window reset+regrowth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f40), str(_f40)[:300])
    # 对照：宽限窗普通增长（无重置）后尾窗停滞，发生成立不误杀
    _f40 = _score34(
        _scn_fault,
        _fault_samples(lambda i: min(i, 10) * 10),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("ordinary grace-window growth then stall proves fault",
          not any("fault occurrence" in x for x in _f40), str(_f40)[:300])
    # 对照：宽限窗重置后停在 0 + dropped>0，发生成立不误杀
    _f40 = _score34(
        _scn_fault,
        _fault_samples(lambda i: i * 10 if i <= 8 else 0),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace-window reset then stall with dropped>0 proves fault",
          not any("fault occurrence" in x for x in _f40), str(_f40)[:300])
    # flat+覆盖容忍叠加：渐进增长止于 6.75s、flat 样本到 7.0s、
    # 7->9s 空洞、触发 8s——旧 flat 只量到末个触发前样本（0.25s）
    # 与覆盖容忍（1.0s）首尾相接，沉默 1.25s 仍判基线成立
    _hole40 = [(i * 0.25, round(i * 0.25 / 6.75 * 80) if i * 0.25 < 6.75 else 80)
               for i in range(29)] + [(9, 80), (10, 80), (12, 80),
                                      (15, 80), (19, 80)]
    _f40 = _score34(_scn_fault, _fault_custom(_hole40),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("flat+hole tolerances cannot stack past flat_max",
          any("no publishing baseline" in x for x in _f40), str(_f40)[:300])
    # 稀疏历史拉高 cadence：触发 30s，0->20s 每 2s 一样本、触发前
    # 密集采样增长止于 28.75s、沉默 1.25s——全程中位间隔被历史
    # 稀疏样本拉到 2s 放宽 flat_max，旧口径判基线成立
    _scn40late = dict(_scn_fault)
    _scn40late["duration_s"] = 40
    _scn40late["fault_injection"] = "sensor/lidar:30000"
    _late40 = [(i * 2, i * 10) for i in range(11)] + \
        [(27.5, 100), (27.75, 105), (28, 110), (28.25, 115),
         (28.5, 120), (28.75, 125), (29.75, 125), (31, 125),
         (32, 125), (35, 125), (39, 125)]
    _f40 = _score34(_scn40late, _fault_custom(_late40),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("sparse history cannot inflate cadence tolerance",
          any("no publishing baseline" in x for x in _f40), str(_f40)[:300])

    print("\n[41] ⑩ R10 负例：宽限触发点下降/cadence 两端绑窗")
    # 下降样本恰落触发点：7s pub=70、8s pub=0、9s 已重涨 90 后
    # 停滞——与 9s 重置同为触发后新一代发布，旧宽限扫描只认
    # 触发后下降整段逃逸（架构席亲跑）
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(8, 0), (9, 90), (10, 90), (12, 90),
                       (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("decline exactly at trigger then regrowth FAILs",
          any("kept publishing" in x for x in _f41), str(_f41)[:300])
    # 下降样本在触发前紧邻（7.9s pub=0）后触发后重涨，同判
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (9, 90), (10, 90), (12, 90),
                       (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("decline just before trigger then regrowth FAILs",
          any("kept publishing" in x for x in _f41), str(_f41)[:300])
    # 下降后触发点等值样本（7.9s/8s pub=0）再重涨，仍是换代
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (8, 0), (9, 90), (10, 90),
                       (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("decline then equal sample at trigger then regrowth FAILs",
          any("kept publishing" in x for x in _f41), str(_f41)[:300])
    # 对照：下降样本已重涨到 90 且触发后峰值恰为 90——重涨
    # 发生在触发前，不误杀，dropped>0 发生成立
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (7, 100), (8, 90), (9, 90),
                       (10, 90), (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("decline already regrown pre-trigger then stall proves fault",
          not any("fault occurrence" in x for x in _f41),
          str(_f41)[:300])
    # 对照：下降后触发前已有增长（新一代基线）+ 普通宽限排空
    # 后停滞，不按换代重涨误杀
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0), (7, 40),
                       (8, 80), (9, 90), (10, 90), (12, 90),
                       (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("pre-trigger regrowth plus grace drain proves fault",
          not any("fault occurrence" in x for x in _f41),
          str(_f41)[:300])
    # cadence 双峰：间隔只绑终点时两个 1s 间隔把中位拉到 1.0，
    # 增长止于 6.75s、触发前沉默 1.25s 仍判基线成立（可靠性
    # 席探针 F）；两端绑窗后中位 0.25，沉默超 flat_max
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(3.6, 0), (4.6, 10), (5.6, 20), (6.6, 30),
                       (6.75, 80), (7, 80), (9, 80), (10, 80),
                       (12, 80), (15, 80), (19, 80)]),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("bimodal cadence cannot inflate tolerance past silence",
          any("no publishing baseline" in x for x in _f41),
          str(_f41)[:300])
    # cadence 跨窗长间隔：20->27.9 的 7.9s 间隔终点在窗内全长
    # 计入把 flat_max 拉到 15.8s（架构席亲跑）；两端绑窗后
    # 只剩 0.1s 间隔，沉默 2s 不构成基线
    _f41 = _score34(
        _scn40late,
        _fault_custom([(20, 0), (27.9, 100), (28, 110), (31, 110),
                       (32, 110), (35, 110), (39, 110)]),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("cross-window interval cannot inflate cadence tolerance",
          any("no publishing baseline" in x for x in _f41),
          str(_f41)[:300])
    # 对照：双峰采样但增长临近触发（止于 7.75s）后停滞，
    # 基线照常成立不误杀
    _f41 = _score34(
        _scn_fault,
        _fault_custom([(3.6, 0), (4.6, 10), (5.6, 20), (6.6, 30),
                       (6.75, 80), (7.5, 85), (7.75, 90), (9, 90),
                       (10, 90), (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("bimodal cadence with recent growth proves fault",
          not any("fault occurrence" in x for x in _f41),
          str(_f41)[:300])

    print("\n[42] ⑩ R11 负例：微增长洗白换代/确立写者豁免边界")
    # 下降后触发前只涨 1 条：7.9s pub=0、7.95s pub=1、9s 已
    # 重涨 90——与无微增长形态同为新一代在 fault 窗口发布约
    # 90 条，旧 all(等值) 条件一破整段跳过换代检查（可靠性
    # 席探针 B 亲跑）
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (7.95, 1), (8, 1), (9, 90),
                       (10, 90), (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("one pre-trigger micro-growth cannot whitewash regrowth",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])
    # 对照：微增长后触发即停、宽限零增长，dropped>0 发生
    # 成立不误杀——触发前那 1 条不在 fault 窗口内
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (7.95, 1), (8, 1), (9, 1),
                       (10, 1), (12, 1), (15, 1), (19, 1)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("micro-growth then stall at trigger proves fault",
          not any("fault occurrence" in x for x in _f42),
          str(_f42)[:300])
    # +2 微增长同族：单区间达到基线量级也不豁免——下降距
    # 触发只有 0.1s，新一代尚未确立
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (7.95, 2), (8, 2), (9, 90),
                       (10, 90), (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("two pre-trigger micro-growth cannot whitewash regrowth",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])
    # 下降距触发 1.5s 但触发前只涨 1 条：存在时长够、发布
    # 基线未确立，宽限爆发 90 仍是换代重涨
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (7.9, 1), (8, 1), (9, 90), (10, 90),
                       (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("old decline with only +1 growth is not established",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])
    # 低频确立（下降后两个 +1 区间）后宽限爆发：宽限增长
    # 远超触发前重涨量，不按普通排空豁免
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (7, 1), (8, 2), (9, 90), (10, 90),
                       (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("low-rate established writer cannot burst in grace",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])
    # 下降在触发前短窗内即使触发前已涨 40：新一代存在
    # 不满 1s，未确立，宽限峰值整段计换代重涨
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(i, i * 10) for i in range(8)] +
                      [(7.9, 0), (8, 40), (9, 90), (10, 90),
                       (12, 90), (15, 90), (19, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("large growth in last 0.1s is not established",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])
    # 对照边界：下降恰在触发前 1s、触发前重涨 80、宽限
    # 增长恰为 80——已确立写者普通排空，不误杀
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (7, 0),
                       (7.5, 40), (8, 80), (9, 160), (10, 160),
                       (12, 160), (15, 160), (19, 160)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("established writer grace growth up to pre-growth proves",
          not any("fault occurrence" in x for x in _f42),
          str(_f42)[:300])
    # 同形态宽限增长 81 超过触发前重涨量 80：超出部分是
    # 换代爆发，判 FAIL
    _f42 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (7, 0),
                       (7.5, 40), (8, 80), (9, 161), (10, 161),
                       (12, 161), (15, 161), (19, 161)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("established writer grace growth past pre-growth FAILs",
          any("kept publishing" in x for x in _f42), str(_f42)[:300])

    print("\n[43] ⑩ R12 负例：豁免上限只认合格区间增长")
    # 不合格大增长抬上限：下降后 6.5->6.6s 涨 80，但增长后
    # 沉默到触发 1.4s >= flat_max，该区间不合格；真正合格
    # 的只有 7.5->8s 的 +2。旧口径上限取下降后总重涨量
    # 82，宽限爆发 80 被整段豁免；上限绑合格区间后只豁免
    # 2，超出部分判换代重涨 FAIL。
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (6.6, 80), (7.5, 80), (8, 82), (9, 162),
                       (10, 162), (12, 162), (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("stale unqualified growth cannot raise grace cap",
          any("kept publishing" in x for x in _f43), str(_f43)[:300])
    # 对照：同形态宽限增长恰为合格区间量 2，普通排空成立
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (6.6, 80), (7.5, 80), (8, 82), (9, 84),
                       (10, 84), (12, 84), (15, 84), (19, 84)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace growth up to qualified growth proves fault",
          not any("fault occurrence" in x for x in _f43),
          str(_f43)[:300])
    # 零时长跳变抬上限：同时间戳 0->80 不是发布基线区间，
    # 不能给宽限爆发 80 充当豁免额度
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (6.5, 80), (7.5, 80), (8, 82), (9, 162),
                       (10, 162), (12, 162), (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("zero-duration jump cannot raise grace cap",
          any("kept publishing" in x for x in _f43), str(_f43)[:300])
    # 区间起点在基线窗外抬上限：5.4->7.9s 的 +80 增长时机
    # 不可知（可能全在窗外），合格的只有 7.9->8s 的 +2
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (4, 100), (5, 0), (5.4, 0),
                       (7.9, 80), (8, 82), (9, 162), (10, 162),
                       (12, 162), (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("growth interval starting before window cannot raise cap",
          any("kept publishing" in x for x in _f43), str(_f43)[:300])
    # 上限是合格区间之和不是单区间最大值：两个合格 +1
    # 区间确立低频写者，宽限增长 3 超出合格总量 2 判 FAIL
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (6.6, 80), (7.2, 81), (8, 82), (9, 85),
                       (10, 85), (12, 85), (15, 85), (19, 85)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace cap is sum of qualified intervals, past it FAILs",
          any("kept publishing" in x for x in _f43), str(_f43)[:300])
    # 对照：宽限增长恰为两个合格区间总量 2，成立不误杀
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (6.6, 80), (7.2, 81), (8, 82), (9, 84),
                       (10, 84), (12, 84), (15, 84), (19, 84)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace growth up to qualified interval sum proves fault",
          not any("fault occurrence" in x for x in _f43),
          str(_f43)[:300])
    # 不合格跳变在合格区间之后：合格 +2 先确立，触发点同
    # 时间戳再跳 +80，顺序换位同样不给豁免额度
    _f43 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (5, 50), (6, 100), (6.5, 0),
                       (7.4, 0), (7.9, 2), (8, 2), (8, 82),
                       (9, 162), (10, 162), (12, 162), (15, 162),
                       (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("zero-duration jump after qualified interval raises no cap",
          any("kept publishing" in x for x in _f43), str(_f43)[:300])

    print("\n[44] ⑩ R13 负例：区间时长/cadence 解耦/pub 域")
    # 长区间整段给额度：5.6->7.9s 的 2.3s 区间 +80 两端都在
    # 窗内、flat 仅 0.1s，旧口径全额豁免宽限爆发 80；增长
    # 可能全在 5.6s 爆发完再沉默 2.2s，端点在窗内不证明
    # 临近发布（架构席 E 亲跑）。合格的只有 7.9->8s 的 +2。
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(5.4, 100), (5.5, 0), (5.6, 0), (7.9, 80),
                       (8, 82), (9, 162), (10, 162), (12, 162),
                       (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("long growth interval cannot grant full grace cap",
          any("kept publishing" in x for x in _f44), str(_f44)[:300])
    # 同一时间线加密采样（补两个 flat 样本）结论不得翻转：
    # 缺样本不能奖励全额额度（架构席 E2 对照）
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(5.4, 100), (5.5, 0), (5.6, 0), (6.6, 80),
                       (7.5, 80), (7.9, 80), (8, 82), (9, 162),
                       (10, 162), (12, 162), (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("denser sampling of same timeline also FAILs",
          any("kept publishing" in x for x in _f44), str(_f44)[:300])
    # 起点刚进窗的长区间同族：5.5->7.9s +80 时机不可知，
    # 与窗外起点 5.4 只差 0.1s（可靠性席 E 亲跑）
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(5, 100), (5.5, 0), (7.9, 80), (8, 82),
                       (9, 162), (10, 162), (12, 162), (15, 162),
                       (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("window-edge long interval cannot grant grace cap",
          any("kept publishing" in x for x in _f44), str(_f44)[:300])
    # cadence 自我抬高：删掉 flat 样本使间隔集变 [0.1, 1.4]，
    # 上中位把 flat_max 抬到 2.8、陈旧 +80 变合格；证据更
    # 少结论不得更强（可靠性席 F 亲跑）
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(4.5, 100), (5, 0), (6.5, 0), (6.6, 80),
                       (8, 82), (9, 162), (10, 162), (12, 162),
                       (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("deleting flat sample cannot strengthen verdict",
          any("kept publishing" in x for x in _f44), str(_f44)[:300])
    # 对照同形态带 flat 样本：同样 FAIL，两形态结论一致
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(4.5, 100), (5, 0), (6.5, 0), (6.6, 80),
                       (7.5, 80), (8, 82), (9, 162), (10, 162),
                       (12, 162), (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("same timeline with flat sample also FAILs",
          any("kept publishing" in x for x in _f44), str(_f44)[:300])
    # 基线侧长区间：5.6->7.9s +80 后停滞、dropped=0，长
    # 区间不算临近基线，停滞证明不了 fault 发生
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(5.6, 0), (7.9, 80), (8, 80), (9, 80),
                       (10, 80), (12, 80), (15, 80), (19, 80)]),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("long interval alone is not a publishing baseline",
          any("fault occurrence" in x for x in _f44), str(_f44)[:300])
    # 对照真稀疏 cadence：0.8s 间隔连续增长确立写者，区间
    # 时长与 cadence 同尺度，宽限增长在合格总量内不误杀
    _f44 = _score34(
        _scn_fault,
        _fault_custom([(5, 100), (5.7, 0), (6.5, 40), (7.3, 80),
                       (8, 82), (9, 162), (10, 162), (12, 162),
                       (15, 162), (19, 162)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("true sparse cadence established writer proves fault",
          not any("fault occurrence" in x for x in _f44),
          str(_f44)[:300])
    # pub 域：下降到负值再回到 +2 旧口径记合格增长 82 抬
    # 上限；累计计数负值是损坏数据，整条规则 INCONCLUSIVE
    for _label44, _bad44 in [("negative", -80),
                             ("inf", float("inf")),
                             ("nan", float("nan"))]:
        _f44 = _score34(
            _scn_fault,
            _fault_custom([(6, 100), (6.5, _bad44), (7.5, 0),
                           (8, 2), (9, 82), (10, 82), (12, 82),
                           (15, 82), (19, 82)]),
            _log_with(_marker.format(src="scenario", drop=5, df=0)))
        check(f"{_label44} pub is corrupt evidence, inconclusive",
              any("INCONCLUSIVE [fault occurrence]" in x
                  for x in _f44), str(_f44)[:300])

    print("\n[45] ⑩ R14 负例：t_demo 时间身份/pub 整数域")
    # 尾窗增长证据样本 pub=999 藏在 t=11：t_demo 合法时判
    # kept publishing FAIL（对照）；t_demo 损坏时旧口径
    # _sample_time_seconds 回退 timestamp/0 把样本搬到 t=0，
    # 证据整条消失判发生成立（可靠性席亲跑）。时间身份损坏
    # 须整条规则 INCONCLUSIVE，不回退删证据。
    _base45 = [(0, 0), (7, 70), (8, 80), (9, 80), (10, 80),
               (12, 80), (15, 80), (19, 80)]

    def _hidden45(mut):
        _samples = _fault_custom(_base45)
        _h = _fault_custom([(11, 999)])[0]
        mut(_h)
        return _samples + [_h]

    _f45 = _score34(_scn_fault,
                    _hidden45(lambda h: h.update(t_demo=11.0)),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("tail growth with valid t_demo FAILs (control)",
          any("kept publishing" in x for x in _f45), str(_f45)[:300])
    for _label45, _mut45 in [
            ("t_demo inf", lambda h: (h.update(t_demo=float("inf")),
                                      h.pop("timestamp"))),
            ("t_demo nan", lambda h: (h.update(t_demo=float("nan")),
                                      h.pop("timestamp"))),
            ("t_demo string", lambda h: (h.update(t_demo="11"),
                                         h.pop("timestamp"))),
            ("t_demo bool", lambda h: (h.update(t_demo=True),
                                       h.pop("timestamp"))),
            # t_demo 坏不许拿合法 timestamp 顶替身份
            ("t_demo inf with valid timestamp",
             lambda h: h.update(t_demo=float("inf"))),
            ("timestamp string", lambda h: h.update(timestamp="11")),
            ("timestamp non-numeric",
             lambda h: h.update(timestamp="abc")),
            ("timestamp inf",
             lambda h: h.update(timestamp=float("inf"))),
            ("no time identity", lambda h: h.pop("timestamp"))]:
        _f45 = _score34(_scn_fault, _hidden45(_mut45),
                        _log_with(_marker.format(src="scenario",
                                                 drop=0, df=0)))
        check(f"hidden tail growth with {_label45} is INCONCLUSIVE",
              any("INCONCLUSIVE [fault occurrence]" in x for x in _f45),
              str(_f45)[:300])
    # 对照：t_demo=None 是缺席语义，timestamp=11 照常定位
    # 尾窗增长判 FAIL，不误杀
    _f45 = _score34(_scn_fault,
                    _hidden45(lambda h: h.update(t_demo=None)),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("t_demo None falls back to timestamp (control)",
          any("kept publishing" in x for x in _f45), str(_f45)[:300])
    # pub 整数域：小数/巨值累计计数是损坏数据，旧口径
    # 2.5 基线、80.5 合格增长、1e308 全判发生成立
    # （可靠性席亲跑）；巨 int 还会 float 强转 OverflowError
    for _label45, _pairs45 in [
            ("fractional baseline pub",
             [(0, 0), (7, 2.5), (8, 80), (9, 80), (12, 80),
              (19, 80)]),
            ("fractional qualified pub",
             [(0, 0), (7, 0), (7.5, 40.5), (8, 80.5), (9, 160.5),
              (12, 160.5), (19, 160.5)]),
            ("giant pub 1e308",
             [(0, 0), (7, 0), (8, 1e308), (9, 1e308), (12, 1e308),
              (19, 1e308)]),
            ("huge int pub",
             [(0, 0), (7, 70), (8, 10 ** 400), (9, 10 ** 400),
              (19, 10 ** 400)])]:
        _f45 = _score34(_scn_fault, _fault_custom(_pairs45),
                        _log_with(_marker.format(src="scenario",
                                                 drop=0, df=0)))
        check(f"{_label45} is corrupt evidence, inconclusive",
              any("INCONCLUSIVE [fault occurrence]" in x for x in _f45),
              str(_f45)[:300])
    # 对照：整数值 float pub（80.0）是合法计数，不误杀
    _f45 = _score34(_scn_fault,
                    _fault_custom([(0, 0.0), (7, 70.0), (8, 80.0),
                                   (9, 80.0), (12, 80.0), (19, 80.0)]),
                    _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("integral float pub proves fault (control)",
          not any("fault occurrence" in x for x in _f45),
          str(_f45)[:300])

    print("\n[46] ⑩ R15 负例：负时间身份/pub 上界强转前")
    # 负时间身份把尾窗增长样本搬到触发前整条消失（两席
    # 亲跑 t_demo=-11/-0.5、timestamp=-11 旧口径判发生
    # 成立）：t_demo 已历秒数与 timestamp 定义域都 >=0，
    # 负值与负 pub 同属损坏数据，整条规则 INCONCLUSIVE。
    # 不设负容忍窗——容忍内的 -0.5 落点同样藏证据。
    for _label46, _mut46 in [
            ("t_demo -11", lambda h: h.update(t_demo=-11.0)),
            ("t_demo -0.5", lambda h: h.update(t_demo=-0.5)),
            # t_demo 负不许拿合法 timestamp 顶替身份
            ("t_demo -11 with valid timestamp",
             lambda h: h.update(t_demo=-11.0, timestamp=11.0)),
            ("timestamp -11", lambda h: h.update(timestamp=-11.0)),
            ("timestamp -0.5", lambda h: h.update(timestamp=-0.5))]:
        _f46 = _score34(_scn_fault, _hidden45(_mut46),
                        _log_with(_marker.format(src="scenario",
                                                 drop=0, df=0)))
        check(f"hidden tail growth with {_label46} is INCONCLUSIVE",
              any("INCONCLUSIVE [fault occurrence]" in x for x in _f46),
              str(_f46)[:300])
    # 对照：t_demo=0 是合法已历时刻（重复 t=0 停滞样本
    # 不误杀，发生照常成立）
    # _fault_custom 的 t=0 样本 timestamp=0；显式盖 t_demo=0
    _samples46 = _fault_custom(_base45)
    _zero46 = _fault_custom([(0, 0)])[0]
    _zero46["t_demo"] = 0.0
    _f46 = _score34(_scn_fault, _samples46 + [_zero46],
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("t_demo zero is a valid elapsed identity (control)",
          not any("fault occurrence" in x for x in _f46),
          str(_f46)[:300])
    # pub 上界查强转前原值：int 型 2^53+1 经 float 强转
    # 舍入成 2^53，旧口径强转后查 >2^53 查不到判发生
    # 成立（架构席亲跑）；恰 2^53 对照不误杀，float 型
    # 2^53+2 同口径 INCONCLUSIVE
    _cap46 = 2 ** 53
    _f46 = _score34(
        _scn_fault,
        _fault_custom([(0, 0), (7, _cap46 - 10), (8, _cap46),
                       (9, _cap46), (12, _cap46), (19, _cap46)]),
        _log_with(_marker.format(src="scenario", drop=0, df=0)))
    check("pub exactly 2^53 proves fault (control)",
          not any("fault occurrence" in x for x in _f46),
          str(_f46)[:300])
    for _label46, _pairs46 in [
            ("int pub 2^53+1",
             [(0, 0), (7, _cap46 - 9), (8, _cap46 + 1),
              (9, _cap46 + 1), (12, _cap46 + 1),
              (19, _cap46 + 1)]),
            ("float pub 2^53+2",
             [(0, 0), (7, float(_cap46 - 10)),
              (8, float(_cap46 + 2)), (9, float(_cap46 + 2)),
              (12, float(_cap46 + 2)), (19, float(_cap46 + 2))])]:
        _f46 = _score34(_scn_fault, _fault_custom(_pairs46),
                        _log_with(_marker.format(src="scenario",
                                                 drop=0, df=0)))
        check(f"{_label46} is corrupt evidence, inconclusive",
              any("INCONCLUSIVE [fault occurrence]" in x
                  for x in _f46), str(_f46)[:300])

    # ⑩ R18: 带 fault epoch 锚的 marker（提交点墙钟秒）。
    # offset 轴相对化锚绑 fault 计时起点，不取首样本
    # 原点——首帧滞后形态见 [49]。[47]/[48] offset
    # 形态的 epoch 即轴基数（首样本恰在起点对照）。
    def _marker_anchor(drop, unix_s, mono_s=500000.0):
        return ("[INV] summary total=0 scenario=faulty actors=1 "
                "roads=2 fault_declared=1 fault_applied=1 "
                "fault_source=scenario "
                f"fault_dropped={drop} dump_declared=0 "
                "dump_failed=0 dump_rows=0 "
                f"fault_dropped_by_rule={drop} "
                f"fault_start_unix_s={unix_s:.6f} "
                f"fault_start_mono_s={mono_s:.6f} "
                "(spatial+motion+temporal)\n")

    print("\n[47] ⑩ R16 负例：时间身份上界/运行时长域/异尺度混排")
    # 有限时长 fault（8-13s、duration 20s）下，尾窗增长
    # 样本把时间身份搬到远超场景时长处，证据整条落到
    # fault 窗外被段扫描忽略判发生成立（架构席亲跑
    # t_demo=25/100/999/1e308、unix/micro timestamp 混入）：
    # 与 R15 负时间搬到触发前同一删证据通道，只是换了
    # 方向。定义域 = 声明运行时长 + 2s 收尾余量，越界
    # 整条规则 INCONCLUSIVE。
    _scn47 = dict(_scn_fault,
                  fault_injection="sensor/lidar:8000:5000")
    # 对照：fault 结束后时长内恢复增长（13.5s）成立
    _f47 = _score34(_scn47,
                    _hidden45(lambda h: h.update(timestamp=13.5)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("post-fault recovery within runtime proves fault",
          not any("fault occurrence" in x for x in _f47),
          str(_f47)[:300])
    for _label47, _mut47 in [
            ("t_demo 25", lambda h: h.update(t_demo=25.0)),
            ("t_demo 999", lambda h: h.update(t_demo=999.0)),
            ("t_demo 1e308", lambda h: h.update(t_demo=1e308)),
            ("timestamp 25", lambda h: h.update(timestamp=25.0)),
            ("timestamp unix",
             lambda h: h.update(timestamp=1700000011.0)),
            ("timestamp micro-unix",
             lambda h: h.update(timestamp=1700000011000000.0)),
            ("timestamp 11e6",
             lambda h: h.update(timestamp=11000000.0))]:
        _f47 = _score34(_scn47, _hidden45(_mut47),
                        _log_with(_marker.format(src="scenario",
                                                 drop=0, df=0)))
        check(f"hidden tail growth with {_label47} is INCONCLUSIVE",
              any("INCONCLUSIVE [fault occurrence]" in x
                  for x in _f47), str(_f47)[:300])
    # 余量边界两侧：duration+2s 收尾样本不误杀，越余量
    # 即损坏身份
    _f47 = _score34(_scn47,
                    _hidden45(lambda h: h.update(t_demo=22.0)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("sample at runtime+margin boundary proves fault",
          not any("fault occurrence" in x for x in _f47),
          str(_f47)[:300])
    _f47 = _score34(_scn47,
                    _hidden45(lambda h: h.update(t_demo=22.5)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("sample past runtime+margin is INCONCLUSIVE",
          any("INCONCLUSIVE [fault occurrence]" in x for x in _f47),
          str(_f47)[:300])
    # 对照：永久 fault 域内远期增长（19s）照常 FAIL，
    # 上界不吞域内证据
    _f47 = _score34(_scn_fault,
                    _hidden45(lambda h: h.update(timestamp=19.0)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("permanent fault in-domain tail growth FAILs",
          any("kept publishing" in x for x in _f47),
          str(_f47)[:300])
    # 对照：均匀 unix 轴（真实 monitor timestamp 尺度）
    # 带 fault epoch 锚时 dropped 证据照常成立，不因
    # 原点大误杀（R18 锚缺失形态见 [49]）
    _f47 = _score34(
        _scn47,
        _fault_custom([(1700000000 + _t, _p)
                       for _t, _p in _base45]),
        _log_with(_marker_anchor(5, 1700000000.0)))
    check("uniform unix time axis proves fault via dropped",
          not any("fault occurrence" in x for x in _f47),
          str(_f47)[:300])
    # 反向混排：unix 轴混入 elapsed 样本同样显形（带锚
    # 也不跨尺度对齐冒充）
    _f47 = _score34(
        _scn47,
        _fault_custom([(1700000000 + _t, _p)
                       for _t, _p in _base45])
        + _fault_custom([(15, 999)]),
        _log_with(_marker_anchor(5, 1700000000.0)))
    check("elapsed sample mixed into unix axis is INCONCLUSIVE",
          any("INCONCLUSIVE [fault occurrence]" in x for x in _f47),
          str(_f47)[:300])
    # max_duration 回退（r157 形态 duration_s=0/max=60）：
    # 域内恢复（25s）成立、远期搬移（999）损坏
    _scn47max = dict(_scn47, duration_s=0,
                     pass_criteria={"max_duration_s": 60.0})
    _f47 = _score34(_scn47max,
                    _hidden45(lambda h: h.update(t_demo=25.0)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("recovery within max_duration domain proves fault",
          not any("fault occurrence" in x for x in _f47),
          str(_f47)[:300])
    _f47 = _score34(_scn47max,
                    _hidden45(lambda h: h.update(t_demo=999.0)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("far relocation past max_duration is INCONCLUSIVE",
          any("INCONCLUSIVE [fault occurrence]" in x for x in _f47),
          str(_f47)[:300])
    # 无声明时长：绝对帽之外靠样本轴断裂对账，t=999
    # 与主轴脱节不放行
    _scn47nodur = {k: v for k, v in _scn47.items()
                   if k != "duration_s"}
    _f47 = _score34(_scn47nodur,
                    _hidden45(lambda h: h.update(t_demo=999.0)),
                    _log_with(_marker.format(src="scenario",
                                             drop=0, df=0)))
    check("far relocation off sample axis is INCONCLUSIVE",
          any("INCONCLUSIVE [fault occurrence]" in x for x in _f47),
          str(_f47)[:300])

    print("\n[48] ⑩ R17 负例：offset 轴证据定位相对化")
    # R16 只把 offset 轴相对化进越界判定（_tm_rel 喂
    # _tm_bad），_pubs 仍存原始时间值：均匀 unix/微秒/
    # 单调/平移轴上尾窗增长整段落到 fault 窗外，
    # dropped>0 时 topic 明明持续发布却判发生成立——
    # 正是 (c) 双写者形态换了时间轴原点（两席亲跑）；
    # 同一根因使 offset 轴 stall+baseline 路径恒死
    # （只能靠 dropped）。生产路径 score() 在 t_demo
    # 回填前跑，monitor 样本正是 timestamp-only offset
    # 轴。相对化须覆盖全部消费面：基线/尾窗/段扫描
    # 与越界判定同用相对轴（R17 原点=样本集最早样本；
    # R18 改绑 fault epoch 锚，本节 epoch=轴基数，
    # 首样本恰在起点对照，首帧滞后见 [49]）。
    _grow48 = [(0, 0), (7, 70), (8, 80), (9, 80), (10, 80),
               (11, 120), (12, 120), (15, 120), (19, 120)]
    # 对照：elapsed 原轴尾窗增长 + dropped>0 照常 FAIL
    _f48 = _score34(_scn47, _fault_custom(_grow48),
                    _log_with(_marker.format(src="scenario",
                                             drop=5, df=0)))
    check("elapsed-axis tail growth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f48),
          str(_f48)[:300])
    for _label48, _off48 in [
            ("unix seconds", 1700000000.0),
            ("monotonic 500000", 500000.0),
            ("elapsed shifted +100", 100.0),
            ("elapsed shifted +23", 23.0),
            ("elapsed shifted +22.5", 22.5)]:
        _f48 = _score34(
            _scn47,
            _fault_custom([(_off48 + _t, _p)
                           for _t, _p in _grow48]),
            _log_with(_marker_anchor(
                5,
                1700000000.0 if _off48 == 500000.0 else _off48,
                _off48 if _off48 == 500000.0 else 500000.0)))
        check(f"{_label48} axis tail growth FAILs despite dropped>0",
              any("kept publishing" in x for x in _f48),
              str(_f48)[:300])
    # 微秒 unix 轴同形态
    _f48 = _score34(
        _scn47,
        _fault_custom([((1700000000.0 + _t) * 1000000.0, _p)
                       for _t, _p in _grow48]),
        _log_with(_marker_anchor(5, 1700000000.0)))
    check("microsecond unix axis tail growth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f48),
          str(_f48)[:300])
    # 永久 fault offset 轴同形态
    _f48 = _score34(
        _scn_fault,
        _fault_custom([(1700000000.0 + _t, _p)
                       for _t, _p in _grow48]),
        _log_with(_marker_anchor(5, 1700000000.0)))
    check("permanent fault unix-axis tail growth FAILs",
          any("kept publishing" in x for x in _f48),
          str(_f48)[:300])
    # 段扫描相对化：offset 轴尾窗重置+重涨同样 FAIL
    _regrow48 = [(0, 0), (7, 70), (8, 80), (9, 80), (10, 100),
                 (11, 0), (12, 90), (15, 90), (19, 90)]
    _f48 = _score34(
        _scn47,
        _fault_custom([(1700000000.0 + _t, _p)
                       for _t, _p in _regrow48]),
        _log_with(_marker_anchor(5, 1700000000.0)))
    check("unix-axis tail reset+regrowth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f48),
          str(_f48)[:300])
    # stall+baseline 两条腿在 offset 轴上都活：真停滞
    # dropped=0 靠基线+停滞成立，不只靠 dropped
    for _label48, _pairs48, _epoch48 in [
            ("unix seconds",
             [(1700000000.0 + _t, _p) for _t, _p in _base45],
             1700000000.0),
            ("microsecond unix",
             [((1700000000.0 + _t) * 1000000.0, _p)
              for _t, _p in _base45],
             1700000000.0),
            ("elapsed shifted +100",
             [(100.0 + _t, _p) for _t, _p in _base45],
             100.0)]:
        _f48 = _score34(_scn47, _fault_custom(_pairs48),
                        _log_with(_marker_anchor(0, _epoch48)))
        check(f"{_label48} axis stall+baseline proves fault",
              not any("fault occurrence" in x for x in _f48),
              str(_f48)[:300])
    # 基线定位相对化：offset 轴触发前已沉默同样无基线
    _silent48 = [(0, 0), (6, 60), (7, 60), (8, 60), (10, 60),
                 (12, 60), (19, 60)]
    _f48 = _score34(
        _scn47,
        _fault_custom([(1700000000.0 + _t, _p)
                       for _t, _p in _silent48]),
        _log_with(_marker_anchor(0, 1700000000.0)))
    check("unix-axis pre-trigger silence has no baseline",
          any("no publishing baseline" in x for x in _f48),
          str(_f48)[:300])
    # 对照不误杀：offset 轴 fault 结束后恢复增长成立
    _recover48 = [(0, 0), (7, 70), (8, 80), (9, 80), (10, 80),
                  (12, 80), (15, 120), (19, 120)]
    _f48 = _score34(
        _scn47,
        _fault_custom([(1700000000.0 + _t, _p)
                       for _t, _p in _recover48]),
        _log_with(_marker_anchor(0, 1700000000.0)))
    check("unix-axis post-fault recovery proves fault",
          not any("fault occurrence" in x for x in _f48),
          str(_f48)[:300])

    print("\n[49] ⑩ R18 负例：锚绑 fault epoch / 首帧滞后")
    # R17 相对化原点取样本集最早样本并宣称即 demo 起点，
    # 但 fault 计时起点是 flowsim 提交点，monitor 首帧
    # 滞后无界：首帧滞后 3s 时尾窗增长整段平移到触发
    # 前、dropped>0 判发生成立，elapsed 对照同数据判
    # FAIL（架构席亲跑，滞后 3/4/4.5/5/6s 全放行）。
    # marker 现带提交点墙钟锚 fault_start_unix_s/mono_s，
    # offset 轴按锚相对化；锚缺失/矛盾整条
    # INCONCLUSIVE，不退回首样本原点冒充。
    _epoch49 = 1700000000.0
    # 首帧滞后 3s/6s 尾窗增长（真时间 11s 增长）+ 真锚
    for _lag49, _pairs49 in [
            (3, [(3, 30), (7, 70), (8, 80), (9, 80),
                 (10, 80), (11, 120), (12, 120),
                 (15, 120), (19, 120)]),
            (6, [(6, 60), (7, 70), (8, 80), (9, 80),
                 (10, 80), (11, 120), (12, 120),
                 (15, 120), (19, 120)])]:
        _f49 = _score34(
            _scn47,
            _fault_custom([(_epoch49 + _t, _p)
                           for _t, _p in _pairs49]),
            _log_with(_marker_anchor(5, _epoch49)))
        check(f"first-frame lag {_lag49}s tail growth FAILs "
              "with fault epoch anchor",
              any("kept publishing" in x for x in _f49),
              str(_f49)[:300])
    # 滞后下真停滞 dropped=0 靠基线+停滞成立，不误杀
    for _lag49, _pairs49 in [
            (3, [(3, 30), (7, 70), (8, 80), (9, 80),
                 (10, 80), (12, 80), (15, 80), (19, 80)]),
            (6, [(6, 60), (7, 70), (8, 80), (9, 80),
                 (10, 80), (12, 80), (15, 80), (19, 80)])]:
        _f49 = _score34(
            _scn47,
            _fault_custom([(_epoch49 + _t, _p)
                           for _t, _p in _pairs49]),
            _log_with(_marker_anchor(0, _epoch49)))
        check(f"first-frame lag {_lag49}s true stall proves fault",
              not any("fault occurrence" in x for x in _f49),
              str(_f49)[:300])
    # 锚缺失：offset 轴旧 marker（无锚字段）不退回
    # 首样本原点——滞后形态与无滞后形态都 INCONCLUSIVE
    _f49 = _score34(
        _scn47,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(3, 30), (7, 70), (8, 80), (9, 80),
                        (10, 80), (11, 120), (12, 120),
                        (15, 120), (19, 120)]]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("offset axis without fault epoch anchor is "
          "INCONCLUSIVE (lagged)",
          any("fault epoch anchor" in x for x in _f49),
          str(_f49)[:300])
    _f49 = _score34(
        _scn47,
        _fault_custom([(_epoch49 + _t, _p)
                       for _t, _p in _base45]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("offset axis without fault epoch anchor is "
          "INCONCLUSIVE (no lag)",
          any("fault epoch anchor" in x for x in _f49),
          str(_f49)[:300])
    # 锚矛盾：锚远在全部样本之后，无候选能把样本落进
    # 运行域
    _f49 = _score34(
        _scn47,
        _fault_custom([(_epoch49 + _t, _p)
                       for _t, _p in _base45]),
        _log_with(_marker_anchor(5, _epoch49 + 1000.0)))
    check("fault epoch anchor contradicting sample axis is "
          "INCONCLUSIVE",
          any("fault epoch anchor" in x for x in _f49),
          str(_f49)[:300])
    # 锚异尺度：单调轴只配 unix 锚（mono 锚为 0）
    _f49 = _score34(
        _scn47,
        _fault_custom([(500000.0 + _t, _p)
                       for _t, _p in _grow48]),
        _log_with(_marker_anchor(5, _epoch49, mono_s=0.0)))
    check("monotonic axis with only unix anchor is "
          "INCONCLUSIVE",
          any("fault epoch anchor" in x for x in _f49),
          str(_f49)[:300])
    # 证据整批在锚前：锚与样本轴矛盾，不靠 dropped 假过
    _f49 = _score34(
        _scn47,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(-20, 0), (-13, 70), (-12, 80),
                        (-11, 80), (-10, 80), (-9, 120),
                        (-8, 120), (-5, 120), (-1, 120)]]),
        _log_with(_marker_anchor(5, _epoch49)))
    check("evidence entirely before fault epoch anchor is "
          "INCONCLUSIVE",
          any("entirely before the fault epoch anchor" in x
              for x in _f49),
          str(_f49)[:300])
    # 对照不误杀：锚前预启动帧 + 滞后真停滞照常成立
    _f49 = _score34(
        _scn47,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(-2, 0), (3, 30), (7, 70), (8, 80),
                        (9, 80), (10, 80), (12, 80),
                        (19, 80)]]),
        _log_with(_marker_anchor(0, _epoch49)))
    check("pre-anchor frame plus lagged stall proves fault",
          not any("fault occurrence" in x for x in _f49),
          str(_f49)[:300])
    # 单调轴滞后增长配 mono 锚同样 FAIL
    _f49 = _score34(
        _scn47,
        _fault_custom([(500000.0 + _t, _p) for _t, _p in
                       [(3, 30), (7, 70), (8, 80), (9, 80),
                        (10, 80), (11, 120), (12, 120),
                        (15, 120), (19, 120)]]),
        _log_with(_marker_anchor(5, _epoch49,
                                 mono_s=500000.0)))
    check("monotonic axis lagged tail growth FAILs with "
          "mono anchor",
          any("kept publishing" in x for x in _f49),
          str(_f49)[:300])
    # 小偏移轴锚匹配尺度同样按锚相对化（epoch 在
    # timestamp 0.5，首样本 3.5 即滞后 3s）
    _f49 = _score34(
        _scn47,
        _fault_custom([(0.5 + _t, _p) for _t, _p in
                       [(3, 30), (7, 70), (8, 80), (9, 80),
                        (10, 80), (11, 120), (12, 120),
                        (15, 120), (19, 120)]]),
        _log_with(_marker_anchor(5, 0.5)))
    check("small-shift axis lagged tail growth FAILs with "
          "anchor",
          any("kept publishing" in x for x in _f49),
          str(_f49)[:300])

    print("\n[50] ⑩ R19 负例：首帧尾窗内扫描 / 锚绑轴身份")
    # 首帧落在尾窗起点之后（永久 fault 触发 8s、尾窗
    # 起点 10s、首帧 11s/15s）：旧口径 _win_ok 要求
    # 尾窗起点前有样本，尾窗内增长整段不扫、dropped>0
    # 判发生成立（可靠性席亲跑，有限 fault 同逃）。
    # 尾窗段扫描独立判增长；平坦对照不误杀。
    for _lag50, _pairs50 in [
            (11, [(11, 110), (12, 130), (15, 170), (19, 190)]),
            (15, [(15, 150), (16, 170), (19, 190)])]:
        _f50 = _score34(
            _scn_fault,
            _fault_custom([(_epoch49 + _t, _p)
                           for _t, _p in _pairs50]),
            _log_with(_marker_anchor(5, _epoch49)))
        check(f"first frame lag {_lag50}s inside tail window "
              "growth FAILs despite dropped>0",
              any("kept publishing" in x for x in _f50),
              str(_f50)[:300])
    _f50 = _score34(
        _scn47,
        _fault_custom([(11, 110), (12, 125), (13, 125),
                       (15, 125)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("finite fault first frame inside tail growth FAILs",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])
    _f50 = _score34(
        _scn_fault,
        _fault_custom([(11, 110), (12, 130), (19, 190)]),
        _log_with(_marker_anchor(5, _epoch49)))
    check("elapsed axis first frame inside tail growth FAILs",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])
    # 对照：首帧尾窗内平坦 dropped>0 成立、dropped=0
    # 无基线 INCONCLUSIVE；滞后 9s（尾窗起点前有样本）
    # 增长照常 FAIL
    _f50 = _score34(
        _scn_fault,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(11, 110), (12, 110), (19, 110)]]),
        _log_with(_marker_anchor(5, _epoch49)))
    check("first frame inside tail flat proves via dropped",
          not any("fault occurrence" in x for x in _f50),
          str(_f50)[:300])
    _f50 = _score34(
        _scn_fault,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(11, 110), (12, 110), (19, 110)]]),
        _log_with(_marker_anchor(0, _epoch49)))
    check("first frame inside tail flat without dropped is "
          "INCONCLUSIVE",
          any("no publishing baseline" in x for x in _f50),
          str(_f50)[:300])
    _f50 = _score34(
        _scn_fault,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(9, 90), (11, 110), (12, 130),
                        (19, 190)]]),
        _log_with(_marker_anchor(5, _epoch49)))
    check("first frame lag 9s tail growth FAILs (control)",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])
    # 尾窗内重置+重涨同样段扫描 FAIL
    _f50 = _score34(
        _scn_fault,
        _fault_custom([(_epoch49 + _t, _p) for _t, _p in
                       [(11, 110), (12, 0), (13, 90),
                        (19, 90)]]),
        _log_with(_marker_anchor(5, _epoch49)))
    check("tail-window reset+regrowth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])
    # 锚绑轴身份：elapsed timestamp 轴（原点 0）+ 小
    # mono 锚（uptime 1/5/15s）旧口径误匹配整体平移，
    # 增长判发生成立、停滞反被误杀（架构席亲跑）。
    # 非 offset 轴锚晚于首样本不选锚，保持绝对域。
    for _mono50 in (1.0, 5.0, 15.0):
        _f50 = _score34(
            _scn47, _fault_custom(_grow48),
            _log_with(_marker_anchor(5, _epoch49,
                                     mono_s=_mono50)))
        check(f"elapsed axis growth with small mono anchor "
              f"{_mono50:.0f} FAILs",
              any("kept publishing" in x for x in _f50),
              str(_f50)[:300])
    for _mono50 in (5.0, 15.0):
        _f50 = _score34(
            _scn47, _fault_custom(_base45),
            _log_with(_marker_anchor(0, _epoch49,
                                     mono_s=_mono50)))
        check(f"elapsed axis stall with small mono anchor "
              f"{_mono50:.0f} proves fault",
              not any("fault occurrence" in x for x in _f50),
              str(_f50)[:300])
    # 对照：mono 小轴 epoch=5 首样本 8（锚在原点之前）
    # 照常相对化判增长
    _f50 = _score34(
        _scn47,
        _fault_custom([(5.0 + _t, _p) for _t, _p in
                       [(3, 30), (7, 70), (8, 80), (10, 80),
                        (11, 120), (12, 120), (19, 120)]]),
        _log_with(_marker_anchor(5, _epoch49, mono_s=5.0)))
    check("mono small axis epoch 5 first sample 8 growth FAILs",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])
    # t_demo 绝对域不参与锚匹配/集群平移：t_demo 停滞
    # + mono=15 + 无声明时长旧口径集群平移判损坏
    _td50 = _fault_custom(_base45)
    for _s50 in _td50:
        _s50["t_demo"] = _s50["timestamp"]
    _f50 = _score34(
        _scn47nodur, _td50,
        _log_with(_marker_anchor(0, _epoch49, mono_s=15.0)))
    check("t_demo stall with small mono anchor and no "
          "declared duration proves fault",
          not any("fault occurrence" in x for x in _f50),
          str(_f50)[:300])
    _td50 = _fault_custom(_grow48)
    for _s50 in _td50:
        _s50["t_demo"] = _s50["timestamp"]
    _f50 = _score34(
        _scn47nodur, _td50,
        _log_with(_marker_anchor(5, _epoch49, mono_s=15.0)))
    check("t_demo growth with small mono anchor FAILs",
          any("kept publishing" in x for x in _f50),
          str(_f50)[:300])

    print("\n[51] ⑩ R20 负例：增长判定脱离 _win_ok 覆盖/跨度门")
    # 短证据删增长：_a_cand 在尾窗起点前紧邻、增长跨进
    # 尾窗后平坦，证据跨度 <1s 时 _win_ok 不成立，端点
    # 增长与宽限段扫描整段不算，dropped>0 判发生成立；
    # 只多一个平坦样本即 FAIL——少一个样本结论变强
    # （架构席亲跑，有限/永久/unix 三轴同形态）。增长
    # 判定须整体独立于 span/coverage，_win_ok 只管停滞
    # 证明；确立写者豁免口径不变。
    for _label51, _scn51, _pairs51, _log51 in [
            ("finite", _scn47,
             [(9.99, 90), (10.4, 130), (10.6, 130)],
             _log_with(_marker.format(src="scenario", drop=5,
                                      df=0))),
            ("permanent", _scn_fault,
             [(9.99, 90), (10.4, 130), (10.6, 130)],
             _log_with(_marker.format(src="scenario", drop=5,
                                      df=0))),
            ("unix", _scn47,
             [(_epoch49 + _t, _p) for _t, _p in
              [(9.99, 90), (10.4, 130), (10.6, 130)]],
             _log_with(_marker_anchor(5, _epoch49)))]:
        _f51 = _score34(_scn51, _fault_custom(_pairs51), _log51)
        check(f"{_label51} short-evidence straddle growth FAILs "
              "despite dropped>0",
              any("kept publishing" in x for x in _f51),
              str(_f51)[:300])
    # 单尾样本 / _a_cand 在宽限内：同样短证据
    for _label51, _pairs51 in [
            ("single tail sample", [(9.99, 90), (10.4, 130)]),
            ("a_cand inside grace", [(9, 90), (10.4, 130)])]:
        _f51 = _score34(
            _scn_fault, _fault_custom(_pairs51),
            _log_with(_marker.format(src="scenario", drop=5,
                                     df=0)))
        check(f"{_label51} short-evidence growth FAILs",
              any("kept publishing" in x for x in _f51),
              str(_f51)[:300])
    # coverage 门同族：跨度够但尾样本未覆盖有限 fault
    # 窗口后段（dur 10s、coverage 须 b>=13s），增长照判
    _scn51long = dict(_scn_fault,
                      fault_injection="sensor/lidar:8000:10000")
    _f51 = _score34(
        _scn51long,
        _fault_custom([(9.99, 90), (11.5, 130)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("coverage-short evidence growth FAILs despite dropped>0",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])
    # 宽限重置重涨短证据：段扫描同样不依赖 _win_ok，
    # 证据恰止于尾窗起点也不删增长
    for _label51, _scn51, _pairs51 in [
            ("finite", _scn47,
             [(7, 70), (9, 0), (10, 90), (10.4, 90)]),
            ("permanent", _scn_fault,
             [(7, 70), (9, 0), (10, 90), (10.4, 90)]),
            ("ends at tail start", _scn_fault,
             [(7, 70), (9, 0), (10, 90)])]:
        _f51 = _score34(
            _scn51, _fault_custom(_pairs51),
            _log_with(_marker.format(src="scenario", drop=5,
                                     df=0)))
        check(f"{_label51} grace reset+regrowth short evidence "
              "FAILs",
              any("kept publishing" in x for x in _f51),
              str(_f51)[:300])
    # 尾窗下降样本已重涨短证据：下降值计入段增长
    _f51 = _score34(
        _scn_fault,
        _fault_custom([(9.99, 100), (10.4, 50), (10.6, 50)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("short-evidence tail decline already regrown FAILs",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])
    # 对照不误杀：短证据平坦 dropped>0 成立、普通宽限
    # 排空后平坦成立、重置停 0 成立、有限 fault 结束后
    # 恢复增长成立
    for _label51, _scn51, _pairs51 in [
            ("flat", _scn47,
             [(9.99, 90), (10.4, 90), (10.6, 90)]),
            ("grace drain", _scn_fault,
             [(7, 70), (8, 80), (9, 90), (10, 90),
              (10.4, 90)]),
            ("reset stalls at zero", _scn_fault,
             [(7, 70), (9, 0), (10, 0), (10.4, 0)]),
            ("post-fault recovery", _scn47,
             [(9.99, 90), (10.4, 90), (13.5, 130)])]:
        _f51 = _score34(
            _scn51, _fault_custom(_pairs51),
            _log_with(_marker.format(src="scenario", drop=5,
                                     df=0)))
        check(f"short-evidence {_label51} proves via dropped",
              not any("fault occurrence" in x for x in _f51),
              str(_f51)[:300])
    # 确立写者豁免短证据不变：宽限增长恰为合格量成立，
    # 超出 1 条判 FAIL（与长证据同结论）
    _est51 = [(0, 0), (5, 50), (6, 100), (7, 0), (7.5, 40),
              (8, 80)]
    _f51 = _score34(
        _scn_fault,
        _fault_custom(_est51 + [(9, 160), (10, 160),
                                (10.4, 160)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("established writer short evidence within cap proves",
          not any("fault occurrence" in x for x in _f51),
          str(_f51)[:300])
    _f51 = _score34(
        _scn_fault,
        _fault_custom(_est51 + [(9, 161), (10, 161),
                                (10.4, 161)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("established writer short evidence past cap FAILs",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])
    # 同族变体：宽限峰值后又下降（端点不增长）、确立后
    # 尾窗内再增长、极短 fault（0.2s）短证据，同样不靠
    # _win_ok 删增长
    _f51 = _score34(
        _scn_fault,
        _fault_custom([(7, 70), (9, 0), (9.5, 90), (10, 10),
                       (10.4, 10)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("grace peak then decline short evidence FAILs",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])
    _f51 = _score34(
        _scn_fault,
        _fault_custom(_est51 + [(9, 160), (10, 160),
                                (10.4, 170)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("established writer tail growth short evidence FAILs",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])
    _scn51tiny = dict(_scn_fault,
                      fault_injection="sensor/lidar:8000:200")
    _f51 = _score34(
        _scn51tiny,
        _fault_custom([(8.09, 80), (8.15, 90)]),
        _log_with(_marker.format(src="scenario", drop=5, df=0)))
    check("tiny fault short-evidence growth FAILs",
          any("kept publishing" in x for x in _f51),
          str(_f51)[:300])

    if _prev_pipe is None:
        _os.environ.pop("FLOW_PIPELINE", None)
    else:
        _os.environ["FLOW_PIPELINE"] = _prev_pipe

    print(f"\n{'='*52}")
    print(f"gate self-test: {_passed} passed, {_failed} failed")
    print(f"{'='*52}")
    if _failed:
        print("\n门禁自身失效 —— 它无法抓住已知故障，因此它的 PASS 不可信。")
    return _failed


def test_gate_self_test():
    """pytest 入口：门禁必须抓住全部 [1]~[25] 类已知故障，否则本测试 FAIL。

    这保证 CI 里的评估器门禁"先证伪自己再判别人"——评估器本身若退化到
    抓不住已知故障，评估器改动会被这里拦下，而不是等真撞车了才发现。
    """
    failures = run_all_checks()
    assert failures == 0, f"{failures} gate self-check(s) failed"


if __name__ == "__main__":
    sys.exit(1 if run_all_checks() else 0)
