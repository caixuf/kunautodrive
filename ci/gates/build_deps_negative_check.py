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
12. dirty→dirty 只改头文件：记录在 dirty=1 状态落盘，之后再改头文件
    （dirty 布尔不变）→ content 哈希对不上 FATAL。R3 双席亲手绕过
    路径之一，R4 内容绑定后必须被拒。
13. ignored 新增头文件：新增被 .gitignore 忽略的头文件（porcelain
    看不见、dirty 仍 0）→ 编译输入清单哈希变化 FATAL。另一条亲手
    绕过路径。
14. legacy 记录：R2 单行纯路径记录 → FATAL 明示 legacy。
15. Lanelet2 主 ON 插件无源码 → FATAL 报 enabled mismatch。
16. Lanelet2 source skew：主记录指向 X、插件显式指向完整树 Y →
    FATAL 报 skew。
17. strict+dirty：记录与实际一致但树 dirty，strict → FATAL。
18. opt-out 遇 skew：记录可用且来源偏斜时 opt-out 不放行，仍 FATAL。
20. 静态门禁：全部 workflow/build.sh/deploy.sh 不许出现未校验放行口
    （新旧名都禁）；每个 workflow 里每条 cmake configure 命令块
    （续行合并后判定）必须带 -DKUN_STRICT_DEPS=ON 且不许后置 =OFF
    覆盖；build.sh 转发 strict，deploy.sh 发布路径默认 strict。
21. ignored 新增 .inl：R4 清单扩展名漏网形态（亲跑 rc=0），补清单后拦。
22. ignored 新增 builders/gen.h：R4 排除正则 ^build[^/]*/ 过宽把源码
    目录整棵排除（亲跑 rc=0），收窄到 build//build-*/build_*/ 后拦。
23. assume-unchanged 隐藏改头文件：porcelain 装瞎，隐藏标志+清单拦。
24. schema=2 记录：未来格式不许按 v1 硬解，FATAL 明示不可用。
25. 重复键记录：last-wins 不许，FATAL。
26. enabled=2 记录：值域外不许把 mismatch 两分支都绕过，FATAL。
27. opt-out 遇 content 变更：放行口只盖无记录，已证内容变更仍 FATAL。

正例：
10. writer 侧：主 configure 用的 kun_dep_write_record 写出的记录内容
    正确（schema/source/rev/dirty/content/pinned/enabled 逐键核对，
    迷你工程实跑）。
11. opt-out 放行：记录缺失 + KUN_ALLOW_UNVERIFIED_DEPS=ON →
    WARNING 明示 UNVERIFIED 且不再报记录缺失 FATAL；断言 rc≠0
    （假根后续缺文件必然失败，契约层放行不等于 configure 成功，
    rc 必须明说不许含糊）。

