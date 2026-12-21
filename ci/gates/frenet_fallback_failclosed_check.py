#!/usr/bin/env python3
"""frenet-fallback-failclosed-gate — planning_node 静默 fallback 回归门禁。

2026-12-21 park_to_park_city 蠕行事故：fresh worktree 未构建主项目
frenet_bridge/frenet_planner 时，modules configure 只打 STATUS 就把
planning_node 建成无 HAVE_FRENET 的 fallback 版，ego 全程 0.5m/s
蠕行，误判为控制/规划代码回归。修复口径与 L3-P0③ 一致：Eigen 在场
但 frenet 库缺失必须 configure 期 FATAL；唯一放行口是显式
FLOWENGINE_ALLOW_NO_EIGEN=ON。

本 gate 真跑 cmake/FrenetFallbackGate.cmake 的决策函数四种组合，
并静态断言 modules CMake 与 demo.sh 都接上了 fail-closed（防接线
被删后函数还在、门禁假绿）。
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GATE_CMAKE = ROOT / "cmake" / "FrenetFallbackGate.cmake"


def run_case(bridge, planner, eigen, allow):
    with tempfile.TemporaryDirectory() as td:
        script = Path(td) / "case.cmake"
        script.write_text(
            f'include("{GATE_CMAKE.as_posix()}")\n'
            f'kun_planning_frenet_gate("{bridge}" "{planner}" "{eigen}" '
            f'"{allow}" HAVE_FRENET_OUT)\n'
            'message(STATUS "HAVE_FRENET_OUT=${HAVE_FRENET_OUT}")\n',
            encoding="utf-8",
        )
        r = subprocess.run(
            ["cmake", "-P", str(script)],
            capture_output=True, text=True, timeout=60,
        )
        return r.returncode, r.stdout + r.stderr


def main() -> int:
    failures = []

    rc, out = run_case("/b/libfrenet_bridge.a", "/b/libfrenet_planner.a",
                       "/usr/include/eigen3", "OFF")
    if rc != 0 or "HAVE_FRENET_OUT=ON" not in out:
        failures.append(f"all-present must pass ON: rc={rc} out={out[-300:]}")

    rc, out = run_case("FRENET_BRIDGE-NOTFOUND", "FRENET_PLANNER-NOTFOUND",
                       "/usr/include/eigen3", "OFF")
    if rc == 0 or "refusing to build the silent fallback" not in out:
        failures.append(
            f"missing frenet libs must FATAL: rc={rc} out={out[-300:]}")

    rc, out = run_case("/b/libfrenet_bridge.a", "FRENET_PLANNER-NOTFOUND",
                       "/usr/include/eigen3", "OFF")
    if rc == 0:
        failures.append(f"one lib missing must FATAL: rc={rc} out={out[-300:]}")

    rc, out = run_case("FRENET_BRIDGE-NOTFOUND", "FRENET_PLANNER-NOTFOUND",
                       "", "ON")
    if rc != 0 or "HAVE_FRENET_OUT=OFF" not in out:
        failures.append(
            f"explicit ALLOW_NO_EIGEN must pass OFF: rc={rc} out={out[-300:]}")

    modules = (ROOT / "modules/adas_nodes/CMakeLists.txt").read_text(
        encoding="utf-8")
    if "kun_planning_frenet_gate" not in modules:
        failures.append("modules/adas_nodes/CMakeLists.txt not wired to gate")
    if "planning_node: building in fallback mode" in modules:
        failures.append("modules CMake still has silent STATUS fallback")

    demo = (ROOT / "scripts/demo.sh").read_text(encoding="utf-8")
    if "planning_node: building in fallback mode" in demo and \
            "exit 1" not in demo.split(
                "planning_node: building in fallback mode", 1)[1][:1200]:
        failures.append("demo.sh fallback branch must exit nonzero")

    if failures:
        for f in failures:
            print(f"FAIL: {f}")
        return 1
    print("frenet fallback fail-closed gate: all cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
