#!/usr/bin/env python3
"""determinism_gate.py — 方向五：同 seed 启动期确定性门禁。

背景：`demo.sh` 的**涌现指标**仍受墙钟节拍与线程调度影响（见
docs/FAILURE_MODES.md §6），不能拿整条轨迹做同 seed 相等断言。但 RNG 隔离后，
**启动期的 seed 派生结果**必须完全可复现：实体 id/类型/位置/朝向/路口转向意图/
横向目标。flowsim 把这些量的 FNV-1a 指纹随 scene/frame 发出，本 gate 用两次
独立启动验证：

  1. 同 scenario + 同 seed → `metrics.scene.init_fingerprint` 完全相同；
  2. 改 random_seed → 指纹必须变化（证明不是恒真摆设）；
  3. `traffic_density` 静态结论（spawned/route_segs）也必须一致。

它不启动 3D/前端，只用 flow_launcher + monitor 的拓扑快照，单次 ~3s。

Usage:
  python3 ci/gates/determinism_gate.py [--scenario scenarios/dense_npc.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LAUNCHER = ROOT / "build" / "bin" / "flow_launcher"
# full-trajectory 用 tick 预算冻结仿真：180 tick × 16.666ms = 3s 仿真时间，
# 采样数与墙钟无关（此前 --duration 墙钟截断导致 97≠98 类抖动）。
LOCKSTEP_TICKS = 180


def _patch_pipeline(work: Path, scenario: Path, name: str) -> tuple[Path, Path]:
    cfg = json.loads((ROOT / "config" / "pipeline.json").read_text(encoding="utf-8"))
    topology = work / f"topology_{name}.json"
    for proc in cfg.get("processes") or []:
        if proc.get("name") == "flowsim":
            params = json.loads(proc.get("params") or "{}")
            params["scenario_file"] = str(scenario)
            proc["params"] = json.dumps(params)
        if proc.get("name") == "monitor":
            # 拓扑文件隔离到本次运行的临时目录：此前写死
            # /tmp/flow_topology.json，同机并行 pipeline 会互相污染
            # （实测指纹/spawned 被另一条线覆盖，gate 误判）。
            params = json.loads(proc.get("params") or "{}")
            params["state_file"] = str(topology)
            proc["params"] = json.dumps(params)
    out = work / f"pipeline_{name}.json"
    out.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    return out, topology


def _run(pipeline: Path, topology: Path, log_dir: Path, duration: int,
         full_trajectory: bool = False, seed: int = 42) -> dict:
    topology.unlink(missing_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["FLOW_LOG_DIR"] = str(log_dir)
    env["FLOWENGINE_STATE_FILE"] = str(topology)
    cmd = [str(LAUNCHER), str(pipeline), "--duration", str(duration)]
    if full_trajectory:
        cmd.extend(["--clock-mode", "lock-step", "--step-us", "16666",
                    "--seed", str(seed),
                    "--lockstep-ticks", str(LOCKSTEP_TICKS)])
    result = subprocess.run(
        cmd,
        cwd=ROOT, env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=240,
    )
    if result.returncode != 0:
        raise SystemExit(
            f"determinism gate: launcher exited rc={result.returncode} "
            f"(lock-step barrier failure is explicit, not a pass)\n"
            f"{result.stdout[-800:]}\n{result.stderr[-800:]}"
        )
    if not topology.is_file():
        raise SystemExit(
            f"determinism gate: no topology snapshot (rc={result.returncode})\n"
            f"{result.stdout[-800:]}\n{result.stderr[-800:]}"
        )
    return json.loads(topology.read_text(encoding="utf-8"))


def _scene(doc: dict) -> dict:
    return ((doc.get("metrics") or {}).get("scene") or {})


def _fingerprint(doc: dict) -> str:
    return str(_scene(doc).get("init_fingerprint") or "")


def _trajectory(doc: dict) -> list[tuple]:
    """Ego trajectory from monitor's ring buffer, rounded to 1e-4.

    `t` is wall-clock in the topology snapshot, so it differs between runs even
    when the simulation is deterministic; compare the physical state instead.
    """
    out = []
    for sample in doc.get("samples") or []:
        if not isinstance(sample, dict):
            continue
        out.append(tuple(round(float(sample.get(k, 0.0) or 0.0), 4)
                         for k in ("x", "y", "heading", "speed")))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--scenario",
                    default=str(ROOT / "scenarios" / "dense_route_traffic.json"))
    ap.add_argument("--duration", type=int, default=3)
    ap.add_argument("--full-trajectory", action="store_true",
                    help="Run in lock-step virtual-clock mode and verify closed-loop trajectory determinism")
    args = ap.parse_args()

    if not LAUNCHER.is_file():
        raise SystemExit(f"missing {LAUNCHER} — build first (bash build.sh release)")

    scenario_src = Path(args.scenario)
    base = json.loads(scenario_src.read_text(encoding="utf-8"))
    errors: list[str] = []

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        sc_a = work / "same_a.json"
        sc_b = work / "same_b.json"
        sc_seed = work / "diff_seed.json"
        shutil.copyfile(scenario_src, sc_a)
        shutil.copyfile(scenario_src, sc_b)
        seed_sc = json.loads(json.dumps(base))
        seed_sc["random_seed"] = int(base.get("random_seed", 42)) + 1
        sc_seed.write_text(json.dumps(seed_sc, indent=2) + "\n", encoding="utf-8")

        pipe_a, topo_a = _patch_pipeline(work, sc_a, "a")
        pipe_b, topo_b = _patch_pipeline(work, sc_b, "b")
        pipe_seed, topo_seed = _patch_pipeline(work, sc_seed, "seed")

        base_seed = int(base.get("random_seed", 42))
        # full-trajectory: duration 只是墙钟安全上限，仿真在 tick 预算
        # 处冻结；预算没跑满（参与方缺席停滞）采样数必然对不上/不足。
        duration = max(args.duration, 30) if args.full_trajectory else args.duration
        first = _run(pipe_a, topo_a, work / "logs_a", duration, args.full_trajectory, base_seed)
        second = _run(pipe_b, topo_b, work / "logs_b", duration, args.full_trajectory, base_seed)
        diff_seed = _run(pipe_seed, topo_seed, work / "logs_seed", duration, args.full_trajectory, base_seed + 1)
        print(f"determinism numbers: fp1={_fingerprint(first)} "
              f"fp2={_fingerprint(second)} fp_seed={_fingerprint(diff_seed)} "
              f"samples1={len(_trajectory(first))} "
              f"samples2={len(_trajectory(second))} "
              f"spawned={(_scene(first).get('traffic_density') or {}).get('spawned')}")

        fp1, fp2, fp3 = _fingerprint(first), _fingerprint(second), _fingerprint(diff_seed)
        if not fp1:
            errors.append(
                "scene.init_fingerprint 缺失 —— flowsim 未发布指纹，"
                "或 monitor 未透传（确定性检查无法判定）"
            )
        if fp1 and fp1 != fp2:
            errors.append(
                f"same seed/scenario produced different init fingerprints: {fp1} != {fp2}"
            )
        if fp1 and fp3 == fp1:
            errors.append(
                "changing random_seed did NOT change init fingerprint — "
                "指纹恒真，不是真正的 seed 派生量"
            )

        td1 = _scene(first).get("traffic_density")
        td2 = _scene(second).get("traffic_density")
        if td1 != td2:
            errors.append(f"traffic_density init result not deterministic: {td1} != {td2}")

        if args.full_trajectory:
            traj1 = _trajectory(first)
            traj2 = _trajectory(second)
            if len(traj1) < 2:
                errors.append(
                    f"full-trajectory: only {len(traj1)} ego samples "
                    "(monitor samples missing)")
            elif len(traj1) != len(traj2):
                errors.append(
                    f"full-trajectory: sample count differs: "
                    f"{len(traj1)} != {len(traj2)}")
            else:
                # Lock-step uses wall-clock scheduling between barrier rounds;
                # allow a small tolerance (5cm / 0.02rad / 0.2m/s) while still
                # catching real trajectory divergence.
                tol = (0.05, 0.05, 0.02, 0.20)
                first_bad = None
                for i, (a, b) in enumerate(zip(traj1, traj2)):
                    dx = abs(a[0] - b[0])
                    dy = abs(a[1] - b[1])
                    dh = abs(a[2] - b[2])
                    dh = min(dh, abs(2.0 * math.pi - dh))
                    dv = abs(a[3] - b[3])
                    if dx > tol[0] or dy > tol[1] or dh > tol[2] or dv > tol[3]:
                        first_bad = i
                        break
                if first_bad is not None:
                    errors.append(
                        "full-trajectory: same seed produced different ego "
                        f"trajectory at sample {first_bad}: "
                        f"{traj1[first_bad]} != {traj2[first_bad]}")
        # 指纹只覆盖 seed 派生值；全零 spawn 时它仍会"同 seed 相同、改 seed 不同"。
        # 必须额外断言 spawn 路径真的产出了 NPC，否则门禁对 spawn 回归失明。
        try:
            spawned = int((td1 or {}).get("spawned", 0) or 0)
        except (TypeError, ValueError):
            spawned = 0
        if spawned < 1:
            errors.append(
                f"traffic_density spawned={spawned} — determinism gate cannot verify "
                f"seed-derived spawn if the spawn path produced nothing"
            )
        entities = _scene(first).get("entities") or []
        if len(entities) < 2:
            errors.append(
                f"scene.entities has {len(entities)} entity(ies) — expected ego + spawned NPCs"
            )

    if errors:
        for e in errors:
            print(f"::error::{e}")
        print(f"determinism-gate FAILED ({len(errors)} issue(s)).")
        return 1
    print("✓ determinism gate OK (same seed → same init fingerprint; different seed → different)")
    return 0


if __name__ == "__main__":
    sys.exit(main())