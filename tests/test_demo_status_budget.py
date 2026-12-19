#!/usr/bin/env python3
"""demo.sh 状态行宽度预算的回归测试（unittest 风格）。

守住六件容易被改坏的事：
  1. **预算算术**：宽度预算段从 `scripts/demo.sh` **原样抽取**后在 bash 下执行，
     断言 `STATUS_OVERHEAD == 17`、`STATUS_WIDTH == max(0, TERM_COLS - 17)`，
     对 60/80/120/200/203 与 5/10/16/17/18 这些边界值都成立；
  2. **不折行**：把抽出来的 `STATUS_WIDTH` 传给渲染器的 `render_status()`，
     再用 `panel.display_width()` 量「前缀 % 999 + 状态体 + 后缀」，
     断言整行显示宽 ≤ TERM_COLS；
  3. **三条降级路径**：python3 正常 / python3 桩 `exit 127` / PATH 里没有 python3，
     三条路径算出的开销与宽度必须一致，且没有 stderr 噪声、没有非零退出；
  4. **TERM_COLS 取值**：tput cols 与 COLUMNS 取较大者，COLUMNS 非纯数字时忽略，
     两边都拿不到合法值时回落到 120；
  5. **宽度判定口径**：`render_status()` 必须按**显示宽度**判宽与截断——
     状态字段一旦含全角字符，按 len() 判宽就会低估 → 状态行超预算 → 折行；
  6. **预算→渲染器的接线**：demo.sh 传给渲染器的宽度实参必须是 `$STATUS_WIDTH`
     （内容预算），不能是整宽 `$TERM_COLS`——否则前缀/后缀与状态体一起超预算 → 折行。

预算段、TERM_COLS 段、前缀/后缀字面量都**从 `scripts/demo.sh` 里取**
（原样抽取 / 正则提取），测试里不另写一份副本——副本会随 shell 改动而漂移。

本文件里的硬编码常数（`17` = STATUS_OVERHEAD、`15` = 前缀+后缀显示宽，
以及前缀/后缀字面量）**是契约的一部分**：改动它们会让本文件的用例变红
（前缀少一格空格就会同时杀死 4 个用例）——这是有意的，不是误报。

运行：python3 -m unittest tests.test_demo_status_budget -v
或：  python3 tests/test_demo_status_budget.py
"""

from __future__ import annotations

import importlib.util
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEMO_SH = ROOT / "scripts" / "demo.sh"
BASH = shutil.which("bash") or "/bin/bash"

_spec = importlib.util.spec_from_file_location(
    "demo_status_panel", ROOT / "tools" / "demo_status_panel.py")
panel = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(panel)

DEMO_TEXT = DEMO_SH.read_text(encoding="utf-8")
DEMO_LINES = DEMO_TEXT.splitlines()


def _slice(start_marker, end_marker):
    """从 demo.sh 原样切出 [含 start_marker 的行, 含 end_marker 的行) 区间。"""
    start = end = None
    for i, line in enumerate(DEMO_LINES):
        if start is None:
            if start_marker in line:
                start = i
            continue
        if end_marker in line:
            end = i
            break
    if start is None or end is None:
        raise AssertionError(
            "demo.sh 里找不到区间：%r → %r" % (start_marker, end_marker))
    return "\n".join(DEMO_LINES[start:end])


def _literal(pattern):
    match = pattern.search(DEMO_TEXT)
    if match is None:
        raise AssertionError("demo.sh 里找不到 %r" % pattern.pattern)
    return match.group(1)


# 宽度预算段：含「状态行的宽度预算」的行开始，到含「栈行盒」的行之前结束。
BUDGET_SECTION = _slice("状态行的宽度预算", "栈行盒")
# 终端宽度取值段：TERM_COLS 赋值开始，到宽度预算段之前结束。
TERM_COLS_SECTION = _slice('TERM_COLS="$(tput cols', "状态行的宽度预算")
# 前缀/后缀字面量：正则提取，不在测试里另写一份。
PREFIX = _literal(re.compile(r"^STATUS_PREFIX='([^']*)'", re.MULTILINE))
SUFFIX = _literal(re.compile(r"^STATUS_SUFFIX='([^']*)'", re.MULTILINE))


# 渲染器调用行：抓 demo.sh 里「调用 demo_status_panel.py <子命令>」的整行。
# 关键是要抓**调用点本身**——预算段算对了，demo.sh 未必真的把预算交给渲染器。
_RENDERER_CALL_RE = re.compile(
    r'demo_status_panel\.py"?\s+(?P<subcmd>[a-z]+)\s+(?P<args>.*)$')
