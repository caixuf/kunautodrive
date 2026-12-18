#!/usr/bin/env python3
"""build-deps-negative-gate — 构建依赖契约负例回归（⑰ 模块 R2 必须改）。

## 为什么存在

R1 双席评审（架构 8.7 / 可靠性 8.5）指出：构建依赖的失败形态此前只靠
configure 日志自律，没有进仓库的回归。静默偏斜/静默降级这类问题修一次
不算完，必须有可执行检查钉住，否则下次改 CMake 候选链又会悄悄回来。

## 判据（全部在临时假根目录里跑插件子项目 configure，不碰真实构建）

1. 无候选：flowcoro 四处候选全空 → configure 必须失败，且报错列出试过
   的路径（含 flowcoro-main 与 _deps/flowcoro-src）。
2. 显式写错：-DKUN_FLOWCORO_SOURCE_DIR 指向不存在目录 → 必须失败，报错
   含变量名与清缓存修法（CMakeCache）。
3. 来源偏斜：主构建记录（kun_flowcoro_source.txt）指向 X、插件自动候选
   选中同级 Y → 必须失败并报 skew（主/插件编不同 flowcoro = ABI 风险）。
4. Lanelet2 显式 fetch 失败：FLOWENGINE_FETCH_LANELET2=ON 且仓库不可达
   → 必须失败，不许静默降级成「真 ID 关闭」。

用法：python3 ci/gates/build_deps_negative_check.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CMAKE = shutil.which("cmake")


def make_fake_flowcoro(path: Path) -> None:
    (path / "include" / "flowcoro").mkdir(parents=True)
    (path / "include" / "flowcoro" / "rt_executor.h").write_text("#pragma once\n")
    (path / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.16)\n")


def make_fake_root(base: Path) -> Path:
    """最小假根：只复制插件 configure 在 flowcoro 校验前会读到的文件。"""
    root = base / "fakeroot"
    (root / "modules" / "adas_nodes").mkdir(parents=True)
    (root / "cmake").mkdir(parents=True)
    shutil.copy(ROOT / "modules/adas_nodes/CMakeLists.txt",
                root / "modules/adas_nodes/CMakeLists.txt")
    for name in ("Lanelet2Standalone.cmake", "JoltPhysics.cmake"):
        shutil.copy(ROOT / "cmake" / name, root / "cmake" / name)
    return root


def run_configure(root: Path, build_dir: Path, *extra: str) -> tuple[int, str]:
    cmd = [CMAKE, "-S", str(root / "modules/adas_nodes"),
           "-B", str(build_dir), *extra]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    return proc.returncode, proc.stdout + proc.stderr


def check(name: str, rc: int, out: str, needles: list[str]) -> bool:
    ok = rc != 0 and all(n in out for n in needles)
    print(f"{'PASS' if ok else 'FAIL'} {name}: rc={rc}"
          + ("" if ok else f" needles={needles}\n--- output tail ---\n"
             + "\n".join(out.splitlines()[-25:])))
    return ok


def main() -> int:
    if not CMAKE:
        print("FAIL cmake not found on PATH")
        return 1
    results: list[bool] = []
    with tempfile.TemporaryDirectory(prefix="kun-build-deps-neg-") as td:
        base = Path(td)
        root = make_fake_root(base)

        # 1. 无候选
        rc, out = run_configure(
            root, base / "b1",
            f"-DFLOWENGINE_BUILD={base}/nonexistent-build")
        results.append(check("no-candidate", rc, out, [
            "flowcoro headers not found", "flowcoro-main",
            "_deps/flowcoro-src"]))

        # 2. 显式写错
        rc, out = run_configure(
            root, base / "b2",
            f"-DFLOWENGINE_BUILD={base}/nonexistent-build",
            "-DKUN_FLOWCORO_SOURCE_DIR=/nonexistent/flowcoro")
        results.append(check("explicit-wrong", rc, out, [
            "KUN_FLOWCORO_SOURCE_DIR", "CMakeCache"]))

        # 3. 来源偏斜：主构建记录 X，插件自动候选选中同级 Y
        fake_x = base / "flowcoro-x"
        fake_y = base / "flowcoro"  # FLOW_ROOT/../flowcoro
        make_fake_flowcoro(fake_x)
        make_fake_flowcoro(fake_y)
        main_build = base / "main-build"
        main_build.mkdir()
        (main_build / "kun_flowcoro_source.txt").write_text(f"{fake_x}\n")
        rc, out = run_configure(
            root, base / "b3", f"-DFLOWENGINE_BUILD={main_build}")
        results.append(check("source-skew", rc, out, [
            "flowcoro source skew", str(fake_x), str(fake_y)]))

        # 4. Lanelet2 显式 fetch 失败不许静默降级
        rc, out = run_configure(
            root, base / "b4",
            f"-DFLOWENGINE_BUILD={base}/nonexistent-build",
            "-DFLOWENGINE_FETCH_LANELET2=ON",
            "-DKUN_LANELET2_GIT_REPOSITORY=file:///nonexistent/lanelet2.git")
        results.append(check("lanelet-fetch-explicit-fail", rc, out, [
            "anelet2"]))

    print(f"build-deps negative gate: {sum(results)}/{len(results)} passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
