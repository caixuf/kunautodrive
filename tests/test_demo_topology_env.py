#!/usr/bin/env python3
"""demo.sh 拓扑文件 env 名单源回归测试（44s 自 cleanup 事故）。

事故（2026-12-21）：调用方设 FLOW_TOPOLOGY_FILE=/tmp/kunperf/topo.json
隔离，demo.sh 等该文件；monitor 只认 FLOWENGINE_STATE_FILE 且被
pipeline params.state_file 写死默认路径覆写，文件永不生成，40s
超时 exit 4，EXIT trap cleanup 杀掉健康的 launcher。

守住：
  1. demo.sh 解析块真执行：只设任一名字 / 两名相同 / 都不设，
     JSON_FILE 与双导出恒一致；
  2. 负例：两名不一致 exit 2 并点名两路径（不静默选一个）；
  3. logger.h flowengine_state_file 真编译：FLOWENGINE_STATE_FILE
     优先、FLOW_TOPOLOGY_FILE 别名生效、都不设走默认；
  4. pipeline 配置不再写死 params.state_file 误导覆写；
  5. monitor env 优先于 params（源码契约，行为由 1/3 链路覆盖）。

运行：python3 tests/test_demo_topology_env.py
"""

from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEMO_TEXT = (ROOT / "scripts" / "demo.sh").read_text(encoding="utf-8")
BASH = shutil.which("bash") or "/bin/bash"


def _resolution_block() -> str:
    lines = DEMO_TEXT.splitlines()
    start = next(i for i, l in enumerate(lines)
                 if "拓扑文件路径单源" in l)
    end = next(i for i, l in enumerate(lines)
               if 'export FLOWENGINE_STATE_FILE="$JSON_FILE"' in l)
    return "\n".join(lines[start:end + 1]) + "\n"


class DemoTopologyEnvTest(unittest.TestCase):
    def _run_block(self, env_extra):
        env = {k: v for k, v in os.environ.items()
               if k not in ("FLOW_TOPOLOGY_FILE", "FLOWENGINE_STATE_FILE")}
        env.update(env_extra)
        harness = (_resolution_block()
                   + 'echo "JSON=$JSON_FILE"\n'
                   + 'echo "TOPO=$FLOW_TOPOLOGY_FILE"\n'
                   + 'echo "STATE=$FLOWENGINE_STATE_FILE"\n')
        return subprocess.run([BASH, "-c", harness], env=env,
                              capture_output=True, text=True, timeout=30)

    def _assert_resolved(self, env_extra, expected):
        r = self._run_block(env_extra)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(f"JSON={expected}", r.stdout)
        self.assertIn(f"TOPO={expected}", r.stdout)
        self.assertIn(f"STATE={expected}", r.stdout)

    def test_only_topology_name(self):
        # 事故原形态：只设 FLOW_TOPOLOGY_FILE 隔离路径
        self._assert_resolved(
            {"FLOW_TOPOLOGY_FILE": "/tmp/kunperf/topo.json"},
            "/tmp/kunperf/topo.json")

    def test_only_state_name(self):
        self._assert_resolved(
            {"FLOWENGINE_STATE_FILE": "/tmp/iso/state.json"},
            "/tmp/iso/state.json")

    def test_both_same(self):
        self._assert_resolved(
            {"FLOW_TOPOLOGY_FILE": "/tmp/a.json",
             "FLOWENGINE_STATE_FILE": "/tmp/a.json"}, "/tmp/a.json")

    def test_neither_default(self):
        self._assert_resolved({}, "/tmp/flow_topology.json")

    def test_conflict_rejected_and_named(self):
        r = self._run_block({"FLOW_TOPOLOGY_FILE": "/tmp/a.json",
                             "FLOWENGINE_STATE_FILE": "/tmp/b.json"})
        self.assertEqual(r.returncode, 2)
        self.assertIn("/tmp/a.json", r.stderr)
        self.assertIn("/tmp/b.json", r.stderr)
        self.assertNotIn("JSON=", r.stdout)

    def test_logger_alias_compiled(self):
        cc = shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("无 C 编译器")
        src = ('#include <stdio.h>\n#include "logger.h"\n'
               'int main(void){printf("%s\\n", flowengine_state_file());'
               'return 0;}\n')
        with tempfile.TemporaryDirectory() as td:
            c = pathlib.Path(td) / "probe.c"
            exe = pathlib.Path(td) / "probe"
            c.write_text(src, encoding="utf-8")
            subprocess.run([cc, "-I", str(ROOT / "include"), str(c),
                            "-o", str(exe)], check=True,
                           capture_output=True, text=True, timeout=60)
            cases = [
                ({"FLOW_TOPOLOGY_FILE": "/tmp/t.json"}, "/tmp/t.json"),
                ({"FLOWENGINE_STATE_FILE": "/tmp/s.json",
                  "FLOW_TOPOLOGY_FILE": "/tmp/t.json"}, "/tmp/s.json"),
                ({}, "/tmp/flow_topology.json"),
            ]
            for extra, expected in cases:
                env = {k: v for k, v in os.environ.items()
                       if k not in ("FLOW_TOPOLOGY_FILE",
                                    "FLOWENGINE_STATE_FILE")}
                env.update(extra)
                r = subprocess.run([str(exe)], env=env,
                                   capture_output=True, text=True,
                                   timeout=30)
                self.assertEqual(r.stdout.strip(), expected, extra)

    def test_configs_no_hardcoded_state_file(self):
        for cfg in ROOT.glob("config/pipeline*.json"):
            text = cfg.read_text(encoding="utf-8")
            self.assertNotIn("state_file", text, cfg.name)

    def test_monitor_env_wins_contract(self):
        mon = (ROOT / "modules/adas_nodes/monitor_node.c").read_text(
            encoding="utf-8")
        self.assertIn("state_file_from_env", mon)
        self.assertIn("params.state_file=%s ignored", mon)
        srv = (ROOT / "src/core/monitor_server.c").read_text(
            encoding="utf-8")
        self.assertIn("flowengine_state_file()", srv)
        self.assertNotIn('getenv("FLOW_TOPOLOGY_FILE")', srv)


if __name__ == "__main__":
    unittest.main(verbosity=2)
