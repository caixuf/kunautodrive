#!/usr/bin/env python3
"""build-deps-negative-gate — 构建依赖契约负例回归（⑰ 模块 R2/R3 必须改）。

## 为什么存在

R1 双席评审（架构 8.7 / 可靠性 8.5）指出：构建依赖的失败形态此前只靠
configure 日志自律，没有进仓库的回归。R2 复评（8.9 / 8.8）进一步指出
记录缺失 fail-open、记录只绑路径不绑内容、pin 不锁实际源、Lanelet2
主/插件不一致不拦。静默偏斜/静默降级这类问题修一次不算完，必须有
可执行检查钉住，否则下次改 CMake 候选链又会悄悄回来。

## 判据（每例独立假根目录，互不依赖执行顺序）

负例（configure 必须失败且报错含关键文案）：
1. 无候选：flowcoro 候选全空 → 报错列出试过的路径。
2. 显式写错：-DKUN_FLOWCORO_SOURCE_DIR 指向不存在目录 → 报错含变量名
   与清缓存修法。
3. 来源偏斜：主记录指向 X、插件选中同级 Y → 报 skew。
4. Lanelet2 显式 fetch 拿到不可用仓库（file:// 假仓库能克隆但缺锁定
   rev/完整树）→ FATAL 文案含「FLOWENGINE_FETCH_LANELET2=ON but no
   usable」，不许静默降级。
5. 记录缺失：FLOWENGINE_BUILD 指到无记录目录 → FATAL（fail-closed），
   报错指明 opt-out 变量。
6. 内容变更：记录 rev 与实际树 rev 不一致（同路径被 pull）→ FATAL。
7. Lanelet2 主 OFF 插件 ON → FATAL 报 enabled mismatch。
8. 双显式变量冲突：KUN_FLOWCORO_SOURCE_DIR 与 FLOWCORO_INCLUDE_DIR
   指向不同树 → FATAL 指明冲突与清法。
9. strict pin：KUN_STRICT_DEPS=ON 且实际 rev ≠ pinned → FATAL。

正例：
10. writer 侧：主 configure 用的 kun_dep_write_record 写出的记录内容
    正确（source/rev/dirty/pinned/enabled 逐键核对，迷你工程实跑）。
11. opt-out 放行：记录缺失 + KUN_ALLOW_UNVERIFIED_FLOWCORO=ON →
    WARNING 明示 UNVERIFIED 且不再报记录缺失 FATAL（后续假根缺文件
    的失败不算本例失败，只断言契约层行为）。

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
GIT = shutil.which("git")


def make_fake_flowcoro(path: Path, git_init: bool = False) -> str:
    """假 flowcoro 树；git_init 时建仓提交并返回 HEAD rev，否则返回 unknown。"""
    (path / "include" / "flowcoro").mkdir(parents=True)
    (path / "include" / "flowcoro" / "rt_executor.h").write_text("#pragma once\n")
    (path / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.16)\n")
    if not git_init:
        return "unknown"
    env_cmd = [GIT, "-C", str(path)]
    subprocess.run([GIT, "init", "-q", str(path)], check=True)
    subprocess.run([*env_cmd, "add", "-A"], check=True)
    subprocess.run([*env_cmd, "-c", "user.name=gate", "-c",
                    "user.email=gate@example.invalid",
                    "commit", "-qm", "fake flowcoro"], check=True)
    out = subprocess.run([*env_cmd, "rev-parse", "HEAD"],
                         capture_output=True, text=True, check=True)
    return out.stdout.strip()


def make_fake_root(base: Path) -> Path:
    """最小假根：只复制插件 configure 在依赖校验前会读到的文件。"""
    root = base / "fakeroot"
    (root / "modules" / "adas_nodes").mkdir(parents=True)
    (root / "cmake").mkdir(parents=True)
    shutil.copy(ROOT / "modules/adas_nodes/CMakeLists.txt",
                root / "modules/adas_nodes/CMakeLists.txt")
    for name in ("KunDepContract.cmake", "Lanelet2Standalone.cmake",
                 "JoltPhysics.cmake"):
        shutil.copy(ROOT / "cmake" / name, root / "cmake" / name)
    return root


def write_record(path: Path, source: str, rev: str = "unknown",
                 dirty: str = "unknown", pinned: str = "0" * 40,
                 enabled: str | None = None) -> None:
    lines = [f"source={source}", f"rev={rev}", f"dirty={dirty}",
             f"pinned={pinned}", "origin=gate", "strict=0"]
    if enabled is not None:
        lines.append(f"enabled={enabled}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")


def run_configure(root: Path, build_dir: Path, *extra: str) -> tuple[int, str]:
    cmd = [CMAKE, "-S", str(root / "modules/adas_nodes"),
           "-B", str(build_dir), *extra]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    return proc.returncode, proc.stdout + proc.stderr


def check_fail(name: str, rc: int, out: str, needles: list[str]) -> bool:
    ok = rc != 0 and all(n in out for n in needles)
    print(f"{'PASS' if ok else 'FAIL'} {name}: rc={rc}"
          + ("" if ok else f" needles={needles}\n--- output tail ---\n"
             + "\n".join(out.splitlines()[-25:])))
    return ok


def check_contains(name: str, rc: int, out: str, needles: list[str],
                   absent: list[str] | None = None) -> bool:
    ok = all(n in out for n in needles) and not any(
        a in out for a in (absent or []))
    print(f"{'PASS' if ok else 'FAIL'} {name}: rc={rc}"
          + ("" if ok else f" needles={needles} absent={absent}\n"
             "--- output tail ---\n" + "\n".join(out.splitlines()[-25:])))
    return ok


def fresh_case(base: Path, name: str) -> tuple[Path, Path]:
    """每例独立目录：<base>/<name>/fakeroot，同级 flowcoro 在 <base>/<name>/。"""
    case = base / name
    case.mkdir(parents=True)
    return case, make_fake_root(case)


def main() -> int:
    if not CMAKE:
        print("FAIL cmake not found on PATH")
        return 1
    if not GIT:
        print("FAIL git not found on PATH (gate builds fake git repos)")
        return 1
    results: list[bool] = []
    with tempfile.TemporaryDirectory(prefix="kun-build-deps-neg-") as td:
        base = Path(td)

        # 1. 无候选
        case, root = fresh_case(base, "c01")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/nonexistent-build")
        results.append(check_fail("no-candidate", rc, out, [
            "flowcoro headers not found", "flowcoro-main",
            "_deps/flowcoro-src"]))

        # 2. 显式写错
        case, root = fresh_case(base, "c02")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/nonexistent-build",
            "-DKUN_FLOWCORO_SOURCE_DIR=/nonexistent/flowcoro")
        results.append(check_fail("explicit-wrong", rc, out, [
            "KUN_FLOWCORO_SOURCE_DIR", "CMakeCache"]))

        # 3. 来源偏斜：主记录 X，插件自动候选选中同级 Y
        case, root = fresh_case(base, "c03")
        fake_x = case / "flowcoro-x"
        fake_y = case / "flowcoro"  # FLOW_ROOT/../flowcoro
        make_fake_flowcoro(fake_x)
        make_fake_flowcoro(fake_y)
        write_record(case / "main-build/kun_flowcoro_source.txt", str(fake_x))
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("source-skew", rc, out, [
            "flowcoro source skew", str(fake_x), str(fake_y)]))

        # 4. Lanelet2 显式 fetch：file:// 假仓库能克隆但缺锁定 rev/完整树
        case, root = fresh_case(base, "c04")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        write_record(case / "main-build/kun_flowcoro_source.txt", str(sibling))
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     str(case / "lanelet2-main"), enabled="1")
        fake_repo = case / "fake-lanelet2.git-src"
        fake_repo.mkdir()
        (fake_repo / "README.md").write_text("not lanelet2\n")
        subprocess.run([GIT, "init", "-q", str(fake_repo)], check=True)
        subprocess.run([GIT, "-C", str(fake_repo), "add", "-A"], check=True)
        subprocess.run([GIT, "-C", str(fake_repo), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "fake"], check=True)
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DFLOWENGINE_FETCH_LANELET2=ON",
            f"-DKUN_LANELET2_GIT_REPOSITORY=file://{fake_repo}")
        results.append(check_fail("lanelet-fetch-unusable-repo", rc, out, [
            "FLOWENGINE_FETCH_LANELET2=ON but no usable"]))

        # 5. 记录缺失 fail-closed（FLOWENGINE_BUILD 指错/老主构建）
        case, root = fresh_case(base, "c05")
        make_fake_flowcoro(case / "flowcoro")
        (case / "main-build").mkdir()
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-missing-fatal", rc, out, [
            "flowcoro consistency cannot be verified",
            "KUN_ALLOW_UNVERIFIED_FLOWCORO"]))

        # 6. 内容变更：记录 rev 与实际树 rev 不一致
        case, root = fresh_case(base, "c06")
        sibling = case / "flowcoro"
        actual_rev = make_fake_flowcoro(sibling, git_init=True)
        write_record(case / "main-build/kun_flowcoro_source.txt",
                     str(sibling), rev="1" * 40, dirty="0")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("content-changed-rev", rc, out, [
            "content changed since the main build", actual_rev]))

        # 7. Lanelet2 主 OFF 插件 ON
        case, root = fresh_case(base, "c07")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        write_record(case / "main-build/kun_flowcoro_source.txt", str(sibling))
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DFLOWENGINE_FETCH_LANELET2=ON")
        results.append(check_fail("lanelet-enabled-mismatch", rc, out, [
            "Lanelet2 enabled mismatch", "DISABLED"]))

        # 8. 双显式变量冲突
        case, root = fresh_case(base, "c08")
        fake_x = case / "flowcoro-x"
        fake_y = case / "flowcoro-y"
        make_fake_flowcoro(fake_x)
        make_fake_flowcoro(fake_y)
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            f"-DKUN_FLOWCORO_SOURCE_DIR={fake_x}",
            f"-DFLOWCORO_INCLUDE_DIR={fake_y}/include")
        results.append(check_fail("dual-explicit-conflict", rc, out, [
            "Conflicting explicit flowcoro overrides",
            "KUN_FLOWCORO_SOURCE_DIR", "FLOWCORO_INCLUDE_DIR"]))

        # 9. strict pin：实际 rev ≠ pinned
        case, root = fresh_case(base, "c09")
        sibling = case / "flowcoro"
        actual_rev = make_fake_flowcoro(sibling, git_init=True)
        write_record(case / "main-build/kun_flowcoro_source.txt",
                     str(sibling), rev=actual_rev, dirty="0")
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_STRICT_DEPS=ON")
        results.append(check_fail("strict-pin-mismatch", rc, out, [
            "KUN_STRICT_DEPS=ON", "pinned"]))

        # 10. writer 正例：主 configure 用的写记录函数逐键核对
        case, root = fresh_case(base, "c10")
        mini = case / "mini"
        mini.mkdir()
        record = case / "written/kun_flowcoro_source.txt"
        record.parent.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_writer_gate NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n"
            f"kun_dep_write_record(\"{record}\" \"/some/flowcoro\" "
            "\"abc123\" \"1\" \"def456\" \"gate-origin\" \"1\")\n")
        proc = subprocess.run(
            [CMAKE, "-S", str(mini), "-B", str(case / "mini-build")],
            capture_output=True, text=True, timeout=120)
        content = record.read_text() if record.exists() else ""
        expected = ["source=/some/flowcoro", "rev=abc123", "dirty=1",
                    "pinned=def456", "origin=gate-origin", "strict=0",
                    "enabled=1"]
        ok = proc.returncode == 0 and all(e in content for e in expected)
        print(f"{'PASS' if ok else 'FAIL'} writer-record-content: "
              f"rc={proc.returncode}"
              + ("" if ok else f"\n--- record ---\n{content}\n"
                 f"--- output ---\n{proc.stdout}{proc.stderr}"))
        results.append(ok)

        # 11. opt-out 放行：WARNING 明示 UNVERIFIED，不再报记录缺失 FATAL
        case, root = fresh_case(base, "c11")
        make_fake_flowcoro(case / "flowcoro")
        (case / "main-build").mkdir()
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_ALLOW_UNVERIFIED_FLOWCORO=ON")
        results.append(check_contains("opt-out-unverified", rc, out, [
            "UNVERIFIED", "KUN_ALLOW_UNVERIFIED_FLOWCORO=ON"],
            absent=["consistency cannot be verified"]))

    print(f"build-deps negative gate: {sum(results)}/{len(results)} passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
