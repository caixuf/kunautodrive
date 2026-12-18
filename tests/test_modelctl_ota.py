#!/usr/bin/env python3
"""test_modelctl_ota.py — ⑯ modelctl promote 哈希绑定 + OTA ack 负例。

覆盖原绕过路径：
  - 评估后换模型文件，promote_gate 哈希不符拒绝
  - shadow_eval 缺 model_sha256（未绑内容）拒绝
  - atomic_copy_verified 哈希不符中止、目标保持原样
  - OTA 命令带 sha256+seq、JSON 序列化（引号注入不成立）
  - ack 超时/节点报错时 modelctl 返回非 0（不假成功）
"""
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import modelctl  # noqa: E402


def _write_artifact(work: Path, model_text: str, eval_sha: str | None) -> Path:
    art = work / "models" / "tiny_v001"
    art.mkdir(parents=True)
    (art / "model.txt").write_text(model_text, encoding="utf-8")
    (art / "manifest.json").write_text(json.dumps({
        "backend": "tiny_mlp", "model_path": "model.txt",
    }), encoding="utf-8")
    import time
    shadow = {
        "schema": "flowengine.shadow_eval.v1",
        "created_unix_ms": int(time.time() * 1000),
        "evaluator_result": "PASS",
        "shadow_speed_mae": 0.1,
        "shadow_n": 100,
        "shadow_steer_mae": 0.01,
    }
    if eval_sha is not None:
        shadow["model_sha256"] = eval_sha
    (art / "shadow_eval.json").write_text(json.dumps(shadow), encoding="utf-8")
    (art / "closed_loop_eval.json").write_text(json.dumps({
        "created_unix_ms": int(time.time() * 1000),
        "evaluator_result": "PASS",
        "scenarios": {name: {"result": "PASS"}
                      for name in modelctl.PROMOTE_CLOSED_LOOP_SCENARIOS},
    }), encoding="utf-8")
    return art


class TestPromoteHashBinding(unittest.TestCase):
    def test_swapped_model_after_eval_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            evaluated = "evaluated-model\n"
            sha = hashlib.sha256(evaluated.encode()).hexdigest()
            art = _write_artifact(work, evaluated, sha)
            # 评估后换文件
            (art / "model.txt").write_text("swapped-model\n", encoding="utf-8")
            errors = modelctl.promote_gate(art)
            self.assertTrue(any("sha256" in e for e in errors), errors)

    def test_missing_eval_hash_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            art = _write_artifact(Path(tmp), "model\n", None)
            errors = modelctl.promote_gate(art)
            self.assertTrue(any("model_sha256" in e for e in errors), errors)

    def test_matching_hash_passes_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = "model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(Path(tmp), text, sha)
            self.assertEqual(modelctl.promote_gate(art), [])

    def test_atomic_copy_hash_mismatch_keeps_dest(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            src = work / "src.txt"
            dst = work / "dst.txt"
            src.write_text("new\n", encoding="utf-8")
            dst.write_text("old\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                modelctl.atomic_copy_verified(src, dst, "0" * 64)
            self.assertEqual(dst.read_text(encoding="utf-8"), "old\n")


class TestOtaAck(unittest.TestCase):
    def test_cmd_payload_has_hash_seq_and_escapes(self):
        with tempfile.TemporaryDirectory() as tmp:
            cmd_file = Path(tmp) / "cmd.json"
            with mock.patch.object(modelctl, "OTA_CMD_FILE", cmd_file):
                seq = modelctl._ota_write_cmd(
                    {"cmd": "load", "id": 'x","evil":"1', "sha256": "a" * 64})
            payload = json.loads(cmd_file.read_text(encoding="utf-8"))
            self.assertEqual(payload["seq"], seq)
            self.assertEqual(payload["id"], 'x","evil":"1')  # 注入被序列化摊平
            self.assertNotIn("evil", payload)

    def test_ack_timeout_is_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack(123, 0.3, "activated:")
            self.assertEqual(rc, 1)

    def test_ack_error_is_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps({
                "last_cmd_seq": 42, "last_result": "activated:old",
                "last_error": "activate rejected: hash mismatch",
            }), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack(42, 1.0, "activated:new")
            self.assertEqual(rc, 1)

    def test_ack_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps({
                "last_cmd_seq": 42, "last_result": "activated:new",
                "current_id": "new", "reload_count": 3,
            }), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack(42, 1.0, "activated:new")
            self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