# 调用行的位置参数：demo.sh 一律用 "$VAR"（或 "${VAR}"）形式传参。
_VAR_ARG_RE = re.compile(r'"\$\{?([A-Za-z_][A-Za-z0-9_]*)\}?"')


def _renderer_calls():
    """demo.sh 里所有渲染器调用行 → [(子命令, [位置参数名...], 原始行), ...]。

    找不到 status 调用行时返回空列表，由调用方断言——绝不静默通过。
    """
    calls = []
    for line in DEMO_LINES:
        m = _RENDERER_CALL_RE.search(line)
        if m is None:
            continue
        calls.append((m.group("subcmd"),
                      _VAR_ARG_RE.findall(m.group("args")),
                      line))
    return calls


def _run_bash(script_text, env=None):
    """把脚本写到临时文件再执行（bash 的 heredoc 需要真文件）。"""
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp) / "harness.sh"
        path.write_text(script_text, encoding="utf-8", newline="\n")
        return subprocess.run([BASH, str(path)], capture_output=True,
                              encoding="utf-8", errors="replace", env=env)


def _budget_harness(term_cols, handle_missing=True):
    """原样拼接 demo.sh 的宽度预算段；只补它依赖的 ROOT / TERM_COLS。"""
    preamble = "set -e\n"
    if handle_missing:
        # bash 自己的 "command not found" 诊断只是一行提示，不改变退出码（仍 127）
        # 也不改变 stdout；把它静音，才能断言"无 stderr 噪声"。
        preamble += "command_not_found_handle() { return 127; }\n"
    return (preamble
            + "ROOT='%s'\n" % str(ROOT)
            + "TERM_COLS='%s'\n" % str(term_cols)
            + BUDGET_SECTION + "\n"
            + "printf '%s %s\\n' \"$STATUS_OVERHEAD\" \"$STATUS_WIDTH\"\n")


def _budget(term_cols, env=None, handle_missing=True):
    """执行预算段，回显 (STATUS_OVERHEAD, STATUS_WIDTH)。"""
    proc = _run_bash(_budget_harness(term_cols, handle_missing), env=env)
    return proc


def _parse_budget(proc):
    parts = proc.stdout.split()
    if len(parts) != 2:
        raise AssertionError("预算段输出异常：%r" % proc.stdout)
    return int(parts[0]), int(parts[1])


def _topology():
    """一份能代表真实状态行的拓扑（字段取值与面板渲染器读的一致）。"""
    return {
        "metrics": {
            "vehicle": {"speed": 12.34},
            "behavior": {"state": "CRUISE", "committed_lane": 1, "best_gap": 9.5},
            "planning_debug": {"active_scenario": "LaneFollowScenario",
                               "n_wp": 19, "command_speed": 9.0},
            "control_debug": {"mode": "ACCEL", "mpc_used": False, "lat_error": 0.01},
            "odd": {"in_odd": True},
            "tor": {"state": "ACTIVE"},
            "degrade": {"level": 0},
            "scene": {"perceived": [{}] * 50, "perception_entities": [{}] * 48,
                      "predictions": []},
            "bus": {"dropped": 0},
            "topics": [
                {"topic": "vehicle/state", "lat_us": 191, "freq": 59.0, "subs": 22},
                {"topic": "perception/obstacles", "lat_us": 250, "freq": 19.9,
                 "subs": 19},
                {"topic": "planning/trajectory", "lat_us": 20, "freq": 20.8, "subs": 11},
                {"topic": "control/cmd", "lat_us": 57, "freq": 20.7, "subs": 9},
            ],
        }
    }


class TestBudgetArithmetic(unittest.TestCase):
    """预算算术：开销恒为 17，可用宽度 = max(0, TERM_COLS - 17)。"""

    WIDTHS = (60, 80, 120, 200, 203, 5, 10, 16, 17, 18)

    def test_overhead_is_17_and_width_is_term_cols_minus_17(self):
        for cols in self.WIDTHS:
            with self.subTest(TERM_COLS=cols):
                proc = _budget(cols)
                self.assertEqual(0, proc.returncode, proc.stderr)
                self.assertEqual("", proc.stderr)
                overhead, width = _parse_budget(proc)
                self.assertEqual(17, overhead)
                self.assertEqual(max(0, cols - 17), width)

    def test_overhead_matches_prefix_and_suffix_literals(self):
        # 独立算一遍期望开销：前缀按「显示列数 / UTF-8 字节数取大者」，后缀同理。
        # 前缀/后缀字面量来自 demo.sh 的正则提取，不在测试里另写一份。
        rendered = PREFIX % 999
        expected = (max(panel.display_width(rendered), len(rendered.encode("utf-8")))
                    + max(panel.display_width(SUFFIX), len(SUFFIX.encode("utf-8"))))
        self.assertEqual(17, expected)
        self.assertEqual(expected, _parse_budget(_budget(120))[0])


