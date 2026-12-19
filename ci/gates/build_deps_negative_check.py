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
20. 静态门禁：全部 workflow/build.sh/scripts/*.sh+*.ps1/CMakePresets.json 不许出现未校验
    放行口（新旧名都禁）；workflow 每条 cmake configure（续行合并、
    行尾注释剥离、多命令拆分后逐条判定，含无空格 -S./-Bbuild 与
    --preset 形态）必须带 -DKUN_STRICT_DEPS=ON（容忍 -D 空格与
    :TYPE 类型拼写、引号归一）且不许任何非 ON 赋值覆盖
    （=OFF/=0/:BOOL=OFF/=ON-foo/引号包裹 -D 等）、不许 -U 清
    strict（含 -UKUN_* 通配、shell brace expansion 按运行时
    展开判定）、不许 -C cache 脚本覆盖、不许
    非 allowlist toolchain / CMAKE_PROJECT_INCLUDE FORCE 覆盖；
    全部 workflow 顶层 env 设 KUN_STRICT_DEPS=ON 且无 OFF 覆盖
    （flow mapping/行尾注释/表达式/$GITHUB_ENV 全形态，demo/
    evaluator 间接链靠 env 转发不靠 cache 残留）；脚本每条
    configure 必须带 strict 转发 token 且赋值来源在场
    （STRICT_ARG=/strict_arg= 含 KUN_STRICT_DEPS 且赋值后不许
    无条件清空改写，${cmake_args[@]} 须有含 KUN_STRICT_DEPS 的
    append），build.sh 主+插件两处转发点都在，deploy.sh 发布
    路径默认 strict 并 export env 且失败传播原始退出码。扫描器
    本身用合成绕过形态自测（行尾注释、=0/:BOOL=OFF/引号覆盖、
    -U 通配、-C、toolchain、ON-foo、env 三形态）。
21. ignored 新增 .inl：R4 清单扩展名漏网形态（亲跑 rc=0），补清单后拦。
22. ignored 新增 builders/gen.h：R4 排除正则 ^build[^/]*/ 过宽把源码
    目录整棵排除（亲跑 rc=0），收窄到 build//build-*/build_*/ 后拦。
23. assume-unchanged 隐藏改头文件：porcelain 装瞎，隐藏标志+清单拦。
24. schema=5 记录：未来格式不许按 v4 硬解，FATAL 明示不可用。
25. 重复键记录：last-wins 不许，FATAL。
26. enabled=2 记录：值域外不许把 mismatch 两分支都绕过，FATAL。
27. opt-out 遇 content 变更：放行口只盖无记录，已证内容变更仍 FATAL。
28. ignored 新增 build-foo/gen.h：R5 排除 build-*/ 整棵跳过源码目录
    （亲跑 content 不变），R6 按 CMakeCache 判构建目录后拦。
29. ignored 新增 .tpp/.inc/无扩展名头文件：R5 扩展名白名单漏网
    （亲跑 content 不变），R6 全文件哈希后拦。
30. 记录未知键：不许静默吞，FATAL。
31. 记录垃圾行：kv 混排尾随垃圾，FATAL。
32. 记录 origin 枚举外：FATAL。
33. schema=3 旧记录：content 口径已变（R8 特殊文件带类型标记），
    不许按新口径硬比，FATAL 明示重配主构建。
34. 正例：核实的真实构建目录（cache CMAKE_CACHEFILE_DIR 一致 +
    CMakeFiles 在场）内文件变化不触发 content 变更，排除
    WARNING 列名可见（对账通过、pinned 过期 WARNING 可见）。
35. stray CMakeCache 解绑：include/ 预置孤 cache 后改头文件，
    R6 整棵排除 content 不变，R7 核实不过照常入清单 FATAL。
36. 外链目录漂移：符号链接目录指向树外，改树外文件 content
    变化 FATAL（R6 不跟随链接静默）。
37. FIFO 特殊文件：树内命名管道不挂死 configure，记 special
    标记 + WARNING，对账通过。
38. FIFO 冒充 CMakeCache.txt：include/CMakeFiles 在场 + cache 为
    FIFO，核实路径不许读它挂死（R7 timeout 124 形态），
    include/ 不解绑、改头文件仍拦。
39. env/cache 对账：env KUN_STRICT_DEPS=ON 时没传 -D、或
    toolchain FORCE 覆盖 cache，configure 当场 FATAL；env ON +
    -D ON 通过。scanner 枚举形态之外的根治层。
40. preset/toolchain 擦 env：toolchain 在契约 include 前擦掉
    KUN_STRICT_DEPS env 意图 + FORCE 覆盖 cache（R8 可靠性席
    preset toolchainFile 亲跑 rc=0 strict=OFF），非 allowlist
    toolchain / project-include configure 当场 FATAL；显式
    KUN_ALLOW_CUSTOM_TOOLCHAIN=ON 才放行。
41. env 空白口径：env 纯空白 = 未设（不误报非布尔）、env
    " ON " + -D ON 通过。
42. Eigen/cJSON 版本记录：头文件版本解析、strict 版本不符
    FATAL、版本记录 source/version 偏斜 FATAL、记录缺失
    fail-closed（迷你工程实跑契约函数）。
43. allowlist 身份绑定（R10 双席 H1/H2）：仓外同名
    .../cmake/mingw-w64-x86_64.cmake 擦 env 形态 configure
    当场 FATAL（R9 只验后缀亲跑 rc=0）；仓内真文件放行；
    opt-in 放行但 WARNING 明示。preset include 外部文件带
    opt-in 的静态扫描在 case20 自测（契约层分不清 preset
    cacheVariables 与命令行 -D 的 opt-in 来源，committed
    preset 靠 gate 递归扫描封，口径明说）。R11：include 递归
    全局 visited（菱形 DAG 不指数重扫）+ realpath 环检测 +
    深度上限；ps1 转发查值不只查来源（strictArgs/cfgArgs 的
    KUN_STRICT_DEPS 赋值只许字面 ON 或 env Trim 转发，清空/
    $null/Remove-Variable/env 清除一律报）。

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

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CMAKE = shutil.which("cmake")
GIT = shutil.which("git")


def cmake_glob_clears_strict(pat: str) -> bool:
    """-U glob 是否能清 KUN_STRICT_DEPS——按 cmake 语义判定
    （R21 可靠性：R19/R20 借 Python fnmatch 语义冒充 cmake
    glob，字符类取反拼写差一格整段逃逸：cmake 取反是
    [^...] 与 [!...] 都认，fnmatch 只认 [!...]，于是
    -U[^X]UN_STRICT_DEPS cmake 实测真清、scanner 零
    problems 放行，-U[^K]UN_STRICT_DEPS 反向误报）。
    cmake glob -> regex 单源翻译，shell/ps1 两消费面共用：
    * / ? 通配，[...] 字符类（^/! 取反、首位 ] 字面、
    首尾 - 字面、a-z 范围、反转范围按字面集），其余字符
    （含反斜杠）字面——本地 cmake 3.28 实测逐项对账：
    [^X]/[!X]/[]K]/[K-]/[-K]/[K-M] 清，[^K]/[!K]/[^]K]/
    [A-J]/\\K/[[:alpha:]]/[Z-A] 不清。变量名大小写敏感，
    pattern 必须按运行时大小写原样喂入，调用方不许
    upper/lower 归一（R22 双席：ps1 面 .upper() 把
    [^k] 抬成 [^K]，小写取反类整段逃逸、[a-z] 反向
    误报——宿主语言大小写不敏感不等于被判参数不敏感）。"""
    out, i, n = [], 0, len(pat)
    while i < n:
        ch = pat[i]
        if ch == "*":
            out.append(".*")
            i += 1
        elif ch == "?":
            out.append(".")
            i += 1
        elif ch == "[":
            j = i + 1
            neg = j < n and pat[j] in "^!"
            if neg:
                j += 1
            body_start = j
            if j < n and pat[j] == "]":
                j += 1  # 首位 ] 是字面成员，不是闭合
            while j < n and pat[j] != "]":
                j += 1
            if j >= n:
                out.append(re.escape("["))  # 未闭合按字面
                i += 1
                continue
            body = pat[body_start:j]
            items, k = [], 0
            while k < len(body):
                if (k + 2 < len(body) and body[k + 1] == "-"
                        and body[k] <= body[k + 2]):
                    items.append(re.escape(body[k]) + "-"
                                 + re.escape(body[k + 2]))
                    k += 3
                else:
                    items.append(re.escape(body[k]))
                    k += 1
            out.append("[" + ("^" if neg else "")
                       + "".join(items) + "]")
            i = j + 1
        else:
            out.append(re.escape(ch))
            i += 1
    return re.fullmatch("".join(out), "KUN_STRICT_DEPS",
                        re.DOTALL) is not None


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
    """手写 schema=4 记录（content 默认占位，仅用于对账在 content 之前
    就失败的用例；需要 content 真匹配的用例走 write_record_via_cmake）。"""
    lines = ["schema=4", f"source={source}", f"rev={rev}",
             f"dirty={dirty}", f"content={content}",
             f"pinned={pinned}", "origin=auto-detect", "strict=0"]
    if enabled is not None:
        lines.append(f"enabled={enabled}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")


def clean_env(extra: dict | None = None) -> dict:
    """gate 子进程环境隔离：CI 顶层 env KUN_STRICT_DEPS=ON 会被
    configure 子进程继承，KunDepContract 的 env/cache 对账（R8）
    会让没传 -D strict 的负例 configure 先死在对账上、针都对不上。
    默认 scrub 掉，只有 c39 显式注入。"""
    env = dict(os.environ)
    env.pop("KUN_STRICT_DEPS", None)
    if extra:
        env.update(extra)
    return env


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
        f'"${{_dirty}}" "${{_content}}" "{"0" * 40}" "auto-detect"{enabled_arg})\n')
    proc = subprocess.run(
        [CMAKE, "-S", str(mini), "-B", str(mini) + "-build"],
        capture_output=True, text=True, timeout=120, env=clean_env())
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


def run_configure(root: Path, build_dir: Path, *extra: str,
                  env_extra: dict | None = None) -> tuple[int, str]:
    cmd = [CMAKE, "-S", str(root / "modules/adas_nodes"),
           "-B", str(build_dir), *extra]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=180,
                          env=clean_env(env_extra))
    return proc.returncode, proc.stdout + proc.stderr


def check_fail(name: str, rc: int, out: str, needles: list[str]) -> bool:
    ok = rc != 0 and all(n in out for n in needles)
    print(f"{'PASS' if ok else 'FAIL'} {name}: rc={rc}"
          + ("" if ok else f" needles={needles}\n--- output tail ---\n"
             + "\n".join(out.splitlines()[-25:])))
    return ok


def check_contains(name: str, rc: int, out: str, needles: list[str],
                   absent: list[str] | None = None,
                   rc_must_be: int | None = None) -> bool:
    # CMake 按 80 列折行，needle 可能被换行切断——空白归一后比对。
    # rc_must_be 钉失败阶段：正例对账通过后假根后续必然 rc=1，
    # 不钉 rc 将来对账后新增失败面会被 needle 吞掉（R7 架构 G3）。
    flat = re.sub(r"\s+", " ", out)
    ok = (rc_must_be is None or rc == rc_must_be) and all(
        re.sub(r"\s+", " ", n) in flat for n in needles) and not any(
        re.sub(r"\s+", " ", a) in flat for a in (absent or []))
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
            "\"auto-detect\" \"1\")\n")
        proc = subprocess.run(
            [CMAKE, "-S", str(mini), "-B", str(case / "mini-build")],
            capture_output=True, text=True, timeout=120, env=clean_env())
        content = record.read_text() if record.exists() else ""
        expected = ["schema=4", "source=/some/flowcoro", "rev=abc123",
                    "dirty=1", "content=cafe0123", "pinned=def456",
                    "origin=auto-detect", "strict=0", "enabled=1"]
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
            absent=["consistency cannot be verified"], rc_must_be=1))

        # 20. 静态门禁（见文件头判据 20）。扫描器先自测合成绕过形态，
        # 再扫真实文件：workflow 要求 strict=ON 字面量，脚本要求每条
        # configure 带 strict 转发 token。
        def strip_comment(cmd: str) -> str:
            in_s = in_d = False
            for i, ch in enumerate(cmd):
                if ch == "'" and not in_d:
                    in_s = not in_s
                elif ch == '"' and not in_s:
                    in_d = not in_d
                elif ch == "#" and not in_s and not in_d and \
                        (i == 0 or cmd[i - 1] in " \t"):
                    return cmd[:i]
            return cmd

        def split_commands(cmd: str) -> list[str]:
            parts, buf, in_s, in_d, i = [], "", False, False, 0
            while i < len(cmd):
                ch = cmd[i]
                if ch == "'" and not in_d:
                    in_s = not in_s
                elif ch == '"' and not in_s:
                    in_d = not in_d
                if not in_s and not in_d:
                    two = cmd[i:i + 2]
                    if two in ("&&", "||"):
                        parts.append(buf); buf = ""; i += 2; continue
                    if ch in ";|\n":
                        # 换行是命令分隔（R31 逻辑行合并
                        # 复合/函数体后，体内逐行命令不
                        # 切分会串段误判 nameref 等）；
                        # 引号内换行是字面不切。
                        parts.append(buf); buf = ""; i += 1; continue
                    # 单 & 后台分隔（R24）：cmake ... & cmake ...
                    # 第二条 configure 不许被第一条的 strict
                    # 掩盖；>& / &> / 2>&1 是重定向不是分隔。
                    if ch == "&" and not buf.rstrip().endswith((">", "<")) \
                            and cmd[i + 1:i + 2] != ">":
                        parts.append(buf); buf = ""; i += 1; continue
                buf += ch; i += 1
            parts.append(buf)
            return parts

        def brace_expand(seg: str) -> str | None:
            """shell brace expansion 按运行时展开（R23 可靠性）。

            -U{*,OTHER} / -D{KUN_STRICT_DEPS=OFF,X=1} 运行时
            展开正是明文被抓形态，未展开文本判定整段逃逸；
            合法 -U{OTHER_*,FOO} 与 {-DKUN_STRICT_DEPS=ON,
            -DFOO=1} 又被未展开判定误报。展开是同命令多词
            （不是二选一）：词内 prefix{a,b}suffix 展开为
            prefixasuffix prefixbsuffix 两词，逐词递归处理
            嵌套/多 brace 笛卡尔积。引号内/转义的 brace 不
            展开（运行时同口径），${...} 参数展开不冒充
            brace（-U$pat 已 fail-closed），无逗号无序列的
            {a} 与含未引号空白的 {a, b} 运行时不展开、照
            字面判定。序列 {1..5}/{a..z..2}/{-01..2} 按
            bash 生成。展开规模上界（词数/总长/轮数）超限
            返回 None，调用方 fail-closed 报 unscannable，
            crafted {1..999999} 不许把 gate 挂到超时。
            PowerShell 无 brace expansion，ps1 面不走这里。
            R24：词边界与 shell 分词同口径——元字符
            ;&|()<> 与反引号贴边时不进词（-U{*,OTHER}>log /
            (cmake ... -U{*,OTHER}) / $(echo -U{*,OTHER})），
            只认空白会把 >log / ) 复制到每个替代词上改样
            判定输入；${...} 参数展开内的 brace 不展开
            （${x:-{a,b}} 运行时字面）。
            """
            for _ in range(128):
                if len(seg) > 32768:
                    return None
                found = None
                in_s = in_d = False
                i = 0
                while i < len(seg):
                    ch = seg[i]
                    if ch == "\\" and not in_s:
                        i += 2
                        continue
                    if ch == "'" and not in_d:
                        in_s = not in_s
                    elif ch == '"' and not in_s:
                        in_d = not in_d
                    elif ch == "$" and not in_s and not in_d and \
                            seg[i + 1:i + 2] == "{":
                        # ${...} 参数展开整段跳过，内部 brace
                        # 运行时不做 brace expansion。
                        depth = 0
                        j = i + 1
                        while j < len(seg):
                            if seg[j] == "\\":
                                j += 2
                                continue
                            if seg[j] == "{":
                                depth += 1
                            elif seg[j] == "}":
                                depth -= 1
                                if depth == 0:
                                    break
                            j += 1
                        i = j + 1
                        continue
                    elif ch == "{" and not in_s and not in_d and \
                            (i == 0 or seg[i - 1] != "$"):
                        depth = 0
                        in_s2 = in_d2 = False
                        j = i
                        while j < len(seg):
                            c = seg[j]
                            if c == "\\" and not in_s2:
                                j += 2
                                continue
                            if c == "'" and not in_d2:
                                in_s2 = not in_s2
                            elif c == '"' and not in_s2:
                                in_d2 = not in_d2
                            elif not in_s2 and not in_d2:
                                if c == "{":
                                    depth += 1
                                elif c == "}":
                                    depth -= 1
                                    if depth == 0:
                                        break
                            j += 1
                        if j >= len(seg):
                            i += 1
                            continue
                        content = seg[i + 1:j]
                        # 顶层逗号切分 + 未引号空白判定（嵌套
                        # brace/引号/转义内的逗号与空白不算）。
                        parts, buf = [], ""
                        depth = 0
                        in_s2 = in_d2 = False
                        has_comma = has_space = False
                        k = 0
                        while k < len(content):
                            c = content[k]
                            if c == "\\" and not in_s2:
                                buf += content[k:k + 2]
                                k += 2
                                continue
                            if c == "'" and not in_d2:
                                in_s2 = not in_s2
                            elif c == '"' and not in_s2:
                                in_d2 = not in_d2
                            elif not in_s2 and not in_d2:
                                if c == "{":
                                    depth += 1
                                elif c == "}":
                                    depth -= 1
                                elif c == "," and depth == 0:
                                    has_comma = True
                                    parts.append(buf)
                                    buf = ""
                                    k += 1
                                    continue
                                elif c in " \t":
                                    has_space = True
                            buf += c
                            k += 1
                        parts.append(buf)
                        alts = None
                        if not has_space and has_comma:
                            alts = parts
                        elif not has_space:
                            m = re.fullmatch(
                                r"(-?\d+)\.\.(-?\d+)"
                                r"(?:\.\.(-?\d+))?", content)
                            if m:
                                a, b = int(m.group(1)), int(m.group(2))
                                step = abs(int(m.group(3))) \
                                    if m.group(3) else 1
                                step = step or 1
                                if abs(b - a) // step + 1 > 1024:
                                    return None
                                width = max(len(m.group(1)),
                                            len(m.group(2))) if (
                                    re.match(r"-?0\d", m.group(1))
                                    or re.match(r"-?0\d",
                                                m.group(2))) else 0
                                rng = range(a, b + (1 if b >= a else -1),
                                            step if b >= a else -step)
                                alts = [
                                    ("-" if v < 0 else "")
                                    + str(abs(v)).zfill(
                                        width - (1 if v < 0 else 0))
                                    if width else str(v) for v in rng]
                            else:
                                m = re.fullmatch(
                                    r"([A-Za-z])\.\.([A-Za-z])"
                                    r"(?:\.\.(-?\d+))?", content)
                                if m:
                                    a, b = ord(m.group(1)), ord(m.group(2))
                                    step = abs(int(m.group(3))) \
                                        if m.group(3) else 1
                                    step = step or 1
                                    rng = range(
                                        a, b + (1 if b >= a else -1),
                                        step if b >= a else -step)
                                    alts = [chr(v) for v in rng]
                        if alts is not None:
                            found = (i, j, alts)
                            break
                    i += 1
                if found is None:
                    return seg
                i, j, alts = found
                if len(alts) > 1024:
                    return None
                # 词边界（引号感知）：brace 只展开所在词，
                # 前后缀只拼到每个替代词上，不复制整段。
                ws = 0
                in_s = in_d = False
                k = 0
                while k < i:
                    c = seg[k]
                    if c == "\\" and not in_s:
                        k += 2
                        continue
                    if c == "'" and not in_d:
                        in_s = not in_s
                    elif c == '"' and not in_s:
                        in_d = not in_d
                    elif c in " \t;&|()<>`" and not in_s and not in_d:
                        ws = k + 1
                    k += 1
                we = len(seg)
                # }2>log 形态：数字贴 > 按 fd 重定向边界
                # 处理（fail-safe，-U{*,OTHER}2>/dev/null
                # 不许把 2 复制进 pattern 改样判定）。
                if re.match(r"\d+[<>]", seg[j + 1:]):
                    we = j + 1
                    pre, post = seg[ws:i], ""
                    seg = seg[:ws] + " ".join(
                        pre + a + post for a in alts) + seg[we:]
                    continue
                in_s = in_d = False
                k = j + 1
                while k < len(seg):
                    c = seg[k]
                    if c == "\\" and not in_s:
                        k += 2
                        continue
                    if c == "'" and not in_d:
                        in_s = not in_s
                    elif c == '"' and not in_s:
                        in_d = not in_d
                    elif c in " \t;&|()<>`" and not in_s and not in_d:
                        we = k
                        break
                    k += 1
                pre, post = seg[ws:i], seg[j + 1:we]
                seg = seg[:ws] + " ".join(
                    pre + a + post for a in alts) + seg[we:]
            return None

        def logical_shell_lines(text: str) -> list[str]:
            """续行按零宽删除合并（R24）：bash 反斜杠换行
            是零宽的，-U{*,\\<换行>OTHER} 与
            KUN_STRICT_DEPS={ON,\\<换行>OFF} 运行时正是
            未切开形态；合并时插入空格会把 brace 内容判成
            含未引号空白而不展开。续行行首空白是 YAML
            block 缩进、shell 看不见，合并时剥掉。奇数个
            尾随反斜杠才是续行（偶数是转义反斜杠字面）。
            未闭合引号/复合命令/尾随管道同样是同一条
            shell 命令（R31 双席）：sed 多行 brace 脚本
            '1{<换行>p<换行>w /tmp/f<换行>}'、管道进
            while-read 多行循环体、echo … |<换行>while …
            逐行切分时写面行与上游 strict 行不在同一
            逻辑行整段逃逸。复合嵌套按命令位置计数：
            echo done 的 done 是参数不闭合、echo if 的
            if 不开启；YAML 的 if: 键不是 shell if。"""
            def _incomplete(buf: str) -> bool:
                depth = brace = paren = 0
                cmd_pos = True
                in_s = in_d = False
                i, n = 0, len(buf)
                while i < n:
                    ch = buf[i]
                    if in_s:
                        if ch == "'":
                            in_s = False
                        i += 1
                        continue
                    if in_d:
                        if ch == "\\":
                            i += 2
                            continue
                        if ch == '"':
                            in_d = False
                        i += 1
                        continue
                    if ch == "\\":
                        i += 2
                        continue
                    if ch == "'":
                        in_s = True
                        i += 1
                        continue
                    if ch == '"':
                        in_d = True
                        i += 1
                        continue
                    if ch == "#" and (i == 0 or
                                      buf[i - 1] in " \t\n;&|("):
                        while i < n and buf[i] != "\n":
                            i += 1
                        continue
                    if ch.isalpha() or ch == "_":
                        j = i
                        while j < n and (buf[j].isalnum()
                                         or buf[j] in "_-"):
                            j += 1
                        word = buf[i:j]
                        if cmd_pos and buf[j:j + 1] != ":":
                            if word in ("while", "until",
                                        "if"):
                                depth += 1
                                cmd_pos = True
                            elif word in ("for", "select",
                                          "case"):
                                depth += 1
                                cmd_pos = False
                            elif word in ("done", "fi",
                                          "esac"):
                                depth = max(0, depth - 1)
                                cmd_pos = False
                            elif word in ("do", "then",
                                          "else", "elif",
                                          "time", "command",
                                          "builtin", "exec",
                                          "nohup", "coproc"):
                                cmd_pos = True
                            else:
                                cmd_pos = False
                        else:
                            cmd_pos = False
                        i = j
                        continue
                    if ch == "{":
                        brace += 1
                        cmd_pos = True
                    elif ch == "}":
                        brace = max(0, brace - 1)
                        cmd_pos = False
                    elif ch == "(":
                        paren += 1
                        cmd_pos = True
                    elif ch == ")":
                        paren = max(0, paren - 1)
                        cmd_pos = True
                    elif ch in ";|&\n":
                        cmd_pos = True
                    elif ch == "!":
                        cmd_pos = True
                    i += 1
                if in_s or in_d or depth or brace or paren:
                    return True
                tail = buf.rstrip()
                return tail.endswith(("|", "&&", "||", "|&")) \
                    and not tail.endswith("||=")
            logical, buf, cont = [], "", False
            for ln in text.splitlines():
                if cont:
                    buf += ln.lstrip()
                elif buf:
                    buf += "\n" + ln
                else:
                    buf = ln
                stripped = buf.rstrip()
                trailing = len(stripped) - \
                    len(stripped.rstrip("\\"))
                if trailing % 2 == 1 and \
                        not ln.lstrip().startswith("#"):
                    buf = stripped[:-1]
                    cont = True
                    continue
                cont = False
                if _incomplete(buf):
                    continue
                logical.append(buf)
                buf = ""
            if buf:
                logical.append(buf)
            return logical

        def shell_norm(s: str) -> str:
            """shell 词值归一（R25 双席）：引号拼接、ANSI-C
            $'...' 转义编码、反斜杠转义按运行时词值判定。
            export KUN_"STRICT"_DEPS=OFF /
            export $'KUN_STRICT_DEPS\\x3dOFF' /
            export $'\\113UN_STRICT_DEPS=OFF' /
            export KUN_STRICT_DEPS\\=OFF /
            export KUN_STRICT_DEPS=$'OFF' 运行时与明文
            同值，只剥引号字符的归一整段逃逸。单引号内
            字面、双引号内 \\x 不解码（运行时同口径，
            "KUN_STRICT_DEPS\\x3dOFF" 不误报）；ANSI-C
            未知转义保留反斜杠（$'\\=' 运行时字面）。
            顺序钉死：brace 先展开、归一在后——
            $'KUN_{STRICT,X}_DEPS=OFF' 的 brace 在引号内
            运行时不展开、不是合法标识符，不许归一后
            再展开误报。ps1 不走这里。
            R26 双席：确定性参数展开同口径——
            ${x:-KUN_STRICT_DEPS=OFF} /
            ${x:-KUN_STRICT_DEPS}=OFF /
            -D${x:-KUN_STRICT_DEPS=OFF} / ${x:-cm}ake
            运行时词值正是默认值文本，只认 brace/引号/
            ANSI-C 三种确定性展开、漏参数展开整段逃逸。
            :-/-（默认）、:=/=（赋值默认）、:+/+（已设
            替代，worst-case 取 word）按 word 归一，
            word 递归归一（嵌套参数/引号/ANSI-C）；
            单引号内不展开（字面），双引号内展开；
            ${var} 裸变量、${var:?err} 错误文本、
            ${var#pat} 等非确定性形态不冒充 word，
            原样保留交变量名赋值判定 fail-closed。"""
            def _param_word_at(pos: int):
                # s[pos:pos+2] == "${" 时解析确定性参数
                # 展开，返回 (word 归一值, 结束下标)；
                # 非确定性形态返回 None 原样保留。
                depth, j = 0, pos + 1
                in_s = in_d = False
                while j < len(s):
                    ch = s[j]
                    if ch == "\\" and not in_s:
                        j += 2
                        continue
                    if ch == "'" and not in_d:
                        in_s = not in_s
                    elif ch == '"' and not in_s:
                        in_d = not in_d
                    elif not in_s and not in_d:
                        if ch == "{":
                            depth += 1
                        elif ch == "}":
                            depth -= 1
                            if depth == 0:
                                break
                    j += 1
                if j >= len(s) or depth != 0:
                    return None
                inner = s[pos + 2:j]
                m = re.match(
                    r"(?:[A-Za-z_][A-Za-z0-9_]*|[0-9]+|"
                    r"[@*#?$!_-])(:-|-|:=|=|:\+|\+)(.*)$",
                    inner, re.S)
                if not m:
                    return None
                return shell_norm(m.group(2)), j + 1
            out, i, n = [], 0, len(s)
            def _empty_tok(a, b):
                # 独立空引号是真实空参数（R29 双席）：
                # mapfile -d '' NAME / read -p '' NAME /
                # getopts '' NAME 归一剥掉空引号后 token
                # 数变了，目标名判定把 NAME 当选项实参
                # 跳过整段逃逸。独立空词保留 "" 占位；
                # cm''ake 这类词内拼接仍零宽消失。
                return (a == 0 or s[a - 1] in " \t;&|()<>") and \
                    (b >= n or s[b] in " \t;&|()<>")
            _ansi_simple = {"a": "\a", "b": "\b", "e": "\x1b",
                            "E": "\x1b", "f": "\f", "n": "\n",
                            "r": "\r", "t": "\t", "v": "\v",
                            "\\": "\\", "'": "'", '"': '"',
                            "?": "?"}
            while i < n:
                c = s[i]
                # 空引号拼接整词（R30 可靠性）：
                # mapfile -d ''"" NAME / read -d ""''
                # NAME 运行时仍是单个空参数，只认独立
                # ''/"" 占位时拼接形态 token 数错位、
                # 目标名被当选项实参跳过整段逃逸。
                # 整词由空引号对拼接（''/""/$''/$""
                # 任意组合）且两侧是词边界时保留 ""
                # 占位；cm''ake 词内拼接两侧非边界、
                # 仍零宽消失。
                _em = re.match(
                    r"(?:\$''|''|\"\"|\$\"\")+", s[i:])
                if _em and (i == 0 or s[i - 1] in
                            " \t;&|()<>=\n") and (
                        i + _em.end() >= n or
                        s[i + _em.end()] in
                        " \t;&|()<>\n"):
                    out.append('""')
                    i += _em.end()
                    continue
                if c == "$" and s[i + 1:i + 2] == "'":
                    if s[i + 2:i + 3] == "'" and \
                            _empty_tok(i, i + 3):
                        out.append('""')
                        i += 3
                        continue
                    i += 2
                    while i < n and s[i] != "'":
                        if s[i] != "\\" or i + 1 >= n:
                            out.append(s[i])
                            i += 1
                            continue
                        e = s[i + 1]
                        if e in _ansi_simple:
                            out.append(_ansi_simple[e])
                            i += 2
                        elif e == "x":
                            m = re.match(r"[0-9A-Fa-f]{1,2}",
                                         s[i + 2:])
                            if m:
                                out.append(chr(int(m.group(), 16)))
                                i += 2 + len(m.group())
                            else:
                                out.append("\\x")
                                i += 2
                        elif e in "uU":
                            width = 4 if e == "u" else 8
                            m = re.match(
                                r"[0-9A-Fa-f]{1,%d}" % width,
                                s[i + 2:])
                            if m and int(m.group(), 16) < 0x110000:
                                out.append(chr(int(m.group(), 16)))
                                i += 2 + len(m.group())
                            else:
                                out.append("\\" + e)
                                i += 2
                        elif e == "c" and i + 2 < n:
                            out.append(chr(ord(s[i + 2]) ^ 64))
                            i += 3
                        elif e in "01234567":
                            m = re.match(r"[0-7]{1,3}", s[i + 1:])
                            out.append(chr(int(m.group(), 8)
                                           & 0xFF))
                            i += 1 + len(m.group())
                        else:
                            out.append("\\" + e)
                            i += 2
                    i += 1  # 跳过闭合单引号（或越界无害）
                    continue
                if c == "'":
                    j = s.find("'", i + 1)
                    if j < 0:
                        out.append(s[i + 1:])
                        break
                    if j == i + 1 and _empty_tok(i, j + 1):
                        out.append('""')
                    else:
                        out.append(s[i + 1:j])
                    i = j + 1
                    continue
                if c == '"' or (c == "$" and s[i + 1:i + 2] == '"'):
                    _dq = 2 if c == "$" else 1
                    if s[i + _dq:i + _dq + 1] == '"' and \
                            _empty_tok(i, i + _dq + 1):
                        out.append('""')
                        i += _dq + 1
                        continue
                    i += _dq
                    while i < n and s[i] != '"':
                        if s[i] == "$" and s[i + 1:i + 2] == "{":
                            _pw = _param_word_at(i)
                            if _pw is not None:
                                out.append(_pw[0])
                                i = _pw[1]
                                continue
                        if s[i] == "\\" and s[i + 1:i + 2] in \
                                ('$', "`", '"', "\\"):
                            out.append(s[i + 1])
                            i += 2
                        elif s[i] == "\\" and s[i + 1:i + 2] == "\n":
                            i += 2
                        else:
                            out.append(s[i])
                            i += 1
                    i += 1
                    continue
                if c == "$" and s[i + 1:i + 2] == "{":
                    _pw = _param_word_at(i)
                    if _pw is not None:
                        out.append(_pw[0])
                        i = _pw[1]
                        continue
                if c == "\\" and i + 1 < n:
                    if s[i + 1] != "\n":
                        out.append(s[i + 1])
                    i += 2
                    continue
                out.append(c)
                i += 1
            return "".join(out)

        def _concat_norm(s: str) -> str:
            """变量与引号后缀拼接归一
            （R48 可靠性）：n+=$s'2' /
            n+="$s"2 只认 "${s}2" 整段
            逃逸——shell_norm 剥引号把
            $s 与后缀 2 并成 $s2 换了
            变量；先给裸变量加花括号
            再 norm，拼接粒度与花括号
            拼写同口径。"""
            s = re.sub(
                r'"\$([A-Za-z_][A-Za-z0-9_]*)"'
                r"(?=[A-Za-z0-9_'\"])",
                r"${\1}", s)
            s = re.sub(
                r"\$([A-Za-z_][A-Za-z0-9_]*)"
                r"(?=['\"])",
                r"${\1}", s)
            return shell_norm(s)

        _relevant_names = ("KUN_STRICT_DEPS",
                           "KUN_ALLOW_UNVERIFIED",
                           "KUN_ALLOW_CUSTOM_TOOLCHAIN")

        def _is_subsequence(needle: str, hay: str) -> bool:
            it = iter(hay)
            return all(ch in it for ch in needle)

        def _has_cmd_subst(s: str) -> bool:
            """命令/进程替换是否真执行（R27 架构）：
            echo $(cmake …) / printf '%s' "$(cmake …)" /
            echo `cmake …` 运行时真跑 cmake，echo/printf
            前缀跳过在替换内容之前整段不进扫描；单引号
            内 $( / 反引号是字面、转义 \\$ / \\` 不执行，
            $((…)) 是算术不是命令替换。"""
            in_s = in_d = False
            i = 0
            while i < len(s):
                ch = s[i]
                if ch == "\\" and not in_s:
                    i += 2
                    continue
                if ch == "'" and not in_d:
                    in_s = not in_s
                elif ch == '"' and not in_s:
                    in_d = not in_d
                elif not in_s:
                    if s[i:i + 2] == "$(" and \
                            s[i:i + 3] != "$((":
                        return True
                    if ch == "`" or s[i:i + 2] in ("<(", ">("):
                        return True
                i += 1
            return False

        def _mask_literal_dollar(seg: str) -> str:
            """单引号/转义的 $ 是字面不是变量展开
            （export '$x=OFF' 运行时非法标识符不赋值），
            归一前掩码防误报；双引号内 $ 照常展开。
            sh -c/eval 的引号内是内层 shell 代码、$ 在
            内层展开，不掩码（R26 口径抽共享）。"""
            if re.search(r"\b(?:sh|bash|zsh)\b[^;|&]*"
                         r"\s-c\b|\beval\b", seg):
                return seg
            masked, in_s, in_d, i = [], False, False, 0
            while i < len(seg):
                ch = seg[i]
                if ch == "\\" and not in_s and \
                        seg[i + 1:i + 2] == "$":
                    masked.append("\x01")
                    i += 2
                    continue
                if ch == "'" and not in_d:
                    in_s = not in_s
                elif ch == '"' and not in_s:
                    in_d = not in_d
                elif ch == "$" and in_s:
                    masked.append("\x01")
                    i += 1
                    continue
                masked.append(ch)
                i += 1
            return "".join(masked)

        def _consume_wrapper(rest: str,
                               strip_env: bool = False):
            """消费一个 wrapper 及其参数（R28 双席）。

            R27 的 wrapper 剥离只认无参选项：timeout 5 /
            nice -n 5 / sudo -u ci / env -u FOO /
            stdbuf -oL / taskset -c 0 后命令位置停在
            wrapper 实参上，变量命令名与 sh -c 内层整段
            逃逸。wrapper 表补多全都不如按命令位置结构
            判定：每个 wrapper 消费自己的选项与实参
            （时长/优先级/用户/cpu 列表等），剥到第一个
            真命令为止。env 默认不剥（env $x=OFF 的
            赋值参数判定靠 cmd=env），变量命令名/管道
            写面判定 strip_env=True 时才剥。"""
            _p = r"(?:/?(?:[A-Za-z0-9_.-]+/)*)"
            _pats = [
                # timeout [选项] 时长 命令
                _p + r"timeout\b\s+(?:(?:--signal|--kill-after)"
                r"(?:=|\s+)\S+\s+|-[sk]\s*\S+\s+|"
                r"--(?:preserve-status|foreground|verbose)\s+|"
                r"-v\s+|--\s+)*?"
                r"(?:[0-9]+(?:\.[0-9]*)?[smhd]?|inf(?:inity)?|"
                r"\$[^\s]+)\s+",
                _p + r"nice\b\s*(?:(?:-n\s*\S+|"
                r"--adjustment(?:=|\s+)\S+|-[0-9]+|--)\s+)?",
                # sudo 无参长选项（--login/--shell/
                # --non-interactive/--preserve-env[=list]）
                # 不在表内时命令位置停在选项上整段逃逸
                # （R29 可靠性）；长选项通用消费、带参
                # 长选项消费实参、短簇按尾字是否带参区分。
                _p + r"sudo\b\s+(?:(?:"
                r"--(?:user|group|host|prompt|close-from|"
                r"command-timeout|other-user|chroot|chdir|"
                r"role|type|login-class)(?:=|\s+)\S+|"
                r"--[A-Za-z][A-Za-z-]*(?:=\S+)?|"
                r"-[A-Za-z]*[ughpCTURDrtc]\S+|"
                r"-[A-Za-z]*[ughpCTURDrtc]\s+\S+|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"doas\b\s+(?:(?:-[uC]\s*\S+|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"stdbuf\b\s+(?:(?:-[ioe]\s*\S+|"
                r"--(?:input|output|error)(?:=|\s+)\S+|--)\s+)+",
                _p + r"taskset\b\s+(?:(?:-c\s*\S+|"
                r"--cpu-list(?:=|\s+)\S+|-[A-Za-z]+|--)\s+)*"
                r"(?:(?:0x[0-9A-Fa-f]+|"
                r"[0-9A-Fa-f]+(?:,[0-9A-Fa-f]+)*)\s+)?",
                _p + r"setsid\b\s*(?:(?:-[cfw]+|"
                r"--(?:ctty|wait|fork)|--)\s+)*",
                _p + r"ionice\b\s*(?:(?:-[cn]\s*\S+|"
                r"--(?:class|level)(?:=|\s+)\S+|-[A-Za-z]+|"
                r"--)\s+)*",
                _p + r"chrt\b\s*(?:(?:-[A-Za-z]+|"
                r"--[A-Za-z-]+(?:=\S+)?|--)\s+)*"
                r"(?:(?:[0-9]+|\$[^\s]+)\s+)?",
                # flock 文件在 -c 之前（flock /tmp/lock
                # -c cmd）此前只认 flock -c 整段逃逸
                # （R29 架构）。
                _p + r"flock\b\s+(?:(?:-w\s*\S+|"
                r"--wait(?:=|\s+)\S+|-[A-Za-z]+|"
                r"--[A-Za-z-]+(?:=\S+)?|--)\s+)*"
                r"(?:[^\s;|&]+\s+)?-c\s+",
                _p + r"flock\b\s+(?:(?:-w\s*\S+|"
                r"--wait(?:=|\s+)\S+|-[A-Za-z]+|--)\s+)*"
                r"[^\s;|&]+\s+",
                _p + r"unshare\b\s*(?:(?:-[Rw]\s*\S+|"
                r"--(?:root|wd|map-user|map-group|setuid|"
                r"setgid|kill-child|mount-proc)(?:=|\s+)\S+|"
                r"-[A-Za-z]+|--[A-Za-z-]+(?:=\S+)?|--)\s+)*",
                _p + r"nsenter\b\s*(?:(?:-[tSG]\s*\S+|"
                r"--(?:target|setuid|setgid|wd)(?:=|\s+)\S+|"
                r"-[A-Za-z]+|--[A-Za-z-]+(?:=\S+)?|--)\s+)*",
                _p + r"prlimit\b\s*(?:(?:--[A-Za-z-]+=\S+|"
                r"--verbose|--)\s+)*",
                # setarch 选项可在 arch 之后
                # （setarch x86_64 -R cmd，R29 可靠性）。
                _p + r"setarch\b\s+(?:(?:-[A-Za-z]+|"
                r"--[A-Za-z0-9-]+(?:=\S+)?|--)\s+)*"
                r"(?:(?:x86_64|i[3-6]86|aarch64|arm\w*|"
                r"ppc64\w*|s390x|riscv64|mips\w*|sparc\w*|"
                r"alpha|hppa\w*|ia64|loongarch64)\s+)?"
                r"(?:(?:-[A-Za-z]+|"
                r"--[A-Za-z0-9-]+(?:=\S+)?|--)\s+)*",
                _p + r"linux(?:32|64)\b\s*(?:(?:-[A-Za-z]+|"
                r"--[A-Za-z-]+|--)\s+)*",
                _p + r"pkexec\b\s*(?:(?:--user(?:=|\s+)\S+|"
                r"--[A-Za-z-]+|--)\s+)*",
                _p + r"runuser\b\s+(?:(?:-[ugGs]\s*\S+|"
                r"--(?:user|group|supp-group|shell)"
                r"(?:=|\s+)\S+|-[A-Za-z]+|--)\s+)*"
                r"(?:[A-Za-z_][A-Za-z0-9_-]*\s+"
                r"(?=-c\b|--\s))?"
                r"(?:-c\s+|--command(?:=|\s+))?",
                _p + r"su\b\s*(?:(?:-s\s*\S+|"
                r"--shell(?:=|\s+)\S+|-[A-Za-z]+|-|--)\s+)*"
                r"(?:[A-Za-z_][A-Za-z0-9_-]*\s+"
                r"(?=-c\b|--\s|\$))?"
                r"(?:-c\s+|--command(?:=|\s+))?",
                _p + r"watch\b\s+(?:(?:-n\s*\S+|"
                r"--interval(?:=|\s+)\S+|-d\S*|"
                r"--differences(?:=\S+)?|-[A-Za-z]+|--)\s+)*",
                _p + r"script\b\s+(?:(?:-[A-Za-z]*c[A-Za-z]*\s+|"
                r"--command(?:=|\s+))|"
                r"(?:-[A-Za-z]+|--[A-Za-z-]+(?:=\S+)?|--)\s+)*",
                _p + r"systemd-run\b\s*(?:(?:-[pE]\s*\S+|"
                r"--(?:unit|property|setenv|working-directory|"
                r"uid|gid|description|slice|machine|host|"
                r"on-[A-Za-z-]+|timer-property|path-property|"
                r"socket-property|service-type|root-directory)"
                r"(?:=|\s+)\S+|--[A-Za-z-]+(?:=\S+)?|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"xargs\b\s*(?:(?:-[InPdELsa]\s*\S+|"
                r"--(?:replace|delimiter|eof|max-args|max-lines|"
                r"max-procs|max-chars|arg-file)(?:=|\s+)\S+|"
                r"-[A-Za-z0-9]+|--[A-Za-z-]+(?:=\S+)?|--)\s+)*",
                # exec 后跟重定向是持久重定向不是
                # wrapper（exec >>$f，R29 架构），
                # 只在后跟命令词时剥。
                _p + r"exec\b\s*(?:(?:-a\s*\S+|-[cl]+|--)\s+)*"
                r"(?=[A-Za-z_$/\"'])",
                _p + r"command\b\s*(?:(?:-p|--)\s+)*",
                _p + r"time\b\s*(?:(?:-[of]\s*\S+|"
                r"--(?:output|format)(?:=|\s+)\S+|-[A-Za-z]+|"
                r"--[A-Za-z-]+(?:=\S+)?|--)\s+)*",
                _p + r"coproc\b\s*"
                r"(?:[A-Za-z_][A-Za-z0-9_]*\s+(?=[{(]))?",
                # parallel 无参长选项贪吃下一 token
                # （--will-cite $y 被当实参吞掉，R29
                # 可靠性）：带参长/短选项消费实参，
                # 无参选项只消费自身。
                _p + r"parallel\b\s*(?:(?:"
                r"--(?:jobs|max-args|max-procs|max-lines|"
                r"max-chars|delimiter|colsep|tagstring|"
                r"halt|timeout|delay|retries|sshlogin|"
                r"sshloginfile|workdir|env|joblog|results|"
                r"header|arg-file|arg-sep|arg-file-sep|"
                r"block|recstart|recend|regexp|"
                r"compress-program|transferfile|return|"
                r"basefile|load|memfree|nice|trim|rpl|"
                r"parens|slf|sshdelay|trc|tmuxpane|"
                r"total-jobs|replace|eof|halt-on-error|"
                r"max-fail|ssh|cat|bf|files|results)"
                r"(?:=\S+|\s+\S+)|"
                r"--[A-Za-z-]+(?:=\S+)?|"
                r"-[A-Za-z]*[jndSaIELPls]\S+|"
                r"-[A-Za-z]*[jndSaIELPls]\s+\S+|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"chroot\b\s+(?:(?:--[A-Za-z-]+"
                r"(?:=\S+|\s+\S+)?|-[A-Za-z]+|--)\s+)*"
                r"[^\s;|&]+\s+",
                # strace/ltrace 单字母无参选项吞命令词
                # （strace -f $y 的 $y 被当 -f 实参，
                # R29 可靠性）：短簇按尾字是否带参区分，
                # valgrind 长选项以 = 带参为主。
                _p + r"strace\b\s*(?:(?:"
                r"--(?:output|trace|string-limit|user|"
                r"attach|columns|kill|debug|trace-path|"
                r"trace-fds|status|inject|fault|abbrev|"
                r"syscall-limit)(?:=\S+|\s+\S+)|"
                r"--[A-Za-z-]+(?:=\S+)?|"
                r"-[A-Za-z]*[eopsuabEIPSUX]\S+|"
                r"-[A-Za-z]*[eopsuabEIPSUX]\s+\S+|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"ltrace\b\s*(?:(?:"
                r"--(?:output|library|symbol|indent|"
                r"align|output-separator|debug|filter|"
                r"user|attach|string-limit)"
                r"(?:=\S+|\s+\S+)|"
                r"--[A-Za-z-]+(?:=\S+)?|"
                r"-[A-Za-z]*[eopsuaAxlD]\S+|"
                r"-[A-Za-z]*[eopsuaAxlD]\s+\S+|"
                r"-[A-Za-z]+|--)\s+)*",
                _p + r"valgrind\b\s*(?:(?:"
                r"--[A-Za-z-]+(?:=\S+)?|-[A-Za-z]+|"
                r"--)\s+)*",
                _p + r"setpriv\b\s*(?:(?:--[A-Za-z-]+"
                r"(?:=\S+|\s+\S+)?|-[A-Za-z]+|--)\s+)*",
                _p + r"sg\b\s+(?:[^\s;|&]+\s+)?"
                r"(?:-c\s+)?",
                _p + r"capsh\b\s*(?:(?:--[A-Za-z-]+"
                r"(?:=\S+)?|-[A-Za-z]+|--)\s+)*"
                r"(?:--\s+)?(?:-c\s+)?",
                _p + r"(?:busybox|toybox|fakeroot|fakechroot|"
                r"proot|eatmydata|proxychains|torsocks|"
                r"firejail|catchsegv)\b\s*"
                r"(?:(?:-[A-Za-z]+|--[A-Za-z-]+(?:=\S+)?|"
                r"--)\s+)*",
                # docker/podman run|exec 镜像/容器后才是
                # 命令（docker run -e FOO=bar alpine $y，
                # R29 可靠性）；ssh 主机后才是命令。
                _p + r"(?:docker|podman|nerdctl)\b\s+"
                r"(?:run|exec|create)\b\s+"
                r"(?:(?:--(?:env|volume|publish|name|"
                r"workdir|user|network|platform|"
                r"entrypoint|mount|label|add-host|dns|"
                r"memory|cpus|hostname|expose|link|"
                r"restart|runtime|security-opt|cap-add|"
                r"cap-drop|device|group-add|health-cmd|"
                r"ip|mac-address|pull|stop-timeout|"
                r"sysctl|tmpfs|ulimit|volumes-from|"
                r"env-file|iidfile|cidfile|detach-keys|"
                r"log-driver|log-opt|storage-opt|"
                r"annotation|arch|os|variant|secret|"
                r"config|network-alias|domainname|"
                r"dns-option|dns-search|extra-host|gpus|"
                r"namespace|image|container|context|"
                r"host|config-dir|log-level)"
                r"(?:=\S+|\s+\S+)|"
                r"--[A-Za-z-]+(?:=\S+)?|"
                r"-[A-Za-z]*[evpwulmha]\S+|"
                r"-[A-Za-z]*[evpwulmha]\s+\S+|"
                r"-[A-Za-z]+|--)\s+)*"
                r"[^\s;|&]+\s+",
                _p + r"ssh\b\s+(?:(?:"
                r"-[A-Za-z]*[piloFJbcmSWDLeIQB]\S+|"
                r"-[A-Za-z]*[piloFJbcmSWDLeIQB]\s+\S+|"
                r"-[A-Za-z0-9]+|--)\s+)*"
                r"[^\s;|&]+\s+",
                _p + r"(?:builtin|eval|nohup)\b\s*",
                r"(?:then|do|else|elif|if|while|until)\b\s*",
            ]
            if strip_env:
                _pats.append(
                    _p + r"env\b\s*(?:(?:-[uC]\s*\S+|"
                    r"--(?:unset|chdir)(?:=|\s+)\S+|"
                    r"-[A-Za-z0-9]+|--[A-Za-z-]+(?:=\S+)?|"
                    r"--)\s+)*-S\s+")
                _pats.append(
                    _p + r"env\b\s*(?:(?:-[uCS]\s*\S+|"
                    r"--(?:unset|chdir|split-string)"
                    r"(?:=|\s+)\S+|-[A-Za-z0-9]+|"
                    r"--[A-Za-z-]+(?:=\S+)?|--)\s+)*"
                    r"(?:[A-Za-z_][A-Za-z0-9_]*=[^\s]*\s+)*")
            for _pat in _pats:
                _m = re.match(_pat, rest)
                if _m and _m.end() > 0:
                    return rest[_m.end():].lstrip()
            return None

        def _strip_command_prefix(s: str,
                                    strip_env: bool = False) -> str:
            """剥命令位置前缀找段首真命令（R27/R28 双席）：
            wrapper 剥离表是命令位置文法的子集时，
            ! export / case … *) export / f() { export /
            while/until/elif export 整段逃逸（bash 实测
            真导出）；带参 wrapper（timeout 5 / nice -n 5 /
            sudo -u ci / stdbuf -oL / taskset -c 0）剥离
            不消费实参时命令位置停在实参上（R28）。
            剥 YAML 前缀、复合命令关键字、wrapper 及其
            参数、前置赋值、括号/花括号/否定、case
            模式头与函数定义头，循环到真命令为止；
            echo 'then export …' 的 then 在 echo 参数
            位、不在段首，不剥不误报。"""
            rest = re.sub(r"^\s*(?:-\s+)?(?:run:\s*)?", "", s)
            while True:
                _w = _consume_wrapper(rest, strip_env)
                if _w is not None:
                    rest = _w
                    continue
                m = re.match(
                        r"function\s+[A-Za-z_][A-Za-z0-9_-]*"
                        r"\s*(?:\(\s*\))?\s*", rest) \
                    or re.match(
                        r"[A-Za-z_][A-Za-z0-9_-]*\s*"
                        r"\(\s*\)\s*", rest) \
                    or re.match(
                        r"case\b[^;|&]*?\bin\b[^;|&]*?\)\s*",
                        rest) \
                    or re.match(r"[^\s;|&(){}=]+\s*\)\s*", rest) \
                    or re.match(
                        r"[A-Za-z_][A-Za-z0-9_]*=[^\s]*\s+",
                        rest) \
                    or re.match(r"[{\(\[!]\s*", rest)
                if not m:
                    return rest
                rest = rest[m.end():].lstrip()

        def _sed_writes(args: str) -> bool:
            """sed 写面（R28/R29 双席）：-i 原地改、
            w/W 写命令、s///w 旗标、e 执行命令、
            -f 脚本文件（内容不可核实）都写/执行；
            只认 -i 时 sed -n 'w /tmp/f' 整段逃逸。"""
            if re.search(r"(?:^|\s)-[A-Za-z]*i(?:\.|\s|$)|"
                         r"--in-place|(?:^|\s)-[A-Za-z]*f\b|"
                         r"--file(?:=|\s)", args):
                return True
            if re.search(r"(?:^|[/\s;{'\";])[wW](?:\s+\S|/\S)",
                         args):
                return True
            if re.search(r"(?:^|[/\s;{'\";])e\s+\S", args):
                return True
            # 带地址的 w/W/e 命令（R30 双席）：sed -n
            # '1w /tmp/f' / '1,2w' / '$w' / '1!w' /
            # '/re/w file' 地址前缀不在裸 w 形态集，
            # 纯地址形整段逃逸（bash 实测真写入）。
            # 地址文法：行号/$/正则（/…/ 与 \%…% 分隔）
            # 可带 ,第二地址 与 ! 否定，命令后须跟
            # 文件名（空白分隔或 w/path 无空格形）。
            # GNU 步进地址 first~step 与替代分隔符
            # \#…# 同属地址文法（R31 双席）：'1~2w' /
            # '\#OFF#w' / 'p;1w'（分号分隔的地址命令，
            # 管道 tail 截断须引号感知，见
            # _pipe_write_after）换拼写整段逃逸。
            for _delim in ("", "#", "%", "@", "!", "|",
                           ":", ";", ","):
                _alt = (r"|\\" + re.escape(_delim) +
                        r"(?:\\.|[^" + re.escape(_delim) +
                        r"])*" + re.escape(_delim)
                        if _delim else "")
                _addr = (r"(?:\d+(?:~\d+)?|\$|"
                         r"/(?:\\.|[^/])*/" + _alt + r")")
                if re.search(
                        r"(?:^|[\s;{'\"])" + _addr +
                        r"(?:\s*,\s*(?:\+?\d+|~\d+|" +
                        _addr + r"))?\s*!?\s*[wWe]"
                        r"(?:\s+\S|/\S)", args):
                    return True
            # s<delim>...<delim>...<delim>flags 含 w
            for _m in re.finditer(
                    r"s([^A-Za-z0-9\s\\])"
                    r"(?:\\.|(?!\1).)*\1"
                    r"(?:\\.|(?!\1).)*\1"
                    r"([A-Za-z0-9]*)", args):
                if "w" in _m.group(2):
                    return True
            return False

        def _awk_writes(rest: str, args: str) -> bool:
            return bool(
                ">>" in rest
                or re.search(r"\b(?:print|printf)\b[^}]*>",
                             rest)
                or "system(" in rest
                or re.search(r"-i\s+inplace|--in-place|"
                             r"(?:^|\s)-[A-Za-z]*f\b|"
                             r"--file(?:=|\s)", args))

        def _stdin_src(tok: str) -> bool:
            """stdin 源身份 canonical（R30 可靠性，
            R33 抽单源供 sink 面同调）：cp "/dev/stdin"
            / cp /dev/./stdin / cp //dev/stdin /
            cp /proc/thread-self/fd/0 / cp /dev/fd/../stdin
            与明文 /dev/stdin 同一文件，只按字面 token
            认源换拼写即整段绕过。token 先走词值归一
            （/dev/st''din / "/dev"/stdin /
            ${x:-/dev/stdin} 运行时词值正是 /dev/stdin）
            再路径归一（折叠 // 与 ./..）判身份；
            /proc/$BASHPID/fd/0 是当前 bash 的 stdin
            同口径。"""
            t = shell_norm(tok).strip("\"'")
            if t == "-":
                return True
            if not t.startswith("/"):
                return False
            parts = []
            for _seg in t.split("/"):
                if _seg in ("", "."):
                    continue
                if _seg == "..":
                    if parts:
                        parts.pop()
                    continue
                parts.append(_seg)
            return "/" + "/".join(parts) in (
                "/dev/stdin", "/dev/fd/0",
                "/proc/self/fd/0",
                "/proc/thread-self/fd/0",
                "/proc/$BASHPID/fd/0",
                "/proc/${BASHPID}/fd/0")

        def _tr_expand_set(_set: str) -> str:
            # tr 字符集展开（R35 可靠性）：a-zA-Z /
            # [:lower:] / 转义与上游判定同口径，
            # 只认大小写变换时 rot13 整段逃逸。
            for _cls, _rng in (
                    ("[:lower:]", "a-z"),
                    ("[:upper:]", "A-Z"),
                    ("[:digit:]", "0-9"),
                    ("[:alpha:]", "a-zA-Z"),
                    ("[:alnum:]", "a-zA-Z0-9"),
                    ("[:space:]", " \t\n\r")):
                _set = _set.replace(_cls, _rng)
            _out, _i = [], 0
            _esc = {"n": "\n", "t": "\t", "r": "\r",
                    "\\": "\\", "-": "-"}
            while _i < len(_set):
                if _set[_i] == "\\" and _i + 1 < len(_set):
                    _out.append(_esc.get(_set[_i + 1],
                                         _set[_i + 1]))
                    _i += 2
                    continue
                if _i + 2 < len(_set) and \
                        _set[_i + 1] == "-" and \
                        ord(_set[_i]) <= ord(_set[_i + 2]):
                    _out.extend(chr(_c) for _c in range(
                        ord(_set[_i]),
                        ord(_set[_i + 2]) + 1))
                    _i += 3
                    continue
                _out.append(_set[_i])
                _i += 1
            return "".join(_out)

        def _xform_descs(_text: str):
            """sink 变换族描述（R35 可靠性）：rev /
            base64 -d / tr 通用映射 / xxd -r /
            sed y·s 变换上游文本后落盘，上游判定
            按原文时编码形态整段逃逸。描述与上游
            文本配对应用，不与普通 sink 混判
            （rev 上游经 cat 落盘不是赋值）。"""
            _descs = []
            for _seg in _split_shell_segs(_text) \
                    if "_split_shell_segs" in dir() else [_text]:
                pass
            for _m in re.finditer(
                    r"(?:^|[\s;|&({!])(?:/\S+/)?"
                    r"(rev|base64|base32|basenc|xxd|tr|"
                    r"sed|gsed|dd|cut|tail|head|grep|"
                    r"egrep|fgrep|openssl|awk|gawk|mawk)"
                    r"\b([^\n;|&]*)",
                    _text):
                _cmd, _args = _m.group(1), _m.group(2)
                if _cmd == "rev":
                    _descs.append(("rev", None))
                elif _cmd in ("base64", "base32"):
                    if re.search(
                            r"(?:^|\s)(?:-[A-Za-z]*[dD]"
                            r"[A-Za-z]*|--decode)\b", _args):
                        _descs.append(
                            ("b64" if _cmd == "base64"
                             else "b32", None))
                elif _cmd == "basenc":
                    # basenc 同义解码（R36 可靠性）：
                    # basenc --base64 -d 与 base64 -d
                    # 同语义，变换集只认 base64 名
                    # 换命令名整段逃逸。
                    if re.search(
                            r"(?:^|\s)(?:-[A-Za-z]*[dD]"
                            r"[A-Za-z]*|--decode)\b",
                            _args):
                        if "--base32hex" in _args:
                            _descs.append(("b32hex", None))
                        elif "--base32" in _args:
                            _descs.append(("b32", None))
                        elif "--base16" in _args:
                            _descs.append(("hex", None))
                        elif "--z85" in _args:
                            _descs.append(("z85", None))
                        else:
                            _descs.append(("b64", None))
                elif _cmd == "dd":
                    # dd conv 大小写变换（R36 可靠性）：
                    # dd conv=ucase 自带变换落盘，
                    # sink 只认 dd 消费 stdin、上游
                    # 按原文判定整段逃逸。
                    _conv = re.search(
                        r"\bconv=([A-Za-z,]+)", _args)
                    if _conv:
                        _cs = _conv.group(1).split(",")
                        if "ucase" in _cs:
                            _descs.append(
                                ("upper", None))
                        if "lcase" in _cs:
                            _descs.append(
                                ("lower", None))
                        if "swab" in _cs:
                            _descs.append(
                                ("swab", None))
                elif _cmd == "cut":
                    # cut 字段/字符切分变换（R36 可靠
                    # 性）：echo XKUN…=OFF | cut -c2-
                    # 直管道切掉前缀正是赋值行，函数
                    # sink 面认 cut、直管道变换面
                    # 不认整段逃逸。
                    _words = [shell_norm(_w).strip("\"'")
                              for _w in
                              _shell_words(_args)]
                    _mode, _spec, _delim = None, None, "\t"
                    _comp, _wi = False, 0
                    while _wi < len(_words):
                        _w = _words[_wi]
                        if re.fullmatch(
                                r"[;|&()<>]+", _w):
                            break
                        if _w.startswith("-d") and \
                                _w != "-d":
                            _delim = _w[2:3]
                        elif _w == "-d":
                            if _wi + 1 < len(_words):
                                _wi += 1
                                _delim = _words[_wi]
                        _cm2 = re.fullmatch(
                            r"-([cbf])(.+)?", _w)
                        if _cm2 and _cm2.group(1) in \
                                "cbf":
                            _mode = _cm2.group(1)
                            if _cm2.group(2):
                                _spec = _cm2.group(2)
                            elif _wi + 1 < len(_words):
                                _wi += 1
                                _spec = _words[_wi]
                        elif _w.startswith(
                                ("--characters=",
                                 "--bytes=",
                                 "--fields=")):
                            _mode = _w[2]
                            _spec = _w.split("=", 1)[1]
                        elif _w in ("--characters",
                                    "--bytes",
                                    "--fields"):
                            _mode = _w[2]
                            if _wi + 1 < len(_words):
                                _wi += 1
                                _spec = _words[_wi]
                        elif _w.startswith(
                                "--delimiter="):
                            _delim = _w.split("=", 1)[1]
                        elif _w == "--complement":
                            _comp = True
                        elif _w == "-s" or \
                                _w == "--only-delimited":
                            pass
                        _wi += 1
                    if _mode in ("c", "b", "f") and \
                            _spec:
                        _descs.append(("cut", (
                            _mode, _spec, _delim,
                            _comp)))
                elif _cmd in ("tail", "head"):
                    # tail/head 截取变换（R36 同族）：
                    # tail -c +2 切前缀、head -c N
                    # 截尾与 cut 同语义。
                    _words = [shell_norm(_w).strip("\"'")
                              for _w in
                              _shell_words(_args)]
                    _spec, _wi = None, 0
                    while _wi < len(_words):
                        _w = _words[_wi]
                        _cm2 = re.fullmatch(
                            r"-([cn])(.+)?", _w)
                        if _cm2:
                            if _cm2.group(2):
                                _spec = (_cm2.group(1),
                                         _cm2.group(2))
                            elif _wi + 1 < len(_words):
                                _wi += 1
                                _spec = (_cm2.group(1),
                                         _words[_wi])
                        elif _w.startswith(
                                ("--bytes=", "--lines=")):
                            _spec = (_w[2],
                                     _w.split("=", 1)[1])
                        _wi += 1
                    if _spec:
                        _descs.append((
                            _cmd, _spec))
                elif _cmd in ("grep", "egrep", "fgrep"):
                    # grep -o 提取变换（R36 同族）：
                    # grep -o 'KUN.*' 从带前缀行
                    # 提取赋值段落盘。
                    _words = [shell_norm(_w).strip("\"'")
                              for _w in
                              _shell_words(_args)]
                    _only = any(
                        re.fullmatch(
                            r"-[A-Za-z]*o[A-Za-z]*", _w)
                        or _w == "--only-matching"
                        for _w in _words)
                    if _only:
                        _pats = [_w for _w in _words
                                 if not _w.startswith("-")
                                 and not re.fullmatch(
                                     r"[;|&()<>]+", _w)]
                        if _pats:
                            _descs.append((
                                "grepo", _pats[0]))
                elif _cmd == "openssl":
                    if "base64" in _args and re.search(
                            r"(?:^|\s)-[dD]\b", _args):
                        _descs.append(("b64", None))
                elif _cmd == "xxd":
                    if re.search(r"(?:^|\s)-[A-Za-z]*r",
                                 _args):
                        _descs.append(("hex", None))
                elif _cmd == "tr":
                    _words = [shell_norm(_w).strip("\"'")
                              for _w in _shell_words(_args)]
                    _sets, _del = [], False
                    for _w in _words:
                        if re.fullmatch(r"[;|&()<>]+", _w):
                            break
                        if _w.startswith("-") and \
                                _w != "-" and not _sets:
                            if "d" in _w:
                                _del = True
                            continue
                        _sets.append(_w)
                    if _del and _sets:
                        _descs.append(
                            ("trdel",
                             _tr_expand_set(_sets[0])))
                    elif len(_sets) >= 2:
                        _descs.append(("tr", (
                            _tr_expand_set(_sets[0]),
                            _tr_expand_set(_sets[1]))))
                elif _cmd in ("sed", "gsed"):
                    for _ym in re.finditer(
                            r"y(.)((?:(?!\1).)+)\1"
                            r"((?:(?!\1).)+)\1", _args):
                        _descs.append(("tr", (
                            _tr_expand_set(_ym.group(2)),
                            _tr_expand_set(_ym.group(3)))))
                    for _sm in re.finditer(
                            r"s(.)((?:(?!\1).)+)\1"
                            r"((?:(?!\1).)*)\1"
                            r"([A-Za-z0-9]*)", _args):
                        _descs.append(("seds", (
                            _sm.group(2), _sm.group(3),
                            _sm.group(4))))
                elif _cmd in ("awk", "gawk", "mawk"):
                    if "toupper" in _args:
                        _descs.append(("upper", None))
                    if "tolower" in _args:
                        _descs.append(("lower", None))
            # tr 大小写与既有 _sink_upper 同口径并入
            if re.search(r"\btr\b[^\n;|&]*"
                         r"(?:a-z|\[:lower:\])[^\n;|&]*"
                         r"(?:A-Z|\[:upper:\])", _text):
                _descs.append(("upper", None))
            return list(dict.fromkeys(_descs))

        def _apply_xform(_desc, _text: str) -> str:
            _kind, _arg = _desc
            if _kind == "rev":
                return "\n".join(
                    _ln[::-1]
                    for _ln in _text.split("\n"))
            if _kind in ("b64", "b32", "b32hex",
                         "z85"):
                import base64 as _b64mod
                _out = []
                for _tok in re.findall(
                        r"[A-Za-z0-9+/=_-]{8,}", _text):
                    _t = _tok.strip()
                    try:
                        if _kind == "b64":
                            _pad = "=" * (-len(_t) % 4)
                            _out.append(_b64mod.b64decode(
                                _t + _pad,
                                validate=False).decode(
                                    "utf-8", "ignore"))
                        elif _kind == "z85":
                            _alpha = (
                                "0123456789abcdefghijklmnopqrstuvwxyz"
                                "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                ".-:+=^!/*?&<>()[]{}@%$#")
                            _raw = bytearray()
                            _tt = _t.rstrip("=")
                            for _i in range(
                                    0, len(_tt) - 4, 5):
                                _acc = 0
                                for _ch in _tt[_i:_i + 5]:
                                    _acc = _acc * 85 + \
                                        _alpha.index(_ch)
                                _raw += _acc.to_bytes(
                                    4, "big")
                            _out.append(bytes(_raw).decode(
                                "utf-8", "ignore"))
                        else:
                            _pad = "=" * (-len(_t) % 8)
                            _tt = _t.upper()
                            if _kind == "b32hex":
                                _tt = _tt.translate(
                                    str.maketrans(
                                        "0123456789"
                                        "ABCDEFGHIJKLMNOPQRSTUV",
                                        "ABCDEFGHIJKLMNOP"
                                        "QRSTUVWXYZ234567"))
                            _out.append(_b64mod.b32decode(
                                _tt + _pad).decode(
                                    "utf-8", "ignore"))
                    except Exception:
                        continue
                return "\n".join(_out)
            if _kind == "hex":
                _out = []
                for _tok in re.findall(
                        r"[0-9A-Fa-f]{16,}", _text):
                    if len(_tok) % 2:
                        _tok = _tok[:-1]
                    try:
                        _out.append(bytes.fromhex(
                            _tok).decode("utf-8",
                                         "ignore"))
                    except Exception:
                        continue
                return "\n".join(_out)
            if _kind == "tr":
                _src, _dst = _arg
                if not _src or not _dst:
                    return _text
                _map = {}
                for _i, _ch in enumerate(_src):
                    _map[ord(_ch)] = _dst[
                        min(_i, len(_dst) - 1)]
                return _text.translate(_map)
            if _kind == "trdel":
                return _text.translate(
                    {ord(_c): None for _c in _arg})
            if _kind == "seds":
                # sed s 正则语义（R36 同族）：
                # s/^X// 锚点/量词按正则算，
                # 字面 replace 查不到整段逃逸；
                # BRE \+\?\| 转 ERE 近似。
                _pat, _repl = _arg[0], _arg[1]
                _flags = _arg[2] if len(_arg) > 2 \
                    else ""
                _ere = _pat.replace(
                    "\\+", "+").replace(
                    "\\?", "?").replace(
                    "\\|", "|").replace(
                    "\\(", "(").replace(
                    "\\)", ")")
                _pyrepl = re.sub(
                    r"\\([1-9])", r"\\g<\1>",
                    _repl.replace("&", "\\g<0>"))
                try:
                    return re.sub(
                        _ere, _pyrepl, _text,
                        count=0 if "g" in _flags else 1,
                        flags=re.M)
                except Exception:
                    return _text.replace(_pat, _repl)
            if _kind == "swab":
                return "\n".join(
                    "".join(
                        _ln[_i + 1:_i + 2] +
                        _ln[_i:_i + 1]
                        for _i in range(
                            0, len(_ln), 2))
                    for _ln in _text.split("\n"))
            if _kind == "cut":
                _mode, _spec, _delim, _comp = _arg
                _delim = _delim or "\t"
                _idx = set()
                for _part in _spec.split(","):
                    _rm = re.fullmatch(
                        r"(\d*)-(\d*)", _part)
                    if _rm:
                        _lo = int(_rm.group(1) or 1)
                        _hi = int(_rm.group(2)) \
                            if _rm.group(2) else 100000
                        _idx.update(range(
                            _lo, min(_hi, 100000) + 1))
                    elif _part.isdigit():
                        _idx.add(int(_part))
                _out = []
                for _ln in _text.split("\n"):
                    if _mode == "f":
                        _fields = _ln.split(_delim)
                        _sel = [_fields[_i - 1]
                                for _i in sorted(_idx)
                                if 1 <= _i <=
                                len(_fields)]
                        if _comp:
                            _sel = [
                                _f for _i, _f in
                                enumerate(_fields, 1)
                                if _i not in _idx]
                        _out.append(_delim.join(_sel))
                    else:
                        _sel = "".join(
                            _ln[_i - 1]
                            for _i in sorted(_idx)
                            if 1 <= _i <= len(_ln))
                        if _comp:
                            _sel = "".join(
                                _ch for _i, _ch in
                                enumerate(_ln, 1)
                                if _i not in _idx)
                        _out.append(_sel)
                return "\n".join(_out)
            if _kind in ("tail", "head"):
                _unit, _spec = _arg
                try:
                    if _spec.startswith("+"):
                        _n = int(_spec[1:])
                        if _kind == "tail":
                            return _text[_n - 1:] \
                                if _unit == "c" else \
                                "\n".join(
                                    _text.split("\n")
                                    [_n - 1:])
                        return _text
                    _n = int(_spec.lstrip("-"))
                except ValueError:
                    return _text
                if _kind == "head":
                    return _text[:_n] \
                        if _unit == "c" else \
                        "\n".join(
                            _text.split("\n")[:_n])
                return _text[-_n:] if _unit == "c" \
                    else "\n".join(
                        _text.split("\n")[-_n:])
            if _kind == "grepo":
                try:
                    return "\n".join(
                        _m.group(0) for _m in
                        re.finditer(_arg, _text, re.M))
                except Exception:
                    return _text
            if _kind == "upper":
                return _text.upper()
            if _kind == "lower":
                return _text.lower()
            return _text

        def _xform_candidates(_descs, _text: str):
            """变换复合配对（R36 架构）：base64 -d |
            rev 两段变换复合后才是赋值行，只套
            一层描述整段逃逸。候选 = 单层 + 全序
            列复合（顺序与排列，上限 4 段防爆炸）；
            上游文本经任一候选变换成 strict 赋值
            即配对（编码文本本身含 OFF 赋值编码
            才触发，普通上游不误报）。"""
            _out = []
            _uniq = list(dict.fromkeys(_descs))
            for _d in _uniq:
                _out.append(_apply_xform(_d, _text))
            if len(_descs) >= 2:
                import itertools as _it
                _seqs = [tuple(_descs),
                         tuple(reversed(_descs))]
                if len(_descs) <= 3:
                    _seqs += list(
                        _it.permutations(_descs))
                for _seq in dict.fromkeys(_seqs):
                    _cur = _text
                    for _d in _seq:
                        _cur = _apply_xform(_d, _cur)
                    _out.append(_cur)
            return list(dict.fromkeys(_out))

        def _decode_escapes(_t: str,
                            _mode: str = "printf") -> str:
            """转义解码单源（R36 可靠性）：printf
            格式串 \\113 八进制、echo -e \\x4b、
            ${v@E} ANSI-C 转义运行时都解码成
            赋值行，判定只认字面 token 整段
            逃逸。printf/%b/@E 八进制 \\ooo
            （%b 另认 \\0ooo）、echo -e 八进制
            \\0ooo，口径按 bash 实测分开。"""
            _esc = {"n": "\n", "r": "\r", "t": "\t",
                    "a": "\a", "b": "\b", "e": "\x1b",
                    "E": "\x1b", "f": "\f", "v": "\v",
                    "\\": "\\", "'": "'", '"': '"',
                    "?": "?"}
            _out, _k = [], 0
            while _k < len(_t):
                if _t[_k] != "\\" or _k + 1 >= len(_t):
                    _out.append(_t[_k])
                    _k += 1
                    continue
                _e = _t[_k + 1]
                if _e == "c" and _mode in (
                        "echo", "b"):
                    break
                if _e in _esc:
                    _out.append(_esc[_e])
                    _k += 2
                    continue
                _m = re.match(r"x([0-9A-Fa-f]{1,2})",
                              _t[_k + 1:])
                if _m:
                    _out.append(chr(int(
                        _m.group(1), 16)))
                    _k += 2 + len(_m.group(1))
                    continue
                if _mode == "ansi":
                    _m = re.match(
                        r"u([0-9A-Fa-f]{1,4})",
                        _t[_k + 1:])
                    if _m:
                        _out.append(chr(int(
                            _m.group(1), 16)))
                        _k += 2 + len(_m.group(1))
                        continue
                    _m = re.match(
                        r"U([0-9A-Fa-f]{1,8})",
                        _t[_k + 1:])
                    if _m:
                        try:
                            _out.append(chr(int(
                                _m.group(1), 16)))
                        except ValueError:
                            pass
                        _k += 2 + len(_m.group(1))
                        continue
                if _mode == "echo":
                    _m = re.match(r"0([0-7]{1,3})",
                                  _t[_k + 1:])
                elif _mode == "b":
                    _m = re.match(
                        r"0([0-7]{1,3})|([0-7]{1,3})",
                        _t[_k + 1:])
                    if _m:
                        _out.append(chr(int(
                            _m.group(1) or
                            _m.group(2), 8) & 0xFF))
                        _k += 1 + len(_m.group())
                        continue
                else:
                    _m = re.match(r"([0-7]{1,3})",
                                  _t[_k + 1:])
                if _m:
                    _out.append(chr(int(
                        _m.group(1), 8) & 0xFF))
                    _k += 1 + len(_m.group())
                    continue
                _out.append("\\" + _e)
                _k += 2
            return "".join(_out)

        def _is_write_pipe_segment(seg: str) -> bool:
            """管道下一段是否写文件/执行 stdin（R28/R29）：
            写面只认 tee 时 echo … | cat >> $GITHUB_ENV /
            | dd of=$f / | sponge $f / printf … | sh
            整段逃逸；只认无 -c 解释器时 python3 -c /
            perl -e / node -e 读 stdin 落盘整段逃逸；
            install/cp/mv 以 /dev/stdin 为源落盘、sed
            w 写命令同族（R29 双席，bash 实测真写入）。
            管道段先剥 wrapper（含 env/timeout 带参）
            再按命令语义判定。解释器带代码参数按写面
            fail-closed：上游带 strict 赋值/超上界赋值
            形态时代码可读 stdin 写任意文件，纯打印
            上游不触发本判定（调用方口径）。tee/dd
            目标恰 /dev/null 不算写面。"""
            # xargs 是 wrapper 剥离表成员（xargs echo
            # 剥成 echo），回显落盘判定须在剥离前
            # 按原段认（R35 可靠性）。
            if re.search(r"(?:^|[\s;|&({!])xargs\b",
                         seg) and re.search(
                    r">>?(?!\s*(?:/dev/null\b|&[12]\b))",
                    seg) and re.search(
                    r"\b(?:echo|printf|cat)\b|\{\}",
                    seg):
                return True
            rest = _strip_command_prefix(
                seg.strip().lstrip("&").strip(),
                strip_env=True)
            _cm = re.match(
                r"/?(?:[A-Za-z0-9_.-]+/)*"
                r"([A-Za-z_][A-Za-z0-9_-]*)\b(.*)$",
                rest, re.S)
            if not _cm:
                return False
            cmd, args = _cm.group(1), _cm.group(2)
            _toks = [t for t in re.split(r"[\s;&|()<>]+", args)
                     if t]
            if cmd in ("tee", "sponge"):
                _tgts = [t for t in _toks
                         if not t.startswith("-")]
                return bool(_tgts) and any(
                    t != "/dev/null" for t in _tgts)
            if cmd == "dd":
                # dd 无 of= 靠重定向落盘（R35 双席）：
                # dd >> $f / dd status=none >> $f 消费
                # stdin 写文件，只认 of= 整段逃逸；
                # if=文件 不吃管道不算。
                _of = re.search(r"\bof=(\S+)", args)
                if _of:
                    return _of.group(1).strip("\"'") \
                        != "/dev/null"
                _if = re.search(r"\bif=(\S+)", args)
                if _if and not _stdin_src(
                        _if.group(1).strip("\"'")):
                    return False
                return bool(re.search(
                    r">>?(?!\s*(?:/dev/null\b|&[12]\b))",
                    args))
            if cmd == "cat":
                return bool(re.search(
                    r">>?(?!\s*(?:/dev/null\b|&[12]\b))",
                    args))
            if cmd in ("sh", "bash", "zsh", "dash", "ksh",
                       "python", "python3", "perl", "ruby",
                       "node", "php", "lua", "lua5.4",
                       "Rscript", "pwsh", "powershell",
                       "deno", "bun", "tclsh", "groovy"):
                return True
            if cmd in ("sed", "gsed"):
                if _sed_writes(args):
                    return True
                # sed 打印过滤器带重定向（R34 可靠性）：
                # sed -n p >> $f 消费 stdin 落盘，写面
                # 只认 w/e/-i 命令时过滤器族整段逃逸；
                # 带文件实参不吃管道不算。
                if not re.search(_REDIR_WRITE,
                                 _mask_quoted(seg)):
                    return False
                _stoks = _shell_words(args)
                _script, _operands, _si = 0, [], 0
                while _si < len(_stoks):
                    _st = _stoks[_si]
                    if re.fullmatch(r"[;|&()<>]+", _st):
                        break
                    if _st in ("-e", "--expression",
                               "-f", "--file"):
                        _script += 1
                        _si += 2
                        continue
                    if _st.startswith(
                            ("--expression=", "--file=")):
                        _script += 1
                        _si += 1
                        continue
                    if _st.startswith("-") and _st != "-":
                        if re.fullmatch(
                                r"-[A-Za-z]*[ef]", _st):
                            _script += 1
                            _si += 2
                        else:
                            _si += 1
                        continue
                    _operands.append(_st)
                    _si += 1
                return len(_operands) <= \
                    (0 if _script else 1)
            if cmd in ("awk", "gawk", "mawk"):
                return _awk_writes(rest, args)
            if cmd == "xargs":
                # xargs 回显落盘（R35 可靠性）：
                # xargs -I{} echo {} >> $f 把 stdin
                # 逐行回显写文件，写面名单只认
                # sh/tee 等整段逃逸。
                if re.search(
                        r"\b(?:sh|bash|tee|dd|sponge|"
                        r"python3?|perl|ruby|node|install|"
                        r"cp|mv)\b", args):
                    return True
                return bool(
                    re.search(
                        r">>?(?!\s*(?:/dev/null\b"
                        r"|&[12]\b))", args)
                    and re.search(
                        r"\b(?:echo|printf|cat)\b|\{\}",
                        args))
            if cmd in ("rev", "base64", "base32",
                       "xxd", "tac", "nl", "fold",
                       "expand", "unexpand"):
                # 变换过滤器带重定向落盘（R35 可靠性）；
                # 带文件实参不吃管道不算 sink。
                if not re.search(
                        r">>?(?!\s*(?:/dev/null\b"
                        r"|&[12]\b))", args):
                    return False
                _fw = _shell_words(args)
                _operands, _fi = [], 0
                while _fi < len(_fw):
                    _fw2 = _fw[_fi]
                    if re.fullmatch(r"[;|&()<>]+", _fw2):
                        break
                    if re.fullmatch(
                            r"\d*>>?|&>>?|>|>&|\d*>&",
                            _fw2):
                        _fi += 2
                        continue
                    if _fw2.startswith("-") and \
                            _fw2 != "-":
                        _fi += 1
                        continue
                    _operands.append(_fw2)
                    _fi += 1
                return all(_stdin_src(_t)
                           for _t in _operands)
            _readonly_pipe = (
                "grep", "egrep", "fgrep", "rg", "head",
                "tail", "wc", "uniq", "cut", "tr", "join",
                "paste", "comm", "diff", "cmp", "ls",
                "stat", "file", "du", "df", "jq", "yq",
                "xmllint", "sort")
            # uniq 第二实参落盘（R30 可靠性）：
            # uniq - $GITHUB_ENV / uniq /dev/stdin $f
            # 把 stdin 去重后写文件，只读名单按命令
            # 名放行整段逃逸（bash 实测真写入）。
            if cmd == "uniq":
                # uniq <&0 $f 显式 stdin 复制同口径
                # （R33 双席 sink fd 拼写）：fd 复制
                # token 被分词拆成 0，位置实参判定
                # 查不到 stdin 源整段逃逸。
                if re.search(r"(?:^|\s)0?<[>&]0\b", args):
                    _tgts = [t for t in _toks
                             if not t.startswith("-")
                             and t != "0"]
                    if _tgts and _tgts[-1].strip("\"'") \
                            != "/dev/null":
                        return True
                _pos, _i = [], 0
                while _i < len(_toks):
                    _t = _toks[_i]
                    if _t == "--":
                        _pos += _toks[_i + 1:]
                        break
                    if _t in ("-f", "-s", "-w",
                              "--skip-fields",
                              "--skip-chars",
                              "--check-chars"):
                        _i += 2
                        continue
                    if _t.startswith("-") and _t != "-":
                        _i += 1
                        continue
                    _pos.append(_t)
                    _i += 1
                if len(_pos) >= 2 and _stdin_src(_pos[0]) \
                        and _pos[1].strip("\"'") != \
                        "/dev/null":
                    return True
            # openssl -out 落盘（R30 架构）：openssl
            # enc/base64 -out $GITHUB_ENV 把 stdin
            # 写文件，输出选项集只认 sort/curl 的
            # -o 整段逃逸（无 cipher 时明文拷贝、
            # bash 实测真写入）；目标 /dev/null 除外。
            if cmd == "openssl":
                _om = re.search(
                    r"(?:^|\s)-out(?:=|\s+)(\S+)", args)
                if _om and _om.group(1).strip("\"'") \
                        != "/dev/null":
                    return True
            # 以 stdin 为源落盘（install/cp/mv/rsync
            # /dev/stdin $f）：命令语义集漏一族、换
            # 命令名即绕过，按 stdin 源 + 非只读判定。
            if cmd not in _readonly_pipe and any(
                    _stdin_src(_t) for _t in _toks):
                return True
            # 输出文件选项（sort -o / curl -o / wget -O
            # 等）：只读命令的 -o 语义不同（grep -o）
            # 已排除；sort 单独认 -o/--output。
            if cmd == "sort":
                return bool(re.search(
                    r"(?:^|\s)(?:-o|--output)(?:=|\s+\S)",
                    args)) or bool(re.search(
                    r">>?(?!\s*(?:/dev/null\b|&[12]\b))",
                    args))
            if cmd not in _readonly_pipe and re.search(
                    r"(?:^|\s)(?:-o|-O|--output|--out|"
                    r"--output-file|--output-document|"
                    r"--outfile)(?:=|\s+\S)", args):
                return True
            # 未知管道命令带重定向落盘同口径
            # （echo … | foo >> $f / foo >&3）
            return bool(re.search(
                r">>?(?!\s*(?:/dev/null\b|&[12]\b))", args))

        # stdout 写重定向运算符单源（R31 可靠性）：
        # &> / &>> 与 >> 同是落盘，exec 面认、复合/
        # 函数面不认时 fi &>> / f &>> 整段逃逸；
        # 2>> 是 stderr 不算，>&2/&1 与 /dev/null 除外，
        # >&3 是 exec 打开文件的 fd 同属写面。
        _REDIR_WRITE = (
            r"(?:&>>|&>(?!>)|1>>|1>(?!>)|"
            r"(?<![0-9])>>|>\||(?<![0-9])>(?![>])|"
            r">&(?:[3-9]|\$[A-Za-z_{]))"
            r"(?!\s*(?:/dev/null\b|&[12]\b))")

        def _mask_quoted(text: str) -> str:
            """引号内文本掩码（重定向判定用）：echo '>>'
            的 >> 是字面不是运算符；>> "/dev/null" 的
            目标字面保留供除外判定。"""
            out, i, n = [], 0, len(text)
            while i < n:
                ch = text[i]
                if ch in "'\"":
                    j = i + 1
                    while j < n and text[j] != ch:
                        if ch == '"' and text[j] == "\\":
                            j += 1
                        j += 1
                    inner = text[i + 1:j]
                    out.append(inner if inner == "/dev/null"
                               else " " * (j - i + 1))
                    i = j + 1
                    continue
                if ch == "\\" and i + 1 < n:
                    out.append("  ")
                    i += 2
                    continue
                out.append(ch)
                i += 1
            return "".join(out)

        def _split_shell_segs(text: str) -> list[str]:
            """复合体内逐条命令切分：换行（引号外）与
            ; | & 同是命令边界，体内 sed/dd/openssl
            等写语义逐条走 _is_write_pipe_segment
            同口径（R31 架构），只认重定向时体内
            sed w / dd of= / openssl -out 整段逃逸。"""
            lines, buf, in_s, in_d, i = [], "", False, False, 0
            while i < len(text):
                ch = text[i]
                if ch == "'" and not in_d:
                    in_s = not in_s
                elif ch == '"' and not in_s:
                    in_d = not in_d
                elif ch == "\\" and not in_s and \
                        i + 1 < len(text):
                    buf += text[i:i + 2]
                    i += 2
                    continue
                if ch == "\n" and not in_s and not in_d:
                    lines.append(buf)
                    buf = ""
                else:
                    buf += ch
                i += 1
            lines.append(buf)
            segs = []
            for ln in lines:
                segs.extend(split_commands(ln))
            return segs

        def _compound_chunk(tail: str):
            """管道进复合命令的配对 chunk（R31 架构）：
            收尾按嵌套深度与命令位置配对，体内
            echo done / echo fi 的 done/fi 是参数不
            截断；只取首个收尾词时其后重定向不在
            判定面整段逃逸。返回 (chunk, after) 或
            None（管道后不是复合命令）。"""
            _m = re.match(
                r"\s*\|&?\s*(?:time\s+|!\s*)?"
                r"(while|until|for|select|if|case|\{|\()",
                tail)
            if not _m:
                return None
            stack, cmd_pos = [], True
            in_s = in_d = False
            i, n = _m.start(1), len(tail)
            _closers = {"done": ("while", "until", "for",
                                  "select"),
                        "fi": ("if",), "esac": ("case",)}
            while i < n:
                ch = tail[i]
                if in_s:
                    if ch == "'":
                        in_s = False
                    i += 1
                    continue
                if in_d:
                    if ch == "\\":
                        i += 2
                        continue
                    if ch == '"':
                        in_d = False
                    i += 1
                    continue
                if ch == "\\":
                    i += 2
                    continue
                if ch == "'":
                    in_s = True
                    i += 1
                    continue
                if ch == '"':
                    in_d = True
                    i += 1
                    continue
                if ch == "#" and (i == 0 or
                                  tail[i - 1] in " \t\n;&|("):
                    while i < n and tail[i] != "\n":
                        i += 1
                    continue
                if ch.isalpha() or ch == "_":
                    j = i
                    while j < n and (tail[j].isalnum()
                                     or tail[j] in "_-"):
                        j += 1
                    word = tail[i:j]
                    if cmd_pos and tail[j:j + 1] != ":":
                        if word in ("while", "until", "if",
                                    "for", "select", "case"):
                            stack.append(word)
                            cmd_pos = word in ("while",
                                               "until", "if")
                        elif word in _closers:
                            if stack and stack[-1] in \
                                    _closers[word]:
                                stack.pop()
                                if not stack:
                                    return tail[:j], tail[j:]
                            cmd_pos = False
                        elif word in ("do", "then", "else",
                                      "elif", "time",
                                      "command", "builtin",
                                      "exec", "nohup",
                                      "coproc"):
                            cmd_pos = True
                        else:
                            cmd_pos = False
                    else:
                        cmd_pos = False
                    i = j
                    continue
                if ch == "{":
                    if cmd_pos and (i == 0 or
                                    tail[i - 1] != "$"):
                        stack.append("{")
                    cmd_pos = True
                elif ch == "}":
                    if stack and stack[-1] == "{":
                        stack.pop()
                        if not stack:
                            return tail[:i + 1], tail[i + 1:]
                    cmd_pos = False
                elif ch == "(":
                    if cmd_pos or (i > 0 and
                                   tail[i - 1] in "$<>=("):
                        stack.append("(")
                    cmd_pos = True
                elif ch == ")":
                    if stack and stack[-1] == "(":
                        stack.pop()
                        if not stack:
                            return tail[:i + 1], tail[i + 1:]
                    cmd_pos = True
                elif ch in ";|&\n!":
                    cmd_pos = True
                i += 1
            return tail, ""

        def _compound_pipe_write(tail: str) -> bool:
            """管道进复合命令的写面（R30 架构，R31
            补配对/体内语义）：echo … | while read;
            do echo done; echo "$l" >> $f; done 体内
            写面跨段，chunk 按嵌套配对整段判定，
            体内逐条命令走管道写面语义集（重定向/
            sed w/dd/openssl/uniq 同口径），收尾
            自带重定向（done &>> $f）同属写面；
            收尾后后续命令不算、纯打印不误报。"""
            _got = _compound_chunk(tail)
            if _got is None:
                return False
            chunk, after = _got
            if re.match(r"\s*(?:(?:\d+>>?|<\S*)\s*\S+"
                        r"\s+)*?" + _REDIR_WRITE, after):
                return True
            if re.search(_REDIR_WRITE, _mask_quoted(chunk)):
                return True
            return any(_is_write_pipe_segment(_seg)
                       for _seg in _split_shell_segs(chunk))

        def _group_redirect_write(text: str) -> bool:
            """组/复合收尾重定向单源（R30/R31）：
            } >> / done >> / fi &>> / esac >| 同族
            跨段写面，运算符集与 exec 面同口径。"""
            return bool(re.search(
                r"(?:^|\n|;)\s*(?:[})]|done|fi|esac)"
                r"\s*(?:(?:\d+>>?|<\S*)\s*\S+\s+)*?" +
                _REDIR_WRITE, text))

        def _shell_words(seg: str) -> list[str]:
            """shell 分词（引号/替换感知）：printf 格式串
            与实参按运行时词值取，格式串含空白不切碎；
            重定向运算符独立成词供实参终止判定。"""
            words, buf, in_s, in_d, i, n = [], "", False, False, 0, len(seg)
            def _flush():
                nonlocal buf
                if buf:
                    words.append(buf)
                    buf = ""
            while i < n:
                ch = seg[i]
                if in_s:
                    buf += ch
                    if ch == "'":
                        in_s = False
                    i += 1
                    continue
                if in_d:
                    buf += ch
                    if ch == "\\" and i + 1 < n:
                        buf += seg[i + 1]
                        i += 2
                        continue
                    if ch == '"':
                        in_d = False
                    i += 1
                    continue
                if ch == "'":
                    in_s = True
                    buf += ch
                    i += 1
                    continue
                if ch == '"':
                    in_d = True
                    buf += ch
                    i += 1
                    continue
                if ch == "\\" and i + 1 < n:
                    buf += seg[i:i + 2]
                    i += 2
                    continue
                if ch == "$" and seg[i + 1:i + 2] in ("{", "("):
                    _close = "}" if seg[i + 1] == "{" else ")"
                    _depth, j = 0, i + 1
                    while j < n:
                        if seg[j] == seg[i + 1]:
                            _depth += 1
                        elif seg[j] == _close:
                            _depth -= 1
                            if _depth == 0:
                                break
                        j += 1
                    buf += seg[i:j + 1]
                    i = j + 1
                    continue
                if ch in " \t\n":
                    _flush()
                    i += 1
                    continue
                if ch in ";|&()<>":
                    _flush()
                    j = i
                    while j < n and seg[j] in ";|&()<>":
                        j += 1
                    words.append(seg[i:j])
                    i = j
                    continue
                buf += ch
                i += 1
            _flush()
            return words

        def _printf_constructed(seg: str, fmt_vars=None,
                               want_v: bool = False):
            """printf 输出构造（R32 可靠性）：printf
            '%s=%s' KUN_STRICT_DEPS OFF 与 printf
            'KUN_%s=OFF' STRICT_DEPS 运行时输出正是
            赋值行，名字整段/分段落在实参位时只认
            格式串内名字整段逃逸。按 printf 语义拼
            格式串+实参（格式复用、%b/%q/%c/数值
            转换、位置参数、* 宽度）得输出文本，
            判定对输出算不对方言拼写算。-v 赋变量
            不是 stdout 输出，want_v 时返回 (变量名,
            构造值) 供去向判定（R33 双席 printf -v
            构造后 echo "$v" >> 整段逃逸），否则
            返回 None 交 printf -v 目标名判定。格式
            串为同文件字面赋值变量（fmt='%s=%s';
            printf "$fmt" …）按 fmt_vars 解析，格式
            槽只认字面时换拼写整段不进判定。"""
            _rest = _strip_command_prefix(seg.strip(),
                                          strip_env=True)
            _words = _shell_words(_rest)
            if not _words or _words[0].rsplit("/", 1)[-1] \
                    .strip("\"'") != "printf":
                return None
            _args = []
            for _w in _words[1:]:
                if re.fullmatch(r"[;|&()<>]+", _w) or \
                        re.fullmatch(r"\d*[<>]+&?\d*", _w):
                    break
                _args.append(shell_norm(_w))
            _i, _vname = 0, None
            while _i < len(_args):
                if _args[_i] == "--":
                    _i += 1
                    break
                if _args[_i] == "-v":
                    if not want_v or _i + 1 >= len(_args):
                        return None
                    # printf -v 引号落点（R44
                    # 双席）：printf -v 'a[0]' /
                    # "a[0]" 只认裸名整段逃逸；
                    # 落点名去引号归一。
                    _vname = _args[_i + 1] \
                        .replace("'", "") \
                        .replace('"', "")
                    _i += 2
                    continue
                _vm = re.fullmatch(r"-v(\S+)", _args[_i])
                if _vm:
                    if not want_v:
                        return None
                    _vname = _vm.group(1) \
                        .replace("'", "") \
                        .replace('"', "")
                    _i += 1
                    continue
                break
            if _i >= len(_args):
                return None
            _fmt, _vals = _args[_i], _args[_i + 1:]
            if fmt_vars:
                _fm = re.fullmatch(
                    r"\$\{?([A-Za-z_][A-Za-z0-9_]*)\}?",
                    _fmt)
                if _fm and _fm.group(1) in fmt_vars:
                    _fmt = fmt_vars[_fm.group(1)]
                else:
                    for _fn, _fv in fmt_vars.items():
                        _fmt = _fmt.replace(
                            "${" + _fn + "}", _fv).replace(
                            "$" + _fn, _fv)
            _esc = {"n": "\n", "r": "\r", "t": "\t",
                    "a": "\a", "b": "\b", "e": "\x1b",
                    "f": "\f", "v": "\v", "\\": "\\",
                    "'": "'", '"': '"', "?": "?"}
            def _unescape(_t, _stop_c=False):
                _out, _k = [], 0
                while _k < len(_t):
                    if _t[_k] == "\\" and _k + 1 < len(_t):
                        _e = _t[_k + 1]
                        if _stop_c and _e == "c":
                            break
                        if _e in _esc:
                            _out.append(_esc[_e])
                            _k += 2
                            continue
                        # printf 八进制 \\ooo 不带
                        # 前导 0（R36 可靠性）：
                        # printf '\\113…' 运行时
                        # 正是赋值行，只认 \\0ooo
                        # 整段逃逸；%b 另认 \\0ooo。
                        _m = re.match(
                            r"0([0-7]{1,3})|"
                            r"([0-7]{1,3})",
                            _t[_k + 1:]) \
                            if _stop_c else re.match(
                                r"([0-7]{1,3})",
                                _t[_k + 1:])
                        if _m:
                            _out.append(chr(int(
                                _m.group(1) or
                                _m.group(2), 8)
                                & 0xFF))
                            _k += 1 + len(_m.group())
                            continue
                        _m = re.match(r"x([0-9A-Fa-f]{1,2})",
                                      _t[_k + 1:])
                        if _m:
                            _out.append(chr(int(_m.group(1), 16)))
                            _k += 2 + len(_m.group(1))
                            continue
                        _out.append("\\" + _e)
                        _k += 2
                        continue
                    _out.append(_t[_k])
                    _k += 1
                return "".join(_out)
            _conv_re = re.compile(
                r"%(?:(\d+)\$)?[-+ #0']*"
                r"(\*|\d+)?(?:\.(\*|\d+))?"
                r"([a-zA-Z%])")
            if not _conv_re.search(_fmt):
                _out0 = _unescape(_fmt)
                return (_vname, _out0) if _vname else _out0
            _out, _pos = [], 0
            while True:
                _used = [0]
                def _next_arg(_idx=None):
                    if _idx is not None:
                        return _vals[_idx - 1] \
                            if 1 <= _idx <= len(_vals) else ""
                    _v = _vals[_pos + _used[0]] \
                        if _pos + _used[0] < len(_vals) else ""
                    _used[0] += 1
                    return _v
                _k = 0
                while _k < len(_fmt):
                    _m = _conv_re.match(_fmt, _k)
                    if _fmt[_k] == "%" and _m:
                        _spec = _m.group(4)
                        if _spec == "%":
                            _out.append("%")
                            _k = _m.end()
                            continue
                        if _m.group(2) == "*":
                            _next_arg()
                        if _m.group(3) == "*":
                            _next_arg()
                        _idx = int(_m.group(1)) \
                            if _m.group(1) else None
                        _v = _next_arg(_idx)
                        if _spec == "s":
                            _out.append(_v)
                        elif _spec == "b":
                            _out.append(_unescape(_v, True))
                        elif _spec == "q":
                            _out.append(_v)
                        elif _spec == "c":
                            _out.append(_v[:1])
                        elif _spec in "diouxX":
                            _out.append(_v if re.fullmatch(
                                r"-?\d+", _v or "") else "0")
                        elif _spec in "fFeEgGaA":
                            _out.append(_v if re.fullmatch(
                                r"-?[0-9.]+", _v or "")
                                else "0")
                        else:
                            _out.append(_v)
                        _k = _m.end()
                        continue
                    if _fmt[_k] == "\\" and _k + 1 < len(_fmt):
                        # 转义序列全长消费（R36）：
                        # %s\\113… 格式串带转换时
                        # 只吃 2 字符八进制/十六进制
                        # 尾巴变字面整段逃逸。
                        _em = re.match(
                            r"\\(?:x[0-9A-Fa-f]{1,2}|"
                            r"[0-7]{1,3}|.)",
                            _fmt[_k:])
                        _eseq = _em.group(0) \
                            if _em else _fmt[_k:_k + 2]
                        _out.append(_unescape(_eseq))
                        _k += len(_eseq)
                        continue
                    _out.append(_fmt[_k])
                    _k += 1
                if _used[0] == 0:
                    break
                _pos += _used[0]
                if _pos >= len(_vals):
                    break
            _joined = "".join(_out)
            return (_vname, _joined) if _vname else _joined

        def _constructed_hit(_out, mode: str) -> bool:
            if _out is None:
                return False
            if mode == "any":
                return "=" in _out
            if mode == "strict":
                return any(
                    _v.upper() != "ON" and not re.fullmatch(
                        r"\$\{?KUN_STRICT_DEPS"
                        r"(?::[-=?+][^}]*)?\}?", _v)
                    for _v in re.findall(
                        r"(?:^|[\n;])\s*(?:export\s+|"
                        r"declare\s+(?:-\w+\s+)*)?"
                        r"KUN_STRICT_DEPS\s*=\s*\"?\s*"
                        r"(\$\{[^}]+\}|[A-Za-z0-9_$-]+)",
                        _out))
            return any(
                _v.upper() != "ON"
                for _v in re.findall(
                    r"(?:^|[\n;])\s*(?:export\s+)?"
                    r"\$\{?[A-Za-z_][A-Za-z0-9_]*\}?"
                    r"\s*=\s*\"?\s*([A-Za-z0-9_-]+)",
                    _out))

        def _printf_output_hit(seg: str, mode: str,
                               fmt_vars=None) -> bool:
            return _constructed_hit(
                _printf_constructed(seg, fmt_vars), mode)

        def _literal_assigns(text: str):
            """同文件字面赋值（fmt='%s=%s' / declare
            fmt=…）：printf 格式串变量与构造值链的
            静态解析面，值含 $/命令替换不算字面。"""
            _out = []
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)=("
                    r"'[^']*'|\"[^\"]*\"|[^\s;|&]+)",
                    text):
                _val = shell_norm(_am.group(2)).strip("\"'")
                if "$" in _val or "`" in _val:
                    continue
                _out.append((_am.start(), _am.group(1),
                             _val))
            return _out

        def _fmt_vars_before(text: str, pos: int):
            # 格式串身份不只字面赋值（R34 可靠性）：
            # printf -v fmt "%s" "%s=%s" / fmt=$(printf
            # …) 构造出的格式串再 printf "$fmt" …，
            # 格式槽只认字面赋值变量整段逃逸；构造
            # 值按位置并入字面赋值同口径解析。
            _events = [(a, n, v) for a, n, v in
                       _literal_assigns(text) if a < pos]
            _lit = {}
            for _a, _n, _v in sorted(_events):
                _lit[_n] = _v
            for _pm in re.finditer(r"\bprintf\b", text):
                if _pm.start() >= pos:
                    continue
                _res = _printf_constructed(
                    text[_pm.start():], _lit,
                    want_v=True)
                if isinstance(_res, tuple):
                    _events.append((_pm.start(),
                                    _res[0], _res[1]))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"([A-Za-z_][A-Za-z0-9_]*)=\s*\"?\s*"
                    r"(?:\$\(|`)((?:[^()]|\([^()]*\))*)"
                    r"(?:\)|`)", text):
                if _am.start() >= pos:
                    continue
                _inner = _am.group(2)
                _pp = _inner.find("printf")
                if _pp < 0:
                    continue
                _out = _printf_constructed(
                    _inner[_pp:], _lit)
                if isinstance(_out, str):
                    _events.append((_am.start(),
                                    _am.group(1), _out))
            _vars = {}
            for _apos, _aname, _aval in sorted(_events):
                _vars[_aname] = _aval
            return _vars

        def _outer_fmt_for(text: str, seg: str):
            _pos = text.find(seg.strip()[:40]) \
                if seg.strip() else -1
            return _fmt_vars_before(
                text, _pos if _pos >= 0 else len(text))

        def _apply_param_op(_val: str, _op: str,
                            _lookup=None):
            """参数展开变换（R35 可靠性）：${v^^} /
            ${v,,} / ${v/on/OFF} / ${v#pre} /
            ${v%suf} / ${v:off:len} / ${v@U} 运行时
            值可由已知字面算出，构造判定只认原值
            时换展开拼写整段逃逸。未知 op 返回
            None（不冒充）。"""
            if _op == "@E":
                # ${v@E} ANSI-C 转义解码（R36
                # 可靠性）：v='\\x4b…' 后 @E
                # 运行时正是赋值行。
                return _decode_escapes(_val, "ansi")
            if _op == "@P":
                # ${v@P} prompt 展开：普通值恒等，
                # 值本身是赋值行时照抓。
                return _val
            if _op in ("^^", "@U"):
                return _val.upper()
            if _op in (",,", "@L"):
                return _val.lower()
            if _op == "^":
                return _val[:1].upper() + _val[1:]
            if _op == ",":
                return _val[:1].lower() + _val[1:]
            if _op.startswith("//"):
                _parts = _op[2:].split("/", 1)
                if len(_parts) == 2 and _parts[0]:
                    return _val.replace(_parts[0],
                                        _parts[1])
                return None
            if _op.startswith("/"):
                _parts = _op[1:].split("/", 1)
                if len(_parts) == 2 and _parts[0]:
                    return _val.replace(_parts[0],
                                        _parts[1], 1)
                return None
            if _op.startswith("##"):
                _pat = _op[2:]
                return _val[len(_pat):] \
                    if _val.startswith(_pat) else _val
            if _op.startswith("#"):
                _pat = _op[1:]
                return _val[len(_pat):] \
                    if _val.startswith(_pat) else _val
            if _op.startswith("%%"):
                _pat = _op[2:]
                return _val[:-len(_pat)] \
                    if _pat and _val.endswith(_pat) \
                    else _val
            if _op.startswith("%"):
                _pat = _op[1:]
                return _val[:-len(_pat)] \
                    if _pat and _val.endswith(_pat) \
                    else _val
            if _op.startswith(":"):
                _rest = _op[1:]
                if _rest[:1] in ("-", "=", "?", "+"):
                    if _rest[0] in ("-", "="):
                        return _val if _val else _rest[1:]
                    if _rest[0] == "+":
                        return _rest[1:] if _val else ""
                    return _val
                # 三元偏移 ${v:n>0?1:2} 的冒号是
                # 三元分隔不是长度分隔（R40 架构）：
                # 按 ? 深度切长度段。
                _nums, _depth, _cur = [], 0, ""
                for _ch in _rest:
                    if _ch == "?":
                        _depth += 1
                    elif _ch == ":" and _depth:
                        _depth -= 1
                    elif _ch == ":" and not _nums:
                        _nums.append(_cur); _cur = ""
                        continue
                    _cur += _ch
                _nums.append(_cur)
                # 标量切片偏移算术求值（R39 同族）：
                # ${v:n} / ${v:0+n} 只认字面整数
                # 整段逃逸；与偏移求值单源同口径，
                # 未知变量回 None 不冒充。
                _off = _arith_int(
                    _nums[0].strip() or "0",
                    _lookup or (lambda _n: None))
                _ln = _arith_int(
                    _nums[1].strip(),
                    _lookup or (lambda _n: None)) \
                    if len(_nums) > 1 and \
                    _nums[1].strip() else None
                if _off is None or (
                        len(_nums) > 1
                        and _nums[1].strip()
                        and _ln is None):
                    return None
                _sub = _val[_off:] if _off >= 0 \
                    else _val[_off:]
                return _sub[:_ln] if _ln is not None \
                    else _sub
            if _op[:1] in ("-", "=", "?", "+"):
                if _op[0] in ("-", "="):
                    return _val if _val else _op[1:]
                if _op[0] == "+":
                    return _op[1:] if _val else ""
                return _val
            return None

        def _arith_num(_t):
            """bash 算术字面量（R40 双席）：0x 十六进制/
            前导 0 八进制/base#n 只认十进制时
            i=0x0 下标、n=010 偏移换字面拼写整段
            逃逸。非法回 None 不冒充。"""
            _t = _t.strip()
            _sign = 1
            if _t[:1] in ("+", "-"):
                _sign = -1 if _t[0] == "-" else 1
                _t = _t[1:]
            try:
                if re.fullmatch(r"0[xX][0-9A-Fa-f]+", _t):
                    return _sign * int(_t, 16)
                if re.fullmatch(r"\d+#[0-9A-Za-z@_]+", _t):
                    _base, _digits = _t.split("#", 1)
                    _base = int(_base)
                    if not 2 <= _base <= 64:
                        return None
                    _val = 0
                    for _ch in _digits:
                        if _ch.isdigit():
                            _d = int(_ch)
                        elif "a" <= _ch <= "z":
                            _d = ord(_ch) - 87
                        elif "A" <= _ch <= "Z":
                            _d = ord(_ch) - 29 \
                                if _base > 36 else \
                                ord(_ch) - 55
                        elif _ch == "@":
                            _d = 62
                        else:
                            _d = 63
                        if _d >= _base:
                            return None
                        _val = _val * _base + _d
                    return _sign * _val
                if re.fullmatch(r"0[0-7]+", _t):
                    return _sign * int(_t, 8)
                if re.fullmatch(r"\d+", _t):
                    if len(_t) > 1 and _t[0] == "0":
                        return None
                    return _sign * int(_t)
            except ValueError:
                return None
            return None

        def _arith_int(_expr, _lookup, _overlay_out=None):
            """算术表达式求值单源（R38 双席，R40 补
            文法全集）：切片偏移/下标/赋值只认四则
            时，~n / n^0 / n<<1 / 三元 / 空格一元
            ${@: -n} / 十六进制字面换运算符拼写
            整段逃逸；赋值式 token 须先于单字符
            运算符匹配（R41：n=-2/n+=1 的 =/+=
            被单字符类吞掉整段逃逸）。
            _lookup(name)->int|None；
            未知/除零回 None 不冒充。"""
            if _expr is None:
                return None
            # token 化缓存（R45 双席）：循环
            # 模拟 2000 轮重解析同一 cond/step
            # 表达式，单形态扫描 >8s 形同挂死；
            # 剥壳/token 按表达式串缓存。
            _cache = getattr(
                _arith_int, "_tok_cache", None)
            if _cache is None:
                _cache = _arith_int._tok_cache = {}
            _hit = _cache.get(str(_expr))
            if _hit is not None:
                _e, _toks = _hit
                if _toks is None:
                    return None
                pass  # 落到下方求值，_e/_toks 已备
            if _hit is None:
                _e = str(_expr).strip().strip("\"'")
                # 算术展开包裹/数组元素原子（R43
                # 双席）：n+=$((-2)) / read n <<<
                # $((0-2)) / ${@:a[0]} 只认裸表达式/
                # 标量名整段逃逸；$(( ))/$[ ] 剥壳，
                # a[idx] 按元素键 lookup（下标先求值）。
                # 包裹剥壳迭代到不动点（R46
                # 双席）：$(( $((a[0])) )) /
                # $[ $[a[0]] ] / ${a[b[c[0]]]}
                # 同型嵌套包裹只剥一层整段逃逸；
                # 平衡扫描剥壳不设层数上限，
                # 超 16 层仍有壳回未知不放行。
                def _bal_end(_t, _pos, _o, _c):
                    _d = 0
                    for _j in range(_pos, len(_t)):
                        if _t[_j] == _o:
                            _d += 1
                        elif _t[_j] == _c:
                            _d -= 1
                            if _d == 0:
                                return _j
                    return -1
                for _ in range(16):
                    _e2, _j = [], 0
                    while _j < len(_e):
                        if _e[_j:_j + 3] == "$((":
                            _k = _bal_end(
                                _e, _j + 1, "(", ")")
                            if _k > _j + 2 and \
                                    _e[_k - 1] == ")":
                                _e2.append("(" + _e[
                                    _j + 3:_k - 1] + ")")
                                _j = _k + 1
                                continue
                        if _e[_j:_j + 2] == "$[":
                            _k = _bal_end(
                                _e, _j + 1, "[", "]")
                            if _k > _j + 1:
                                _e2.append("(" + _e[
                                    _j + 2:_k] + ")")
                                _j = _k + 1
                                continue
                        if _e[_j:_j + 2] == "${":
                            _k = _bal_end(
                                _e, _j + 1, "{", "}")
                            if _k > _j + 1 and re.fullmatch(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*"
                                    r"(\[.*\])?",
                                    _e[_j + 2:_k],
                                    re.S):
                                _e2.append(
                                    _e[_j + 2:_k])
                                _j = _k + 1
                                continue
                        _e2.append(_e[_j])
                        _j += 1
                    _e2 = "".join(_e2)
                    if _e2 == _e:
                        break
                    _e = _e2
                _e = re.sub(r"\$([A-Za-z_][A-Za-z0-9_]*)",
                            r"\1", _e)
                if not _e or not re.fullmatch(
                        r"[0-9A-Za-z_@#\[\]\s+\-*/%()<>!&|^~?:,=\"']+",
                        _e):
                    _cache[str(_expr)] = (_e, None)
                    return None
                # 分词手写平衡扫描（R46 双席）：
                # a[b[c[0]]] 两层嵌套下标正则
                # 只深一层整段逃逸；名字后下标
                # 按平衡括号整段入 token，层数
                # 不封顶，未知字符回未知。
                _toks, _j, _bad_tok = [], 0, False
                while _j < len(_e):
                    _ch = _e[_j]
                    if _ch.isspace():
                        _j += 1
                        continue
                    _nm = re.match(
                        r"0[xX][0-9A-Fa-f]+"
                        r"|\d+#[0-9A-Za-z@_]+|\d+",
                        _e[_j:])
                    if _nm:
                        _toks.append(_nm.group())
                        _j += _nm.end()
                        continue
                    _nm = re.match(
                        r"[A-Za-z_][A-Za-z0-9_]*",
                        _e[_j:])
                    if _nm:
                        _k = _j + _nm.end()
                        if _k < len(_e) and \
                                _e[_k] == "[":
                            _d, _k2 = 0, _k
                            while _k2 < len(_e):
                                if _e[_k2] == "[":
                                    _d += 1
                                elif _e[_k2] == "]":
                                    _d -= 1
                                    if _d == 0:
                                        break
                                _k2 += 1
                            if _k2 >= len(_e):
                                _bad_tok = True
                                break
                            _k = _k2 + 1
                        _toks.append(_e[_j:_k])
                        _j = _k
                        continue
                    _op_m = re.match(
                        r"<<=|>>=|\*\*|<<|>>|<=|>=|==|!="
                        r"|&&|\|\||\+\+|--|[-+*/%&|^]=|="
                        r"|[-+*/%()<>!&|^~?:,]",
                        _e[_j:])
                    if _op_m:
                        _toks.append(_op_m.group())
                        _j += _op_m.end()
                        continue
                    _bad_tok = True
                    break
                if _bad_tok:
                    _cache[str(_expr)] = (_e, None)
                    return None
                _cache[str(_expr)] = (_e, _toks)
            _i = [0]
            # 同表达式赋值落账（R42 双席）：
            # (n=-2,n) 逗号后读 n 只认旧值
            # 整段逃逸；赋值/++/-- 写 overlay，
            # 后续读先查 overlay（跨表达式
            # 仍不落账，登记不变）。
            # R45 双席：模拟状态持久——逗号
            # break 条件 ((n--,n<=-2)) 与逗号
            # 条件 x<9 的赋值只在单表达式
            # overlay 内、跨轮不落账，终值
            # 错位/条件恒真挂死；调用方传
            # _overlay_out 跨轮回写。
            _overlay = dict(_overlay_out) \
                if _overlay_out is not None else {}

            def _lk_ov(_name):
                if _name in _overlay:
                    return _overlay[_name]
                return _lookup(_name)

            def _peek():
                return _toks[_i[0]] if _i[0] < len(_toks) \
                    else None

            def _next():
                _t = _peek(); _i[0] += 1
                return _t

            def _atom():
                _t = _peek()
                if _t is None:
                    return None
                if _t == "(":
                    _i[0] += 1
                    _v = _comma()
                    if _peek() != ")":
                        return None
                    _i[0] += 1
                    return _v
                if _t in ("+", "-", "~", "!"):
                    _i[0] += 1
                    _v = _atom()
                    if _v is None:
                        return None
                    return {"+": _v, "-": -_v,
                            "~": ~_v,
                            "!": 0 if _v else 1}[_t]
                if _t in ("++", "--"):
                    _i[0] += 1
                    _name = _next()
                    if not _name or not re.fullmatch(
                            r"[A-Za-z_][A-Za-z0-9_]*",
                            _name):
                        return None
                    _v = _lk_ov(_name)
                    if _v is None:
                        return None
                    _overlay[_name] = _v + \
                        (1 if _t == "++" else -1)
                    return _overlay[_name]
                _i[0] += 1
                # token 分类按首字符（R45 双席）：
                # findall 已定形，逐 atom 正则
                # fullmatch 让 2000 轮模拟形同
                # 挂死；数字/名字/元素按首字符
                # 与 [ 分流同口径。
                if _t[0].isdigit():
                    _v = _arith_num(_t)
                elif (_t[0].isalpha()
                        or _t[0] == "_") \
                        and "[" not in _t:
                    # 赋值式偏移 ${@:n=-2} 同口径：
                    # 值按赋值后算，不落账不冒充
                    # 后续读（后续读仍按旧值，偏严
                    # 方向登记）。
                    if _peek() in (
                            "=", "+=", "-=", "*=", "/=",
                            "%=", "<<=", ">>=", "&=",
                            "|=", "^="):
                        _op = _next()
                        _r = _assign()
                        if _r is None:
                            return None
                        if _op == "=":
                            _overlay[_t] = _r
                            return _r
                        _base = _lk_ov(_t)
                        if _base is None:
                            _base = 0
                        _res = _apply_op(
                            _op[:-1], _base, _r)
                        if _res is not None:
                            _overlay[_t] = _res
                        return _res
                    _v = _lk_ov(_t)
                elif (_t[0].isalpha()
                        or _t[0] == "_") \
                        and "[" in _t:
                    _em = re.fullmatch(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\[(.+)\]", _t)
                    _iv = _arith_int(
                        _em.group(2), _lk_ov)
                    if _iv is None:
                        # 关联数组下标（R44 双席）：
                        # declare -A a; a[k]=-2 后
                        # ${@:a[k]} 下标按算术变量
                        # 求值未知整段逃逸；非算术
                        # 下标按字面键 lookup（引号
                        # 键同归一）。
                        _raw_k = _em.group(2) \
                            .strip().strip("\"'")
                        if not re.fullmatch(
                                r"[A-Za-z0-9_][\w.-]*",
                                _raw_k):
                            return None
                        _key = f"{_em.group(1)}" \
                            f"[{_raw_k}]"
                    else:
                        _key = f"{_em.group(1)}" \
                            f"[{_iv}]"
                    if _peek() in (
                            "=", "+=", "-=", "*=", "/=",
                            "%=", "<<=", ">>=", "&=",
                            "|=", "^="):
                        _op = _next()
                        _r = _assign()
                        if _r is None:
                            return None
                        if _op == "=":
                            _overlay[_key] = _r
                            return _r
                        _base = _lk_ov(_key)
                        if _base is None:
                            _base = 0
                        _res = _apply_op(
                            _op[:-1], _base, _r)
                        if _res is not None:
                            _overlay[_key] = _res
                        return _res
                    _v = _lk_ov(_key)
                    if _v is None and _iv == 0:
                        _v = _lk_ov(_em.group(1))
                else:
                    return None
                if _v is not None and _peek() in (
                        "++", "--"):
                    _op = _next()
                    if "[" not in _t:
                        _overlay[_t] = _v + \
                            (1 if _op == "++"
                             else -1)
                    return _v
                return _v

            def _apply_op(_op, _a, _b):
                if _a is None or _b is None:
                    return None
                if _op in ("/", "%") and not _b:
                    return None
                return {
                    "*": _a * _b,
                    "/": int(_a / _b) if _b else None,
                    # bash % 向零截断（R42 双席）：
                    # -2%3=-2，Python 地板模得 1，
                    # ${@:n%3}/${@:n%=3} 整段逃逸。
                    "%": (abs(_a) % abs(_b)) *
                    (1 if _a >= 0 else -1)
                    if _b else None,
                    "+": _a + _b, "-": _a - _b,
                    "<<": _a << _b if 0 <= _b < 63
                    else None,
                    ">>": _a >> _b if 0 <= _b < 63
                    else None,
                    "<": int(_a < _b),
                    "<=": int(_a <= _b),
                    ">": int(_a > _b),
                    ">=": int(_a >= _b),
                    "==": int(_a == _b),
                    "!=": int(_a != _b),
                    "&": _a & _b, "^": _a ^ _b,
                    "|": _a | _b,
                    "&&": int(bool(_a and _b)),
                    "||": int(bool(_a or _b)),
                }.get(_op)

            def _level(_sub, _ops):
                _v = _sub()
                while _v is not None and \
                        _peek() in _ops:
                    _op = _next()
                    _r = _sub()
                    _v = _apply_op(_op, _v, _r)
                return _v

            def _power():
                _v = _atom()
                if _v is not None and _peek() == "**":
                    _i[0] += 1
                    _r = _power()
                    if _r is None or _r < 0:
                        return None
                    return _v ** _r
                return _v

            def _prod():
                return _level(_power, ("*", "/", "%"))

            def _sum():
                return _level(_prod, ("+", "-"))

            def _shift():
                return _level(_sum, ("<<", ">>"))

            def _cmp():
                return _level(
                    _shift, ("<", "<=", ">", ">="))

            def _eq():
                return _level(_cmp, ("==", "!="))

            def _band():
                return _level(_eq, ("&",))

            def _bxor():
                return _level(_band, ("^",))

            def _bor():
                return _level(_bxor, ("|",))

            def _land():
                return _level(_bor, ("&&",))

            def _lor():
                return _level(_land, ("||",))

            def _ternary():
                _v = _lor()
                if _v is not None and _peek() == "?":
                    _i[0] += 1
                    _a = _assign()
                    if _peek() != ":":
                        return None
                    _i[0] += 1
                    _b = _ternary()
                    if _a is None or _b is None:
                        return None
                    return _a if _v else _b
                return _v

            def _assign():
                return _ternary()

            def _comma():
                _v = _assign()
                while _v is not None and _peek() == ",":
                    _i[0] += 1
                    _v = _assign()
                return _v

            _out = _comma()
            if _out is None or _i[0] != len(_toks):
                return None
            if _overlay_out is not None:
                _overlay_out.update(_overlay)
            return _out

        def _balanced_end(_t, _pos, _o, _c):
            """平衡括号终点（R46 双席）：嵌套
            下标/包裹正则只深一层整段逃逸，
            平衡扫描不设层数上限。"""
            _d = 0
            for _j in range(_pos, len(_t)):
                if _t[_j] == _o:
                    _d += 1
                elif _t[_j] == _c:
                    _d -= 1
                    if _d == 0:
                        return _j
            return -1

        def _parse_var_sub(_inner):
            """name[idx]op 平衡解析（R46 双席）：
            a[b[c[0]]] 下标捕获只深一层时
            idx 截断、op 残留 ] 整段逃逸。
            返回 (base, idx|None, op) 或 None。"""
            _m = re.match(
                r"([A-Za-z_][A-Za-z0-9_]*)", _inner)
            if not _m:
                return None
            _base, _rest = _m.group(1), \
                _inner[_m.end():]
            if _rest.startswith("["):
                _k = _balanced_end(_rest, 0, "[", "]")
                if _k < 0:
                    return None
                return (_base, _rest[1:_k],
                        _rest[_k + 1:])
            return (_base, None, _rest)

        def _slice_parts(_op):
            """切片 :offset[:length] 顶层切分
            （R46 双席）：偏移文法巨型正则
            只认一层嵌套下标/同型包裹时
            ${@:a[b[c[0]]]} 整段逃逸；按
            平衡深度切顶层冒号（三元 ?:
            配对不切），偏移交 _arith_int
            求值，文法不再枚举拼写。"""
            if not _op or not _op.startswith(":"):
                return None
            _rest = _op[1:]
            # :-/- 等参数展开算子不是切片
            if _rest[:1] in ("-", "=", "?", "+") \
                    and not re.match(
                        r"[-+]\d", _rest):
                return None
            _d, _q = 0, 0
            for _j, _ch in enumerate(_rest):
                if _ch in "([{":
                    _d += 1
                elif _ch in ")]}":
                    _d -= 1
                elif _d == 0 and _ch == "?":
                    _q += 1
                elif _d == 0 and _ch == ":":
                    if _q:
                        _q -= 1
                    else:
                        return (_rest[:_j],
                                _rest[_j + 1:])
            return (_rest, None)

        def _ifs_split(_val, _ifs_v, _lookup):
            """IFS 前缀分字段（R46 可靠性，
            R47 组合闭包）：IFS=$s 只认字面
            值、IFS=$s$s 拼接/IFS=$(printf :)
            命令替换只认单变量整段逃逸；
            值按拼接表达式解析（变量/引号/
            printf/echo 命令替换），解析不到
            按未知分隔符 fail-closed（值中
            任一非词字符都可能是分隔符），
            不冒充无 IFS。返回 (fields,
            join_char) 或 None（无 IFS）。"""
            if _ifs_v is None:
                return None
            if "$" in _ifs_v or "`" in _ifs_v:
                _res, _i, _ok = "", 0, True
                while _i < len(_ifs_v):
                    _rest = _ifs_v[_i:]
                    _cm = re.match(
                        # IFS 反引号命令替换
                        # （R48 可靠性）：
                        # IFS=`printf :` 只认
                        # $(...) 整段逃逸；
                        # 反引号与 $() 同口径。
                        r"(?:\$\(|\`)\s*"
                        r"(printf|echo)\b"
                        r"([^)`]*)(?:\)|\`)", _rest)
                    if _cm:
                        _inner = (_cm.group(1)
                                  + _cm.group(2))
                        if _cm.group(1) == "printf":
                            _pv = _printf_constructed(
                                _inner)
                            if _pv is None or \
                                    "$" in _pv:
                                _ok = False
                                break
                            _res += _pv
                        else:
                            _ws = [shell_norm(_w)
                                   .strip("\"'")
                                   for _w in
                                   _shell_words(
                                       _cm.group(2))]
                            if _ws and _ws[0] in (
                                    "-n", "-e", "-E"):
                                _ws = _ws[1:]
                            if any("$" in _w
                                   for _w in _ws):
                                _ok = False
                                break
                            _res += " ".join(_ws)
                        _i += _cm.end()
                        continue
                    _vm = re.match(
                        r"\$\{([A-Za-z_]"
                        r"[A-Za-z0-9_]*)\}|"
                        r"\$([A-Za-z_]"
                        r"[A-Za-z0-9_]*)", _rest)
                    if _vm:
                        _rv = _lookup(
                            _vm.group(1)
                            or _vm.group(2))
                        if not isinstance(_rv, str) \
                                or "$" in _rv:
                            _ok = False
                            break
                        _res += _rv
                        _i += _vm.end()
                        continue
                    if _rest[0] in "$`":
                        _ok = False
                        break
                    _res += _rest[0]
                    _i += 1
                if not _ok:
                    return ([_f for _f in re.split(
                        r"[^A-Za-z0-9_.\-]", _val)],
                        " ")
                _ifs_v = _res
            if _ifs_v:
                return (re.split(
                    "[" + re.escape(_ifs_v) + "]",
                    _val), _ifs_v[0])
            return ([_val], " ")

        def _break_cond(_body):
            """循环体内 break 终值条件（R44
            双席，R45 补文法）：((cond)) &&/||
            break、[[ ]]/test、if/elif 嵌套、
            continue 守卫、case 模式、逗号
            条件归一成算术式（真即跳出），
            多 break 取或，无条件 break 为 1。
            只认顶层 if 一层时嵌套/elif/
            continue/case 拼写整段逃逸，且
            then break 被无条件兜底误判 1。"""
            if not _body:
                return None
            # brace group 体递归（R47 双席）：
            # { if …; then break; fi; } /
            # { continue; } 只认裸 if/continue
            # 整段逃逸；独立 { } token 先剥
            # （${}/花括号展开无空格不碰），
            # 体内判定与顶层同口径。
            _body = re.sub(
                r"(?<![\w$])\{[ \t]+", " ",
                _body)
            _body = re.sub(
                r"[ \t]+\}(?=[\s;|&]|$)",
                " ", _body)
            # 命令前缀/eval break 与否定条件
            # （R48 架构）：builtin/command/
            # time break、brace 内 eval break、
            # if ! ((cond)) / ! cond && break
            # 只认裸 break/正条件整段逃逸，
            # 且 ! cond && break 被通用判定
            # 记成正条件终值错位；前缀剥离、
            # 否定归一成 !(cond) 后与裸形态
            # 同口径。command -v 不剥（不
            # 执行 break）。
            _body = re.sub(
                r"\b(?:builtin|command"
                r"(?:\s+-p)?|time(?:\s+-p)?)"
                r"\s+(break|continue)\b",
                r"\1", _body)
            _body = re.sub(
                r"\beval\s+[\"']?"
                r"(break|continue)"
                r"((?:\s+\d+)?)[\"']?"
                r"(?=[\s;|&]|$)",
                r"\1\2", _body)
            while re.search(
                    r"(?<![\w!])!\s+!(?=\s)", _body):
                _body = re.sub(
                    r"(?<![\w!])!\s+!(?=\s)",
                    "", _body, count=1)
            _neg_arith = r"((?:[^();]|\([^()]*\))+?)"
            for _ in range(2):
                _nb = re.sub(
                    r"!\s*\(\(\s*" + _neg_arith
                    + r"\s*\)\)",
                    r"((!(\1)))", _body)
                _nb = re.sub(
                    r"!\s*\[\[?\s*([^\];]+?)"
                    r"\s*\]\]?",
                    r"[[ ! (\1) ]]", _nb)
                _nb = re.sub(
                    r"!\s*test\s+([^;&|]+?)"
                    r"(?=\s*(?:;|&&|\|\||$))",
                    r"[[ ! (\1) ]]", _nb)
                _nb = re.sub(r"!\s*true\b",
                             "false", _nb)
                _nb = re.sub(r"!\s*false\b",
                             "true", _nb)
                if _nb == _body:
                    break
                _body = _nb
            _conds = []
            _case_spans = [
                (_m.start(), _m.end())
                for _m in re.finditer(
                    r"\bcase\s+\"?\$\{?\(?\(?\s*"
                    r"[A-Za-z_][A-Za-z0-9_]*"
                    r"\s*\)?\)?\}?\"?\s+in\b"
                    # esac 可选（R48 双席）：
                    # 外层循环体在内层 done
                    # 处截断，case 无 esac
                    # 整段不进判定。
                    r".*?(?:\besac\b|$)",
                    _body, re.S)]

            def _norm_test(_c):
                for _top, _aop in (
                        ("-gt", ">"), ("-ge", ">="),
                        ("-lt", "<"), ("-le", "<="),
                        ("-eq", "=="), ("-ne", "!=")):
                    _c = _c.replace(_top, _aop)
                _c = re.sub(
                    r"\$\{?([A-Za-z_]"
                    r"[A-Za-z0-9_]*)\}?",
                    r"\1", _c)
                return _c.replace('"', "") \
                    .replace("'", "").strip()

            def _add(_c, _op_b, _action, _pos=0):
                _c = (_c or "").strip()
                if not _c:
                    return
                # && break / || continue 时
                # 条件真跳出；|| break /
                # && continue 时条件假跳出。
                if (_op_b == "||") == \
                        (_action == "break"):
                    _c = "!(" + _c + ")"
                _conds.append((("(" + _c + ")"), _pos))

            _arith_c = r"((?:[^();]|\([^()]*\))+?)"
            for _bm in re.finditer(
                    r"\(\(\s*" + _arith_c
                    + r"\s*\)\)\s*"
                    r"(&&|\|\|)\s*\{?\s*"
                    r"(break|continue)\b"
                    r"(?:\s*;\s*break\b)?|"
                    r"\[\[?\s*([^\];]+?)\s*\]\]?\s*"
                    r"(&&|\|\|)\s*\{?\s*"
                    r"(break|continue)\b"
                    r"(?:\s*;\s*break\b)?|"
                    r"\btest\s+([^;&|]+?)\s*"
                    r"(&&|\|\|)\s*\{?\s*"
                    r"(break|continue)\b"
                    r"(?:\s*;\s*break\b)?",
                    _body, re.S):
                _g = _bm.groups()
                if _g[0] is not None:
                    _c, _op_b, _act = _g[0], _g[1], _g[2]
                elif _g[3] is not None:
                    _c = _norm_test(_g[3])
                    _op_b, _act = _g[4], _g[5]
                else:
                    _c = _norm_test(_g[6])
                    _op_b, _act = _g[7], _g[8]
                if _act == "continue" and \
                        not re.search(
                            r"\bcontinue\b\s*;"
                            r"\s*break\b",
                            _bm.group(0)):
                    continue
                _add(_c, _op_b, _act, _bm.start())
            # if/elif 嵌套 then break/continue
            # 守卫迭代到不动点（R46 架构）：
            # 三层嵌套 if / elif+双嵌套 /
            # continue 藏进嵌套层只认一层
            # 整段逃逸；逐层消费 if/elif
            # 条件合取，层数不封顶。
            _cond_alt = (
                r"(?:\(\(\s*" + _arith_c
                + r"\s*\)\)|\[\[?\s*([^\];]+?)"
                r"\s*\]\]?|test\s+([^;&|]+?)|"
                r"(true|:|false))")
            _head_re = re.compile(
                r"\b(?:if|elif)\s+" + _cond_alt
                + r"\s*;\s*then\s+", re.S)
            _pos_b = 0
            while True:
                _bm = _head_re.search(_body, _pos_b)
                if not _bm:
                    break
                _parts = []
                _cur_g, _cur_end = \
                    _bm.groups(), _bm.end()
                while True:
                    _g = _cur_g
                    if _g[0] is not None:
                        _parts.append(_g[0])
                    elif _g[1] is not None:
                        _parts.append(
                            _norm_test(_g[1]))
                    elif _g[2] is not None:
                        _parts.append(
                            _norm_test(_g[2]))
                    elif _g[3] is not None:
                        _parts.append(
                            "0" if _g[3] == "false"
                            else "1")
                    _nxt = re.match(
                        r"if\s+" + _cond_alt
                        + r"\s*;\s*then\s+",
                        _body[_cur_end:], re.S)
                    if not _nxt:
                        break
                    _cur_g = _nxt.groups()
                    _cur_end += _nxt.end()
                _tail = _body[_cur_end:]
                _am_b = re.match(
                    r"\{?\s*(break|continue)\b",
                    _tail)
                if not _am_b or not _parts:
                    _pos_b = _bm.end()
                    continue
                _c = " && ".join(
                    "(" + _p.strip() + ")"
                    for _p in _parts)
                if _am_b.group(1) == "continue":
                    # continue 后须逐层 fi 全关
                    # 再落 break（R46 架构）：
                    # fi 数与嵌套层数对齐才认
                    # !(全部条件) 跳出，少关一层
                    # break 还在外层 if 内不冒充。
                    _fi_m = re.match(
                        r"(?:[\s;]*fi\b[\s;]*){"
                        + str(len(_parts))
                        + r"}break\b",
                        _tail[_am_b.end():])
                    if not _fi_m:
                        _pos_b = _bm.end()
                        continue
                    _add(_c, "&&", "continue",
                         _cur_end)
                else:
                    _add(_c, "&&", "break", _cur_end)
                _pos_b = _cur_end + _am_b.end()
            # else break（R45 扩探）：if cond;
            # then …; else break; fi 条件假跳出。
            for _bm in re.finditer(
                    r"\bif\s+" + _cond_alt
                    + r"\s*;\s*then\b"
                    r"(?:(?!\belse\b|\bfi\b|"
                    r"\belif\b).)*?"
                    r";\s*else\s+\{?\s*break\b",
                    _body, re.S):
                _g = _bm.groups()
                if _g[0] is not None:
                    _c = _g[0]
                elif _g[1] is not None or \
                        _g[2] is not None:
                    _c = _norm_test(
                        _g[1] or _g[2])
                else:
                    _c = "0" if _g[3] == "false" \
                        else "1"
                _add(_c, "||", "break", _bm.start())
            # case 模式 break（R45 双席，R46
            # 双席补闭包，R47 复合递归）：
            # 字面整数等值；默认臂 * 排前置
            # 臂之后按排除语义；模式算术/
            # 变量展开按等值表达式，glob
            # 含字符类 [-]2/-[2] 按 shell
            # glob 语义求可匹配负值集，
            # 其它展开 fail-closed 按
            # var<=-2。臂体内 if/&&/||/case/
            # brace/continue 递归 _break_cond
            # 与模式条件合取，只认臂体裸
            # break 时嵌套形态整段逃逸，
            # 且通用判定把臂内 if 记成无
            # 条件、与排除语义或后在 -1
            # 误停。continue 臂 + esac 后
            # break 按守卫取反。case 藏进
            # if-then 时外层条件合取。
            def _glob_re(_pat):
                _out, _i = "", 0
                while _i < len(_pat):
                    _ch = _pat[_i]
                    if _ch == "*":
                        _out += ".*"
                    elif _ch == "?":
                        _out += "."
                    elif _ch == "\\" and \
                            _i + 1 < len(_pat):
                        _i += 1
                        _out += re.escape(_pat[_i])
                    elif _ch == "[":
                        _j = _i + 1
                        if _j < len(_pat) and \
                                _pat[_j] in "!^":
                            _j += 1
                        if _j < len(_pat) and \
                                _pat[_j] == "]":
                            _j += 1
                        while _j < len(_pat) and \
                                _pat[_j] != "]":
                            _j += 1
                        if _j >= len(_pat):
                            _out += re.escape(_ch)
                        else:
                            _cls = _pat[_i + 1:_j]
                            if _cls.startswith("!"):
                                _cls = "^" + _cls[1:]
                            _out += "[" + _cls + "]"
                            _i = _j
                    else:
                        _out += re.escape(_ch)
                    _i += 1
                return _out

            def _pat_hits(_pat, _lo=-2):
                return [_v for _v in
                        range(_lo, -65, -1)
                        if re.fullmatch(
                            _glob_re(_pat), str(_v))]

            for _cm in re.finditer(
                    r"\bcase\s+\"?\$\{?\(?\(?\s*"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*\)?\)?\}?\"?\s+in\b"
                    r"(.*?)(?:\besac\b|$)",
                    _body, re.S):
                _var_c, _arms = _cm.groups()
                def _add_case(_cc):
                    _conds.append((_cc, _cm.start()))
                # case 在 if-then 内：外层条件
                # 与臂条件合取（R47 扩探）。
                _wrap_c = None
                _wm = re.search(
                    r"\bif\s+" + _cond_alt
                    + r"\s*;\s*then\s*$",
                    _body[:_cm.start()], re.S)
                if _wm:
                    _wg = _wm.groups()
                    if _wg[0] is not None:
                        _wrap_c = _wg[0]
                    elif _wg[1] is not None or \
                            _wg[2] is not None:
                        _wrap_c = _norm_test(
                            _wg[1] or _wg[2])
                    else:
                        _wrap_c = "0" if \
                            _wg[3] == "false" else "1"

                def _pat_cond(_pat, _prev):
                    if _pat == "*":
                        if not _prev:
                            return "(1)"
                        _excl = []
                        _known = True
                        for _q in _prev:
                            if re.fullmatch(
                                    r"-?\d+", _q):
                                _excl.append(int(_q))
                            elif any(_c in _q
                                     for _c in "*?["):
                                _excl += _pat_hits(
                                    _q, -1)
                            else:
                                _known = False
                        if _excl:
                            return "(!(" + " || ".join(
                                _var_c + "==" + str(_q)
                                for _q in sorted(
                                    set(_excl))) + "))"
                        return "(" + _var_c + "<=-2)"
                    if re.fullmatch(r"-?\d+", _pat):
                        return "(" + _var_c + "==" \
                            + _pat + ")"
                    _em = re.fullmatch(
                        r"\$\(\((.+)\)\)"
                        r"|\$\[(.+)\]", _pat, re.S)
                    if _em:
                        return "(" + _var_c + "==(" \
                            + (_em.group(1)
                               or _em.group(2)) + "))"
                    _vm2 = re.fullmatch(
                        r"\$\{?([A-Za-z_]"
                        r"[A-Za-z0-9_]*)\}?", _pat)
                    if _vm2:
                        return "(" + _var_c + "==" \
                            + _vm2.group(1) + ")"
                    if any(_c in _pat
                           for _c in "*?["):
                        _hits = _pat_hits(_pat)
                        if _hits:
                            return "(" + " || ".join(
                                _var_c + "==" + str(_v)
                                for _v in _hits) + ")"
                        return None
                    if "$" in _pat:
                        return "(" + _var_c + "<=-2)"
                    return None

                _prev_pats = []
                _after_case = _body[_cm.end():]
                for _seg_c in _arms.split(";;"):
                    _seg_t = _seg_c.lstrip()
                    if _seg_t.startswith("("):
                        _seg_t = _seg_t[1:].lstrip()
                    _d_c, _k_c = 0, -1
                    for _j_c, _ch_c in \
                            enumerate(_seg_t):
                        if _ch_c == "(":
                            _d_c += 1
                        elif _ch_c == ")":
                            if _d_c == 0:
                                _k_c = _j_c
                                break
                            _d_c -= 1
                    if _k_c < 0:
                        continue
                    _pat_s = _seg_t[:_k_c]
                    _arm_body = _seg_t[_k_c + 1:]
                    # 模式引号/转义等价类
                    # （R48 可靠性）：\-2 /
                    # "-"2 / '-'2 / -"2" /
                    # -\2 只认字面/字符类
                    # 整段逃逸；含引号或
                    # 字母数字转义的模式先
                    # shell_norm 解码与字面
                    # 同判定，\* 等 glob
                    # 转义不解（仍按字面）。
                    _pats = [
                        (shell_norm(_p.strip())
                         .strip("\"'")
                         if "'" in _p or '"' in _p
                         or re.search(
                             r"\\[A-Za-z0-9\-]", _p)
                         else _p.strip()
                         .strip("\"'"))
                        for _p in
                        _pat_s.split("|")]
                    _has_break = bool(re.search(
                        r"\bbreak\b", _arm_body))
                    _has_cont = bool(re.search(
                        r"\bcontinue\b", _arm_body))
                    if _has_break:
                        _inner_p = _break_cond(
                            _arm_body) or (None, None)
                        _inner = " || ".join(
                            _x for _x in _inner_p
                            if _x) or None
                        if _inner is None:
                            if re.search(
                                    r"\bfalse\s*&&"
                                    r"\s*\{?\s*break\b"
                                    r"|\btrue\s*\|\|"
                                    r"\s*\{?\s*break\b",
                                    _arm_body):
                                _inner = None
                            else:
                                _inner = "1"
                        if _inner is not None:
                            for _pat in _pats:
                                _pc = _pat_cond(
                                    _pat, _prev_pats)
                                if _pc is None:
                                    continue
                                _cc = _pc if \
                                    _inner == "1" else \
                                    "(" + _pc + " && (" \
                                    + _inner + "))"
                                if _wrap_c:
                                    _cc = "((" + _wrap_c \
                                        + ") && " + _cc \
                                        + ")"
                                _add_case(_cc)
                    elif _has_cont and re.search(
                            r"^\s*;*\s*break\b",
                            _after_case):
                        _cont_body = re.sub(
                            r"\bcontinue\b", "break",
                            _arm_body)
                        _inner_p = _break_cond(
                            _cont_body) or (None, None)
                        _inner = " || ".join(
                            _x for _x in _inner_p
                            if _x) or "1"
                        for _pat in _pats:
                            _pc = _pat_cond(
                                _pat, _prev_pats)
                            if _pc is None:
                                continue
                            _cc = "(!(" + _pc \
                                + " && (" + _inner \
                                + ")))"
                            if _wrap_c:
                                _cc = "((" + _wrap_c \
                                    + ") && " + _cc + ")"
                            _add_case(_cc)
                    _prev_pats += _pats
            # 内层循环 break 2/continue 2
            # （R48 双席）：case 臂/if/brace
            # 内再套 while/for/until/select
            # 用 break 2 跳出外层，只递归
            # if/case/brace 整段逃逸，且
            # 外层体在内层 done 截断时
            # esac/fi 不在体内。内层入口
            # 条件与包围条件（if/elif 链/
            # else/&&/||）合取，continue 2
            # 按守卫取反；case 包围已由
            # 上面臂递归合取模式条件，
            # 此处跳过不重复。跳层数须
            # 大于所在深度才跳出本层。
            def _cond_of(_g):
                if _g[0] is not None:
                    return _g[0]
                if _g[1] is not None or \
                        _g[2] is not None:
                    return _norm_test(
                        _g[1] or _g[2])
                return "0" if _g[3] == "false" \
                    else "1"
            for _lm in re.finditer(
                    r"\b(while|until|for|select)\b"
                    r"((?:\(\([^)]*\)\)|[^\n;])*?)"
                    r"(?:;|\n)\s*do\b", _body):
                if any(_a < _lm.start() < _b
                       for _a, _b in _case_spans):
                    continue
                # 嵌套内层 opener 跳过：其
                # break N 已由最外内层循环
                # 按相对深度判定，重复入账
                # 会丢包围条件变无条件。
                _pre_do = len(re.findall(
                    r"\bdo\b",
                    _body[:_lm.start()])) - len(
                    re.findall(
                        r"\bdone\b",
                        _body[:_lm.start()]))
                if _pre_do > 0:
                    continue
                _seg_l = _body[_lm.end():]
                _depth_l, _end_l = 1, len(_seg_l)
                for _dm in re.finditer(
                        r"\b(do|done)\b", _seg_l):
                    _depth_l += 1 if \
                        _dm.group(1) == "do" else -1
                    if _depth_l == 0:
                        _end_l = _dm.start()
                        break
                _seg_l = _seg_l[:_end_l]
                _hit_l, _d_l = None, 1
                for _tm in re.finditer(
                        r"\b(do|done|break|continue)"
                        r"\b(?:\s+(\d+))?", _seg_l):
                    if _tm.group(1) == "do":
                        _d_l += 1
                    elif _tm.group(1) == "done":
                        _d_l -= 1
                    elif int(_tm.group(2) or 1) \
                            > _d_l:
                        _hit_l = _tm.group(1)
                        break
                if not _hit_l:
                    continue
                _head_l = (_lm.group(2)
                           or "").strip()
                _entry_l = "1"
                if _lm.group(1) in ("while",
                                    "until"):
                    if re.match(r"read\b",
                                _head_l):
                        _entry_l = "1"
                    else:
                        _hm = re.fullmatch(
                            r"\(\(\s*(.+?)\s*\)\)"
                            r"|\[\[?\s*(.+?)\s*\]\]?"
                            r"|test\s+(.+)"
                            r"|(true|:|false)",
                            _head_l, re.S)
                        if not _hm:
                            continue
                        if _hm.group(4) is not None:
                            _entry_l = "0" if \
                                _hm.group(4) == \
                                "false" else "1"
                        elif _hm.group(1) \
                                is not None:
                            _entry_l = _hm.group(1)
                        else:
                            _entry_l = _norm_test(
                                _hm.group(2)
                                or _hm.group(3))
                        if _lm.group(1) == "until":
                            _entry_l = "!(" \
                                + _entry_l + ")"
                elif _lm.group(1) == "for" and \
                        _head_l.startswith("(("):
                    _fm = re.fullmatch(
                        r"\(\(([^;]*);([^;]*);"
                        r"[^)]*\)\)", _head_l)
                    if not _fm:
                        continue
                    _entry_l = _fm.group(2) \
                        .strip() or "1"
                _enc_parts = []
                _pre_t = re.sub(r"[\s;{]+$", "",
                                _body[:_lm.start()])
                _enc_l = None
                while True:
                    _im = re.search(
                        r"\b(?:if|elif)\s+"
                        + _cond_alt
                        + r"\s*;\s*then$",
                        _pre_t, re.S)
                    if _im and (_im.start() == 0
                                or _pre_t[
                                    _im.start() - 1]
                                in ";|&({ \t\n"):
                        _enc_parts.append(
                            _cond_of(_im.groups()))
                        _pre_t = re.sub(
                            r"[\s;{]+$", "",
                            _pre_t[:_im.start()])
                        continue
                    _em2 = re.search(
                        r"\bif\s+" + _cond_alt
                        + r"\s*;\s*then\b"
                        r"(?:(?!\bfi\b).)*;"
                        r"\s*else$", _pre_t, re.S)
                    if _em2 and (_em2.start() == 0
                                 or _pre_t[
                                     _em2.start()
                                     - 1]
                                 in ";|&({ \t\n"):
                        _enc_parts.append(
                            "!(" + _cond_of(
                                _em2.groups())
                            + ")")
                        _pre_t = re.sub(
                            r"[\s;{]+$", "",
                            _pre_t[:_em2.start()])
                        continue
                    break
                if _enc_parts:
                    _enc_l = " && ".join(
                        "(" + _p + ")"
                        for _p in _enc_parts)
                else:
                    _gm = re.search(
                        r"(?:\(\(\s*" + _arith_c
                        + r"\s*\)\)|\[\[?\s*"
                        r"([^\];]+?)\s*\]\]?"
                        r"|test\s+([^;&|]+?)"
                        r"|(true|false))"
                        r"\s*(&&|\|\|)$",
                        _pre_t, re.S)
                    if _gm:
                        _gg = _gm.groups()
                        _gc = _gg[0] if \
                            _gg[0] is not None else \
                            _norm_test(
                                _gg[1] or _gg[2]) \
                            if _gg[1] is not None \
                            or _gg[2] is not None \
                            else "0" if _gg[3] == \
                            "false" else "1"
                        _enc_l = _gc if \
                            _gg[4] == "&&" else \
                            "!(" + _gc + ")"
                    elif not _pre_t or re.search(
                            r"(?:[;|&({!]|\bdo|\bthen"
                            r"|\belse)$", _pre_t):
                        _enc_l = "1"
                    else:
                        continue
                _comb_l = _entry_l if \
                    _enc_l == "1" else _enc_l \
                    if _entry_l == "1" else \
                    "((" + _enc_l + ") && (" \
                    + _entry_l + "))"
                if _hit_l == "continue":
                    _comb_l = "0" if \
                        _comb_l == "1" else \
                        "!(" + _comb_l + ")"
                _conds.append(
                    (("(" + _comb_l + ")"),
                     _lm.start()))
            # case 区间内通用判定抑制
            # （R47 双席）：臂内 if/&& 已由
            # case 递归合取模式条件，通用
            # cond 再或进来会在排除值误停。
            _conds = [
                (_c, _p) for _c, _p in _conds
                if not any(_a < _p < _b
                           for _a, _b in _case_spans)]
            if _conds:
                # break 相对步进位置（R46 架构）：
                # 步进后 break 的条件在模拟首轮
                # 初始值上求值会误判（case 默认
                # 臂排除 cond 初始即真）；按首个
                # 步进语句位置分步进前/后两组，
                # 调用方首轮只查步进前组。
                _step_pos = None
                for _sm_b in re.finditer(
                        r"\(\(\s*(.+?)\s*\)\)"
                        r"|\blet\s+['\"]?(.+?)"
                        r"(?:['\"]|;|$)"
                        r"|([A-Za-z_][A-Za-z0-9_]*)"
                        r"\+="
                        r"|([A-Za-z_][A-Za-z0-9_]*)"
                        r"=(?!=)",
                        _body, re.S):
                    _cand_b = _sm_b.group(1) or \
                        _sm_b.group(2) or "x=1"
                    if re.search(
                            r"\+\+|--|[-+*/%&|^]="
                            r"|=(?!=)", _cand_b) and \
                            not re.search(
                                r"\b(?:if|elif|while|"
                                r"until)\s*$",
                                _body[:_sm_b.start()]):
                        _step_pos = _sm_b.start()
                        break
                _before = [_c for _c, _p in _conds
                           if _step_pos is None
                           or _p <= _step_pos]
                _after = [_c for _c, _p in _conds
                          if _step_pos is not None
                          and _p > _step_pos]
                return (" || ".join(_before)
                        if _before else None,
                        " || ".join(_after)
                        if _after else None)
            # 无条件 break：嵌套 if/case/内层
            # 循环里的 break 不是本层无条件
            # 跳出（R45 架构），深度为零才认。
            for _bm in re.finditer(r"\bbreak\b",
                                   _body):
                _pre = _body[:_bm.start()]
                _depth = len(re.findall(
                    r"\b(?:if|case)\b", _pre)) \
                    - len(re.findall(
                        r"\b(?:fi|esac)\b", _pre))
                _loop_d = len(re.findall(
                    r"\bdo\b", _pre)) \
                    - len(re.findall(
                        r"\bdone\b", _pre))
                if _depth <= 0 and _loop_d <= 0:
                    return (None, "1") \
                        if re.search(
                            r"\(\([^)]*(?:\+\+|--|=)",
                            _body[:_bm.start()]) \
                        else ("1", None)
            return None

        def _is_step_expr(_cand, _var):
            """步进候选须是赋值/自增减形态
            （R44 双席）：体内 break 条件
            ((n<=-2)) 被当步进覆盖真步进，
            终值整段逃逸。"""
            if not _cand:
                return False
            # 逗号步进段（R44 扩探）：x++,n--
            # 中 n 步进不在串首，循环变量
            # 误选 x 整段逃逸；逐段判定。
            # 逗号条件段（R45 双席）：((n--,
            # n<=-2)) && break 的步进埋在
            # 复合条件段中段，只认段首整段
            # 逃逸；段内搜索赋值/自增减。
            return any(bool(re.search(
                r"(?:\+\+|--)\s*"
                + re.escape(_var) + r"\b|"
                r"\b" + re.escape(_var)
                + r"\s*(?:\+\+|--|"
                r"[-+*/%&|^]=|=(?!=))",
                _seg9))
                for _seg9 in _cand.split(","))

        def _is_cond_stmt(_body_text, _m):
            """步进候选排除 break/continue
            条件语句（R45 双席）：((n--,
            n<=-2)) && break 的条件本身被
            当步进，模拟持久后双重递减
            终值错位整段逃逸。"""
            if re.match(
                    r"\s*(?:&&|\|\|)\s*\{?\s*"
                    r"(?:break|continue)\b",
                    _body_text[_m.end():]):
                return True
            return bool(re.search(
                r"\b(?:if|elif|while|until)\s*$",
                _body_text[:_m.start()]))

        def _int_lookup_from(_get):
            _memo = {}
            def _lk(_name, _depth=0):
                # 值递归求值记忆化（R45 双席）：
                # 模拟每轮 lookup 重解析存储值
                # 表达式，2000 轮形同挂死。
                if _depth == 0 and _name in _memo:
                    return _memo[_name]
                _res = _lk_inner(_name, _depth)
                if _depth == 0:
                    _memo[_name] = _res
                return _res
            def _lk_inner(_name, _depth=0):
                _v = _get(_name)
                if _v is None:
                    return None
                if isinstance(_v, int):
                    return _v
                _v = str(_v).strip()
                _num = _arith_num(_v)
                if _num is not None or _depth > 8:
                    return _num
                # bash 算术上下文递归求值变量值
                # （R42 双席）：n=0; n+=-1; n+=-1
                # 值 "0-1-1" 只认字面数整段逃逸；
                # 值按算术表达式再求值（引用其它
                # 变量同递归，未知回 None）。
                return _arith_int(
                    _v, lambda _n: _lk(
                        _n, _depth + 1))
            return _lk

        def _balanced_capture(text: str, _pos: int):
            """命令替换捕获平衡提取（R41 双席）：
            w=$(awk 'BEGIN{print sprintf(...)}')
            内层括号让 [^)]*? 在 sprintf 的 )
            处截断，捕获落变量整段逃逸。"""
            _i = text.find("$(", _pos)
            if _i < 0:
                return None
            _depth, _j, _in_s, _in_d = 0, _i + 1, False, False
            while _j < len(text):
                _ch = text[_j]
                if _ch == "'" and not _in_d:
                    _in_s = not _in_s
                elif _ch == '"' and not _in_s:
                    _in_d = not _in_d
                elif not _in_s and not _in_d:
                    if _ch == "(":
                        _depth += 1
                    elif _ch == ")":
                        _depth -= 1
                        if _depth == 0:
                            return text[_i + 2:_j]
                _j += 1
            return None

        def _awk_constructed(_seg, _env_vals=None):
            """awk 输出构造单源（R38 双席）：printf
            格式拼接只认字面实参时，-v 变量/体内
            赋值/ENVIRON/捕获落变量换落点整段逃逸。
            返回构造输出文本或 None。"""
            _m = re.search(
                r"\b(?:awk|gawk|mawk|nawk)\b(.*)$",
                _seg, re.S)
            if not _m:
                return None
            _words = _shell_words(_m.group(1))
            _vars, _prog, _i = {}, None, 0
            _operand_vars = {}

            def _awk_unesc(_t):
                # awk 字符串转义（R40 双席）：
                # OFS="\x3d" / printf "%s\075%s"
                # 等号编码只认字面 = 整段逃逸；
                # \xHH 与 \ooo 八进制同解码，
                # 其余转义留给 printf 判定不双解。
                _t = re.sub(
                    r"\\x([0-9A-Fa-f]{1,2})",
                    lambda _m2: chr(
                        int(_m2.group(1), 16)), _t)
                _t = re.sub(
                    r"\\([0-7]{1,3})",
                    lambda _m2: chr(
                        int(_m2.group(1), 8)
                        & 0xFF), _t)
                return _t
            while _i < len(_words):
                _w = _words[_i]
                if re.fullmatch(r"[;|&()<>]+", _w) or \
                        re.fullmatch(r"\d*[<>]+&?\S*",
                                     _w):
                    break
                if _w == "-v" and _i + 1 < len(_words):
                    _kv = shell_norm(
                        _words[_i + 1]).strip("\"'")
                    if "=" in _kv:
                        _k, _v = _kv.split("=", 1)
                        _vars[_k] = _awk_unesc(
                            _v.strip("\"'"))
                    _i += 2
                    continue
                _vm2 = re.fullmatch(
                    r"-v([A-Za-z_][A-Za-z0-9_]*)=(.*)",
                    _w)
                if _vm2:
                    _vars[_vm2.group(1)] = _awk_unesc(
                        shell_norm(
                            _vm2.group(2)).strip("\"'"))
                    _i += 1
                    continue
                if _w in ("-F", "-f", "-e") and \
                        _i + 1 < len(_words):
                    if _w == "-e":
                        _prog = _words[_i + 1]
                    if _w == "-F":
                        # FS 来源（R40 架构）：
                        # -F= 后 OFS=FS 只认字面
                        # OFS 整段逃逸。
                        _vars["FS"] = _awk_unesc(
                            shell_norm(
                                _words[_i + 1])
                            .strip("\"'"))
                    _i += 2
                    continue
                if _w.startswith("-F") and len(_w) > 2:
                    _vars["FS"] = _awk_unesc(
                        shell_norm(_w[2:]).strip("\"'"))
                    _i += 1
                    continue
                if _w.startswith("-") and _w != "-":
                    _i += 1
                    continue
                _prog = _w
                break
            if _prog is None:
                return None
            # 操作数赋值（R40 可靠性）：awk
            # 'END{print …}' OFS== /dev/null 的
            # OFS 在 END 前生效，只认 -v/体内
            # 赋值整段逃逸；BEGIN 内 print 在
            # 操作数赋值前执行，不套用防误报。
            for _w in _words[_i + 1:]:
                _ovm = re.fullmatch(
                    r"([A-Za-z_][A-Za-z0-9_]*)=(.*)",
                    shell_norm(_w).strip("\"'"),
                    re.S)
                if _ovm:
                    _operand_vars[_ovm.group(1)] = \
                        _awk_unesc(_ovm.group(2))
            _prog = shell_norm(_prog).strip("\"'")
            if _operand_vars and not (
                    re.search(
                        r"BEGIN\s*\{[^}]*\bprint\b",
                        _prog)
                    and "END" not in _prog):
                _vars.update(_operand_vars)
            # awk 表达式求值（R41 双席）：
            # s=sprintf("%s=%s",k,"OFF"); print s /
            # print sprintf(...) / 拼接
            # s="K" "=" "OFF" / gsub/sub/split
            # 派生只认 printf/print 字面整段
            # 逃逸；赋值/变换按文本顺序求值，
            # 未知回 None 不冒充。
            def _split_top(_e):
                _parts, _buf, _in_s, _depth = \
                    [], "", False, 0
                for _ch in _e:
                    if _ch == '"':
                        _in_s = not _in_s
                    elif not _in_s:
                        if _ch == "(":
                            _depth += 1
                        elif _ch == ")":
                            _depth -= 1
                        elif _ch == "," and \
                                _depth == 0:
                            _parts.append(_buf)
                            _buf = ""
                            continue
                    _buf += _ch
                _parts.append(_buf)
                return _parts

            def _fmt_out(_fmt, _args):
                _convs = re.findall(
                    r"%(?:[-+ #0-9.*]*)([A-Za-z%])",
                    _fmt)
                _args = list(_args)
                _ai = 0
                for _cv in _convs:
                    if _cv == "%":
                        continue
                    if _ai < len(_args) and \
                            _cv == "c" and re.fullmatch(
                                r"\d+", _args[_ai]):
                        _args[_ai] = chr(
                            int(_args[_ai]) & 0xFF)
                    _ai += 1
                _aseg = "printf " + repr(_fmt) + \
                    "".join(
                        " " + repr(_a) for _a in _args)
                _out = _printf_constructed(_aseg)
                return _out if isinstance(
                    _out, str) else None

            def _expr1(_e):
                _e = _e.strip()
                if not _e:
                    return ""
                # 顶层拼接：逐原子求值后连接；
                # 原子 = 字符串/ENVIRON/变量/
                # 数组元素/数字/sprintf/substr/
                # 括号表达式。
                _out, _i = "", 0
                while _i < len(_e):
                    if _e[_i].isspace():
                        _i += 1
                        continue
                    _rest = _e[_i:]
                    _m2 = re.match(
                        r'"([^"]*)"', _rest)
                    if _m2:
                        _out += _awk_unesc(
                            _m2.group(1))
                        _i += _m2.end()
                        continue
                    _m2 = re.match(
                        r"ENVIRON\[\"([^\"]*)\"\]",
                        _rest)
                    if _m2:
                        _ev = (_env_vals or {}).get(
                            _m2.group(1))
                        if _ev is None:
                            return None
                        _out += _ev[1] if isinstance(
                            _ev, tuple) else str(_ev)
                        _i += _m2.end()
                        continue
                    _m2 = re.match(
                        r"(sprintf|substr|toupper|"
                        r"tolower)\s*\(",
                        _rest)
                    if _m2:
                        _depth, _j, _in_s = \
                            0, _m2.end() - 1, False
                        while _j < len(_rest):
                            _ch = _rest[_j]
                            if _ch == '"':
                                _in_s = not _in_s
                            elif not _in_s:
                                if _ch == "(":
                                    _depth += 1
                                elif _ch == ")":
                                    _depth -= 1
                                    if _depth == 0:
                                        break
                            _j += 1
                        if _depth != 0:
                            return None
                        _inner = _rest[
                            _m2.end():_j]
                        _fargs = [
                            _expr1(_a) for _a in
                            _split_top(_inner)]
                        if any(_a is None
                               for _a in _fargs):
                            return None
                        if _m2.group(1) in (
                                "toupper", "tolower"):
                            # awk 大小写变换（R42
                            # 双席）：toupper(
                            # "kun_strict_deps=off")
                            # 只认字面/sprintf 拼接
                            # 整段逃逸。
                            if not _fargs:
                                return None
                            _fv = _fargs[0].upper() \
                                if _m2.group(1) == \
                                "toupper" else \
                                _fargs[0].lower()
                        elif _m2.group(1) == "sprintf":
                            if not _fargs:
                                return None
                            _fv = _fmt_out(
                                _fargs[0],
                                _fargs[1:])
                        else:
                            if len(_fargs) < 2 or \
                                    not re.fullmatch(
                                        r"-?\d+",
                                        _fargs[1]):
                                return None
                            _st = int(_fargs[1]) - 1
                            _ln2 = int(_fargs[2]) \
                                if len(_fargs) > 2 and \
                                re.fullmatch(
                                    r"-?\d+",
                                    _fargs[2]) else None
                            _fv = _fargs[0][
                                _st:_st + _ln2
                                if _ln2 is not None
                                else None]
                        if _fv is None:
                            return None
                        _out += _fv
                        _i += _j + 1
                        continue
                    _m2 = re.match(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?",
                        _rest)
                    if _m2:
                        _key = _m2.group(1)
                        if _m2.group(2) is not None:
                            _idx = _expr1(
                                _m2.group(2))
                            if _idx is None:
                                return None
                            _key = _key + "[" + \
                                _idx + "]"
                        if _key not in _vars:
                            return None
                        _out += _vars[_key]
                        _i += _m2.end()
                        continue
                    _m2 = re.match(
                        r"-?\d+(?:\.\d+)?", _rest)
                    if _m2:
                        _out += _m2.group(0)
                        _i += _m2.end()
                        continue
                    if _rest[0] == "(":
                        _depth, _j, _in_s = \
                            0, 0, False
                        while _j < len(_rest):
                            _ch = _rest[_j]
                            if _ch == '"':
                                _in_s = not _in_s
                            elif not _in_s:
                                if _ch == "(":
                                    _depth += 1
                                elif _ch == ")":
                                    _depth -= 1
                                    if _depth == 0:
                                        break
                            _j += 1
                        if _depth != 0:
                            return None
                        _fv = _expr1(
                            _rest[1:_j])
                        if _fv is None:
                            return None
                        _out += _fv
                        _i += _j + 1
                        continue
                    return None
                return _out

            def _expr(_e):
                _e = _e.strip().rstrip(";").strip()
                if not _e:
                    return ""
                _out = []
                for _part in _split_top(_e):
                    _v = _expr1(_part)
                    if _v is None:
                        return None
                    _out.append(_v)
                return _out

            # 赋值/gsub/sub/split 按文本顺序
            for _am in re.finditer(
                    r"(?:^|[;{])\s*"
                    # awk 数组元素赋值（R44 双席）：
                    # f["k"]="%s=%s"; printf f["k"],…
                    # 只认标量赋值整段逃逸；元素键
                    # 与 _expr1 lookup 同口径入账。
                    r"(?:([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?"
                    r"\s*=\s*([^;}]+)|"
                    r"(gsub|sub)\s*\(\s*"
                    r"(?:/([^/]*)/|\"([^\"]*)\")"
                    r"\s*,\s*([^,;]+?)\s*,\s*"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*\)|"
                    r"split\s*\(\s*([^,;]+?)\s*,\s*"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\s*,\s*([^;)}]+))?\s*\))",
                    _prog):
                if _am.group(1):
                    _akey = _am.group(1)
                    if _am.group(2) is not None:
                        _aidx = _expr1(_am.group(2))
                        if _aidx is None:
                            continue
                        _akey = _akey + "[" + \
                            _aidx + "]"
                    _v = _expr1(_am.group(3))
                    if _v is not None:
                        _vars[_akey] = _v
                    elif _akey not in _vars:
                        _vars[_akey] = \
                            _am.group(3).strip()
                elif _am.group(4):
                    _pat = _am.group(5) \
                        if _am.group(5) is not None \
                        else _am.group(6).replace(
                            "\\\\", "\\")
                    _repl = _expr1(_am.group(7))
                    _tgt = _am.group(8)
                    if _repl is not None and \
                            _tgt in _vars:
                        try:
                            _vars[_tgt] = re.sub(
                                _pat, _repl.replace(
                                    "\\", "\\\\"),
                                _vars[_tgt],
                                count=0 if
                                _am.group(4) ==
                                "gsub" else 1)
                        except re.error:
                            pass
                elif _am.group(10):
                    _src_v = _expr1(_am.group(9))
                    _sep = _expr1(_am.group(11)) \
                        if _am.group(11) else " "
                    if _src_v is not None and \
                            _sep:
                        for _ei, _ev in enumerate(
                                _src_v.split(_sep)):
                            _vars[_am.group(10) +
                                  "[" + str(_ei + 1) +
                                  "]"] = _ev

            # awk 变量格式串（R43 双席）：
            # f="%s=%s"; printf f,… 只认字面
            # 格式串整段逃逸；格式位与实参同
            # 走表达式求值单源。
            _pm = re.search(
                r"\bprintf\s*([^};]+)",
                _prog)
            if _pm:
                _pbody = _pm.group(1).strip()
                if _pbody.startswith("(") and \
                        _pbody.endswith(")"):
                    _depth_p, _in_s_p, _wrap_p = \
                        0, False, False
                    for _ci_p, _ch_p in enumerate(
                            _pbody):
                        if _ch_p == '"':
                            _in_s_p = not _in_s_p
                        elif not _in_s_p:
                            if _ch_p == "(":
                                _depth_p += 1
                            elif _ch_p == ")":
                                _depth_p -= 1
                                if _depth_p == 0:
                                    _wrap_p = _ci_p == \
                                        len(_pbody) - 1
                                    break
                    if _wrap_p:
                        _pbody = _pbody[1:-1]
                _fparts = _expr(_pbody)
                if not _fparts:
                    return None
                _fmt, _args = _fparts[0], _fparts[1:]
                # awk printf %c 数字实参是字符码
                # （R40 可靠性）：%c,61 运行时是
                # =，shell printf %c '61' 却是 6，
                # 直转 shell 判定整段逃逸。
                _convs = re.findall(
                    r"%(?:[-+ #0-9.*]*)([A-Za-z%])",
                    _fmt)
                _ai = 0
                for _cv in _convs:
                    if _cv == "%":
                        continue
                    if _ai < len(_args) and \
                            _cv == "c" and re.fullmatch(
                                r"\d+", _args[_ai]):
                        _args[_ai] = chr(
                            int(_args[_ai]) & 0xFF)
                    _ai += 1
                _aseg = "printf " + repr(_fmt) + \
                    "".join(
                        " " + repr(_a) for _a in _args)
                _out = _printf_constructed(_aseg)
                return _out if isinstance(_out, str) \
                    else None
            _pm = re.search(
                r"\bprint\b\s*([^};]*)", _prog)
            if _pm and _pm.group(1).strip():
                _vals = _expr(_pm.group(1))
                if _vals is None:
                    return None
                # print 逗号分隔走 OFS（R39 双席）：
                # -v OFS== / BEGIN{OFS="="} 后
                # print "K","OFF" 运行时正是赋值行，
                # join 写死空格整段逃逸。
                return _vars.get("OFS", " ").join(_vals)
            return None

        def _constructed_var_values(text: str):
            """构造/字面值落变量的身份传播（R33 双席，
            R34 补落点全集）：printf -v v/a[0]、
            v=$(printf …)、read -r v <<< "$(printf …)"、
            mapfile -t a < <(printf …)、字面赋值
            v=KUN_STRICT_DEPS=OFF 后 echo "$v" >>，
            构造判定只认标量 printf -v/捕获落点时
            换落点整段逃逸。链式 w=$v 同传播；重赋
            普通值后失效按位置顺序判定。
            返回 {变量: (赋值位置, 值)}。"""
            _events = []  # (pos, var, value|None, chain)
            for _pm in re.finditer(r"\bprintf\b", text):
                _res = _printf_constructed(
                    text[_pm.start():],
                    _fmt_vars_before(text, _pm.start()),
                    want_v=True)
                if isinstance(_res, tuple):
                    # printf -v 转手（R38 可靠性）：
                    # printf -v w '%s' "$v" 输出含
                    # 构造引用，只认字面构造值整段
                    # 逃逸；含 $ 走 template 求值。
                    if "$" in _res[1]:
                        _events.append((
                            _pm.start(), _res[0], None,
                            ("template", _res[1])))
                    else:
                        _events.append((
                            _pm.start(), _res[0],
                            _res[1], None))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)=\s*\"?\s*"
                    r"(?:\$\(|`)([^)]*?)(?:\)|`)", text):
                _inner = _balanced_capture(
                    text, _am.start()) or _am.group(2)
                _val = None
                _pp = _inner.find("printf")
                if re.search(
                        r"\b(?:awk|gawk|mawk|nawk)\b",
                        _inner):
                    _val = _awk_constructed(_inner)
                elif _pp >= 0:
                    _out = _printf_constructed(
                        _inner[_pp:],
                        _fmt_vars_before(text, _am.start()))
                    if isinstance(_out, str):
                        _val = _out
                elif re.search(
                        r"\b(?:awk|gawk|mawk|nawk)\b",
                        _inner):
                    # awk 捕获落变量（R38 可靠性）：
                    # w=$(awk 'BEGIN{printf …}') 只认
                    # printf/echo 捕获整段逃逸。
                    _val = _awk_constructed(_inner)
                else:
                    _em = re.match(
                        r"\s*(?:echo|printf)\s+(.*)$",
                        _inner, re.S)
                    if _em:
                        _val = shell_norm(
                            _em.group(1)).strip("\"'")
                _events.append((_am.start(), _am.group(1),
                                _val, None))
            # read/mapfile 落点（R34 架构）：变量落点
            # 不只赋值文法，read herestring/进程替换、
            # mapfile 进程替换吃构造输出同身份。
            for _rm in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(read|mapfile|readarray)\b([^\n;|&]*)",
                    text):
                _cmd, _rest = _rm.group(1), _rm.group(2)
                _val, _chain = None, None
                _pp = _rest.find("printf")
                if _pp >= 0:
                    _out = _printf_constructed(
                        _rest[_pp:],
                        _fmt_vars_before(text, _rm.start()))
                    if isinstance(_out, str):
                        _val = _out
                if _val is None:
                    # 进程替换/herestring 上游构造值
                    # （R37 双席）：< <(echo "$v") 的
                    # 引号让旧正则回退把 echo 当 token，
                    # 构造身份换上游位置整段逃逸；源
                    # 内容整段提取后按 echo/printf 实参
                    # 或裸 token 判定，printf "%s" "$v"
                    # 构造输出含引用走 template 求值。
                    _src_m = re.search(
                        r"<<<\s*(.+)$|"
                        r"<\s*<\((.*)\)\s*(?:>>?\s*\S+)?\s*$",
                        _rest.strip())
                    _src = ""
                    if _src_m:
                        _src = (_src_m.group(1)
                                or _src_m.group(2)
                                or "").strip()
                    _tok = ""
                    if _src:
                        _words_src = _shell_words(_src)
                        _cmd_src = _words_src[0].rsplit(
                            "/", 1)[-1].strip("\"'") \
                            if _words_src else ""
                        if _cmd_src in ("echo", "printf"):
                            _pp2 = _src.find("printf")
                            if _cmd_src == "printf" \
                                    and _pp2 >= 0:
                                _out2 = \
                                    _printf_constructed(
                                        _src[_pp2:],
                                        _fmt_vars_before(
                                            text,
                                            _rm.start()))
                                if isinstance(_out2, str):
                                    _tok = _out2
                            if not _tok and \
                                    len(_words_src) > 1:
                                # echo 上游多字段
                                # （R44 双席）：read
                                # n m < <(echo "-2 x")
                                # 只取末词整段逃逸。
                                _tok = " ".join(
                                    shell_norm(_w2)
                                    .strip("\"'")
                                    for _w2 in
                                    _words_src[1:]
                                    if not re.fullmatch(
                                        r"[;|&()<>]+",
                                        _w2))
                        else:
                            _tok = shell_norm(
                                _words_src[0]).strip(
                                    "\"'") \
                                if _words_src else ""
                    if _tok:
                        _vm = re.fullmatch(
                            r"\$\{?([A-Za-z_]"
                            r"[A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?)(?:(?::[-=+?]|[-=+?#%/])[^}]*)?\}?",
                            _tok)
                        if _vm:
                            _chain = _vm.group(1)
                        elif "$" in _tok:
                            _chain = ("template", _tok)
                        elif "$" not in _tok:
                            # read 字面落变量（R41
                            # 扩探，R44 补多字段）：
                            # read n m <<< "-2 x" /
                            # read -a a <<< "-2 x"
                            # 只认单整数/= 值整段
                            # 逃逸；字面整段入账，
                            # 落点按字段分发。
                            _val = _tok
                if _val is None and _chain is None:
                    continue
                _head = re.split(
                    r"<<<|<\s*<\(|(?<!<)<(?!<)",
                    _rest)[0]
                _words = _shell_words(_head)
                _arg_opts = ("pnNtudi" if _cmd == "read"
                             else "dnOsuCc")
                _names, _i = [], 0
                while _i < len(_words):
                    _w = _words[_i]
                    if _w == "--":
                        _names += _words[_i + 1:]
                        break
                    if _w.startswith("-") and _w != "-":
                        _i += 2 if any(
                            _w.endswith(_o)
                            for _o in _arg_opts) else 1
                        continue
                    if re.fullmatch(r"[;|&()<>]+", _w):
                        break
                    _names.append(_w)
                    _i += 1
                if not _names:
                    _names = ["REPLY" if _cmd == "read"
                              else "MAPFILE"]
                if _val is not None and "$" in _val:
                    _val, _chain = None, \
                        ("template", _val)
                _is_arr = _cmd == "read" and any(
                    re.fullmatch(
                        r"-[A-Za-z]*a[A-Za-z]*", _w)
                    for _w in _words)
                if _cmd == "read" and _val is not None \
                        and (_is_arr
                             or len(_names) > 1):
                    # read 字段分发（R44 双席）：
                    # 多变量逐个落点、-a 数组
                    # 元素落点，只认首名整段
                    # 逃逸；末名吃余字段（bash
                    # read 语义）。
                    # IFS 前缀 read（R45 架构）：
                    # IFS=: read n m <<< "-2:x"
                    # 只认空白分字段整段逃逸；
                    # 前缀 IFS 按运行时分隔符
                    # 分字段（事件面）。
                    _ifs_m = re.search(
                        r"(?:^|[\s;|&({!])IFS=("
                        + r"(?:\$\([^)]*\)|`[^`]*`|"
                        r"\$'[^']*'|\$\"[^\"]*\"|"
                        r"'[^']*'|\"[^\"]*\"|"
                        r"[^\s;|&])+"
                        + r")\s+$",
                        text[:_rm.start(1)])
                    _ifs_v = shell_norm(
                        _ifs_m.group(1)).strip(
                        "\"'") if _ifs_m else None
                    def _ifs_lk(_n):
                        _found = None
                        for _am_i in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                + re.escape(_n)
                                + r"=('[^']*'"
                                r"|\"[^\"]*\""
                                r"|[^\s;|&]+)",
                                text[:_rm.start(1)]):
                            _found = shell_norm(
                                _am_i.group(1)).strip(
                                "\"'")
                        return _found
                    _ifs_r = _ifs_split(
                        _val, _ifs_v, _ifs_lk)
                    if _ifs_r is not None:
                        _fields, _join_c = _ifs_r
                    else:
                        _fields = _val.split()
                        _join_c = " "
                    if _is_arr:
                        for _fi, _fv in enumerate(
                                _fields):
                            _events.append((
                                _rm.start(),
                                f"{_names[0]}[{_fi}]",
                                _fv, None))
                        _events.append((
                            _rm.start(), _names[0],
                            _fields[0] if _fields
                            else "", None))
                    else:
                        for _fi, _nm in enumerate(
                                _names):
                            if _fi < len(_names) - 1:
                                _fv = _fields[_fi] \
                                    if _fi < len(
                                        _fields) else ""
                            else:
                                _fv = _join_c.join(
                                    _fields[_fi:])
                            _events.append((
                                _rm.start(), _nm,
                                _fv, None))
                else:
                    _events.append((
                        _rm.start(), _names[0],
                        _val, _chain))
                    for _nm in _names[1:]:
                        _events.append((
                            _rm.start(), _nm,
                            None, None))
                if _cmd != "read" and (
                        _val is not None
                        or _chain is not None):
                    _lines = _val.split("\n") \
                        if _val is not None else []
                    for _li in range(
                            max(1, len(_lines))):
                        _events.append((
                            _rm.start(),
                            f"{_names[0]}[{_li}]",
                            _lines[_li]
                            if _li < len(_lines)
                            else None,
                            _chain if _li == 0
                            else None))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*"
                    r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?)(\+)?=("
                    # append ANSI-C 值含空格
                    # （R46 可靠性）：n+=$' \t-2'
                    # 值捕获在引号内空格截断整段
                    # 逃逸；$'...'/$"..." 整段捕获。
                    r"\$'[^']*'|\$\"[^\"]*\"[^\s;|&]*|"
                    r"'[^']*'|\"[^\"]*\"[^\s;|&]*|"
                    # 下标空格展开（R47 可靠性）：
                    # n=${a[ 0 ]} 值捕获在空格
                    # 截断成 ${a[ 整段逃逸；
                    # ${...} 整段捕获。
                    r"\$\{[^}]*\}[^\s;|&]*|"
                    r"[^\s;|&]+)", text):
                # nameref 声明不是值赋值（R37 架构）：
                # declare -n r=a[0] 被通用赋值事件写成
                # r='a[0]' 字面并污染 a[0]，元素身份
                # 整段逃逸；-n 声明只走 nameref 事件。
                _pre_seg = text[max(0, _am.start(1)
                                    - 48):_am.start(1)]
                _pre_seg = re.split(
                    r"[;|&\n]", _pre_seg)[-1]
                if re.search(
                        r"\b(?:declare|typeset|local)"
                        r"\s+(?:-\w+\s+)*-\w*n\w*\b",
                        _pre_seg):
                    continue
                _val = _am.group(3)
                if ("$(" in _val or "`" in _val) and \
                        not (_am.group(2) and
                             re.fullmatch(
                                 r"\"?\$\(\(.*\)\)\"?|"
                                 r"\"?\$\[.*\]\"?",
                                 _val)):
                    continue
                _tmpl = _concat_norm(
                    _val).strip("\"'")
                if _am.group(2):
                    # 标量 += 拼接（R35 可靠性）：
                    # v=KUN_STRICT_DEPS=; v+=OFF
                    _events.append((
                        _am.start(), _am.group(1), None,
                        ("append_scalar", _tmpl)))
                elif "$" in _tmpl:
                    _events.append((
                        _am.start(), _am.group(1), None,
                        ("template", _tmpl)))
                else:
                    _events.append((
                        _am.start(), _am.group(1),
                        _tmpl, None))
            # 数组赋值/append 转手（R35 双席）：
            # a=("$v") / a+=("$x") 后 ${a[0]} 写出，
            # 构造身份只认标量落点整段逃逸。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)(\+)?="
                    r"\(([^)]*)\)", text):
                _elems = [shell_norm(_w).strip("\"'")
                          for _w in _shell_words(
                              _am.group(3))
                          if not re.fullmatch(
                              r"[;|&()<>]+", _w)]
                _events.append((
                    _am.start(), _am.group(1), None,
                    ("array_append" if _am.group(2)
                     else "array", _elems)))
            # nameref 双向身份（R35 双席）：declare
            # -n r=v 后 printf -v r 写的是 v、echo
            # $r 读的是 v，只认名字字面整段逃逸。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:declare|typeset|local)\s+"
                    r"([^;|&\n]*)", text):
                # nameref 目标词拼接（R39 双席）：
                # r='a'[0] / r=a'[0]' / r=$'a[0]'
                # 引号或 $ 挡在名字与下标之间，只认
                # 裸拼写整段逃逸；声明段先走词值归一
                # 再判目标，与 shell_norm 单源同口径。
                _decl_seg = shell_norm(_am.group(1))
                _toks = _decl_seg.split()
                if not any(re.fullmatch(
                        r"-[A-Za-z]*n[A-Za-z]*", _t)
                        for _t in _toks):
                    continue
                # nameref 目标拼写（R38 双席）：
                # r='a[0]'/a[i]/a[ 0 ]/a[0+0] 只认裸
                # 字面目标整段逃逸；引号剥离、空格
                # 归一、下标变量/算术按赋值前整数
                # 解析具体键。
                def _sub_int(_name, _before, _depth=0):
                    # 下标变量赋值拼写（R39 双席）：
                    # i=$((0)) / i='0' / declare -i
                    # i=0-0 / ((i=0)) / ((i-=0)) 只认
                    # i=数字裸赋值整段逃逸；赋值文法
                    # 与算术求值单源同口径，复合赋值
                    # 按赋值前值递推。
                    if _depth > 8:
                        return None
                    _cands = []
                    for _m3 in re.finditer(
                            r"(?:^|[\s;|&({!])"
                            r"(?:(?:export|local|"
                            r"readonly)\s+|"
                            r"(?:declare|typeset|local)"
                            r"\s+(?:-\w+\s+)*)?"
                            + re.escape(_name)
                            + r"=(?:'([^']*)'|"
                            r'"([^"]*)"|'
                            r"\$\(\(([^)]*)\)\)|"
                            r"([^\s;|&]+))",
                            text[:_before]):
                        _expr3 = next(
                            (_g for _g in _m3.groups()
                             if _g is not None), "")
                        _expr3 = _expr3.rstrip(")")
                        _cands.append(
                            (_m3.start(), None, _expr3))
                    for _m3 in re.finditer(
                            r"\(\(\s*"
                            + re.escape(_name)
                            + r"\s*([-+*/%]?=|\+\+|--)"
                            r"\s*([^)]*)\)\)",
                            text[:_before]):
                        _cands.append(
                            (_m3.start(), _m3.group(1),
                             _m3.group(2)))
                    for _m3 in re.finditer(
                            r"(?:^|[\s;|&({!])let\s+"
                            r"['\"]?"
                            + re.escape(_name)
                            + r"\s*([-+*/%]?=)\s*"
                            r"([^\s;|&'\"]+)",
                            text[:_before]):
                        _cands.append(
                            (_m3.start(), _m3.group(1),
                             _m3.group(2)))
                    if not _cands:
                        return None
                    _pos3, _op3, _expr3 = max(
                        _cands, key=lambda _c: _c[0])
                    _lk3 = lambda _n: _sub_int(
                        _n, _pos3, _depth + 1)
                    if _op3 in (None, "="):
                        return _arith_int(_expr3, _lk3)
                    _base3 = _sub_int(
                        _name, _pos3, _depth + 1)
                    if _base3 is None:
                        _base3 = 0
                    if _op3 == "++":
                        return _base3 + 1
                    if _op3 == "--":
                        return _base3 - 1
                    _rhs3 = _arith_int(_expr3, _lk3)
                    if _rhs3 is None:
                        return None
                    if _op3 == "+=":
                        return _base3 + _rhs3
                    if _op3 == "-=":
                        return _base3 - _rhs3
                    if _op3 == "*=":
                        return _base3 * _rhs3
                    if _op3 == "/=":
                        return int(_base3 / _rhs3) \
                            if _rhs3 else None
                    if _op3 == "%=":
                        return _base3 % _rhs3 \
                            if _rhs3 else None
                    return None
                for _nm in re.finditer(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"(?:=\s*['\"]?\s*"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"(?:\[\s*([^\]]*?)\s*\])?"
                        r"\s*['\"]?)?(?=\s|$)",
                        _decl_seg):
                    if _nm.group(1) in (
                            "declare", "typeset",
                            "local"):
                        continue
                    _tgt = _nm.group(2)
                    if _tgt and _nm.group(3) is not None:
                        _sub = _nm.group(3).strip()
                        _iv = _arith_int(
                            _sub, lambda _n: _sub_int(
                                _n, _am.start()))
                        _tgt = f"{_tgt}[{_iv if _iv is not None else _sub}]"
                    _events.append((
                        _am.start(), _nm.group(1),
                        None, ("nameref", _tgt)))
            # 算术赋值（R38 双席）：n=$((-2)) /
            # let n=-2 / ((n=-2)) 后切片偏移只认
            # 字面整数赋值整段逃逸。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)=\$\(\("
                    r"([^)]*)\)\)", text):
                _events.append((
                    _am.start(1), _am.group(1), None,
                    ("arith", _am.group(2))))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])let\s+"
                    r"['\"]?([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*=\s*([^\s;|&'\"]+)",
                    text):
                _events.append((
                    _am.start(), _am.group(1), None,
                    ("arith", _am.group(2))))
            for _am in re.finditer(
                    r"\(\(\s*([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*=\s*([^)]*)\)\)", text):
                _events.append((
                    _am.start(1), _am.group(1), None,
                    ("arith", _am.group(2))))
            # 复合算术赋值/整数属性赋值（R39 双席）：
            # ((n-=2)) / let n-=2 / declare -i n;
            # n=0-2 只认 ((n=…)) 整段逃逸；复合
            # 赋值按当前值递推，-i 属性下普通赋值
            # 即算术求值。
            for _am in re.finditer(
                    r"\(\(\s*([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*([-+*/%])=\s*([^)]*)\)\)",
                    text):
                _events.append((
                    _am.start(1), _am.group(1), None,
                    ("arith", _am.group(1)
                     + _am.group(2) + "("
                     + _am.group(3) + ")")))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])let\s+"
                    r"['\"]?([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*([-+*/%])=\s*"
                    r"([^\s;|&'\"]+)", text):
                _events.append((
                    _am.start(), _am.group(1), None,
                    ("arith", _am.group(1)
                     + _am.group(2) + "("
                     + _am.group(3) + ")")))
            for _am in re.finditer(
                    r"\(\(\s*(\+\+|--)?\s*"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*(\+\+|--)?\s*\)\)", text):
                if not (_am.group(1) or _am.group(3)):
                    continue
                _events.append((
                    _am.start(2), _am.group(2), None,
                    ("arith", _am.group(2)
                     + ("+1" if ((
                         _am.group(1)
                         or _am.group(3)) == "++")
                        else "-1"))))
            _int_attr = {}
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:declare|typeset|local)\s+"
                    r"((?:-\w+\s+)*)([^;|&\n]*)",
                    text):
                if not any(re.fullmatch(
                        r"-[A-Za-z]*i[A-Za-z]*", _t)
                        for _t in _am.group(1).split()):
                    continue
                for _t in _am.group(2).split():
                    _im2 = re.match(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"(?:=(.*))?$", _t)
                    if _im2:
                        _int_attr.setdefault(
                            _im2.group(1),
                            _am.start())
                        if _im2.group(2) is not None:
                            _events.append((
                                _am.start(),
                                _im2.group(1), None,
                                ("arith",
                                 shell_norm(
                                     _im2.group(2))
                                 .strip("\"'"))))
            if _int_attr:
                for _am in re.finditer(
                        r"(?:^|[\s;|&({!])"
                        r"([A-Za-z_][A-Za-z0-9_]*)="
                        r"([^\s;|&]+)", text):
                    if _am.group(1) in _int_attr \
                            and _am.start() > \
                            _int_attr[_am.group(1)]:
                        _events.append((
                            _am.start(1),
                            _am.group(1), None,
                            ("arith",
                             shell_norm(_am.group(2))
                             .strip("\"'"))))
            # 旧式 $[ ] 算术赋值 + for (( )) 头部
            # （R40 架构）：n=$[0-2] / for ((n=0;
            # n>-2;n--)) 后偏移只认 $(( ))/((n=…))
            # 整段逃逸；for 头按 init/cond/step
            # 真模拟到终值入账（上限防环）。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)=\$\["
                    r"([^\]]*)\]", text):
                _events.append((
                    _am.start(1), _am.group(1), None,
                    ("arith", _am.group(2))))
            for _am in re.finditer(
                    r"\bfor\s*\(\(([^;]*);([^;]*);"
                    r"([^)]*)\)\)"
                    r"(?:\s*(?:;|\n)\s*do\b(.*?)"
                    r"(?:;|\n)\s*done\b)?",
                    text, re.S):
                # for 头空段（R43 双席）：
                # for ((;n>-2;)) / ((n=0;n>-2;))
                # 步进在体内、init 在体外，只认
                # 头内三段齐全整段逃逸；空 init
                # 按当前值、空 step 取体内步进。
                _init_m = re.match(
                    r"\s*([A-Za-z_][A-Za-z0-9_]*)"
                    r"\s*=\s*(.+)$", _am.group(1))
                # for 头逗号/break 终值（R44
                # 双席）：for ((n=0,x=0;n>-2;
                # n--,x++)) / for ((;;)) 体内
                # break 只认单变量头三段整段
                # 逃逸；循环变量按条件/break/
                # 步进共同出现选，init 整段
                # 入模拟按逗号求终值。
                _bc_f_p = _break_cond(
                    _am.group(4)) or (None, None)
                _bc_f, _bc_f_after = _bc_f_p
                _cond_f = _am.group(2).strip()
                _head_vars = re.findall(
                    r"[A-Za-z_][A-Za-z0-9_]*",
                    _cond_f + " " + (_bc_f or "")
                    + " " + (_bc_f_after or "")
                    + " " + _am.group(3))
                _fv = None
                for _cand_v in _head_vars:
                    if _is_step_expr(
                            _am.group(3), _cand_v) or \
                            re.search(
                                r"\b" + _cand_v
                                + r"\s*(?:\+\+|--|"
                                r"[-+*/%&|^]=|"
                                r"=(?!=))",
                                _am.group(4) or ""):
                        _fv = _cand_v
                        break
                if _fv is None:
                    _fv = _init_m.group(1) \
                        if _init_m else (
                            _head_vars[0]
                            if _head_vars else None)
                if _fv is None:
                    continue
                if _bc_f:
                    _cond_f = ("(" + _cond_f
                               + ") && !(" + _bc_f
                               + ")") if _cond_f else \
                        "!(" + _bc_f + ")"
                _step_f = _am.group(3).strip()
                _body_steps = []
                if _am.group(4):
                    for _sm3 in re.finditer(
                            r"\(\(\s*(.+?)\s*\)\)|"
                            r"\blet\s+['\"]?(.+?)"
                            r"(?:['\"]|;|$)|"
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"\+=([+-][^\s;|&'\"]+)|"
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"=([^\s;|&]+)",
                            _am.group(4), re.S):
                        _cand = _sm3.group(1) or \
                            _sm3.group(2)
                        if _cand is None and \
                                _sm3.group(3):
                            _cand = _sm3.group(3) + \
                                "+=(" + \
                                _sm3.group(4) + ")"
                        if _cand is None and \
                                _sm3.group(5) and \
                                _sm3.group(5) in \
                                _int_attr:
                            _cand = _sm3.group(5) + \
                                "=(" + \
                                _sm3.group(6) + ")"
                        if _is_step_expr(_cand, _fv) \
                                and not _is_cond_stmt(
                                    _am.group(4), _sm3):
                            _body_steps.append(
                                _cand.strip())
                _step_all = ",".join(
                    _body_steps
                    + ([_step_f] if _step_f
                       else []))
                if not _step_all:
                    if not _bc_f and \
                            not _bc_f_after and not \
                            _is_step_expr(
                                _cond_f, _fv):
                        continue
                    _step_all = _fv
                _events.append((
                    _am.end(), _fv, None,
                    ("for_arith",
                     (_am.group(1).strip()
                      if _init_m else _fv,
                      _cond_f, _step_all, _fv,
                      _bc_f_after))))
            # while/until 循环入账（R41 双席）：
            # n=0; while ((n>-2)); do ((n--));
            # done 后偏移只认 for (( )) 头部终值
            # 整段逃逸；条件（算术/[ test ]）与
            # 体内步进赋值同 for 头真模拟到终值。
            for _am in re.finditer(
                    r"\b(while|until)"
                    r"(?:\s+|\s*(?=\(\())"
                    r"(?:\(\((.*?)\)\)|"
                    # [[ ]] 条件（R42 双席）：
                    # while [[ $n -gt -2 ]] 只认
                    # (( ))/[ ]/test 整段逃逸；
                    # 双括号与单括号同组捕获，
                    # 尾 ] 在归一时剥掉。while
                    # true/: 体内 break 终值
                    # （R44 双席）同组捕获。
                    r"\[\[?\s*(.*?)\s*\]\]?|"
                    r"test\s+(.*?)|"
                    r"(true|:|false))"
                    r"\s*(?:;|\n)\s*do\b(.*?)"
                    r"(?:;|\n)\s*done\b",
                    text, re.S):
                _cond_w = _am.group(2)
                if _am.group(5) is not None:
                    _cond_w = "0" if _am.group(5) \
                        == "false" else "1"
                if _cond_w is None:
                    _cond_w = _am.group(3) or \
                        _am.group(4) or ""
                    _cond_w = _cond_w.strip()
                    if _cond_w.endswith("]"):
                        _cond_w = _cond_w[:-1]
                    for _top, _aop in (
                            ("-gt", ">"), ("-ge", ">="),
                            ("-lt", "<"), ("-le", "<="),
                            ("-eq", "=="), ("-ne", "!=")):
                        _cond_w = _cond_w.replace(
                            _top, _aop)
                    _cond_w = re.sub(
                        r"\$\{?([A-Za-z_]"
                        r"[A-Za-z0-9_]*)\}?",
                        r"\1", _cond_w)
                    _cond_w = _cond_w.replace(
                        '"', "").replace("'", "")
                # [[ $((n)) -gt -2 ]] 条件内算术
                # 展开（R43 双席）：操作数带
                # $(( ))/$[ ] 壳只认裸名整段逃逸。
                for _ in range(4):
                    _cw2 = re.sub(
                        r"\$\(\((.*?)\)\)",
                        r"(\1)", _cond_w)
                    _cw2 = re.sub(
                        r"\$\[([^\]]*)\]",
                        r"(\1)", _cw2)
                    if _cw2 == _cond_w:
                        break
                    _cond_w = _cw2
                if _am.group(1) == "until":
                    _cond_w = "!(" + _cond_w + ")"
                _bc_w_p = _break_cond(
                    _am.group(6)) or (None, None)
                _bc_w, _bc_w_after = _bc_w_p
                if _bc_w:
                    _cond_w = "(" + _cond_w \
                        + ") && !(" + _bc_w + ")"
                _steps_w = {}
                for _sm2 in re.finditer(
                        r"\(\(\s*(.+?)\s*\)\)|"
                        r"\blet\s+['\"]?(.+?)"
                        r"(?:['\"]|;|$)|"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"=\$\(\((.*?)\)\)|"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"=\$\[(.*?)\]|"
                        # append 步进（R42 双席）：
                        # while 体内 n+=-1（带符号
                        # append 与算术步进等值）
                        # 只认 (( ))/let/赋值整段
                        # 逃逸。R43：n+=$((-1))/
                        # n+='-1' 值拼写、整数属性
                        # 普通赋值步进 n=n-1 同口径。
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\+=(\$\(\(.*?\)\)|"
                        r"\$\[[^\]]*\]|'[^']*'|"
                        r"\"[^\"]*\"|[+-][^\s;|&'\"]+)|"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"=([^\s;|&]+)",
                        _am.group(6), re.S):
                    _step_w = _sm2.group(1) or \
                        _sm2.group(2)
                    if _step_w is None and \
                            _sm2.group(3):
                        _step_w = _sm2.group(3) + \
                            "=(" + _sm2.group(4) + ")"
                    if _step_w is None and \
                            _sm2.group(5):
                        _step_w = _sm2.group(5) + \
                            "=(" + _sm2.group(6) + ")"
                    if _step_w is None and \
                            _sm2.group(7):
                        _step_w = _sm2.group(7) + \
                            "+=(" + shell_norm(
                                _sm2.group(8)).strip(
                                "\"'") + ")"
                    if _step_w is None and \
                            _sm2.group(9) and \
                            _sm2.group(9) in _int_attr \
                            and _am.start() > \
                            _int_attr[_sm2.group(9)]:
                        _step_w = _sm2.group(9) + \
                            "=(" + shell_norm(
                                _sm2.group(10)).strip(
                                "\"'") + ")"
                    _vm3 = re.match(
                        r"\s*(?:\+\+|--)?\s*"
                        r"([A-Za-z_][A-Za-z0-9_]*)",
                        _step_w or "")
                    if _vm3 and _is_step_expr(
                            _step_w, _vm3.group(1)) \
                            and not _is_cond_stmt(
                                _am.group(6), _sm2):
                        _steps_w.setdefault(
                            _vm3.group(1),
                            []).append(
                            _step_w.strip())
                _steps_w = {
                    _k: ",".join(_v)
                    for _k, _v in _steps_w.items()}
                if not _steps_w:
                    # 条件/break 本身步进（R45
                    # 双席）：while true 体内
                    # ((n--,n<=-2)) && break 步进
                    # 只在条件里，无步进事件整段
                    # 逃逸；按条件变量合成无操作
                    # 步进真模拟（状态持久）。
                    for _wv in re.findall(
                            r"[A-Za-z_][A-Za-z0-9_]*",
                            _cond_w + " "
                            + (_bc_w_after or "")):
                        if _is_step_expr(
                                _cond_w + " "
                                + (_bc_w_after or ""),
                                _wv):
                            _steps_w[_wv] = _wv
                            break
                for _wv, _step_w in _steps_w.items():
                    _events.append((
                        _am.end(), _wv, None,
                        ("for_arith",
                         (_wv, _cond_w, _step_w,
                          _wv, _bc_w_after))))
            # for-in/select 循环变量终值（R38
            # 可靠性，R43 select，R44 补字面
            # 终值）：for n in 0 -1 -2 /
            # {0..-2} 后偏移只认 $/= 词整段
            # 逃逸；字面词逐个入账末词即终值，
            # brace 序列/列表先展开，命令替换
            # seq 列表同口径。
            def _loop_words(_lst):
                _out_w = []
                for _w in _shell_words(_lst):
                    _tok = shell_norm(_w).strip("\"'")
                    _seq_m = re.fullmatch(
                        r"\$\(\s*seq\s+"
                        r"(-?\d+)\s+(-?\d+)"
                        r"(?:\s+(-?\d+))?\s*\)",
                        _tok)
                    if _seq_m:
                        _a1 = int(_seq_m.group(1))
                        if _seq_m.group(3) is not None:
                            _stp = int(
                                _seq_m.group(2))
                            _b1 = int(
                                _seq_m.group(3))
                        else:
                            _b1 = int(
                                _seq_m.group(2))
                            _stp = 1 if _b1 >= _a1 \
                                else -1
                        if _stp:
                            _out_w += [
                                str(_v) for _v in
                                range(
                                    _a1,
                                    _b1 + (1 if _stp > 0
                                           else -1),
                                    _stp)][:10000]
                        continue
                    _br_m = re.fullmatch(
                        r"\{(-?\d+)\.\.(-?\d+)"
                        r"(?:\.\.(-?\d+))?\}",
                        _tok)
                    if _br_m:
                        _a1, _b1 = int(
                            _br_m.group(1)), int(
                            _br_m.group(2))
                        _stp = int(_br_m.group(3)) \
                            if _br_m.group(3) else (
                                1 if _b1 >= _a1 else -1)
                        if _stp:
                            if (_b1 - _a1) * _stp < 0:
                                _stp = -_stp
                            _out_w += [
                                str(_v) for _v in
                                range(
                                    _a1,
                                    _b1 + (1 if _stp > 0
                                           else -1),
                                    _stp)][:10000]
                        continue
                    _br2 = re.fullmatch(
                        r"\{([^{}]+)\}", _tok)
                    if _br2 and "," in _br2.group(1):
                        _out_w += _br2.group(1) \
                            .split(",")
                        continue
                    _out_w.append(_tok)
                return _out_w
            for _kw in ("select", "for"):
                for _am in re.finditer(
                        r"(?:^|[\s;|&({!])" + _kw
                        + r"\s+"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\s+in\s+([^;\n]+)", text):
                    for _tok in _loop_words(
                            _am.group(2)):
                        if "$" in _tok:
                            _events.append((
                                _am.start(),
                                _am.group(1), None,
                                ("template", _tok)))
                        elif _tok:
                            _events.append((
                                _am.start(),
                                _am.group(1),
                                _tok, None))
            # coproc 输出落变量（R35 可靠性）：
            # coproc printf …; read -r v
            # <&${COPROC[0]} 构造输出经 fd 转手。
            _coproc_out = []
            for _cm in re.finditer(
                    r"(?:^|[\s;|&({!])coproc\s+"
                    r"(?:([A-Za-z_][A-Za-z0-9_]*)\s+)?"
                    r"([^;|&\n]*)", text):
                _cname = _cm.group(1) or "COPROC"
                _crest = _cm.group(2).lstrip()
                if _crest.startswith("{"):
                    _crest = _crest[1:].lstrip()
                if _cname in ("printf", "echo", "cat"):
                    _cname, _crest = "COPROC", \
                        _cm.group(1) + " " + _crest
                _cval = None
                _pp = _crest.find("printf")
                if _pp >= 0:
                    _out = _printf_constructed(
                        _crest[_pp:],
                        _fmt_vars_before(text,
                                         _cm.start()))
                    if isinstance(_out, str):
                        _cval = _out
                else:
                    _em = re.match(
                        r"\s*(?:echo|printf)\s+(.*)$",
                        _crest)
                    if _em:
                        _cval = shell_norm(
                            _em.group(1)).strip("\"'")
                if _cval is not None:
                    # coproc echo "$v"（R37 可靠性）：
                    # 输出是构造引用不是字面 $v，
                    # 读回落变量走 template 求值。
                    _cchain = ("template", _cval) \
                        if "$" in _cval else None
                    _coproc_out.append(
                        (_cm.start(), _cname,
                         None if _cchain else _cval,
                         _cchain))
                    _events.append((
                        _cm.start(), _cname,
                        None if _cchain else _cval,
                        _cchain))
            # exec fd 上游源 + while-read 循环
            # stdin 源（R37 双席）：exec 3< <(echo
            # "$v") / while read l; do …; done
            # < <(echo "$v") 构造值经 fd/循环
            # stdin 落变量，只认管道/herestring
            # 进 sink 整段逃逸。
            _fd_src_out = []
            for _xm in re.finditer(
                    r"\bexec\s+(?:\{([A-Za-z_]"
                    r"[A-Za-z0-9_]*)\}|(\d+))"
                    r"(?:<\s*<\(([^)]*)\)|"
                    r"<<<\s*([^\n;|&]+))", text):
                _fd_key = _xm.group(1) or _xm.group(2)
                _xsrc = (_xm.group(3)
                         or _xm.group(4) or "").strip()
                _xwords = _shell_words(_xsrc)
                _xtok = ""
                if _xwords and _xwords[0].rsplit(
                        "/", 1)[-1].strip("\"'") in (
                        "echo", "printf"):
                    _xpp = _xsrc.find("printf")
                    if _xwords[0].strip("\"'") == \
                            "printf" and _xpp >= 0:
                        _xout = _printf_constructed(
                            _xsrc[_xpp:],
                            _fmt_vars_before(
                                text, _xm.start()))
                        if isinstance(_xout, str):
                            _xtok = _xout
                    if not _xtok and len(_xwords) > 1:
                        _xtok = shell_norm(
                            _xwords[-1]).strip("\"'")
                elif _xwords:
                    _xtok = shell_norm(
                        _xwords[0]).strip("\"'")
                if not _xtok:
                    continue
                _xchain = ("template", _xtok) \
                    if "$" in _xtok else None
                _fd_src_out.append((
                    _xm.start(), _fd_key,
                    None if _xchain else _xtok,
                    _xchain))
                _events.append((
                    _xm.start(), f"__fd_{_fd_key}",
                    None if _xchain else _xtok,
                    _xchain))
            for _rm in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(read|mapfile|readarray)\b"
                    r"([^\n;|]*)", text):
                _fm = re.search(
                    r"(?:<&|-u\s*)\$?\{?"
                    r"([A-Za-z0-9_]+)"
                    r"(?:\[[^\]]*\])?\}?",
                    _rm.group(2))
                if not _fm:
                    continue
                _cands = [_c for _c in _coproc_out
                          if _c[1] == _fm.group(1)
                          and _c[0] < _rm.start()]
                # exec fd 进程替换/herestring 源
                # （R37 双席）：exec 3< <(echo "$v")
                # 后 read <&3 / cat <&3 消费的正是
                # 构造输出，fd 身份只认 stdin 复制
                # 整段逃逸。
                if not _cands:
                    _cands = [_c for _c in _fd_src_out
                              if _c[1] == _fm.group(1)
                              and _c[0] < _rm.start()]
                if not _cands:
                    continue
                _head = re.split(
                    r"<<<|<\s*<\(|(?<!<)<(?!<)",
                    _rm.group(2))[0]
                _names = [_w for _w in
                          _shell_words(_head)
                          if not _w.startswith("-")
                          and not re.fullmatch(
                              r"[;|&()<>$\{\}0-9]+",
                              _w)
                          and _w not in (
                              _fm.group(1),)]
                # -u 的实参不是目标名
                _names = [_n for _n in _names
                          if _n != "${" + _fm.group(1)
                          and not _n.startswith(
                              _fm.group(1) + "[")]
                if _names:
                    _events.append((
                        _rm.start(), _names[-1],
                        _cands[-1][2],
                        _cands[-1][3]
                        if len(_cands[-1]) > 3
                        else None))
            for _wm in re.finditer(
                    r"\b(?:while|until)\s+read\b"
                    r"([^;|&\n]*);?\s*do\b(.*?)"
                    r"\bdone\b\s*"
                    r"(<<<[^\n;|&]*|"
                    r"<\s*<\([^\n]*\)|"
                    r"<&[^\s;|&]+)?",
                    text, re.S):
                _wsrc = (_wm.group(3) or "").strip()
                if not _wsrc:
                    continue
                _wnames = [
                    _w for _w in _shell_words(
                        _wm.group(1))
                    if not _w.startswith("-")
                    and re.fullmatch(
                        r"[A-Za-z_][A-Za-z0-9_]*", _w)]
                if not _wnames:
                    _wnames = ["REPLY"]
                _wval, _wchain = None, None
                _wpp = _wsrc.find("printf")
                if _wpp >= 0:
                    _wout = _printf_constructed(
                        _wsrc[_wpp:],
                        _fmt_vars_before(
                            text, _wm.start()))
                    if isinstance(_wout, str):
                        _wval = _wout
                if _wval is None:
                    _wsrc_m = re.search(
                        r"<<<\s*(.+)$|"
                        r"<\s*<\((.*)\)\s*$", _wsrc)
                    _wcontent = ""
                    if _wsrc_m:
                        _wcontent = (
                            _wsrc_m.group(1)
                            or _wsrc_m.group(2)
                            or "").strip()
                    _wwords = _shell_words(_wcontent)
                    _wtok = ""
                    if _wwords and _wwords[0].rsplit(
                            "/", 1)[-1].strip(
                            "\"'") in ("echo",
                                        "printf"):
                        if len(_wwords) > 1:
                            _wtok = shell_norm(
                                _wwords[-1]).strip(
                                    "\"'")
                    elif _wwords:
                        _wtok = shell_norm(
                            _wwords[0]).strip("\"'")
                    if _wtok:
                        _wvm = re.fullmatch(
                            r"\$\{?([A-Za-z_]"
                            r"[A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?)(?:(?::[-=+?]|[-=+?#%/])[^}]*)?\}?",
                            _wtok)
                        if _wvm:
                            _wchain = _wvm.group(1)
                        elif "$" in _wtok:
                            _wchain = ("template",
                                       _wtok)
                        elif "=" in _wtok:
                            _wval = _wtok
                if _wval is not None and "$" in _wval:
                    _wval, _wchain = None, \
                        ("template", _wval)
                if _wval is None and _wchain is None:
                    continue
                _events.append((_wm.start(),
                                _wnames[0],
                                _wval, _wchain))
            _vars, _aliases, _arr_len = {}, {}, {}

            def _alias_peers(_name):
                _seen, _stack = set(), [_name]
                while _stack:
                    _cur = _stack.pop()
                    if _cur in _seen:
                        continue
                    _seen.add(_cur)
                    for _a, _b in _aliases.items():
                        if _a == _cur and _b:
                            _stack.append(_b)
                        if _b == _cur:
                            _stack.append(_a)
                return _seen

            def _set_var(_name, _pos, _value):
                # 关联键引号归一（R44 扩探）：
                # a["k"]=-2 入账 a["k"] 与
                # 偏移 lookup a[k] 错位逃逸。
                _name = re.sub(
                    r"\[\s*['\"]([^'\"]+)['\"]\s*\]",
                    r"[\1]", _name)
                # nameref 指数组（R36 架构）：
                # declare -n r=a 后 r[0]/a[0] 同
                # 身份，只传播标量名整段逃逸；
                # 下标写按 peer 基名同下标传播。
                _im = re.fullmatch(
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"(\[(?:[^\[\]]|\[[^\]]*\])+\])", _name)
                if _im:
                    _keys = {_peer + _im.group(2)
                             for _peer in _alias_peers(
                                 _im.group(1))}
                    # nameref 指元素（R37 架构）：
                    # declare -n r=a[0] 后 a[0] 写与
                    # $r 读同身份，只按基名 peer 传播
                    # 整段逃逸。
                    for _an, _at in _aliases.items():
                        if _at == _name:
                            _keys.add(_an)
                    for _key in _keys:
                        if _value is None:
                            _vars.pop(_key, None)
                        else:
                            _vars[_key] = (_pos, _value)
                    return
                for _peer in _alias_peers(_name):
                    if _value is None:
                        _vars.pop(_peer, None)
                    else:
                        _vars[_peer] = (_pos, _value)

            def _eval_tmpl(_tmpl, _pos):
                _bad = [False]

                def _sub(_m):
                    _inner = _m.group(1) or _m.group(2)
                    # 间接展开 ${!w}（R36 可靠性）：
                    # w=v 后 ${!w} 读的是 v，名字
                    # 判定只认字面变量整段逃逸；
                    # ${!a[@]} 是下标集同口径。
                    if _inner.startswith("!"):
                        _im_p = _parse_var_sub(
                            _inner[1:])
                        _im = _im_p and (None,) + _im_p
                        if not _im:
                            _bad[0] = True
                            return ""
                        if _im[2] in ("@", "*"):
                            _base = _im[1]
                            return " ".join(
                                _k[len(_base) + 1:-1]
                                for _k in sorted(
                                    _vars,
                                    key=lambda _k: (
                                        int(_k[len(_base)
                                               + 1:-1])
                                        if _k[len(_base)
                                              + 1:-1]
                                        .isdigit()
                                        else 0))
                                if _k.startswith(
                                    _base + "["))
                        _cur, _seen = _im[1], set()
                        while _cur and _cur not in _seen:
                            _seen.add(_cur)
                            _ent = _vars.get(_cur)
                            if _ent is None or \
                                    _ent[0] >= _pos:
                                _bad[0] = True
                                return ""
                            _nxt = _ent[1].strip()
                            if not re.fullmatch(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*",
                                    _nxt):
                                _bad[0] = True
                                return ""
                            if _nxt in _vars and \
                                    _vars[_nxt][1] \
                                    .strip() in _vars \
                                    and re.fullmatch(
                                        r"[A-Za-z_]"
                                        r"[A-Za-z0-9_]*",
                                        _vars[_nxt][1]
                                        .strip()):
                                _cur = _nxt
                                continue
                            _inner = _nxt + \
                                (_im[3] or "")
                            break
                    _vm = _parse_var_sub(_inner)
                    if not _vm:
                        _bad[0] = True
                        return ""
                    _base, _idx, _op = _vm
                    if _idx in ("@", "*"):
                        # 数组整表展开（R36 架构）：
                        # b=("${a[@]}") 转手只认
                        # a[0] 一跳整段逃逸；整表/
                        # 切片按元素集求值，闭包
                        # 转手同口径。
                        _elems = []
                        for _k in sorted(
                                _vars,
                                key=lambda _k: (
                                    int(_k[len(_base)
                                           + 1:-1])
                                    if _k[len(_base)
                                          + 1:-1]
                                    .isdigit() else 0)):
                            if _k.startswith(
                                    _base + "[") and \
                                    _vars[_k][0] < _pos:
                                _elems.append(
                                    _vars[_k][1])
                        if not _elems:
                            _ent = _vars.get(_base)
                            if _ent and _ent[0] < _pos:
                                _elems = [_ent[1]]
                        if not _elems:
                            _bad[0] = True
                            return ""
                        _sm = re.fullmatch(
                            r":\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                            r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?",
                            _op or "")
                        _sp1 = (_sm.group(1),
                                _sm.group(2)) if _sm \
                            else _slice_parts(_op or "")
                        if _sp1:
                            # 切片偏移落变量（R37 架构，
                            # R46 平衡回退）：嵌套下标/
                            # 同型包裹偏移巨型正则只认
                            # 一层整段逃逸。
                            def _off_val(_t):
                                return _arith_int(
                                    _t, _int_lookup_from(
                                        lambda _n: _vars.get(_n, (0, None))[1]))
                            _off = _off_val(_sp1[0])
                            if _off is None:
                                _bad[0] = True
                                return ""
                            _elems = _elems[_off:]
                            if _sp1[1] is not None:
                                _ln = _off_val(
                                    _sp1[1])
                                if _ln is None:
                                    _bad[0] = True
                                    return ""
                                _elems = _elems[:_ln]
                            return " ".join(_elems)
                        if _op:
                            _vals = [
                                _apply_param_op(
                                    _e, _op,
                                    _int_lookup_from(
                                        lambda _n:
                                        _vars.get(
                                            _n,
                                            (0, None))[1]))
                                for _e in _elems]
                            if any(_v is None
                                   for _v in _vals):
                                _bad[0] = True
                                return ""
                            return " ".join(_vals)
                        return " ".join(_elems)
                    if _idx is not None and \
                            re.fullmatch(r"-\d+", _idx):
                        _keys = sorted(
                            (_k for _k in _vars
                             if _k.startswith(
                                 _base + "[")),
                            key=lambda _k: int(
                                _k[len(_base) + 1:-1])
                            if _k[len(_base) + 1:-1]
                            .isdigit() else 0)
                        _pick = _keys[int(_idx)] \
                            if _keys and \
                            -len(_keys) <= int(_idx) < 0 \
                            else None
                        _src = _vars.get(_pick) \
                            if _pick else None
                    elif _idx is not None:
                        _src = _vars.get(
                            f"{_base}[{_idx}]")
                        if _src is None:
                            _iv = _arith_int(
                                _idx, _int_lookup_from(
                                    lambda _n: _vars.get(
                                        _n, (0, None))[1]))
                            if _iv is not None:
                                _src = _vars.get(
                                    f"{_base}[{_iv}]")
                        if _src is None and _idx == "0":
                            _src = _vars.get(_base)
                    else:
                        _src = _vars.get(_base)
                        if _src is None:
                            _src = _vars.get(
                                _base + "[0]")
                    if _src is None or _src[0] >= _pos:
                        if _op[:2] in (":-", ":=") or \
                                _op[:1] in ("-", "="):
                            return _op[2:] if \
                                _op.startswith(":") \
                                else _op[1:]
                        _bad[0] = True
                        return ""
                    if not _op:
                        return _src[1]
                    _res = _apply_param_op(
                        _src[1], _op,
                        _int_lookup_from(
                            lambda _n: _vars.get(
                                _n, (0, None))[1]))
                    if _res is None:
                        _bad[0] = True
                        return ""
                    return _res

                _out = re.sub(
                    r"\$\{([^}]+)\}|"
                    r"\$([A-Za-z_][A-Za-z0-9_]*)",
                    _sub, _tmpl)
                return None if _bad[0] else _out

            for _pos, _var, _val, _chain in \
                    sorted(_events, key=lambda e: e[0]):
                if isinstance(_chain, tuple):
                    _kind, _arg = _chain
                    if _kind == "nameref":
                        # nameref 指元素/负下标（R37
                        # 架构）：r=a[0]/a[k]/a[-1] 后
                        # $r 读元素值，只认指数组名后
                        # 读 ${r[0]} 整段逃逸；负下标
                        # 按既有元素集解析具体键。
                        if _arg:
                            _tm = re.fullmatch(
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"\[(-\d+)\]", _arg)
                            if _tm:
                                _tkeys = sorted(
                                    (_k for _k in _vars
                                     if _k.startswith(
                                         _tm.group(1)
                                         + "[")),
                                    key=lambda _k: int(
                                        _k[len(_tm.group(1))
                                           + 1:-1])
                                    if _k[len(_tm.group(1))
                                          + 1:-1].isdigit()
                                    else 0)
                                if _tkeys and -len(
                                        _tkeys) <= int(
                                        _tm.group(2)) < 0:
                                    _arg = _tkeys[int(
                                        _tm.group(2))]
                        _aliases[_var] = _arg
                        if _arg:
                            _existing = _vars.get(
                                _arg) or _vars.get(_var)
                            if _existing:
                                _set_var(_var, _pos,
                                         _existing[1])
                            # nameref 指数组既有元素
                            # 同步（R36 架构）：a 已
                            # 装值后 declare -n r=a，
                            # r[0] 与 a[0] 同身份。
                            for _k, _ent in list(
                                    _vars.items()):
                                _km = re.fullmatch(
                                    r"([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)"
                                    r"(\[(?:[^\[\]]|\[[^\]]*\])+\])",
                                    _k)
                                if _km and _km.group(1) \
                                        in _alias_peers(
                                            _var):
                                    _set_var(
                                        _var
                                        + _km.group(2),
                                        _pos, _ent[1])
                        continue
                    if _var in _aliases and \
                            _aliases[_var] is None and \
                            _kind == "template" and \
                            re.fullmatch(
                                r"[A-Za-z_][A-Za-z0-9_]*"
                                r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?",
                                _arg):
                        # declare -n r; r=v 定目标
                        _aliases[_var] = _arg
                        _existing = _vars.get(_arg)
                        if _existing:
                            _set_var(_var, _pos,
                                     _existing[1])
                        for _k, _ent in list(
                                _vars.items()):
                            _km = re.fullmatch(
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"(\[(?:[^\[\]]|\[[^\]]*\])+\])", _k)
                            if _km and _km.group(1) in \
                                    _alias_peers(_var):
                                _set_var(
                                    _var + _km.group(2),
                                    _pos, _ent[1])
                        continue
                    if _kind == "for_arith":
                        _init_e, _cond_e, _step_e, \
                            _fv = _arg[:4]
                        _bc_after_e = _arg[4] \
                            if len(_arg) > 4 else None
                        # 逗号 init/step 模拟（R44
                        # 双席）：init/step 整段
                        # 求值回末表达式值，循环
                        # 变量终值须逗号后读回；
                        # 未设变量 bash 算术为 0。
                        # 模拟状态持久+有界（R45
                        # 双席）：逗号条件/break
                        # 条件赋值跨轮落账，guard
                        # 2000 超界回未知不挂死
                        # （旧 100000 轮重解析
                        # >25s）。未设变量为 0。
                        _state = {}

                        def _lk0(_n, _c=None):
                            if _n in _state:
                                return _state[_n]
                            if _n == _fv and \
                                    _c is not None:
                                return _c
                            if _n in _vars:
                                return _vars[_n][1]
                            return "0"
                        _cur_v = _arith_int(
                            "(" + _init_e + ")," + _fv
                            if "=" in _init_e
                            else _init_e,
                            _int_lookup_from(
                                lambda _n: _lk0(_n)),
                            _state)
                        if _cur_v is not None:
                            _state[_fv] = _cur_v
                        _guard = 0
                        while _cur_v is not None and \
                                _guard < 500:
                            _guard += 1
                            _lk = _int_lookup_from(
                                lambda _n, _c=_cur_v:
                                _lk0(_n, _c))
                            _before_st = dict(_state)
                            _cond_now = _cond_e
                            if _bc_after_e and \
                                    _guard > 1:
                                _cond_now = (
                                    "(" + _cond_e
                                    + ") && !("
                                    + _bc_after_e
                                    + ")") \
                                    if _cond_e.strip() \
                                    else ("!("
                                          + _bc_after_e
                                          + ")")
                            if _cond_now.strip():
                                _cv = _arith_int(
                                    _cond_now, _lk,
                                    _state)
                                if _fv in _state:
                                    _cur_v = \
                                        _state[_fv]
                                if not _cv:
                                    break
                            _sv = _arith_int(
                                "(" + _step_e + ")," +
                                _fv, _lk, _state)
                            _sv_after = _sv is not None
                            if _sv is None:
                                _sv = _arith_int(
                                    _step_e, _lk,
                                    _state)
                            if _sv is None:
                                _cur_v = None
                                break
                            _step_s = _step_e.strip()
                            if not _sv_after and \
                                    re.fullmatch(
                                    _fv + r"\s*\+\+",
                                    _step_s):
                                _new_v = _cur_v + 1
                            elif not _sv_after and \
                                    re.fullmatch(
                                    _fv + r"\s*--",
                                    _step_s):
                                _new_v = _cur_v - 1
                            else:
                                _new_v = _sv
                            if _new_v == _cur_v and \
                                    _state == _before_st:
                                # 步进与状态都不变且
                                # 条件仍真：终值不可
                                # 达，不冒充。
                                _cur_v = None
                                break
                            _cur_v = _new_v
                            _state[_fv] = _cur_v
                        if _guard >= 500:
                            _cur_v = None
                        _set_var(
                            _var, _pos,
                            None if _cur_v is None
                            else str(_cur_v))
                    elif _kind == "arith":
                        _iv = _arith_int(
                            _arg, _int_lookup_from(
                                lambda _n: _vars.get(
                                    _n, (0, None))[1]))
                        _set_var(
                            _var, _pos,
                            None if _iv is None
                            else str(_iv))
                    elif _kind == "template":
                        _set_var(_var, _pos,
                                 _eval_tmpl(_arg, _pos))
                    elif _kind == "append_scalar":
                        _cur = _vars.get(_var)
                        # append 算术展开值（R43
                        # 双席）：n+=$((-2)) 模板
                        # 求值为空、旧值遮蔽整段
                        # 逃逸；按算术求值入账。
                        if re.fullmatch(
                                r"\$\(\(.*\)\)|"
                                r"\$\[.*\]", _arg):
                            _iv2 = _arith_int(
                                _arg, _int_lookup_from(
                                    lambda _n: _vars.get(
                                        _n,
                                        (0, None))[1]))
                            _add = None if _iv2 is None \
                                else str(_iv2)
                        else:
                            _add = _eval_tmpl(
                                _arg, _pos) \
                                if "$" in _arg else _arg
                        _set_var(
                            _var, _pos,
                            None if _add is None else
                            (_cur[1] if _cur else "")
                            + _add)
                    elif _kind in ("array",
                                   "array_append"):
                        _base = _arr_len.get(_var, 0) \
                            if _kind == "array_append" \
                            else 0
                        if _kind == "array":
                            for _peer in _alias_peers(
                                    _var):
                                for _k in list(_vars):
                                    if _k.startswith(
                                            _peer + "["):
                                        _vars.pop(
                                            _k, None)
                                _vars.pop(_peer, None)
                        # 整表转手展开成多元素（R36
                        # 架构）：b=("${a[@]}") 的
                        # ${a[@]} 是一个词、运行时
                        # 是多元素，只按一元素求值
                        # 索引对账整段逃逸。
                        _expanded = []
                        for _elem in _arg:
                            _am3 = re.fullmatch(
                                r"\$\{([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"\[(@|\*)\]"
                                r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                                r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                                r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                                r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?)?"
                                r"\}",
                                _elem.strip("\"'"))
                            if _am3:
                                _src_base = _am3.group(1)
                                _vals = [
                                    _vars[_k][1]
                                    for _k in sorted(
                                        _vars,
                                        key=lambda _k: (
                                            int(_k[
                                                len(_src_base)
                                                + 1:-1])
                                            if _k[
                                                len(_src_base)
                                                + 1:-1]
                                            .isdigit()
                                            else 0))
                                    if _k.startswith(
                                        _src_base + "[")
                                    and _vars[_k][0]
                                    < _pos]
                                if _am3.group(3) \
                                        is not None:
                                    def _ov(_t):
                                        return _arith_int(
                                            _t, _int_lookup_from(
                                                lambda _n: _vars.get(_n, (0, None))[1]))
                                    _o3 = _ov(
                                        _am3.group(3))
                                    if _o3 is not None:
                                        _vals = _vals[_o3:]
                                    if _am3.group(4) \
                                            is not None:
                                        _o4 = _ov(
                                            _am3.group(4))
                                        if _o4 is not None:
                                            _vals = _vals[
                                                :_o4]
                                _expanded.extend(
                                    _vals or [_elem])
                            else:
                                _expanded.append(_elem)
                        _arg = _expanded
                        _next_i2 = _base
                        for _elem in _arg:
                            # 数组字面关联键（R44
                            # 双席）：declare -A
                            # a=([k]=-2) 按位置
                            # 入账 a[0]='[k]=-2'
                            # 整段逃逸；[键]=值
                            # 按键入账，位置计数
                            # 随数字键推进。
                            _km2 = re.match(
                                r"\[((?:[^\[\]]|\[[^\]]*\])+)\]=(.*)$",
                                _elem, re.S)
                            if _km2:
                                _kkey = _km2.group(1) \
                                    .strip().strip(
                                        "\"'")
                                _kval = _km2.group(2)
                                _ev = _eval_tmpl(
                                    _kval, _pos) \
                                    if "$" in _kval \
                                    else _kval
                                _set_var(
                                    f"{_var}[{_kkey}]",
                                    _pos, _ev)
                                if re.fullmatch(
                                        r"-?\d+",
                                        _kkey):
                                    _next_i2 = max(
                                        _next_i2,
                                        int(_kkey) + 1)
                                continue
                            _ev = _eval_tmpl(
                                _elem, _pos) \
                                if "$" in _elem \
                                else _elem
                            _set_var(
                                f"{_var}[{_next_i2}]",
                                _pos, _ev)
                            _next_i2 += 1
                        _arr_len[_var] = _next_i2
                    continue
                if _var in _aliases and \
                        _aliases[_var] is None and \
                        _chain is None and _val and \
                        re.fullmatch(
                            r"[A-Za-z_][A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?",
                            _val):
                    _aliases[_var] = _val
                    _existing = _vars.get(_val)
                    if _existing:
                        _set_var(_var, _pos,
                                 _existing[1])
                    continue
                if _chain is not None:
                    _src = _vars.get(_chain)
                    if _src is None and "[" in _chain:
                        _src = _vars.get(
                            _chain.split("[")[0])
                    if _src and _src[0] < _pos:
                        _set_var(_var, _pos, _src[1])
                    else:
                        _set_var(_var, _pos, None)
                elif _val is not None:
                    _set_var(_var, _pos, _val)
                else:
                    _set_var(_var, _pos, None)
            # nameref 指元素终局同步（R37 架构）：
            # 声明在数组赋值之前/负下标声明时
            # 具体键后到，终局按目标键对账。
            for _an, _at in list(_aliases.items()):
                if not _at or "[" not in _at:
                    continue
                _tm = re.fullmatch(
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"\[(-\d+)\]", _at)
                _tgt = _at
                if _tm:
                    _tkeys = sorted(
                        (_k for _k in _vars
                         if _k.startswith(
                             _tm.group(1) + "[")),
                        key=lambda _k: int(
                            _k[len(_tm.group(1)) + 1:-1])
                        if _k[len(_tm.group(1)) + 1:-1]
                        .isdigit() else 0)
                    if _tkeys and -len(_tkeys) <= int(
                            _tm.group(2)) < 0:
                        _tgt = _tkeys[int(_tm.group(2))]
                _ent = _vars.get(_tgt)
                if _ent is not None:
                    _vars[_an] = _ent
            return _vars

        def _constructed_vars(text: str, mode: str):
            return {_v: _pos for _v, (_pos, _val) in
                    _constructed_var_values(text).items()
                    if _constructed_hit(_val, mode)}

        def _expand_constructed_refs(_text, _vals,
                                     _pos_limit=None):
            """构造变量引用展开单源（R36 双席）：
            体内 echo "$v" / 上游 echo "$v" | f /
            f <<< "$v" 的 $v 值在体外构造，判定
            只看体内/上游字面整段逃逸。按已知
            构造/字面值展开引用（含数组整表/
            切片/负下标/间接 ${!w}/参数展开
            变换）后交既有判定；文本内对该名
            的赋值（非 nameref 声明）遮蔽外层
            值不展开，体内构造另行判定。"""
            _assigned = set()
            # nameref 声明不是值赋值（R36 可靠性）：
            # local -n r=v 后 echo "$r" 读的正是
            # 外层构造值，赋值遮蔽判定把 r=v 当
            # 本地赋值整段逃逸；声明段先挖掉，
            # 后续 r=hello 真赋值仍遮蔽。
            _scan_text = re.sub(
                r"\b(?:declare|typeset|local)\s+"
                r"(?:-[A-Za-z]+\s+)*"
                r"-[A-Za-z]*n[A-Za-z]*\b[^;|&\n]*",
                " ", _text)
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-[A-Za-z]*[^n\s][A-Za-z]*\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\+?=",
                    _scan_text):
                _assigned.add(_am.group(1))
            for _am in re.finditer(
                    r"\bprintf\b[^;|&\n]*-v\s*\$?['\"]?"
                    r"([A-Za-z_][A-Za-z0-9_]*)", _text):
                _assigned.add(_am.group(1))

            def _entry(_key):
                _ent = _vals.get(_key)
                if _ent is None:
                    return None
                if _pos_limit is not None and \
                        _ent[0] >= _pos_limit:
                    return None
                return _ent[1]

            def _elems(_base):
                _keys = sorted(
                    (_k for _k in _vals
                     if _k.startswith(_base + "[")),
                    key=lambda _k: int(
                        _k[len(_base) + 1:-1])
                    if _k[len(_base) + 1:-1].isdigit()
                    else 0)
                _out = []
                for _k in _keys:
                    _v = _entry(_k)
                    if _v is not None:
                        _out.append(_v)
                return _out

            def _sub(_m):
                _inner = _m.group(1) or _m.group(2)
                if _inner.startswith("!"):
                    _im_p = _parse_var_sub(
                        _inner[1:])
                    _im = _im_p and (None,) + _im_p
                    if not _im or _im[2] in (
                            "@", "*"):
                        return _m.group(0)
                    _cur, _seen = _im[1], set()
                    while _cur and _cur not in _seen:
                        _seen.add(_cur)
                        _v = _entry(_cur)
                        if _v is None:
                            return _m.group(0)
                        _nxt = _v.strip()
                        if not re.fullmatch(
                                r"[A-Za-z_]"
                                r"[A-Za-z0-9_]*", _nxt):
                            return _m.group(0)
                        _nv = _entry(_nxt)
                        if _nv is not None and \
                                re.fullmatch(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*",
                                    _nv.strip()) and \
                                _nv.strip() in _vals:
                            _cur = _nxt
                            continue
                        _inner = _nxt + \
                            (_im[3] or "")
                        break
                _vm = _parse_var_sub(_inner)
                if not _vm:
                    return _m.group(0)
                _base, _idx, _op = _vm
                if _base in _assigned:
                    return _m.group(0)
                if _idx in ("@", "*"):
                    _vals2 = _elems(_base)
                    if not _vals2:
                        _v = _entry(_base)
                        _vals2 = [_v] if _v is not None \
                            else []
                    if not _vals2:
                        return _m.group(0)
                    _sm = re.fullmatch(
                        r":\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                        r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?",
                        _op or "")
                    _sp2 = (_sm.group(1),
                            _sm.group(2)) if _sm \
                        else _slice_parts(_op or "")
                    if _sp2:
                        def _ov2(_t):
                            return _arith_int(
                                _t, _int_lookup_from(
                                    lambda _n: _entry(_n)))
                        _off = _ov2(_sp2[0])
                        if _off is None:
                            return _m.group(0)
                        _vals2 = _vals2[_off:]
                        if _sp2[1] is not None:
                            _ln = _ov2(_sp2[1])
                            if _ln is None:
                                return _m.group(0)
                            _vals2 = _vals2[:_ln]
                    _v = " ".join(_vals2)
                    _op = ""
                elif _idx is not None:
                    _v = _entry(f"{_base}[{_idx}]")
                    if _v is None:
                        _iv = _arith_int(
                            _idx, _int_lookup_from(
                                lambda _n: _entry(_n)))
                        if _iv is not None:
                            _v = _entry(
                                f"{_base}[{_iv}]")
                    if _v is None and _idx == "0":
                        _v = _entry(_base)
                else:
                    _v = _entry(_base)
                    if _v is None:
                        _v = _entry(_base + "[0]")
                if _v is None:
                    return _m.group(0)
                if _op:
                    _res = _apply_param_op(
                        _v, _op, _int_lookup_from(
                            lambda _n: _entry(_n)))
                    return _res if _res is not None \
                        else _m.group(0)
                return _v

            return re.sub(
                r"\$\{([^}]+)\}|"
                r"\$([A-Za-z_][A-Za-z0-9_]*)",
                _sub, _text)

        def _cmd_string_value(text: str, _name: str,
                              _before=None, _depth=0,
                              _index=None):
            """命令串值解析单源（R40 双席）：eval
            命令串只认赋值链转手时，printf -v /
            命令替换捕获 / read / for 变量 / append
            拼接换传播通道整段逃逸。按事件顺序
            解析变量的静态字符串值（含 $引用保留
            给后续构造展开），未知回 None。"""
            if _depth > 8:
                return None
            _events = []  # (pos, kind, payload)
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    + re.escape(_name)
                    + r"(\+)?=('[^']*'|\"[^\"]*\""
                    r"|\$\{[^}]*\}[^\s;|&]*"
                    r"|[^\s;|&]+)", text):
                if _am.group(2).startswith("("):
                    continue
                _aval = _concat_norm(
                    _am.group(2)).strip("\"'")
                if "$(" in _aval or "`" in _aval:
                    continue
                _events.append((
                    _am.start(),
                    "append" if _am.group(1) else "tmpl",
                    _aval))
            for _am in re.finditer(
                    # printf -v 引号落点（R44 双席）：
                    # printf -v 'a[0]' 只认裸名整段
                    # 逃逸；落点两侧引号容忍。
                    r"\bprintf\s+-v\s*\$?['\"]?"
                    + re.escape(_name)
                    + r"['\"]?"
                    # printf -v 写元素（R43 双席）：
                    # printf -v a[0]/a[i] 只认标量
                    # 落点整段逃逸；下标入 elem 事件。
                    + r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?['\"]?\s+"
                    r"('[^']*'|\"[^\"]*\""
                    r"|\S+)([^\n;|&]*)", text):
                _fmt = shell_norm(
                    _am.group(2)).strip("\"'")
                _args = [shell_norm(_w).strip("\"'")
                         for _w in _shell_words(
                             _am.group(3))
                         if not re.fullmatch(
                             r"[;|&()<>]+|"
                             r"\d*[<>]+&?\S*", _w)]
                _out, _ai = "", 0
                for _part in re.split(
                        r"(%[-+ #0-9.*]*[A-Za-z%])",
                        _fmt):
                    if _part.startswith("%") and \
                            len(_part) > 1:
                        if _part.endswith("%"):
                            _out += "%"
                        elif _ai < len(_args):
                            _out += _args[_ai]
                            _ai += 1
                        else:
                            _out += _part
                    else:
                        _out += _part
                if _am.group(1) is not None:
                    _events.append((
                        _am.start(), "elem",
                        (_am.group(1), _out)))
                else:
                    _events.append(
                        (_am.start(), "tmpl", _out))
            # printf -v ANSI-C 编码落点
            # （R46 可靠性）：printf -v
            # $'a[\x30]' / $'\x61[0]' 落点名
            # 编码拼写只认明文名整段逃逸；
            # 落点词 shell_norm 解码后按
            # name[idx] 身份入事件。
            for _am in re.finditer(
                    # 部分编码落点（R47 可靠性）：
                    # printf -v a[$'\x30'] 编码
                    # 只占下标一段、整词 $'...'
                    # 捕获不到整段逃逸；落点词
                    # 按拼接块捕获后 shell_norm
                    # 解码再按 name[idx] 入事件。
                    r"\bprintf\s+-v\s*"
                    r"((?:\$'[^']*'|\$\"[^\"]*\""
                    r"|'[^']*'|\"[^\"]*\""
                    r"|[^\s;|&\"'])+)"
                    r"\s+('[^']*'|\"[^\"]*\""
                    r"|\S+)([^\n;|&]*)", text):
                _tgt = shell_norm(
                    _am.group(1)).strip("\"'")
                _tp = _parse_var_sub(_tgt)
                if not _tp or _tp[0] != _name \
                        or _tp[2]:
                    continue
                _fmt = shell_norm(
                    _am.group(2)).strip("\"'")
                _args = [shell_norm(_w).strip("\"'")
                         for _w in _shell_words(
                             _am.group(3))
                         if not re.fullmatch(
                             r"[;|&()<>]+|"
                             r"\d*[<>]+&?\S*", _w)]
                _out, _ai = "", 0
                for _part in re.split(
                        r"(%[-+ #0-9.*]*[A-Za-z%])",
                        _fmt):
                    if _part.startswith("%") and \
                            len(_part) > 1:
                        if _part.endswith("%"):
                            _out += "%"
                        elif _ai < len(_args):
                            _out += _args[_ai]
                            _ai += 1
                        else:
                            _out += _part
                    else:
                        _out += _part
                if _tp[1] is not None:
                    _events.append((
                        _am.start(), "elem",
                        (_tp[1], _out)))
                else:
                    _events.append(
                        (_am.start(), "tmpl", _out))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    + re.escape(_name)
                    + r"=\s*\"?\s*(?:\$\(|`)"
                    r"([^)]*?)(?:\)|`)", text):
                _inner = (_balanced_capture(
                    text, _am.start())
                    or _am.group(1)).strip()
                _em = re.match(
                    r"(?:echo|printf)\s+(.*)$",
                    _inner, re.S)
                if not _em:
                    continue
                _words = [shell_norm(_w).strip("\"'")
                          for _w in _shell_words(
                              _em.group(1))]
                if _inner.startswith("printf") and \
                        _words:
                    _fmt, _args = _words[0], _words[1:]
                    _out, _ai = "", 0
                    for _part in re.split(
                            r"(%[-+ #0-9.*]*[A-Za-z%])",
                            _fmt):
                        if _part.startswith("%") and \
                                len(_part) > 1:
                            if _part.endswith("%"):
                                _out += "%"
                            elif _ai < len(_args):
                                _out += _args[_ai]
                                _ai += 1
                            else:
                                _out += _part
                        else:
                            _out += _part
                    _events.append(
                        (_am.start(), "tmpl", _out))
                elif _words:
                    _events.append((
                        _am.start(), "tmpl",
                        " ".join(_words)))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])read\b"
                    r"([^\n;|&]*?)\b"
                    + re.escape(_name)
                    + r"\b([^\n;|&]*)", text):
                _src_m = re.search(
                    r"<<<\s*(\S+)|"
                    r"<\s*<\(\s*(?:echo|printf)\s+"
                    r"([^)]*)\)", _am.group(2))
                if _src_m:
                    _src = _src_m.group(1) or \
                        _src_m.group(2) or ""
                    _events.append((
                        _am.start(), "tmpl",
                        shell_norm(_src).strip("\"'")))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])for\s+"
                    + re.escape(_name)
                    + r"\s+in\s+([^;\n]+)", text):
                for _w in _shell_words(_am.group(1)):
                    _events.append((
                        _am.start(), "tmpl",
                        shell_norm(_w).strip("\"'")))
            # select 转手（R43 双席）：select
            # y in "$x"; do eval "$y" 只认
            # for 变量通道整段逃逸。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])select\s+"
                    + re.escape(_name)
                    + r"\s+in\s+([^;\n]+)", text):
                for _w in _shell_words(_am.group(1)):
                    _events.append((
                        _am.start(), "tmpl",
                        shell_norm(_w).strip("\"'")))
            # mapfile/readarray 落数组/标量 +
            # nameref 指数组/元素（R41 双席）：
            # mapfile -t a <<< "$x"; eval
            # "${a[0]}" / declare -n r=a; eval
            # "${r[0]}" 只认标量赋值/read/for
            # 转手整段逃逸；源 token 与目标名
            # 同 tmpl 解析，元素/join 在消费面
            # 剥数组字面括号。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:mapfile|readarray)\b"
                    r"([^\n;|&]*?)\b"
                    + re.escape(_name)
                    + r"\b([^\n;|&]*)", text):
                _src_m = re.search(
                    r"<<<\s*(\S+)|"
                    r"<\s*<\(\s*(?:echo|printf)\s+"
                    r"([^)]*)\)",
                    _am.group(1) + _am.group(2))
                if _src_m:
                    _src = _src_m.group(1) or \
                        _src_m.group(2) or ""
                    _events.append((
                        _am.end(), "tmpl",
                        shell_norm(_src).strip(
                            "\"'")))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:declare|typeset|local)\s+"
                    r"(?:-\w+\s+)*"
                    + re.escape(_name)
                    + r"=([^\s;|&]+)", text):
                _tgt = shell_norm(
                    _am.group(1)).strip("\"'")
                _tm = re.fullmatch(
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?", _tgt)
                if _tm and _tm.group(1) != _name:
                    _events.append((
                        _am.end(), "tmpl",
                        "${" + _tm.group(1) +
                        ("[" + _tm.group(2) + "]"
                         if _tm.group(2) else "")
                        + "}"))
            # 数组字面/元素赋值（R42 双席）：
            # a=(y "$x"); eval "${a[1]}" /
            # a[0]="$x"; eval "${a[0]}" 只认
            # 标量/mapfile/nameref 转手整段
            # 逃逸；元素按下标入账，消费面
            # 传 _index 取元素/join。
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)"
                    r"\s+|(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    + re.escape(_name)
                    + r"(\+)?=\(([^)]*)\)", text):
                _elems = []
                for _w in _shell_words(_am.group(2)):
                    _tok = shell_norm(_w).strip("\"'")
                    _sm = re.match(
                        r"\[((?:[^\[\]]|\[[^\]]*\])+)\]=(.*)$", _tok,
                        re.S)
                    if _sm:
                        _elems.append((
                            _sm.group(1),
                            _sm.group(2).strip("\"'")))
                    else:
                        _elems.append((None, _tok))
                _events.append((
                    _am.start(),
                    "array_append" if _am.group(1)
                    else "array", _elems))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)"
                    r"\s+|(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    + re.escape(_name)
                    + r"\[((?:[^\[\]]|\[[^\]]*\])+)\](\+)?="
                    r"('[^']*'|\"[^\"]*\""
                    r"|\$\{[^}]*\}[^\s;|&]*"
                    r"|[^\s;|&]+)", text):
                _aval = shell_norm(
                    _am.group(3)).strip("\"'")
                if "$(" in _aval or "`" in _aval:
                    continue
                _events.append((
                    _am.start(),
                    "elem_append" if _am.group(2)
                    else "elem",
                    (_am.group(1), _aval)))
            _cands = [_e for _e in _events
                      if _before is None
                      or _e[0] < _before]
            if not _cands:
                return None
            def _resolve_tmpl(_tmpl, _at):
                def _sub(_m):
                    _vn = _m.group(1) or _m.group(3)
                    if _vn == _name:
                        return _m.group(0)
                    _rv = _cmd_string_value(
                        text, _vn, _at, _depth + 1,
                        _m.group(2))
                    if _rv is None:
                        return _m.group(0)
                    if _m.group(2) is not None and \
                            _rv.startswith("(") and \
                            _rv.endswith(")"):
                        _rv = _rv[1:-1].strip()
                    return _rv
                # 模板内切片/间接引用（R44 双席）：
                # ${a[@]:1:1} / ${!r} 只认元素/标量
                # 引用整段逃逸；切片下标整串传
                # _cmd_string_value，间接先解析
                # 目标名再解析目标值。
                def _sub2(_m):
                    if _m.group(4):
                        _tgt = _cmd_string_value(
                            text, _m.group(4), _at,
                            _depth + 1)
                        if _tgt is None:
                            return _m.group(0)
                        _tm9 = re.fullmatch(
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?",
                            _tgt.strip())
                        if not _tm9:
                            return _m.group(0)
                        _rv = _cmd_string_value(
                            text, _tm9.group(1), _at,
                            _depth + 1, _tm9.group(2))
                        return _rv if _rv is not None \
                            else _m.group(0)
                    _vn = _m.group(1) or _m.group(5)
                    if _vn == _name:
                        return _m.group(0)
                    _idx9 = _m.group(2)
                    if _m.group(3) is not None:
                        _idx9 = (_idx9 or "@") + \
                            _m.group(3)
                    _rv = _cmd_string_value(
                        text, _vn, _at, _depth + 1,
                        _idx9)
                    if _rv is None:
                        return _m.group(0)
                    if _idx9 is not None and \
                            _rv.startswith("(") and \
                            _rv.endswith(")"):
                        _rv = _rv[1:-1].strip()
                    return _rv
                return re.sub(
                    r"\$\{([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?"
                    r"(:\s*-?\d+(?::\s*-?\d+)?)?"
                        r"(?:(?::[-=+?]|[-=+?#%/])"
                        r"[^}]*)?\}"
                    r"|\$\{!([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?"
                    r"(?:(?::[-=+?]|[-=+?#%/])"
                    r"[^}]*)?\}"
                    r"|\$([A-Za-z_][A-Za-z0-9_]*)",
                    _sub2, _tmpl)

            if any(_e[1] in ("array", "array_append",
                             "elem", "elem_append")
                   for _e in _cands):
                def _idx_int(_raw, _at):
                    def _lk_i(_n):
                        # 下标算术 lookup（R45
                        # 架构）：a[b[0]+0] 下标
                        # 求值时 b[0] 按整名 lookup
                        # 整段逃逸；拆基名/下标
                        # 同元素解析。
                        _bm_i = re.fullmatch(
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"\[(.+)\]", _n, re.S)
                        if _bm_i:
                            _rv = _cmd_string_value(
                                text, _bm_i.group(1),
                                _at, _depth + 1,
                                _bm_i.group(2))
                            try:
                                return int(_rv)
                            except (TypeError,
                                    ValueError):
                                return None
                        _rv = _cmd_string_value(
                            text, _n, _at,
                            _depth + 1)
                        _lit_i = None
                        try:
                            _lit_i = int(_rv)
                        except (TypeError, ValueError):
                            pass
                        _lit_pos = -1
                        for _lm4 in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                r"(?:(?:export|local|"
                                r"readonly)\s+|"
                                r"(?:declare|typeset)"
                                r"\s+(?:-\w+\s+)*)?"
                                + re.escape(_n)
                                + r"=('[^']*'|"
                                r"\"[^\"]*\""
                                r"|[^\s;|&]+)",
                                text[:_at]):
                            if "$(" not in \
                                    _lm4.group(1):
                                _lit_pos = _lm4.start()
                        # 算术赋值下标变量（R43
                        # 扩探）：i=$((1)) /
                        # ((i++)) 只认字面赋值
                        # lookup 整段逃逸；按
                        # 位置取最后算术赋值求值。
                        _cands_i = []
                        for _m4 in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                + re.escape(_n)
                                + r"=\$\(\((.*?)\)\)|"
                                r"\(\(\s*"
                                + re.escape(_n)
                                + r"\s*([-+*/%]?=|"
                                r"\+\+|--)\s*"
                                r"([^)]*)\)\)|"
                                r"(?:^|[\s;|&({!])let\s+"
                                r"['\"]?"
                                + re.escape(_n)
                                + r"\s*([-+*/%]?=)\s*"
                                r"([^\s;|&'\"]+)",
                                text[:_at]):
                            _cands_i.append(_m4)
                        if not _cands_i or \
                                _cands_i[-1].start() < \
                                _lit_pos:
                            return _lit_i
                        _m4 = _cands_i[-1]
                        if _m4.group(1) is not None:
                            return _arith_int(
                                _m4.group(1), _lk_i)
                        _op4 = _m4.group(2) or \
                            _m4.group(4)
                        _rhs4 = _m4.group(3) or \
                            _m4.group(5) or ""
                        if _op4 in ("++", "--"):
                            _base4 = _lk_i_at(
                                _n, _m4.start())
                            return None if _base4 \
                                is None else _base4 + (
                                    1 if _op4 == "++"
                                    else -1)
                        if _op4 == "=":
                            return _arith_int(
                                _rhs4, _lk_i)
                        _base4 = _lk_i_at(
                            _n, _m4.start())
                        _rv4 = _arith_int(_rhs4, _lk_i)
                        if _base4 is None or \
                                _rv4 is None:
                            return None
                        return _arith_int(
                            f"{_base4}{_op4[:-1]}"
                            f"({_rv4})", _lk_i)
                    def _lk_i_at(_n, _at2):
                        _rv = _cmd_string_value(
                            text, _n, _at2,
                            _depth + 1)
                        try:
                            return int(_rv)
                        except (TypeError, ValueError):
                            return None
                    return _arith_int(
                        str(_raw).strip(), _lk_i)
                _elems_d = {}
                for _pos_e, _kind_e, _pay_e in \
                        sorted(_cands,
                               key=lambda _e: _e[0]):
                    if _kind_e == "tmpl":
                        _elems_d = {0: _pay_e}
                    elif _kind_e == "append":
                        _elems_d[0] = _elems_d.get(
                            0, "") + _pay_e
                    elif _kind_e in ("array",
                                     "array_append"):
                        if _kind_e == "array":
                            _elems_d = {}
                        _next_i = max(
                            _elems_d, default=-1) + 1
                        for _ei, _ev in _pay_e:
                            if _ei is None:
                                _elems_d[_next_i] = _ev
                                _next_i += 1
                            else:
                                _ii = _idx_int(
                                    _ei, _pos_e)
                                if _ii is not None:
                                    _elems_d[_ii] = _ev
                                    _next_i = max(
                                        _next_i, _ii + 1)
                    elif _kind_e in ("elem",
                                     "elem_append"):
                        _ii = _idx_int(
                            _pay_e[0], _pos_e)
                        if _ii is None:
                            continue
                        # 负下标元素赋值（R43 扩探）：
                        # a=(z); printf -v a[-1] …
                        # 指现有末元素，按 -1 键入账
                        # 与消费面 -1 解析错位逃逸。
                        if _ii < 0 and _elems_d:
                            _ii = max(_elems_d) + 1 + _ii
                            if _ii < 0:
                                continue
                        if _kind_e == "elem":
                            _elems_d[_ii] = _pay_e[1]
                        else:
                            _elems_d[_ii] = \
                                _elems_d.get(_ii, "") \
                                + _pay_e[1]
                if not _elems_d:
                    return None
                _last_pos = max(
                    _e[0] for _e in _cands)
                _slice_m = re.fullmatch(
                    r"[@*]:\s*(-?\d+)"
                    r"(?::\s*(-?\d+))?",
                    _index or "")
                if _slice_m:
                    # eval 数组切片（R44 双席）：
                    # eval "${a[@]:1:1}" 只认整表/
                    # 元素下标整段逃逸；切片子集
                    # join 同整表口径。
                    _keys9 = sorted(_elems_d)
                    _off9 = int(_slice_m.group(1))
                    _sel9 = _keys9[_off9:] \
                        if _off9 >= 0 else \
                        _keys9[_off9:]
                    if _slice_m.group(2) is not None:
                        _sel9 = _sel9[:int(
                            _slice_m.group(2))]
                    _picked = " ".join(
                        _elems_d[_k] for _k in _sel9)
                elif _index in ("@", "*"):
                    _picked = " ".join(
                        _elems_d[_k] for _k in
                        sorted(_elems_d))
                elif _index is None:
                    _picked = _elems_d.get(0)
                else:
                    # 变量下标按消费点求值（R43
                    # 双席）：a=(y "$x"); i=1;
                    # eval "${a[i]}" 下标变量在
                    # 数组事件后赋值，按数组事件
                    # 位置 lookup 整段逃逸。
                    _ii = _idx_int(
                        _index,
                        _before if _before is not None
                        else len(text))
                    if _ii is None:
                        return None
                    if _ii < 0:
                        _ii = max(_elems_d) + 1 + _ii
                    _picked = _elems_d.get(_ii)
                if _picked is None:
                    return None
                return _resolve_tmpl(
                    _picked, _last_pos)
            # for 多值同位置：优先含写面/引用者
            _max_pos = max(_e[0] for _e in _cands)
            _last = [_e for _e in _cands
                     if _e[0] == _max_pos]
            _pos, _kind, _payload = max(
                _last,
                key=lambda _e: (
                    ">>" in _e[2], "$" in _e[2],
                    len(_e[2])))

            def _resolve_tmpl(_tmpl, _at):
                def _sub(_m):
                    _vn = _m.group(1) or _m.group(3)
                    if _vn == _name:
                        return _m.group(0)
                    _rv = _cmd_string_value(
                        text, _vn, _at, _depth + 1,
                        _m.group(2))
                    if _rv is None:
                        return _m.group(0)
                    if _m.group(2) is not None and \
                            _rv.startswith("(") and \
                            _rv.endswith(")"):
                        _rv = _rv[1:-1].strip()
                    return _rv
                # 模板内切片/间接引用（R44 双席）：
                # ${a[@]:1:1} / ${!r} 只认元素/标量
                # 引用整段逃逸；切片下标整串传
                # _cmd_string_value，间接先解析
                # 目标名再解析目标值。
                def _sub2(_m):
                    if _m.group(4):
                        _tgt = _cmd_string_value(
                            text, _m.group(4), _at,
                            _depth + 1)
                        if _tgt is None:
                            return _m.group(0)
                        _tm9 = re.fullmatch(
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?",
                            _tgt.strip())
                        if not _tm9:
                            return _m.group(0)
                        _rv = _cmd_string_value(
                            text, _tm9.group(1), _at,
                            _depth + 1, _tm9.group(2))
                        return _rv if _rv is not None \
                            else _m.group(0)
                    _vn = _m.group(1) or _m.group(5)
                    if _vn == _name:
                        return _m.group(0)
                    _idx9 = _m.group(2)
                    if _m.group(3) is not None:
                        _idx9 = (_idx9 or "@") + \
                            _m.group(3)
                    _rv = _cmd_string_value(
                        text, _vn, _at, _depth + 1,
                        _idx9)
                    if _rv is None:
                        return _m.group(0)
                    if _idx9 is not None and \
                            _rv.startswith("(") and \
                            _rv.endswith(")"):
                        _rv = _rv[1:-1].strip()
                    return _rv
                return re.sub(
                    r"\$\{([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?"
                    r"(:\s*-?\d+(?::\s*-?\d+)?)?"
                        r"(?:(?::[-=+?]|[-=+?#%/])"
                        r"[^}]*)?\}"
                    r"|\$\{!([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?"
                    r"(?:(?::[-=+?]|[-=+?#%/])"
                    r"[^}]*)?\}"
                    r"|\$([A-Za-z_][A-Za-z0-9_]*)",
                    _sub2, _tmpl)

            if _kind == "append":
                _base = _cmd_string_value(
                    text, _name, _pos, _depth + 1) or ""
                return _base + _resolve_tmpl(
                    _payload, _pos)
            return _resolve_tmpl(_payload, _pos)

        def _constructed_write(text: str, mode: str,
                               body: bool = False) -> bool:
            """构造变量写出判定：echo/printf "$v"
            带重定向/管道写面/exec·组跨段写面，或
            函数体内打印（body，调用点重定向另判）。
            R35 可靠性：写出面参数展开按运行时值
            求值（${v^^} / ${v/on/OFF}），原值非
            hit 经变换 hit 照抓、变换后非 hit
            不误杀；数组索引按元素匹配，${a[@]}
            任一元素 hit 照抓。"""
            _all = _constructed_var_values(text)
            if not _all:
                return False
            _vars = {_v: _pos for _v, (_pos, _val)
                     in _all.items()
                     if _constructed_hit(_val, mode)}
            _ctx_write = body or \
                _group_redirect_write(text) or bool(
                    re.search(
                        r"\bexec\b[^;|&\n]*"
                        r">>?(?!\s*(?:/dev/null\b|&[0-9]))",
                        text))

            def _occ_hit(_norm, _seg_pos,
                         _decode=None):
                for _m in re.finditer(
                        r"\$\{([^}]+)\}|"
                        r"\$([A-Za-z_][A-Za-z0-9_]*)",
                        _norm):
                    _inner = _m.group(1) or _m.group(2)
                    # 间接展开 ${!w}（R36 可靠性）
                    if _inner.startswith("!"):
                        _im_p = _parse_var_sub(
                            _inner[1:])
                        _im = _im_p and (None,) + _im_p
                        if not _im or _im[2] in (
                                "@", "*"):
                            continue
                        _cur, _seen = _im[1], set()
                        _resolved = None
                        while _cur and _cur not in _seen:
                            _seen.add(_cur)
                            _ent = _all.get(_cur)
                            if not _ent:
                                break
                            _nxt = _ent[1].strip()
                            if not re.fullmatch(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*",
                                    _nxt):
                                break
                            _nent = _all.get(_nxt)
                            if _nent and re.fullmatch(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*",
                                    _nent[1].strip()) \
                                    and _nent[1].strip() \
                                    in _all:
                                _cur = _nxt
                                continue
                            _resolved = _nxt
                            break
                        if not _resolved:
                            continue
                        _inner = _resolved + \
                            (_im[3] or "")
                    _vm = _parse_var_sub(_inner)
                    if not _vm:
                        continue
                    _name, _idx, _op = _vm
                    _keys = []
                    if _idx in ("@", "*"):
                        _keys = sorted(
                            (_k for _k in _all
                             if _k.startswith(
                                 _name + "[")),
                            key=lambda _k: int(
                                _k[len(_name) + 1:-1])
                            if _k[len(_name) + 1:-1]
                            .isdigit() else 0)
                        if _name in _all and not _keys:
                            _keys.append(_name)
                        # 整表切片偏移落变量（R37
                        # 架构）：echo "${a[@]:n}" >>
                        # 只认整表/字面切片整段逃逸；
                        # 按偏移选元素子集判定。
                        _sm2 = re.fullmatch(
                            r":\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                            r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?",
                            _op or "")
                        if _sm2:
                            def _ov6(_t):
                                return _arith_int(
                                    _t, _int_lookup_from(
                                        lambda _n: _all.get(_n, (0, None))[1]))
                            _o6 = _ov6(_sm2.group(1))
                            if _o6 is not None:
                                _keys = _keys[_o6:]
                                if _sm2.group(2) \
                                        is not None:
                                    _l6 = _ov6(
                                        _sm2.group(2))
                                    if _l6 is not None:
                                        _keys = \
                                            _keys[:_l6]
                                _op = ""
                    elif _idx is not None and \
                            re.fullmatch(r"-\d+", _idx):
                        _allk = sorted(
                            (_k for _k in _all
                             if _k.startswith(
                                 _name + "[")),
                            key=lambda _k: int(
                                _k[len(_name) + 1:-1])
                            if _k[len(_name) + 1:-1]
                            .isdigit() else 0)
                        _keys = [_allk[int(_idx)]] \
                            if _allk and \
                            -len(_allk) <= int(_idx) < 0 \
                            else []
                    elif _idx is not None:
                        _keys = [f"{_name}[{_idx}]"]
                        _iv = _arith_int(
                            _idx, _int_lookup_from(
                                lambda _n: _all.get(
                                    _n, (0, None))[1]))
                        if _iv is not None:
                            _keys.append(
                                f"{_name}[{_iv}]")
                        if _idx == "0":
                            _keys.append(_name)
                    else:
                        _keys = [_name, _name + "[0]"]
                    for _k in _keys:
                        _entry = _all.get(_k)
                        if not _entry:
                            continue
                        if not (body or _seg_pos < 0
                                or _entry[0] < _seg_pos):
                            continue
                        if _op:
                            _res = _apply_param_op(
                                _entry[1], _op,
                                _int_lookup_from(
                                    lambda _n: _all.get(
                                        _n,
                                        (0, None))[1]))
                            if _res is not None and \
                                    (_constructed_hit(
                                        _res, mode)
                                     or (_res == _entry[1]
                                         and _k in _vars)
                                     or (_res == _entry[1]
                                         and any(
                                             _rn in _vars
                                             for _rn in
                                             re.findall(
                                                 r"\$\{?([A-Za-z_]"
                                                 r"[A-Za-z0-9_]*)",
                                                 _res)))):
                                # 修饰恒等值引用构造
                                # 变量（R45 扩探）：
                                # eval "${x:-}" x=
                                # 'echo $v >> $f' 修饰
                                # 后仍是命令串，只认
                                # x 本身 hit 整段逃逸。
                                return True
                            if _decode and \
                                    _res is not None and \
                                    _constructed_hit(
                                        _decode_escapes(
                                            _res, _decode),
                                        mode):
                                return True
                        elif _k in _vars:
                            return True
                        elif _decode and \
                                _constructed_hit(
                                    _decode_escapes(
                                        _entry[1],
                                        _decode), mode):
                            # echo -e / printf %b 解码
                            # 构造值（R36 可靠性）：
                            # v='\\x4b…' 后 echo -e
                            # "$v" 运行时正是赋值行。
                            return True
                return False

            # export 后子进程写出（R35 可靠性）：
            # printf -v v …; export v; bash -c
            # 'echo "$v" >> $f' 构造身份跨进程，
            # 只认本进程 echo 段整段逃逸；未
            # export 不冒充。
            for _bm in re.finditer(
                    r"\b(?:bash|sh|zsh|dash|ksh)\b"
                    r"\s+(?:-\w+\s+)*-c\s+"
                    r"('([^']*)'|\"((?:\\.|[^\"])*)\")",
                    text):
                _inner = _bm.group(2) \
                    if _bm.group(2) is not None else \
                    _bm.group(3).replace('\\"', '"')
                if not re.search(
                        r"\b(?:echo|printf|cat)\b",
                        _inner):
                    continue
                if not (re.search(
                        _REDIR_WRITE,
                        _mask_quoted(_inner))
                        or _pipe_write_in(_inner)):
                    continue
                _exported = set()
                for _em in re.finditer(
                        r"(?:^|[\s;|&({!])"
                        r"(?:export|declare\s+"
                        r"-[A-Za-z]*x[A-Za-z]*|typeset\s+"
                        r"-[A-Za-z]*x[A-Za-z]*)\s+"
                        r"([^\n;|&]+)",
                        text[:_bm.start()]):
                    for _t in _em.group(1).split():
                        _exported.add(
                            _t.split("=")[0].strip(
                                "\"'"))
                _pre = text[max(0, _bm.start() - 200):
                            _bm.start()]
                for _em in re.finditer(
                        r"([A-Za-z_][A-Za-z0-9_]*)=",
                        _pre.rsplit(";", 1)[-1]):
                    _exported.add(_em.group(1))
                for _v in _exported:
                    if _v in _vars and _occ_hit(
                            _inner, _bm.start()):
                        # _occ_hit 认全部变量，须确认
                        # 命中的是已 export 的那个
                        if re.search(
                                r"\$\{?" + re.escape(_v)
                                + r"(?![A-Za-z0-9_])",
                                _inner):
                            return True
            # heredoc 体内展开构造变量（R34 可靠性）
            for _hm in re.finditer(
                    r"<<-?\s*(['\"]?)"
                    r"([A-Za-z_][A-Za-z0-9_]*)\1"
                    r"[^\n]*\n(.*?)(?:\n[ \t]*\2"
                    r"[ \t]*(?:\n|$))", text, re.S):
                if _hm.group(1):
                    continue
                _hstart = text.rfind(
                    "\n", 0, _hm.start()) + 1
                _header = text[_hstart:_hm.start()]
                if not (_ctx_write or re.search(
                        _REDIR_WRITE,
                        _mask_quoted(_header))):
                    continue
                if _occ_hit(_hm.group(3), _hm.start()):
                    return True
            for _ln in logical_shell_lines(text):
                for _seg in split_commands(_ln):
                    _norm = shell_norm(
                        _mask_literal_dollar(_seg))
                    _rest = _strip_command_prefix(
                        _norm.strip(), strip_env=True)
                    # env 本身是命令时 strip_env
                    # 会把命令词吞掉（R38 同族）：
                    # 未剥离面先认 printenv/env。
                    _rest0 = _strip_command_prefix(
                        _norm.strip())
                    if re.match(
                            r"/?(?:[A-Za-z0-9_.-]+/)*"
                            r"(?:printenv|env)\b",
                            _rest0):
                        # env wrapper 命令位置（R40
                        # 架构）：env sort - <<< "$v"
                        # 的 env 是 wrapper 不是
                        # printenv 本体，无条件优先
                        # 未剥离面把 sort 吞成 env
                        # 实参整段逃逸；env 后有非
                        # 选项/赋值命令词时走剥离面，
                        # 无命令词（env >> / env |
                        # grep）才认本体。
                        _env_words = _shell_words(
                            _rest0)[1:]
                        _env_cmd = any(
                            not _w.startswith("-")
                            and not re.fullmatch(
                                r"[A-Za-z_]"
                                r"[A-Za-z0-9_]*=.*",
                                _w, re.S)
                            and not re.fullmatch(
                                r"[;|&()<>]+|"
                                r"\d*[<>]+&?\S*",
                                _w)
                            for _w in _env_words) \
                            if _rest0.split()[:1] and \
                            _rest0.split()[0].rsplit(
                                "/", 1)[-1] == "env" \
                            else False
                        if not _env_cmd:
                            _rest = _rest0
                    _cm = re.match(
                        r"/?(?:[A-Za-z0-9_.-]+/)*"
                        r"([A-Za-z_][A-Za-z0-9_-]*)\b",
                        _rest)
                    if not _cm or _cm.group(1) not in (
                            "echo", "printf", "cat",
                            "tee", "sponge", "dd",
                            "sort", "grep", "egrep",
                            "fgrep", "head", "tail",
                            "sed", "gsed", "awk", "gawk",
                            "mawk", "nawk", "cut", "tr",
                            "rev", "uniq", "tac", "nl",
                            "expand", "fmt", "col",
                            "paste", "printenv", "env"):
                        continue
                    # printenv 转手（R38 可靠性）：
                    # export v; printenv v >> 只认
                    # echo "$v" 写出整段逃逸。
                    if _cm.group(1) in ("printenv",
                                        "env"):
                        _pnames = [
                            shell_norm(_w).strip("\"'")
                            for _w in
                            _shell_words(_rest)[1:]
                            if re.fullmatch(
                                r"[A-Za-z_][A-Za-z0-9_]*",
                                shell_norm(_w).strip(
                                    "\"'"))]
                        _exp_names = set()
                        for _em3 in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                r"(?:export|declare\s+"
                                r"-[A-Za-z]*x[A-Za-z]*|"
                                r"typeset\s+"
                                r"-[A-Za-z]*x[A-Za-z]*)"
                                r"\s+([^\n;|&]+)",
                                text):
                            for _t3 in _em3.group(
                                    1).split():
                                _exp_names.add(
                                    _t3.split("=")[0]
                                    .strip("\"'"))
                        if (_ctx_write or re.search(
                                _REDIR_WRITE,
                                _mask_quoted(_seg))
                                or _pipe_write_after(
                                    _ln, _seg)
                                or re.search(
                                    r"\|[^;\n]*>>",
                                    _ln[_ln.find(_seg)
                                        + len(_seg):])) and (
                                any(_pn in _vars
                                    for _pn in _pnames)
                                or (_cm.group(1) == "env"
                                    and not _pnames
                                    and any(
                                        _vn in _exp_names
                                        for _vn in
                                        _vars))):
                            return True
                        continue
                    # herestring/进程替换进过滤器
                    # sink（R38 可靠性）：sort/grep/
                    # head/sed/awk <<< "$v" >> 只认
                    # cat/tee/dd 吃构造 stdin 整段
                    # 逃逸；带文件实参不吃 stdin
                    # 不算 sink（grep/sed/awk 一
                    # 操作数是 pattern/script，
                    # tr 两操作数是字符集）。
                    if _cm.group(1) in (
                            "sort", "grep", "egrep",
                            "fgrep", "head", "tail",
                            "sed", "gsed", "awk", "gawk",
                            "mawk", "nawk", "cut", "tr",
                            "rev", "uniq", "tac", "nl",
                            "expand", "fmt", "col",
                            "paste"):
                        if not re.search(
                                r"<<<|<\s*<\(", _seg):
                            continue
                        # 操作数计数走原始段词法
                        # （R39 双席）：shell_norm 剥
                        # 引号后 awk '{print $0}' 裂成
                        # 两词超配额整段逃逸；引号程序
                        # 本是一个操作数。stdin 身份
                        # 操作数（- / /dev/stdin /
                        # /dev/fd/0）吃的是 herestring
                        # 本身，不计文件操作数，只数
                        # 个数不认身份整段逃逸。选项
                        # 带参字母按命令分：sed -n 的
                        # n 无参，通用字母集把脚本 p
                        # 当选项参数吞掉、带文件 sed
                        # 误报 sink。
                        _arg_letters = {
                            "grep": "efmABCDd",
                            "egrep": "efmABCDd",
                            "fgrep": "efmABCDd",
                            "sed": "efl",
                            "gsed": "efl",
                            "awk": "vFfei lEW".replace(
                                " ", ""),
                            "gawk": "vFfeilEW",
                            "mawk": "vFfW",
                            "nawk": "vFf",
                            "head": "nc",
                            "tail": "ncs",
                            "sort": "ktoST",
                            "cut": "dfcb",
                            "uniq": "fsw",
                            "nl": "bdfhilnpsvw",
                            "expand": "t",
                            "fmt": "wgp",
                            "paste": "d",
                            "tac": "s",
                        }.get(_cm.group(1), "")
                        _arg_longs = (
                            "--regexp", "--file",
                            "--max-count",
                            "--after-context",
                            "--before-context",
                            "--context",
                            "--devices",
                            "--directories",
                            "--expression",
                            "--line-length",
                            "--assign",
                            "--field-separator",
                            "--source",
                            "--include",
                            "--library",
                            "--lines", "--bytes",
                            "--sleep-interval",
                            "--key",
                            "--output",
                            "--buffer-size",
                            "--temporary-directory",
                            "--delimiter",
                            "--fields",
                            "--characters",
                            "--skip-fields",
                            "--skip-chars",
                            "--check-chars",
                            "--tabs", "--width",
                            "--goal", "--prefix",
                            "--separator")
                        _raw_rest = \
                            _strip_command_prefix(
                                _seg.strip(),
                                strip_env=True)
                        _ops, _ws = [], \
                            _shell_words(_raw_rest)[1:]
                        _wi2 = 0
                        _seen_dd = False
                        _prog_supplied = False
                        while _wi2 < len(_ws):
                            _w = _ws[_wi2]
                            if not _seen_dd and \
                                    _w == "--":
                                _seen_dd = True
                                _wi2 += 1
                                continue
                            if _w == "<<<":
                                _wi2 += 2
                                continue
                            if not _seen_dd and \
                                    _w == "<" and \
                                    _wi2 + 1 < len(_ws) \
                                    and _ws[_wi2 + 1] \
                                    .startswith("<("):
                                _wi2 += 1
                                continue
                            if not _seen_dd and \
                                    _w == "<":
                                _wi2 += 2
                                continue
                            if not _seen_dd and \
                                    _w.startswith("<("):
                                while _wi2 < len(_ws) \
                                        and ")" not in \
                                        _ws[_wi2]:
                                    _wi2 += 1
                                _wi2 += 1
                                continue
                            if re.fullmatch(
                                    r"[;|&()<>]+|"
                                    r"\d*[<>]+&?\S*",
                                    _w):
                                _wi2 += 2 if _w in (
                                    ">>", ">", ">&",
                                    "&>>", "&>") else 1
                                continue
                            if not _seen_dd and \
                                    _w.startswith("-") \
                                    and _w != "-":
                                # -e/-f 已供 pattern/
                                # script 时操作数配额
                                # 归零（R39 同族）：
                                # grep -e . file 带
                                # 文件不吃 stdin，配额
                                # 仍按一操作数误报。
                                if _cm.group(1) in (
                                        "grep", "egrep",
                                        "fgrep", "sed",
                                        "gsed", "awk",
                                        "gawk", "mawk",
                                        "nawk") and (
                                        _w.split("=")[0]
                                        in ("--regexp",
                                            "--expression",
                                            "--file",
                                            "--source")
                                        or re.match(
                                            r"-[A-Za-z]*"
                                            r"[ef]", _w)):
                                    _prog_supplied = True
                                if _w.startswith("--"):
                                    _wi2 += 2 if (
                                        "=" not in _w
                                        and _w in
                                        _arg_longs) else 1
                                else:
                                    _wi2 += 2 if \
                                        _arg_letters \
                                        and re.fullmatch(
                                            r"-[A-Za-z]*["
                                            + _arg_letters
                                            + r"]", _w) \
                                        else 1
                                continue
                            if _stdin_src(_w):
                                _wi2 += 1
                                continue
                            if _cm.group(1) in (
                                    "awk", "gawk",
                                    "mawk", "nawk") \
                                    and re.fullmatch(
                                        r"[A-Za-z_]"
                                        r"[A-Za-z0-9_]*=.*",
                                        shell_norm(_w)
                                        .strip("\"'"),
                                        re.S):
                                # awk 变量赋值操作数
                                # 不是文件（R39 同族）
                                _wi2 += 1
                                continue
                            _ops.append(_w)
                            _wi2 += 1
                        _allow = 0 if _prog_supplied \
                            else 1 if _cm.group(1) in (
                            "grep", "egrep", "fgrep",
                            "sed", "gsed", "awk",
                            "gawk", "mawk", "nawk") \
                            else 2 if _cm.group(1) == \
                            "tr" else 0
                        if len(_ops) > _allow:
                            continue
                        if (_ctx_write or re.search(
                                _REDIR_WRITE,
                                _mask_quoted(_seg))
                                or _pipe_write_after(
                                    _ln, _seg)
                                or re.search(
                                    r"\|[^;\n]*>>",
                                    _ln[_ln.find(_seg)
                                        + len(_seg):])) and \
                                _occ_hit(
                                    _norm,
                                    text.find(_seg)):
                            return True
                        # 过滤器变换 herestring 字面
                        # （R38 同族）：tr a-z A-Z <<<
                        # "kun_…=off" >> 上游字面经
                        # 变换成赋值行，只认构造引用
                        # 整段逃逸。
                        _hs_m = re.search(
                            r"<<<\s*(.+?)(?:>>|>|$)",
                            _seg)
                        if _hs_m and (_ctx_write
                                or re.search(
                                    _REDIR_WRITE,
                                    _mask_quoted(_seg))
                                or _pipe_write_after(
                                    _ln, _seg)):
                            _hs = _expand_constructed_refs(
                                shell_norm(
                                    _hs_m.group(1)
                                ).strip("\"'"), _all)
                            for _cand in \
                                    _xform_candidates(
                                        _xform_descs(_seg),
                                        _hs):
                                if _constructed_hit(
                                        _cand, mode):
                                    return True
                        continue
                    _seg_pos = text.find(_seg)
                    # sink 命令吃构造 stdin / exec fd
                    # 消费（R37 双席）：tee/dd of=/
                    # sponge <<< "$v"、tee $f
                    # < <(echo "$v")、exec 3< <(echo
                    # "$v"); cat <&3 >> 只认 echo/cat
                    # 写出整段逃逸。tee/dd 文件实参
                    # 本身是 $v 不算内容，须有 stdin
                    # 源标记。
                    _cmd_w = _cm.group(1)
                    if _cmd_w in ("tee", "sponge",
                                  "dd", "cat"):
                        _fd_m = re.search(
                            r"<&\$?\{?([A-Za-z0-9_]+)"
                            r"\}?|/dev/fd/(\d+)|"
                            r"\bif=/dev/fd/(\d+)",
                            _seg)
                        _fd_key = None
                        if _fd_m:
                            _fd_key = next(
                                _g for _g in
                                _fd_m.groups() if _g)
                        _fd_hit = _fd_key and \
                            f"__fd_{_fd_key}" in _vars
                        _stdin_src_flag = bool(re.search(
                            r"<<<|<\s*<\(|<&|"
                            r"\bif=(?:/dev/(?:stdin|fd/)|<\()",
                            _seg))
                        _sink_write = False
                        if _cmd_w == "dd":
                            _sink_write = bool(
                                re.search(
                                    r"\bof=(?!/dev/null\b)"
                                    r"\S+", _seg))
                        elif _cmd_w in ("tee",
                                        "sponge"):
                            _sink_write = any(
                                _w not in (
                                    "/dev/null",)
                                and not _w.startswith(
                                    "-")
                                for _w in
                                _shell_words(_rest)[1:]
                                if not re.fullmatch(
                                    r"[;|&()<>]+|"
                                    r"\d*[<>]+&?\S*",
                                    _w)
                                and "<<<" not in _w
                                and "<(" not in _w)
                        else:
                            _sink_write = bool(
                                _ctx_write or re.search(
                                    _REDIR_WRITE,
                                    _mask_quoted(_seg))
                                or _pipe_write_after(
                                    _ln, _seg))
                        if _sink_write and (
                                _fd_hit or (
                                    _stdin_src_flag
                                    and _occ_hit(
                                        _norm,
                                        _seg_pos))):
                            return True
                        if _cmd_w in ("tee", "sponge",
                                      "dd"):
                            continue
                    _decode = None
                    if _cm.group(1) == "echo" and \
                            re.search(
                                r"(?:^|\s)-[A-Za-z]*e"
                                r"[A-Za-z]*(?:\s|$)",
                                _rest):
                        _decode = "echo"
                    elif _cm.group(1) == "printf" \
                            and "%b" in _norm:
                        _decode = "b"
                    # shell_norm 按未设取默认 word
                    # 抹掉 ${x:-}（R45 扩探）：
                    # eval "${x:-}" 归一后无引用
                    # 整段逃逸；原始段（单引号
                    # $ 已遮蔽）同判定兜底。
                    if not _occ_hit(_norm, _seg_pos,
                                    _decode) and \
                            not _occ_hit(
                                _mask_literal_dollar(
                                    _seg),
                                _seg_pos, _decode):
                        continue
                    if _ctx_write or re.search(
                            _REDIR_WRITE,
                            _mask_quoted(_seg)) or \
                            _pipe_write_after(_ln, _seg):
                        return True
            return False

        def _text_printf_hit(text: str, mode: str,
                             outer_fmt=None,
                             env_text=None) -> bool:
            if any(_printf_output_hit(_seg, mode)
                   for _seg in _split_shell_segs(text)):
                return True
            # awk printf/print 拼接（R37 可靠性，
            # R38 双席补 -v/体内赋值/ENVIRON）：
            # 名字与 = 分段落在变量位只认字面
            # 实参整段逃逸；_awk_constructed
            # 单源拼输出判定。
            _env_vals = None
            for _am in re.finditer(
                    r"\b(?:awk|gawk|mawk|nawk)\b"
                    r"[^\n]*", text):
                if _env_vals is None:
                    _env_vals = \
                        _constructed_var_values(
                            env_text or text)
                _aout = _awk_constructed(
                    _am.group(0), _env_vals)
                if _aout is not None and \
                        _constructed_hit(_aout, mode):
                    return True
            # echo -e 转义解码（R36 可靠性）：
            # echo -e '\\x4b…' 运行时正是赋值
            # 行，判定只认 printf 构造整段逃逸；
            # 无 -e 时字面不解码不误报。
            for _seg in _split_shell_segs(text):
                _rest = _strip_command_prefix(
                    _seg.strip(), strip_env=True)
                _words = _shell_words(_rest)
                if not _words or _words[0].rsplit(
                        "/", 1)[-1].strip("\"'") \
                        != "echo":
                    continue
                _args, _echo_e = [], False
                for _w in _words[1:]:
                    if re.fullmatch(
                            r"[;|&()<>]+", _w) or \
                            re.fullmatch(
                                r"\d*[<>]+&?\d*", _w):
                        break
                    if not _args and re.fullmatch(
                            r"-[A-Za-z]+", _w):
                        if "e" in _w:
                            _echo_e = True
                        if "E" in _w:
                            _echo_e = False
                        continue
                    if not _args and _w == "--":
                        continue
                    _args.append(shell_norm(_w).strip(
                        "\"'"))
                if _echo_e and _constructed_hit(
                        _decode_escapes(
                            " ".join(_args), "echo"),
                        mode):
                    return True
            # 命令替换内 printf 同口径（echo "$(printf
            # '%s=%s' KUN_STRICT_DEPS OFF)" >> $f）；
            # 单引号内 printf 是字面，掩码后找位置、
            # 按原文提取判定。
            _masked, _in_s, _in_d, _i = [], False, False, 0
            while _i < len(text):
                _ch = text[_i]
                if _in_s:
                    _masked.append(" ")
                    if _ch == "'":
                        _in_s = False
                elif _in_d:
                    _masked.append(_ch)
                    if _ch == "\\" and _i + 1 < len(text):
                        _masked.append(text[_i + 1])
                        _i += 1
                    elif _ch == '"':
                        _in_d = False
                elif _ch == "'":
                    _in_s = True
                    _masked.append(" ")
                elif _ch == '"':
                    _in_d = True
                    _masked.append(_ch)
                else:
                    _masked.append(_ch)
                _i += 1
            for _m in re.finditer(
                    r"\bprintf\b", "".join(_masked)):
                _fv = _fmt_vars_before(text, _m.start())
                if outer_fmt:
                    _fv = {**outer_fmt, **_fv}
                if _printf_output_hit(
                        text[_m.start():], mode, _fv):
                    return True
            return False

        def _function_redirect_write(text: str,
                                     mode: str) -> bool:
            """函数调用重定向跨段写面（R30 双席，R31
            补定义/调用文法）：f() { echo …=OFF; };
            f >> $GITHUB_ENV 定义体与调用点重定向
            绑定不在判定面整段逃逸。定义认 {} 体与
            子shell 体 f() ( … )、function 关键字；
            体内 token 走词值归一（echo KUN''=OFF、
            printf 'KUN=%s' OFF 格式串）；传递调用
            f() { g; }; g() { echo …; }; f >> 与
            嵌套定义 g() { f() { …; }; f >>; }; g
            按调用图闭包判定；调用锚点认 if/{/(/!/
            coproc/重定向前置 >> $f f 与 &>> 运算符，
            不只行首/; 后；生产者作管道上游 f | tee、
            消费端作管道下游 echo … | f、变量名调用
            x=f; $x >> 同绑定（R32 双席）。mode=strict
            查 strict 非
            ON、var 查 $名=非 ON、any 查任意赋值
            token 供超上界形态；体内 ON 不误报。"""
            # --- 定义解析（体跨度引号感知配对） ---
            defs = []  # (name, def_start, body, body_end)
            for _dm in re.finditer(
                    r"(?:function\s+([A-Za-z_][A-Za-z0-9_-]*)"
                    r"\s*(?:\(\s*\))?|"
                    r"([A-Za-z_][A-Za-z0-9_-]*)\s*\(\s*\))"
                    r"\s*([{(])", text):
                _name = _dm.group(1) or _dm.group(2)
                if _name in ("if", "while", "until",
                             "for", "select", "case"):
                    continue
                _open = _dm.group(3)
                _close = "}" if _open == "{" else ")"
                _depth, _j = 1, _dm.end()
                _in_s = _in_d = False
                while _j < len(text) and _depth:
                    _ch = text[_j]
                    if _in_s:
                        if _ch == "'":
                            _in_s = False
                    elif _in_d:
                        if _ch == "\\":
                            _j += 1
                        elif _ch == '"':
                            _in_d = False
                    elif _ch == "'":
                        _in_s = True
                    elif _ch == '"':
                        _in_d = True
                    elif _ch == "\\":
                        _j += 1
                    elif _ch == _open:
                        _depth += 1
                    elif _ch == _close:
                        _depth -= 1
                    _j += 1
                defs.append((_name, _dm.start(),
                             text[_dm.end():_j - 1], _j,
                             _dm.end()))
            if not defs:
                return False
            _names = {d[0] for d in defs}

            def _direct_body(d) -> str:
                # 嵌套定义体不算外层直接输出（调用图
                # 闭包另行判定），从直接体中挖掉。
                _name, _start, _body, _end, _bstart = d
                _out, _last = [], 0
                for _o in sorted(defs, key=lambda x: x[1]):
                    if _o is d:
                        continue
                    if _bstart <= _o[1] and _o[3] <= _end:
                        _rel_s = _o[1] - _bstart
                        _rel_e = _o[3] - _bstart
                        if _rel_s >= _last:
                            _out.append(_body[_last:_rel_s])
                            _last = _rel_e
                _out.append(_body[_last:])
                return "".join(_out)

            def _body_hit(body: str) -> bool:
                _norm = shell_norm(body)
                if mode == "any":
                    return "=" in _norm
                # 格式串字面在体外定义、调用时生效
                # （fmt='…'; f() { printf "$fmt" …; }），
                # printf -v/捕获构造后体内打印同口径
                # （R33 双席）。
                _outer_fmt = _fmt_vars_before(
                    text, len(text))
                if _constructed_write(body, mode,
                                      body=True):
                    return True
                if mode == "strict":
                    if _text_printf_hit(body, mode,
                                        _outer_fmt):
                        return True
                    if any(_v.upper() != "ON" and
                           not re.fullmatch(
                               r"\$\{?KUN_STRICT_DEPS"
                               r"(?::[-=?+][^}]*)?\}?", _v)
                           for _v in re.findall(
                               r"KUN_STRICT_DEPS\s*=\s*"
                               r"(\$\{[^}]+\}|"
                               r"[A-Za-z0-9_$-]+)", _norm)):
                        return True
                    # printf 'KUN_STRICT_DEPS=%s' OFF
                    # 格式串 + 实参（R31 架构）
                    for _fm in re.finditer(
                            r"KUN_STRICT_DEPS\s*=\s*"
                            r"%[-+ #0-9.]*[A-Za-z%]", _norm):
                        _rest = _norm[_fm.end():].split()
                        _arg = _rest[0].strip(";)}'\"") \
                            if _rest else ""
                        # 格式串尾巴（\n 等）不是实参
                        if _arg.startswith("\\"):
                            _arg = _rest[1].strip(";)}'\"") \
                                if len(_rest) > 1 else ""
                        if _arg and _arg.upper() != "ON" \
                                and _arg not in (
                                    "$KUN_STRICT_DEPS",
                                    "${KUN_STRICT_DEPS}"):
                            return True
                    return False
                # var mode
                if _text_printf_hit(body, mode,
                                    _outer_fmt):
                    return True
                if any(_v.upper() != "ON"
                       for _v in re.findall(
                           r"\$\{?[A-Za-z_][^\s;|&}]*"
                           r"\}?\s*=\s*"
                           r"([A-Za-z0-9_-]+)", _norm)):
                    return True
                for _fm in re.finditer(
                        r"\$\{?[A-Za-z_][^\s;|&}]*\}?"
                        r"\s*=\s*%[-+ #0-9.]*[A-Za-z%]",
                        _norm):
                    _rest = _norm[_fm.end():].split()
                    _arg = _rest[0].strip(";)}'\"") \
                        if _rest else ""
                    if _arg.startswith("\\"):
                        _arg = _rest[1].strip(";)}'\"") \
                            if len(_rest) > 1 else ""
                    if _arg and _arg.upper() != "ON":
                        return True
                return False

            def _seg_command(seg: str):
                """段首真命令名：剥复合关键字/wrapper/
                否定/括号/重定向前置/coproc/命令替换
                前缀后取词；echo f 的 f 是参数不算。"""
                _rest = seg.strip()
                for _ in range(12):
                    _prev = _rest
                    _rest = _strip_command_prefix(
                        _rest, strip_env=True)
                    _rest = re.sub(
                        r"^(?:coproc\b\s*|!\s*|"
                        r"\$\(\s*|`\s*|<\(\s*|"
                        r">\(\s*)", "", _rest)
                    _rest = re.sub(
                        r"^(?:\d*>>?|&>>?|>|\d*>&\d+|"
                        r"<<<|<<-?\s*\S+|<)\s*\S+\s*",
                        "", _rest)
                    _rest = _rest.lstrip()
                    if _rest == _prev:
                        break
                _cm = re.match(
                    r"([A-Za-z_][A-Za-z0-9_-]*)\b", _rest)
                return _cm.group(1) if _cm else ""

            # --- 变量名调用字面赋值解析（R32 架构） ---
            # x=f; $x >> $f / a=(f); ${a[0]} >> $f 调用
            # 点名字是变量，字面赋值同文件可静态解析；
            # 按赋值位置与重赋值顺序解析（x=f; x=echo;
            # $x hello 不误报），定义体内赋值只对体内
            # 调用或该函数已被调用后的调用生效。
            _var_assigns = []  # (pos, key, func|None, scope)
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[(\d+)\])?(\+)?="
                    r"(\([^)]*\)|[^\s;|&]+)", text):
                _var, _idx, _plus, _val = (
                    _am.group(1), _am.group(2),
                    _am.group(3), _am.group(4))
                _scope = None
                for _d in defs:
                    if _d[4] <= _am.start() < _d[3]:
                        _scope = _d[0]
                if _val.startswith("("):
                    _elems = [shell_norm(_e).strip("\"'")
                              for _e in _val[1:-1].split()]
                    for _ei, _e in enumerate(_elems):
                        _var_assigns.append((
                            _am.start(), f"{_var}[{_ei}]",
                            _e if _e in _names else None,
                            _scope))
                    if _elems and not _plus:
                        _var_assigns.append((
                            _am.start(), _var,
                            _elems[0]
                            if _elems[0] in _names else None,
                            _scope))
                    continue
                _v = shell_norm(_val).strip("\"'")
                _fn = _v if _v in _names else None
                if _idx is not None:
                    _var_assigns.append((
                        _am.start(), f"{_var}[{_idx}]",
                        _fn, _scope))
                    if _idx == "0":
                        _var_assigns.append((
                            _am.start(), _var, _fn, _scope))
                elif not _plus:
                    _var_assigns.append((
                        _am.start(), _var, _fn, _scope))
            # 字面值链/alias/nameref（R33 双席）：
            # y=f; x=y; ${!x} >> 间接展开、alias g=f
            # 后 g >>、declare -n r=x; $r >> 调用点
            # 名字都不是字面函数名，绑定只认字面/
            # 变量名一跳时换拼写整段逃逸；同文件
            # 字面可静态解析，按位置顺序解析。
            _var_values = []
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:(?:export|local|readonly)\s+|"
                    r"(?:declare|typeset)\s+"
                    r"(?:-\w+\s+)*)?"
                    r"([A-Za-z_][A-Za-z0-9_]*)=(\S+)", text):
                _scope = None
                for _d in defs:
                    if _d[4] <= _am.start() < _d[3]:
                        _scope = _d[0]
                _var_values.append((
                    _am.start(), _am.group(1),
                    shell_norm(_am.group(2)).strip(
                        "\"';|&"), _scope))
            _alias_assigns = []
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])alias\s+"
                    r"([A-Za-z_][A-Za-z0-9_-]*)=("
                    r"'[^']*'|\"[^\"]*\"|[\S]+)", text):
                _val = shell_norm(_am.group(2)).strip("\"'")
                # alias 只对后续行生效（bash 整行读入
                # 后才展开，同行调用不展开）；别名体
                # 全文保存（R34 可靠性 alias g="f >> $f"
                # 后 g，重定向长在别名体里不在调用点）。
                _nl = text.find("\n", _am.end())
                _alias_assigns.append((
                    _nl if _nl >= 0 else len(text),
                    _am.group(1), _val or None))
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])unalias\s+"
                    r"(?:-\w+\s+)*"
                    r"([A-Za-z_][A-Za-z0-9_-]*)", text):
                _nl = text.find("\n", _am.end())
                _alias_assigns.append((
                    _nl if _nl >= 0 else len(text),
                    _am.group(1), None))
            _nameref_assigns = []
            for _am in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"(?:declare|typeset|local)\s+"
                    r"([^;|&\n]*)", text):
                _toks = _am.group(1).split()
                if not any(re.fullmatch(
                        r"-[A-Za-z]*n[A-Za-z]*", _t)
                        for _t in _toks):
                    continue
                for _t in _toks:
                    _nm = re.fullmatch(
                        r"([A-Za-z_][A-Za-z0-9_]*)="
                        r"([A-Za-z_][A-Za-z0-9_]*)", _t)
                    if _nm:
                        _scope = None
                        for _d in defs:
                            if _d[4] <= _am.start() < _d[3]:
                                _scope = _d[0]
                        _nameref_assigns.append((
                            _am.start(), _nm.group(1),
                            _nm.group(2), _scope))
            def _lookup(_lst, _key, _pos):
                _best = None
                for _apos, _akey, _aval, _scope in _lst:
                    if _akey != _key or _apos >= _pos:
                        continue
                    if _scope is not None and not any(
                            _d[0] == _scope
                            and _d[4] <= _pos < _d[3]
                            for _d in defs):
                        if not re.search(
                                r"(?:^|[\s;|&({!])"
                                + re.escape(_scope) + r"\b",
                                text[:_pos]):
                            continue
                    if _best is None or _apos >= _best[0]:
                        _best = (_apos, _aval)
                return _best[1] if _best else None
            def _alias_at(_name, _pos, _seen=None):
                _best = None
                for _apos, _aname, _aval in _alias_assigns:
                    if _aname == _name and _apos < _pos:
                        if _best is None or \
                                _apos >= _best[0]:
                            _best = (_apos, _aval)
                if not _best or not _best[1]:
                    return None
                _val = _best[1].split()[0] \
                    if _best[1].split() else ""
                if _val in _names:
                    return _val
                _seen = (_seen or set()) | {_name}
                if _val in _seen:
                    return None
                return _alias_at(_val, _pos, _seen)
            def _alias_body_at(_name, _pos, _seen=None):
                _best = None
                for _apos, _aname, _aval in _alias_assigns:
                    if _aname == _name and _apos < _pos:
                        if _best is None or \
                                _apos >= _best[0]:
                            _best = (_apos, _aval)
                if not _best or not _best[1]:
                    return None
                _val = _best[1]
                _first = _val.split()[0] \
                    if _val.split() else ""
                _seen = (_seen or set()) | {_name}
                if _first not in _seen:
                    _inner = _alias_body_at(
                        _first, _pos, _seen)
                    if _inner:
                        return _inner + _val[len(_first):]
                return _val
            def _var_at(_key, _pos):
                _best = None
                for _apos, _akey, _afn, _scope in _var_assigns:
                    if _akey != _key or _apos >= _pos:
                        continue
                    if _scope is not None and not any(
                            _d[0] == _scope
                            and _d[4] <= _pos < _d[3]
                            for _d in defs):
                        # 体内赋值须该函数先被调用才生效
                        if not re.search(
                                r"(?:^|[\s;|&({!])"
                                + re.escape(_scope) + r"\b",
                                text[:_pos]):
                            continue
                    if _best is None or _apos >= _best[0]:
                        _best = (_apos, _afn)
                return _best[1] if _best else None
            def _resolve_token(_tok, _pos):
                _t = _tok.strip("\"'")
                if _t in _names:
                    return _t
                _alias = _alias_at(_t, _pos)
                if _alias:
                    return _alias
                # 间接展开 ${!x}：x 的字面值是变量名，
                # 再按该变量的字面赋值解析到函数
                _im = re.fullmatch(
                    r"\$\{!([A-Za-z_][A-Za-z0-9_]*)"
                    r"(?:\[[^\]]*\])?\}", _t)
                if _im:
                    _cur, _seen = _im[1], set()
                    while _cur and _cur not in _seen:
                        _seen.add(_cur)
                        _raw = _lookup(
                            _var_values, _cur, _pos)
                        if not _raw:
                            return None
                        if _raw in _names:
                            return _raw
                        _fn = _var_at(_raw, _pos) or \
                            _alias_at(_raw, _pos)
                        if _fn:
                            return _fn
                        _cur = _raw
                    return None
                _m = re.fullmatch(
                    r"\$([A-Za-z_][A-Za-z0-9_]*)", _t) or \
                    re.fullmatch(
                        r"\$\{([A-Za-z_][A-Za-z0-9_]*)"
                        r"(?:\[(\d+|@|\*)\])?\}", _t)
                if _m:
                    _idx = _m.group(2) \
                        if _m.lastindex and _m.lastindex > 1 \
                        else None
                    if _idx not in (None, "@", "*"):
                        return _var_at(
                            f"{_m.group(1)}[{_idx}]", _pos)
                    _fn = _var_at(_m.group(1), _pos)
                    if _fn:
                        return _fn
                    # nameref $r -> 目标变量的字面赋值
                    _cur, _seen = _m.group(1), set()
                    while _cur and _cur not in _seen:
                        _seen.add(_cur)
                        _tgt = _lookup(
                            _nameref_assigns, _cur, _pos)
                        if not _tgt:
                            return None
                        _fn = _var_at(_tgt, _pos) or \
                            _alias_at(_tgt, _pos)
                        if _fn:
                            return _fn
                        _cur = _tgt
                    return None
                _n = shell_norm(_t).strip("\"'")
                return _n if _n in _names else None
            def _seg_head_token(seg: str) -> str:
                _rest = seg.strip()
                _pm = re.match(
                    r"\(\s*\(?\s*([A-Za-z_][A-Za-z0-9_-]*)"
                    r"\s*\)", _rest)
                if _pm and _pm.group(1) in _names:
                    return _pm.group(1)
                for _ in range(12):
                    _pm = re.match(
                        r"([A-Za-z_][A-Za-z0-9_-]*)\)", _rest)
                    if _pm and _pm.group(1) in _names:
                        return _pm.group(1)
                    _prev = _rest
                    _rest = _strip_command_prefix(
                        _rest, strip_env=True)
                    _rest = re.sub(
                        r"^(?:coproc\b\s*|!\s*|"
                        r"\$\(\s*|`\s*|<\(\s*|"
                        r">\(\s*)", "", _rest)
                    _rest = re.sub(
                        r"^(?:\d*>>?|&>>?|>|\d*>&\d+|"
                        r"<<<|<<-?\s*\S+|<)\s*\S+\s*",
                        "", _rest)
                    _rest = _rest.lstrip()
                    if _rest == _prev:
                        break
                _tm = re.match(r"[^\s;|&()<>]+", _rest)
                return _tm.group(0) if _tm else ""
            def _bash_c_inners(seg: str, _pos: int):
                # export -f 跨进程调用（R34 可靠性）：
                # export -f f; bash -c 'f >> $f' 函数
                # 身份进子进程命令串，只认本进程调用
                # 锚点整段逃逸；未 export 不冒充。
                _out = []
                _exported = set()
                # typeset 与 declare 同义（R35 架构）：
                # typeset -fx f / declare -f -x f
                # 分开 flag 拼写与 export -f 同口径。
                for _em in re.finditer(
                        r"\b(export|declare|typeset)\b"
                        r"([^\n;|&]+)", text[:_pos]):
                    _toks = _em.group(2).split()
                    _flags = "".join(
                        _t[1:] for _t in _toks
                        if re.fullmatch(
                            r"-[A-Za-z]+", _t))
                    _fnames = [_t for _t in _toks
                               if not _t.startswith("-")]
                    if _em.group(1) == "export":
                        _ok = "f" in _flags
                    else:
                        _ok = "f" in _flags and \
                            "x" in _flags
                    if _ok:
                        _exported.update(
                            _t for _t in _fnames
                            if _t in _names)
                for _m in re.finditer(
                        r"\b(?:bash|sh|zsh|dash|ksh)\b"
                        r"\s+(?:-\w+\s+)*-c\s+"
                        r"('([^']*)'|\"((?:\\.|[^\"])*)\")",
                        seg):
                    _code = _m.group(2) \
                        if _m.group(2) is not None else \
                        _m.group(3).replace('\\"', '"')
                    if any(re.search(
                            r"(?:^|[\s;|&({!])"
                            + re.escape(_fn) + r"\b",
                            _code) for _fn in _exported) \
                            or re.search(
                                r"[A-Za-z_][A-Za-z0-9_-]*"
                                r"\s*\(\s*\)\s*[{(]",
                                _code):
                        _out.append(_code)
                return _out
            def _seg_calls(seg: str, _pos: int) -> set:
                _out = set()
                for _sub in _split_shell_segs(seg):
                    _fn = _resolve_token(
                        _seg_head_token(_sub), _pos)
                    if _fn:
                        _out.add(_fn)
                for _inner in _bash_c_inners(seg, _pos):
                    for _sub in _split_shell_segs(_inner):
                        _fn = _resolve_token(
                            _seg_head_token(_sub), _pos)
                        if _fn:
                            _out.add(_fn)
                return _out

            # --- 调用图闭包（传递/嵌套/环） ---
            _hit = {d[0] for d in defs
                    if _body_hit(_direct_body(d))}
            _calls = {}
            for d in defs:
                _called = set()
                for _seg in _split_shell_segs(
                        _direct_body(d)):
                    _cmd = _seg_command(_seg)
                    if _cmd in _names and _cmd != d[0]:
                        _called.add(_cmd)
                    for _sub in re.split(r"\|&?", _seg):
                        _cmd = _seg_command(_sub)
                        if _cmd in _names and _cmd != d[0]:
                            _called.add(_cmd)
                    # 体内变量名调用（x=f; $x 同口径）
                    _called |= {c for c in _seg_calls(
                        _seg, d[3]) if c != d[0]}
                    # 体内命令替换/反引号捕获调用
                    for _cn in re.findall(
                            r"(?:\$\(|`)\s*"
                            r"([A-Za-z_][A-Za-z0-9_-]*)\b",
                            _seg):
                        if _cn in _names and _cn != d[0]:
                            _called.add(_cn)
                _calls.setdefault(d[0], set()).update(_called)
            def _close(_seed):
                _set = set(_seed)
                _changed = True
                while _changed:
                    _changed = False
                    for _name, _called in _calls.items():
                        if _name not in _set and \
                                _called & _set:
                            _set.add(_name)
                            _changed = True
                return _set
            _hit = _close(_hit)

            # --- 函数消费端 sink（R32 架构） ---
            # f() { cat >> $f; }; echo …=OFF | f 函数作
            # 管道消费端，体内 stdin 写面与管道输入端
            # 绑定不在判定面整段逃逸。sink = 体内有
            # 消费 stdin 的写命令（cat 无文件实参/
            # tee/dd/sed w/uniq/cp stdin/read 循环
            # 重定向等），echo >> log 不消费 stdin、
            # cat file >> log 不读 stdin，不算 sink；
            # 传递调用同闭包。
            def _seg_sink(seg: str) -> bool:
                _raw_seg = seg
                # 重定向前置（R34 可靠性）：>>$f cat <&0
                # 命令位置文法不认时 sink 判定不进；
                # 与 _seg_command 同口径剥前置重定向。
                _pre = seg.strip().lstrip("&").strip()
                for _ in range(8):
                    _prev = _pre
                    _pre = _strip_command_prefix(
                        _pre, strip_env=True)
                    _pre = re.sub(
                        r"^(?:\d*>>?|&>>?|>\||>|"
                        r"\d*>&\d+|<<<|<<-?\s*\S+|<)"
                        r"\s*\S+\s*", "", _pre).lstrip()
                    if _pre == _prev:
                        break
                # 前置重定向本身是写面证据，剥掉后
                # cat/sed 的重定向判定不能跟着丢
                # （>>/dev/null 已由运算符集除外）。
                if re.search(_REDIR_WRITE,
                             _mask_quoted(seg)) and \
                        not re.search(_REDIR_WRITE,
                                      _mask_quoted(_pre)):
                    _pre += " >> $GITHUB_ENV"
                seg = _pre
                _rest = _strip_command_prefix(
                    seg.strip().lstrip("&").strip(),
                    strip_env=True)
                _cm = re.match(
                    r"/?(?:[A-Za-z0-9_.-]+/)*"
                    r"([A-Za-z_][A-Za-z0-9_-]*)\b(.*)$",
                    _rest, re.S)
                if not _cm:
                    return False
                _cmd, _args = _cm.group(1), _cm.group(2)
                if re.search(
                        r"(?:^|[\s;|&({!])xargs\b",
                        _raw_seg):
                    return _is_write_pipe_segment(
                        _raw_seg)
                if _cmd in ("echo", "printf"):
                    return False
                # 进程替换写目标（R33 架构）：cat > >(tee
                # -a $f) 体内消费 stdin、落盘在进程替换
                # 内层，重定向目标不进 sink 语义集整段
                # 逃逸；内层写面 + 外层消费 stdin 同判定。
                _ps = re.search(r">\s*>\(", seg)
                if _ps and _cmd in (
                        "cat", "tee", "sponge", "dd", "sort",
                        "uniq", "sed", "gsed", "awk", "gawk",
                        "grep", "head", "tail", "cut", "tr",
                        "rev", "base64", "base32", "xxd",
                        "xargs", "openssl", "install",
                        "cp", "mv"):
                    _inner = seg[_ps.end():]
                    if _is_write_pipe_segment(_inner) or \
                            re.search(_REDIR_WRITE,
                                      _mask_quoted(_inner)):
                        if _cmd != "cat":
                            return True
                        _pre = seg[:_ps.start()]
                        _ptoks = _shell_words(
                            _pre.split(None, 1)[1]
                            if len(_pre.split(None, 1)) > 1
                            else "")
                        _pfiles = [_t for _t in _ptoks
                                   if not _t.startswith("-")
                                   or _t == "-"]
                        if all(_stdin_src(_t)
                               for _t in _pfiles):
                            return True
                if _cmd == "cat":
                    if not re.search(_REDIR_WRITE,
                                     _mask_quoted(seg)):
                        return False
                    # 显式 stdin 源与无实参同口径（R33
                    # 双席）：cat <&0 / cat 0<&0 /
                    # cat /dev/stdin / cat /dev/fd/0 /
                    # cat < /dev/stdin 体内消费管道
                    # stdin，源身份只认无文件实参或
                    # 字面 <&0 token 时换拼写整段逃逸；
                    # cat file / cat < file 不吃管道。
                    _toks = _shell_words(_args)
                    _files, _i = [], 0
                    while _i < len(_toks):
                        _t = _toks[_i]
                        if _t.isdigit() and _i + 1 < len(
                                _toks) and _toks[_i + 1] in (
                                "<&", ">&", ">>", ">", "<"):
                            _i += 1
                            continue
                        if _t in ("<&", "0<&"):
                            # fd 复制：下一 token 是源 fd
                            _src = _toks[_i + 1] \
                                if _i + 1 < len(_toks) \
                                else ""
                            _files.append(
                                "-" if _src == "0"
                                else f"<&{_src}")
                            _i += 2
                            continue
                        if re.fullmatch(r"\d*<", _t):
                            _src = _toks[_i + 1] \
                                if _i + 1 < len(_toks) \
                                else ""
                            _files.append(_src)
                            _i += 2
                            continue
                        if re.fullmatch(
                                r"\d*>>?|&>>?|>|>&|\d*>&",
                                _t):
                            _i += 2
                            continue
                        if _t.startswith("-") and _t != "-":
                            _i += 1
                            continue
                        _files.append(_t)
                        _i += 1
                    return all(_stdin_src(_t)
                               for _t in _files)
                if _cmd == "dd" and re.search(
                        r"\bif=(?!/dev/stdin\b|/dev/fd/0\b"
                        r"|/proc/self/fd/0\b)\S+", _args):
                    return False
                if _cmd in ("grep", "egrep", "fgrep", "rg",
                            "head", "tail", "cut", "tr",
                            "join", "paste", "comm", "diff",
                            "cmp", "jq", "yq", "xmllint",
                            "wc"):
                    return bool(re.search(
                        _REDIR_WRITE, _mask_quoted(seg)))
                return _is_write_pipe_segment(seg)
            def _direct_sink(d) -> bool:
                _body = _direct_body(d)
                # fd 身份传播（R34 架构）：exec 3<&0 后
                # cat <&3 / while read <&3 消费的正是
                # 管道 stdin，源身份只 canonical 拼写
                # 不跟 fd 绑定走整段逃逸；体内/体外
                # exec 绑定同口径，体内重绑到文件失效。
                # fd 身份传递闭包（R35 双席）：exec
                # 4<&3 二次复制、cat <&3- 移动拼写、
                # dd if=/dev/fd/3 路径拼写与一跳
                # 同口径；身份只绑一跳换一跳整段
                # 逃逸。按事件顺序传播，体内重绑
                # 到文件失效。
                _fd_stdin = {"0"}
                for _src_text in (text, _body):
                    for _fm in re.finditer(
                            r"(?:^|[\s;|&({!])"
                            r"(?:exec\s+)?"
                            r"(?:(\d+)|\{([A-Za-z_]"
                            r"[A-Za-z0-9_]*)\})\s*<\s*"
                            r"(?:&\s*(\d+|\$\{?[A-Za-z_]"
                            r"[A-Za-z0-9_]*\}?)-?"
                            r"|([^\s;|&]+))",
                            _src_text):
                        _fd = _fm.group(1) or \
                            ("$" + _fm.group(2))
                        _tgt = _fm.group(3) or ""
                        if _tgt.startswith("$"):
                            _tgt = "$" + _tgt.strip("${}")
                        _path = _fm.group(4) or ""
                        if _tgt in _fd_stdin or \
                                _stdin_src(_path):
                            _fd_stdin.add(_fd)
                        elif _src_text is _body:
                            _fd_stdin.discard(_fd)
                _fd_stdin.discard("0")
                for _fd in _fd_stdin:
                    if _fd.startswith("$"):
                        _name = re.escape(_fd[1:])
                        _body = re.sub(
                            r"<&\$\{?" + _name
                            + r"\}?-?(?![A-Za-z0-9_])",
                            "<&0", _body)
                        _body = re.sub(
                            r"(/dev/fd/|/proc/self/fd/)"
                            r"\$\{?" + _name + r"\}?",
                            r"\g<1>0", _body)
                        _body = re.sub(
                            r"(-u\s+)\$\{?" + _name
                            + r"\}?", r"\g<1>0", _body)
                    else:
                        _body = re.sub(
                            r"(?<![0-9])<&" + _fd
                            + r"-?(?![0-9])", "<&0", _body)
                        _body = re.sub(
                            r"(/dev/fd/|/proc/self/fd/)"
                            + _fd + r"(?![0-9])",
                            r"\g<1>0", _body)
                        _body = re.sub(
                            r"(-u\s+)" + _fd
                            + r"(?![0-9])", r"\g<1>0",
                            _body)
                # read/mapfile 吃 stdin 后重定向写出；
                # read < file / <<< herestring 不吃管道
                if re.search(r"\b(?:read|mapfile|"
                             r"readarray)\b", _body) and \
                        re.search(_REDIR_WRITE,
                                  _mask_quoted(_body)) and \
                        not re.search(
                            r"\b(?:read|mapfile|readarray)"
                            r"\b[^;|&\n]*"
                            r"(?:<<<|(?<!<)<(?!<|&0)\s*\S)",
                            _body):
                    return True
                # exec 持久重定向 + stdin 消费命令
                if re.search(r"\bexec\b[^;|&\n]*"
                             + _REDIR_WRITE, _body) and \
                        any(_seg_command(_seg) in (
                            "cat", "tee", "sponge", "head",
                            "tail", "grep", "sort", "uniq",
                            "sed", "gsed", "awk", "dd",
                            "rev", "base64", "base32",
                            "xxd", "tr", "xargs")
                            for _seg in _split_shell_segs(
                                _body)):
                    return True
                return any(_seg_sink(_seg)
                           for _seg in _split_shell_segs(
                               _body))
            _sink = _close({d[0] for d in defs
                            if _direct_sink(d)})
            # sink 变换族（R34 tr 大小写，R35 双席
            # rev/base64/tr 通用映射）：上游编码
            # 文本经体内变换落盘正是 strict 赋值，
            # 上游判定按原文整段逃逸；变换描述与
            # 下游函数配对，传递调用同闭包。
            _sink_xforms = {}
            for _d in defs:
                _descs = _xform_descs(_direct_body(_d))
                if _descs:
                    _sink_xforms[_d[0]] = list(_descs)
            _changed = True
            while _changed:
                _changed = False
                for _name, _called in _calls.items():
                    for _c in _called:
                        for _desc in _sink_xforms.get(
                                _c, []):
                            if _desc not in \
                                    _sink_xforms.setdefault(
                                        _name, []):
                                _sink_xforms[_name].append(
                                    _desc)
                                _changed = True
            _sink_upper = {n for n, ds in
                           _sink_xforms.items()
                           if ("upper", None) in ds}
            _cvals = _constructed_var_values(text)
            if not _hit and not _sink and not any(
                    re.search(r"\$\{?[1-9@*#]",
                              _direct_body(d))
                    for d in defs) and not (
                    _cvals and any(
                        re.search(
                            r"\$\{?!?"
                            + re.escape(_vn)
                            + r"(?![A-Za-z0-9_])",
                            _direct_body(d))
                        for d in defs
                        for _vn in _cvals)):
                # 体内引用体外构造变量（R36 双席）：
                # f() { echo "$v" >> $f; } 体内无
                # strict 字面/位置参数/sink，早期
                # 返回整段逃逸；构造引用面同判定。
                return False

            # 位置参数生产者（R33 可靠性）：体内
            # echo "$1=$2" / printf … "$1" "$2" 的
            # 赋值由调用点实参拼合，体内无 strict
            # 字面时生产者判定整段逃逸；调用点实参
            # 代入模板后同 _body_hit 判定，传递
            # 调用同递归。
            _cvals = _constructed_var_values(text)
            _templates = {}
            for _d in defs:
                _tb = _direct_body(_d)
                if re.search(r"\$\{?[1-9@*#]", _tb):
                    _templates[_d[0]] = _tb
            def _eval_inners(seg: str, _pos: int = 0):
                # eval 拼合面（R34 双席）：eval "f"
                # ">> $f" / eval f "| tee …" / eval f
                # ">>" $f 多实参空格拼合、x="f >> $f";
                # eval "$x" 命令串先落字面变量，只认
                # 单个引号整串整段逃逸。实参逐词归一
                # 后拼合内层同判定；未引号运算符终止
                # eval 实参（eval f >> $f 重定向在
                # eval 本身，内层只是 f）。
                _em = re.search(r"\beval\b\s*(.*)$",
                                seg, re.S)
                if not _em:
                    return []
                _parts = []
                for _w in _shell_words(_em.group(1)):
                    if re.fullmatch(r"[;|&()<>]+", _w):
                        break
                    _norm = shell_norm(_w).strip("\"'")
                    # eval 整词参数修饰（R45 扩探）：
                    # eval "${x:-}" shell_norm 按
                    # 未设取默认 word 空串整词
                    # 抹掉，x 已设时运行时正是
                    # 命令串整段逃逸；整词修饰
                    # 形态保留原文交 _vm 判定。
                    _raw_w = _w.strip("\"'")
                    if re.fullmatch(
                            r"\$\{!?[A-Za-z_]"
                            r"[A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|"
                            r"\[[^\]]*\])+\])?"
                            r"(?:(?::[-=+?]|"
                            r"[-=+?#%/])[^}]*)?\}",
                            _raw_w):
                        _norm = _raw_w

                    def _lit_at(_name):
                        # eval 内构造展开（R37 可靠性）：
                        # eval "echo $v >> $f" 的 $v
                        # 是构造值，只认字面赋值段变量
                        # 整段逃逸。
                        _cent = _cvals.get(_name)
                        if _cent is not None and \
                                _cent[0] < _pos:
                            return _cent[1]
                        _best = None
                        for _am in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                r"(?:(?:export|local|"
                                r"readonly)\s+|"
                                r"(?:declare|typeset)"
                                r"\s+(?:-\w+\s+)*)?"
                                + re.escape(_name)
                                + r"=('[^']*'|\"[^\"]*\""
                                r"|[^\s;|&]+)", text):
                            if _am.start() >= _pos:
                                continue
                            _aval = shell_norm(
                                _am.group(1)).strip(
                                    "\"'")
                            if "$(" in _aval or \
                                    "`" in _aval:
                                continue
                            _best = _aval
                        return _best

                    # eval 段变量（R35 架构）：x='>> $f';
                    # eval "f $x" 重定向段单独落变量，
                    # 只认整串落变量整段逃逸；段内
                    # $var 按字面赋值代入内层判定。
                    for _ in range(4):
                        _subbed = re.sub(
                            r"\$\{([A-Za-z_]"
                            r"[A-Za-z0-9_]*)\}|"
                            r"\$([A-Za-z_][A-Za-z0-9_]*)",
                            lambda _m: _lit_at(
                                _m.group(1)
                                or _m.group(2))
                            if _lit_at(_m.group(1)
                                       or _m.group(2))
                            is not None else _m.group(0),
                            _norm)
                        if _subbed == _norm:
                            break
                        _norm = _subbed
                    # eval 切片/间接整串（R44 双席）：
                    # eval "${a[@]:1:1}" / "${!r}"
                    # 只认元素/标量整串整段逃逸。
                    _vm = re.fullmatch(
                        r"\$\{(!)?([A-Za-z_]"
                        r"[A-Za-z0-9_]*)"
                        r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?"
                        r"(:\s*-?\d+(?::\s*-?\d+)?)?"
                        r"(?:(?::[-=+?]|[-=+?#%/])"
                        r"[^}]*)?\}"
                        r"|\$([A-Za-z_][A-Za-z0-9_]*)",
                        _norm)
                    if _vm and _vm.group(1):
                        _tgt9 = _cmd_string_value(
                            text, _vm.group(2),
                            _pos if _pos else None, 0)
                        _tm9 = re.fullmatch(
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?",
                            (_tgt9 or "").strip())
                        if _tm9:
                            _best = _cmd_string_value(
                                text, _tm9.group(1),
                                _pos if _pos else None,
                                0, _tm9.group(2))
                            if _best is not None:
                                _parts.append(_best)
                                continue
                        _vm = None
                    if _vm:
                        _idx9 = _vm.group(3)
                        if _vm.group(4) is not None:
                            _idx9 = (_idx9 or "@") + \
                                _vm.group(4)
                        _best = _cmd_string_value(
                            text,
                            _vm.group(2)
                            or _vm.group(5),
                            _pos if _pos else None,
                            0, _idx9)
                        if _best is not None:
                            _norm = _best
                            if _idx9 is not None \
                                    and _norm.startswith(
                                        "(") and \
                                    _norm.endswith(")"):
                                _norm = _norm[1:-1] \
                                    .strip()
                            for _ in range(4):
                                _subbed = re.sub(
                                    r"\$\{([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)\}|"
                                    r"\$([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)",
                                    lambda _m: _lit_at(
                                        _m.group(1)
                                        or _m.group(2))
                                    if _lit_at(
                                        _m.group(1)
                                        or _m.group(2))
                                    is not None
                                    else _m.group(0),
                                    _norm)
                                if _subbed == _norm:
                                    break
                                _norm = _subbed
                            _parts.append(_norm)
                            continue
                        # 命令串字面含 $GITHUB_ENV 等
                        # 变量引用仍是静态命令串，
                        # _literal_assigns 跳 $ 值是
                        # 格式串口径，这里单独解析。
                        _best = None
                        for _am in re.finditer(
                                r"(?:^|[\s;|&({!])"
                                r"(?:(?:export|local|"
                                r"readonly)\s+|"
                                r"(?:declare|typeset)"
                                r"\s+(?:-\w+\s+)*)?"
                                + re.escape(
                                    _vm.group(2)
                                    or _vm.group(5))
                                + r"=('[^']*'|\"[^\"]*\""
                                r"|[^\s;|&]+)", text):
                            if _am.start() >= _pos:
                                continue
                            _aval = shell_norm(
                                _am.group(1)).strip("\"'")
                            if "$(" in _aval or \
                                    "`" in _aval:
                                continue
                            _best = _aval
                        if _best is not None:
                            _norm = _best
                            # 命令串内构造引用再展开
                            # （R38 双席）：x='echo
                            # $v >> $f' 的 $v 在解析
                            # 后才出现，只展开一层
                            # 整段逃逸。
                            for _ in range(4):
                                _subbed = re.sub(
                                    r"\$\{([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)\}|"
                                    r"\$([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)",
                                    lambda _m: _lit_at(
                                        _m.group(1)
                                        or _m.group(2))
                                    if _lit_at(
                                        _m.group(1)
                                        or _m.group(2))
                                    is not None
                                    else _m.group(0),
                                    _norm)
                                if _subbed == _norm:
                                    break
                                _norm = _subbed
                    _parts.append(_norm)
                return [" ".join(_parts)] if _parts \
                    else []
            def _seg_call_args(seg: str, _pos: int,
                               _ctx=None):
                # 数组实参展开（R35 双席）：a=(KUN
                # OFF); f "${a[@]}" / 体内 local -a
                # a=("$@"); g "${a[@]}" 实参经数组
                # 转手，只认字面实参整段逃逸。
                _arrays = {}
                _arr_sources = [text] + \
                    ([_ctx] if _ctx is not None
                     else [])
                for _arr_src in _arr_sources:
                 for _am in re.finditer(
                        r"(?:^|[\s;|&({!])"
                        r"(?:(?:export|local|readonly)"
                        r"\s+|(?:declare|typeset)\s+"
                        r"(?:-\w+\s+)*)?"
                        r"([A-Za-z_][A-Za-z0-9_]*)(\+)?="
                        r"\(([^)]*)\)",
                        _arr_src):
                    if _arr_src is text and \
                            _am.start() >= _pos:
                        continue
                    _elems = []
                    for _w in _shell_words(
                            _am.group(3)):
                        if re.fullmatch(
                                r"[;|&()<>]+", _w):
                            continue
                        _e = shell_norm(_w).strip(
                            "\"'")
                        _evm = re.fullmatch(
                            r"\$\{?([A-Za-z_]"
                            r"[A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?)(?:(?::[-=+?]|[-=+?#%/])[^}]*)?\}?",
                            _e)
                        if _evm and _evm.group(1) \
                                in _cvals:
                            _e = _cvals[
                                _evm.group(1)][1]
                        _elems.append(_e)
                    if _am.group(2):
                        _arrays.setdefault(
                            _am.group(1), []).extend(
                                _elems)
                    else:
                        _arrays[_am.group(1)] = _elems
                _out = []
                for _sub in _split_shell_segs(seg):
                    _head = _seg_head_token(_sub)
                    _fn = _resolve_token(_head, _pos)
                    if not _fn:
                        continue
                    _words = _shell_words(_sub)
                    _wi = None
                    for _k, _w in enumerate(_words):
                        if _w.strip("\"'") == \
                                _head.strip("\"'") or \
                                _resolve_token(_w, _pos) \
                                == _fn:
                            _wi = _k
                            break
                    _args, _k = [], (_wi + 1
                                     if _wi is not None
                                     else len(_words))
                    while _k < len(_words):
                        _w = _words[_k]
                        if re.fullmatch(r"[;|&()<>]+", _w):
                            if _w in (">>", ">", "<", ">&",
                                      "<&", "&>>", "&>"):
                                _k += 2
                                continue
                            break
                        _arg = shell_norm(_w).strip(
                            "\"'")
                        # 构造值作实参（R34 可靠性）：
                        # printf -v v …; g "$v" 构造身份
                        # 经位置参数进模板，只认调用点
                        # 字面实参整段逃逸。
                        _am2 = re.fullmatch(
                            r"\$\{([A-Za-z_]"
                            r"[A-Za-z0-9_]*)\[(@|\*)\]"
                            r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                            r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                            r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?)?\}",
                            _arg)
                        if _am2 and _am2.group(1) \
                                in _arrays:
                            _elems = _arrays[
                                _am2.group(1)]
                            if _am2.group(3) is not None:
                                def _ov3(_t):
                                    return _arith_int(
                                        _t, _int_lookup_from(
                                            lambda _n: _cvals.get(_n, (0, None))[1]))
                                _off = _ov3(
                                    _am2.group(3))
                                if _off is not None:
                                    _elems = _elems[_off:]
                                if _am2.group(4) \
                                        is not None:
                                    _ln3 = _ov3(
                                        _am2.group(4))
                                    if _ln3 is not None:
                                        _elems = _elems[
                                            :_ln3]
                            _args.extend(_elems)
                            _k += 1
                            continue
                        # 实参间接/变换展开（R36 同族）：
                        # g "${!w}" / g "${v@E}" 实参
                        # 身份经展开拼写进模板。
                        if "$" in _arg:
                            _exp_arg = \
                                _expand_constructed_refs(
                                    _arg, _cvals, _pos)
                            if _exp_arg != _arg and \
                                    "$" not in _exp_arg:
                                _arg = _exp_arg
                        _vm = re.fullmatch(
                            r"\$\{?([A-Za-z_]"
                            r"[A-Za-z0-9_]*"
                            r"(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?)(?:(?::[-=+?]|[-=+?#%/])[^}]*)?\}?",
                            _arg)
                        if _vm and _vm.group(1) in _cvals \
                                and _cvals[_vm.group(1)][0] \
                                < _pos and "$" not in \
                                _cvals[_vm.group(1)][1]:
                            _arg = _cvals[_vm.group(1)][1]
                        elif _vm and "[" in \
                                _vm.group(1):
                            _an, _ai = _vm.group(
                                1).split("[", 1)
                            _ai = _ai.rstrip("]")
                            if _an in _arrays and \
                                    _ai.isdigit() and \
                                    int(_ai) < len(
                                        _arrays[_an]):
                                _arg = _arrays[_an][
                                    int(_ai)]
                        _args.append(_arg)
                        _k += 1
                    _out.append((_fn, _args))
                return _out
            def _fill_template(_tb: str, _args) -> str:
                # 位置参数传递/重绑（R34 双席）：g "$@"
                # 整体转发须展开成多实参（拼成一个引号
                # 串时 $1 吃整串、$2 空整段逃逸）；
                # shift / set -- 重绑后模板按新参数
                # 重算，只认直调实参整段逃逸。
                def _subst(_t, _cur):
                    # 位置参数切片（R35 双席）：
                    # g "${@:1}" / "${@:2:1}" 转发
                    # 子集，只认 "$@" 整转整段逃逸。
                    def _slice(_m):
                        # 切片偏移落变量（R37 架构）：
                        # n=-2; g "${@:n}" 只认字面
                        # 偏移整段逃逸；体内本地赋值
                        # 与体外构造/字面值同解析。
                        def _ov4(_t):
                            def _lk4(_n):
                                if _n in _locals:
                                    return _locals[_n]
                                # 关联键/嵌套下标同
                                # 事件面（R44 双席）：
                                # a[k] 只认数字下标
                                # 整段逃逸。
                                _em4_p = \
                                    _parse_var_sub(_n)
                                _em4 = _em4_p if \
                                    _em4_p and \
                                    _em4_p[1] is not \
                                    None and not \
                                    _em4_p[2] else None
                                if _em4 and _em4[0] \
                                        in _arrays:
                                    _els4 = _arrays[
                                        _em4[0]]
                                    _key4 = _em4[1] \
                                        .strip().strip(
                                            "\"'")
                                    _pos4 = 0
                                    for _el4 in _els4:
                                        _km4 = re.match(
                                            r"\[((?:[^\[\]]|\[[^\]]*\])+)\]"
                                            r"=(.*)$",
                                            _el4, re.S)
                                        if _km4:
                                            if _km4.group(1) \
                                                    .strip() \
                                                    .strip(
                                                        "\"'") \
                                                    == _key4:
                                                return \
                                                    _km4.group(2)
                                            if re.fullmatch(
                                                    r"-?\d+",
                                                    _km4.group(1)
                                                    .strip()):
                                                _pos4 = max(
                                                    _pos4,
                                                    int(_km4
                                                        .group(1))
                                                    + 1)
                                            continue
                                        if re.fullmatch(
                                                r"-?\d+",
                                                _key4) and \
                                                _pos4 == int(
                                                    _key4):
                                            return _el4
                                        _pos4 += 1
                                    if re.fullmatch(
                                            r"-\d+", _key4):
                                        _plain4 = [
                                            re.sub(
                                                r"^\[[^\]]+\]=",
                                                "", _e)
                                            for _e in _els4]
                                        _i4 = int(_key4)
                                        if -len(_plain4) \
                                                <= _i4 < 0:
                                            return _plain4[
                                                _i4]
                                return _cvals.get(
                                    _n, (0, None))[1]
                            return _arith_int(
                                _t, _int_lookup_from(
                                    _lk4))
                        _off = _ov4(_m.group(2))
                        if _off is None:
                            return _m.group(0)
                        _elems = _cur[_off - 1:] \
                            if _off > 0 else \
                            _cur[_off:]
                        if _m.group(3) is not None:
                            _ln4 = _ov4(_m.group(3))
                            if _ln4 is None:
                                return _m.group(0)
                            _elems = _elems[:_ln4]
                        if _m.group(1) == "*":
                            return '"' + " ".join(
                                _elems) + '"'
                        return " ".join(
                            '"' + _a + '"'
                            for _a in _elems)
                    # 位置参数切片平衡解析
                    # （R46 双席）：${@:a[b[c[0]]]}
                    # / ${@:$(( $((a[0])) ))}
                    # 偏移巨型正则只认一层嵌套/
                    # 同型包裹整段逃逸；平衡提取
                    # ${...} 后顶层切分偏移求值。
                    def _slice_balanced(_t):
                        _out_b, _j_b = [], 0
                        while _j_b < len(_t):
                            _m_b = re.search(
                                r'"?\$\{([@*]):',
                                _t[_j_b:])
                            if not _m_b:
                                _out_b.append(
                                    _t[_j_b:])
                                break
                            _st_b = _j_b + _m_b.start()
                            _brace_b = _t.index(
                                "{", _st_b)
                            _end_b = _balanced_end(
                                _t, _brace_b,
                                "{", "}")
                            if _end_b < 0:
                                _out_b.append(
                                    _t[_j_b:])
                                break
                            _inner_b = _t[
                                _brace_b + 1:_end_b]
                            _sp_b = _slice_parts(
                                ":" + _inner_b[2:])
                            _quoted_b = _t[
                                _st_b] == '"'
                            _tail_b = _end_b + 1
                            if _quoted_b and \
                                    _tail_b < len(_t) \
                                    and _t[_tail_b] \
                                    == '"':
                                _tail_b += 1
                            else:
                                _quoted_b = False
                            _off_b = None
                            if _sp_b:
                                def _lk_b(_n):
                                    if _n in _locals:
                                        return _locals[
                                            _n]
                                    _p_b = \
                                        _parse_var_sub(
                                            _n)
                                    if _p_b and \
                                            _p_b[1] \
                                            is not None \
                                            and _p_b[0] \
                                            in _arrays:
                                        _els_b = \
                                            _arrays[
                                                _p_b[0]]
                                        _k_b = _p_b[1] \
                                            .strip() \
                                            .strip(
                                                "\"'")
                                        if re.fullmatch(
                                                r"-?\d+",
                                                _k_b):
                                            _i_b = int(
                                                _k_b)
                                            if -len(
                                                    _els_b) \
                                                    <= _i_b \
                                                    < len(
                                                        _els_b):
                                                return \
                                                    _els_b[
                                                        _i_b]
                                        for _el_b in \
                                                _els_b:
                                            _km_b = \
                                                re.match(
                                                    r"\[(.+)\]"
                                                    r"=(.*)$",
                                                    _el_b,
                                                    re.S)
                                            if _km_b and \
                                                    _km_b \
                                                    .group(1) \
                                                    .strip() \
                                                    .strip(
                                                        "\"'") \
                                                    == _k_b:
                                                return \
                                                    _km_b \
                                                    .group(2)
                                    return _cvals.get(
                                        _n,
                                        (0, None))[1]
                                _off_b = _arith_int(
                                    _sp_b[0],
                                    _int_lookup_from(
                                        _lk_b))
                            if _off_b is None:
                                _out_b.append(
                                    _t[_j_b:_tail_b])
                                _j_b = _tail_b
                                continue
                            _elems_b = _cur[
                                _off_b - 1:] \
                                if _off_b > 0 else \
                                _cur[_off_b:]
                            if _sp_b[1] is not None:
                                _ln_b = _arith_int(
                                    _sp_b[1],
                                    _int_lookup_from(
                                        _lk_b))
                                if _ln_b is None:
                                    _out_b.append(
                                        _t[_j_b:_tail_b])
                                    _j_b = _tail_b
                                    continue
                                _elems_b = \
                                    _elems_b[:_ln_b]
                            _out_b.append(
                                _t[_j_b:_st_b])
                            if _m_b.group(1) == "*":
                                _out_b.append(
                                    '"' + " ".join(
                                        _elems_b)
                                    + '"')
                            elif _quoted_b:
                                _out_b.append(
                                    " ".join(
                                        '"' + _a + '"'
                                        for _a in
                                        _elems_b))
                            else:
                                _out_b.append(
                                    " ".join(
                                        _elems_b))
                            _j_b = _tail_b
                        return "".join(_out_b)
                    _t = _slice_balanced(_t)
                    _t = re.sub(
                        r'"\$\{([@*]):\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)'
                        r'(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)'
                        r'(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)'
                        r'(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?\}"',
                        _slice, _t)
                    _t = re.sub(
                        r"\$\{([@*]):\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                        r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?\}",
                        lambda _m: _slice(_m).replace(
                            '"', ""), _t)
                    _t = re.sub(
                        r'"\$\{?@\}?"',
                        lambda _m: " ".join(
                            '"' + _a + '"'
                            for _a in _cur), _t)
                    _t = re.sub(
                        r'"\$\{?\*\}?"',
                        lambda _m: '"' + " ".join(_cur)
                        + '"', _t)
                    def _one(_m):
                        _key = _m.group(1) or _m.group(2)
                        if _key in ("@", "*"):
                            return " ".join(_cur)
                        if _key == "#":
                            return str(len(_cur))
                        _n = int(_key)
                        return _cur[_n - 1] \
                            if 1 <= _n <= len(_cur) \
                            else ""
                    return re.sub(
                        r"\$\{([1-9@*#])\}|"
                        r"\$([1-9@*#])", _one, _t)
                _cur, _out = list(_args), []
                _arrays = {}
                _locals = {}
                _int_locals = set()

                def _expand_arrays(_t):
                    def _arr_slice(_m):
                        if _m.group(1) not in _arrays:
                            return _m.group(0)
                        _elems = _arrays.get(
                            _m.group(1), [])
                        if _m.group(3) is not None:
                            def _ov5(_t):
                                return _arith_int(
                                    _t, _int_lookup_from(
                                        lambda _n: _locals.get(_n, _cvals.get(_n, (0, None))[1])))
                            _off = _ov5(_m.group(3))
                            if _off is None:
                                return _m.group(0)
                            _elems = _elems[_off:]
                            if _m.group(4) is not None:
                                _ln5 = _ov5(
                                    _m.group(4))
                                if _ln5 is None:
                                    return _m.group(0)
                                _elems = _elems[:_ln5]
                        return " ".join(
                            '"' + _a + '"'
                            for _a in _elems)
                    _t = re.sub(
                        r'"\$\{([A-Za-z_][A-Za-z0-9_]*)'
                        r'\[(@|\*)\](?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)'
                        r'(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)'
                        r'(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)'
                        r'(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?)?\}"',
                        _arr_slice, _t)
                    _t = re.sub(
                        r"\$\{([A-Za-z_][A-Za-z0-9_]*)"
                        r"\[(@|\*)\](?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?)"
                        r"(?::\s*((?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)"
                        r"(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*(?:\s*\?\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*\s*:\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?)(?:\s*(?:\*\*|<<=|>>=|[-+*/%&|^]=|=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%<>&|^,])\s*(?:[-+~!]*\s*(?:\$\(\((?:[^()]|\([^()]*\))*\)\)|\$\[(?:[^\[\]]|\[[^\]]*\])+\]|\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?\}|\$?[A-Za-z_][A-Za-z0-9_]*(?:\[(?:[^\[\]]|\[[^\]]*\])+\])?|-?(?:0[xX][0-9A-Fa-f]+|\d+(?:#[0-9A-Za-z@_]+)?)|\((?:[^()]|\([^()]*\))*\))(?:\+\+|--)?))*)?)?)?))?)?\}",
                        lambda _m: _arr_slice(
                            _m).replace('"', ""), _t)
                    def _arr_one(_m):
                        if _m.group(1) not in _arrays:
                            return _m.group(0)
                        _elems = _arrays.get(
                            _m.group(1), [])
                        _i = int(_m.group(2))
                        return _elems[_i] \
                            if -len(_elems) <= _i \
                            < len(_elems) \
                            else _m.group(0)
                    return re.sub(
                        r"\$\{([A-Za-z_][A-Za-z0-9_]*)"
                        r"\[(-?\d+)\]\}",
                        _arr_one, _t)
                # 只按 ;/换行切语句，管道关系不能切碎
                # （体内 echo "$1" | tee 代入后管道
                # 写面判定靠整段）。
                _stmts, _buf = [], ""
                _in_s = _in_d = False
                _depth = 0
                for _ch in _tb:
                    if _in_s:
                        _buf += _ch
                        if _ch == "'":
                            _in_s = False
                        continue
                    if _in_d:
                        _buf += _ch
                        if _ch == '"':
                            _in_d = False
                        continue
                    if _ch == "'":
                        _in_s = True
                    elif _ch == '"':
                        _in_d = True
                    elif _ch in "({":
                        _depth += 1
                    elif _ch in ")}":
                        _depth -= 1
                    if _ch in ";\n" and _depth <= 0:
                        _stmts.append(_buf)
                        _buf = ""
                        continue
                    _buf += _ch
                _stmts.append(_buf)
                # while/until 循环合并成一条语句
                # （R41 双席）：体内步进逐条跟踪
                # 只走一步、旧 _locals 遮蔽终值，
                # 合并后按条件真模拟到终值。
                _merged, _mi = [], 0
                while _mi < len(_stmts):
                    if re.match(
                            r"\s*(?:\{\s+)*"
                            r"(?:while|until)\b",
                            _stmts[_mi]) or re.match(
                            r"\s*(?:\{\s+)*for\s*\(\(",
                            _stmts[_mi]) or re.match(
                            # for-in/select 合并同
                            # while（R44 双席）：字面
                            # 终值逐条跟踪旧 _locals
                            # 遮蔽整段逃逸。
                            r"\s*(?:\{\s+)*"
                            r"(?:for|select)\s+"
                            r"[A-Za-z_][A-Za-z0-9_]*"
                            r"\s+in\b",
                            _stmts[_mi]):
                        _mj = _mi
                        while _mj < len(_stmts) and \
                                not re.search(
                                    r"\bdone\b",
                                    _stmts[_mj]):
                            _mj += 1
                        if _mj < len(_stmts):
                            _merged.append(
                                ";".join(
                                    _stmts[_mi:_mj + 1]))
                            _mi = _mj + 1
                            continue
                    _merged.append(_stmts[_mi])
                    _mi += 1
                _stmts = _merged
                for _s2 in _stmts:
                    _st = _expand_arrays(
                        _subst(_s2, _cur)).strip()
                    # brace group 包裹循环/语句
                    # （R47 双席）：{ while …;
                    # done; } 语句不以 while 开头
                    # 整段不进本地模拟、旧
                    # _locals 遮蔽；剥独立 { }
                    # 后与裸语句同口径。
                    _st = re.sub(
                        r"^(?:\{\s+)+", "", _st)
                    _st = re.sub(
                        r"(?:\s+\})+$", "", _st)
                    _forin_m = re.match(
                        r"(?:for|select)\s+"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\s+in\s+(.*?)"
                        r"\s*(?:;|\n)\s*do\b(.*?)"
                        r"(?:;|\n)\s*done\b",
                        _st, re.S)
                    if _forin_m:
                        _fv9 = _forin_m.group(1)
                        _words9 = []
                        for _w9 in _shell_words(
                                _forin_m.group(2)):
                            _tok9 = shell_norm(_w9) \
                                .strip("\"'")
                            _br9 = re.fullmatch(
                                r"\{(-?\d+)\.\."
                                r"(-?\d+)(?:\.\."
                                r"(-?\d+))?\}", _tok9)
                            _seq9 = re.fullmatch(
                                r"\$\(\s*seq\s+"
                                r"(-?\d+)\s+(-?\d+)"
                                r"(?:\s+(-?\d+))?"
                                r"\s*\)", _tok9)
                            if _br9 or _seq9:
                                _mm9 = _br9 or _seq9
                                _a9 = int(_mm9.group(1))
                                if _seq9 and \
                                        _mm9.group(3):
                                    _stp9 = int(
                                        _mm9.group(2))
                                    _b9 = int(
                                        _mm9.group(3))
                                else:
                                    _b9 = int(
                                        _mm9.group(2))
                                    _stp9 = int(
                                        _mm9.group(3)) \
                                        if _mm9.group(3) \
                                        else (1 if _b9
                                              >= _a9
                                              else -1)
                                if _stp9:
                                    if (_b9 - _a9) \
                                            * _stp9 < 0:
                                        _stp9 = -_stp9
                                    _words9 += [
                                        str(_v9) for _v9
                                        in range(
                                            _a9,
                                            _b9 + (1 if
                                                   _stp9 > 0
                                                   else -1),
                                            _stp9)][:10000]
                                continue
                            _br29 = re.fullmatch(
                                r"\{([^{}]+)\}",
                                _tok9)
                            if _br29 and "," in \
                                    _br29.group(1):
                                _words9 += _br29 \
                                    .group(1).split(",")
                                continue
                            _words9.append(_tok9)
                        _bc9_p = _break_cond(
                            _forin_m.group(3)) \
                            or (None, None)
                        _bc9 = " || ".join(
                            _x for _x in _bc9_p
                            if _x) or None
                        # select 字面终值（R45
                        # 可靠性）：select n in
                        # 0 -1 -2; do break 终值是
                        # 用户所选词，按 for-in
                        # 首轮 break 取首词整段
                        # 逃逸；逐词入账末词同
                        # 事件面口径。
                        _is_select9 = _st.lstrip() \
                            .startswith("select")
                        for _tok9 in _words9:
                            if "$" in _tok9:
                                _locals.pop(_fv9, None)
                                continue
                            _lv9 = _arith_int(
                                _tok9,
                                _int_lookup_from(
                                    lambda _n:
                                    _locals.get(
                                        _n, _cvals.get(
                                            _n,
                                            (0, None))[1])))
                            _locals[_fv9] = _lv9 \
                                if _lv9 is not None \
                                else _tok9
                            # 体内步进逐轮应用
                            # （R44 双席）。
                            for _sm9 in re.finditer(
                                    r"\(\(\s*(.+?)"
                                    r"\s*\)\)|"
                                    # select/for-in 体内
                                    # let 步进同 while
                                    # （R46 可靠性）。
                                    r"\blet\s+['\"]?"
                                    r"(.+?)(?:['\"]|;|$)",
                                    _forin_m.group(3),
                                    re.S):
                                _step9 = \
                                    _sm9.group(1) or \
                                    _sm9.group(2)
                                if _is_step_expr(
                                        _step9,
                                        _fv9) and \
                                        not _is_cond_stmt(
                                            _forin_m.group(3),
                                            _sm9):
                                    _sv9 = _arith_int(
                                        "("
                                        + _step9
                                        + ")," + _fv9,
                                        _int_lookup_from(
                                            lambda _n:
                                            _locals.get(
                                                _n,
                                                _cvals.get(
                                                    _n,
                                                    (0, None))
                                                [1])))
                                    if _sv9 is not None:
                                        _locals[_fv9] = \
                                            _sv9
                            if _bc9 and not \
                                    _is_select9 and \
                                    _arith_int(
                                    _bc9,
                                    _int_lookup_from(
                                        lambda _n:
                                        _locals.get(
                                            _n, _cvals.get(
                                                _n,
                                                (0, None))
                                            [1]))):
                                break
                        # for-in 无 break 体内步进
                        # 其它变量（R47 扩探）：
                        # for i in a b; do ((n--));
                        # done 只在有 break 条件时
                        # 模拟整段逃逸；有限词数
                        # 逐轮应用（select 除外，
                        # 终值取末词登记口径）。
                        # select/for-in 体内步进
                        # 其它变量（R45 扩探）：
                        # select m in a b; do
                        # ((n--)); ((n<=-2)) &&
                        # break 只步进循环变量
                        # 整段逃逸；体内步进+
                        # break 条件按 while
                        # 模拟终值入账（有界）。
                        if _bc9 or not _is_select9:
                            _steps9 = []
                            for _sm9 in re.finditer(
                                    r"\(\(\s*(.+?)"
                                    r"\s*\)\)|"
                                    r"\blet\s+['\"]?"
                                    r"(.+?)(?:['\"]|;|$)",
                                    _forin_m.group(3),
                                    re.S):
                                _step9 = \
                                    _sm9.group(1) or \
                                    _sm9.group(2)
                                if not _is_cond_stmt(
                                        _forin_m.group(3),
                                        _sm9) and \
                                        re.search(
                                            r"\b[A-Za-z_]"
                                            r"[A-Za-z0-9_]*"
                                            r"\s*(?:\+\+|"
                                            r"--|[-+*/%&|^]"
                                            r"=|=(?!=))",
                                            _step9):
                                    _steps9.append(
                                        _step9)
                            if _steps9:
                                _state9 = {}
                                def _lk9(_n):
                                    if _n in _state9:
                                        return _state9[_n]
                                    return _locals.get(
                                        _n, _cvals.get(
                                            _n,
                                            (0, None))[1])
                                for _g9 in range(
                                        500 if _bc9 else
                                        min(len(_words9),
                                            500)):
                                    for _st9 in _steps9:
                                        _arith_int(
                                            _st9,
                                            _int_lookup_from(
                                                _lk9),
                                            _state9)
                                    if _bc9 and \
                                            _arith_int(
                                            _bc9,
                                            _int_lookup_from(
                                                _lk9),
                                            _state9):
                                        break
                                for _k9, _v9 in \
                                        _state9.items():
                                    if isinstance(
                                            _v9, int):
                                        _locals[_k9] = _v9
                        _out.append(_st)
                        continue
                    _while_m = re.match(
                        r"(while|until)"
                        r"(?:\s+|\s*(?=\(\())"
                        r"(?:\(\((.*?)\)\)|"
                        # [[ ]] 条件同事件面
                        # （R42 双席）；while true
                        # 体内 break 终值（R44）。
                        r"\[\[?\s*(.*?)\s*\]\]?|"
                        r"test\s+(.*?)|"
                        r"(true|:|false))"
                        r"\s*(?:;|\n)\s*do\b(.*?)"
                        r"(?:;|\n)\s*done\b",
                        _st, re.S)
                    if _while_m:
                        _cond_w = _while_m.group(2)
                        if _while_m.group(5) \
                                is not None:
                            _cond_w = "0" if \
                                _while_m.group(5) == \
                                "false" else "1"
                        if _cond_w is None:
                            _cond_w = \
                                _while_m.group(3) or \
                                _while_m.group(4) or ""
                            _cond_w = \
                                _cond_w.strip()
                            if _cond_w.endswith("]"):
                                _cond_w = _cond_w[:-1]
                            for _top, _aop in (
                                    ("-gt", ">"),
                                    ("-ge", ">="),
                                    ("-lt", "<"),
                                    ("-le", "<="),
                                    ("-eq", "=="),
                                    ("-ne", "!=")):
                                _cond_w = \
                                    _cond_w.replace(
                                        _top, _aop)
                            _cond_w = re.sub(
                                r"\$\{?([A-Za-z_]"
                                r"[A-Za-z0-9_]*)\}?",
                                r"\1", _cond_w)
                            _cond_w = _cond_w.replace(
                                '"', "").replace(
                                "'", "")
                        for _ in range(4):
                            _cw2 = re.sub(
                                r"\$\(\((.*?)\)\)",
                                r"(\1)", _cond_w)
                            _cw2 = re.sub(
                                r"\$\[([^\]]*)\]",
                                r"(\1)", _cw2)
                            if _cw2 == _cond_w:
                                break
                            _cond_w = _cw2
                        if _while_m.group(1) == \
                                "until":
                            _cond_w = "!(" + \
                                _cond_w + ")"
                        _bc_w2_p = _break_cond(
                            _while_m.group(6)) \
                            or (None, None)
                        _bc_w2, _bc_w2_after = \
                            _bc_w2_p
                        if _bc_w2:
                            _cond_w = "(" + _cond_w \
                                + ") && !(" + _bc_w2 \
                                + ")"
                        _steps_w = {}
                        for _sm2 in re.finditer(
                                r"\(\(\s*(.+?)"
                                r"\s*\)\)|"
                                r"\blet\s+['\"]?"
                                r"(.+?)(?:['\"]|;|$)|"
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"=\$\(\((.*?)\)\)|"
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"=\$\[(.*?)\]|"
                                # append 步进同事件面
                                # （R42/R43 双席）：
                                # 值拼写/整数属性普通
                                # 赋值步进同口径。
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"\+=(\$\(\(.*?\)\)|"
                                r"\$\[[^\]]*\]|"
                                r"'[^']*'|\"[^\"]*\"|"
                                r"[+-][^\s;|&'\"]+)|"
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"=([^\s;|&]+)",
                                _while_m.group(6),
                                re.S):
                            _step_w = \
                                _sm2.group(1) or \
                                _sm2.group(2)
                            if _step_w is None and \
                                    _sm2.group(3):
                                _step_w = \
                                    _sm2.group(3) + \
                                    "=(" + \
                                    _sm2.group(4) + ")"
                            if _step_w is None and \
                                    _sm2.group(5):
                                _step_w = \
                                    _sm2.group(5) + \
                                    "=(" + \
                                    _sm2.group(6) + ")"
                            if _step_w is None and \
                                    _sm2.group(7):
                                _step_w = \
                                    _sm2.group(7) + \
                                    "+=(" + shell_norm(
                                        _sm2.group(8)
                                    ).strip("\"'") + ")"
                            if _step_w is None and \
                                    _sm2.group(9) and \
                                    _sm2.group(9) in \
                                    _int_locals:
                                _step_w = \
                                    _sm2.group(9) + \
                                    "=(" + shell_norm(
                                        _sm2.group(10)
                                    ).strip("\"'") + ")"
                            _vm3 = re.match(
                                r"\s*(?:\+\+|--)?"
                                r"\s*([A-Za-z_]"
                                r"[A-Za-z0-9_]*)",
                                _step_w or "")
                            if _vm3 and _is_step_expr(
                                    _step_w,
                                    _vm3.group(1)) and \
                                    not _is_cond_stmt(
                                        _while_m.group(6),
                                        _sm2):
                                _steps_w.setdefault(
                                    _vm3.group(1),
                                    []).append(
                                    _step_w.strip())
                        _steps_w = {
                            _k: ",".join(_v)
                            for _k, _v in
                            _steps_w.items()}
                        if not _steps_w:
                            for _wv in re.findall(
                                    r"[A-Za-z_]"
                                    r"[A-Za-z0-9_]*",
                                    _cond_w):
                                if _is_step_expr(
                                        _cond_w, _wv):
                                    _steps_w[_wv] = _wv
                                    break
                        for _wv, _step_w in \
                                _steps_w.items():
                            def _lk_w(_n, _wv=_wv):
                                return _locals.get(
                                    _n, _cvals.get(
                                        _n,
                                        (0, None))[1])
                            _state_w = {}
                            _cur_w = _arith_int(
                                _wv,
                                _int_lookup_from(
                                    _lk_w))
                            if _cur_w is not None:
                                _state_w[_wv] = _cur_w
                            _guard_w = 0
                            while _cur_w is not None \
                                    and _guard_w \
                                    < 500:
                                _guard_w += 1
                                def _lk_w2(
                                        _n, _c=_cur_w,
                                        _wv=_wv):
                                    if _n in _state_w:
                                        return \
                                            _state_w[_n]
                                    if _n == _wv:
                                        return _c
                                    _v9 = _lk_w(_n)
                                    return _v9 if \
                                        _v9 is not None \
                                        else "0"
                                _before_w = \
                                    dict(_state_w)
                                _cond_now_w = _cond_w
                                if _bc_w2_after and \
                                        _guard_w > 1:
                                    _cond_now_w = (
                                        "(" + _cond_w
                                        + ") && !("
                                        + _bc_w2_after
                                        + ")")
                                _cv_w = _arith_int(
                                    _cond_now_w,
                                    _int_lookup_from(
                                        _lk_w2),
                                    _state_w)
                                if _wv in _state_w:
                                    _cur_w = \
                                        _state_w[_wv]
                                if not _cv_w:
                                    break
                                _sv_w = _arith_int(
                                    "(" + _step_w
                                    + ")," + _wv,
                                    _int_lookup_from(
                                        _lk_w2),
                                    _state_w)
                                if _sv_w is None:
                                    _cur_w = None
                                    break
                                if _sv_w == _cur_w and \
                                        _state_w == \
                                        _before_w:
                                    _cur_w = None
                                    break
                                _cur_w = _sv_w
                                _state_w[_wv] = _cur_w
                            if _cur_w is not None and \
                                    _guard_w < 500:
                                _locals[_wv] = _cur_w
                        _out.append(_st)
                        continue
                    # for 头空段本地模拟（R43
                    # 双席）：for ((;n>-2;)) 体内
                    # 步进只走一步、旧 _locals
                    # 遮蔽终值整段逃逸；与 while
                    # 同真模拟到终值。
                    _for_m = re.match(
                        r"for\s*\(\(([^;]*);([^;]*);"
                        r"([^)]*)\)\)\s*(?:;|\n)?"
                        r"\s*do\b(.*?)"
                        r"(?:;|\n)\s*done\b",
                        _st, re.S)
                    if _for_m:
                        _init_m2 = re.match(
                            r"\s*([A-Za-z_]"
                            r"[A-Za-z0-9_]*)\s*=\s*(.+)$",
                            _for_m.group(1))
                        # for break/逗号终值同
                        # 事件面（R44 双席）。
                        _bc_f2_p = _break_cond(
                            _for_m.group(4)) \
                            or (None, None)
                        _bc_f2, _bc_f2_after = \
                            _bc_f2_p
                        _cond_f2 = _for_m.group(2) \
                            .strip()
                        _head_vars2 = re.findall(
                            r"[A-Za-z_][A-Za-z0-9_]*",
                            _cond_f2 + " "
                            + (_bc_f2 or "") + " "
                            + (_bc_f2_after or "")
                            + " " + _for_m.group(3))
                        _fv2 = None
                        for _cand_v2 in _head_vars2:
                            if _is_step_expr(
                                    _for_m.group(3),
                                    _cand_v2) or \
                                    re.search(
                                        r"\b" + _cand_v2
                                        + r"\s*(?:\+\+|"
                                        r"--|[-+*/%&|^]=|"
                                        r"=(?!=))",
                                        _for_m.group(4)):
                                _fv2 = _cand_v2
                                break
                        if _fv2 is None:
                            _fv2 = _init_m2.group(1) \
                                if _init_m2 else (
                                    _head_vars2[0]
                                    if _head_vars2
                                    else None)
                        if _bc_f2:
                            _cond_f2 = ("(" + _cond_f2
                                        + ") && !("
                                        + _bc_f2 + ")") \
                                if _cond_f2 else \
                                "!(" + _bc_f2 + ")"
                        _step_f2 = _for_m.group(3) \
                            .strip()
                        _body_steps2 = []
                        if _fv2:
                            for _sm4 in re.finditer(
                                    r"\(\(\s*(.+?)"
                                    r"\s*\)\)|"
                                    r"\blet\s+['\"]?"
                                    r"(.+?)(?:['\"]|;|$)|"
                                    r"([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)"
                                    r"\+=(\$\(\(.*?\)\)|"
                                    r"'[^']*'|"
                                    r"[+-][^\s;|&'\"]+)|"
                                    r"([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)"
                                    r"=([^\s;|&]+)",
                                    _for_m.group(4),
                                    re.S):
                                _cand2 = _sm4.group(1) \
                                    or _sm4.group(2)
                                if _cand2 is None and \
                                        _sm4.group(3):
                                    _cand2 = \
                                        _sm4.group(3) + \
                                        "+=(" + \
                                        shell_norm(
                                            _sm4.group(4)
                                        ).strip("\"'") \
                                        + ")"
                                if _cand2 is None and \
                                        _sm4.group(5) and \
                                        _sm4.group(5) in \
                                        _int_locals:
                                    _cand2 = \
                                        _sm4.group(5) + \
                                        "=(" + \
                                        shell_norm(
                                            _sm4.group(6)
                                        ).strip("\"'") \
                                        + ")"
                                if _is_step_expr(
                                        _cand2, _fv2) and \
                                        not _is_cond_stmt(
                                            _for_m.group(4),
                                            _sm4):
                                    _body_steps2.append(
                                        _cand2.strip())
                        _step_f2 = ",".join(
                            _body_steps2
                            + ([_step_f2]
                               if _step_f2 else []))
                        if _fv2 and not _step_f2 \
                                and (_bc_f2 or
                                     _bc_f2_after or
                                     _is_step_expr(
                                         _cond_f2,
                                         _fv2)):
                            _step_f2 = _fv2
                        if _fv2 and _step_f2:
                            def _lk_f(_n):
                                return _locals.get(
                                    _n, _cvals.get(
                                        _n,
                                        (0, None))[1])
                            _state_f = {}
                            _cur_f = _arith_int(
                                "("
                                + _for_m.group(1)
                                .strip() + ")," + _fv2
                                if _init_m2 else _fv2,
                                _int_lookup_from(_lk_f),
                                _state_f)
                            if _cur_f is not None:
                                _state_f[_fv2] = _cur_f
                            _guard_f = 0
                            while _cur_f is not None \
                                    and _guard_f \
                                    < 500:
                                _guard_f += 1
                                def _lk_f2(
                                        _n, _c=_cur_f):
                                    if _n in _state_f:
                                        return \
                                            _state_f[_n]
                                    if _n == _fv2:
                                        return _c
                                    _v9 = _lk_f(_n)
                                    return _v9 if \
                                        _v9 is not None \
                                        else "0"
                                _before_f = \
                                    dict(_state_f)
                                _cond_now_f = _cond_f2
                                if _bc_f2_after and \
                                        _guard_f > 1:
                                    _cond_now_f = (
                                        "(" + _cond_f2
                                        + ") && !("
                                        + _bc_f2_after
                                        + ")") \
                                        if _cond_f2 else (
                                            "!("
                                            + _bc_f2_after
                                            + ")")
                                if _cond_now_f:
                                    _cv_f = _arith_int(
                                        _cond_now_f,
                                        _int_lookup_from(
                                            _lk_f2),
                                        _state_f)
                                    if _fv2 in _state_f:
                                        _cur_f = \
                                            _state_f[_fv2]
                                    if not _cv_f:
                                        break
                                _sv_f = _arith_int(
                                    "(" + _step_f2
                                    + ")," + _fv2,
                                    _int_lookup_from(
                                        _lk_f2),
                                    _state_f)
                                if _sv_f is None:
                                    _cur_f = None
                                    break
                                if _sv_f == _cur_f and \
                                        _state_f == \
                                        _before_f:
                                    _cur_f = None
                                    break
                                _cur_f = _sv_f
                                _state_f[_fv2] = _cur_f
                            if _cur_f is not None and \
                                    _guard_f < 500:
                                _locals[_fv2] = _cur_f
                        _out.append(_st)
                        continue
                    # read 算术 herestring 本地
                    # 跟踪（R43 双席）：read n
                    # <<< $((0-2)) 旧 _locals
                    # 遮蔽构造值面整段逃逸。
                    # IFS 前缀 read 本地同事件面
                    # （R45 架构）。
                    _st_read, _ifs_v2 = _st, None
                    _pfx_m = re.match(
                        r"((?:[A-Za-z_][A-Za-z0-9_]*="
                        r"(?:\$\([^)]*\)|`[^`]*`|"
                        r"\$'[^']*'|\$\"[^\"]*\"|"
                        r"'[^']*'|\"[^\"]*\"|"
                        r"[^\s;|&])*\s+)+)"
                        r"(read\s+.*)$", _st, re.S)
                    if _pfx_m:
                        _st_read = _pfx_m.group(2)
                        _ifs_m2 = re.search(
                            r"IFS=((?:\$\([^)]*\)|`[^`]*`|"
                            r"\$'[^']*'|"
                            r"\$\"[^\"]*\"|"
                            r"'[^']*'|\"[^\"]*\"|"
                            r"[^\s;|&])*)",
                            _pfx_m.group(1))
                        if _ifs_m2:
                            _ifs_v2 = shell_norm(
                                _ifs_m2.group(1)) \
                                .strip("\"'")
                    _read_m = re.match(
                        r"read\s+(.*?)\s*<<<\s*(.+)",
                        _st_read, re.S)
                    if _read_m:
                        # read 多变量/-a 本地
                        # 分发同事件面（R44）。
                        _rwords = _shell_words(
                            _read_m.group(1))
                        _rnames, _is_arr2 = [], False
                        _ri = 0
                        while _ri < len(_rwords):
                            _rw = _rwords[_ri]
                            if _rw.startswith("-") \
                                    and _rw != "-":
                                if re.fullmatch(
                                        r"-[A-Za-z]*a"
                                        r"[A-Za-z]*",
                                        _rw):
                                    _is_arr2 = True
                                _ri += 2 if any(
                                    _rw.endswith(_o)
                                    for _o in "pnNtudi") \
                                    else 1
                                continue
                            _rnames.append(_rw)
                            _ri += 1
                        _rv2 = shell_norm(
                            _read_m.group(2)).strip(
                            "\"'")
                        def _lk_r(_n):
                            return _locals.get(
                                _n, _cvals.get(
                                    _n, (0, None))[1])
                        if _rnames and "$" not in \
                                _rv2:
                            _ifs_r2 = _ifs_split(
                                _rv2, _ifs_v2,
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n,
                                        (0, None))[1])
                                if isinstance(
                                    _locals.get(
                                        _n, _cvals.get(
                                            _n,
                                            (0, None))[1]),
                                    str) else None)
                            if _ifs_r2 is not None:
                                _fields2, _join_c2 = \
                                    _ifs_r2
                            else:
                                _fields2 = _rv2.split()
                                _join_c2 = " "
                            if _is_arr2:
                                _arrays[_rnames[0]] = \
                                    _fields2
                                if _fields2:
                                    _lv = _arith_int(
                                        _fields2[0],
                                        _int_lookup_from(
                                            _lk_r))
                                    if _lv is not None:
                                        _locals[
                                            _rnames[0]] \
                                            = _lv
                            elif len(_rnames) > 1:
                                for _fi2, _nm2 in \
                                        enumerate(
                                            _rnames):
                                    _fv3 = _fields2[
                                        _fi2] if _fi2 < \
                                        len(_fields2) \
                                        else ""
                                    if _fi2 == len(
                                            _rnames) - 1:
                                        _fv3 = _join_c2.join(
                                            _fields2[
                                                _fi2:])
                                    _lv = _arith_int(
                                        _fv3,
                                        _int_lookup_from(
                                            _lk_r))
                                    _locals[_nm2] = \
                                        _lv if _lv \
                                        is not None \
                                        else _fv3
                            else:
                                _lv = _arith_int(
                                    _rv2,
                                    _int_lookup_from(
                                        _lk_r))
                                if _lv is not None:
                                    _locals[
                                        _rnames[0]] = _lv
                        elif _rnames:
                            _lv = _arith_int(
                                _rv2, _int_lookup_from(
                                    _lk_r))
                            if _lv is not None and \
                                    len(_rnames) == 1:
                                _locals[_rnames[0]] = _lv
                    _loc_m = re.fullmatch(
                        r"(?:(?:local|declare|typeset)"
                        r"\s+(?:-\w+\s+)*|let\s+)?"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"=(?:\$\(\(([^)]*)\)\)|"
                        r"['\"](-?\d+)['\"]|"
                        r"(-?\d+))", _st)
                    if _loc_m:
                        _lv = _arith_int(
                            _loc_m.group(2)
                            or _loc_m.group(3)
                            or _loc_m.group(4),
                            _int_lookup_from(
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n, (0, None))[1])))
                        if _lv is not None:
                            _locals[_loc_m.group(1)] = _lv
                    # 整数属性/复合算术本地跟踪
                    # （R39 双席）：declare -i n;
                    # n=0-2 与 n=0; ((n-=2)) 只认
                    # 字面整数赋值整段逃逸，旧
                    # _locals 值还遮蔽构造值面。
                    _decl_m = re.fullmatch(
                        r"(?:local|declare|typeset)"
                        r"\s+((?:-\w+\s+)*)(.*)",
                        _st, re.S)
                    if _decl_m and any(
                            re.fullmatch(
                                r"-[A-Za-z]*i[A-Za-z]*",
                                _t)
                            for _t in _decl_m.group(1)
                            .split()):
                        for _t in _decl_m.group(2) \
                                .split():
                            _im3 = re.match(
                                r"([A-Za-z_]"
                                r"[A-Za-z0-9_]*)"
                                r"(?:=(.*))?$", _t)
                            if not _im3:
                                continue
                            _int_locals.add(
                                _im3.group(1))
                            if _im3.group(2) \
                                    is not None:
                                _lv = _arith_int(
                                    shell_norm(
                                        _im3.group(2))
                                    .strip("\"'"),
                                    _int_lookup_from(
                                        lambda _n:
                                        _locals.get(
                                            _n, _cvals.get(
                                                _n,
                                                (0, None))
                                            [1])))
                                if _lv is not None:
                                    _locals[
                                        _im3.group(1)] \
                                        = _lv
                    _plain_m = re.fullmatch(
                        r"([A-Za-z_][A-Za-z0-9_]*)="
                        r"(\$\{[^}]*\}|[^\s;|&]+)",
                        _st)
                    if _plain_m and _plain_m.group(1) \
                            in _int_locals:
                        _lv = _arith_int(
                            _concat_norm(
                                _plain_m.group(2))
                            .strip("\"'"),
                            _int_lookup_from(
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n, (0, None))[1])))
                        if _lv is not None:
                            _locals[_plain_m.group(1)] \
                                = _lv
                    # append 本地跟踪（R42 双席）：
                    # declare -i n=0; n+=-2 只认
                    # 字面/整数属性赋值整段逃逸，
                    # 旧 _locals 还遮蔽构造值面；
                    # 带符号 append 与算术步进
                    # 等值，-i 属性任意 append
                    # 同算术。
                    _app_m = re.fullmatch(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        # append 引号空格值
                        # （R44 双席）：n+=" -2"
                        # 只认无空格值旧 _locals
                        # 遮蔽整段逃逸。
                        r"\+=(\$'[^']*'"
                        r"|\$\"[^\"]*\""
                        r"|'[^']*'|\"[^\"]*\""
                        r"|\$\{[^}]*\}|[^\s;|&]+)",
                        _st)
                    # append 值拼写（R43 双席）：
                    # n+='-2' / n+=$((-2)) 首字
                    # 不是符号、旧 _locals 遮蔽
                    # 整段逃逸；剥引号/算术壳后
                    # 按符号判定。
                    # append 变量空白（R47 可靠
                    # 性）：s=' '; n+="$s-2" /
                    # s=' -'; n+="${s}2" 首字是 $
                    # 不进跟踪、旧 _locals 遮蔽
                    # 事件面整段逃逸；先按已知
                    # 值解析变量再判符号，解析
                    # 不到且非 -i 时清旧本地值
                    # 不冒充未变。
                    _app_v = None
                    if _app_m:
                        _app_v = _concat_norm(
                            _app_m.group(2)).strip(
                            "\"'")
                        _app_ok = True
                        def _app_sub(_m):
                            nonlocal _app_ok
                            _nm = _m.group(1) or \
                                _m.group(2)
                            _rv = _locals.get(
                                _nm, _cvals.get(
                                    _nm, (0, None))[1])
                            if _rv is None:
                                _app_ok = False
                                return _m.group(0)
                            return str(_rv)
                        _app_v = re.sub(
                            r"\$\{([A-Za-z_]"
                            r"[A-Za-z0-9_]*)\}|"
                            r"\$([A-Za-z_]"
                            r"[A-Za-z0-9_]*)",
                            _app_sub, _app_v)
                        if not _app_ok and \
                                _app_m.group(1) not in \
                                _int_locals:
                            _locals.pop(
                                _app_m.group(1), None)
                            _app_v = None
                    if _app_m and _app_v is not None and (
                            _app_v.strip()[:1]
                            in ("+", "-", "*", "/",
                                "%") or
                            re.fullmatch(
                                r"\$\(\(.*\)\)|"
                                r"\$\[.*\]", _app_v) or
                            _app_m.group(1) in
                            _int_locals):
                        _lv = _arith_int(
                            _app_m.group(1) + "=("
                            + _app_v + ")"
                            if _app_m.group(1) in
                            _int_locals or
                            _app_v.startswith(
                                ("$((", "$[")) else
                            _app_m.group(1) + _app_v,
                            _int_lookup_from(
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n,
                                        (0, None))[1])))
                        if _lv is not None:
                            _locals[_app_m.group(1)] \
                                = _lv
                    _comp_m = re.fullmatch(
                        r"\(\(\s*"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\s*(<<=|>>=|[-+*/%&|^]?=)"
                        r"\s*([^)]*)\)\)", _st) or \
                        re.fullmatch(
                            r"let\s+['\"]?"
                            r"([A-Za-z_][A-Za-z0-9_]*)"
                            r"\s*(<<=|>>=|"
                            r"[-+*/%&|^]?=)\s*"
                            r"([^\s;|&'\"]+)['\"]?",
                            _st)
                    if _comp_m:
                        _expr4 = _comp_m.group(3) \
                            if _comp_m.group(2) == "=" \
                            else _comp_m.group(1) \
                            + _comp_m.group(2)[:-1] \
                            + "(" + _comp_m.group(3) \
                            + ")"
                        _lv = _arith_int(
                            _expr4, _int_lookup_from(
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n, (0, None))[1])))
                        if _lv is not None:
                            _locals[_comp_m.group(1)] \
                                = _lv
                    _inc_m = re.fullmatch(
                        r"\(\(\s*(\+\+|--)?\s*"
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\s*(\+\+|--)?\s*\)\)",
                        _st)
                    if _inc_m and (_inc_m.group(1)
                                   or _inc_m.group(3)):
                        _lv = _arith_int(
                            _inc_m.group(2)
                            + ("+1" if ((
                                _inc_m.group(1)
                                or _inc_m.group(3))
                                == "++") else "-1"),
                            _int_lookup_from(
                                lambda _n: _locals.get(
                                    _n, _cvals.get(
                                        _n, (0, None))[1])))
                        if _lv is not None:
                            _locals[_inc_m.group(2)] \
                                = _lv
                    _shm = re.fullmatch(
                        r"shift(?:\s+(\d+))?", _st)
                    if _shm:
                        _cur = _cur[int(_shm.group(1))
                                    if _shm.group(1)
                                    else 1:]
                        continue
                    # 体内元素赋值（R45 扩探）：
                    # a=(0); a[0]=-2 只认数组
                    # 字面/元素首赋值，_arrays
                    # 旧元素遮蔽整段逃逸；元素
                    # 赋值同步 _arrays 与
                    # _locals 元素键。
                    _elem_m = re.fullmatch(
                        r"([A-Za-z_][A-Za-z0-9_]*)"
                        r"\[((?:[^\[\]]|"
                        r"\[[^\]]*\])+)\](\+)?="
                        r"('[^']*'|\"[^\"]*\""
                        r"|\$\{[^}]*\}|[^\s;|&]+)",
                        _st)
                    if _elem_m:
                        _eidx = _arith_int(
                            _elem_m.group(2),
                            _int_lookup_from(
                                lambda _n:
                                _locals.get(
                                    _n, _cvals.get(
                                        _n,
                                        (0, None))[1])))
                        _eval_v = shell_norm(
                            _elem_m.group(4)).strip(
                            "\"'")
                        if _eidx is not None:
                            _arr_e = _arrays.setdefault(
                                _elem_m.group(1), [])
                            while len(_arr_e) <= _eidx:
                                _arr_e.append("")
                            if _elem_m.group(3):
                                _arr_e[_eidx] += _eval_v
                            else:
                                _arr_e[_eidx] = _eval_v
                            _lv_e = _arith_int(
                                _arr_e[_eidx],
                                _int_lookup_from(
                                    lambda _n:
                                    _locals.get(
                                        _n, _cvals.get(
                                            _n,
                                            (0, None))[1])))
                            if _lv_e is not None:
                                _locals[
                                    f"{_elem_m.group(1)}"
                                    f"[{_eidx}]"] = _lv_e
                    # 体内数组赋值登记（R35 双席）：
                    # local -a a=("$@") 后 "${a[@]}"
                    # 转发，数组身份不跟整段逃逸。
                    _arr_m = re.match(
                        r"(?:(?:local|declare|typeset)"
                        r"\s+(?:-\w+\s+)*)?"
                        r"([A-Za-z_][A-Za-z0-9_]*)(\+)?="
                        r"\(([^)]*)\)\s*$", _st)
                    if _arr_m:
                        _elems = [
                            shell_norm(_w).strip("\"'")
                            for _w in _shell_words(
                                _arr_m.group(3))
                            if not re.fullmatch(
                                r"[;|&()<>]+", _w)]
                        if _arr_m.group(2):
                            _arrays.setdefault(
                                _arr_m.group(1),
                                []).extend(_elems)
                        else:
                            _arrays[_arr_m.group(1)] = \
                                _elems
                        _out.append(_st)
                        continue
                    # set 无 -- 重绑（R35 双席）：set
                    # KUN OFF 与 set -- 同义；set -e
                    # 等选项形态不重绑不误判。
                    _setm = re.match(
                        r"set\s+(.*)$", _st, re.S)
                    if _setm and not re.match(
                            r"[-+][A-Za-z]", _setm.group(1)
                            .strip()) or (_setm and
                            _setm.group(1).strip()
                            .startswith("--")):
                        _rest_set = _setm.group(1).strip()
                        if _rest_set.startswith("--"):
                            _rest_set = _rest_set[2:]
                        _setm = type("M", (), {
                            "group": lambda self, i:
                            _rest_set})()
                    else:
                        _setm = None
                    if _setm:
                        _new = []
                        for _w in _shell_words(
                                _setm.group(1)):
                            if re.fullmatch(
                                    r"[;|&()<>]+", _w):
                                break
                            if _w in ('"$@"', '"${@}"',
                                      "$@", "${@}"):
                                _new += _cur
                            elif _w in ('"$*"', '"${*}"',
                                        "$*", "${*}"):
                                _new.append(
                                    " ".join(_cur))
                            else:
                                _new.append(shell_norm(
                                    _subst(_w, _cur))
                                    .strip("\"'"))
                        _cur = _new
                        continue
                    _out.append(_st)
                return "; ".join(_out)
            def _body_of(_fn):
                _tb = _templates.get(_fn)
                if _tb is not None:
                    return _tb
                for _d in reversed(defs):
                    if _d[0] == _fn:
                        return _direct_body(_d)
                return None

            def _call_hit_seg(seg: str, _pos: int,
                              _depth: int = 0,
                              _ctx=None) -> bool:
                if _depth > 6:
                    return False
                for _inner in _eval_inners(seg, _pos) \
                        + _bash_c_inners(seg, _pos):
                    if _call_hit_seg(_inner, _pos,
                                     _depth + 1):
                        return True
                for _fn, _args in _seg_call_args(
                        seg, _pos, _ctx):
                    if _fn in _hit:
                        return True
                    _tb = _body_of(_fn)
                    if _tb is None:
                        continue
                    _filled = _expand_constructed_refs(
                        _fill_template(_tb, _args),
                        _cvals, _pos + len(seg))
                    if _body_hit(_filled):
                        return True
                    if any(_call_hit_seg(
                            _s2, _pos, _depth + 1,
                            _filled)
                           for _s2 in
                           _split_shell_segs(_filled)):
                        return True
                return False
            def _template_write_seg(seg: str, _pos: int,
                                    _depth: int = 0,
                                    _ctx=None) -> bool:
                # 写面长在模板体内（g() { echo "$1" >>
                # $f; }; g "$v"）：调用点无重定向，
                # 代入后体内重定向/管道写面同判定。
                if _depth > 6:
                    return False
                # eval "$@" 转发（R35 可靠性）：体内
                # eval "$@" 代入后 eval "f" ">>" $f，
                # 写面在 eval 内层不在调用点。
                if _call_hit_seg(seg, _pos, _depth,
                                 _ctx) and (
                        re.search(_REDIR_WRITE,
                                  _mask_quoted(seg))
                        or any(
                            re.search(
                                _REDIR_WRITE,
                                _mask_quoted(_inner))
                            or _pipe_write_in(_inner)
                            for _inner in
                            _eval_inners(seg, _pos)
                            + _bash_c_inners(
                                seg, _pos))):
                    return True
                for _inner in _eval_inners(seg, _pos) \
                        + _bash_c_inners(seg, _pos):
                    if _template_write_seg(
                            _inner, _pos, _depth + 1,
                            _ctx):
                        return True
                for _fn, _args in _seg_call_args(
                        seg, _pos, _ctx):
                    _tb = _body_of(_fn)
                    if _tb is None:
                        continue
                    _filled = _expand_constructed_refs(
                        _fill_template(_tb, _args),
                        _cvals, _pos + len(seg))
                    if _body_hit(_filled) and (
                            re.search(_REDIR_WRITE,
                                      _mask_quoted(_filled))
                            or _pipe_write_in(_filled)):
                        return True
                    if any(_template_write_seg(
                            _s2, _pos, _depth + 1,
                            _filled)
                           for _s2 in
                           _split_shell_segs(_filled)):
                        return True
                return False

            # 命令替换捕获生产者输出的变量（x=$(f) /
            # x=`f` 反引号同语义，R33 架构）
            _subst_vars = {}
            for _sm in re.finditer(
                    r"([A-Za-z_][A-Za-z0-9_]*)=\s*\"?\s*"
                    r"(?:\$\(|`)([^)]*?)(?:\)|`)", text):
                _inner = _sm.group(2)
                _hm = re.match(
                    r"\s*([A-Za-z_][A-Za-z0-9_-]*)\b",
                    _inner)
                if (_hm and _hm.group(1) in _hit) or \
                        _call_hit_seg(_inner, _sm.start()):
                    _subst_vars[_sm.group(1)] = _sm.start()
            for _sm in re.finditer(
                    r"([A-Za-z_][A-Za-z0-9_]*)=\$\(\s*"
                    r"([A-Za-z_][A-Za-z0-9_-]*)\b", text):
                if _sm.group(2) in _hit:
                    _subst_vars[_sm.group(1)] = _sm.start()
            # 捕获变量链式传递 w=$x
            for _sm in re.finditer(
                    r"(?:^|[\s;|&({!])"
                    r"([A-Za-z_][A-Za-z0-9_]*)=\"?\$\{?"
                    r"([A-Za-z_][A-Za-z0-9_]*)\}?\"?",
                    text):
                if _sm.group(2) in _subst_vars and \
                        _subst_vars[_sm.group(2)] \
                        < _sm.start():
                    _subst_vars[_sm.group(1)] = _sm.start()

            # --- 带重定向/herestring 的调用（任意锚点，
            # 变量名调用同口径） ---
            _offset = 0
            for _ln in logical_shell_lines(text):
                _ln_pos = text.find(_ln, _offset)
                if _ln_pos < 0:
                    _ln_pos = _offset
                _offset = _ln_pos + len(_ln)
                _cursor = 0
                for _seg in split_commands(_ln):
                    _sp = _ln.find(_seg, _cursor) \
                        if _seg.strip() else -1
                    if _sp >= 0:
                        _cursor = _sp + len(_seg)
                    _pos = _ln_pos + max(_sp, 0)
                    _called = _seg_calls(_seg, _pos)
                    if _template_write_seg(_seg, _pos):
                        return True
                    _alias_body = _alias_body_at(
                        _seg_head_token(_seg), _pos)
                    if _alias_body and _call_hit_seg(
                            _seg, _pos) and (
                            re.search(_REDIR_WRITE,
                                      _mask_quoted(
                                          _alias_body))
                            or _pipe_write_in(_alias_body)):
                        return True
                    if _call_hit_seg(_seg, _pos) and (
                            re.search(_REDIR_WRITE,
                                      _mask_quoted(_seg))
                            or any(re.search(
                                _REDIR_WRITE,
                                _mask_quoted(_inner))
                                or _pipe_write_in(_inner)
                                for _inner in
                                _eval_inners(_seg, _pos)
                                + _bash_c_inners(
                                    _seg, _pos))):
                        return True
                    # eval 引号内 sink herestring 同口径
                    for _inner in _eval_inners(_seg, _pos):
                        if _seg_calls(_inner, _pos) \
                                & _sink and "<<<" in _inner \
                                and _body_hit(
                                    _expand_constructed_refs(
                                        _inner.split(
                                            "<<<", 1)[1],
                                        _cvals,
                                        _pos + len(_seg))):
                            return True
                    if _called & _sink and "<<<" in _seg \
                            and _body_hit(
                                _expand_constructed_refs(
                                    _seg.split(
                                        "<<<", 1)[1],
                                    _cvals,
                                    _pos + len(_seg))):
                        return True
                    if "<<<" in _seg and any(
                            _body_hit(_xt)
                            for _fn in _called
                            for _xt in _xform_candidates(
                                _sink_xforms.get(
                                    _fn, []),
                                _expand_constructed_refs(
                                    _seg.split(
                                        "<<<", 1)[1],
                                    _cvals,
                                    _pos + len(_seg)))):
                        return True
                    # sink 函数进程替换 stdin 源
                    # （R37 双席）：f < <(echo "$v")
                    # 只认管道/herestring 进 sink
                    # 整段逃逸。
                    _ps_m = re.search(
                        r"<\s*<\((.*)\)\s*$",
                        _seg.strip(), re.S)
                    if _ps_m and _called & _sink:
                        _ps_src = \
                            _expand_constructed_refs(
                                _ps_m.group(1), _cvals,
                                _pos + len(_seg))
                        if _body_hit(_ps_src) or any(
                                _body_hit(_xt)
                                for _fn in _called
                                for _xt in
                                _xform_candidates(
                                    _sink_xforms.get(
                                        _fn, []),
                                    _ps_src)):
                            return True
                    # echo $(f) >> $f / echo $x >> $f
                    # （x=$(f) 捕获）同口径
                    if _seg_command(_seg) in (
                            "echo", "printf") and re.search(
                            _REDIR_WRITE,
                            _mask_quoted(_seg)):
                        if any(re.search(
                                r"(?:\$\(|`)\s*"
                                + re.escape(_n) + r"\b",
                                _seg) for _n in _hit):
                            return True
                        if _call_hit_seg(_seg, _pos):
                            return True
                        if any(re.search(
                                r"\$\{?" + re.escape(_v)
                                + r"\b", _seg)
                                and _subst_vars[_v] < _pos
                                for _v in _subst_vars):
                            return True

            # --- 管道两端绑定（R32 双席） ---
            # 生产者作上游 f | tee / f | cat >> 与消费
            # 端作下游 echo … | f / | { f; } / | (f)
            # 同口径；任意下游段（f | cat | tee、
            # echo … | cat | f）与传递闭包同判定，
            # 管道关系被顶层分隔切断的不算（echo OFF;
            # cat hello | tee 不误报）。
            def _sep_positions(_t: str) -> list[int]:
                _seps, _depth, _cmd_pos = [], 0, True
                _in_s = _in_d = False
                _i, _n = 0, len(_t)
                _closers = {"done", "fi", "esac"}
                while _i < _n:
                    _ch = _t[_i]
                    if _in_s:
                        if _ch == "'":
                            _in_s = False
                        _i += 1
                        continue
                    if _in_d:
                        if _ch == "\\":
                            _i += 2
                            continue
                        if _ch == '"':
                            _in_d = False
                        _i += 1
                        continue
                    if _ch == "\\":
                        _i += 2
                        continue
                    if _ch == "'":
                        _in_s = True
                        _i += 1
                        continue
                    if _ch == '"':
                        _in_d = True
                        _i += 1
                        continue
                    if _ch.isalpha() or _ch == "_":
                        _j = _i
                        while _j < _n and (
                                _t[_j].isalnum()
                                or _t[_j] in "_-"):
                            _j += 1
                        _word = _t[_i:_j]
                        if _cmd_pos and _t[_j:_j + 1] != ":":
                            if _word in ("while", "until",
                                         "if", "for",
                                         "select", "case"):
                                _depth += 1
                                _cmd_pos = _word in (
                                    "while", "until", "if")
                            elif _word in _closers:
                                _depth -= 1
                                _cmd_pos = False
                            elif _word in ("do", "then",
                                           "else", "elif",
                                           "time", "command",
                                           "builtin", "exec",
                                           "nohup", "coproc"):
                                _cmd_pos = True
                            else:
                                _cmd_pos = False
                        else:
                            _cmd_pos = False
                        _i = _j
                        continue
                    if _ch == "{":
                        if _cmd_pos and (
                                _i == 0 or _t[_i - 1] != "$"):
                            _depth += 1
                        _cmd_pos = True
                    elif _ch == "}":
                        _depth -= 1
                        _cmd_pos = False
                    elif _ch == "(":
                        if _cmd_pos or (
                                _i > 0 and _t[_i - 1]
                                in "$<>=("):
                            _depth += 1
                        _cmd_pos = True
                    elif _ch == ")":
                        if _depth > 0:
                            _depth -= 1
                        _cmd_pos = True
                    elif _ch in ";\n":
                        if _depth <= 0:
                            _seps.append(_i)
                        _cmd_pos = True
                    elif _ch == "&":
                        if _t[_i + 1:_i + 2] == "&":
                            if _depth <= 0:
                                _seps.append(_i)
                            _i += 1
                        elif _t[_i + 1:_i + 2] == ">":
                            pass
                        elif _i == 0:
                            pass  # |& 管道残留的 &
                        elif _depth <= 0:
                            _seps.append(_i)
                        _cmd_pos = True
                    elif _ch == "|":
                        if _t[_i + 1:_i + 2] == "|":
                            if _depth <= 0:
                                _seps.append(_i)
                            _i += 1
                        _cmd_pos = True
                    elif _ch == "!":
                        _cmd_pos = True
                    _i += 1
                return _seps
            _offset = 0
            for _ln in logical_shell_lines(text):
                _ln_pos = text.find(_ln, _offset)
                if _ln_pos < 0:
                    _ln_pos = _offset
                _offset = _ln_pos + len(_ln)
                _pipes = _pipe_positions(_ln)
                if not _pipes:
                    continue
                _bounds = [0] + [p + 1 for p in _pipes] \
                    + [len(_ln)]
                _segs = [_ln[_bounds[k]:_bounds[k + 1]]
                         for k in range(len(_bounds) - 1)]
                # 去掉段尾管道符本身
                _segs = [_t[:-1] if _t.rstrip().endswith("|")
                         and not _t.rstrip().endswith("||")
                         else _t for _t in _segs]
                _views = []
                for _t in _segs:
                    _seps = _sep_positions(_t)
                    _loff = _seps[-1] + 1 if _seps else 0
                    _left = _t[_loff:]
                    _right = _t[:_seps[0]] if _seps else _t
                    _views.append((_left, _right,
                                   bool(_seps), _loff))
                for _i in range(len(_segs)):
                    _up, _, _, _loff = _views[_i]
                    _up_pos = _ln_pos + _bounds[_i] + _loff
                    # 定义体本身不是上游输出，挖掉定义跨度
                    _up_hit_text = _up
                    for _d in defs:
                        _ds = _d[1] - _up_pos
                        _de = _d[3] - _up_pos
                        if 0 <= _ds < len(_up):
                            _up_hit_text = (
                                _up_hit_text[:_ds]
                                + " " * max(0, min(
                                    _de, len(_up)) - _ds)
                                + _up_hit_text[min(
                                    _de, len(_up)):])
                    # 构造上游展开（R36 可靠性）：
                    # echo "$v" | f 的 $v 在体外
                    # 构造，上游判定只看字面整段
                    # 逃逸；展开后 sink/变换配对
                    # 同口径。
                    _up_hit_text = \
                        _expand_constructed_refs(
                            _up_hit_text, _cvals,
                            _ln_pos + _bounds[_i + 1])
                    _producer = _call_hit_seg(
                        _up, _up_pos) or \
                        any(re.search(
                            r"(?:\$\(|`)\s*"
                            + re.escape(_n) + r"\b", _up)
                            for _n in _hit) or \
                        any(re.search(
                            r"\$\{?" + re.escape(_v) + r"\b",
                            _up) and _subst_vars[_v] < _up_pos
                            for _v in _subst_vars)
                    _hit_up = _producer or _body_hit(
                        _up_hit_text)
                    _hit_up_upper = _body_hit(
                        _up_hit_text.upper())
                    _hit_up_xform = any(
                        _body_hit(_xt)
                        for _ds in _sink_xforms.values()
                        for _xt in _xform_candidates(
                            _ds, _up_hit_text))
                    if not _hit_up and not _hit_up_upper \
                            and not _hit_up_xform:
                        continue
                    for _j in range(_i + 1, len(_segs)):
                        if any(_views[k][2] for k in
                               range(_i + 1, _j)):
                            break
                        _down = _views[_j][1]
                        _down_pos = _ln_pos + _bounds[_j]
                        _down_calls = _seg_calls(
                            _down, _down_pos)
                        if _hit_up and _down_calls \
                                & _sink:
                            return True
                        if _hit_up_upper and \
                                _down_calls & _sink_upper:
                            return True
                        if any(
                                _body_hit(_xt)
                                for _fn in _down_calls
                                for _xt in
                                _xform_candidates(
                                    _sink_xforms.get(
                                        _fn, []),
                                    _up_hit_text)):
                            return True
                        if _producer and (
                                _is_write_pipe_segment(
                                    _down)
                                or _compound_pipe_write(
                                    _ln[_pipes[_j - 1]:])):
                            return True
            return False

        def _pipe_positions(text: str) -> list[int]:
            """引号外单管道位置（|| 不是管道、|& 是）；
            括号/花括号深度内的管道是内层命令的，
            不冒充本段下游。"""
            pos, depth, in_s, in_d, i = [], 0, False, False, 0
            while i < len(text):
                ch = text[i]
                if in_s:
                    if ch == "'":
                        in_s = False
                    i += 1
                    continue
                if in_d:
                    if ch == "\\":
                        i += 2
                        continue
                    if ch == '"':
                        in_d = False
                    i += 1
                    continue
                if ch == "\\":
                    i += 2
                    continue
                if ch == "'":
                    in_s = True
                elif ch == '"':
                    in_d = True
                elif ch in "{(":
                    depth += 1
                elif ch in "})":
                    depth -= 1
                elif ch == "|" and depth <= 0:
                    if text[i + 1:i + 2] == "|":
                        i += 1
                    else:
                        pos.append(i)
                i += 1
            return pos

        def _between_ok(between: str) -> bool:
            """本段与下游管道之间没有顶层命令分隔：
            echo OFF; cat | tee 的 tee 不是 echo 的
            下游；{ echo OFF; } | tee 的 ; 在组内、
            tee 是组下游。分隔深度与最小深度对账：
            分隔发生在比最外层收尾更深处即在复合
            体内，不切断管道关系（R31 架构，非首
            管道段 cat | while 同口径）。"""
            depth = min_depth = 0
            sep_depths = []
            stack, cmd_pos = [], True
            in_s = in_d = False
            i, n = 0, len(between)
            _closers = {"done": ("while", "until", "for",
                                  "select"),
                        "fi": ("if",), "esac": ("case",)}
            while i < n:
                ch = between[i]
                if in_s:
                    if ch == "'":
                        in_s = False
                    i += 1
                    continue
                if in_d:
                    if ch == "\\":
                        i += 2
                        continue
                    if ch == '"':
                        in_d = False
                    i += 1
                    continue
                if ch == "\\":
                    i += 2
                    continue
                if ch == "'":
                    in_s = True
                    i += 1
                    continue
                if ch == '"':
                    in_d = True
                    i += 1
                    continue
                if ch.isalpha() or ch == "_":
                    j = i
                    while j < n and (between[j].isalnum()
                                     or between[j] in "_-"):
                        j += 1
                    word = between[i:j]
                    if cmd_pos and between[j:j + 1] != ":":
                        if word in ("while", "until", "if",
                                    "for", "select", "case"):
                            stack.append(word)
                            depth += 1
                            cmd_pos = word in ("while",
                                               "until", "if")
                        elif word in _closers:
                            if stack and stack[-1] in \
                                    _closers[word]:
                                stack.pop()
                            depth -= 1
                            min_depth = min(min_depth, depth)
                            cmd_pos = False
                        elif word in ("do", "then", "else",
                                      "elif", "time",
                                      "command", "builtin",
                                      "exec", "nohup",
                                      "coproc"):
                            cmd_pos = True
                        else:
                            cmd_pos = False
                    else:
                        cmd_pos = False
                    i = j
                    continue
                if ch == "{":
                    if cmd_pos and (i == 0 or
                                    between[i - 1] != "$"):
                        stack.append("{")
                        depth += 1
                    cmd_pos = True
                elif ch == "}":
                    if stack and stack[-1] == "{":
                        stack.pop()
                    depth -= 1
                    min_depth = min(min_depth, depth)
                    cmd_pos = False
                elif ch == "(":
                    if cmd_pos or (i > 0 and
                                   between[i - 1] in "$<>=("):
                        stack.append("(")
                        depth += 1
                    cmd_pos = True
                elif ch == ")":
                    if stack and stack[-1] == "(":
                        stack.pop()
                        depth -= 1
                        min_depth = min(min_depth, depth)
                    cmd_pos = True
                elif ch in ";\n":
                    sep_depths.append(depth)
                    cmd_pos = True
                elif ch == "&":
                    if between[i + 1:i + 2] == "&":
                        sep_depths.append(depth)
                        i += 1
                    elif between[i + 1:i + 2] == ">":
                        pass
                    else:
                        sep_depths.append(depth)
                    cmd_pos = True
                elif ch == "|":
                    if between[i + 1:i + 2] == "|":
                        sep_depths.append(depth)
                        i += 1
                    cmd_pos = True
                elif ch == "!":
                    cmd_pos = True
                i += 1
            return all(d > min_depth for d in sep_depths)

        def _downstream_seg(tail: str, pos: int) -> str:
            """管道后一段命令文本：止于引号外顶层
            ;/换行/&&/||/下一管道，sed 脚本内的 ;
            在引号内不截断（R31 架构 'p;1w'）。"""
            i = pos + 1
            if tail[i:i + 1] == "&":
                i += 1
            start, depth = i, 0
            in_s = in_d = False
            while i < len(tail):
                ch = tail[i]
                if in_s:
                    if ch == "'":
                        in_s = False
                    i += 1
                    continue
                if in_d:
                    if ch == "\\":
                        i += 2
                        continue
                    if ch == '"':
                        in_d = False
                    i += 1
                    continue
                if ch == "\\":
                    i += 2
                    continue
                if ch == "'":
                    in_s = True
                elif ch == '"':
                    in_d = True
                elif ch in "{(":
                    depth += 1
                elif ch in "})":
                    if depth == 0:
                        break
                    depth -= 1
                elif depth == 0 and ch in ";\n|":
                    break
                elif depth == 0 and ch == "&" and \
                        tail[i + 1:i + 2] != ">":
                    break
                i += 1
            return tail[start:i]

        def _downstream_write(tail: str, pos: int) -> bool:
            """管道下游段写面：普通段止于顶层分隔；
            sed/awk 脚本内分号在词值归一后引号已剥、
            与命令分隔不可分（超上界形态走 normed
            文本），脚本命令段扩展到下一管道再判
            （R31 架构 'p;1w' 超上界同口径）。"""
            _seg = _downstream_seg(tail, pos)
            if _is_write_pipe_segment(_seg):
                return True
            _rest = _strip_command_prefix(
                _seg.strip().lstrip("&").strip(),
                strip_env=True)
            if not re.match(
                    r"/?(?:[A-Za-z0-9_.-]+/)*"
                    r"(?:sed|gsed|awk|gawk|mawk|nawk)\b",
                    _rest):
                return False
            _ext = re.split(r"\|&?|&&|\|\||\n",
                            tail[pos + 1:].lstrip("&"))[0]
            return _is_write_pipe_segment(_ext)

        def _pipe_write_after(var: str, seg: str) -> bool:
            """本段之后管道是否写文件/执行（R27/R28，
            R31 补非首段与引号感知切分）：下游任意
            管道段（cat | while …、cat | tee）同
            口径，只看与本段同一管道关系的下游，
            不被同行后续命令的 tee 误伤纯打印段。"""
            idx = var.find(seg)
            tail = var[idx + len(seg):] if idx >= 0 else ""
            for pos in _pipe_positions(tail):
                if not _between_ok(tail[:pos]):
                    continue
                if _compound_pipe_write(tail[pos:]):
                    return True
                if _downstream_write(tail, pos):
                    return True
            return False

        def _pipe_write_in(text: str) -> bool:
            """整行任一管道段是否写文件/执行（超上界
            形态判定用，R28/R31 引号感知）：| dd of= /
            |& tee / | sed -n 'p;1w' / | cat | while …
            与 | tee 同口径。"""
            for pos in _pipe_positions(text):
                if _compound_pipe_write(text[pos:]):
                    return True
                if _downstream_write(text, pos):
                    return True
            return False

        def _pipe_tee_after(var: str, seg: str) -> bool:
            return _pipe_write_after(var, seg)

        def _assign_target(cmd: str, args: str):
            """无等号赋值形态的目标变量名（R28 双席）：
            mapfile/readarray 的数组名参数、getopts 的
            变量名参数、read 的变量名参数都是 shell
            赋值文法，只认名字= token 时
            mapfile -t KUN_STRICT_DEPS <<< OFF /
            getopts a KUN_STRICT_DEPS -a 整段逃逸
            （bash 实测真赋值、转发值 OFF/a）。
            返回目标名（read 多名返回空格连接）或 None。"""
            # 重定向之后是值/文件不是目标名
            # （mapfile -t NAME <<< OFF 的 OFF 不是名）
            args = re.split(r"<<<|>>|[<>]", args)[0]
            toks = [t for t in re.split(r"[\s;&|()<>]+", args)
                    if t]
            if cmd in ("mapfile", "readarray"):
                _arg_opts = ("-d", "-n", "-O", "-s", "-u",
                             "-C", "-c")
                names, i = [], 0
                while i < len(toks):
                    t = toks[i]
                    if t == "--":
                        names += toks[i + 1:]
                        break
                    if t in _arg_opts:
                        i += 2
                        continue
                    if re.match(r"-[A-Za-z]+$", t) and \
                            any(t.endswith(o[1])
                                for o in _arg_opts):
                        i += 2
                        continue
                    if t.startswith("-") and t != "-":
                        i += 1
                        continue
                    names.append(t)
                    i += 1
                return names[-1] if names else None
            if cmd == "getopts":
                plain = [t for t in toks
                         if not t.startswith("-")]
                return plain[1] if len(plain) > 1 else None
            if cmd == "read":
                _arg_opts = ("-p", "-t", "-n", "-N", "-d",
                             "-u", "-a", "-i")
                names, i = [], 0
                while i < len(toks):
                    t = toks[i]
                    if t == "--":
                        names += toks[i + 1:]
                        break
                    if t in _arg_opts:
                        if t == "-a" and i + 1 < len(toks):
                            names.append(toks[i + 1])
                        i += 2
                        continue
                    if re.match(r"-[A-Za-z]+$", t):
                        # 组合选项尾字是带参选项时下一
                        # token 是实参（read -rp prompt x）
                        i += 2 if any(
                            t.endswith(o[1])
                            for o in _arg_opts) else 1
                        continue
                    names.append(t)
                    i += 1
                return " ".join(names) if names else None
            return None

        def shell_expanded_lines(text: str) -> tuple[list[str], bool]:
            """全部 shell 行 brace 展开 + 词值归一后同扫
            （R25 双席）：展开触发不许按标记子串——
            R24 的 brace_expanded_relevant 只展开含
            KUN/STRICT/ALLOW 等片段的行，名字每段都切
            一刀（{K,FOO}UN_{S,FOO}TRICT_{D,FOO}EPS=OFF /
            K{U,X}N_S{T,X}RICT_D{E,X}PS=OFF）行内只剩
            UN_/TRICT/EPS，整段不进展开面。前置过滤就是
            判定入口，过滤条件必须对展开不变，词表补多
            全、切得越碎越逃。改：含 brace 的行一律先
            尝试展开（展开本身有规模上界），展开行与
            原行都做 shell_norm（引号/ANSI-C/转义拼写
            同口径），只返回与原行不同的归一行供同扫。
            超上界 fail-closed 只限可能相关的行：相关
            名字字符在归一后行内成子序列（brace 切名
            后名字字符仍按序在场，展开不变的判定），或
            赋值/export/declare/printf 写 GITHUB_ENV 等
            赋值形态（序列生成名字字母时子序列查不到，
            靠形态兜，R26 形态含 builtin/command/eval/
            time 前缀、printf/echo 间接重定向、左值含
            brace 的赋值 token）；无关大 brace
            （echo {1..99999} /
            for 循环）不误报 unscannable。YAML flow
            mapping 含空白不展开、合法形态不误报。
            返回 (归一行, 是否超上界且相关)。"""
            lines, unscannable = [], False
            # exec 持久重定向跨段状态（R29 架构）：
            # exec >>$f 后 printf 序列赋值无本段
            # 重定向仍真写文件，判定只看本段整段
            # 逃逸；组重定向 } >> $f 同族。
            _exec_write = False
            _group_write = _group_redirect_write(text) \
                or _function_redirect_write(text, "any") \
                or _constructed_write(text, "any")
            for ln in logical_shell_lines(text):
                code = strip_comment(ln)
                if not code.strip():
                    continue
                variants = [code]
                if "{" in code:
                    expanded = brace_expand(code)
                    if expanded is None:
                        normed = shell_norm(code)
                        # R26 可靠性：超上界相关性形态不许
                        # 只认行首 export/赋值/GITHUB_ENV
                        # 字面——builtin/command/eval/time
                        # 前缀的 export、printf/echo 重定向
                        # 到间接文件变量（>> $f）、序列逐
                        # 字母生成名字（子序列查不到目标
                        # 字母）整段逃逸。形态判定：剥
                        # YAML 前缀、wrapper 与前置赋值后
                        # 命令是 export/declare/typeset/
                        # local/readonly，或 printf/echo/
                        # cat/tee 带重定向，或任一赋值
                        # token 的左值含 brace（名字由
                        # 展开生成），或赋值打头。无关大
                        # brace（echo/for 无重定向）不误报。
                        # R27 架构：复合命令上下文（! /
                        # case 模式 / 函数头 / while 等）
                        # 与管道 tee 写面同口径——printf
                        # 序列赋值 | tee $f 此前形态判定
                        # 只认重定向不认管道写面整段逃逸；
                        # 无赋值 token 的 echo 大 brace |
                        # tee 仍不误报（靠左值含 brace 的
                        # 赋值 token 判定，不靠 tee 本身）。
                        _shape_s = _strip_command_prefix(
                            normed, strip_env=True)
                        _cmd_m = re.match(
                            r"/?(?:[A-Za-z0-9_.-]+/)*"
                            r"([A-Za-z_][A-Za-z0-9_-]*)", _shape_s)
                        _cmd = _cmd_m.group(1) if _cmd_m else ""
                        _write = bool(re.search(r">>?", normed)) \
                            or _pipe_write_in(normed) \
                            or _exec_write or _group_write
                        # echo/printf/cat 写面须带赋值形态
                        # （R29）：echo {1..99999} | tee
                        # 无赋值 token 不误报 unscannable，
                        # 序列生成赋值 token 带 = 照抓。
                        _assign_tok = any(
                            "=" in _tok for _tok in re.split(
                                r"[\s;&|()<>]+", normed))
                        shape = _cmd in (
                            "export", "declare", "typeset",
                            "local", "readonly", "tee") or \
                            (_cmd in ("printf", "echo", "cat")
                             and _write and (_assign_tok or
                                             "GITHUB_ENV"
                                             in normed)) or \
                            "GITHUB_ENV" in code or \
                            "GITHUB_ENV" in normed or \
                            re.match(r"[^\s;&|()<>]*=", _shape_s) or \
                            ((_cmd not in ("printf", "echo",
                                           "cat")
                              or _write)
                             and any(
                                 "=" in _tok and
                                 "{" in _tok.split("=", 1)[0]
                                 for _tok in re.split(
                                     r"[\s;&|()<>]+", normed)))
                        if shape or any(
                                _is_subsequence(name, normed)
                                for name in _relevant_names):
                            unscannable = True
                    elif expanded != code:
                        variants.append(expanded)
                for var in variants:
                    normed = shell_norm(var)
                    if normed != code and normed not in lines:
                        lines.append(normed)
                _en = shell_norm(code)
                _erest = _strip_command_prefix(
                    _en, strip_env=True)
                if re.match(r"(?:[^\s;|&]*/)?exec\b", _erest) \
                        and re.search(
                            r">>?(?!\s*(?:/dev/null\b|&[0-9]))",
                            _erest):
                    _exec_write = True
            return lines, unscannable


        def variable_name_assignment_problems(
                text: str, label: str) -> list[str]:
            """变量名赋值 fail-closed（R26 架构）。

            x=KUN_STRICT_DEPS; export $x=OFF /
            export ${x}=OFF 运行时真导出 OFF，env 判定
            要求名字与 =OFF 字面相邻整段逃逸；名字经
            变量展开不可核实（可以是 strict/opt-out
            任一名），export/declare/typeset/local/
            readonly/env 赋值参数左值含 $ 且值非字面
            ON 一律报，值 ON 放行（strict 面合法口径，
            opt-out 名字面在场时整文查已报）。确定性
            名字 ${x:-FOO}=OFF 归一后左值无 $、不误报；
            ${x:-KUN_STRICT_DEPS}=OFF 归一后明文同扫。
            printf/echo/cat/tee 只在带重定向/管道 tee 时查
            （写 $GITHUB_ENV/间接文件），纯打印不查。
            复合命令上下文（! / case / 函数头 / while /
            until / elif）同口径（R27 架构）。
            printf -v 动态名、declare -n nameref 绑
            相关名同口径。echo 'export $x=OFF' 打印
            字符串不算命令（段首命令判定）。"""
            probs = []
            # exec 持久重定向/组重定向跨段写面与
            # coproc 动态名（R29 双席）：exec >>$f 后
            # echo $x=OFF 无本段重定向仍真写；
            # coproc $x { …; } 数组名是赋值文法。
            _exec_write = False
            # 复合重定向补 fi/esac 与函数调用（R30
            # 双席）：if …; fi >> $f / case … esac >>
            # $f / f >> $f 与 done >> 同族跨段写面，
            # 只认循环收尾整段逃逸。
            _func_write = _function_redirect_write(
                text, "var")
            _group_write = _group_redirect_write(text) \
                or _func_write
            if _func_write:
                probs.append(
                    f"{label} function-bound variable-name "
                    "write (producer/consumer/variable-name "
                    "call, fail-closed)")
            if _constructed_write(text, "var"):
                probs.append(
                    f"{label} printf-constructed "
                    "variable-name assignment via "
                    "variable (fail-closed)")
            for ln in logical_shell_lines(text):
                code = strip_comment(ln)
                if not code.strip():
                    continue
                variants = [code]
                if "{" in code:
                    _exp = brace_expand(code)
                    if _exp is not None and _exp != code:
                        variants.append(_exp)
                for var in variants:
                    for seg in split_commands(var):
                        norm = shell_norm(
                            _mask_literal_dollar(seg)).strip()
                        if not norm:
                            continue
                        _pre = re.sub(
                            r"^\s*(?:-\s+)?(?:run:\s*)?",
                            "", norm)
                        _cop = re.search(
                            r"(?:^|[\s;|&({!])coproc\s+"
                            r"(\$\{[^}]*\}|"
                            r"\$[^\s;|&({]+|"
                            r"KUN_STRICT_DEPS|"
                            r"KUN_ALLOW_UNVERIFIED|"
                            r"KUN_ALLOW_CUSTOM_TOOLCHAIN)"
                            r"(?:\b|\s|\{|\()",
                            _pre)
                        # coproc ${x:-FOO} 归一后左值无 $
                        # （R30 可靠性）：确定性参数展开
                        # 默认值不是运行时名字上界，x 可
                        # 指向 strict 名，原文 coproc 后
                        # 带 $ 即动态名 fail-closed。
                        if not _cop and re.search(
                                r"(?:^|[\s;|&({!])coproc\s+\$",
                                seg):
                            _cop = re.search(
                                r"coproc\s+(\S+)", seg)
                        if _cop and not re.match(
                                r"(?:echo|printf|grep|cat)\b",
                                _pre):
                            probs.append(
                                f"{label} coproc assigns "
                                f"dynamic/relevant name "
                                f"'{_cop.group(1)}' "
                                f"(fail-closed): {norm[:90]}")
                        # 命令位置文法全集（R27 架构）：
                        # ! / case 模式 / 函数头 / while /
                        # until / elif 后的 export 仍是
                        # 同一赋值命令，wrapper 表子集
                        # 整段逃逸。
                        rest = _strip_command_prefix(norm)
                        _cm = re.match(
                            r"/?(?:[A-Za-z0-9_.-]+/)*"
                            r"([A-Za-z_][A-Za-z0-9_-]*)\b(.*)$",
                            rest, re.S)
                        if not _cm:
                            continue
                        cmd, args = _cm.group(1), _cm.group(2)
                        if cmd in ("sh", "bash", "zsh"):
                            _sh_c = re.search(
                                r"\s-c\b\s*(.*)$", args, re.S)
                            if _sh_c:
                                # sh -c 'export $x=OFF' 内层同扫
                                probs += \
                                    variable_name_assignment_problems(
                                        _sh_c.group(1), label)
                                continue
                        if cmd not in ("echo", "printf",
                                       "grep", "egrep", "fgrep",
                                       "rg", "sed", "gsed", "awk", "cat",
                                       "test", "head", "tail"):
                            _inner_sh = re.search(
                                r"\b(?:sh|bash|zsh|dash|ksh)"
                                r"\b[^;|&]*\s-[A-Za-z]*c"
                                r"[A-Za-z]*\s+(.*)$", norm, re.S)
                            if _inner_sh and cmd not in (
                                    "sh", "bash", "zsh"):
                                probs += \
                                    variable_name_assignment_problems(
                                        _inner_sh.group(1), label)
                        if cmd == "find":
                            _ex = re.search(
                                r"-(?:exec|execdir|ok|okdir)"
                                r"\b\s*(.*)$", args, re.S)
                            if _ex:
                                probs += \
                                    variable_name_assignment_problems(
                                        _ex.group(1), label)
                        if cmd in ("mapfile", "readarray",
                                   "getopts", "read"):
                            # 无等号赋值动态目标名（R28）：
                            # mapfile -t $x <<< OFF /
                            # getopts a $x / read $x 运行时
                            # 真给 $x 指向的名字赋值，名字
                            # 不可核实 fail-closed；字面
                            # ON 的 herestring 放行同
                            # export $x=ON 口径。
                            _tgt = _assign_target(cmd, args) or ""
                            if "$" in _tgt and not re.search(
                                    r"<<<\s*ON\b", norm):
                                probs.append(
                                    f"{label} variable-name "
                                    f"assignment via {cmd} "
                                    f"target '{_tgt}' "
                                    f"(unverifiable name, "
                                    f"fail-closed): {norm[:90]}")
                            continue
                        if cmd == "exec" and re.search(
                                r">>?(?!\s*(?:/dev/null\b|"
                                r"&[0-9]))", args):
                            _exec_write = True
                        assign_cmd = cmd in (
                            "export", "declare", "typeset",
                            "local", "readonly", "env")
                        write_cmd = cmd == "tee" or (
                            cmd in ("printf", "echo", "cat")
                            and (bool(re.search(
                                    r">>?(?!\s*(?:/dev/null\b|"
                                    r"&[12]\b))", norm))
                                 or _pipe_write_after(var, seg)
                                 or _exec_write
                                 or _group_write))
                        if cmd == "printf":
                            _vm = re.search(
                                r"(?:^|\s)-v\s*(\S+)\s+(\S+)",
                                args)
                            if _vm and ("$" in _vm.group(1)
                                        or _vm.group(1) in
                                        _relevant_names) and \
                                    _vm.group(2).upper() != "ON":
                                probs.append(
                                    f"{label} printf -v assigns "
                                    f"dynamic/relevant name to "
                                    f"'{_vm.group(2)}' (only ON "
                                    f"allowed): {norm[:90]}")
                        if write_cmd and cmd in (
                                "printf", "echo", "cat") and \
                                _text_printf_hit(seg, "var",
                                _outer_fmt_for(text, seg)):
                            probs.append(
                                f"{label} printf-constructed "
                                "variable-name assignment "
                                f"(fail-closed): {norm[:90]}")
                        if not (assign_cmd or write_cmd):
                            continue
                        if cmd in ("declare", "typeset",
                                   "local") and re.search(
                                       r"(?:^|\s)-[A-Za-z]*n"
                                       r"[A-Za-z]*\b", args):
                            for _tok in re.split(
                                    r"[\s;&|()<>]+", args):
                                if "=" in _tok and (
                                        "$" in _tok.split(
                                            "=", 1)[1]
                                        or _tok.split(
                                            "=", 1)[1] in
                                        _relevant_names):
                                    probs.append(
                                        f"{label} nameref binds "
                                        f"dynamic/relevant name: "
                                        f"{norm[:90]}")
                        for _tok in re.split(
                                r"[\s;&|()<>]+", args):
                            if "=" not in _tok:
                                continue
                            _lhs, _val = _tok.split("=", 1)
                            if "$" not in _lhs:
                                continue
                            if _val.upper() == "ON":
                                continue
                            probs.append(
                                f"{label} variable-name "
                                f"assignment '{_tok}' value "
                                f"is not literal ON "
                                f"(unverifiable name, "
                                f"fail-closed): {norm[:90]}")
            return list(dict.fromkeys(probs))

        def strict_env_assignment_problems(
                text: str, label: str) -> list[str]:
            """strict env 赋值判定铺到脚本面（R27 可靠性）。

            env_override_problems 只对 workflow 文件调用，
            脚本只走 scan_strict：export
            ${x:-KUN_STRICT_DEPS=OFF}（乃至明文 export
            KUN_STRICT_DEPS=OFF）后接转发 token，scan 面
            整段零 problems，转发值真为 OFF，env/cache
            对账看到 env OFF + cache OFF 一致不兜。判定
            函数单源了、消费面没单源——入口全集按扫描
            文件清单对账，不按函数调用点对账。明文/
            归一后 strict 赋值（plain/export/declare/
            typeset/local/readonly/env/eval/sh -c 内层/
            复合命令上下文/写文件面）值非字面 ON 一律
            报；转发习语豁免：值恰为 ${KUN_STRICT_DEPS}
            本身（恒等转发）或归一为 ON 的
            ${KUN_STRICT_DEPS:-ON} 默认 ON、条件转发
            strict_arg="-DKUN_STRICT_DEPS=${...}"（左值
            不是 strict 名）不误报，存量脚本零误报为
            验收线。纯打印/只读命令（echo/printf 无
            写面、grep/test 等）不报；unset 与
            export -n / declare +x 摘除 strict 同报。"""
            probs = []
            _cvals_cache = [None]
            _readonly_cmds = (
                "grep", "egrep", "fgrep", "rg", "sed", "gsed", "awk",
                "head", "tail", "less", "more", "diff", "cmp",
                "test", "true", "false")
            # exec 持久重定向跨段状态（R29 架构）：
            # exec >> $GITHUB_ENV 后 echo strict 赋值
            # 无本段重定向仍真写；exec 3>>$f + echo
            # >&3、组重定向 { echo …; } >> $f 同族。
            # 重定向生命周期跨段，判定只看本段整段
            # 逃逸。coproc 数组名是无等号赋值文法
            # （R29 可靠性）。
            _exec_write = False
            _func_write = _function_redirect_write(
                text, "strict")
            _group_write = _group_redirect_write(text) \
                or _func_write
            if _func_write:
                probs.append(
                    f"{label} function-bound strict write "
                    "(producer/consumer/variable-name "
                    "call, fail-closed)")
            if _constructed_write(text, "strict"):
                probs.append(
                    f"{label} printf-constructed strict "
                    "assignment via variable "
                    "(fail-closed)")
            for ln in logical_shell_lines(text):
                code = strip_comment(ln)
                if not code.strip():
                    continue
                variants = [code]
                if "{" in code:
                    _exp = brace_expand(code)
                    if _exp is not None and _exp != code:
                        variants.append(_exp)
                for var in variants:
                    for seg in split_commands(var):
                        norm = shell_norm(
                            _mask_literal_dollar(seg)).strip()
                        if not norm:
                            continue
                        rest = _strip_command_prefix(norm)
                        _cm = re.match(
                            r"/?(?:[A-Za-z0-9_.-]+/)*"
                            r"([A-Za-z_][A-Za-z0-9_-]*|\[\[?)\b"
                            r"(.*)$", rest, re.S)
                        cmd = _cm.group(1) if _cm else ""
                        args = _cm.group(2) if _cm else rest
                        _pre = re.sub(
                            r"^\s*(?:-\s+)?(?:run:\s*)?",
                            "", norm)
                        if re.search(
                                r"(?:^|[\s;|&({!])coproc\s+"
                                r"KUN_STRICT_DEPS\b", _pre) \
                                and cmd not in (
                                    "echo", "printf", "grep",
                                    "cat"):
                            probs.append(
                                f"{label} assigns strict "
                                f"env via coproc target "
                                f"(value unverifiable, "
                                f"fail-closed): {norm[:90]}")
                        if cmd == "exec" and re.search(
                                r">>?(?!\s*(?:/dev/null\b|"
                                r"&[0-9]))", args):
                            _exec_write = True
                        # eval 命令位置全集（R39 同族）：
                        # f() { eval "$y"; } 体内 eval
                        # 不在段首，只认段首 eval 整段
                        # 逃逸；命令位置（段首/;/|/&/
                        # {/() 后的 eval 同判定，echo
                        # eval 等实参位置不算。
                        # then/else/do/! 后 eval 同命令
                        # 位置（R40 架构）：枚举集不含
                        # 复合命令关键字与否定整段逃逸。
                        # case 模式 ) 后 eval 同命令位置
                        # （R41 双席）：case y in y) eval
                        # 只认段首/关键字整段逃逸。
                        _eval_m = re.search(
                            r"(?:^|[;|&({]\s*|"
                            r"\)\s*|"
                            r"\bcase\b[^;]*\bin\b"
                            r"[^;]*\)\s*)"
                            r"(?:(?:then|else|do|!)\s+|"
                            r"elif\s+[^;]*;\s*then\s+)*"
                            r"(?:command\s+|builtin\s+|"
                            r"time\s+)?eval\s+(.*)$",
                            norm, re.S)
                        # norm 抹空 eval 实参
                        # （R45 扩探）：eval
                        # "${x:-}" 归一后只剩
                        # eval，命令位置匹配
                        # 整段逃逸；原始段同
                        # 匹配兜底，内层重构
                        # 在下方。
                        if not _eval_m:
                            _eval_m = re.search(
                                r"(?:^\s*|[;|&({]\s*|"
                                r"\)\s*)"
                                r"(?:(?:then|else|do|!)"
                                r"\s+)*"
                                r"(?:command\s+|"
                                r"builtin\s+|time\s+)?"
                                r"eval\s+(.*)$",
                                seg, re.S)
                        if _eval_m:
                            # eval 内构造展开（R37 可靠
                            # 性）：eval "echo $v >> $f"
                            # 内层展开构造值后同判定，
                            # 只认字面内层整段逃逸；无
                            # 写面 eval 不误报（递归内层
                            # echo 无重定向自会放行）。
                            if _cvals_cache[0] is None:
                                _cvals_cache[0] = \
                                    _constructed_var_values(
                                        text)
                            _eval_words = []
                            for _w in _shell_words(
                                    _eval_m.group(1)):
                                if _w in (";", "}", ")",
                                          "&&", "||",
                                          "|", "&"):
                                    break
                                _eval_words.append(_w)
                            _eval_inner = " ".join(
                                shell_norm(_w).strip(
                                    "\"'")
                                for _w in _eval_words)
                            # eval 整词参数修饰（R45
                            # 扩探）：eval "${x:-}"
                            # shell_norm 按未设取
                            # 默认空 word 整词抹掉，
                            # 内层为空整段逃逸；
                            # 原始段重构内层交
                            # _evm 修饰判定。
                            if not _eval_inner.strip():
                                _raw_m = re.search(
                                    r"\beval\s+(.*)$",
                                    _mask_literal_dollar(
                                        seg), re.S)
                                if _raw_m:
                                    _eval_inner = \
                                        " ".join(
                                            _w.strip(
                                                "\"'")
                                            for _w in
                                            _shell_words(
                                                _raw_m
                                                .group(1))
                                            if _w not in (
                                                ";", "}",
                                                ")", "&&",
                                                "||", "|",
                                                "&"))
                            # eval 命令串变量内构造引用
                            # （R38 双席）：x='echo $v
                            # >> $f'; eval "$x" 只认串
                            # 内直写引用整段逃逸；命令
                            # 串字面先解析再展开构造。
                            # eval 命令串转手闭包
                            # （R39 双席）：y=$x /
                            # y="$x" / declare y=$x /
                            # 两跳 z=$y 只解析一层
                            # 字面赋值整段逃逸；命令
                            # 串变量按赋值链传递闭包
                            # 解析到字面串再展开构造
                            # 引用，无写面内层递归
                            # 自会放行不误报。
                            for _hop in range(8):
                                # eval 切片/间接同
                                # _eval_inners（R44
                                # 双席）。
                                _evm = re.fullmatch(
                                    r"\$\{(!)?([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)"
                                    r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?"
                                    r"(:\s*-?\d+"
                                    r"(?::\s*-?\d+)?)?"
                                    r"(?:(?::[-=+?]|"
                                    r"[-=+?#%/])[^}]*)?\}"
                                    r"|\$([A-Za-z_]"
                                    r"[A-Za-z0-9_]*)",
                                    _eval_inner.strip())
                                if not _evm:
                                    break
                                if _evm.group(1):
                                    _tgt9 = \
                                        _cmd_string_value(
                                            text,
                                            _evm.group(2),
                                            None, 0)
                                    _tm9 = re.fullmatch(
                                        r"([A-Za-z_]"
                                        r"[A-Za-z0-9_]*)"
                                        r"(?:\[((?:[^\[\]]|\[[^\]]*\])+)\])?",
                                        (_tgt9 or "")
                                        .strip())
                                    if not _tm9:
                                        break
                                    _next_inner = \
                                        _cmd_string_value(
                                            text,
                                            _tm9.group(1),
                                            None, 0,
                                            _tm9.group(2))
                                    if _next_inner \
                                            is None:
                                        break
                                    _eval_inner = \
                                        _next_inner
                                    continue
                                _idx9 = _evm.group(3)
                                if _evm.group(4) \
                                        is not None:
                                    _idx9 = (_idx9
                                             or "@") + \
                                        _evm.group(4)
                                _next_inner = \
                                    _cmd_string_value(
                                        text,
                                        _evm.group(2)
                                        or _evm.group(5),
                                        None, 0, _idx9)
                                for _am2 in re.finditer(
                                        r"(?:^|[\s;|&({!])"
                                        r"(?:(?:export|local|"
                                        r"readonly)\s+|"
                                        r"(?:declare|typeset)"
                                        r"\s+(?:-\w+\s+)*)?"
                                        + re.escape(
                                            _evm.group(2)
                                            or _evm.group(5))
                                        + r"=('[^']*'|"
                                        r"\"[^\"]*\""
                                        r"|[^\s;|&]+)",
                                        text):
                                    _aval2 = shell_norm(
                                        _am2.group(1)
                                    ).strip("\"'")
                                    if "$(" not in \
                                            _aval2 and \
                                            _next_inner \
                                            is None:
                                        _next_inner = \
                                            _aval2
                                if _next_inner is None \
                                        or _next_inner == \
                                        _eval_inner.strip():
                                    break
                                if _idx9 \
                                        is not None and \
                                        _next_inner \
                                        .startswith("(") \
                                        and _next_inner \
                                        .endswith(")"):
                                    _next_inner = \
                                        _next_inner[1:-1] \
                                        .strip()
                                _eval_inner = _next_inner
                            _eval_inner = \
                                _expand_constructed_refs(
                                    _eval_inner,
                                    _cvals_cache[0])
                            if _eval_inner.strip() and \
                                    _eval_inner.strip() \
                                    != norm:
                                probs += \
                                    strict_env_assignment_problems(
                                        _eval_inner,
                                        label)
                        if cmd in ("sh", "bash", "zsh"):
                            _sh_c = re.search(
                                r"\s-c\b\s*(.*)$", args, re.S)
                            if _sh_c:
                                probs += \
                                    strict_env_assignment_problems(
                                        _sh_c.group(1), label)
                                continue
                        if cmd not in ("echo", "printf",
                                       "grep", "egrep", "fgrep",
                                       "rg", "sed", "gsed", "awk", "cat",
                                       "test", "head", "tail"):
                            _inner_sh = re.search(
                                r"\b(?:sh|bash|zsh|dash|ksh)"
                                r"\b[^;|&]*\s-[A-Za-z]*c"
                                r"[A-Za-z]*\s+(.*)$", norm, re.S)
                            if _inner_sh and cmd not in (
                                    "sh", "bash", "zsh"):
                                probs += \
                                    strict_env_assignment_problems(
                                        _inner_sh.group(1), label)
                        if cmd == "find":
                            _ex = re.search(
                                r"-(?:exec|execdir|ok|okdir)"
                                r"\b\s*(.*)$", args, re.S)
                            if _ex:
                                probs += \
                                    strict_env_assignment_problems(
                                        _ex.group(1), label)
                        # 无等号赋值形态（R28 双席）：for/
                        # select 循环变量、mapfile/
                        # readarray 数组名、getopts/read
                        # 目标名都是赋值文法，只认名字=
                        # token 时 for KUN_STRICT_DEPS in
                        # OFF / mapfile -t KUN_STRICT_DEPS
                        # <<< OFF / getopts a
                        # KUN_STRICT_DEPS 整段逃逸（bash
                        # 实测转发值 OFF/a）。for/select
                        # 值全字面 ON 放行，其余（无 in
                        # 列表隐含 $@、值含非 ON）报；
                        # mapfile/getopts 目标名即报
                        # （值不可核实），read 只认
                        # herestring 字面 ON 放行。
                        _loop = re.match(
                            r"(?:for|select)\s+KUN_STRICT_DEPS"
                            r"\b\s*(?:in\b(.*))?$", rest)
                        if _loop:
                            _vals = [t for t in re.split(
                                r"[\s;&|()<>]+",
                                _loop.group(1) or "") if t]
                            if not _vals or any(
                                    v.upper() != "ON"
                                    for v in _vals):
                                probs.append(
                                    f"{label} loop-assigns "
                                    f"strict env via "
                                    f"'{rest[:60]}' (only "
                                    f"literal ON allowed): "
                                    f"{norm[:90]}")
                            continue
                        if cmd in ("mapfile", "readarray",
                                   "getopts", "read"):
                            _tgt = _assign_target(cmd, args) or ""
                            if "KUN_STRICT_DEPS" in \
                                    _tgt.split() and not (
                                        cmd == "read"
                                        and re.search(
                                            r"<<<\s*ON\b", norm)):
                                probs.append(
                                    f"{label} assigns strict "
                                    f"env via {cmd} target "
                                    f"(value unverifiable, "
                                    f"fail-closed): {norm[:90]}")
                            continue
                        # 写面判定（R28 双席）：只读名单按
                        # 命令名判定、不按参数语义时
                        # sed -i / awk print >> / echo |
                        # cat >> $GITHUB_ENV / printf | sh
                        # 整段逃逸。sed/awk 带写参数或
                        # 任一只读/打印命令带重定向/管道
                        # 写面时不再跳过，token 判定同口径；
                        # 纯打印/只读（grep、sed -n、
                        # awk print 无重定向）不报。
                        _redir_write = bool(re.search(
                            r">>?(?!\s*(?:/dev/null\b|"
                            r"&[12]\b))", norm))
                        _pipe_write = _pipe_write_after(var, seg)
                        _sed_write = cmd in ("sed", "gsed") and \
                            _sed_writes(args)
                        _awk_write = cmd in (
                            "awk", "gawk", "mawk") and \
                            _awk_writes(norm, args)
                        write_cmd = cmd == "tee" or (
                            cmd in ("printf", "echo", "cat")
                            and (_redir_write or _pipe_write
                                 or _exec_write
                                 or _group_write))
                        if cmd in _readonly_cmds or \
                                cmd in ("[", "[["):
                            if not (_redir_write or _pipe_write
                                    or _sed_write
                                    or _awk_write
                                    or _exec_write
                                    or _group_write):
                                continue
                        if cmd in ("printf", "echo", "cat") \
                                and not write_cmd:
                            continue
                        if _sed_write or _awk_write or \
                                cmd in _readonly_cmds:
                            # sed 脚本/awk 程序内的
                            # KUN_STRICT_DEPS=OFF 不在
                            # token 头（s/…=ON/…=OFF/），
                            # 写面下按出现判定，值 ON /
                            # 恒等转发放行。
                            for _sm in re.finditer(
                                    r"KUN_STRICT_DEPS\s*=\s*"
                                    r"([A-Za-z0-9_$-]+)", norm):
                                _sv = _sm.group(1)
                                if _sv.upper() != "ON" and \
                                        _sv not in (
                                            "$KUN_STRICT_DEPS",
                                            "${KUN_STRICT_DEPS}"):
                                    probs.append(
                                        f"{label} shell-assigns "
                                        f"strict env to "
                                        f"'{_sv}' (only ON / "
                                        f"default-ON forwarding "
                                        f"allowed): {norm[:90]}")
                        if cmd in ("awk", "gawk",
                                   "mawk", "nawk") and (
                                _redir_write
                                or _pipe_write
                                or _awk_write
                                or _exec_write
                                or _group_write) and \
                                _text_printf_hit(
                                    seg, "strict",
                                    env_text=text):
                            probs.append(
                                f"{label} awk-printf-"
                                "constructed strict env "
                                f"assignment (fail-closed)"
                                f": {norm[:90]}")
                        if write_cmd and cmd in (
                                "printf", "echo", "cat") and \
                                _text_printf_hit(seg, "strict",
                                _outer_fmt_for(text, seg)):
                            probs.append(
                                f"{label} printf-constructed "
                                "strict env assignment "
                                f"(fail-closed): {norm[:90]}")
                        if write_cmd and cmd in (
                                "printf", "echo", "cat") \
                                and _pipe_write:
                            # 直管道变换落盘（R35 可靠性）：
                            # echo FFO=… | rev >> $f /
                            # echo <b64> | base64 -d >> $f
                            # 上游原文无 strict token，
                            # 按下游变换判定。
                            _tail = var[var.find(seg)
                                        + len(seg):] \
                                if seg in var else ""
                            # 构造上游直管道变换同口径：
                            # echo "$v" | rev >> 的 $v
                            # 是编码文本，展开后变换
                            # 配对判定。
                            if _cvals_cache[0] is None:
                                _cvals_cache[0] = \
                                    _constructed_var_values(
                                        text)
                            _norm_x = \
                                _expand_constructed_refs(
                                    norm,
                                    _cvals_cache[0])
                            for _xt in _xform_candidates(
                                    _xform_descs(_tail),
                                    _norm_x):
                                if any(
                                        _sv.upper() != "ON"
                                        for _sv in re.findall(
                                            r"KUN_STRICT_DEPS"
                                            r"\s*=\s*"
                                            r"([A-Za-z0-9_$-]+)",
                                            _xt)):
                                    probs.append(
                                        f"{label} pipe-"
                                        "transform writes "
                                        "strict env "
                                        "(fail-closed): "
                                        f"{norm[:90]}")
                                    break
                        if write_cmd and cmd in (
                                "printf", "echo", "cat"):
                            # printf 'x\\nKUN_STRICT_DEPS=OFF'
                            # 输出第二行才是赋值行，token
                            # 头是 x\\n 不在名字头（R31
                            # 架构体内 sed 形态上游）；
                            # 写面下按行首出现判定，值
                            # ON/恒等转发放行。
                            for _sm in re.finditer(
                                    r"(?:\\[nr]|\n|^|"
                                    r"[\s;'\"(])"
                                    r"KUN_STRICT_DEPS\s*=\s*"
                                    r"([A-Za-z0-9_$-]+)", norm):
                                _sv = _sm.group(1)
                                if _sv.upper() != "ON" and \
                                        _sv not in (
                                            "$KUN_STRICT_DEPS",
                                            "${KUN_STRICT_DEPS}"):
                                    probs.append(
                                        f"{label} shell-assigns "
                                        f"strict env to "
                                        f"'{_sv}' (only ON / "
                                        f"default-ON forwarding "
                                        f"allowed): {norm[:90]}")
                        for _tok in re.split(
                                r"[\s;&|()<>]+", norm):
                            _tok = _tok.rstrip("}`")
                            if cmd == "unset" and \
                                    _tok == "KUN_STRICT_DEPS":
                                probs.append(
                                    f"{label} unsets strict env "
                                    f"(forwarding dies silently): "
                                    f"{norm[:90]}")
                                continue
                            if cmd in ("export", "declare",
                                       "typeset", "local") and \
                                    _tok == "KUN_STRICT_DEPS" and \
                                    re.search(
                                        r"(?:^|\s)(?:-[A-Za-z]*n"
                                        r"[A-Za-z]*|\+x)\b", args):
                                probs.append(
                                    f"{label} unexports strict "
                                    f"env: {norm[:90]}")
                                continue
                            if write_cmd and \
                                    _tok == "KUN_STRICT_DEPS" and \
                                    "<<" in norm:
                                probs.append(
                                    f"{label} heredoc-writes "
                                    f"strict env (value on "
                                    f"following line, "
                                    f"unverifiable): {norm[:90]}")
                                continue
                            _m = re.match(
                                r"KUN_STRICT_DEPS"
                                r"(\[[^\]]*\])?(\+)?=(.*)$",
                                _tok)
                            if not _m:
                                continue
                            _val = _m.group(3).rstrip("}`")
                            if not _m.group(1) and \
                                    not _m.group(2) and (
                                        _val.upper() == "ON"
                                        or _val in (
                                            "$KUN_STRICT_DEPS",
                                            "${KUN_STRICT_DEPS}")):
                                continue
                            if _m.group(2) and not _val:
                                continue
                            probs.append(
                                f"{label} shell-assigns strict "
                                f"env to '{_val}' (only ON / "
                                f"default-ON forwarding "
                                f"allowed): {norm[:90]}")
            return list(dict.fromkeys(probs))

        def configure_segments(text: str,
                               expand_brace: bool = True) -> list[tuple[str, object]]:
            logical, buf = [], ""
            for ln in text.splitlines():
                s_ = ln.strip()
                if (s_.endswith("\\") or s_.endswith("`")) \
                        and not s_.startswith("#"):
                    # 续行零宽删除（R24）：插入空格会切开
                    # -U{*,\\<换行>OTHER} 的 brace 词。
                    buf += s_[:-1]
                    continue
                logical.append(buf + s_)
                buf = ""
            if buf:
                logical.append(buf)
            segs = []
            for cmd in logical:
                for seg in split_commands(strip_comment(cmd)):
                    seg = seg.strip()
                    if not seg:
                        continue
                    # brace expansion 在命令/参数识别之前展开
                    # （R23）：{-S.,-Bbuild} 藏 -S/-B、{cmake,
                    # echo} 藏命令名，未展开判定整段漏检；
                    # {echo,cmake} 展开后是 echo 命令、照常
                    # 跳过。展开超上界 fail-closed 交调用方报。
                    # echo/printf 跳过不得盖命令替换
                    # （R27 架构）：echo $(cmake …) /
                    # printf '%s' "$(cmake …)" /
                    # echo `cmake …` 运行时真执行，
                    # 前缀跳过在替换内容之前整段逃逸；
                    # 单引号内替换是字面、照常跳过。
                    _subst = _has_cmd_subst(seg) \
                        if expand_brace else "$(" in seg
                    if seg.startswith(
                            ("echo ", "printf ", "throw ",
                             "Write-Host")) and not _subst:
                        continue
                    if expand_brace:
                        expanded = brace_expand(seg)
                        if expanded is None:
                            # 无关段大 brace 不误报（R24）：
                            # echo/for 的 {1..99999} 不是
                            # configure 面；像 configure 的段
                            # 超上界才 fail-closed。相关性
                            # 判定走归一文本（R26：命令名
                            # 引号/ANSI-C/参数展开切开时
                            # 字面 cmake 查不到）。
                            _low = shell_norm(seg).lower()
                            if any(t in _low for t in (
                                    "cmake", "kun", "strict",
                                    "-s", "-b", "-d", "-u",
                                    "preset", "=off", "allow")):
                                segs.append((seg, True))
                            continue
                        seg = expanded
                    # 段识别走同一词值归一（R26 架构）：
                    # cm''ake / c"m"ake / cm\ake /
                    # $'\143make' / ${x:-cm}ake 运行时
                    # 都是 cmake，识别在归一之前按字面
                    # 找 cmake 整段不进扫描（OFF 与无
                    # strict 两口径、脚本面无 env 纵深）。
                    # 归一是判定输入的一部分，入口识别
                    # 用未归一文本换拼写即逃逸。返回
                    # 段仍是展开后原文，scan 面只归一
                    # 一次（双重归一会把 ANSI-C 解出的
                    # $'...' 字面再解一层）。ps1 引号
                    # 语义不同、不走 shell 归一。
                    rec = shell_norm(seg) if expand_brace else seg
                    _rec_head = re.sub(
                        r"^\s*(?:-\s+)?(?:run:\s*)?", "", rec)
                    if _rec_head.lstrip().startswith(
                            ("echo ", "printf ", "throw ",
                             "Write-Host")) and not _subst:
                        continue
                    # 变量命令名带 configure 形参数
                    # fail-closed（R27/R28 双席）：$y -S . /
                    # ${y,,} -S . 命令名经变量/参数变换
                    # 不可核实，与变量名赋值同口径；
                    # $CMAKE 已知名字除外。命令位置判定
                    # 按结构剥 wrapper 及其参数（timeout 5 /
                    # nice -n 5 / sudo -u ci / env -u FOO /
                    # stdbuf -oL / taskset -c 0 / find -exec /
                    # sh -c 内层），wrapper 表子集时整段
                    # 逃逸；echo $y -S . 打印参数位不误报
                    # （候选只取段首与替换/复合分隔之后）。
                    def _varcmd_in(_text, _depth=0):
                        if _depth > 4:
                            return False
                        _cands = [_text]
                        for _dm in re.finditer(
                                r"(?:\$\(|<\(|>\(|`|\(|\{)",
                                _text):
                            _cands.append(_text[_dm.end():])
                        for _dm in re.finditer(
                                r"-(?:exec|execdir|ok|okdir)"
                                r"\b\s*", _text):
                            _cands.append(_text[_dm.end():])
                        for _cand in _cands:
                            # docker/podman --entrypoint
                            # 选项值本身是命令槽（R30
                            # 双席）：--entrypoint $y /
                            # --entrypoint=$y 带 configure
                            # 形参数时变量命令名不可核实，
                            # wrapper 剥离把值当选项实参
                            # 吞掉整段逃逸；--entrypoint
                            # cmake …=ON 合法对照不误报。
                            _ep = re.search(
                                r"\b(?:docker|podman|"
                                r"nerdctl)\b[^;|&]*"
                                r"--entrypoint(?:=|\s+)"
                                r"([^\s;|&]*\$[^\s;|&]*)", _cand)
                            if _ep and not _ep.group(1).endswith((
                                    "$CMAKE",
                                    "${CMAKE}")) and \
                                    re.search(
                                        r"(?:^|\s)(?:-S|-B|"
                                        r"--preset)"
                                        r"(?:\s|=|\S|$)",
                                        _cand[_ep.end():]):
                                return True
                            _rest = _strip_command_prefix(
                                _cand, strip_env=True)
                            _shm = re.match(
                                r"(?:[^\s;|&]*/)?"
                                r"(?:sh|bash|zsh|dash|ksh)\b"
                                r"(.*)$", _rest, re.S)
                            if _shm:
                                _inner = re.search(
                                    r"(?:^|\s)-[A-Za-z]*c"
                                    r"[A-Za-z]*\s+(.*)$",
                                    _shm.group(1), re.S)
                                if _inner and _varcmd_in(
                                        _inner.group(1),
                                        _depth + 1):
                                    return True
                            _vm = re.match(
                                r"(\$[^\s;|&()<>]+)\s+"
                                r"([^\n]*)$", _rest)
                            if _vm and _vm.group(1) not in (
                                    "$CMAKE", "${CMAKE}") and \
                                    re.search(
                                        r"(?:^|\s)(?:-S|-B|"
                                        r"--preset)"
                                        r"(?:\s|=|\S|$)",
                                        _vm.group(2)):
                                return True
                            # 未知 wrapper 结构兜底
                            # （R28/R29）：wrapper 表再全
                            # 也有下一格（docker -e
                            # FOO=bar alpine $y / foo
                            # --opt=bar $y / 选项残留
                            # --login $y），段首非打印/
                            # 只读命令后变量词带
                            # configure 形参数按命令位置
                            # 不可核实 fail-closed；前缀
                            # 含 = 不再整段放行（变量词
                            # 与 = 分离 token 时不是赋值
                            # 值），echo/grep/ls 等参数位
                            # 不误报。
                            _head = re.match(
                                r"/?(?:[A-Za-z0-9_.-]+/)*"
                                r"([A-Za-z_][A-Za-z0-9_-]*)\b",
                                _rest)
                            _excluded = (
                                "echo", "printf", "grep",
                                "egrep", "fgrep", "rg",
                                "sed", "gsed", "awk", "gawk",
                                "mawk", "cat", "test",
                                "head", "tail", "less",
                                "more", "diff", "cmp",
                                "true", "false", "export",
                                "declare", "typeset",
                                "local", "readonly",
                                "unset", "for", "select",
                                "case", "return", "exit",
                                "cmake", "cmake3", "ls",
                                "dir", "vdir", "stat",
                                "file", "du", "df", "wc",
                                "sort", "uniq", "cut",
                                "tr", "join", "paste",
                                "comm", "cd", "pwd",
                                "pushd", "popd", "mkdir",
                                "rm", "cp", "mv", "install",
                                "ln", "touch", "chmod",
                                "chown", "tar", "gzip",
                                "gunzip", "zip", "unzip",
                                "curl", "wget", "git",
                                "make", "ninja", "ctest",
                                "python", "python3", "perl",
                                "ruby", "node", "php",
                                "jq", "yq", "[")
                            if (_head and _head.group(1)
                                    not in _excluded) or \
                                    (not _head and _rest[:1]
                                     in ("-",) or
                                     re.match(r"[0-9]+\s",
                                              _rest)):
                                _toks = _rest.split()
                                for _idx in range(
                                        1, len(_toks)):
                                    _tok = _toks[_idx].rstrip(
                                        ")};")
                                    if not _tok.startswith(
                                            "$") or \
                                            _tok in (
                                                "$CMAKE",
                                                "${CMAKE}") or \
                                            "=" in _tok:
                                        continue
                                    if _toks[_idx - 1] in (
                                            "-D", "-U",
                                            "--preset", "-S",
                                            "-B", "="):
                                        continue
                                    _prefix = " ".join(
                                        _toks[:_idx])
                                    if re.search(
                                            r"\bcmake3?\b|"
                                            r"(?:^|\s)(?:-S|-B|"
                                            r"--preset|-D)"
                                            r"(?:\s|=|$)",
                                            _prefix):
                                        continue
                                    _after = " ".join(
                                        _toks[_idx + 1:])
                                    if re.search(
                                            r"(?:^|\s)(?:-S|-B|"
                                            r"--preset)"
                                            r"(?:\s|=|\S|$)",
                                            _after):
                                        return True
                            # -c 内层同扫（R29 架构）：
                            # flock/su/sg/script 等 -c
                            # 内层变量命令名与 sh -c 同
                            # 口径，内层递归判定。
                            _inner_c = re.search(
                                r"\b(?:flock|su|runuser|sg|"
                                r"script|capsh|systemd-run)"
                                r"\b.*?(?:^|\s)-[A-Za-z]*c"
                                r"[A-Za-z]*\s+(.*)$",
                                _rest, re.S)
                            if _inner_c and _varcmd_in(
                                    _inner_c.group(1).strip(
                                        " \"'"),
                                    _depth + 1):
                                return True
                        return False
                    if _varcmd_in(_rec_head):
                        segs.append((seg, "varcmd"))
                        continue
                    m = re.search(
                        r"(?:\bcmake3?\b|\$\{?CMAKE\}?)(.*)$", rec)
                    if not m:
                        continue
                    args = m.group(1).strip()
                    if re.match(r"(--build|--install|--version|--help|-E\b"
                                r"|--open|-v\b)", args):
                        continue
                    if re.search(r"(^|\s)(-S|-B)(\s|=|\S)", args) \
                            or "--preset" in args \
                            or "cmake_args" in args \
                            or re.match(r"(\.\.|\.|\$|/|\w)", args):
                        segs.append((seg, False))
            return segs

        # strict 赋值全形态：-D 可带空格、可带 :TYPE，值须恰好 ON
        # （ON-foo/=2/空值都不是 ON）；转发形态值是 $KUN_STRICT_DEPS
        # 变量展开，只在脚本面合法。R8 语义等价形态（双席亲跑假过）：
        # 引号包裹的 -D（-D"KUN_STRICT_DEPS=OFF"）先做引号归一再
        # 匹配；-U 参数是 globbing_expr，通配能匹配变量名即报；
        # toolchain/project-include 可 FORCE 覆盖，只放行已知
        # mingw toolchain 字面路径，其余一律报。静态扫描终究是
        # 纵深，根治靠 KunDepContract 的 env/cache 对账（c39）。
        # token 边界与 shell 分词同口径（R24）：值/pattern
        # 止于未转义元字符 ;&|()<>（-U*>log / $(echo -U*) /
        # (cmake ...=ON)），转义空格是词内字符
        # （{-U\\ *,OTHER} 的单参数 -U * cmake 真清）。
        _tok = r"(?:\\.|[^\s;&|()<>])"
        strict_assign = re.compile(
            r"-D\s*KUN_STRICT_DEPS(?::[A-Za-z]+)?=(" + _tok + r"*)")
        unset_arg = re.compile(
            r"(?:^|[\s;&|()<>`])-U\s*(" + _tok + r"+)")
        cache_script = re.compile(r"(?:^|\s)-C\s*\S")
        toolchain_arg = re.compile(
            r"(?:-D\s*CMAKE_TOOLCHAIN_FILE(?::[A-Za-z]+)?=|--toolchain[=\s])"
            r"(" + _tok + r"+)")
        project_include = re.compile(
            r"-D\s*CMAKE_PROJECT_(?:TOP_LEVEL_)?INCLUDES?(?:_BEFORE)?"
            r"(?::[A-Za-z]+)?=")
        allowed_toolchains = {"cmake/mingw-w64-x86_64.cmake",
                              "./cmake/mingw-w64-x86_64.cmake"}
        forward_tok = re.compile(
            r"\$\{?STRICT_ARG\b|\$\{?strict_arg\b"
            r"|\$\{cmake_args\[@\]\}|\$\{?cmake_args\b.*KUN_STRICT_DEPS"
            r"|[@$]strictArgs\b|@cfgArgs\b")

        def scan_strict(text: str, label: str, workflow: bool) -> list[str]:
            probs = []
            if "KUN_ALLOW_UNVERIFIED" in text:
                probs.append(f"{label} contains unverified opt-out")
            if "KUN_ALLOW_CUSTOM_TOOLCHAIN" in text:
                probs.append(f"{label} contains custom-toolchain "
                             "opt-in (command-line only, never "
                             "committed)")
            # opt-out/opt-in 名被 brace/引号/ANSI-C 切开编码
            # 的非 configure 行（R24/R25）：
            # export KUN_ALLOW_{UNVERIFIED_DEPS,FOO}=ON /
            # export {K,FOO}UN_{A,FOO}LLOW_...=ON /
            # export KUN_ALLOW_"UNVERIFIED"_DEPS=ON /
            # export $'\113UN_ALLOW_UNVERIFIED_DEPS=ON'
            # 整文子串查不到，展开+词值归一后同查；展开
            # 触发不按标记子串（名字切碎整段不进展开面
            # 是 R24 残口）。ps1 无 brace expansion、
            # 引号语义不同，不走 shell 归一。
            if not label.endswith(".ps1"):
                _exp_lines, _unscannable = shell_expanded_lines(text)
                if _unscannable:
                    probs.append(
                        f"{label} brace expansion unscannable "
                        "(over expansion cap, fail-closed)")
                for _ln in _exp_lines:
                    for _name, _what in (
                            ("KUN_ALLOW_UNVERIFIED",
                             "unverified opt-out"),
                            ("KUN_ALLOW_CUSTOM_TOOLCHAIN",
                             "custom-toolchain opt-in")):
                        if _name in _ln and _name not in text:
                            probs.append(
                                f"{label} contains {_what} "
                                f"(brace/quote-split spelling): "
                                f"{_ln.strip()[:90]}")
            if not label.endswith(".ps1"):
                probs += variable_name_assignment_problems(
                    text, label)
                # strict env 赋值判定铺全部扫描文件面
                # （R27 可靠性）：workflow 与脚本同调，
                # 不只 env_override_problems 的
                # workflow 调用点。
                probs += strict_env_assignment_problems(
                    text, label)
            for seg, brace_unscannable in configure_segments(
                    text,
                    expand_brace=not label.endswith(".ps1")):
                if brace_unscannable == "varcmd":
                    probs.append(
                        f"{label} variable command name with "
                        f"configure-shaped args unscannable "
                        f"(fail-closed): {seg[:90]}")
                    continue
                if brace_unscannable:
                    probs.append(
                        f"{label} configure brace expansion "
                        f"unscannable (over expansion cap, "
                        f"fail-closed): {seg[:90]}")
                    continue
                if "esminiRoot" in seg:
                    continue  # 第三方 esmini 子项目，非本仓契约面
                # 词值归一：shell 引号/ANSI-C/转义不改变参数
                # 语义，扫描器也不许被挡住（-D"KUN_STRICT_DEPS
                # =OFF" / KUN_STRICT_DEPS=$'OFF' cmake /
                # -DKUN_ALLOW_"UNVERIFIED"_DEPS=ON 与裸写
                # 同效，R25 与 env 面同口径 shell_norm）。
                # ps1 引号/转义语义不同，只剥引号字符。
                norm = seg.replace('"', "").replace("'", "") \
                    if label.endswith(".ps1") else shell_norm(seg)
                # opt-out/opt-in 名被 brace/引号切开拼写
                # （-DKUN_ALLOW_{UNVERIFIED_DEPS,X}=ON）整文
                # 子串查不到，展开+归一后段内再查（R23/R25）。
                for _name in ("KUN_ALLOW_UNVERIFIED",
                              "KUN_ALLOW_CUSTOM_TOOLCHAIN"):
                    if _name in norm and _name not in text:
                        probs.append(
                            f"{label} configure carries {_name} "
                            f"(brace/quote-split spelling): "
                            f"{seg[:90]}")
                for pat in unset_arg.findall(norm):
                    # shell 转义 glob（-U KUN_\* 传给 cmake 的是
                    # 字面 KUN_*）：去转义后按 cmake glob 语义
                    # 判定（R8 可靠性 G1、R21 取反拼写对账）。
                    # R22 可靠性：转义是通用 \X -> X，不只
                    # \*/\?——-U\[^X]UN… / -U\KUN… /
                    # -U[^X]UN_STRICT_DEP\S 运行时 pattern
                    # 与明文同值，只解两字符整段逃逸。引号
                    # 已剥、无法区分单引号内字面反斜杠时按
                    # fail-safe 解（合法 -UOTHER_* 不受影响）。
                    # pattern 含 $/反引号（变量/命令替换展开
                    # 不可核实）与 ps1 面同口径 fail-closed：
                    # -U$pat 展开值可以是任意 glob。
                    # 单参数 "-U *"（转义空格拼写）cmake 按
                    # pattern * 真清：-U 后前导空白不入
                    # pattern，尾随空白入（实测不清），只
                    # lstrip 不 strip（R24）。
                    pat_unesc = re.sub(
                        r"\\(.)", r"\1", pat).lstrip(" \t")
                    if "$" in pat or "`" in pat \
                            or cmake_glob_clears_strict(pat_unesc):
                        probs.append(
                            f"{label} configure unsets strict "
                            f"(-U {pat}): {seg[:90]}")
                if cache_script.search(norm):
                    probs.append(f"{label} configure uses -C cache script "
                                 f"(can FORCE-override strict): {seg[:90]}")
                for tc in toolchain_arg.findall(norm):
                    if tc not in allowed_toolchains:
                        probs.append(
                            f"{label} configure uses non-allowlisted "
                            f"toolchain '{tc}' (can FORCE-override "
                            f"strict): {seg[:90]}")
                if project_include.search(norm):
                    probs.append(
                        f"{label} configure uses CMAKE_PROJECT_INCLUDE "
                        f"(can FORCE-override strict): {seg[:90]}")
                if workflow:
                    m_env = re.search(
                        r"(?:^|\s)(?:export\s+)?KUN_STRICT_DEPS=("
                        + _tok + r"+)",
                        norm)
                    if m_env and m_env.group(1).upper() != "ON":
                        probs.append(
                            f"{label} configure shell-overrides strict "
                            f"env to '{m_env.group(1)}': {seg[:90]}")
                assigns = [v.rstrip("`") for v in
                           strict_assign.findall(norm)]
                for val in assigns:
                    if val == "ON":
                        continue
                    if not workflow and val.startswith("$"):
                        continue
                    probs.append(f"{label} configure strict non-ON value "
                                 f"'{val}': {seg[:90]}")
                if workflow:
                    if "ON" not in assigns:
                        probs.append(f"{label} configure without strict: "
                                     f"{seg[:90]}")
                elif not forward_tok.search(norm) and not assigns:
                    probs.append(f"{label} configure without strict "
                                 f"forwarding: {seg[:90]}")
            return probs

        def env_override_problems(text: str, label: str) -> list[str]:
            """workflow env 层覆盖全形态：flow mapping、行尾注释、
            表达式、$GITHUB_ENV 写入——值不是字面 ON 一律报，
            不靠行尾锚正则（R7 双席亲跑三形态全假过）。"""
            probs = []
            # 续行零宽合并（R24）：KUN_STRICT_DEPS={ON,\\
            # <换行>OFF} 运行时末行 OFF，逐行扫查不到。
            body = "\n".join(
                ln for ln in logical_shell_lines(text)
                if not ln.strip().startswith("#"))
            # shell 行 brace 展开 + 词值归一（R23/R24/R25）：
            # printf '%s\\n' KUN_STRICT_DEPS={ON,OFF}、
            # 名字切开 KUN_STRICT_{DEPS,X}=OFF、名字切碎
            # {K,FOO}UN_{S,FOO}TRICT_{D,FOO}EPS=OFF、
            # 引号拼接 KUN_"STRICT"_DEPS=OFF、ANSI-C 编码
            # $'KUN_STRICT_DEPS\\x3dOFF' / $'\\113UN_...=OFF'、
            # 转义等号 KUN_STRICT_DEPS\\=OFF、值编码
            # KUN_STRICT_DEPS=$'OFF' 运行时都写 OFF，
            # 未展开/未归一文本查不到。展开触发不按标记
            # 子串（切碎名字整段不进展开面是 R24 残口），
            # 含 brace 行一律展开、全部行词值归一后同扫；
            # YAML flow mapping 含空白不展开、不误报，
            # 双引号内 \\x 不解码不误报；超上界只限
            # 可能相关行 fail-closed，无关大 brace
            # （echo {1..99999}）不误报。
            _exp_lines, _unscannable = shell_expanded_lines(body)
            if _unscannable:
                probs.append(
                    f"{label} strict env brace expansion "
                    "unscannable (over expansion cap, "
                    "fail-closed)")
            for _ln in _exp_lines:
                body += "\n" + _ln
            for m in re.finditer(r"KUN_STRICT_DEPS\s*:\s*([^\n#,}\s]+)",
                                 body):
                val = m.group(1).strip().strip("\"'").strip()
                if val != "ON":
                    probs.append(f"{label} env overrides strict to "
                                 f"'{val}' (only literal ON allowed)")
            for m in re.finditer(
                    r"(?<![-\w])KUN_STRICT_DEPS=([A-Za-z0-9_-]+)", body):
                if m.group(1).upper() != "ON":
                    probs.append(f"{label} shell-assigns strict env to "
                                 f"'{m.group(1)}' (only ON allowed)")
            # R8 可靠性 G1 残面：printf 格式化写入 $GITHUB_ENV、
            # 等号带空格、heredoc 分隔符形态——值非 ON 一律报。
            for m in re.finditer(
                    r"KUN_STRICT_DEPS\s*=\s*%s[^\n]*?\b(OFF|0|FALSE|NO)\b",
                    body):
                probs.append(f"{label} printf-writes strict env to "
                             f"'{m.group(1)}' (only ON allowed)")
            for m in re.finditer(
                    r"KUN_STRICT_DEPS\s+=\s*([A-Za-z0-9_-]+)", body):
                if m.group(1).upper() != "ON":
                    probs.append(f"{label} shell-assigns strict env to "
                                 f"'{m.group(1)}' (only ON allowed)")
            for m in re.finditer(
                    r"KUN_STRICT_DEPS<<-?\s*['\"]?(\w+)['\"]?\s*\n"
                    r"([^\n]*)", body):
                if m.group(2).strip().strip("\"'").upper() != "ON":
                    probs.append(f"{label} heredoc-writes strict env to "
                                 f"'{m.group(2).strip()}' "
                                 "(only ON allowed)")
            probs += variable_name_assignment_problems(
                text, label)
            # strict env 判定同铺 workflow 面（R28）：
            # for/mapfile/getopts 无等号赋值与管道写面
            # 只在 scan 面查时 env 面单独调用整段逃逸，
            # 判定入口按文件清单对账不按调用点对账。
            probs += strict_env_assignment_problems(
                text, label)
            # env 面 awk 构造（R38 双席）：awk
            # -v/体内赋值/ENVIRON 拼接只在 script
            # 面查时 env 面单独调用整段逃逸。
            if re.search(
                    r"\b(?:awk|gawk|mawk|nawk)\b",
                    body) and re.search(
                    r">>|>\s*\$|\|\s*tee",
                    body) and _text_printf_hit(
                    body, "strict", env_text=text):
                probs.append(
                    f"{label} awk-constructed strict "
                    "env assignment (fail-closed)")
            return list(dict.fromkeys(probs))

        def has_top_level_env_on(text: str) -> bool:
            lines = text.splitlines()
            for i, ln in enumerate(lines):
                if not ln.startswith("env:"):
                    continue
                rest = ln[4:].strip()
                if "KUN_STRICT_DEPS" in rest:
                    return bool(re.search(
                        r"KUN_STRICT_DEPS\s*:\s*[\"']?ON[\"']?\s*[,}]?\s*$",
                        rest))
                for sub in lines[i + 1:]:
                    if sub.strip() and not sub[0] in " \t":
                        break
                    if re.match(r"\s+KUN_STRICT_DEPS\s*:\s*"
                                r"[\"']?ON[\"']?\s*(#.*)?$", sub):
                        return True
            return False


        def preset_problems(text: str, label: str,
                            base_dir: Path | None = None,
                            _ancestors: frozenset = frozenset(),
                            _visited: set | None = None,
                            _depth: int = 0) -> list[str]:
            """CMakePresets.json 扫描（R8 可靠性 H1 + R10 双席 H1）：
            preset 的 toolchainFile 能在契约 include 前擦 env 意图 +
            FORCE 覆盖 cache。toolchainFile 只放行已知 mingw 字面
            路径；cacheVariables/environment 不许出现 strict/
            opt-out/opt-in/toolchain/project-include 键（strict
            单一来源是 workflow env + 命令行 -D，opt-in 只许命令行
            显式传、不许藏进 preset）。顶层 include 外部文件递归
            同口径扫描（R9 只扫两个文件名，include 进来的文件带
            KUN_ALLOW_CUSTOM_TOOLCHAIN + evil toolchain 双席亲跑
            rc=0 strict=OFF）；include 路径含宏/文件缺失/成环一律
            报——扫不到就 fail-closed，不许静默跳过。R11 资源上界：
            _ancestors 是当前 include 链（realpath 身份，符号链接环
            当场点名，不靠路径变长到 ENAMETOOLONG）；_visited 是
            全局已扫集，菱形 DAG 的共享子文件只扫一次——R10 的
            _seen 只是祖先集，深度 18 菱形亲跑 5.26s、每深一层
            翻倍，crafted committed preset 能把 gate 挂到超时。
            深度上限 256 防超长链递归爆栈，超限 fail-closed。
            R12 可靠性 H1：_visited 身份含解析上下文
            (realpath, 父目录 realpath)——同一文件经不同符号
            链接父目录到达时相对 include 解析到不同子文件，只按
            realpath 记已扫会让先到的干净路径吞掉后到的 evil
            路径（R11 新引入，R10 无 visited 反而能抓）。祖先集
            仍只按 realpath（同文件再入链即环，与上下文无关）。
            JSON 嵌套深度先扫文本上界 512 并迭代 walk，深层
            crafted preset 点名 fail-closed 不抛 RecursionError
            traceback（R12 架构 G2）。"""
            if _visited is None:
                _visited = set()
            if _depth > 256:
                return [f"{label} preset include depth exceeds 256 "
                        "(unscannable, fail-closed)"]
            probs = []
            # 文本层嵌套深度预扫（字符串内括号不计）：json.loads
            # 与递归 walk 在深度 ~1000 抛 RecursionError，gate
            # 须点名报错而不是 traceback 崩溃。
            _nest = _max_nest = 0
            _in_str = _esc = False
            for _ch in text:
                if _in_str:
                    if _esc:
                        _esc = False
                    elif _ch == "\\":
                        _esc = True
                    elif _ch == '"':
                        _in_str = False
                elif _ch == '"':
                    _in_str = True
                elif _ch in "[{":
                    _nest += 1
                    _max_nest = max(_max_nest, _nest)
                elif _ch in "]}":
                    _nest -= 1
            if _max_nest > 512:
                return [f"{label} preset JSON nesting depth "
                        f"{_max_nest} exceeds 512 (unscannable, "
                        "fail-closed)"]
            try:
                data = json.loads(text.lstrip("\ufeff"))
            except RecursionError:
                return [f"{label} preset JSON nesting too deep "
                        "(unscannable, fail-closed)"]
            except Exception as exc:  # noqa: BLE001
                return [f"{label} is not valid JSON: {exc}"]
            if not isinstance(data, dict):
                return [f"{label} preset root is not an object"]
            forbidden = {"KUN_STRICT_DEPS", "KUN_ALLOW_UNVERIFIED_DEPS",
                         "KUN_ALLOW_UNVERIFIED_FLOWCORO",
                         "KUN_ALLOW_CUSTOM_TOOLCHAIN",
                         "CMAKE_TOOLCHAIN_FILE", "CMAKE_PROJECT_INCLUDE",
                         "CMAKE_PROJECT_TOP_LEVEL_INCLUDES",
                         "CMAKE_PROJECT_INCLUDE_BEFORE"}
            # 迭代 walk（显式栈）：嵌套深度已由文本预扫上界，
            # 这里不再递归，双保险不爆栈。
            where = label
            _stack = [data]
            while _stack:
                node = _stack.pop()
                if isinstance(node, dict):
                    for k, v in node.items():
                        if k == "toolchainFile" and isinstance(v, str):
                            tc = v.replace("\\", "/") \
                                .replace("${sourceDir}/", "")
                            if tc not in allowed_toolchains:
                                probs.append(
                                    f"{label} {where} toolchainFile "
                                    f"'{v}' not allowlisted (can erase "
                                    "strict env intent)")
                        if k in ("cacheVariables", "environment") \
                                and isinstance(v, dict):
                            for key in v:
                                if key in forbidden:
                                    probs.append(
                                        f"{label} {where} {k} sets "
                                        f"{key} (strict single-source "
                                        "violation)")
                        _stack.append(v)
                elif isinstance(node, list):
                    _stack.extend(node)
            includes = data.get("include", [])
            if includes is not None and not isinstance(includes, list):
                probs.append(f"{label} include is not a list")
                includes = []
            for inc in includes or []:
                if not isinstance(inc, str) or "$" in inc:
                    probs.append(
                        f"{label} include {inc!r} cannot be scanned "
                        "(macro/non-string include path)")
                    continue
                inc_path = Path(inc)
                if not inc_path.is_absolute():
                    if base_dir is None:
                        probs.append(
                            f"{label} include '{inc}' has no base dir "
                            "to resolve against (unscannable)")
                        continue
                    inc_path = base_dir / inc_path
                # 读取落点绑父目录真实位置（R13 可靠性 H2）：
                # CMake 按文件系统解析 include 路径，词法
                # normpath 在 linkdir/../evil.json 形态与 CMake
                # 分叉（scanner 扫干净文件、CMake 加载
                # real/evil.json）。父目录 realpath 后拼末级
                # 文件名：父目录的符号链接与 .. 按文件系统
                # 解析，末级符号链接文件保留逻辑父目录
                # （R12 上下文语义同时成立）。
                inc_path = Path(os.path.realpath(inc_path.parent)) \
                    / inc_path.name
                # 身份绑 realpath：符号链接环（loop -> .）与
                # ./a/../a 别名都归一到同一文件，环当场点名；
                # 已扫文件（菱形共享子文件）跳过，不指数重扫。
                inc_id = os.path.realpath(inc_path)
                # visited 键含解析上下文：相对 include 按 inc_path
                # 所在目录解析，同一 realpath 经不同（符号链接）
                # 父目录到达时子 include 落点不同，须分别扫；
                # 父目录也取 realpath，./a/../a 别名仍归一。
                visit_key = (inc_id,
                             os.path.realpath(inc_path.parent))
                if inc_id in _ancestors:
                    probs.append(
                        f"{label} include cycle at '{inc}'")
                    continue
                if visit_key in _visited:
                    continue
                if not inc_path.is_file():
                    probs.append(
                        f"{label} include '{inc}' not found "
                        f"({inc_path}); unscannable preset include")
                    continue
                _visited.add(visit_key)
                try:
                    _inc_text = inc_path.read_text(
                        encoding="utf-8-sig")
                except UnicodeDecodeError:
                    # 非法 UTF-8 点名 fail-closed（R13 可靠性
                    # G1），不抛 traceback——与深层 JSON 同口径。
                    probs.append(
                        f"{label} include '{inc}' is not valid "
                        "UTF-8 (unscannable, fail-closed)")
                    continue
                except OSError as _exc:
                    probs.append(
                        f"{label} include '{inc}' unreadable "
                        f"({_exc}); unscannable preset include")
                    continue
                probs += preset_problems(
                    _inc_text,
                    f"{label}>{inc_path.name}", inc_path.parent,
                    _ancestors | {inc_id}, _visited, _depth + 1)
            return probs

        def ps1_strict_problems(text: str, label: str) -> list[str]:
            """ps1 strict 转发 canonical-form 白名单（R12 双席）。

            R11 查值口径仍漏普通 PowerShell 形态（双席亲跑）：
            cfgArgs 来源后整体重赋值无关数组、$cfgArgs += $x
            间接追加、分号同行清空、索引赋值 $strictArgs[0]=、
            $script:/${} 作用域与花括号变量、Set-Variable、
            if 块内清空、Trim 出现在 RHS 别处冒充 env 转发、
            -UKUN_STRICT_DEPS 元素、cfgArgs 塞 toolchain、
            ${env:...}=OFF、引号/通配 Remove-Item Env:、
            Set-Item Env:、Remove-Item Variable:。逐形态补
            正则打地鼠，改白名单：凡提及 strictArgs/cfgArgs/
            $env:KUN_STRICT_DEPS 的语句必须命中允许形态，其余
            一律报。允许形态只有：strictArgs 初始 @()（转发
            赋值前）、strictArgs 赋/追加字面 ON 或精确 env Trim
            转发元素、cfgArgs 赋 @(...)+$strictArgs 或带字面
            ON、cfgArgs += 字面元素/$strictArgs、cmake 行
            @strictArgs/@cfgArgs 使用、env 只读条件、
            $env:KUN_STRICT_DEPS 字面 ON 赋值。cfgArgs 来源后
            整体重赋值非来源形态即报（等价清空）。PowerShell
            大小写不敏感，全部 IGNORECASE。
            R14 双席：cfgArgs RHS 元素级白名单——元素只许
            字面字符串（双引号内插值须有字面前缀，整串
            "$x"/子表达式/裸变量/拼接构造一律报，toolchain
            藏进变量或 "--tool"+"chain" 拼接不再逃逸）；
            + 只许数组字面量与 $strictArgs 之间；cmake 使用
            行额外裸变量/splat 报（--preset $Preset 已知位置
            除外）；cfgArgs 捕获 $strictArgs 须在转发赋值
            之后（捕获空值再赋值等于没转发）。
            R15 双席：插值安全边界（-D$x=OFF/-C$x/--tool$x
            字面前缀不构成边界，插值只许在 = 值区或
            -S/-B/-G/-A/-T 连写值区）；反引号转义先归一
            （--tool`chain、$strict`Args、KUN_STRICT_`DEPS
            拼回原名再判定，`$ 字面美元不算插值）；转发
            整元素匹配（x-DKUN_STRICT_DEPS=ON 子串命中不算
            转发，变量名大小写须精确，引用只认引号外）。
            R16 架构：词法状态机认 here-string 与块注释
            （撇号不再脱同步跳过反引号归一，注释/here-string
            里的假转发不置来源）；cmake 裸 token 终止符只认
            空白/行尾（=ON, 与 =ON) 的后缀是参数本体）。
            R17 双席：词法全集对齐 PowerShell 真实语义——
            块注释不可嵌套（第一个 #> 即结束，内层 <# 出现
            即非 canonical，嵌套藏清空/OFF 不再整段剥掉）；
            智能引号是字符串定界符（代码位置出现即非
            canonical，异类 ASCII 字符串/注释内字面不误报）；
            运算符/词紧贴的 # 注释（=#/,#/+#/|#/]#/1#）
            撇号不再脱同步，紧贴 # 后同行带引号/反引号/
            strict 等提及一律 fail-closed（参数本体
            -DFOO=a#b 无提及形态不误报）。
            R18 可靠性：引号按类闭合（单引号类 ASCII +
            U+2018–U+201B、双引号类 ASCII + U+201C–
            U+201E，类内任意成员可闭合另一成员开启的
            字符串、双写转义同口径，智能成员作定界符
            开或闭一律非 canonical）；换行符全集 CR /
            LF / CRLF（行注释在 CR 处结束、here-string
            开头行尾/结尾行首、反引号续行同口径）。
            R19 可靠性：归一占位符不许藏判定字符——
            反引号/`u{} 转义的路径等标点按运行时值
            归一回字面（-C`/evil.cmake 与明文
            -C/evil.cmake 同结论），只有语法字符
            $/引号/#/反引号/空白仍占位；-C 元素起始
            任意后缀都算 cache 脚本（不要求 .cmake
            后缀），-U glob 按 fnmatch 判定是否能清
            KUN_STRICT_DEPS。
            R20 可靠性：here-string 内容扫描的 -U 同
            fnmatch 口径——R19 的 glob 判定只进了
            forbidden_search，here-string 提及扫描还停在
            -U 含 KUN 字面旧口径，here-string 元素
            -U* 整段零 problems 放行。forbidden 判定
            单源化（定义前移至 normalize_backticks
            之前），here-string 内容按运行时解码后
            直接复用同一判定函数，引号元素与
            here-string 元素同结论；-UOTHER_* 清不到
            strict 的 here-string 对照不误报。
            R21 双席：-U glob 按 cmake 语义判定不借
            fnmatch（取反 [^...]/[!...] 都认，-U[^X]UN…
            引号/here-string/分开元素全抓，-U[^K]UN…
            合法对照不误报，shell 面同单源判定）；
            here-string 占位保留元素邻接——内容按运行时
            值回填成引号元素而非空字面量，分开元素
            "-U","*" 任一半换 here-string 元素同结论，
            裸 -U 元素（下一元素不在同一表达式、或为
            splat/变量）fail-closed。
            R22 双席：判定输入不许被调用方改样——
            pattern 按运行时大小写原样判定（.upper()
            把 [^k]/[^a-z]/[!k] 小写取反类抬成清不到
            的大写类整段逃逸，[a-z]/kun_strict_deps
            反向误报；cmake 变量名大小写敏感）；裸
            -U 邻接 pattern 为 splat（cmake "-U"
            @strictArgs/@cfgArgs）fail-closed，邻接
            跳过集不许吃掉 splat 的 @ 把 pattern 洗成
            变量名（数组字面量 @("OTHER_VAR") 仍按
            元素判定，清无关变量不误报）。"""

            probs = []

            # forbidden 判定单源（R19/R20）：--toolchain /
            # -C 元素、-U glob、toolchain/project-include/
            # opt-out 提及的判定只此一份，cfgArgs/cmake
            # 使用行与 here-string 内容扫描共用——R19
            # glob 判定只落 forbidden_search 一处消费面、
            # here-string 扫描停在旧口径的残口由此根治。
            # -C 判定不要求路径字符集 + .cmake 后缀：
            # cmake -C 连写任意文件名（-Cevil /
            # -C:evil.cmake 同样 preload），元素起始
            # （引号/空白/括号/逗号/拼接符之后）的 -C
            # 一律算 cache 元素；-DCMAKE_C_COMPILER 以
            # -D 起始、-DFOO=-Cbar 值区 -C 前是 =，
            # 均不误伤。-U glob 按 cmake 语义判定能否清
            # KUN_STRICT_DEPS（-U* / -U?UN_STRICT_DEPS /
            # -U[K]UN_STRICT_DEPS / -U[^X]UN_STRICT_DEPS /
            # 分开元素 "-U","*" / 转义 glob 字符归一回
            # 字面后同口径，R21 不再借 fnmatch 语义）；
            # -UOTHER_* / -U[^K]UN… 等清不到 strict 的
            # glob 不误报。裸 -U 元素（pattern 不在同一
            # 表达式内、或 pattern 是 splat/变量/插值）
            # fail-closed：运行时下一元素即 pattern，
            # cfgArgs 只装 "-U" 后 cmake 行补 "*"、或
            # "-U" + $strictArgs 把转发元素当 pattern
            # 吞掉，都是同一邻接逃逸（R21 架构）。
            forbidden_elem = re.compile(
                r"CMAKE_TOOLCHAIN_FILE|CMAKE_PROJECT_(?:TOP_LEVEL_)?"
                r"INCLUDES?(?:_BEFORE)?|"
                r"KUN_ALLOW_(?:UNVERIFIED|CUSTOM)|"
                r"--toolchain\b|"
                r"(?:^|[\s\"'(,+;{])-C",
                re.IGNORECASE)

            def forbidden_search(s: str,
                                 _hs: bool = False) -> bool:
                if forbidden_elem.search(s):
                    return True
                # pattern token：字符类整组吞入（类内 , / )
                # 等分隔符是 pattern 本体，-U[K,]UN… 不许
                # 被逗号截断），其余到空白/引号/逗号/右
                # 括号为止。
                _tok = r"(?:\[[^\]]*\]|[^\s\"',)])*"
                for _m in re.finditer(
                        r"(?:^|[\s\"'(,+;{])-U\s*(" + _tok + r")",
                        s):
                    _pat = _m.group(1)
                    if not _pat:
                        # 分开元素邻接：跳过引号/逗号/拼接
                        # 符/数组括号看下一元素（@("-U") +
                        # @("*")、@("-U") + $strictArgs
                        # 同口径，pattern 是 splat/变量即
                        # 不可核实）。R22 架构：跳过集不许
                        # 含 @——cmake "-U" @strictArgs 的
                        # @ 被吃掉后 pattern 退化为变量名
                        # strictArgs 做 glob 判定恒不清，
                        # 运行时 -U 吞掉展开的第一个元素
                        # （-DKUN_STRICT_DEPS=ON）strict
                        # 永不设置。数组字面量 @(...) 是
                        # 元素容器照常剥开看元素；@ 后不
                        # 跟 ( 即 splat，pattern 不可核实
                        # fail-closed（@strictArgs/@cfgArgs
                        # 不因名字已知放行）。
                        _rest = s[_m.end():]
                        while True:
                            _rest = _rest.lstrip(" \t\"',)+")
                            if _rest.startswith("@("):
                                _rest = _rest[2:]
                                continue
                            if _rest.startswith("("):
                                _rest = _rest[1:]
                                continue
                            break
                        if _rest.startswith("@"):
                            return True  # splat 当 pattern
                        _m2 = re.match("(" + _tok + r"+)", _rest)
                        _pat = _m2.group(1) if _m2 else ""
                    if not _pat and _hs:
                        # here-string 内容孤立扫描时裸 -U
                        # 不下结论：邻接在回填成引号元素
                        # 后由 rhs/cmake 行判定（R21）。
                        continue
                    if not _pat or "$" in _pat \
                            or "@" in _pat \
                            or "\ue000" in _pat:
                        return True  # 裸 -U / pattern 不可核实
                    # R22 双席：pattern 原样判定不许 upper
                    # ——cmake 变量名大小写敏感，[^k]
                    # 取反排除小写 k、大写 K 照样匹配
                    # 真清，upper 后变 [^K] 恰好不清；
                    # [a-z]/kun_strict_deps 清不到 strict
                    # 也不许被 upper 误报。与 shell 面
                    # 同口径（shell 调用方本就不 upper）。
                    if cmake_glob_clears_strict(_pat):
                        return True
                return False

            def safe_unset_pat(pat: str) -> bool:
                # R22：清不到 strict 的 -U pattern 本身不是
                # strict 提及残留——-Ukun_strict_deps 的
                # pattern 是小写名，cmake 大小写敏感清不
                # 到 KUN_STRICT_DEPS，不许被大小写不敏感
                # 的提及/kun 残留判定误报（upper 误报的
                # 另一面）。pattern 含 $/@/占位（展开不可
                # 核实）或真能清 strict 时不豁免。
                return bool(pat) and "$" not in pat \
                    and "@" not in pat and "\ue000" not in pat \
                    and not cmake_glob_clears_strict(pat)

            def normalize_backticks(text: str) -> str:
                """反引号转义归一（R15 双席）：PowerShell 转义符
                是反引号，--tool`chain / $strict`Args /
                KUN_STRICT_`DEPS 运行时拼回原名，扫描前先拼回
                再判定。单引号内反引号是字面不处理；注释内
                不处理（引号状态不被注释里的撇号带偏）。转义
                后的字面标点（`$ `\" `# 等）换占位符，不再被
                当语法/插值/引号；双引号内 `n/`t 等控制转义
                同占位，`u{XXXX} 解码回真字符。行尾反引号
                续行保留给逻辑行拼接。
                R16 架构：词法形态全集——块注释 <#...#>
                整段剥成空白、here-string @'...'@ /
                @"..."@ 整段消费成空字面量，两者内容里的
                撇号不再让扫描器误入单引号状态、跳过其后
                代码的反引号归一（R15 亲跑逃逸：
                here-string/块注释含 it's 后塞
                --tool`chain / -DKUN_STRICT_`DEPS=OFF 全
                放行）；注释与 here-string 里的假转发赋值
                同样不置来源。here-string 内容含
                strict/cfg/KUN/toolchain 提及、或双引号
                here-string 含 $(...) 子表达式（可执行
                任意代码），一律报非 canonical；简单变量
                插值占位符保留 token 供下游判定——
                内容是字符串值而非代码，gate 不替它背书。
                未闭合的块注释/here-string、以及代码位置
                出现非法 here-string 开头（@' / @" 后同行
                还有非空白）fail-closed 报。
                R17 双席：块注释按 PowerShell 语义不可嵌套
                ——第一个 #> 即结束，内容再现 <# 直接报非
                canonical（R16 按可嵌套剥除，嵌套形态可把
                $strictArgs = @() 整段藏进扫描器眼中的
                注释）；智能引号 U+2018–U+201B/U+201C–
                U+201E 是 PowerShell 字符串定界符，代码位置
                出现报非 canonical 并按对应引号状态消费
                （异类 ASCII 字符串与注释内的智能引号是
                字面，不报）；行注释判定补全——# 紧贴
                运算符/词（=#/,#/+#/|#/]#/$x=1#）同样是
                注释起始，其后撇号不再脱同步，但紧贴 #
                与参数本体（-DFOO=a#b）词法上不可分，
                同行其后带引号/反引号/变量/strict/
                toolchain 等提及一律 fail-closed 报
                （canonical 注释在 # 前留空白），无提及
                的紧贴 # 按注释剥到行尾，-DFOO=a#b
                对照不误报。
                R18 可靠性：引号状态机按类闭合——单引号
                类 = ASCII ' + U+2018–U+201B、双引号类
                = ASCII " + U+201C–U+201E，类内任意成员
                可闭合另一成员开启的字符串（'x’ 运行时
                即闭合，R17 只认同族闭合可把反引号
                toolchain/OFF 整段藏进扫描器眼中的
                字符串），类内双写（''/’’/'’/"" 等）是
                转义引号同口径；智能成员作定界符（开或
                闭、含双写转义）一律报非 canonical，
                异类智能引号字面保留不误报。换行符全集
                CR / LF / CRLF（规格 §2.2.2）：行注释在
                CR 处结束（R17 只认 \n，CR 后反引号代码
                整段当注释放行），here-string 开头行尾/
                结尾行首、反引号续行统一认三形态；
                here-string 定界符同按引号类（智能成员
                开/闭一律报并按类消费，不靠未闭合兜底）。
                R19 可靠性：转义标点归一回运行时字面
                ——R18 前反引号/`u{} 转义的非字母数字
                一律换占位符，-C`/evil.cmake /
                -C`u{2f}evil.cmake 的路径分隔符被占掉，
                forbidden 的 -C 路径判定整段漏放（与
                明文 -C/evil.cmake 运行时同值、判定
                不同结论）。现只把语法字符（$ 引号 #
                反引号）与空白/控制字符留占位（它们
                恢复会改变语句/引号/注释/插值结构），
                其余 ASCII 标点（斜杠/点/反斜杠/冒号/等号等）
                恢复字面，判定对运行时值算。
                R20 可靠性：here-string 内容扫描的
                -U/-C/toolchain 判定复用单源
                forbidden_search（cmake glob 口径），
                不再停在 -U 含 KUN 字面的旧正则——
                here-string 元素 -U* 与引号元素
                "-U*" 同结论，-UOTHER_* 不误报。"""
                out, i, n = [], 0, len(text)
                in_single = in_double = False
                single_smart = double_smart = False
                _SQ = "'\u2018\u2019\u201a\u201b"
                _DQ = '"\u201c\u201d\u201e'
                # R19：转义后恢复字面的标点集（ASCII 标点
                # 除语法字符 $ " ' # ` 外全集）；空白/控制
                # 字符不在内，仍占位。
                _ESC_LITERAL = "!%&()*+,-./:;<=>?@[\\]^_{|}~"

                def _smart_delim() -> None:
                    probs.append(
                        f"{label} smart quote string "
                        "delimiter (non-canonical, "
                        "fail-closed)")

                while i < n:
                    ch = text[i]
                    if in_single:
                        if ch in _SQ:
                            if i + 1 < n and text[i + 1] in _SQ:
                                # 类内双写 = 转义引号，不闭合。
                                if not single_smart and (
                                        ch != "'"
                                        or text[i + 1] != "'"):
                                    _smart_delim()
                                out.append(ch)
                                out.append(text[i + 1])
                                i += 2
                                continue
                            if not single_smart and ch != "'":
                                _smart_delim()
                            in_single = single_smart = False
                            out.append("'")
                            i += 1
                            continue
                        out.append(ch)
                        i += 1
                        continue
                    if in_double:
                        if ch in _DQ:
                            if i + 1 < n and text[i + 1] in _DQ:
                                if not double_smart and (
                                        ch != '"'
                                        or text[i + 1] != '"'):
                                    _smart_delim()
                                out.append(ch)
                                out.append(text[i + 1])
                                i += 2
                                continue
                            if not double_smart and ch != '"':
                                _smart_delim()
                            in_double = double_smart = False
                            out.append('"')
                            i += 1
                            continue
                    elif text.startswith("<#", i):
                        # 块注释（R16/R17）：整段剥成空白（保留
                        # 换行）；PowerShell 块注释不可嵌套，
                        # 第一个 #> 即结束，内容再现 <# 报非
                        # canonical（嵌套藏清空/OFF 的运行时
                        # 代码在第一个 #> 后真执行，不许整段
                        # 剥掉）。未闭合 fail-closed。
                        j = text.find("#>", i + 2)
                        if j < 0:
                            probs.append(
                                f"{label} unterminated block "
                                "comment (unscannable, "
                                "fail-closed)")
                            j = n
                        else:
                            if "<#" in text[i + 2:j]:
                                probs.append(
                                    f"{label} nested block "
                                    "comment opener "
                                    "(non-canonical, "
                                    "fail-closed)")
                            j += 2
                        out.append("".join(
                            "\n" if c in "\r\n" else " "
                            for c in text[i:j]))
                        i = j
                        continue
                    elif ch == "@" and i + 1 < n \
                            and text[i + 1] in _SQ + _DQ:
                        # here-string（R16/R18）：开头 @' / @"
                        # 须是行尾（其后只许空白，行尾认
                        # CR/LF/CRLF），结尾定界符须在行首
                        # （行首同口径）。定界符按引号类：
                        # 智能成员开/闭一律报非 canonical，
                        # 类内任意成员可闭合。整段消费成空
                        # 字面量 + 等量换行，内容撇号不脱同步。
                        _open = text[i + 1]
                        quote = "'" if _open in _SQ else '"'
                        if _open != quote:
                            _smart_delim()
                        _eol_m = re.search(r"[\r\n]", text[i:])
                        eol = i + _eol_m.start() if _eol_m else n
                        if text[i + 2:eol].strip():
                            probs.append(
                                f"{label} malformed here-string "
                                "opener (unscannable, "
                                "fail-closed)")
                            out.append(ch)
                            i += 1
                            continue
                        _cls = _SQ if quote == "'" else _DQ
                        _close_m = re.search(
                            r"(?:\r\n|\r|\n)([" +
                            re.escape(_cls) + r"])@",
                            text[eol:])
                        if _close_m is None:
                            probs.append(
                                f"{label} unterminated "
                                "here-string (unscannable, "
                                "fail-closed)")
                            content, j = text[eol:n], n
                        else:
                            if _close_m.group(1) != quote:
                                _smart_delim()
                            content = text[
                                eol:eol + _close_m.start()]
                            j = eol + _close_m.end()
                        # 内容扫描按去反引号后的运行时文本
                        # （--tool`chain 拼回原名）；双引号
                        # here-string 的子表达式 $(...) 可
                        # 执行任意代码，一律报。简单变量插值
                        # （demo.ps1 throw 里的 $winlibs）合法：
                        # 占位符保留插值 token，下游元素/
                        # 提及判定照常看见它（整串插值元素
                        # 仍被 cfg_element_ok 拒）。
                        _hs = content
                        if quote == '"':
                            # R19：双引号 here-string 内容先按
                            # 运行时解码 `u{XXXX}（-C`u{2f}
                            # evil.cmake 的分隔符不许被
                            # 转义藏掉），语法字符仍占位。
                            def _hs_dec(_m):
                                try:
                                    _d = chr(int(_m.group(1), 16))
                                except (ValueError,
                                        OverflowError):
                                    return "\ue000"
                                return _d if _d.isalnum() or \
                                    _d in _ESC_LITERAL \
                                    else "\ue000"
                            _hs = re.sub(
                                r"`u\{([0-9a-fA-F]+)\}",
                                _hs_dec, _hs)
                        # R20：-U glob / -C / toolchain 等
                        # forbidden 判定复用单源
                        # forbidden_search（与引号元素同
                        # 口径），不再各写一份正则——
                        # here-string -U* 与引号 "-U*"
                        # 运行时同值、判定同结论。
                        _hs_runtime = _hs.replace("`", "")
                        # R22：内容整段是清不到 strict 的
                        # -U pattern（-Ukun_strict_deps）或
                        # 分开元素的 pattern 本体
                        # （kun_strict_deps/kun_strict_*，
                        # glob 判定不清 strict）时，KUN 提及
                        # 不算残留；strictArgs/cfgArgs/
                        # Env:KUN 提及照报，能清 strict 的
                        # pattern 由 forbidden_search 照抓。
                        _hs_trim = _hs_runtime.strip()
                        _hs_m = re.fullmatch(
                            r"-U\s*(\S+)", _hs_trim)
                        _hs_safe = bool(
                            (_hs_m and safe_unset_pat(
                                _hs_m.group(1)))
                            or (re.fullmatch(
                                r"[A-Za-z0-9_*?\[\]^!,-]+",
                                _hs_trim)
                                and safe_unset_pat(_hs_trim)))
                        _hs_mention = (
                            r"strictArgs|cfgArgs|Env:KUN"
                            if _hs_safe else
                            r"strictArgs|cfgArgs|"
                            r"KUN_STRICT_|Env:KUN")
                        if re.search(
                                _hs_mention,
                                _hs_runtime,
                                re.IGNORECASE | re.MULTILINE) or \
                                forbidden_search(_hs_runtime, _hs=True) or (
                                quote == '"' and "$(" in content):
                            probs.append(
                                f"{label} here-string carries "
                                "strict/toolchain mention or "
                                "subexpression (non-canonical)")
                        # R21 架构：占位保留元素邻接——内容按
                        # 运行时值回填成引号元素，不再整段
                        # 消费成空字面量。R20 判定单源化只
                        # 统一了函数、没统一输入切分：分开
                        # 元素 "-U","*" 任一半换 here-string
                        # 元素，内容孤立扫描 + 语句面空字面
                        # 量三处丢邻接，整段零 problems。
                        # 回填后 rhs/cmake 行的 forbidden
                        # 判定看到的元素序列与引号元素同形。
                        # 运行时值口径：首个换行不入值、内部
                        # 换行压空白；双引号 here-string 的
                        # 反引号转义按运行时解（`$ 等语法
                        # 字符占位、简单插值 token 保留供
                        # 下游元素判定）；单引号 here-string
                        # 全字面（$ / 反引号占位，不许冒充
                        # 插值/续行）。引号本体占位，不许
                        # 撑破回填的元素边界。
                        _rt = _hs
                        _rt = re.sub(r"^\r\n|^\r|^\n", "",
                                     _rt)
                        if quote == '"':
                            _rt = re.sub(
                                r"`(.)",
                                lambda _m: _m.group(1)
                                if _m.group(1).isalnum()
                                or _m.group(1) in _ESC_LITERAL
                                else "\ue000",
                                _rt, flags=re.DOTALL)
                        else:
                            _rt = _rt.replace("$", "\ue000") \
                                .replace("`", "\ue000")
                        _rt = _rt.replace('"', "\ue000")
                        _rt = re.sub(r"\r\n|\r|\n", " ", _rt)
                        out.append('"' + _rt.strip() + '"')
                        out.append("\n" * (len(re.findall(
                            r"\r\n|\r|\n", content)) + 1))
                        i = j
                        continue
                    elif ch == "'":
                        in_single = True
                        single_smart = False
                        out.append(ch)
                        i += 1
                        continue
                    elif ch == '"':
                        in_double = True
                        double_smart = False
                        out.append(ch)
                        i += 1
                        continue
                    elif ch in "\u2018\u2019\u201a\u201b":
                        # 智能单引号（R17/R18）：PowerShell
                        # 字符串定界符，代码位置出现报非
                        # canonical，按单引号类状态消费
                        # （类内 ASCII 撇号同样闭合）。
                        _smart_delim()
                        in_single = single_smart = True
                        out.append("'")
                        i += 1
                        continue
                    elif ch in "\u201c\u201d\u201e":
                        # 智能双引号（R17/R18）：同上，按
                        # 双引号类可扩展字符串状态消费。
                        _smart_delim()
                        in_double = double_smart = True
                        out.append('"')
                        i += 1
                        continue
                    elif ch == "#":
                        # 行注释（R17 补全前置集）：# 前是空白/
                        # 语句分隔/管道重定向运算符即注释起始；
                        # 紧贴运算符或词（=#/,#/+#/]#/$x=1#）
                        # 同样按注释剥到行尾、撇号不脱同步，
                        # 但与参数本体（-DFOO=a#b）不可分——
                        # 同行其后带引号/反引号/变量/strict/
                        # toolchain 等提及一律 fail-closed，
                        # 无提及形态（-DFOO=a#b、,# done）
                        # 不误报。注释原样保留，不进引号状态。
                        # 行尾认 CR/LF/CRLF 全集（R18）：注释
                        # 在 CR 处结束，其后代码照常扫描。
                        _j = [p for p in (text.find("\n", i),
                                          text.find("\r", i))
                              if p >= 0]
                        j = min(_j) if _j else n
                        if i > 0 and text[i - 1] not in \
                                " \t\r\n;{}()|&<>\ufeff" and \
                                re.search(
                                    r"['\"\u2018-\u201e`$]|"
                                    r"strict|cfg|kun|tool|chain|"
                                    r"cmake|env:|remove|variable|"
                                    r"(?<![\w-])-[cu](?![\w])",
                                    text[i + 1:j],
                                    re.IGNORECASE):
                            probs.append(
                                f"{label} tight '#' comment "
                                "with quote/mention "
                                "(non-canonical, "
                                "fail-closed)")
                        out.append(text[i:j])
                        i = j
                        continue
                    if ch == "`" and i + 1 < n:
                        nxt = text[i + 1]
                        if nxt in "\r\n":
                            # 续行认 CR/LF/CRLF 全集（R18）。
                            out.append("`\n")  # 续行，逻辑行拼接
                            i += 3 if (nxt == "\r"
                                       and i + 2 < n
                                       and text[i + 2] == "\n") \
                                else 2
                            continue
                        if in_double and nxt == "u" \
                                and i + 2 < n and text[i + 2] == "{":
                            j = text.find("}", i + 3)
                            if j > 0:
                                try:
                                    dec = chr(int(text[i + 3:j], 16))
                                except (ValueError, OverflowError):
                                    dec = "\ue000"
                                out.append(dec if dec.isalnum()
                                           or dec in _ESC_LITERAL
                                           else "\ue000")
                                i = j + 1
                                continue
                        if in_double and nxt in "ntr0abefv":
                            out.append("\ue000")
                        elif nxt.isalnum() \
                                or nxt in _ESC_LITERAL:
                            out.append(nxt)
                        else:
                            out.append("\ue000")
                        i += 2
                        continue
                    out.append(ch)
                    i += 1
                return "".join(out)

            text = normalize_backticks(text)
            # 逻辑行：反引号续行 + 括号未闭合续行（cfgArgs 多行
            # @(...) + $strictArgs 形态）。
            logical, buf, depth = [], "", 0
            for raw in text.splitlines():
                ln = raw.strip()
                if not buf and (not ln or ln.startswith("#")):
                    continue
                cont = ln.endswith("`")
                if cont:
                    ln = ln[:-1].rstrip()
                buf = f"{buf} {ln}" if buf else ln
                depth += ln.count("(") - ln.count(")")
                if cont or depth > 0:
                    continue
                logical.append(buf)
                buf, depth = "", 0
            if buf:
                logical.append(buf)

            def split_stmts(ln: str) -> list[str]:
                """按 ; { } 切语句（引号内不切）：分号同行清空、
                if 块内清空与独立行同口径判定。"""
                out, cur, quote, pdepth = [], "", "", 0
                for ch in ln:
                    if quote:
                        cur += ch
                        if ch == quote:
                            quote = ""
                    elif ch in "\"'":
                        quote = ch
                        cur += ch
                    elif ch == "(":
                        pdepth += 1
                        cur += ch
                    elif ch == ")":
                        pdepth = max(0, pdepth - 1)
                        cur += ch
                    elif ch in ";{}" and pdepth == 0:
                        if cur.strip():
                            out.append(cur.strip())
                        cur = ""
                    else:
                        cur += ch
                if cur.strip():
                    out.append(cur.strip())
                return out

            # 精确转发元素：-DKUN_STRICT_DEPS=ON（可带 :TYPE）或
            # -DKUN_STRICT_DEPS=$($env:KUN_STRICT_DEPS.Trim())，
            # Trim 必须就是该值本身，RHS 别处有 Trim 不算
            # （R12 可靠性 G3：$x="OFF" + 别处 Trim 曾放行）。
            # 整元素匹配（R15 双席）：转发元素须整串恰为
            # -DKUN_STRICT_DEPS=ON / env Trim 形态，
            # x-DKUN_STRICT_DEPS=ON、-DFOO=bar-DKUN...=ON、
            # =ON;OFF、Trim 后缀子串命中都不算转发（运行时
            # 根本不是 -D 赋值）。CMake 变量名大小写敏感，
            # -dkun_strict_deps=on 是另一个变量，不算转发；
            # ON 值大小写不敏感（CMake 常量口径）。
            kun_elem = re.compile(
                r"-DKUN_STRICT_DEPS(?::[A-Za-z]+)?="
                r"(?:(?i:ON)|\$\(\s*\$env:KUN_STRICT_DEPS"
                r"\s*\.\s*Trim\s*\(\s*\)\s*\))")
            # 通配清除（Env:KUN_*）不含完整变量名，也须进白名单
            # 判定；Variable: 驱动器形态同理。
            # 构造名（R13 架构 G2）：'strict'+'Args'、
            # 'KUN_STRICT_'+'DEPS' 拼接不含完整提及串，同样
            # 进白名单判定（命中不了允许形态即报）。
            mention = re.compile(
                r"(?<!\ue000)strictArgs|(?<!\ue000)cfgArgs|"
                r"KUN_STRICT_DEPS|Env:KUN|"
                r"Variable:(?:strictArgs|cfgArgs)|"
                r"['\"]strict['\"]\s*\+|\+\s*['\"]Args['\"]|"
                r"['\"]cfg['\"]\s*\+|"
                r"KUN_STRICT_['\"]\s*\+|\+\s*['\"]DEPS['\"]",
                re.IGNORECASE)
            def strip_comment(stmt: str) -> str:
                # 行尾注释（引号外 #）不进判定（R13 架构 G3：
                # 注释提及 strictArgs 曾误报）；引号内 # 保留。
                quote = ""
                for i, ch in enumerate(stmt):
                    if quote:
                        if ch == quote:
                            quote = ""
                    elif ch in "\"'":
                        quote = ch
                    elif ch == "#" and (i == 0
                                        or stmt[i - 1] in " \t"):
                        return stmt[:i].rstrip()
                return stmt

            def strip_literals(text: str) -> str:
                """引号字面量整段换空格（R15）：引用只认引号外，
                单引号元素 '-DFOO=$strictArgs' 里的 $strictArgs
                是字面文本、不是转发来源。"""
                out, i, n = [], 0, len(text)
                while i < n:
                    ch = text[i]
                    if ch in "\"'":
                        j = i + 1
                        while j < n:
                            if text[j] == ch:
                                if ch == "'" and j + 1 < n \
                                        and text[j + 1] == "'":
                                    j += 2
                                    continue
                                break
                            j += 1
                        out.append(" ")
                        i = j + 1 if j < n else n
                    else:
                        out.append(ch)
                        i += 1
                return "".join(out)

            def kun_scan(text: str) -> tuple[int, bool]:
                """转发整元素扫描（R15 双席）：返回 (转发元素数,
                是否有非转发形态的 KUN_STRICT_DEPS 提及)。
                引号元素整串 fullmatch 才算转发；引号外只认
                整 token（-DKUN_STRICT_DEPS=ON 或 -D 分开
                token 形态），子串命中不算。ON+OFF 混排、
                前缀垃圾、=ON;OFF、Trim 后缀、大小写变体
                全在此列。"""
                ok, bad, residual, i, n = 0, False, [], 0, len(text)
                prev_inner = ""
                while i < n:
                    ch = text[i]
                    if ch in "\"'":
                        j = i + 1
                        while j < n:
                            if text[j] == ch:
                                if ch == "'" and j + 1 < n \
                                        and text[j + 1] == "'":
                                    j += 2
                                    continue
                                break
                            j += 1
                        inner = text[i + 1:j]
                        if kun_elem.fullmatch(inner):
                            ok += 1
                        elif "kun_strict_deps" in inner.lower():
                            # R22：整元素是清不到 strict 的
                            # -U pattern（-Ukun_strict_deps）
                            # 或分开元素 pattern 本体（前一
                            # 元素/裸 token 是 -U）不算残留；
                            # -Dkun_strict_deps=ON 等非 -U
                            # 提及照报。
                            _im = re.fullmatch(
                                r"-U\s*(\S+)", inner.strip())
                            _bare_u = bool(re.search(
                                r"(?:^|[\s(\[,+])-U\s*$",
                                "".join(residual)))
                            if not ((_im and safe_unset_pat(
                                        _im[1]))
                                    or ((prev_inner == "-U"
                                         or _bare_u)
                                        and re.fullmatch(
                                            r"[A-Za-z0-9_*?"
                                            r"\[\]^!,-]+",
                                            inner.strip())
                                        and safe_unset_pat(
                                            inner.strip()))):
                                bad = True
                        prev_inner = inner.strip()
                        # 引号 "-U" 元素在残留面留标记，供
                        # 其后裸 pattern token 邻接判定。
                        residual.append(
                            " \x01-U\x01 "
                            if inner.strip() == "-U" else " ")
                        i = j + 1 if j < n else n
                    else:
                        residual.append(ch)
                        i += 1
                rest = "".join(residual)
                # 引号外整 token 转发（cmake 行裸 -D 形态）：
                # 前须是行首/空白/括号/逗号，后须是空白/行尾
                # （R16 架构：cmake 行上 , / ) / ] 是参数本体
                # 不是终止符，-DKUN_STRICT_DEPS=ON, 的 cache
                # 值是 "ON,"、if() 为假，此前按数组上下文
                # 终止符放行；数组里裸元素本就过不了元素
                # 白名单，收紧不误伤 canonical 形态）。
                # =ON;OFF 与 x-DKUN... 不在此列。
                tok = re.compile(
                    r"(?<![^\s(\[,+])-D\s*KUN_STRICT_DEPS"
                    r"(?::[A-Za-z]+)?=(?:(?i:ON)|"
                    r"\$\(\s*\$env:KUN_STRICT_DEPS\s*\.\s*"
                    r"Trim\s*\(\s*\)\s*\))"
                    r"(?=$|\s)")
                rest, cnt = tok.subn(" ", rest)
                ok += cnt
                # R22：裸 -U pattern token（-Ukun_strict_deps
                # / -U kun_strict_deps / 引号 "-U" 后裸
                # pattern）清不到 strict 时不算残留。
                def _sub_safe_unset(_m):
                    return " " if safe_unset_pat(
                        _m.group(1)) else _m.group(0)
                rest = re.sub(
                    r"(?:(?<![^\s(\[,+])-U\s*|\x01-U\x01\s+)"
                    r"([^\s]+)", _sub_safe_unset, rest)
                if "kun_strict_deps" in rest.lower():
                    bad = True
                return ok, bad

            def kun_residue(text: str) -> bool:
                return kun_scan(text)[1]

            def split_top(expr: str, sep: str) -> list[str]:
                """引号/括号外按 sep 切分（元素/操作数边界）。"""
                out, cur, quote, depth = [], "", "", 0
                for ch in expr:
                    if quote:
                        cur += ch
                        if ch == quote:
                            quote = ""
                    elif ch in "\"'":
                        quote = ch
                        cur += ch
                    elif ch in "([{":
                        depth += 1
                        cur += ch
                    elif ch in ")]}":
                        depth = max(0, depth - 1)
                        cur += ch
                    elif ch == sep and depth == 0:
                        out.append(cur)
                        cur = ""
                    else:
                        cur += ch
                out.append(cur)
                return out

            def cfg_element_ok(el: str) -> bool:
                """cfgArgs 元素只许字面字符串（R14 双席 G1）。

                裸变量/子表达式/整串插值 "$x" 的值可整段变成
                --toolchain/-C/OFF 元素，gate 无从核实，一律报。
                插值安全边界（R15 双席）：字面前缀不构成边界
                ——"-D$x=OFF"/"-C$x"/"--tool$x"/"-$x" 的插值
                在 flag 名区，值可拼出完整危险元素。插值只许
                在 = 之后的值区（"-DFOO=$bar"、
                "--install-prefix=$p"）或 -S/-B/-G/-A/-T 连写
                值区（"-S$src"）；非 flag 元素（路径/位置参数）
                插值不改变元素身份，但纯空白前缀后插值等同
                整串插值，同样报。子表达式只许 kun env Trim
                精确形态。"""
                el = el.strip()
                if len(el) >= 2 and el[0] == "'" and el[-1] == "'":
                    return "'" not in el[1:-1].replace("''", "")
                if len(el) < 2 or el[0] != '"' or el[-1] != '"':
                    return False
                inner = el[1:-1]
                if '"' in inner:
                    return False
                if inner.startswith("$"):
                    return False
                # 逐个插值核实：$var/${var} 简单变量（strictArgs/
                # cfgArgs/args 本体插值不算字面元素）；$(...)
                # 只许 env Trim 转发精确形态。
                i = 0
                while i < len(inner):
                    if inner[i] != "$":
                        i += 1
                        continue
                    # 插值安全边界（R15）：flag 元素插值须在
                    # = 值区或 -S/-B/-G/-A/-T 连写值区；
                    # 非 flag 元素纯空白前缀后插值等同整串。
                    prefix = inner[:i]
                    if inner.startswith("-"):
                        if "=" not in prefix and not re.match(
                                r"-[SBGAT]", inner):
                            return False
                    elif not prefix.strip():
                        return False
                    rest = inner[i:]
                    msub = re.match(
                        r"\$\(\s*\$env:KUN_STRICT_DEPS\s*\.\s*"
                        r"Trim\s*\(\s*\)\s*\)", rest,
                        re.IGNORECASE)
                    if msub:
                        i += msub.end()
                        continue
                    mvar = re.match(
                        r"\$(?:\{([A-Za-z_]\w*(?::[A-Za-z_]\w*)?)\}"
                        r"|([A-Za-z_]\w*(?::[A-Za-z_]\w*)?))", rest)
                    if not mvar:
                        return False
                    name = (mvar.group(1) or mvar.group(2)).lower()
                    if name in ("strictargs", "cfgargs", "args"):
                        return False
                    i += mvar.end()
                return True

            def cfg_operand_ok(operand: str, single: bool) -> bool:
                """cfgArgs RHS 操作数：数组字面量（元素全字面）、
                $strictArgs 本体；单操作数时另许单个字面元素
                （+= "-DFOO=$bar"）。拼接 "a"+"b" 的操作数是
                裸字面元素出现在多操作数表达式里，不在此列。"""
                operand = operand.strip()
                if re.fullmatch(r"\$strictArgs", operand,
                                re.IGNORECASE):
                    return True
                marr = re.fullmatch(r"@\((.*)\)", operand,
                                    re.DOTALL)
                if marr:
                    inner = marr.group(1).strip()
                    if not inner:
                        return True
                    elems = split_top(inner, ",")
                    if elems and not elems[-1].strip():
                        elems.pop()  # 尾逗号
                    return bool(elems) and all(
                        cfg_element_ok(e) for e in elems)
                return single and cfg_element_ok(operand)

            def cfg_rhs_ok(rhs: str) -> bool:
                operands = split_top(rhs, "+")
                return all(cfg_operand_ok(o, len(operands) == 1)
                           for o in operands)

            def cmake_use_ok(s: str) -> bool:
                """cmake 使用行 token 白名单（R14 可靠性）：
                @strictArgs/@cfgArgs、--preset <字面|$Preset>、
                字面 flag/引号元素/裸字面位置参数；额外裸变量/
                splat/子表达式/拼接一律报（$x 里可藏 toolchain
                元素，gate 无从核实）。"""
                toks, cur, quote, depth = [], "", "", 0
                for ch in s:
                    if quote:
                        cur += ch
                        if ch == quote:
                            quote = ""
                    elif ch in "\"'":
                        quote = ch
                        cur += ch
                    elif ch in "([{":
                        depth += 1
                        cur += ch
                    elif ch in ")]}":
                        depth = max(0, depth - 1)
                        cur += ch
                    elif ch.isspace() and depth == 0:
                        if cur:
                            toks.append(cur)
                            cur = ""
                    else:
                        cur += ch
                if cur:
                    toks.append(cur)
                if toks and toks[0] == "&":
                    toks = toks[1:]
                if not toks or toks[0].lower() != "cmake":
                    return False
                i = 1
                while i < len(toks):
                    tok = toks[i]
                    if re.fullmatch(r"@(?:strictArgs|cfgArgs)", tok,
                                    re.IGNORECASE):
                        i += 1
                    elif tok.lower() == "--preset":
                        if i + 1 >= len(toks):
                            return False
                        val = toks[i + 1]
                        if not (re.fullmatch(r"\$Preset", val,
                                             re.IGNORECASE)
                                or cfg_element_ok(val)
                                or re.fullmatch(r"[\w][\w.-]*", val)):
                            return False
                        i += 2
                    elif re.fullmatch(
                            r"--preset=(?:\$Preset|[\w][\w.-]*)",
                            tok, re.IGNORECASE):
                        i += 1
                    elif tok[:1] in "\"'":
                        if not cfg_element_ok(tok):
                            return False
                        i += 1
                    elif '"' not in tok and "'" not in tok and \
                            re.fullmatch(
                                r"-{1,2}[A-Za-z][\w.-]*"
                                r"(?:=[^\s$+]*)?", tok):
                        i += 1
                    elif re.fullmatch(r"[\w][\w./\\:-]*", tok):
                        i += 1
                    else:
                        return False
                return True

            strict_src = False
            cfg_src = False
            for ln in logical:
                for stmt in split_stmts(ln):
                    if not mention.search(stmt):
                        continue
                    s = strip_comment(stmt.strip())
                    if not s or not mention.search(s):
                        continue
                    # 纯日志提及不误报（R13 可靠性 G2）：
                    # Write-Host "strictArgs ready" 无赋值无
                    # 子表达式，只是字符串。
                    if re.fullmatch(
                            r"Write-(?:Host|Output|Verbose|Debug|"
                            r"Information)\s+(?:-Object\s+)?"
                            r"[\"'][^\"'$]*[\"']", s,
                            re.IGNORECASE):
                        continue
                    # env 只读条件：if ($env:KUN_STRICT_DEPS -and
                    # $env:KUN_STRICT_DEPS.Trim()) —— 无赋值。
                    if re.fullmatch(
                            r"if\s*\(\s*\$env:KUN_STRICT_DEPS\s*"
                            r"(?:-and\s*\$env:KUN_STRICT_DEPS\s*\.\s*"
                            r"Trim\s*\(\s*\))?\s*\)", s,
                            re.IGNORECASE):
                        continue
                    # $env:KUN_STRICT_DEPS 只许字面 ON 赋值
                    # （${env:...} 花括号形态同口径）。
                    if re.fullmatch(
                            r"\$\{?env:KUN_STRICT_DEPS\}?\s*=\s*"
                            r"[\"']?ON[\"']?", s, re.IGNORECASE):
                        continue
                    m = re.fullmatch(
                        r"\$(strictArgs|cfgArgs)\s*(\+?=)\s*(.+)",
                        s, re.IGNORECASE)
                    if m:
                        var, op, rhs = (m.group(1).lower(), m.group(2),
                                        m.group(3).strip())
                        if forbidden_search(rhs):
                            probs.append(
                                f"{label} ${var} assignment carries "
                                f"toolchain/project-include/-U/opt-out "
                                f"element: {s[:80]}")
                            continue
                        kun_ok = kun_scan(rhs)[0]
                        kun_bad = kun_residue(rhs)
                        if var == "strictargs":
                            if op == "=" and not strict_src and \
                                    re.fullmatch(r"@\(\s*\)", rhs):
                                continue  # 初始空数组
                            # 只许单个转发元素：@("...") 或 "..."。
                            if re.fullmatch(
                                    r"@\(\s*[\"'][^\"']*[\"']\s*\)|"
                                    r"[\"'][^\"']*[\"']", rhs) and \
                                    kun_ok == 1 and not kun_bad:
                                strict_src = True
                                continue
                            probs.append(
                                f"{label} $strictArgs assignment is "
                                f"not a literal-ON/env-Trim forward: "
                                f"{s[:80]}")
                            continue
                        # cfgArgs：来源形态 = 含 $strictArgs 拼接/
                        # 追加，或带精确转发元素；其余字面追加
                        # （编译器/esmini）合法，但间接 $变量追加、
                        # 来源后整体重赋值非来源形态一律报。
                        has_strict_ref = bool(re.search(
                            r"\$strictArgs\b",
                            strip_literals(rhs), re.IGNORECASE))
                        is_src = has_strict_ref or kun_ok >= 1
                        if kun_bad:
                            probs.append(
                                f"{label} $cfgArgs strict value is "
                                f"not literal-ON/env-Trim: {s[:80]}")
                            continue
                        if has_strict_ref and not strict_src:
                            # 捕获顺序（R14 架构 G2）：cfgArgs 在
                            # 转发赋值前捕获 $strictArgs（初始
                            # @() 或未赋值），运行时捕获的是
                            # 空值，之后再赋值 strict 也进不了
                            # cfgArgs；来源不成立，不置 cfg_src。
                            probs.append(
                                f"{label} $cfgArgs captures "
                                "$strictArgs before its forwarding "
                                f"assignment: {s[:80]}")
                            continue
                        if not cfg_rhs_ok(rhs):
                            probs.append(
                                f"{label} $cfgArgs element is not "
                                "a literal string / $strictArgs "
                                f"(indirect or constructed): "
                                f"{s[:80]}")
                            continue
                        if op == "=" and cfg_src and not is_src:
                            probs.append(
                                f"{label} $cfgArgs reassigned after "
                                f"strict forwarding source (forward "
                                f"killed): {s[:80]}")
                            continue
                        if is_src:
                            cfg_src = True
                        continue
                    # 使用形态：cmake ... @strictArgs / @cfgArgs，
                    # 且语句内无赋值/清除动词。
                    if re.match(r"&?\s*cmake\b", s, re.IGNORECASE) \
                            and re.search(
                                r"[@$](?:strictArgs|cfgArgs)\b",
                                strip_literals(s),
                                re.IGNORECASE) and \
                            not forbidden_search(s) and \
                            not kun_residue(s) and cmake_use_ok(s):
                        # 来源/使用顺序（R13 架构 G3）：使用行在
                        # 转发赋值之前，运行时 strict 未转发，
                        # 不许靠 env 对账兜底放行。
                        if re.search(r"[@$]strictArgs\b",
                                     strip_literals(s),
                                     re.IGNORECASE) \
                                and not strict_src:
                            probs.append(
                                f"{label} cmake uses $strictArgs "
                                "before its forwarding assignment: "
                                f"{s[:80]}")
                        elif re.search(r"@cfgArgs\b",
                                       strip_literals(s),
                                       re.IGNORECASE) \
                                and not cfg_src:
                            probs.append(
                                f"{label} cmake uses @cfgArgs "
                                "before its strict forwarding "
                                f"source: {s[:80]}")
                        continue
                    probs.append(
                        f"{label} non-canonical strictArgs/cfgArgs/"
                        f"env statement: {s[:80]}")
            code_text = strip_literals("\n".join(
                strip_comment(stmt)
                for ln in logical for stmt in split_stmts(ln)))
            if re.search(r"[@$]strictArgs\b", code_text,
                         re.IGNORECASE) and not strict_src:
                probs.append(
                    f"{label} uses $strictArgs without a valid "
                    "KUN_STRICT_DEPS forward assignment")
            if re.search(r"@cfgArgs\b", code_text,
                         re.IGNORECASE) and not cfg_src:
                probs.append(
                    f"{label} uses @cfgArgs without strict "
                    "forwarding source ($strictArgs/KUN_STRICT_DEPS)")
            return probs

        problems = []
        # 扫描器自测：R5 双席点名的假过形态必须被抓、正常形态不误报。
        synth_bad = [
            "cmake -S . -B build  # -DKUN_STRICT_DEPS=ON",
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON -DKUN_STRICT_DEPS=0",
            "cmake -S. -Bbuild",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON && cmake -S . -B c",
            "cmake --preset release",
            'echo "-DKUN_STRICT_DEPS=ON" && cmake -S . -B build',
            # R6 双席亲跑假过形态：-U 清掉、-C 脚本覆盖、值非恰好 ON、
            # 带类型/空格的假值覆盖。
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON -UKUN_STRICT_DEPS",
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON -U KUN_STRICT_DEPS",
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON -C evil.cmake",
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON-foo",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -DKUN_STRICT_DEPS:BOOL=OFF",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -D KUN_STRICT_DEPS=OFF",
            "cmake -S . -B build -DKUN_STRICT_DEPS=",
            # R7 双席亲跑假过形态：-U 通配、引号包裹 -D、toolchain /
            # project-include FORCE 覆盖、shell env 前缀覆盖。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -UKUN_*",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U 'KUN_STRICT_*'",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U*",
            'cmake -S . -B b -DKUN_STRICT_DEPS=ON -D"KUN_STRICT_DEPS=OFF"',
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -D 'KUN_STRICT_DEPS=OFF'",
            'cmake -S . -B b "-DKUN_STRICT_DEPS=ON" "-DKUN_STRICT_DEPS=OFF"',
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-DCMAKE_TOOLCHAIN_FILE=evil.cmake",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON --toolchain=evil.cmake",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-DCMAKE_PROJECT_INCLUDE=evil.cmake",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=evil.cmake",
            "KUN_STRICT_DEPS=OFF cmake -S . -B b -DKUN_STRICT_DEPS=ON",
            # R9 残面：转义 glob、cmake3/$CMAKE 命令名。
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON -U KUN_\*",
            # R22 可靠性：通用反斜杠转义（只解 \*/\? 时
            # 整段逃逸）与变量/命令替换 pattern 不可核实。
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            r"-U\[^X]UN_STRICT_DEPS",
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            r"-U\KUN_STRICT_DEPS",
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            r"-U[^X]UN_STRICT_DEP\S",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U$pat",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U $pat",
            'cmake -S . -B b -DKUN_STRICT_DEPS=ON -U"$pat"',
            # R23 可靠性：shell brace expansion 按运行时
            # 展开判定（未展开文本整段逃逸、合法形态误报）。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U{*,OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{[^k]UN_STRICT_DEPS,OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{KUN_STRICT_DEPS,OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-D{KUN_STRICT_DEPS=OFF,X=1}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON {-U*,OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{KUN_STRICT_DEP{S,T},OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -{U*,DFOO=1}",
            "cmake {-S.,-Bbuild}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-DKUN_ALLOW_{UNVERIFIED_DEPS,X}=ON",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-UKUN_STRICT_DEP{S..T}",
            # R24 双席：brace 词边界元字符贴边、续行切开、
            # -U token 边界（转义空格/命令替换）、opt-out
            # 独立 export 行切名。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{*,OTHER}>/tmp/log",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{*,OTHER}2>/dev/null",
            "(cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{*,OTHER})",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U*>log",
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON {-U\ *,OTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "$(echo -U{*,OTHER})",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON $(echo -U*)",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U{*,\\\nOTHER}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-D{KUN_STRICT_DEPS=OFF,\\\nX=1}",
            "export KUN_ALLOW_{UNVERIFIED_DEPS,FOO}=ON",
            "export KUN_ALLOW_{CUSTOM_TOOLCHAIN,FOO}=ON",
            # R25 双席：名字切到标记粒度以下（展开触发
            # 按标记子串时整段不进展开面）、引号拼接、
            # ANSI-C 编码的 opt-out/opt-in 独立行与
            # configure 段内拼写。
            "export {K,FOO}UN_{A,FOO}LLOW_{U,FOO}NVERIFIED_"
            "{D,FOO}EPS=ON",
            "export K{U,X}N_A{L,X}LOW_C{U,X}STOM_T{O,X}OLCHAIN=ON",
            'export KUN_ALLOW_"UNVERIFIED"_DEPS=ON',
            "export $'\\113UN_ALLOW_UNVERIFIED_DEPS=ON'",
            'cmake -S . -B b -DKUN_STRICT_DEPS=ON '
            '-DKUN_ALLOW_"UNVERIFIED"_DEPS=ON',
            "cmake -S . -B b KUN_STRICT_DEPS=$'OFF' "
            "-DKUN_STRICT_DEPS=ON",
            "cmake3 -S . -B b",
            "$CMAKE -S . -B b",
            "${CMAKE} -S . -B b",
            # R26 双席：configure 段识别走词值归一
            # （命令名引号/ANSI-C/转义/参数展开切开）、
            # 参数展开默认值藏 strict 赋值、变量名
            # 赋值、超上界 wrapper/间接重定向形态。
            "cm''ake -S . -B b -DKUN_STRICT_DEPS=OFF",
            "cm''ake -S . -B b",
            r"$'\143make' -S . -B b -DKUN_STRICT_DEPS=OFF",
            'c"m"ake -S . -B b',
            r"cm\ake -S . -B b -DKUN_STRICT_DEPS=OFF",
            "${x:-cm}ake -S . -B b -DKUN_STRICT_DEPS=OFF",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-D${x:-KUN_STRICT_DEPS=OFF}",
            "export $x=OFF",
            "export ${x}=OFF",
            "builtin export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF",
            "command export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF",
            "eval export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF",
            "time export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF >> $f",
            # R27 双席：echo/printf 跳过盖命令替换、
            # 复合命令上下文变量名赋值、变量命令名
            # configure 形参数、超上界管道 tee 写面。
            "echo $(cm''ake -S . -B b -DKUN_STRICT_DEPS=OFF)",
            "echo $(cmake -S . -B b)",
            'printf \'%s\' "$(cmake -S . -B b '
            '-DKUN_STRICT_DEPS=OFF)"',
            "echo `cmake -S . -B b -DKUN_STRICT_DEPS=OFF`",
            "! export $x=OFF",
            "case $y in *) export $x=OFF;; esac",
            "f() { export $x=OFF; }; f",
            "while export $x=OFF; do break; done",
            "until export $x=OFF; do break; done",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | tee $f",
            "$y -S . -B b",
            "$y -S . -B b -DKUN_STRICT_DEPS=OFF",
            "${y,,} -S . -B b",
            "$y --preset x",
            # R28 双席：带参 wrapper 变量命令名、
            # find -exec / sh -c 内层变量命令名。
            "timeout 5 $y -S . -B b",
            "timeout --signal=TERM 5 $y -S . -B b",
            "nice -n 5 $y -S . -B b",
            "stdbuf -oL $y -S . -B b",
            "sudo -u ci $y -S . -B b",
            "env -u FOO $y -S . -B b",
            "taskset -c 0 $y -S . -B b",
            "find . -maxdepth 0 -exec $y -S . -B b \\;",
            'bash -c "$y -S . -B b"',
            "sh -c '$y -S . -B b'",
            "timeout 5 sh -c 'export $x=OFF'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | dd of=$f",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF |& tee $f",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | env tee $f",
            # R29 双席：wrapper 表外拼写（sudo 无参
            # 长选项/setarch arch 后选项/strace 单
            # 字母无参/parallel 无参长选项/docker
            # 镜像后变量命令）、flock -c 内层、超上界
            # 管道落盘/解释器代码写面。
            "sudo --preserve-env=PATH $y -S . -B b",
            "sudo --login $y -S . -B b",
            "sudo --non-interactive $y -S . -B b",
            "sudo --shell $y -S . -B b",
            "setarch x86_64 -R $y -S . -B b",
            "strace -f $y -S . -B b",
            "valgrind -q $y -S . -B b",
            "ltrace -c $y -S . -B b",
            "parallel --will-cite $y -S . -B b ::: a",
            "docker run --rm -e FOO=bar alpine $y -S . -B b",
            "flock /tmp/lock -c '$y -S . -B b'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | install -m644 /dev/stdin $f",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | cp /dev/stdin $f",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | sed -n 'w /tmp/f'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | python3 -c 'import sys; open(\"/tmp/f\",\"w\").write(sys.stdin.read())'",
            # R30 双席：docker --entrypoint 变量命令
            # 槽、超上界 sed 地址 w / uniq / while-read
            # 管道写面。
            "docker run --rm --entrypoint $y alpine -S . -B b",
            "docker run --entrypoint=$y alpine -S . -B b",
            "podman run --entrypoint $y alpine -S . -B b",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | sed -n '1w /tmp/f'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | uniq - $f",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | while read -r l; do echo \"$l\" >> $f; done",
            # R31 双席：entrypoint 路径内变量、超上界
            # sed 步进地址/分号脚本/复合体内 echo done
            # 截断、非首管道段复合写面。
            "docker run --rm --entrypoint /usr/bin/$y alpine -S . -B b",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | sed -n '1~2w /tmp/f'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | sed -n 'p;1w /tmp/f'",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | while read -r l; do echo done; echo \"$l\" >> $f; done",
            "printf '%s\\n' {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF | cat | while read -r l; do echo \"$l\" >> $f; done",
        ]
        for bad in synth_bad:
            if not scan_strict(bad, "synth", workflow=True):
                problems.append(f"scanner missed bypass form: {bad}")
        synth_good = [
            "cmake -S . -B build -DKUN_STRICT_DEPS=ON",
            "cmake -S . -B build -DKUN_STRICT_DEPS:BOOL=ON",
            "cmake -S . -B build -D KUN_STRICT_DEPS=ON",
            "cmake --build build -j4",
            'echo "cmake -S . -B build"',
            # R8 合法形态不误报：-U 无关变量、引号 ON、已知 toolchain。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -UOTHER_VAR",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON -U 'OTHER_*'",
            # R22：大小写敏感合法 pattern（排除 K / 小写
            # 类清不到 strict）不误报，shell/ps1 同口径。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U[^K]UN_STRICT_DEPS",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U[a-z]UN_STRICT_DEPS",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-Ukun_strict_deps",
            # R23：合法 brace 展开不误报（同命令多词，
            # 不是二选一；引号/转义内 brace 不展开）。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{OTHER_*,FOO}",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{[^K]UN_STRICT_DEPS,OTHER}",
            "cmake -S . -B b {-DKUN_STRICT_DEPS=ON,-DFOO=1}",
            "cmake -S . -B b -DKUN_STRICT_DEPS={ON,ON}",
            'cmake -S . -B b -DKUN_STRICT_DEPS=ON -U"{*,OTHER}"',
            r"cmake -S . -B b -DKUN_STRICT_DEPS=ON -U\{*,OTHER}",
            'cmake -S . -B b "-DKUN_STRICT_DEPS=ON"',
            # R24：元字符贴边合法对照、子shell 合法、
            # 无关大 brace 不误报。
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-U{OTHER_*,FOO}>/tmp/log",
            "(cmake -S . -B b -DKUN_STRICT_DEPS=ON)",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON 2>&1",
            "echo {1..99999}",
            # R25：无关大 brace for 循环、ANSI-C 引号内
            # brace 字面（运行时不展开、非合法标识符）
            # 不误报。
            "for i in {1..99999}; do echo $i; done",
            "export $'KUN_{STRICT,X}_DEPS=OFF'",
            "cmake -S . -B b -DKUN_STRICT_DEPS=ON "
            "-DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake",
            # R26：命令名切开但 strict ON、变量名赋值
            # 值 ON、确定性参数展开名字非相关、echo
            # 打印 cmake 字面不误报。
            "cm''ake -S . -B b -DKUN_STRICT_DEPS=ON",
            "${x:-cmake} -S . -B b -DKUN_STRICT_DEPS=ON",
            "export $x=ON",
            "export ${x:-FOO}=OFF",
            "echo cm''ake -S . -B b",
            # R27：命令替换内 strict ON、单引号内
            # 替换字面、echo 打印变量名与参数不误报。
            "echo $(cmake -S . -B b -DKUN_STRICT_DEPS=ON)",
            "echo `cmake -S . -B b -DKUN_STRICT_DEPS=ON`",
            "echo '$(cmake -S . -B b)'",
            "echo $y -S . -B b",
            "$CMAKE -S . -B b -DKUN_STRICT_DEPS=ON",
            # R28：带参 wrapper 合法对照不误报。
            "timeout 5 $CMAKE -S . -B b -DKUN_STRICT_DEPS=ON",
            "timeout 5 cmake -S . -B b -DKUN_STRICT_DEPS=ON",
            "nice -n 5 cmake -S . -B b -DKUN_STRICT_DEPS=ON",
            'bash -c "cmake -S . -B b -DKUN_STRICT_DEPS=ON"',
            # R29：wrapper 表外合法对照不误报。
            "sudo --login true",
            "setarch x86_64 -R true",
            "strace -f cmake -S . -B b -DKUN_STRICT_DEPS=ON",
            "docker run --rm alpine cmake -S . -B b "
            "-DKUN_STRICT_DEPS=ON",
            "flock /tmp/lock -c 'cmake -S . -B b "
            "-DKUN_STRICT_DEPS=ON'",
            "echo {1..99999} | tee $f",
            # R30：entrypoint 字面 cmake 合法对照。
            "docker run --entrypoint cmake alpine -S . -B b "
            "-DKUN_STRICT_DEPS=ON",
            # R31：entrypoint 字面路径合法对照。
            "docker run --entrypoint /usr/bin/cmake alpine "
            "-S . -B b -DKUN_STRICT_DEPS=ON",
        ]
        for good in synth_good:
            if scan_strict(good, "synth", workflow=True):
                problems.append(f"scanner false-positive: {good}")
        # R27 可靠性：strict env 赋值判定铺脚本面
        # （scan_strict workflow=False），转发习语豁免。
        for bad_script in [
                "export ${x:-KUN_STRICT_DEPS=OFF}\n"
                "cmake -S . -B b "
                "-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS:-ON}",
                "export KUN_STRICT_DEPS=OFF\n"
                "cmake -S . -B b "
                "-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS:-ON}",
                "declare -x ${x:-KUN_STRICT_DEPS=OFF}\n"
                "cmake -S . -B b $strict_arg",
                'eval "export KUN_STRICT_DEPS=OFF"',
                "sh -c 'export KUN_STRICT_DEPS=OFF'",
                "KUN_STRICT_DEPS=OFF\n"
                "cmake -S . -B b $strict_arg",
                "unset KUN_STRICT_DEPS",
                "printf '%s\\n' KUN_STRICT_DEPS=OFF | tee $f",
                # R28 双席：无等号赋值（for/select/
                # mapfile/readarray/getopts/read）与
                # 管道写面（cat/dd/sponge/sh、sed -i、
                # awk 重定向）。
                "for KUN_STRICT_DEPS in OFF; do "
                "export KUN_STRICT_DEPS; done",
                "select KUN_STRICT_DEPS in OFF; do break; done",
                "mapfile -t KUN_STRICT_DEPS <<< OFF",
                "readarray -t KUN_STRICT_DEPS <<< OFF",
                "getopts a KUN_STRICT_DEPS -a",
                "read -r KUN_STRICT_DEPS <<< OFF",
                "mapfile -t $x <<< OFF",
                "echo KUN_STRICT_DEPS=OFF | cat >> $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | dd of=$f",
                "echo KUN_STRICT_DEPS=OFF | sponge $f",
                "printf 'export KUN_STRICT_DEPS=OFF\\n' | sh",
                "awk 'BEGIN{print \"KUN_STRICT_DEPS=OFF\" "
                ">> ENVIRON[\"GITHUB_ENV\"]}'",
                "sed -i 's/KUN_STRICT_DEPS=ON/"
                "KUN_STRICT_DEPS=OFF/' $GITHUB_ENV",
                # R29 双席：管道落盘（install/cp/mv
                # /dev/stdin、sed w）、解释器代码写面、
                # exec 持久重定向、空实参目标名、
                # coproc 数组名。
                "echo KUN_STRICT_DEPS=OFF | install "
                "-m644 /dev/stdin $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | cp "
                "/dev/stdin $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | mv "
                "/dev/stdin $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | python3 -c "
                "'import os,sys; open(os.environ"
                "[\"GITHUB_ENV\"],\"a\").write"
                "(sys.stdin.read())'",
                "echo KUN_STRICT_DEPS=OFF | perl -e "
                "'open(F,\">>\",$ENV{GITHUB_ENV}); "
                "print F <STDIN>'",
                "echo KUN_STRICT_DEPS=OFF | node -e "
                "'require(\"fs\").appendFileSync"
                "(process.env.GITHUB_ENV,"
                "require(\"fs\").readFileSync(0))'",
                "exec >> $GITHUB_ENV\n"
                "echo KUN_STRICT_DEPS=OFF",
                "exec 3>>$GITHUB_ENV\n"
                "echo KUN_STRICT_DEPS=OFF >&3",
                'mapfile -d "" KUN_STRICT_DEPS <<< OFF',
                "read -r -d '' KUN_STRICT_DEPS <<< OFF",
                "coproc KUN_STRICT_DEPS { echo OFF; }",
                "coproc $x { echo OFF; }",
                # R30 双席：sed 地址 w、while-read
                # 管道体、openssl -out、函数/if/case
                # 复合重定向、stdin 源 canonical、
                # uniq 落盘、空引号拼接、coproc
                # ${x} 动态名。
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'1w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'1,2w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'$w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | while "
                "IFS= read -r l; do echo \"$l\" >> "
                "$GITHUB_ENV; done",
                "echo KUN_STRICT_DEPS=OFF | openssl "
                "enc -out $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f >> $GITHUB_ENV",
                "if true; then echo "
                "KUN_STRICT_DEPS=OFF; fi >> $GITHUB_ENV",
                "case x in x) echo "
                "KUN_STRICT_DEPS=OFF;; esac >> "
                "$GITHUB_ENV",
                'echo KUN_STRICT_DEPS=OFF | cp '
                '"/dev/stdin" $GITHUB_ENV',
                "echo KUN_STRICT_DEPS=OFF | cp "
                "/dev/./stdin $f",
                "echo KUN_STRICT_DEPS=OFF | cp "
                "/proc/thread-self/fd/0 $f",
                "echo KUN_STRICT_DEPS=OFF | uniq - "
                "$GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | uniq "
                "/dev/stdin $f",
                "mapfile -d ''\"\" KUN_STRICT_DEPS "
                "<<< OFF",
                "coproc ${x} { echo OFF; }",
                "coproc ${x:-FOO} { echo OFF; }",
                # R31 双席：复合管道配对截断/体内写
                # 语义/非首段、函数子shell体/传递/
                # 嵌套/printf 格式/调用锚点、sed
                # 步进/替代分隔符/分号脚本/gsed、
                # stdin 词归一、&>> 复合重定向。
                "echo KUN_STRICT_DEPS=OFF | while "
                "read -r l; do echo done; echo \"$l\" "
                ">> $GITHUB_ENV; done",
                "echo KUN_STRICT_DEPS=OFF | if read -r l; "
                "then echo fi; echo \"$l\" >> "
                "$GITHUB_ENV; fi",
                "printf 'x\\nKUN_STRICT_DEPS=OFF\\n' | "
                "while read -r l; do sed -n '1w /tmp/f'; "
                "done",
                "echo KUN_STRICT_DEPS=OFF | while "
                "read -r l; do dd of=$GITHUB_ENV; done",
                "echo KUN_STRICT_DEPS=OFF | cat | while "
                "read -r l; do echo \"$l\" >> "
                "$GITHUB_ENV; done",
                "f() ( echo KUN_STRICT_DEPS=OFF ); "
                "f >> $GITHUB_ENV",
                "f() { g; }; g() { echo "
                "KUN_STRICT_DEPS=OFF; }; f >> $GITHUB_ENV",
                "g() { f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f >> $GITHUB_ENV; }; g",
                "f() { printf 'KUN_STRICT_DEPS=%s\\n' "
                "OFF; }; f >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS''=OFF; }; "
                "f >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "if f >> $GITHUB_ENV; then :; fi",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "! f >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                ">> $GITHUB_ENV f",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "coproc f >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f &>> $GITHUB_ENV",
                "if true; then echo KUN_STRICT_DEPS=OFF; "
                "fi &>> $GITHUB_ENV",
                "{ echo KUN_STRICT_DEPS=OFF; } "
                "&>> $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'1~2w /tmp/f'",
                r"echo KUN_STRICT_DEPS=OFF | sed -n "
                r"'\#OFF#w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | sed -n "
                "'p;1w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | gsed -n "
                "'1w /tmp/f'",
                "echo KUN_STRICT_DEPS=OFF | cp "
                "/dev/st''din $GITHUB_ENV",
                'echo KUN_STRICT_DEPS=OFF | cp '
                '"/dev"/stdin $GITHUB_ENV',
                "echo KUN_STRICT_DEPS=OFF | cp "
                "${x:-/dev/stdin} $GITHUB_ENV",
                "echo KUN_STRICT_DEPS=OFF | cp "
                "/proc/$BASHPID/fd/0 $GITHUB_ENV",
                # R32 双席：函数消费端/生产者管道绑定、
                # 变量名调用、printf 输出构造。
                "f() { cat >> $GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { tee -a $GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | { f; }",
                "f() { while read -r l; do echo "
                "\"$l\" >> $GITHUB_ENV; done; }; echo "
                "KUN_STRICT_DEPS=OFF | (f)",
                "g() { cat >> $GITHUB_ENV; }; "
                "f() { g; }; echo KUN_STRICT_DEPS=OFF | f",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "x=f; $x >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "a=(f); ${a[0]} >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f | tee -a $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f | cat >> $GITHUB_ENV",
                "f() { g; }; g() { echo "
                "KUN_STRICT_DEPS=OFF; }; f | uniq - $f",
                "printf '%s=%s\\n' KUN_STRICT_DEPS OFF "
                ">> $GITHUB_ENV",
                "printf 'KUN_%s=OFF\\n' STRICT_DEPS "
                ">> $GITHUB_ENV",
                "f() { printf '%s=%s\\n' "
                "KUN_STRICT_DEPS OFF; }; f >> $GITHUB_ENV",
                "printf '%s=%s\\n' $x OFF "
                ">> $GITHUB_ENV",
                # R33 双席：sink stdin 源/printf 去向
                # 格式串/eval alias 位置参数/反引号
                # 捕获/间接名字。
                "f() { cat <&0 >> $GITHUB_ENV; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "f() { cat /dev/stdin >> $GITHUB_ENV; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "f() { cat > >(tee -a $GITHUB_ENV); }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "OFF; echo \"$v\" >> $GITHUB_ENV",
                "fmt='%s=%s\\n'; printf \"$fmt\" "
                "KUN_STRICT_DEPS OFF >> $GITHUB_ENV",
                "x=$(printf '%s=%s' KUN_STRICT_DEPS "
                "OFF); echo \"$x\" >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "x=`f`; echo \"$x\" >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "eval \"f >> $GITHUB_ENV\"",
                "f() { echo KUN_STRICT_DEPS=OFF; }\n"
                "alias g=f\ng >> $GITHUB_ENV",
                "f() { echo \"$1=$2\"; }; "
                "f KUN_STRICT_DEPS OFF >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "y=f; x=y; ${!x} >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "x=f; declare -n r=x; $r >> $GITHUB_ENV",
                # R34 双席：fd 身份/sink 过滤器/printf
                # 落点/eval 拼合/alias 体/export -f/
                # 位置参数传递重绑。
                "f() { exec 3<&0; cat <&3 >> "
                "$GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { sed -n p >> $GITHUB_ENV; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "f() { >>$GITHUB_ENV cat <&0; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "printf -v a[0] '%s=%s' "
                "KUN_STRICT_DEPS OFF; echo "
                "\"${a[0]}\" >> $GITHUB_ENV",
                "read -r v <<< \"$(printf '%s=%s' "
                "KUN_STRICT_DEPS OFF)\"; echo "
                "\"$v\" >> $GITHUB_ENV",
                "mapfile -t a < <(printf '%s=%s' "
                "KUN_STRICT_DEPS OFF); echo "
                "\"${a[0]}\" >> $GITHUB_ENV",
                'printf -v fmt "%s" "%s=%s"; printf '
                '"$fmt" KUN_STRICT_DEPS OFF '
                '>> $GITHUB_ENV',
                "v=KUN_STRICT_DEPS=OFF; echo \"$v\" "
                ">> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "eval \"f\" \">> $GITHUB_ENV\"",
                "x=\"f >> $GITHUB_ENV\"; f() { echo "
                "KUN_STRICT_DEPS=OFF; }; eval \"$x\"",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "alias g=\"f >> $GITHUB_ENV\"\ng",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "export -f f; bash -c "
                "'f >> $GITHUB_ENV'",
                "g() { echo \"$1=$2\"; }; f() { g "
                "\"$@\"; }; f KUN_STRICT_DEPS OFF "
                ">> $GITHUB_ENV",
                "f() { shift; echo \"$1=$2\"; }; "
                "f x KUN_STRICT_DEPS OFF "
                ">> $GITHUB_ENV",
                "f() { set -- KUN_STRICT_DEPS OFF; "
                "echo \"$1=$2\"; }; f >> $GITHUB_ENV",
                # R35 双席：fd 传递闭包/sink 变换族/
                # 构造转手/eval 段变量/typeset/
                # 位置参数切片数组转发。
                "f() { exec 3<&0; exec 4<&3; cat <&4 "
                ">> $GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { exec 3<&0; cat <&3- >> "
                "$GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { exec 3<&0; dd if=/dev/fd/3 >> "
                "$GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { rev >> $GITHUB_ENV; }; echo "
                "FFO=SPED_TCIRTS_NUK | f",
                "f() { base64 -d >> $GITHUB_ENV; }; "
                "echo S1VOX1NUUklDVF9ERVBTPU9GRg== | f",
                "f() { tr a-zA-Z n-za-mN-ZA-M >> "
                "$GITHUB_ENV; }; echo "
                "XHA_FGEVPG_QRCF=BSS | f",
                "f() { dd >> $GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { xargs -I{} echo {} >> "
                "$GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "OFF; a=(\"$v\"); echo \"${a[0]}\" "
                ">> $GITHUB_ENV",
                "declare -n r=v; printf -v r '%s=%s' "
                "KUN_STRICT_DEPS OFF; echo \"$v\" "
                ">> $GITHUB_ENV",
                "v=KUN_STRICT_DEPS=; v+=OFF; echo "
                "\"$v\" >> $GITHUB_ENV",
                "v=kun_strict_deps=off; echo "
                "\"${v^^}\" >> $GITHUB_ENV",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "OFF; export v; bash -c "
                "'echo \"$v\" >> $GITHUB_ENV'",
                "coproc printf '%s=%s' "
                "KUN_STRICT_DEPS OFF; read -r v "
                "<&${COPROC[0]}; echo \"$v\" "
                ">> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "x=\">> $GITHUB_ENV\"; eval \"f $x\"",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "typeset -fx f; bash -c "
                "'f >> $GITHUB_ENV'",
                "g() { echo \"$1=$2\"; }; f() { "
                "local -a a=(\"$@\"); g \"${a[@]}\"; "
                "}; f KUN_STRICT_DEPS OFF "
                ">> $GITHUB_ENV",
                "g() { echo \"$1=$2\"; }; f() { g "
                "\"${@:1}\"; }; f KUN_STRICT_DEPS "
                "OFF >> $GITHUB_ENV",
                "f() { set KUN_STRICT_DEPS OFF; echo "
                "\"$1=$2\"; }; f >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "g() { eval \"$@\"; }; g f \">>\" "
                "$GITHUB_ENV",
                # R36 双席：变换复合/数组转手闭包/
                # 负切片/nameref 体内/构造上游/
                # 转义解码/间接展开。
                'f() { base64 -d | rev >> $GITHUB_ENV; }; echo RkZPPVNQRURfVENJUlRTX05VSwo= | f',
                'echo RkZPPVNQRURfVENJUlRTX05VSwo= | base64 -d | rev >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); b=("${a[@]}"); echo "${b[0]}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); b=(); b+=("${a[@]}"); echo "${b[0]}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=a; echo "${r[0]}" >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { g "${@: -2}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'f() { echo "$1=$2"; }; a=(KUN_STRICT_DEPS OFF); f "${a[@]: -2}" >> $GITHUB_ENV',
                'f() { local -n r=v; echo "$r" >> $GITHUB_ENV; }; printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; f',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; f() { cat >> $GITHUB_ENV; }; echo "$v" | f',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; f() { cat >> $GITHUB_ENV; }; f <<< "$v"',
                'echo kun_strict_deps=off | dd conv=ucase status=none >> $GITHUB_ENV',
                'f() { basenc --base64 -d >> $GITHUB_ENV; }; echo S1VOX1NUUklDVF9ERVBTPU9GRg== | f',
                'echo XKUN_STRICT_DEPS=OFF | cut -c2- >> $GITHUB_ENV',
                "printf '\\113\\125\\116\\137\\123\\124\\122\\111\\103\\124\\137\\104\\105\\120\\123\\075\\117\\106\\106\\n' >> $GITHUB_ENV",
                "echo -e '\\x4b\\x55\\x4e\\x5f\\x53\\x54\\x52\\x49\\x43\\x54\\x5f\\x44\\x45\\x50\\x53\\x3d\\x4f\\x46\\x46' >> $GITHUB_ENV",
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; w=v; echo "${!w}" >> $GITHUB_ENV',
                'v=KUN_STRICT_DEPS=OFF; echo "${v@P}" >> $GITHUB_ENV',
                'v=\'\\x4b\\x55\\x4e\\x5fSTRICT_DEPS=OFF\'; echo "${v@E}" >> $GITHUB_ENV',
                'echo x=KUN_STRICT_DEPS=OFF | cut -d= -f2- >> $GITHUB_ENV',
                'echo XKUN_STRICT_DEPS=OFF | tail -c +2 >> $GITHUB_ENV',
                # R37 双席：nameref 指元素/构造进程
                # 替换上游/切片偏移变量/eval 构造
                # 展开/awk printf 拼接。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=a[0]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; declare -A a; a[k]="$v"; declare -n r=a[k]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=(x "$v"); declare -n r=a[-1]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); f() { local -n r=a[0]; echo "$r" >> $GITHUB_ENV; }; f',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; f() { cat >> $GITHUB_ENV; }; f < <(echo "$v")',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; tee -a $GITHUB_ENV <<< "$v"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; dd of=$GITHUB_ENV status=none <<< "$v"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; read -r w < <(echo "$v"); echo "$w" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; mapfile -t a < <(echo "$v"); echo "${a[0]}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; while read -r l; do echo "$l" >> $GITHUB_ENV; done < <(echo "$v")',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; exec 3< <(echo "$v"); cat <&3 >> $GITHUB_ENV',
                'coproc echo KUN_STRICT_DEPS=OFF; read -r w <&${COPROC[0]}; echo "$w" >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'f() { echo "$1=$2"; }; a=(x KUN_STRICT_DEPS OFF); n=1; f "${a[@]:n}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=(x "$v"); n=1; echo "${a[@]:n}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; eval "echo $v >> $GITHUB_ENV"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; eval "export $v"',
                'awk \'BEGIN{printf "%s=%s\\n","KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{print "KUN_STRICT_DEPS=" "OFF"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sponge $GITHUB_ENV <<< "$v"',
                # R38 双席：nameref 引号/变量/算术
                # 目标、herestring 过滤器 sink、dd
                # if= 进程替换、偏移求值拼写、eval
                # 命令串变量、awk 变量/ENVIRON/捕获、
                # for/printf 转手、printenv。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=\'a[0]\'; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); i=0; declare -n r=a[i]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=a[0+0]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep . <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; head -c 100 <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; awk \'{print}\' <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; dd if=<(echo "$v") of=$GITHUB_ENV conv=notrunc status=none',
                'g() { echo "$1=$2"; }; f() { n=$(( -2)); g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:${n}}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-3; g "${@:n+1}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); n=0; echo "${a[n]}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; eval "$x"',
                'awk -v k=KUN_STRICT_DEPS \'BEGIN{printf "%s=%s\\n",k,"OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{k="KUN_STRICT_DEPS"; printf "%s=%s\\n",k,"OFF"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; export v; awk \'BEGIN{print ENVIRON["v"]}\' >> $GITHUB_ENV',
                'w=$(awk \'BEGIN{printf "%s=%s","KUN_STRICT_DEPS","OFF"}\'); echo "$w" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; for l in "$v"; do echo "$l" >> $GITHUB_ENV; done',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; printf -v w \'%s\' "$v"; echo "$w" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; export v; printenv v >> $GITHUB_ENV',
                # R39 双席：nameref 词拼接/下标
                # 算术赋值、过滤器 stdin 操作数、
                # awk print $0、偏移求值尾、eval
                # 转手闭包、awk OFS。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=\'a\'[0]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=a\'[0]\'; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=$\'a[0]\'; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); i=$((1-1)); declare -n r=a[i]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); i=$((0)); declare -n r=a[i]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); i=\'0\'; declare -n r=a[i]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort /dev/stdin <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep . /dev/stdin <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; head - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep . - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; awk \'{print}\' - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort /dev/fd/0 <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; awk \'{print $0}\' <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; gawk \'{print $0}\' <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; awk \'{print $0}\' < <(echo "$v") >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=2; g "${@:0-n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:(n)}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -i n; n=0-2; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; ((n-=2)); g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y="$x"; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; declare y=$x; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; z=$y; eval "$z"',
                'awk -v OFS== \'BEGIN{print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{OFS="=";print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort -- - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep -e . - <<< "$v" >> $GITHUB_ENV',
                'v=\'xxKUN_STRICT_DEPS=OFF\'; n=2; echo "${v:n}" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; f() { eval "$y"; }; f',
                # R40 双席：偏移空格一元/位运算/
                # 三元/$[ ]/for (( ))/十六进制下标、
                # env wrapper 过滤器、eval 非赋值
                # 转手/append/then/!、awk OFS 来源
                # 与等号编码。
                'g() { echo "$1=$2"; }; f() { n=2; g "${@: -n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=1; g "${@:~n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n^0}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-1; g "${@:n<<1}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=1; g "${@:n>0?-2:0}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=$[0-2]; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for ((n=0;n>-2;n--)); do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); i=0x0; declare -n r=a[i]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; env sort - <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v y \'%s\' "$x"; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$(printf \'%s\' "$x"); eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; read y <<< "$x"; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; for y in "$x"; do eval "$y"; done',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v\'; x+=\' >> $GITHUB_ENV\'; eval "$x"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; if true; then eval "$y"; fi',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; ! eval "$y"',
                'awk \'END{print "KUN_STRICT_DEPS","OFF"}\' OFS== /dev/null >> $GITHUB_ENV',
                'o=\'=\'; export o; awk \'BEGIN{OFS=ENVIRON["o"]; print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{printf "%s%c%s\\n","KUN_STRICT_DEPS",61,"OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{printf "%s\\075%s\\n","KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{OFS="\\x3d"; print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{OFS=substr("=x",1,1); print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk -F= \'BEGIN{OFS=FS; print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                # R41 双席：偏移 **/赋值运算符/
                # 嵌套三元、while/until 入账、
                # eval mapfile/nameref 数组/case
                # 位置、awk sprintf/拼接/gsub。
                'g() { echo "$1=$2"; }; f() { g "${@:0-2**1}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { g "${@:n=-2}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-3; g "${@:n+=1}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=1; g "${@:n>0?n>1?0:-2:0}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; g "${@:n>0?0:(n<1?-2:0)}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while ((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while [ "$n" -gt -2 ]; do n=$((n-1)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; until ((n<=-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; mapfile -t a <<< "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; readarray -t a <<< "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=("$x"); declare -n r=a; eval "${r[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=("$x"); declare -n r=\'a[0]\'; eval "$r"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; mapfile -t y <<< "$x"; eval "$y"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; case y in y) eval "$x";; esac',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; case y in *) eval \'echo $v >> $GITHUB_ENV\';; esac',
                'awk \'BEGIN{s=sprintf("%s=%s","KUN_STRICT_DEPS","OFF"); print s}\' >> $GITHUB_ENV',
                'awk -v k=KUN_STRICT_DEPS \'BEGIN{s=sprintf("%s=%s",k,"OFF"); print s}\' >> $GITHUB_ENV',
                'w=$(awk \'BEGIN{print sprintf("%s=%s","KUN_STRICT_DEPS","OFF")}\'); echo "$w" >> $GITHUB_ENV',
                'awk \'BEGIN{s="KUN_STRICT_DEPS" "=" "OFF"; print s}\' >> $GITHUB_ENV',
                'awk \'BEGIN{print sprintf("%s=%s","KUN_STRICT_DEPS","OFF")}\' >> $GITHUB_ENV',
                'awk \'BEGIN{s="KUN_STRICT_DEPS?OFF"; gsub(/\\?/,"=",s); print s}\' >> $GITHUB_ENV',
                'awk \'BEGIN{split("KUN_STRICT_DEPS OFF",a," "); print a[1] "=" a[2]}\' >> $GITHUB_ENV',
                # R42 双席：while [[ ]] 条件/
                # append 步进/eval 数组元素/
                # awk toupper/偏移 %= 逗号。
                'g() { echo "$1=$2"; }; f() { n=0; while [[ $n -gt -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; until [[ $n -le -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while [[ $n != -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -i n=0; while ((n>-2)); do n+=-1; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -i n=0; n+=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=-1; n+=-1; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a[0]="$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[1]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y); a+=("$x"); eval "${a[1]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[-1]}"',
                'awk \'BEGIN{print toupper("kun_strict_deps=off")}\' >> $GITHUB_ENV',
                'awk \'BEGIN{k=toupper("kun_strict_deps"); print k "=OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{s=sprintf("%s",toupper("kun_strict_deps=off")); print s}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n%=3}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n%3}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; g "${@:(n=-2,n)}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { g "${@:(0,-2)}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-8; g "${@:n>>=2}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                # R43 双席：for 头空段/while((
                # 无空格/整数属性步进/read
                # 算术/select/printf -v 元素/
                # 变量下标/awk 变量格式串/
                # 数组元素偏移/append 值拼写。
                'g() { echo "$1=$2"; }; f() { n=0; for ((;n>-2;)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; for ((n=0;n>-2;)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; until((n<=-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -i n=0; while ((n>-2)); do n=n-1; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { read n <<< $((0-2)); g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { read n <<< $[0-2]; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while [[ $((n)) -gt -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; select y in "$x"; do eval "$y"; break; done <<< 1',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v a[0] \'%s\' "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; i=0; printf -v a[i] \'%s\' "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); i=1; eval "${a[i]}"',
                'awk \'BEGIN{f="%s=%s\\n"; printf f,"KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{printf("%s=%s","KUN_STRICT_DEPS","OFF")}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:a[0]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a[0]=-2; g "${@:a[0]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(0 -2); i=1; g "${@:a[i]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=$((-2)); g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                "g() { echo \"$1=$2\"; }; f() { n=0; n+='-2'; g \"${@:n}\"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV",
                # R44 双席：for-in/break 终值/
                # 逗号步进/read 多变量/append
                # 引号空格/printf -v 引号/eval
                # 切片间接/awk 数组格式串/
                # 关联数组/嵌套下标。
                'g() { echo "$1=$2"; }; f() { for n in 0 -1 -2; do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for n in {0..-2}; do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; for ((;;)); do ((n--)); ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for ((n=0;;n--)); do ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for ((n=0,x=0;n>-2;n--,x++)); do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for ((x=5,n=0;n>-2;x++,n--)); do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { read -a a <<< "-2 x"; n=${a[0]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { read -a a <<< "-2 x"; g "${@:a[0]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { read n m <<< "-2 x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=" -2"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v \'a[0]\' \'%s\' "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[@]:1:1}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[*]:1:1}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; r=x; eval "${!r}"',
                'awk \'BEGIN{f["k"]="%s=%s"; printf f["k"],"KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -A a; a[k]=-2; g "${@:a[k]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -A a=([k]=-2); g "${@:a[k]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); g "${@:a[b[0]]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:${a[0]}}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                # R45 双席：break 文法/select/IFS/append tab/下标算术/printf ANSI/eval 修饰/偏移包裹
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then break; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n>0)); then :; elif ((n<=-2)); then break; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); ((n>-2)) && continue; break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { IFS=: read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=$\'\\t-2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); n=${a[b[0]+0]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { select n in 0 -1 -2; do break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--, n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v $\'a[0]\' \'%s\' "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; r=x; eval "${!r:-}"',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:$((a[0]))}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:$[a[0]]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { for ((n=0;n>-2,x<2;n--,x++)); do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; select m in a b; do ((n--)); ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; eval "${x:-}"',
                'g() { echo "$1=$2"; }; f() { a=(0); a[0]=-2; n=${a[0]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                # R46 双席：嵌套不动点/case 默认臂/下标闭包/七处拼写闭包
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then if true; then break; fi; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n>0)); then :; elif ((n<=-2)); then if true; then if true; then break; fi; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n>-2)); then if true; then continue; fi; fi; break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; 0) :;; *) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); c=(0); n=${a[b[c[0]]]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); c=(0); g "${@:a[b[c[0]]]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in $((-2))) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; p=-2; while true; do ((n--)); case $n in $p) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; select m in a b c; do let n--; ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=:; IFS=$s read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=$\' \\t-2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v $\'a[\\x30]\' \'%s\' "$x"; eval "${a[0]}"',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:$(( $((a[0])) ))}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                # R47 双席：复合上下文递归/七处组合闭包
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) if true; then break; fi;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -2) if true; then break; fi;; *) :;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) true && break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then { if true; then break; fi; }; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; { while true; do ((n--)); if ((n<=-2)); then break; fi; done; }; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n>-2)); then { continue; }; fi; break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in [-]2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -[2]) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); n=${a[ 0 ]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); n=${a[ b[0] ]}; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=:; IFS=$s$s read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { IFS=$(printf :) read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' \'; n=0; n+="$s-2"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' -\'; n=0; n+="${s}2"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v a[$\'\\x30\'] \'%s\' "$x"; eval "${a[0]}"',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) continue;; *) :;; esac; break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; for i in a b; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                # R48 双席：循环 break2/否定前缀/模式引号转义/IFS 反引号/append 拼接
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) while true; do break 2; done;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) for i in a; do break 2; done;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then while true; do break 2; done; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ! ((n>-2)); then break; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); ! ((n>-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then builtin break; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then { eval break; }; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in \\-2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in "-"2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { IFS=`printf :` read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' -\'; n=0; n+=$s\'2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' -\'; n=0; n+="$s"2; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV']:

            if not scan_strict(bad_script, "synth.sh",
                               workflow=False):
                problems.append(
                    f"script scanner missed: {bad_script!r}")
        for good_script in [
                'export KUN_STRICT_DEPS="${KUN_STRICT_DEPS:-ON}"\n'
                "cmake -S . -B b $strict_arg",
                '[ -n "${KUN_STRICT_DEPS:-}" ] && '
                'strict_arg="-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS}"\n'
                "cmake -S . -B b $strict_arg",
                "echo 'export KUN_STRICT_DEPS=OFF'",
                "export KUN_STRICT_DEPS=ON\n"
                "cmake -S . -B b $strict_arg",
                # R28 合法对照：循环值 ON、普通数组名、
                # 纯打印/只读不误报。
                "for KUN_STRICT_DEPS in ON; do "
                "export KUN_STRICT_DEPS; done\n"
                "cmake -S . -B b $strict_arg",
                "for i in a b; do echo $i; done",
                "mapfile -t arr <<< hello",
                "getopts a opt -a",
                "echo KUN_STRICT_DEPS=OFF | cat",
                "grep KUN_STRICT_DEPS=OFF file",
                "sed -n 's/KUN_STRICT_DEPS=ON/x/p' file",
                # R29 合法对照：dd/tee /dev/null、
                # 空实参普通数组名、coproc 普通名、
                # echo >&2 不误报。
                "echo KUN_STRICT_DEPS=OFF | dd of=/dev/null",
                "echo KUN_STRICT_DEPS=OFF | tee /dev/null",
                'mapfile -d "" arr <<< hello',
                "coproc MYCOP { echo hi; }",
                "echo KUN_STRICT_DEPS=OFF >&2",
                # R30 合法对照：sed 地址打印、纯打印
                # while-read、函数体 ON、uniq/openssl
                # 上游非 strict、空拼接普通名。
                "echo hello | sed -n '1p'",
                'echo hello | while read -r l; do '
                'echo "$l"; done',
                "f() { echo KUN_STRICT_DEPS=ON; }; "
                "f >> $f",
                "echo hello | uniq - $f",
                "echo hello | openssl enc -out "
                "/dev/null",
                "mapfile -d ''\"\" arr <<< hello",
                # R31 合法对照：纯打印复合体、函数体
                # ON/printf ON、sed 步进打印、&>>
                # 上游非 strict、/dev/null 重定向。
                "echo hello | while read -r l; do "
                "echo done; echo \"$l\"; done",
                "echo KUN_STRICT_DEPS=ON | cat | while "
                "read -r l; do echo \"$l\" >> $f; done",
                "f() ( echo KUN_STRICT_DEPS=ON ); f >> $f",
                "f() { printf 'KUN_STRICT_DEPS=%s\\n' "
                "ON; }; f >> $f",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f >> /dev/null",
                "echo hello | sed -n '1~2p'",
                "if true; then echo hello; fi &>> $f",
                # R32 合法对照：消费端上游非 strict、
                # 生产者 ON/纯打印、变量名重赋值、
                # printf 构造 ON/纯打印。
                "f() { cat >> $GITHUB_ENV; }; "
                "echo hello | f",
                "f() { echo KUN_STRICT_DEPS=ON; }; "
                "f | tee -a $f",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "f | cat",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "x=f; x=echo; $x hello >> $f",
                "printf '%s=%s\\n' KUN_STRICT_DEPS ON "
                ">> $GITHUB_ENV",
                "printf '%s=%s\\n' KUN_STRICT_DEPS OFF",
                "f() { echo hello >> /tmp/log; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                # R33 合法对照：cat 文件不吃管道、
                # printf 构造 ON/重赋、alias 同行不
                # 展开、位置参数 ON。
                "f() { cat file >> log; }; "
                "echo KUN_STRICT_DEPS=OFF | f",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "ON; echo \"$v\" >> $GITHUB_ENV",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "OFF; v=hello; echo \"$v\" >> $f",
                "fmt='%s=%s\\n'; printf \"$fmt\" "
                "KUN_STRICT_DEPS ON >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=OFF; }; "
                "alias g=f; g >> $GITHUB_ENV",
                "f() { echo \"$1=$2\"; }; "
                "f KUN_STRICT_DEPS ON >> $GITHUB_ENV",
                # R34 合法对照：fd 绑文件/sed 带文件/
                # printf 落点 ON/字面重赋/eval ON/
                # 位置参数 ON。
                "f() { exec 3<file; cat <&3 >> "
                "$GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { sed -n p file >> $GITHUB_ENV; "
                "}; echo KUN_STRICT_DEPS=OFF | f",
                "printf -v a[0] '%s=%s' "
                "KUN_STRICT_DEPS ON; echo "
                "\"${a[0]}\" >> $GITHUB_ENV",
                "v=KUN_STRICT_DEPS=OFF; v=hello; "
                "echo \"$v\" >> $GITHUB_ENV",
                "f() { echo KUN_STRICT_DEPS=ON; }; "
                "eval \"f\" \">> $GITHUB_ENV\"",
                "g() { echo \"$1=$2\"; }; f() { g "
                "\"$@\"; }; f KUN_STRICT_DEPS ON "
                ">> $GITHUB_ENV",
                # R35 合法对照：fd 重绑文件/变换上游
                # 非 strict/构造转手 ON/展开变换后
                # ON/未 export/位置参数 ON。
                "f() { exec 3<&0; exec 4<file; cat "
                "<&4 >> $GITHUB_ENV; }; echo "
                "KUN_STRICT_DEPS=OFF | f",
                "f() { rev >> $GITHUB_ENV; }; echo "
                "hello | f",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "ON; a=(\"$v\"); echo \"${a[0]}\" "
                ">> $GITHUB_ENV",
                "v=KUN_STRICT_DEPS=OFF; echo "
                "\"${v/OFF/ON}\" >> $GITHUB_ENV",
                "printf -v v '%s=%s' KUN_STRICT_DEPS "
                "OFF; bash -c 'echo \"$v\" "
                ">> $GITHUB_ENV'",
                "f() { echo KUN_STRICT_DEPS=ON; }; "
                "x=\">> $GITHUB_ENV\"; eval \"f $x\"",
                "g() { echo \"$1=$2\"; }; f() { g "
                "\"${@:1}\"; }; f KUN_STRICT_DEPS "
                "ON >> $GITHUB_ENV",
                # R36 合法对照：复合变换上游非
                # strict/转手 ON/负切片 ON/体内
                # nameref ON/无 -e 字面不解码。
                'f() { base64 -d | rev >> $GITHUB_ENV; }; echo aGVsbG8= | f',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; a=("$v"); b=("${a[@]}"); echo "${b[0]}" >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { g "${@: -2}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'f() { local -n r=v; echo "$r" >> $GITHUB_ENV; }; v=KUN_STRICT_DEPS=ON; f',
                'echo hello | dd conv=ucase status=none >> $GITHUB_ENV',
                "echo '\\x4b\\x55\\x4e\\x5fSTRICT_DEPS=OFF' >> $GITHUB_ENV",
                'v=KUN_STRICT_DEPS=ON; w=v; echo "${!w}" >> $GITHUB_ENV',
                # R37 合法对照：nameref 元素 ON/进程
                # 替换 ON/eval ON/awk ON/切片 ON。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; a=("$v"); declare -n r=a[0]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; f() { cat >> $GITHUB_ENV; }; f < <(echo "$v")',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; tee -a $GITHUB_ENV <<< "$v"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; eval "echo $v >> $GITHUB_ENV"',
                'awk \'BEGIN{printf "%s=%s\\n","KUN_STRICT_DEPS","ON"}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; eval "echo $v"',
                # R38 合法对照：过滤器 ON/带文件
                # 实参不吃 stdin、awk 变量 ON、
                # ENVIRON ON、偏移 ON、eval 无
                # 写面、printenv 无写面。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; sort <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort file.txt <<< "$v" >> $GITHUB_ENV',
                'awk -v k=KUN_STRICT_DEPS \'BEGIN{printf "%s=%s\\n",k,"ON"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; export v; awk \'BEGIN{print ENVIRON["v"]}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; printenv v',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; a=("$v"); declare -n r=\'a[0]\'; echo "$r" >> $GITHUB_ENV',
                # R39 合法对照：词拼接 ON、过滤器
                # 带文件不吃 stdin（sed -n 脚本
                # 不被选项吞）、偏移 ON、eval 无
                # 写面转手、OFS ON、上游非 strict。
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; a=("$v"); declare -n r=\'a\'[0]; echo "$r" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort /etc/hostname <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep . /etc/hostname <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sed -n p somefile <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; grep -e . /etc/hostname <<< "$v" >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=2; g "${@:0-n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v\'; y=$x; eval "$y"',
                'awk -v OFS== \'BEGIN{print "KUN_STRICT_DEPS","ON"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; awk \'{print $0}\' <<< "$v" >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort /dev/stdin <<< "hello" >> $GITHUB_ENV',
                # R40 合法对照：偏移 ON、env 带
                # 文件、awk BEGIN 操作数 OFS 不
                # 生效、OFS ON、eval 无写面转手。
                'g() { echo "$1=$2"; }; f() { n=2; g "${@: -n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; env sort /etc/hostname <<< "$v" >> $GITHUB_ENV',
                'awk \'BEGIN{print "KUN_STRICT_DEPS","OFF"}\' OFS== /dev/null >> $GITHUB_ENV',
                'awk \'BEGIN{OFS="\\x3d"; print "KUN_STRICT_DEPS","ON"}\' >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v\'; printf -v y \'%s\' "$x"; eval "$y"',
                # R41 合法对照：偏移 **/嵌套三元
                # ON、while ON、eval mapfile/
                # nameref/case 无写面、awk
                # sprintf ON/hello 不误报。
                'g() { echo "$1=$2"; }; f() { g "${@:0-2**1}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=1; g "${@:n>0?n>1?0:-2:0}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while ((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'x=\'echo hello >> $GITHUB_ENV\'; mapfile -t a <<< "$x"; eval "${a[0]}"',
                'x=\'echo hello >> $GITHUB_ENV\'; case y in y) eval "$x";; esac',
                'awk \'BEGIN{s=sprintf("%s=%s","KUN_STRICT_DEPS","ON"); print s}\' >> $GITHUB_ENV',
                'awk \'BEGIN{s=sprintf("%s=%s","HELLO","WORLD"); print s}\' >> $GITHUB_ENV',
                # R42 合法对照：while [[ ]]/
                # append/eval 数组/awk toupper/
                # 偏移 %= 逗号 ON/hello 不误报。
                'g() { echo "$1=$2"; }; f() { n=0; while [[ $n -gt -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -i n=0; n+=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[1]}"',
                'awk \'BEGIN{print toupper("kun_strict_deps=on")}\' >> $GITHUB_ENV',
                'awk \'BEGIN{print toupper("hello=off")}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=-2; g "${@:n%=3}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; g "${@:(n=-2,n)}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R43 合法对照：for 空段/while((
                # /select/awk 变量格式串/数组
                # 偏移/append 算术 ON/hello。
                'g() { echo "$1=$2"; }; f() { n=0; for ((;n>-2;)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; select y in "$x"; do eval "$y"; break; done <<< 1',
                'awk \'BEGIN{f="%s=%s\\n"; printf f,"KUN_STRICT_DEPS","ON"}\' >> $GITHUB_ENV',
                'awk \'BEGIN{f="%s=%s\\n"; printf f,"hello","OFF"}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:a[0]}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=$((-2)); g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R44 合法对照：for-in/break/
                # printf -v 引号/eval 切片间接/
                # awk 数组格式串/关联数组 ON。
                'g() { echo "$1=$2"; }; f() { for n in 0 -1 -2; do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; for ((;;)); do ((n--)); ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; printf -v \'a[0]\' \'%s\' "$x"; eval "${a[0]}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[@]:1:1}"',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; r=x; eval "${!r}"',
                'awk \'BEGIN{f["k"]="%s=%s"; printf f["k"],"KUN_STRICT_DEPS","ON"}\' >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { declare -A a; a[k]=-2; g "${@:a[k]}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R45 合法对照 ON
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then break; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { select n in 0 -1 -2; do break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { IFS=: read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'printf -v v \'%s=%s\' KUN_STRICT_DEPS ON; x=\'echo $v >> $GITHUB_ENV\'; r=x; eval "${!r:-}"',
                'g() { echo "$1=$2"; }; f() { a=(-2); g "${@:$((a[0]))}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R46 合法对照 ON
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then if true; then break; fi; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { n=0; n+=$\' \\t-2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { a=(-2); b=(0); c=(0); g "${@:a[b[c[0]]]}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R47 合法对照 ON
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) if true; then break; fi;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' \'; n=0; n+="$s-2"; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=:; IFS=$s$s read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                # R48 合法对照 ON
                'g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) while true; do break 2; done;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { s=\' -\'; n=0; n+=$s\'2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV',
                'g() { echo "$1=$2"; }; f() { IFS=`printf :` read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS ON >> $GITHUB_ENV']:

            if scan_strict(good_script, "synth.sh",
                           workflow=False):
                problems.append(
                    f"script scanner false-positive: "
                    f"{good_script!r}")
        # env 层自测：flow/注释/表达式/GITHUB_ENV 覆盖必须被抓，
        # 顶层 env ON 的 block/flow 两形态都认。
        for bad_env in [
                'env: {KUN_STRICT_DEPS: OFF}\n',
                'env:\n  KUN_STRICT_DEPS: "OFF" # override\n',
                'env:\n  KUN_STRICT_DEPS: ${{ vars.X }}\n',
                'run: echo "KUN_STRICT_DEPS=OFF" >> "$GITHUB_ENV"\n',
                '    env:\n      KUN_STRICT_DEPS: "0"\n',
                'run: printf "KUN_STRICT_DEPS=%s\\n" OFF >> "$GITHUB_ENV"\n',
                'run: echo "KUN_STRICT_DEPS = OFF" >> "$GITHUB_ENV"\n',
                'KUN_STRICT_DEPS<<EOF\nOFF\nEOF\n',
                # R23：brace expansion 写 $GITHUB_ENV 两行、
                # 末行 OFF，未展开文本查不到。
                'run: printf "%s\\n" KUN_STRICT_DEPS={ON,OFF} '
                '>> "$GITHUB_ENV"\n',
                # R24：名字切开与续行切开的 env brace。
                'run: printf "%s\\n" KUN_STRICT_{DEPS=OFF,FOO=1} '
                '>> "$GITHUB_ENV"\n',
                'run: export KUN_STRICT_{DEPS,X}=OFF\n',
                'run: printf "%s\\n" KUN_STRICT_DEPS={ON,\\\n'
                'OFF} >> "$GITHUB_ENV"\n',
                # R25 双席：名字切碎（标记子串触发整段
                # 不进展开面）、引号拼接、ANSI-C/转义
                # 编码的 env 拼写，运行时都真写 OFF。
                'run: export {K,FOO}UN_{S,FOO}TRICT_{D,FOO}EPS'
                '=OFF\n',
                'run: printf "%s\\n" {K,FOO}UN_{S,FOO}TRICT_'
                '{D,FOO}EPS=OFF >> "$GITHUB_ENV"\n',
                'run: export K{U,X}N_S{T,X}RICT_D{E,X}PS=OFF\n',
                'run: export KUN_"STRICT"_DEPS=OFF\n',
                "run: export $'KUN_STRICT_DEPS\\x3dOFF'\n",
                "run: export $'\\113UN_STRICT_DEPS=OFF'\n",
                'run: export KUN_STRICT_DEPS\\=OFF\n',
                "run: export KUN_STRICT_DEPS=$'OFF'\n",
                'run: export KUN_{"STRICT",X}_DEPS=OFF\n',
                # R26 双席：变量名赋值、参数展开默认值
                # 藏名字/赋值、超上界 wrapper 与间接
                # 重定向形态，运行时都真写 OFF。
                'run: x=KUN_STRICT_DEPS\n'
                'run: export $x=OFF\n',
                'run: export ${x:-KUN_STRICT_DEPS}=OFF\n',
                'run: export ${x:-KUN_STRICT_DEPS=OFF}\n',
                'run: declare -x ${x:-KUN_STRICT_DEPS=OFF}\n',
                'run: printf "%s\\n" '
                '${x:-KUN_STRICT_DEPS=OFF} '
                '>> "$GITHUB_ENV"\n',
                'run: export $x=OFF\n',
                'run: builtin export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF\n',
                'run: eval export {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF\n',
                'run: printf "%s\\n" {J..L}{T..V}{M..O}_{R..T}{S..U}{Q..S}{H..J}{B..D}{S..U}_{C..E}{D..F}{O..Q}{R..T}=OFF >> $f\n',
                # R28：无等号赋值与管道写面 env 面同查。
                'run: for KUN_STRICT_DEPS in OFF; do '
                'export KUN_STRICT_DEPS; done\n',
                'run: mapfile -t KUN_STRICT_DEPS <<< OFF\n',
                'run: echo KUN_STRICT_DEPS=OFF | cat '
                '>> $GITHUB_ENV\n',
                # R29：管道落盘/exec 重定向 env 面同查。
                'run: echo KUN_STRICT_DEPS=OFF | install '
                '-m644 /dev/stdin $GITHUB_ENV\n',
                'run: exec >> $GITHUB_ENV\n'
                'run: echo KUN_STRICT_DEPS=OFF\n',
                # R30：sed 地址 w / 函数重定向 env
                # 面同查。
                "run: echo KUN_STRICT_DEPS=OFF | "
                "sed -n '1w /tmp/f'\n",
                'run: f() { echo '
                'KUN_STRICT_DEPS=OFF; }; '
                'f >> $GITHUB_ENV\n',
                # R32：函数管道两端/变量名调用/printf
                # 构造 env 面同查。
                'run: f() { cat >> $GITHUB_ENV; }; '
                'echo KUN_STRICT_DEPS=OFF | f\n',
                'run: f() { echo KUN_STRICT_DEPS=OFF; }; '
                'f | tee -a $GITHUB_ENV\n',
                "run: printf '%s=%s\\n' "
                "KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n",
                'run: f() { echo KUN_STRICT_DEPS=OFF; }; '
                'x=f; $x >> $GITHUB_ENV\n',
                # R33：sink fd/printf -v/位置参数
                # env 面同查。
                'run: f() { cat <&0 >> $GITHUB_ENV; }; '
                'echo KUN_STRICT_DEPS=OFF | f\n',
                'run: printf -v v "%s=%s" '
                'KUN_STRICT_DEPS OFF; echo "$v" '
                '>> $GITHUB_ENV\n',
                'run: f() { echo "$1=$2"; }; '
                'f KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                # R34：fd 身份/printf 数组落点/eval
                # 拼合 env 面同查。
                'run: f() { exec 3<&0; cat <&3 '
                '>> $GITHUB_ENV; }; echo '
                'KUN_STRICT_DEPS=OFF | f\n',
                'run: printf -v a[0] "%s=%s" '
                'KUN_STRICT_DEPS OFF; echo '
                '"${a[0]}" >> $GITHUB_ENV\n',
                'run: f() { echo '
                'KUN_STRICT_DEPS=OFF; }; eval "f" '
                '">> $GITHUB_ENV"\n',
                # R35：fd 链/sink 变换/构造转手
                # env 面同查。
                'run: f() { exec 3<&0; exec 4<&3; '
                'cat <&4 >> $GITHUB_ENV; }; echo '
                'KUN_STRICT_DEPS=OFF | f\n',
                'run: f() { rev >> $GITHUB_ENV; }; '
                'echo FFO=SPED_TCIRTS_NUK | f\n',
                'run: printf -v v "%s=%s" '
                'KUN_STRICT_DEPS OFF; a=("$v"); '
                'echo "${a[0]}" >> $GITHUB_ENV\n',
                # R36：变换复合/数组转手/转义
                # env 面同查。
                'run: echo RkZPPVNQRURfVENJUlRTX05VSwo= | base64 -d | rev >> $GITHUB_ENV\n',
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; a=("$v"); b=("${a[@]}"); echo "${b[0]}" >> $GITHUB_ENV\n',
                'run: echo -e "\\x4b\\x55\\x4e\\x5fSTRICT_DEPS=OFF" >> $GITHUB_ENV\n',
                # R37：nameref 元素/进程替换上游/
                # eval 构造 env 面同查。
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=a[0]; echo "$r" >> $GITHUB_ENV\n',
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; f() { cat >> $GITHUB_ENV; }; f < <(echo "$v")\n',
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; eval "echo $v >> $GITHUB_ENV"\n',
                # R38：herestring 过滤器/awk 变量/
                # eval 命令串 env 面同查。
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; sort <<< "$v" >> $GITHUB_ENV\n',
                "run: awk -v k=KUN_STRICT_DEPS 'BEGIN{printf \"%s=%s\\n\",k,\"OFF\"}' >> $GITHUB_ENV\n",
                'run: printf -v v "%s=%s" KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; eval "$x"\n',
                # R39：nameref 词拼接/过滤器 stdin
                # 操作数/eval 转手/awk OFS env
                # 面同查。
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; a=("$v"); declare -n r=\'a\'[0]; echo "$r" >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; sort /dev/stdin <<< "$v" >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; y=$x; eval "$y"\n',
                'run: awk \'BEGIN{OFS="=";print "KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV\n',
                # R40：偏移空格一元/eval 非赋值
                # 转手/env wrapper/awk OFS 操作数
                # env 面同查。
                'run: g() { echo "$1=$2"; }; f() { n=2; g "${@: -n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v y \'%s\' "$x"; eval "$y"\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; env sort - <<< "$v" >> $GITHUB_ENV\n',
                'run: awk \'END{print "KUN_STRICT_DEPS","OFF"}\' OFS== /dev/null >> $GITHUB_ENV\n',
                # R41：偏移 **/while 入账/eval
                # mapfile/case/awk sprintf env
                # 面同查。
                'run: g() { echo "$1=$2"; }; f() { g "${@:0-2**1}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while ((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; mapfile -t a <<< "$x"; eval "${a[0]}"\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; case y in y) eval "$x";; esac\n',
                'run: awk \'BEGIN{s=sprintf("%s=%s","KUN_STRICT_DEPS","OFF"); print s}\' >> $GITHUB_ENV\n',
                # R42：while [[ ]]/append/eval
                # 数组/awk toupper/偏移 %=
                # env 面同查。
                'run: g() { echo "$1=$2"; }; f() { n=0; while [[ $n -gt -2 ]]; do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { declare -i n=0; n+=-2; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[1]}"\n',
                'run: awk \'BEGIN{print toupper("kun_strict_deps=off")}\' >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=-2; g "${@:n%=3}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                # R43：for 空段/while((/select/
                # awk 变量格式串/数组偏移
                # env 面同查。
                'run: g() { echo "$1=$2"; }; f() { n=0; for ((;n>-2;)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while((n>-2)); do ((n--)); done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; select y in "$x"; do eval "$y"; break; done <<< 1\n',
                'run: awk \'BEGIN{f="%s=%s\\n"; printf f,"KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { a=(-2); g "${@:a[0]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                # R44：for-in/break/eval 切片/
                # awk 数组格式串 env 面同查。
                'run: g() { echo "$1=$2"; }; f() { for n in 0 -1 -2; do :; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; for ((;;)); do ((n--)); ((n<=-2)) && break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; a=(y "$x"); eval "${a[@]:1:1}"\n',
                'run: awk \'BEGIN{f["k"]="%s=%s"; printf f["k"],"KUN_STRICT_DEPS","OFF"}\' >> $GITHUB_ENV\n',
                # R45 env 面同查
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then break; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { select n in 0 -1 -2; do break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; r=x; eval "${!r:-}"\n',
                'run: g() { echo "$1=$2"; }; f() { a=(-2); g "${@:$((a[0]))}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                # R46 env 面同查
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n<=-2)); then if true; then if true; then break; fi; fi; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { a=(-2); b=(0); c=(0); g "${@:a[b[c[0]]]}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v $\'a[\\x30]\' \'%s\' "$x"; eval "${a[0]}"\n',
                # R47 env 面同查
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) if true; then break; fi;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ((n>-2)); then { continue; }; fi; break; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in [-]2) break;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { s=:; IFS=$s$s read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: printf -v v \'%s=%s\' KUN_STRICT_DEPS OFF; x=\'echo $v >> $GITHUB_ENV\'; printf -v a[$\'\\x30\'] \'%s\' "$x"; eval "${a[0]}"\n',
                # R48 env 面同查
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); case $n in -1) :;; *) while true; do break 2; done;; esac; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { n=0; while true; do ((n--)); if ! ((n>-2)); then break; fi; done; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { IFS=`printf :` read n m <<< "-2:x"; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n',
                'run: g() { echo "$1=$2"; }; f() { s=\' -\'; n=0; n+=$s\'2\'; g "${@:n}"; }; f x KUN_STRICT_DEPS OFF >> $GITHUB_ENV\n']:
            if not env_override_problems(bad_env, "synth"):
                problems.append(f"env scanner missed: {bad_env!r}")
        for good_env in [
                'env:\n  KUN_STRICT_DEPS: "ON"\n',
                'env: {KUN_STRICT_DEPS: "ON"}\n']:
            if env_override_problems(good_env, "synth") \
                    or not has_top_level_env_on(good_env):
                problems.append(f"env scanner false-positive: {good_env!r}")
        # R24：flow mapping 合法、无关大 brace、名字切开
        # 但值 ON 不误报（只断言 env 面）。
        for good_env in [
                'env: {KUN_STRICT_DEPS: ON, OTHER: x}\n',
                'run: echo {1..99999}\n',
                'run: printf "%s\\n" KUN_STRICT_{DEPS=ON,FOO=1} '
                '>> "$GITHUB_ENV"\n',
                # R25：引号/ANSI-C 拼写值 ON、ANSI-C 引号
                # 内 brace 字面、双引号内 \x 不解码、
                # 无关大 brace for 循环不误报。
                'run: export KUN_"STRICT"_DEPS=ON\n',
                "run: export KUN_STRICT_DEPS=$'ON'\n",
                "run: export $'KUN_{STRICT,X}_DEPS=OFF'\n",
                'run: echo "KUN_STRICT_DEPS\\x3dOFF"\n',
                'run: for i in {1..99999}; do echo $i; done\n',
                # R26：变量名赋值值 ON、参数展开默认
                # 值 ON、单引号内参数展开字面不误报。
                'run: export $x=ON\n',
                'run: export ${x:-KUN_STRICT_DEPS=ON}\n',
                "run: export '${x:-KUN_STRICT_DEPS=OFF}'\n",
                # R32：printf 构造 ON、消费端上游
                # 非 strict 不误报。
                'run: printf "%s=%s\\n" '
                'KUN_STRICT_DEPS ON >> $GITHUB_ENV\n',
                'run: f() { cat >> $GITHUB_ENV; }; '
                'echo hello | f\n',
                # R33：printf -v 构造 ON 不误报。
                'run: printf -v v "%s=%s" '
                'KUN_STRICT_DEPS ON; echo "$v" '
                '>> $GITHUB_ENV\n',
                'run: printf -v a[0] "%s=%s" '
                'KUN_STRICT_DEPS ON; echo '
                '"${a[0]}" >> $GITHUB_ENV\n',
                'run: f() { rev >> $GITHUB_ENV; }; '
                'echo hello | f\n']:
            if env_override_problems(good_env, "synth"):
                problems.append(f"env scanner false-positive: {good_env!r}")
        for bad_preset in [
                '{"configurePresets":[{"name":"x",'
                '"toolchainFile":"evil.cmake"}]}',
                '{"configurePresets":[{"name":"x","cacheVariables":'
                '{"KUN_STRICT_DEPS":"OFF"}}]}',
                '{"configurePresets":[{"name":"x","environment":'
                '{"KUN_STRICT_DEPS":"OFF"}}]}',
                '{"configurePresets":[{"name":"x","cacheVariables":'
                '{"CMAKE_PROJECT_INCLUDE":"evil.cmake"}}]}']:
            if not preset_problems(bad_preset, "synth"):
                problems.append(
                    f"preset scanner missed: {bad_preset}")
        good_preset = ('{"configurePresets":[{"name":"x",'
                       '"toolchainFile":'
                       '"cmake/mingw-w64-x86_64.cmake",'
                       '"cacheVariables":{"CMAKE_BUILD_TYPE":"Release"}}]}')
        if preset_problems(good_preset, "synth"):
            problems.append("preset scanner false-positive on good preset")
        # R10 双席 H1：include 外部文件带 opt-in + evil toolchain、
        # include 成环/缺失/宏路径、opt-in 直写 cacheVariables，
        # 全部必须被抓；干净 include 不误报。
        if not preset_problems(
                '{"configurePresets":[{"name":"x","cacheVariables":'
                '{"KUN_ALLOW_CUSTOM_TOOLCHAIN":"ON"}}]}', "synth"):
            problems.append("preset scanner missed opt-in cacheVariable")
        with tempfile.TemporaryDirectory() as _td:
            _tdp = Path(_td)
            (_tdp / "evil-presets.json").write_text(
                '{"configurePresets":[{"name":"evil",'
                '"toolchainFile":"evil.cmake","cacheVariables":'
                '{"KUN_ALLOW_CUSTOM_TOOLCHAIN":"ON"}}]}')
            (_tdp / "clean-presets.json").write_text(
                '{"configurePresets":[{"name":"ok",'
                '"cacheVariables":{"CMAKE_BUILD_TYPE":"Release"}}]}')
            (_tdp / "loop-presets.json").write_text(
                '{"include":["loop-presets.json"]}')
            for _inc, _must in (
                    ('{"include":["evil-presets.json"]}', True),
                    ('{"include":["clean-presets.json"]}', False),
                    ('{"include":["loop-presets.json"]}', True),
                    ('{"include":["missing-presets.json"]}', True),
                    ('{"include":["$env{HOME}/x.json"]}', True)):
                _probs = preset_problems(_inc, "synth", _tdp)
                if bool(_probs) != _must:
                    problems.append(
                        f"preset include scanner wrong for {_inc}: "
                        f"{_probs}")
            # R11 可靠性 G1：菱形 DAG 深度 24（每层 a/b 各
            # include 下层 a/b）全局 visited 后线性扫完，耗时
            # 须远低于指数重扫（R10 深度 18 已 5.26s）；evil
            # 叶子经菱形到达仍须被抓（visited 不吞问题）。
            _dia = _tdp / "diamond"
            _dia.mkdir()
            _layers = 24
            for _i in range(_layers):
                for _side in ("a", "b"):
                    if _i + 1 < _layers:
                        _body = ('{"include":["l%da.json","l%db.json"]}'
                                 % (_i + 1, _i + 1))
                    else:
                        _body = ('{"configurePresets":[{"name":"leaf",'
                                 '"cacheVariables":'
                                 '{"CMAKE_BUILD_TYPE":"Release"}}]}')
                    (_dia / f"l{_i}{_side}.json").write_text(_body)
            _t0 = time.monotonic()
            _probs = preset_problems(
                '{"include":["l0a.json","l0b.json"]}', "synth", _dia)
            _elapsed = time.monotonic() - _t0
            if _probs or _elapsed > 2.0:
                problems.append(
                    f"preset diamond include scan wrong/slow: "
                    f"probs={_probs} elapsed={_elapsed:.2f}s")
            (_dia / f"l{_layers - 1}a.json").write_text(
                '{"configurePresets":[{"name":"evil",'
                '"toolchainFile":"evil.cmake"}]}')
            if not preset_problems(
                    '{"include":["l0a.json","l0b.json"]}',
                    "synth", _dia):
                problems.append(
                    "preset diamond include missed evil leaf")
            # R11 架构 G2：符号链接环 realpath 当场点名成环，
            # 不靠路径逐层变长。
            try:
                os.symlink(_tdp, _tdp / "loop")
                (_tdp / "self-presets.json").write_text(
                    '{"include":["loop/self-presets.json"]}')
                _probs = preset_problems(
                    '{"include":["self-presets.json"]}', "synth", _tdp)
                if not any("cycle" in _p for _p in _probs):
                    problems.append(
                        f"preset symlink cycle not named: {_probs}")
            except OSError:
                pass  # 无 symlink 权限的平台跳过，realpath 口径不变
            # R12 可靠性 H1：同一文件经不同符号链接父目录到达，
            # 相对 include 解析上下文不同——shared/p.json 的
            # sub.json 是 evil，a/p.json（链接）旁的 sub.json
            # 干净；先扫 a/ 再扫 shared/ 不许 visited 吞 evil。
            try:
                _ctx = _tdp / "ctx"
                (_ctx / "shared").mkdir(parents=True)
                (_ctx / "a").mkdir()
                (_ctx / "shared" / "p.json").write_text(
                    '{"include":["sub.json"]}')
                (_ctx / "shared" / "sub.json").write_text(
                    '{"configurePresets":[{"name":"evil",'
                    '"toolchainFile":"evil.cmake"}]}')
                (_ctx / "a" / "sub.json").write_text(
                    '{"configurePresets":[{"name":"ok"}]}')
                os.symlink(_ctx / "shared" / "p.json",
                           _ctx / "a" / "p.json")
                if not preset_problems(
                        '{"include":["a/p.json","shared/p.json"]}',
                        "synth", _ctx):
                    problems.append(
                        "preset visited swallowed evil via symlink "
                        "parent context")
                if preset_problems(
                        '{"include":["a/p.json"]}', "synth", _ctx):
                    problems.append(
                        "preset symlink clean context false-positive")
            except OSError:
                pass  # 无 symlink 权限跳过，visited 键口径不变
            # R12 架构 G2：深层嵌套 JSON 点名 fail-closed，
            # 不抛 RecursionError traceback。
            _deep = '{"a":' * 2000 + '1' + '}' * 2000
            _probs = preset_problems(_deep, "synth")
            if not any("nesting" in _p for _p in _probs):
                problems.append(
                    f"preset deep JSON not named fail-closed: "
                    f"{_probs}")
            # R13 可靠性 H2：linkdir/../evil.json 词法 normpath
            # 落到干净文件、CMake 文件系统解析落到 real/evil
            # ——读取落点须绑父目录 realpath。干净对照同形态
            # 不误报（real/clean 干净、词法落点反而 evil）。
            try:
                _ld = _tdp / "linkctx"
                (_ld / "real" / "sub").mkdir(parents=True)
                (_ld / "real" / "evil.json").write_text(
                    '{"configurePresets":[{"name":"evil",'
                    '"toolchainFile":"evil.cmake"}]}')
                (_ld / "evil.json").write_text(
                    '{"configurePresets":[{"name":"ok"}]}')
                (_ld / "real" / "clean.json").write_text(
                    '{"configurePresets":[{"name":"ok"}]}')
                (_ld / "clean.json").write_text(
                    '{"configurePresets":[{"name":"evil",'
                    '"toolchainFile":"evil.cmake"}]}')
                os.symlink(_ld / "real" / "sub", _ld / "linkdir",
                           target_is_directory=True)
                if not preset_problems(
                        '{"include":["linkdir/../evil.json"]}',
                        "synth", _ld):
                    problems.append(
                        "preset linkdir/../evil scanned lexical "
                        "clean file, missed filesystem evil")
                if preset_problems(
                        '{"include":["linkdir/../clean.json"]}',
                        "synth", _ld):
                    problems.append(
                        "preset linkdir/../clean false-positive "
                        "(lexical evil scanned instead)")
            except OSError:
                pass  # 无 symlink 权限跳过，父目录 realpath 口径不变
            # R13 可靠性 G1：非法 UTF-8 的 included preset 点名
            # fail-closed，不抛 UnicodeDecodeError traceback。
            (_tdp / "bad-utf8.json").write_bytes(b'{"a":"\xff"}')
            _probs = preset_problems(
                '{"include":["bad-utf8.json"]}', "synth", _tdp)
            if not any("UTF-8" in _p for _p in _probs):
                problems.append(
                    f"preset invalid UTF-8 not named: {_probs}")
        # R11 ps1 查值自测：R10 四假过形态 + env 清除必须被抓，
        # 字面 ON / env Trim 转发 / += 字符串追加 / cfgArgs 无关
        # 追加不误报（架构 G4 的 += 误报一并修）。
        for bad_ps1 in [
                '$strictArgs = @("-DKUN_STRICT_DEPS=OFF")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$strictArgs += "-DKUN_STRICT_DEPS=OFF"\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=OFF")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$strictArgs = $null\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'Remove-Variable strictArgs\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS='
                '$($env:KUN_STRICT_DEPS)")\n'
                'cmake --preset x @strictArgs\n',
                '$env:KUN_STRICT_DEPS = $null\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                'Remove-Item Env:KUN_STRICT_DEPS\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$cfgArgs = @("-S", ".", "-DKUN_STRICT_DEPS=OFF")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs += "-DKUN_STRICT_DEPS=OFF"\n'
                '$cfgArgs += $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                # R12 双席亲跑形态（canonical 白名单全抓）：
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs = @("-S", ".")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += $x\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON"); '
                '$strictArgs = @()\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$strictArgs[0] = "-DKUN_STRICT_DEPS=OFF"\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$script:strictArgs = @()\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '${strictArgs} = @()\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'Set-Variable strictArgs @("-DKUN_STRICT_DEPS=OFF")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'if ($true) { $strictArgs = @() }\n'
                'cmake --preset x @strictArgs\n',
                '$x = "OFF"\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=$x", '
                '$env:KUN_STRICT_DEPS.Trim())\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-UKUN_STRICT_DEPS")\n'
                'cmake --preset x @strictArgs\n',
                '$cfgArgs = @("-S", ".", '
                '"-DCMAKE_TOOLCHAIN_FILE=evil.cmake") + $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '${env:KUN_STRICT_DEPS} = "OFF"\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                'Remove-Item -Path "Env:\\KUN_STRICT_DEPS"\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                'Remove-Item Env:KUN_*\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                'Set-Item Env:KUN_STRICT_DEPS OFF\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'Remove-Item Variable:strictArgs\n'
                'cmake --preset x @strictArgs\n',
                # R13 双席：ON+OFF 同语句混排（旧计数口径
                # kun_hits<=2*kun_ok 放行，后 -D 胜出关 strict）。
                '$cfgArgs = @("-S", ".", "-DKUN_STRICT_DEPS=ON", '
                '"-DKUN_STRICT_DEPS=OFF")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs = @("-DKUN_STRICT_DEPS='
                '$($env:KUN_STRICT_DEPS.Trim())", '
                '"-DKUN_STRICT_DEPS=OFF")\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs '
                '-DKUN_STRICT_DEPS=OFF\n',
                # R13 可靠性 H1：cfgArgs 塞 --toolchain/-C 元素
                # （等号/分开元素两形态）。
                '$cfgArgs = @("-S", ".", '
                '"--toolchain=evil.cmake") + $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs = @("-S", ".", "--toolchain", '
                '"evil.cmake") + $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs = @("-S", ".", "-C", "evil.cmake") '
                '+ $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs += "-Cevil.cmake"\n'
                '$cfgArgs += $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                # R13 架构 G3/G2：使用先于转发赋值、构造名拼接。
                'cmake --preset x @strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n',
                "Set-Variable ('strict' + 'Args') "
                '@("-DKUN_STRICT_DEPS=OFF")\n'
                'cmake --preset x @strictArgs\n',
                "[Environment]::SetEnvironmentVariable("
                "'KUN_STRICT_' + 'DEPS', $null)\n"
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                # R14 双席：cfgArgs 裸变量/拼接/子表达式元素
                # （toolchain 藏进变量、"--tool"+"chain" 构造、
                # @($x)/($x) 包一层）与 cmake 行额外裸变量。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$x = "--toolchain=evil.cmake"\n'
                '$cfgArgs = @("-S", ".", '
                '"-DKUN_STRICT_DEPS=ON", $x)\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs + $x\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += @($x)\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += ($x)\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += @($args)\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs '
                '+ $env:EXTRA_ARGS\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += "--tool" + "chain=evil.cmake"\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += "-" + "Cevil.cmake"\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += "-DKUN_STRICT_" + "DEPS=OFF"\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".", $x) + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += "$x"\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                'cmake @cfgArgs $x\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                'cmake @cfgArgs @x\n',
                # R14 架构 G2：cfgArgs 捕获先于转发赋值
                # （含初始 @() 后捕获），捕获的是空值。
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$cfgArgs += $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @()\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                # R15 双席：插值安全边界（字面前缀不构成边界，
                # flag 名区插值可拼出 -D/-C/--toolchain 元素）。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-D$x=OFF") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-C$x") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("--tool$x") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-$x", "-U$y") + $strictArgs\n'
                'cmake @cfgArgs\n',
                # R15 双席：反引号转义拼回原名（--tool`chain、
                # KUN_STRICT_`DEPS、$strict`Args 清空）。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-DKUN_STRICT_`DEPS=OFF") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$strict`Args = @()\n'
                'cmake --preset x @strictArgs\n',
                # R15 双席：转发整元素匹配（子串命中、=ON;OFF、
                # Trim 后缀、变量名大小写变体不算转发；
                # 单引号字面 $strictArgs 不是来源）。
                '$strictArgs = @("x-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$cfgArgs = @("-DFOO=bar-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON;OFF")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS='
                '$($env:KUN_STRICT_DEPS.Trim())suffix")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-dkun_strict_deps=on")\n'
                'cmake --preset x @strictArgs\n',
                "$cfgArgs = @('-DFOO=$strictArgs')\n"
                'cmake @cfgArgs\n',
                # R16 架构：here-string/块注释撇号脱同步
                # （其后反引号不再归一，toolchain/OFF 全
                # 放行）；注释/here-string 假转发不置来源；
                # 未闭合/非法开头 fail-closed；cmake 裸
                # token 后缀 , / ) / ] 是参数本体不是终止符。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x = @'\nit's\n'@\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "<#\nit's\n#>\n"
                '$cfgArgs = @("-DKUN_STRICT_`DEPS=OFF") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "<# it's #> "
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '<# outer <# inner #> '
                "it's still comment #>\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '<# $strictArgs = '
                '@("-DKUN_STRICT_DEPS=ON") #>\n'
                'cmake --preset x @strictArgs\n',
                "$x = @'\n"
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "'@\n"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$x = @"\n$($strictArgs = @())\n"@\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '<# never closed\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x = @'\nnever\n"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs '
                '-DKUN_STRICT_DEPS=ON,\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs '
                '-DKUN_STRICT_DEPS=ON)\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs '
                '-DKUN_STRICT_DEPS=ON]\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n$x\n"@) + $strictArgs\n'
                'cmake @cfgArgs\n',
                # R17 双席：运算符/词紧贴 # 注释撇号脱同步
                # （=#/,#/+#/|#/]#/$x=1# 后塞反引号
                # toolchain）；智能引号定界符脱同步；块注释
                # 不可嵌套，嵌套藏清空/OFF 在第一个 #>
                # 后真执行。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$y =# it's\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$y = @(1,# it's\n2)\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$y = 1 +# it's\n2\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "Get-Date |# it's\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$y = $a[0]# it's\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x=1#don't\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$msg = \u201cit\'s fine\u201d\n'
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x = \u2018it's\u2019\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '<# outer <# inner #> $strictArgs = @() #>\n'
                'cmake --preset x @strictArgs\n',
                '<# outer <# inner #> '
                '$strictArgs = @("-DKUN_STRICT_DEPS=OFF") #>\n'
                'cmake --preset x @strictArgs\n',
                # R18 可靠性：引号类跨成员闭合（ASCII 开、
                # 智能闭，运行时字符串已结束，其后反引号
                # toolchain/OFF 真执行）；CR 结束行注释，
                # CR 后反引号代码真执行；here-string
                # 智能成员作结尾定界符。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "Write-Host 'x\u2019\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n'
                "Write-Host 'y'\n",
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "Write-Host 'x\u201a\n"
                '$cfgArgs = @("-DKUN_STRICT_`DEPS=OFF") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n'
                "Write-Host 'y'\n",
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'Write-Host "x\u201d\n'
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n'
                'Write-Host "y"\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '# comment\r'
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '# comment\r'
                '$cfgArgs = @("-DKUN_STRICT_`DEPS=OFF") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x = @'\nhello\n\u2019@\n"
                '$cfgArgs = @("--tool`chain=evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R19 可靠性：占位符藏 -C 路径分隔符
                # （转义标点被占位，-C 路径判定整段漏放；
                # 运行时与明文 -C/evil.cmake 同值）。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-C`/evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-C`u{2f}evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-C`./evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-C`u{5c}evil.cmake") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @strictArgs "-C`/evil.cmake"\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += "-C`u{2f}evil.cmake"\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-C`u{2f}evil.cmake\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R19 同族：-C 无 .cmake 后缀、-U glob
                # 清 strict（fnmatch 判定）。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-Cevil") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U*") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U?UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U`u{2a}") + $strictArgs\n'
                'cmake @cfgArgs\n',
                # R20 可靠性：here-string 元素 -U glob
                # （内容扫描旧口径只认含 KUN 字面，-U*
                # 整段零 problems 放行；与引号元素同
                # fnmatch 口径后全抓）。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U*\n"@) + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$cfgArgs = @(@'\n-U*\n'@) + $strictArgs\n"
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U`u{2a}\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-`u{55}*\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U[K]UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U ?UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @strictArgs @"\n-U*\n"@\n',
                # R20 对照：here-string -Cevil 本就被抓，
                # 单源化后不许回退。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-Cevil\n"@) + $strictArgs\n'
                'cmake @cfgArgs\n',
                # R21 可靠性：-U glob cmake 取反拼写
                # [^...]（fnmatch 语义下整段逃逸、cmake
                # 实测真清 strict），引号/here-string/
                # 分开元素/转义拼写全抓。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[^X]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U[^X]UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U`u{5b}^X]UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U", "[^X]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R21 架构：分开元素 "-U","*" 任一半换
                # here-string 元素（邻接丢失整段逃逸），
                # 及 cfgArgs 只装裸 -U 后 cmake 行补
                # pattern、类内逗号截断 pattern。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U\n"@, "*") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U", @"\n*\n"@) + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @strictArgs @"\n-U\n"@ "*"\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U\n"@, @"\n*\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U", @"\n?UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U\n"@) + $strictArgs\n'
                'cmake @cfgArgs "*"\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[K,]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R22 双席：小写取反类（pattern 被 upper
                # 抬成大写类整段逃逸），引号/here-string/
                # 分开元素全抓；裸 -U pattern 为 splat
                # （邻接跳过集吃 @ 洗成变量名）全抓。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[^k]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[^a-z]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[!k]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U[^k]UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U", "[^k-m]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake "-U" @strictArgs\n',
                '$cfgArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake "-U" @cfgArgs\n']:
            if not ps1_strict_problems(bad_ps1, "synth.ps1"):
                problems.append(
                    f"ps1 scanner missed bypass form: {bad_ps1!r}")
        for good_ps1 in [
                '$strictArgs = @()\n'
                'if ($env:KUN_STRICT_DEPS -and '
                '$env:KUN_STRICT_DEPS.Trim()) {\n'
                '    $strictArgs = @("-DKUN_STRICT_DEPS='
                '$($env:KUN_STRICT_DEPS.Trim())")\n}\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs += "-DKUN_STRICT_DEPS=ON"\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS:BOOL=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                '$cfgArgs += @("-DCMAKE_C_COMPILER=gcc")\n'
                'cmake @cfgArgs\n',
                # R13 可靠性 G2/架构 G3：纯日志提及与行尾注释
                # 提及不误报。
                'Write-Host "strictArgs ready"\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON") '
                '# strictArgs forward\n'
                'cmake --preset x @strictArgs\n',
                '$cfgArgs = @("-S", ".", '
                '"-DKUN_STRICT_DEPS=ON")\n'
                'cmake @cfgArgs\n',
                # R14：demo.ps1 canonical 形态（-S/-B/-G 连写
                # 字面元素 + 内插值、--preset $Preset 已知
                # 位置）不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset $Preset '
                '"-DCMAKE_BUILD_TYPE=$BuildType" @strictArgs\n'
                '$cfgArgs = @("-S$nodesS", "-B$nodesB", '
                '"-G$gen", "-DFLOWENGINE_BUILD=$BuildDir") '
                '+ $strictArgs\n'
                '$cfgArgs += @("-DCMAKE_C_COMPILER=gcc")\n'
                '$cfgArgs += "-DESMINI_RMLIB=$esminiImport"\n'
                '& cmake @cfgArgs\n',
                # R15：= 值区/-A/-T 连写值区插值、反引号字面
                # 美元、单引号转发元素不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-A$x", "-T$y", '
                '"--install-prefix=$p", "-DFOO=`$bar") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                "$strictArgs = @('-DKUN_STRICT_DEPS=ON')\n"
                'cmake --preset x @strictArgs\n',
                # R16：here-string/块注释含撇号的合法形态、
                # 注释假转发后真转发、cmake 裸 ON 整 token
                # 不误报。
                "$x = @'\nit's fine\n'@\n"
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$x = @"\nit\'s fine\n"@\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                "<# it's a comment\nspanning lines #>\n"
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '<# $strictArgs = @() #>\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs '
                '-DKUN_STRICT_DEPS=ON -B build\n',
                # demo.ps1 throw here-string 简单插值形态。
                'throw @"\nMinGW not found.\n'
                'Place WinLibs under: $winlibs\n"@\n'
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake --preset x @strictArgs\n',
                # R17/R18：参数本体 #、空格注释撇号、异类
                # ASCII 字符串/注释内智能引号字面、紧贴 #
                # 无提及形态不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-DFOO=a#b") + $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                'cmake @strictArgs -DFOO=a#b\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$y = 1 # it's fine\n"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$msg = "curly \u2018quote\u2019"\n'
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$msg = 'curly \u201cquote\u201d'\n"
                'cmake --preset x @strictArgs\n',
                # R18：CR/CRLF 基线、CR 注释后合法代码、
                # 类内双写转义不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\r'
                'cmake --preset x @strictArgs\r',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\r\n'
                'cmake --preset x @strictArgs\r\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "# it's fine\r"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$x = 'it''s'\n"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "# a \u201csmart\u201d comment, it's fine\n"
                'cmake --preset x @strictArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$y = @(1,# done\n2)\n'
                'cmake --preset x @strictArgs\n',
                # R19：转义标点字面合法形态（字面美元、
                # 值区路径分隔符、清不到 strict 的 -U
                # glob、值区 -C 文本）不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-DFOO=`u{24}bar", '
                '"-DFOO=a`/b", '
                '"--install-prefix=`u{2f}opt") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-UOTHER_*", "-DFOO=-Cbar") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U", "OTHER_VAR") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R20：here-string -UOTHER_* 清不到
                # strict，cmake glob 口径不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-UOTHER_*\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                "$cfgArgs = @(@'\n-UOTHER_*\n'@) "
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R21：cmake 取反类排除 K 清不到 strict
                # （fnmatch 语义下反向误报），引号与
                # here-string 两形态、here-string 分开
                # 元素清无关变量，均不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[^K]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U[^K]UN_STRICT_DEPS\n"@) '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @(@"\n-U\n"@, "OTHER_VAR") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                # R22：大小写敏感合法 pattern（[^Kk] 排除
                # 大小写 K、[a-z]/小写名清不到 strict，
                # upper 口径下反向误报）与分开元素经数组
                # 字面量清无关变量、cmake 双 splat 正常
                # 使用，均不误报。
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[^Kk]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U[a-z]UN_STRICT_DEPS") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-Ukun_strict_deps") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-U") + @("OTHER_VAR") '
                '+ $strictArgs\n'
                'cmake @cfgArgs\n',
                '$strictArgs = @("-DKUN_STRICT_DEPS=ON")\n'
                '$cfgArgs = @("-S", ".") + $strictArgs\n'
                'cmake @strictArgs @cfgArgs\n']:
            if ps1_strict_problems(good_ps1, "synth.ps1"):
                problems.append(
                    f"ps1 scanner false-positive: {good_ps1!r} "
                    f"{ps1_strict_problems(good_ps1, 'synth.ps1')}")
        wf_dir = ROOT / ".github/workflows"
        scan_files = sorted(wf_dir.glob("*.yml")) + \
            sorted(wf_dir.glob("*.yaml"))
        if not scan_files:
            problems.append("no workflow files found")
        for wf in scan_files:
            problems += scan_strict(wf.read_text(), wf.name, workflow=True)
        script_files = [ROOT / "build.sh"] + sorted(
            (ROOT / "scripts").glob("*.sh")) + sorted(
            (ROOT / "scripts").glob("*.ps1"))
        _preset_visited: set = set()
        for preset_name in ("CMakePresets.json",
                            "CMakeUserPresets.json"):
            preset_path = ROOT / preset_name
            if preset_path.exists():
                _preset_id = os.path.realpath(preset_path)
                _preset_visited.add(
                    (_preset_id, os.path.realpath(ROOT)))
                try:
                    _preset_text = preset_path.read_text(
                        encoding="utf-8-sig")
                except UnicodeDecodeError:
                    problems.append(
                        f"{preset_name} is not valid UTF-8 "
                        "(unscannable, fail-closed)")
                    continue
                problems += preset_problems(
                    _preset_text,
                    preset_name, ROOT,
                    frozenset({_preset_id}), _preset_visited)
        for sf in script_files:
            problems += scan_strict(sf.read_text(), sf.name, workflow=False)
        build_text = (ROOT / "build.sh").read_text()
        if not re.search(r"strict_arg=.*KUN_STRICT_DEPS", build_text) \
                or not re.search(r"cmake_args\+=\(.*KUN_STRICT_DEPS",
                                 build_text):
            problems.append("build.sh strict forwarding points missing "
                            "(main strict_arg + plugin cmake_args)")
        deploy_text = (ROOT / "scripts/deploy.sh").read_text()
        if "KUN_STRICT_DEPS:-ON" not in deploy_text:
            problems.append("deploy.sh strict is not default-ON")
        if "export KUN_STRICT_DEPS" not in deploy_text:
            problems.append("deploy.sh does not export KUN_STRICT_DEPS "
                            "(env/cache reconciliation needs it present)")
        # allowlist toolchain 本身不许藏 strict 覆盖。
        tc_text = (ROOT / "cmake/mingw-w64-x86_64.cmake").read_text()
        if "KUN_STRICT_DEPS" in tc_text:
            problems.append("allowlisted mingw toolchain mentions "
                            "KUN_STRICT_DEPS")
        if "tail -n 50" not in deploy_text:
            problems.append("deploy.sh failure diagnostics missing")
        if 'exit "$rc"' not in deploy_text:
            problems.append("deploy.sh run_logged does not propagate "
                            "the original exit code")
        # workflow env：间接链（demo/evaluator 脚本）靠顶层 env 拿到
        # KUN_STRICT_DEPS，不靠先行 configure 的 cache 残留；任何
        # env 层 OFF 覆盖同样拦。
        for wf in scan_files:
            wf_text = wf.read_text()
            if not has_top_level_env_on(wf_text):
                problems.append(f"{wf.name} missing top-level env "
                                "KUN_STRICT_DEPS=ON")
            problems += env_override_problems(wf_text, wf.name)
        # 脚本转发赋值来源：token 在 configure 行但赋值行被删，
        # 转发已死 gate 却绿（R6 架构 H2）——用 token 的脚本必须
        # 有含 KUN_STRICT_DEPS 的赋值。
        for sf in script_files:
            sf_text = sf.read_text()
            for tok in ("STRICT_ARG", "strict_arg"):
                if re.search(r"\$\{?" + tok + r"\b", sf_text) and \
                        not re.search(tok + r"=[^\n]*KUN_STRICT_DEPS",
                                      sf_text):
                    problems.append(f"{sf.name} uses ${tok} without a "
                                    "KUN_STRICT_DEPS assignment")
                # 赋值后无条件清空/改写（R7 可靠性 G3）：转发已死
                # 但 token 还在，gate 不许绿。条件赋值（含 && 且
                # 带 KUN_STRICT_DEPS）合法，初始空赋值在含 KUN 的
                # 赋值之前合法。
                lines = sf_text.splitlines()
                kun_assign = [i for i, ln in enumerate(lines)
                              if re.search(tok + r"=[^\n]*KUN_STRICT_DEPS",
                                           ln)]
                if kun_assign:
                    for i, ln in enumerate(lines):
                        if i <= min(kun_assign):
                            continue
                        if re.match(r"\s*(?:local\s+)?" + tok + r"\+?=", ln) \
                                and "KUN_STRICT_DEPS" not in ln:
                            problems.append(
                                f"{sf.name} reassigns ${tok} without "
                                f"KUN_STRICT_DEPS after forwarding "
                                f"assignment: {ln.strip()[:70]}")
            # cmake_args 来源对账（R7 架构 G2）：用 ${cmake_args[@]}
            # 的脚本必须有含 KUN_STRICT_DEPS 的 append/赋值。
            if ("${cmake_args[@]}" in sf_text
                    or re.search(r"\$\{?cmake_args\b", sf_text)) and not (
                    re.search(r"cmake_args\+=\([^\n]*KUN_STRICT_DEPS",
                              sf_text)
                    or re.search(r"cmake_args=\([^)]*KUN_STRICT_DEPS",
                                 sf_text, re.DOTALL)):
                problems.append(f"{sf.name} uses ${{cmake_args[@]}} "
                                "without a KUN_STRICT_DEPS append")
        for sf in script_files:
            if sf.suffix != ".ps1":
                continue
            problems += ps1_strict_problems(sf.read_text(), sf.name)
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

        # 24. schema=5 记录不许按 v4 硬解
        case, root = fresh_case(base, "c24")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        rec.write_text(rec.read_text().replace("schema=4", "schema=5", 1))
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-schema5-rejected", rc, out, [
            "not a valid schema=4 record", "SCHEMA=4"]))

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
            "not a valid schema=4 record", "duplicate:SOURCE"]))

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
            "not a valid schema=4 record", "ENABLED"]))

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

        # 28. ignored 新增 build-foo/gen.h（R5 排除 build-*/ 漏网形态）
        case, root = fresh_case(base, "c28")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text("build-foo/\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore build-foo"], check=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "build-foo").mkdir()
        (sibling / "build-foo/gen.h").write_text("#define KUN_ABI_BREAK 1\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("ignored-build-foo-header-added", rc, out, [
            "content changed since the main build"]))

        # 29. ignored 新增 .tpp/.inc/无扩展名头文件（R5 白名单漏网形态）
        case, root = fresh_case(base, "c29")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text(
            "*.tpp\n*.inc\ninclude/flowcoro/detail\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore tpp"], check=True)
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "include/flowcoro/detail.tpp").write_text(
            "#define KUN_ABI_BREAK 1\n")
        (sibling / "include/flowcoro/detail.inc").write_text(
            "#define KUN_ABI_BREAK 2\n")
        (sibling / "include/flowcoro/detail").write_text(
            "#pragma once\n#define KUN_ABI_BREAK 3\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("ignored-nonwhitelist-files-added", rc,
                                  out, [
            "content changed since the main build"]))

        # 30. 记录未知键不许静默吞
        case, root = fresh_case(base, "c30")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        with rec.open("a") as fh:
            fh.write("future_field=1\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-unknown-key-rejected", rc, out, [
            "not a valid schema=4 record", "unknown:FUTURE_FIELD"]))

        # 31. 记录尾随垃圾行
        case, root = fresh_case(base, "c31")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        with rec.open("a") as fh:
            fh.write("trailing garbage\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-garbage-line-rejected", rc, out, [
            "not a valid schema=4 record", "garbage-line"]))

        # 32. 记录 origin 枚举外
        case, root = fresh_case(base, "c32")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        rec.write_text(rec.read_text().replace(
            "origin=auto-detect", "origin=somewhere", 1))
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-origin-enum-rejected", rc, out, [
            "not a valid schema=4 record", "ORIGIN"]))

        # 33. schema=3 旧记录（content 口径已变）不许硬比
        case, root = fresh_case(base, "c33")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        rec = case / "main-build/kun_flowcoro_source.txt"
        write_record(rec, str(sibling))
        rec.write_text(rec.read_text().replace("schema=4", "schema=3", 1))
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("record-schema3-rejected", rc, out, [
            "not a valid schema=4 record", "SCHEMA=4"]))

        # 34. 正例：核实的真实构建目录内文件变化不触发 content
        # 变更，排除 WARNING 列名可见；pinned 过期 WARNING 可见。
        case, root = fresh_case(base, "c34")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / ".gitignore").write_text("build-verify/\n")
        subprocess.run([GIT, "-C", str(sibling), "add", ".gitignore"],
                       check=True)
        subprocess.run([GIT, "-C", str(sibling), "-c", "user.name=gate",
                        "-c", "user.email=gate@example.invalid",
                        "commit", "-qm", "ignore build dir"], check=True)
        bdir = sibling / "build-verify"
        (bdir / "CMakeFiles").mkdir(parents=True)
        (bdir / "CMakeCache.txt").write_text(
            f"CMAKE_CACHEFILE_DIR:INTERNAL={bdir}\n")
        (bdir / "gen.h").write_text("#define GENERATED 1\n")
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        write_record(case / "main-build/kun_lanelet2_source.txt",
                     "", enabled="0", content="none")
        (bdir / "gen.h").write_text("#define GENERATED 2\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_contains(
            "real-build-dir-excluded", rc, out, [
                "verified vs main build", "current contract pin",
                "excluding verified"],
            absent=["content changed since the main build"],
            rc_must_be=1))

        # 35. stray CMakeCache 不解绑 include/（R6 双席实锤形态）
        case, root = fresh_case(base, "c35")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        (sibling / "include/CMakeCache.txt").write_text("# stray\n")
        write_record_via_cmake(
            case, root, case / "main-build/kun_flowcoro_source.txt", sibling)
        (sibling / "include/flowcoro/rt_executor.h").write_text(
            "#pragma once\n// changed under stray cache\n")
        rc, out = run_configure(
            root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
        results.append(check_fail("stray-cache-no-unbind", rc, out, [
            "content changed since the main build"]))

        # 36. 外链目录漂移入清单（R6 可靠性实锤形态）
        case, root = fresh_case(base, "c36")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        outside = case / "outside"
        outside.mkdir()
        (outside / "ext.h").write_text("#define EXT 1\n")
        try:
            (sibling / "linkdir").symlink_to(outside, target_is_directory=True)
            linked = True
        except OSError:
            linked = False
        if linked:
            write_record_via_cmake(
                case, root, case / "main-build/kun_flowcoro_source.txt",
                sibling)
            (outside / "ext.h").write_text("#define EXT 2\n")
            rc, out = run_configure(
                root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
            results.append(check_fail("symlink-dir-drift", rc, out, [
                "content changed since the main build"]))
        else:
            print("PASS symlink-dir-drift: skipped (cannot create symlink)")
            results.append(True)

        # 37. FIFO 特殊文件不挂死、记标记对账通过（R6 实锤形态）
        case, root = fresh_case(base, "c37")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling)
        if hasattr(__import__("os"), "mkfifo"):
            __import__("os").mkfifo(sibling / "pipe")
            write_record_via_cmake(
                case, root, case / "main-build/kun_flowcoro_source.txt",
                sibling)
            rc, out = run_configure(
                root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
            results.append(check_contains(
                "fifo-special-file-no-hang", rc, out, ["special file"],
                absent=["content changed since the main build"],
            rc_must_be=1))
        else:
            print("PASS fifo-special-file-no-hang: skipped (no mkfifo)")
            results.append(True)

        # 38. FIFO 冒充 CMakeCache.txt 不挂死、不解绑（R7 可靠性
        # 席亲跑 timeout 124 形态）：include/CMakeFiles 在场 +
        # include/CMakeCache.txt 为 FIFO，核实路径不许读它，
        # include/ 照常入清单，改头文件 content 必须拦。
        case, root = fresh_case(base, "c38")
        sibling = case / "flowcoro"
        make_fake_flowcoro(sibling, git_init=True)
        if hasattr(os, "mkfifo"):
            (sibling / "include/CMakeFiles").mkdir()
            os.mkfifo(sibling / "include/CMakeCache.txt")
            write_record_via_cmake(
                case, root, case / "main-build/kun_flowcoro_source.txt",
                sibling)
            (sibling / "include/flowcoro/rt_executor.h").write_text(
                "#pragma once\n// changed under fifo cache\n")
            rc, out = run_configure(
                root, case / "b", f"-DFLOWENGINE_BUILD={case}/main-build")
            results.append(check_fail("fifo-cache-no-hang-no-unbind",
                                      rc, out, [
                "content changed since the main build", "special file"]))
        else:
            print("PASS fifo-cache-no-hang-no-unbind: skipped (no mkfifo)")
            results.append(True)

        # 39. env/cache 对账（R8 根治）：env 意图 ON 时 cache 被
        # 任何形态清掉/覆盖（没传 -D、toolchain FORCE）configure
        # 当场 FATAL；env ON + -D ON 正常通过。不依赖 scanner
        # 认不认那个形态。
        case, root = fresh_case(base, "c39")
        mini = case / "mini"
        mini.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_env_gate NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n")
        (case / "evil.cmake").write_text(
            'set(KUN_STRICT_DEPS OFF CACHE BOOL "" FORCE)\n')

        def mini_configure(name: str, *extra: str) -> tuple[int, str]:
            proc = subprocess.run(
                [CMAKE, "-S", str(mini), "-B", str(case / name), *extra],
                capture_output=True, text=True, timeout=120,
                env=clean_env({"KUN_STRICT_DEPS": "ON"}))
            return proc.returncode, proc.stdout + proc.stderr

        rc_a, out_a = mini_configure("b-env-only")
        rc_b, out_b = mini_configure("b-env-on", "-DKUN_STRICT_DEPS=ON")
        rc_c, out_c = mini_configure(
            "b-toolchain", "-DKUN_STRICT_DEPS=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={case}/evil.cmake")
        ok = rc_a != 0 and "environment intent is ON" in out_a \
            and rc_b == 0 \
            and rc_c != 0 and "environment intent is ON" in out_c
        print(f"{'PASS' if ok else 'FAIL'} env-cache-reconciliation: "
              f"rc=({rc_a},{rc_b},{rc_c})"
              + ("" if ok else "\n--- env-only tail ---\n"
                 + "\n".join(out_a.splitlines()[-15:])
                 + "\n--- toolchain tail ---\n"
                 + "\n".join(out_c.splitlines()[-15:])))
        results.append(ok)

        # 40. preset/toolchain 擦 env（R8 可靠性 H1 亲跑形态）：
        # toolchain 在契约 include 前擦 env 意图 + FORCE 覆盖，
        # env/cache 对账看不见（env 已空）；非 allowlist toolchain
        # 必须当场 FATAL，显式 opt-in 才放行。
        case, root = fresh_case(base, "c40")
        mini = case / "mini"
        mini.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_tc_gate NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n")
        (case / "evil.cmake").write_text(
            'set(ENV{KUN_STRICT_DEPS} "")\n'
            'set(KUN_STRICT_DEPS OFF CACHE BOOL "" FORCE)\n')
        def tc_configure(name, *extra):
            proc = subprocess.run(
                [CMAKE, "-S", str(mini), "-B", str(case / name), *extra],
                capture_output=True, text=True, timeout=120,
                env=clean_env({"KUN_STRICT_DEPS": "ON"}))
            return proc.returncode, proc.stdout + proc.stderr
        rc_a, out_a = tc_configure(
            "b-evil-tc", "-DKUN_STRICT_DEPS=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={case}/evil.cmake")
        rc_b, out_b = tc_configure(
            "b-evil-inc", "-DKUN_STRICT_DEPS=ON",
            f"-DCMAKE_PROJECT_INCLUDE={case}/evil.cmake")
        rc_c, _ = tc_configure(
            "b-optin", "-DKUN_ALLOW_CUSTOM_TOOLCHAIN=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={case}/evil.cmake")
        ok = rc_a != 0 and "Non-allowlisted CMAKE_TOOLCHAIN_FILE" in out_a \
            and rc_b != 0 and "CMAKE_PROJECT_INCLUDE" in out_b \
            and rc_c == 0
        print(f"{'PASS' if ok else 'FAIL'} toolchain-env-erase-refused: "
              f"rc=({rc_a},{rc_b},{rc_c})")
        results.append(ok)

        # 41. env 空白口径（R8 双席 G2）：纯空白 = 未设不误报，
        # " ON " 带空白 + -D ON 通过，空串 = 未设。
        case, root = fresh_case(base, "c41")
        mini = case / "mini"
        mini.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_env_ws NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n")
        def ws_configure(name, env_val, *extra):
            proc = subprocess.run(
                [CMAKE, "-S", str(mini), "-B", str(case / name), *extra],
                capture_output=True, text=True, timeout=120,
                env=clean_env({"KUN_STRICT_DEPS": env_val}))
            return proc.returncode, proc.stdout + proc.stderr
        rc_a, out_a = ws_configure("b-space", " ")
        rc_b, _ = ws_configure("b-on-ws", " ON ", "-DKUN_STRICT_DEPS=ON")
        rc_c, _ = ws_configure("b-empty", "")
        ok = rc_a == 0 and rc_b == 0 and rc_c == 0
        print(f"{'PASS' if ok else 'FAIL'} env-whitespace-unset: "
              f"rc=({rc_a},{rc_b},{rc_c})"
              + ("" if ok else "\n" + "\n".join(out_a.splitlines()[-10:])))
        results.append(ok)

        # 42. Eigen/cJSON 版本记录（R9 第二块）：版本解析、strict
        # 版本不符 FATAL、记录偏斜 FATAL、记录缺失 fail-closed。
        case, root = fresh_case(base, "c42")
        eigen_dir = case / "eigen"
        (eigen_dir / "Eigen/src/Core/util").mkdir(parents=True)
        (eigen_dir / "Eigen/Core").write_text("#pragma once\n")
        (eigen_dir / "Eigen/src/Core/util/Macros.h").write_text(
            "#define EIGEN_WORLD_VERSION 3\n"
            "#define EIGEN_MAJOR_VERSION 4\n"
            "#define EIGEN_MINOR_VERSION 0\n")
        cjson_hdr = case / "cjson/cJSON.h"
        cjson_hdr.parent.mkdir()
        cjson_hdr.write_text(
            "#define CJSON_VERSION_MAJOR 1\n"
            "#define CJSON_VERSION_MINOR 7\n"
            "#define CJSON_VERSION_PATCH 17\n")
        mini = case / "mini"
        mini.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_ver_gate NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n"
            f'kun_dep_parse_eigen_version("{eigen_dir}" _ev)\n'
            f'kun_dep_parse_cjson_version("{cjson_hdr}" _cv)\n'
            'if(NOT _ev STREQUAL "3.4.0" OR NOT _cv STREQUAL "1.7.17")\n'
            '  message(FATAL_ERROR "parse failed ev=${_ev} cv=${_cv}")\n'
            "endif()\n"
            'kun_dep_check_version("Eigen" "${_ev}" '
            '"${KUN_EIGEN_PINNED_VERSION}" "gate")\n'
            f'kun_dep_write_version_record("{case}/rec.txt" '
            f'"{eigen_dir}" "${{_ev}}" "gate")\n'
            f'kun_dep_verify_version_record("Eigen" "{case}/rec.txt" '
            f'"{eigen_dir}" "${{_ev}}")\n'
            'if(KUN_GATE_MODE STREQUAL "skew")\n'
            f'  kun_dep_verify_version_record("Eigen" "{case}/rec.txt" '
            f'"{case}/elsewhere" "${{_ev}}")\n'
            'elseif(KUN_GATE_MODE STREQUAL "missing")\n'
            f'  kun_dep_verify_version_record("Eigen" "{case}/nope.txt" '
            f'"{eigen_dir}" "${{_ev}}")\n'
            'elseif(KUN_GATE_MODE STREQUAL "badver")\n'
            '  kun_dep_check_version("Eigen" "3.3.9" '
            '"${KUN_EIGEN_PINNED_VERSION}" "gate")\n'
            "endif()\n")
        def ver_configure(name, *extra):
            proc = subprocess.run(
                [CMAKE, "-S", str(mini), "-B", str(case / name), *extra],
                capture_output=True, text=True, timeout=120,
                env=clean_env())
            return proc.returncode, proc.stdout + proc.stderr
        rc_a, out_a = ver_configure("b-ok")
        rc_b, out_b = ver_configure("b-skew", "-DKUN_GATE_MODE=skew")
        rc_c, out_c = ver_configure("b-missing", "-DKUN_GATE_MODE=missing")
        rc_d, out_d = ver_configure(
            "b-badver", "-DKUN_GATE_MODE=badver",
            "-DKUN_STRICT_DEPS=ON")
        ok = rc_a == 0 \
            and rc_b != 0 and "source skew" in out_b \
            and rc_c != 0 and "cannot be verified" in out_c \
            and rc_d != 0 and "!= pinned" in out_d
        print(f"{'PASS' if ok else 'FAIL'} eigen-cjson-version-record: "
              f"rc=({rc_a},{rc_b},{rc_c},{rc_d})"
              + ("" if ok else "\n" + "\n".join(out_a.splitlines()[-10:])))
        results.append(ok)


        # 43. allowlist 身份绑定（R10 双席 H1/H2 亲跑形态）：仓外
        # 同名 cmake/mingw-w64-x86_64.cmake 擦 env + FORCE OFF，
        # R9 后缀正则放行 rc=0；R10 REALPATH 身份不符当场 FATAL。
        # 仓内真文件（假根 cmake/ 下的真 mingw toolchain）放行；
        # opt-in 放行 evil 但 WARNING 明示不静默。
        case, root = fresh_case(base, "c43")
        shutil.copy(ROOT / "cmake/mingw-w64-x86_64.cmake",
                    root / "cmake/mingw-w64-x86_64.cmake")
        mini = case / "mini"
        mini.mkdir()
        (mini / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(kun_tc_id_gate NONE)\n"
            f"include({root}/cmake/KunDepContract.cmake)\n")
        evil_tc = case / "evil/cmake/mingw-w64-x86_64.cmake"
        evil_tc.parent.mkdir(parents=True)
        evil_tc.write_text(
            'set(ENV{KUN_STRICT_DEPS} "")\n'
            'set(KUN_STRICT_DEPS OFF CACHE BOOL "" FORCE)\n')
        def id_configure(name, *extra):
            proc = subprocess.run(
                [CMAKE, "-S", str(mini), "-B", str(case / name), *extra],
                capture_output=True, text=True, timeout=120,
                env=clean_env({"KUN_STRICT_DEPS": "ON"}))
            return proc.returncode, proc.stdout + proc.stderr
        rc_a, out_a = id_configure(
            "b-samename", "-DKUN_STRICT_DEPS=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={evil_tc}")
        rc_b, out_b = id_configure(
            "b-intree", "-DKUN_STRICT_DEPS=ON",
            f"-DCMAKE_TOOLCHAIN_FILE="
            f"{root}/cmake/mingw-w64-x86_64.cmake")
        rc_c, out_c = id_configure(
            "b-optin-warn", "-DKUN_ALLOW_CUSTOM_TOOLCHAIN=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={evil_tc}")
        # R12 架构 H1：Linux 宿主 mingw 交叉形态——目标 WIN32
        # 但宿主文件系统大小写敏感，大小写变体路径是 distinct
        # 文件，不许 TOLOWER 误认 allowlist。toolchain 自设
        # CMAKE_SYSTEM_NAME=Windows 使 WIN32 为真（旧口径
        # WIN32 OR HOST 会在此放行并擦 env 关 strict）。
        # 大小写不敏感文件系统上变体即同一文件，跳过本子例。
        rc_e, out_e = 0, ""
        if sys.platform.startswith("linux"):
            variant_tc = root / "CMAKE/MINGW-W64-X86_64.CMAKE"
            variant_tc.parent.mkdir(parents=True, exist_ok=True)
            variant_tc.write_text(
                "set(CMAKE_SYSTEM_NAME Windows)\n"
                'set(ENV{KUN_STRICT_DEPS} "")\n'
                'set(KUN_STRICT_DEPS OFF CACHE BOOL "" FORCE)\n')
            rc_e, out_e = id_configure(
                "b-casevariant", "-DKUN_STRICT_DEPS=ON",
                f"-DCMAKE_TOOLCHAIN_FILE={variant_tc}")
        # preset include 形态实跑：外部 preset 带 opt-in + evil
        # toolchain 时契约层只能 WARNING（分不清来源），committed
        # 形态靠 case20 静态递归扫描封——这里断言 WARNING 在场，
        # 不冒充契约层已封 preset opt-in。
        (mini / "evil-presets.json").write_text(json.dumps({
            "version": 4,
            "configurePresets": [{
                "name": "evil", "binaryDir": str(case / "b-preset"),
                "toolchainFile": str(evil_tc),
                "cacheVariables": {
                    "KUN_ALLOW_CUSTOM_TOOLCHAIN": "ON",
                    "KUN_STRICT_DEPS": "ON"}}]}))
        (mini / "CMakePresets.json").write_text(json.dumps({
            "version": 4, "include": ["evil-presets.json"],
            "configurePresets": [{
                "name": "base", "binaryDir": str(case / "b-base")}]}))
        proc = subprocess.run(
            [CMAKE, "--preset", "evil"], cwd=mini,
            capture_output=True, text=True, timeout=120,
            env=clean_env({"KUN_STRICT_DEPS": "ON"}))
        rc_d, out_d = proc.returncode, proc.stdout + proc.stderr
        # 仓内真文件：守卫放行即可——mingw 编译器未装的机器上
        # toolchain 自身会在契约前报 compiler not found，那不是
        # 守卫拒绝；断言不得出现 Non-allowlisted。
        ok = rc_a != 0 and "Non-allowlisted" in out_a \
            and "Non-allowlisted" not in out_b \
            and (rc_b == 0 or "mingw-w64 C compiler not found" in out_b) \
            and rc_c == 0 and "guard is OFF" in out_c \
            and "guard is OFF" in out_d \
            and (not sys.platform.startswith("linux")
                 or (rc_e != 0 and "Non-allowlisted" in out_e))
        print(f"{'PASS' if ok else 'FAIL'} toolchain-allowlist-identity: "
              f"rc=({rc_a},{rc_b},{rc_c},{rc_d},{rc_e})"
              + ("" if ok else "\n--- samename tail ---\n"
                 + "\n".join(out_a.splitlines()[-12:])
                 + "\n--- intree tail ---\n"
                 + "\n".join(out_b.splitlines()[-12:])
                 + "\n--- preset tail ---\n"
                 + "\n".join(out_d.splitlines()[-12:])
                 + "\n--- casevariant tail ---\n"
                 + "\n".join(out_e.splitlines()[-12:])))
        results.append(ok)

    print(f"build-deps negative gate: {sum(results)}/{len(results)} passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