用法：python3 ci/gates/build_deps_negative_check.py
"""

from __future__ import annotations

import re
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
                 enabled: str | None = None,
                 content: str = "0" * 64) -> None:
    """手写 schema=1 记录（content 默认占位，仅用于对账在 content 之前
    就失败的用例；需要 content 真匹配的用例走 write_record_via_cmake）。"""
    lines = ["schema=1", f"source={source}", f"rev={rev}",
             f"dirty={dirty}", f"content={content}",
             f"pinned={pinned}", "origin=gate", "strict=0"]
    if enabled is not None:
        lines.append(f"enabled={enabled}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")


def write_record_via_cmake(case: Path, root: Path, record: Path,
                           source: Path,
                           enabled: str | None = None) -> None:
    """用契约函数本身落盘记录（git_state+content 哈希+write_record），
    模拟主 configure 的真实记录，content 与当前树真匹配。"""
    mini = case / f"mini-{record.parent.name}-{record.stem}"
    mini.mkdir(parents=True, exist_ok=True)
    record.parent.mkdir(parents=True, exist_ok=True)
    enabled_arg = f' "{enabled}"' if enabled is not None else ""
    (mini / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.16)\n"
        "project(kun_record_gate NONE)\n"
        f"include({root}/cmake/KunDepContract.cmake)\n"
        f'kun_dep_git_state("{source}" _rev _dirty _content)\n'
        f'kun_dep_write_record("{record}" "{source}" "${{_rev}}" '
        f'"${{_dirty}}" "${{_content}}" "{"0" * 40}" "gate"{enabled_arg})\n')
    proc = subprocess.run(
        [CMAKE, "-S", str(mini), "-B", str(mini) + "-build"],
        capture_output=True, text=True, timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(f"record writer mini failed: {proc.stdout}"
                           f"{proc.stderr}")


def make_fake_lanelet2(path: Path) -> None:
    """完整假 Lanelet2 树：必需文件清单从 Lanelet2Standalone.cmake 解析，
    清单扩了 gate 自动跟随，不靠两边手抄对齐。"""
    text = (ROOT / "cmake/Lanelet2Standalone.cmake").read_text()
    block = text.split("_KUN_LL2_REQUIRED_FILES", 1)[1].split(")", 1)[0]
    files = [ln.strip() for ln in block.splitlines()
             if ln.strip().startswith("lanelet2_")]
    assert files, "no required files parsed"
    for rel in files:
        f = path / rel
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text("// fake lanelet2\n")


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
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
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
            "KUN_ALLOW_UNVERIFIED_DEPS"]))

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
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0", content="none")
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
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0", content="none")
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
            "\"abc123\" \"1\" \"cafe0123\" \"def456\" "
            "\"gate-origin\" \"1\")\n")
        proc = subprocess.run(
            [CMAKE, "-S", str(mini), "-B", str(case / "mini-build")],
            capture_output=True, text=True, timeout=120)
        content = record.read_text() if record.exists() else ""
        expected = ["schema=1", "source=/some/flowcoro", "rev=abc123",
                    "dirty=1", "content=cafe0123", "pinned=def456",
                    "origin=gate-origin", "strict=0", "enabled=1"]
        ok = proc.returncode == 0 and all(e in content for e in expected)
        print(f"{'PASS' if ok else 'FAIL'} writer-record-content: "
              f"rc={proc.returncode}"
              + ("" if ok else f"\n--- record ---\n{content}\n"
                 f"--- output ---\n{proc.stdout}{proc.stderr}"))
        results.append(ok)

        # 11. opt-out 放行：WARNING 明示 UNVERIFIED，不再报记录缺失
        # FATAL；rc 断言非 0 —— 假根缺插件后续文件 configure 必然失败，
        # 契约层放行不等于整体成功，rc 不许含糊成「大概过了」。
        case, root = fresh_case(base, "c11")
        make_fake_flowcoro(case / "flowcoro")
        (case / "main-build").mkdir()
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_ALLOW_UNVERIFIED_DEPS=ON")
        ok = rc != 0 and "UNVERIFIED" in out and \
            "KUN_ALLOW_UNVERIFIED_DEPS=ON" in out and \
            "consistency cannot be verified" not in out
        print(f"{'PASS' if ok else 'FAIL'} opt-out-unverified: rc={rc}"
              + ("" if ok else "\n--- output tail ---\n"
                 + "\n".join(out.splitlines()[-25:])))
        results.append(ok)

        # 12. dirty→dirty 只改头文件（R3 双席亲手绕过路径）：记录在
        # dirty 状态落盘，再改头文件 dirty 布尔不变，content 必须拦。
        case, root = fresh_case(base, "c12")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        header = sibling / "include/flowcoro/rt_executor.h"
        header.write_text("#pragma once\n// dirty edit 1\n")
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        header.write_text("#pragma once\n// dirty edit 2 (ABI change)\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("dirty-to-dirty-header-edit", rc, out, [
            "content changed since the main build", "content="]))

        # 13. ignored 新增头文件：porcelain 看不见、dirty 仍 0，
        # 编译输入清单哈希必须拦。
        case, root = fresh_case(base, "c13")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text("include/flowcoro/ignored*.h\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore"], check=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "include/flowcoro/ignored_evil.h").write_text(
            "#pragma once\n#define KUN_ABI_BREAK 1\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("ignored-header-added", rc, out, [
            "content changed since the main build"]))

        # 14. legacy 记录（R2 单行纯路径）
        case, root = fresh_case(base, "c14")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        legacy = case / "main-build/kun_flowcoro_source.txt"
        legacy.parent.mkdir(parents=True)
        legacy.write_text(str(sibling) + "\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("legacy-record", rc, out, [
            "legacy path-only format", "KUN_ALLOW_UNVERIFIED_DEPS"]))

        # 15. Lanelet2 主 ON 插件无源码
        case, root = fresh_case(base, "c15")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     str(case / "lanelet2-main"), enabled="1")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("lanelet-main-on-plugin-none", rc, out, [
            "Lanelet2 enabled mismatch", "ENABLED"]))

        # 16. Lanelet2 source skew：主记录 X，插件显式完整树 Y
        case, root = fresh_case(base, "c16")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        ll2_x = case / "lanelet2-x"
        ll2_y = case / "lanelet2-y"
        make_fake_lanelet2(ll2_x)
        make_fake_lanelet2(ll2_y)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     str(ll2_x), enabled="1")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            f"-DKUN_LANELET2_SOURCE_DIR={ll2_y}")
        results.append(check_fail("lanelet-source-skew", rc, out, [
            "Lanelet2 source skew", str(ll2_x), str(ll2_y)]))

        # 17. strict+dirty：记录与实际一致（对账过），strict pin 拦 dirty
        case, root = fresh_case(base, "c17")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / "include/flowcoro/rt_executor.h").write_text(
            "#pragma once\n// dirty\n")
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0", content="none")
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_STRICT_DEPS=ON")
        results.append(check_fail("strict-dirty", rc, out, [
            "KUN_STRICT_DEPS=ON", "dirty=1"]))

        # 18. opt-out 遇 skew 仍 FATAL（放行口只盖无记录，不盖已证偏斜）
        case, root = fresh_case(base, "c18")
        fake_x = case / "flowcoro-x"
        fake_y = case / "flowcoro"
        make_fake_flowcoro(fake_x)
        make_fake_flowcoro(fake_y)
        write_record(case / "main-build/kun_flowcoro_source.txt", str(fake_x))
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_ALLOW_UNVERIFIED_DEPS=ON")
        results.append(check_fail("opt-out-skew-still-fatal", rc, out, [
            "flowcoro source skew", "does not bypass"]))

        # 19. 旧 opt-out 名兼容：仍放行但 WARNING 提示改名（不静默
        # breaking，也不许旧名悄悄当新名用）。
        case, root = fresh_case(base, "c19")
        make_fake_flowcoro(case / "flowcoro")
        (case / "main-build").mkdir()
        rc, out = run_configure(
            root, case / "b",
            f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_ALLOW_UNVERIFIED_FLOWCORO=ON")
        results.append(check_contains("opt-out-legacy-name-compat", rc, out, [
            "UNVERIFIED", "deprecated", "KUN_ALLOW_UNVERIFIED_DEPS"],
            absent=["consistency cannot be verified"]))

        # 20. 静态门禁：全部 workflow + build.sh/deploy.sh 禁未校验
        # 放行口（新旧名）；每条 cmake configure 命令块（反斜杠续行
        # 合并、注释行剔除后判定）必须带 strict=ON 且无后置 =OFF
        # 覆盖 —— R4 只扫 ci.yml 三种行首形态，windows-ipc.yml 的
        # configure 就在门禁眼皮底下漏了 strict。
        problems = []
        wf_dir = ROOT / ".github/workflows"
        scan_files = sorted(wf_dir.glob("*.yml")) + \
            sorted(wf_dir.glob("*.yaml"))
        if not scan_files:
            problems.append("no workflow files found")
        for wf in scan_files:
            text = wf.read_text()
            if "KUN_ALLOW_UNVERIFIED" in text:
                problems.append(f"{wf.name} contains unverified opt-out")
            # 合并续行成逻辑行，剔除纯注释行（注释含 strict 不算数）。
            logical = []
            buf = ""
            for ln in text.splitlines():
                s = ln.strip()
                if s.startswith("#"):
                    continue
                if s.endswith("\\"):
                    buf += s[:-1] + " "
                    continue
                logical.append(buf + s)
                buf = ""
            if buf:
                logical.append(buf)
            for cmd in logical:
                if not re.search(r"\bcmake\b", cmd):
                    continue
                if re.search(r"cmake\s+--(build|install|version)", cmd) \
                        or re.search(r"cmake\s+-E\b", cmd):
                    continue
                if not (re.search(r"\s-S\s", cmd)
                        or re.search(r"cmake\s+-B\s", cmd)):
                    continue
                if "-DKUN_STRICT_DEPS=ON" not in cmd:
                    problems.append(
                        f"{wf.name} configure without strict: {cmd[:90]}")
                if "-DKUN_STRICT_DEPS=OFF" in cmd:
                    problems.append(
                        f"{wf.name} configure strict overridden OFF: "
                        f"{cmd[:90]}")
        for label, rel in (("build.sh", "build.sh"),
                           ("deploy.sh", "scripts/deploy.sh")):
            text = (ROOT / rel).read_text()
            if "KUN_ALLOW_UNVERIFIED" in text:
                problems.append(f"{label} contains unverified opt-out")
            if "KUN_STRICT_DEPS" not in text:
                problems.append(f"{label} does not forward KUN_STRICT_DEPS")
        deploy_text = (ROOT / "scripts/deploy.sh").read_text()
        if "KUN_STRICT_DEPS:-ON" not in deploy_text:
            problems.append("deploy.sh strict is not default-ON")
        ok = not problems
        print(f"{'PASS' if ok else 'FAIL'} static-ci-strict-no-optout"
              + ("" if ok else f": {problems}"))
        results.append(ok)

        # 21. ignored 新增 .inl（R4 清单漏网形态，亲跑 rc=0 放行）
        case, root = fresh_case(base, "c21")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text("*.inl\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore inl"], check=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "include/flowcoro/detail.inl").write_text(
            "#define KUN_ABI_BREAK 1\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("ignored-inl-added", rc, out, [
            "content changed since the main build"]))

        # 22. ignored 新增 builders/gen.h（R4 排除正则过宽漏网形态）
        case, root = fresh_case(base, "c22")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text("builders/\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore builders"], check=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "builders").mkdir()
        (sibling / "builders/gen.h").write_text("#define KUN_ABI_BREAK 1\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("ignored-builders-header-added", rc, out, [
            "content changed since the main build"]))

        # 23. assume-unchanged 隐藏改头文件
        case, root = fresh_case(base, "c23")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        subprocess.run([GIT, "-C", str(sibling), "update-index",
                        "--assume-unchanged",
                        "include/flowcoro/rt_executor.h"], check=True)
        (sibling / "include/flowcoro/rt_executor.h").write_text(
            "#pragma once\n// hidden ABI change\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("assume-unchanged-hidden-edit", rc, out, [
            "content changed since the main build"]))

        # 24. schema=2 记录不许按 v1 硬解
        case, root = fresh_case(base, "c24")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        rec.write_text(rec.read_text().replace("schema=1", "schema=2", 1))
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-schema2-rejected", rc, out, [
            "not a valid schema=1 record", "SCHEMA=1"]))

        # 25. 重复键记录（last-wins 不许）
        case, root = fresh_case(base, "c25")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        with rec.open("a") as fh:
            fh.write(f"source={case}/elsewhere\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-duplicate-key-rejected", rc, out, [
            "not a valid schema=1 record", "duplicate:SOURCE"]))

        # 26. enabled=2 记录（值域外绕过 mismatch 两分支）
        case, root = fresh_case(base, "c26")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     str(case / "lanelet2-main"), enabled="2")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-enabled2-rejected", rc, out, [
            "not a valid schema=1 record", "ENABLED"]))

        # 27. opt-out 遇 content 变更仍 FATAL
        case, root = fresh_case(base, "c27")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "include/flowcoro/rt_executor.h").write_text(
            "#pragma once\n// changed after main configure\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build",
            "-DKUN_ALLOW_UNVERIFIED_DEPS=ON")
        results.append(check_fail("opt-out-content-change-still-fatal",
                                  rc, out, [
            "content changed since the main build", "does not bypass"]))

    print(f"build-deps negative gate: {sum(results)}/{len(results)} passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
