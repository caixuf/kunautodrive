#!/usr/bin/env python3
"""pem_dump salvage 负例（⑯ R5）：断电半写尾打捞、CRC 坏停读、
sequence 间隙告警。严格模式默认不变（rc=1）。"""
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PEM_DUMP = ROOT / "tools" / "pem_dump.py"


def record(seq, corrupt=False):
    """168B PEM v1 记录，布局同 include/pem_log_layout.def。"""
    buf = bytearray(168)
    struct.pack_into("<IHHI", buf, 0, 0x314D4550, 1, 4, 168)
    struct.pack_into("<QQIH", buf, 16, 1000 + seq, 2000 + seq, seq, 1)
    buf[40:42] = b"ev"
    struct.pack_into("<8d", buf, 104, 1.0, 0, 0, 0, 0, 0, 0, 0)
    crc = zlib.crc32(bytes(buf)) & 0xFFFFFFFF
    struct.pack_into("<I", buf, 12, crc ^ (1 if corrupt else 0))
    return bytes(buf)


class TestPemDumpSalvage(unittest.TestCase):
    def _run(self, data, *extra):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "test.pem"
            path.write_bytes(data)
            return subprocess.run(
                [sys.executable, str(PEM_DUMP), *extra, "--jsonl", str(path)],
                capture_output=True, text=True)

    def test_strict_truncated_tail_fails(self):
        result = self._run(record(0) + record(1) + record(2)[:80])
        self.assertEqual(result.returncode, 1)
        self.assertIn("truncated", result.stderr)

    def test_salvage_truncated_tail_emits_prefix_rc2(self):
        result = self._run(record(0) + record(1) + record(2)[:80],
                           "--salvage")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(len(result.stdout.splitlines()), 2)
        self.assertIn("truncated", result.stderr)

    def test_salvage_crc_mismatch_stops_rc2(self):
        result = self._run(record(0) + record(1, corrupt=True) + record(2),
                           "--salvage")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(len(result.stdout.splitlines()), 1)
        self.assertIn("CRC mismatch", result.stderr)

    def test_sequence_gap_warns_but_succeeds(self):
        result = self._run(record(0) + record(3))
        self.assertEqual(result.returncode, 0)
        self.assertEqual(len(result.stdout.splitlines()), 2)
        self.assertIn("sequence gap", result.stderr)

    def test_clean_file_salvage_rc0(self):
        result = self._run(record(0) + record(1), "--salvage")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(len(result.stdout.splitlines()), 2)


if __name__ == "__main__":
    unittest.main()