class TestStatusLineFitsTerminal(unittest.TestCase):
    """不折行：整行显示宽 ≤ TERM_COLS。"""

    def test_status_line_display_width_fits(self):
        for cols in (60, 80, 120, 200, 203):
            with self.subTest(TERM_COLS=cols):
                _, budget = _parse_budget(_budget(cols))
                body = panel.render_status(_topology(), "GT", budget)
                line = (PREFIX % 999) + body + SUFFIX
                self.assertNotIn("\n", line)
                self.assertLessEqual(panel.display_width(line), cols)

    def test_narrow_terminal_shrinks_body_to_zero(self):
        # 前缀 + 后缀本身占 15 列，终端窄于 15 列时连空状态行都放不下——
        # 预算的职责是把**状态体**收到预算内，而不是让状态体溢出。
        floor = panel.display_width(PREFIX % 999) + panel.display_width(SUFFIX)
        self.assertEqual(15, floor)
        for cols in (5, 10, 16, 17, 18):
            with self.subTest(TERM_COLS=cols):
                _, budget = _parse_budget(_budget(cols))
                body = panel.render_status(_topology(), "GT", budget)
                self.assertLessEqual(panel.display_width(body), budget)
                line = (PREFIX % 999) + body + SUFFIX
                self.assertLessEqual(panel.display_width(line), max(cols, floor))


class TestDegradationPaths(unittest.TestCase):
    """三条降级路径：python3 正常 / python3 桩 exit 127 / PATH 里没有 python3。"""

    def _paths(self, tmp):
        """产出 (路径名, env)；三条路径跑的是同一段预算逻辑。"""
        base = dict(os.environ)
        py_dir = str(pathlib.Path(sys.executable).parent)
        stub_dir = pathlib.Path(tmp)
        stub = stub_dir / "python3"
        stub.write_text("#!/bin/sh\nexit 127\n", encoding="utf-8", newline="\n")
        stub.chmod(0o755)

        env_ok = dict(base)
        env_ok["PATH"] = py_dir + os.pathsep + base.get("PATH", "")

        env_stub = dict(base)
        env_stub["PATH"] = str(stub_dir) + os.pathsep + base.get("PATH", "")

        empty = stub_dir / "empty"
        empty.mkdir()
        env_none = dict(base)
        env_none["PATH"] = str(empty)

        return [("python3 正常", env_ok),
                ("python3 桩 exit 127", env_stub),
                ("PATH 里没有 python3", env_none)]

    def _tmpdir(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp, True)
        return tmp

    def test_all_paths_compute_the_same_budget(self):
        seen = {}
        for name, env in self._paths(self._tmpdir()):
            with self.subTest(path=name):
                proc = _budget(120, env=env)
                self.assertEqual(0, proc.returncode, proc.stderr)
                self.assertEqual("", proc.stderr)
                seen[name] = _parse_budget(proc)
        self.assertEqual(1, len(set(seen.values())), seen)
        self.assertEqual((17, 103), list(seen.values())[0])

    def test_missing_python3_only_leaves_bash_not_found_diagnostic(self):
        # 不挂 command_not_found_handle 时，bash 会自己打一行 "command not found"；
        # 这行是 bash 的诊断、不是预算逻辑的输出——除此之外 stderr 必须干净，
        # 且退出码仍为 0（预算段用 `|| true` 兜住了 python3 的失败）。
        env = self._paths(self._tmpdir())[-1][1]
        proc = _budget(120, env=env, handle_missing=False)
        self.assertEqual(0, proc.returncode)
        lines = proc.stderr.strip().splitlines()
        self.assertEqual(1, len(lines), proc.stderr)
        self.assertRegex(lines[0], r"python3: command not found$")


