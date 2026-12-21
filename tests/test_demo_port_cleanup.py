#!/usr/bin/env python3
"""demo.sh 端口清理身份校验回归测试。

事故：demo 启动清理无身份校验杀 8800/8765 监听者，8765 与
super-agent Workbench 撞口，把 Workbench 杀进重启循环 60 次。

守住四件事：
  1. foxglove 默认端口不再是 8765（demo.sh 与 foxglove_bridge.py 均为 18765）；
  2. 端口被异己进程（假 Workbench）占用时 cleanup_port_listeners 不杀、
     显式报错「跳过不杀」；
  3. 端口被自家残留（foxglove_bridge.py）占用时真杀；
  4. pid_matches_label 按路径段匹配，异己 cmdline 不误认。

清理函数段从 scripts/demo.sh 原样抽取后在 bash 下执行，不另写副本。
测试端口用临时端口，8800 扫描在 harness 里 stub 掉，绝不碰真 flowmond。

运行：python3 tests/test_demo_port_cleanup.py
"""

from __future__ import annotations

import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEMO_SH = ROOT / "scripts" / "demo.sh"
BRIDGE_PY = ROOT / "tools" / "foxglove_bridge.py"
BASH = shutil.which("bash") or "/bin/bash"

DEMO_TEXT = DEMO_SH.read_text(encoding="utf-8")
DEMO_LINES = DEMO_TEXT.splitlines()


def _slice(start_marker, end_marker):
    start = end = None
    for i, line in enumerate(DEMO_LINES):
        if start is None and start_marker in line:
            start = i
        elif start is not None and end_marker in line:
            end = i
            break
    assert start is not None and end is not None, (start_marker, end_marker)
    return "\n".join(DEMO_LINES[start:end]) + "\n"


CLEANUP_FUNCS = _slice("terminate_pids() {", "# Kill stale children")

LISTENER_SRC = """
import socket, sys, time
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1])))
s.listen(1)
print("ready", flush=True)
time.sleep(120)
"""


def _free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class DemoPortCleanupTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.procs = []
        self.addCleanup(self._kill_all)
        self.port = _free_port()

    def _kill_all(self):
        for p in self.procs:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=5)

    def _spawn_listener(self, script_name):
        script = pathlib.Path(self.tmp.name) / script_name
        script.write_text(LISTENER_SRC, encoding="utf-8")
        p = subprocess.Popen(
            [sys.executable, str(script), str(self.port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.procs.append(p)
        assert p.stdout.readline().strip() == "ready"
        return p

    def _run_cleanup(self):
        harness = (
            CLEANUP_FUNCS
            + f'FOXGLOVE_PORT={self.port}\n'
            # stub 8800 扫描：测试绝不碰机器上真 flowmond
            + 'eval "$(declare -f listener_pids_for_port | '
              'sed \'s/^listener_pids_for_port/orig_listener_pids_for_port/\')"\n'
            + 'listener_pids_for_port() { '
              'if [ "$1" = "8800" ]; then return 0; fi; '
              'orig_listener_pids_for_port "$1"; }\n'
            + "cleanup_port_listeners\n"
        )
        return subprocess.run([BASH, "-c", harness],
                              capture_output=True, text=True, timeout=60)

    def test_foxglove_default_port_not_8765(self):
        self.assertIn('FLOW_FOXGLOVE_PORT:-18765', DEMO_TEXT)
        self.assertNotIn("--port 8765", DEMO_TEXT)
        self.assertNotIn("for port in 8800 8765", DEMO_TEXT)
        bridge = BRIDGE_PY.read_text(encoding="utf-8")
        self.assertIn("default=18765", bridge)
        self.assertNotIn("8765", bridge.replace("18765", ""))

    @unittest.skipUnless(pathlib.Path("/proc/net/tcp").exists(),
                         "需要 /proc/net/tcp")
    def test_foreign_listener_not_killed(self):
        fake = self._spawn_listener("workbench_fake.py")
        r = self._run_cleanup()
        self.assertIsNone(fake.poll(), "异己进程被误杀")
        self.assertIn("跳过不杀", r.stderr)
        self.assertIn(str(fake.pid), r.stderr)

    @unittest.skipUnless(pathlib.Path("/proc/net/tcp").exists(),
                         "需要 /proc/net/tcp")
    def test_own_residual_killed(self):
        own = self._spawn_listener("foxglove_bridge.py")
        r = self._run_cleanup()
        deadline = time.time() + 10
        while own.poll() is None and time.time() < deadline:
            time.sleep(0.2)
        self.assertIsNotNone(own.poll(), "自家残留没被清理")
        self.assertIn("清理自家残留", r.stdout)

    def test_pid_matches_label(self):
        fake = self._spawn_listener("workbench_fake.py")
        harness = (
            CLEANUP_FUNCS
            + f'pid_matches_label {fake.pid} foxglove_bridge && echo BAD1\n'
            + f'pid_matches_label {fake.pid} flowmond && echo BAD2\n'
            + "echo done\n"
        )
        r = subprocess.run([BASH, "-c", harness],
                           capture_output=True, text=True, timeout=30)
        self.assertIn("done", r.stdout)
        self.assertNotIn("BAD", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