class TestTermColsSelection(unittest.TestCase):
    """TERM_COLS 取值：tput cols 与 COLUMNS 取较大者，非法值忽略，全非法回落 120。"""

    CASES = (
        # (tput cols 的输出, COLUMNS 环境变量, 期望 TERM_COLS)
        ("80", "200", 200),      # COLUMNS 更大 → 取 COLUMNS
        ("200", "80", 200),      # tput 更大 → 取 tput
        ("80", "80", 80),        # 相等 → 两者等价
        ("abc", "200", 200),     # tput 非法 → 忽略，只看 COLUMNS
        ("80", "abc", 80),       # COLUMNS 非法 → 忽略，只看 tput
        ("abc", None, 120),      # 两边都非法 → 回落 120
        (None, "200", 200),      # tput 缺失 → 用 COLUMNS
        (None, None, 120),       # 两边都没有 → 回落 120
        ("80", "080", 80),       # 前导 0 按十进制读，不是八进制
        ("200", "0100", 200),    # 0100 = 100 < 200 → 取 200
        ("", "200", 200),        # tput 输出空 → 忽略
        ("80", "", 80),          # COLUMNS 为空 → 忽略
    )

    def _term_cols(self, tput_value, columns):
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = pathlib.Path(tmp) / "bin"
            bin_dir.mkdir()
            if tput_value is not None:
                stub = bin_dir / "tput"
                stub.write_text("#!/bin/sh\nprintf '%%s\\n' '%s'\n" % tput_value,
                                encoding="utf-8", newline="\n")
                stub.chmod(0o755)
                path = str(bin_dir) + os.pathsep + os.environ.get("PATH", "")
            else:
                # PATH 里没有 tput：只能看 COLUMNS。
                path = str(bin_dir)
            env = dict(os.environ)
            env["PATH"] = path
            if columns is None:
                env.pop("COLUMNS", None)
            else:
                env["COLUMNS"] = columns
            script = ("set -e\n" + TERM_COLS_SECTION
                      + "\nprintf '%s\\n' \"$TERM_COLS\"\n")
            return _run_bash(script, env=env)

    def test_term_cols_takes_the_larger_valid_value(self):
        for tput_value, columns, expected in self.CASES:
            with self.subTest(tput=tput_value, COLUMNS=columns):
                proc = self._term_cols(tput_value, columns)
                self.assertEqual(0, proc.returncode, proc.stderr)
                self.assertEqual("", proc.stderr)
                got = proc.stdout.strip()
                self.assertRegex(got, r"^\d+$")
                self.assertEqual(expected, int(got))


class TestStatusDisplayWidthJudging(unittest.TestCase):
    """宽度判定口径：render_status 必须按**显示宽度**判宽与截断。

    状态字段一旦含全角字符，按 len() 判宽就会低估 → 状态行超预算 → 折行。
    这里用带全角字符的拓扑把"按显示宽度"这条口径钉住。
    """

    def _cjk_topology(self):
        topo = _topology()
        topo["metrics"]["behavior"]["state"] = "巡航"
        topo["metrics"]["tor"]["state"] = "激活"
        return topo

    def test_status_respects_display_width_budget(self):
        topo = self._cjk_topology()
        for width in range(20, 160):
            with self.subTest(width=width):
                out = panel.render_status(topo, "GT", width)
                self.assertLessEqual(panel.display_width(out), width, out)

    def test_truncated_status_respects_display_width_budget(self):
        topo = self._cjk_topology()
        # 窄到 core 组都放不下 → 走截断分支；截断后仍必须不超预算。
        out = panel.render_status(topo, "GT", 20)
        self.assertTrue(out.endswith("…"), out)
        self.assertLessEqual(panel.display_width(out), 20, out)


class TestRendererCallWiring(unittest.TestCase):
    """接线守护：渲染器拿到的宽度必须是**内容预算**，不是整宽终端宽。

    预算段算对了还不够——demo.sh 必须真的把算出来的预算交给渲染器。
    若这里传的是整宽 $TERM_COLS，状态体连同前缀/后缀就会超出终端宽 → 折行，
    而预算段的单测全绿也发现不了（它们自己算 STATUS_WIDTH、自己喂 render_status）。
    """

    def test_status_call_passes_budget_not_full_terminal_width(self):
        calls = _renderer_calls()
        status_calls = [c for c in calls if c[0] == "status"]
        # 抓不到调用行就 fail，绝不让正则静默返回空而测试照样绿。
        self.assertGreaterEqual(
            len(status_calls), 1, "demo.sh 里找不到渲染器的 status 调用行")
        for subcmd, args, line in status_calls:
            # status <topology.json> <perc_src> [width]：宽度是第 3 个位置参数。
            self.assertGreaterEqual(len(args), 3, line)
            self.assertEqual("STATUS_WIDTH", args[2], line)
        # 任何渲染器调用都不得拿整宽终端宽度当内容宽度（防新增调用点时用错变量）。
        for subcmd, args, line in calls:
            self.assertNotIn("TERM_COLS", args,
                             "渲染器被喂了整宽 TERM_COLS：%s" % line)
            self.assertNotIn("TERM_COLS", line,
                             "渲染器调用行里出现了整宽 TERM_COLS：%s" % line)


if __name__ == "__main__":
    unittest.main()
