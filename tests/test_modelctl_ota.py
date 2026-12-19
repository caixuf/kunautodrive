#!/usr/bin/env python3
"""test_modelctl_ota.py — ⑯ modelctl promote 哈希绑定 + OTA ack 负例。

覆盖原绕过路径：
  - 评估后换模型文件，promote_gate 哈希不符拒绝
  - shadow_eval 缺 model_sha256（未绑内容）拒绝
  - atomic_copy_verified 哈希不符中止、目标保持原样
  - OTA 命令带 sha256+seq、JSON 序列化（引号注入不成立）
  - ack 超时/节点报错时 modelctl 返回非 0（不假成功）
  - R2: ota push 验 A 推 B（同目录 evil 兄弟文件）拒绝且不写命令
  - R2: 同 id 失败 status（failed+last_error / 旧 activated 残留）ack rc=1
  - R2: pending→activated 两段 ack、seq token 唯一
  - R2: closed_loop 缺哈希/哈希不符、onnx.data 缺哈希/不符 gate 拒绝
  - R4: BUSY 拒绝环形表 rejected[] 第一条不被第二条覆盖
  - R4: promote 源无 .data 时清 runtime 旁无配对旧 .data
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
        "model_sha256": hashlib.sha256(model_text.encode()).hexdigest(),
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
                rc = modelctl._ota_wait_ack("tok-1", 0.3, "activated:")
            self.assertEqual(rc, 1)

    def test_ack_error_is_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps({
                "last_cmd_token": "tok-2", "last_result": "activated:old",
                "last_error": "activate rejected: hash mismatch",
            }), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack("tok-2", 1.0, "activated:new")
            self.assertEqual(rc, 1)

    def test_ack_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            sha = "b" * 64
            status.write_text(json.dumps({
                "last_cmd_token": "tok-3", "last_result": "activated:new",
                "last_error": "", "current_id": "new",
                "current_sha256": sha, "reload_count": 3,
            }), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack("tok-3", 1.0, "activated:new",
                                            expect_sha256=sha)
            self.assertEqual(rc, 0)

    def test_ack_same_id_failure_not_fake_success(self):
        """R2 H2: 同 id 先成功后失败，旧 activated:<id> 残留 +
        last_error 非空（或 last_result=failed）ack 必须 rc=1。"""
        for result in ("activated:v1", "failed", "reload_failed:v1",
                       "reload_unconfirmed:v1"):
            with tempfile.TemporaryDirectory() as tmp:
                status = Path(tmp) / "status.json"
                status.write_text(json.dumps({
                    "last_cmd_token": "tok-4", "last_result": result,
                    "last_error": "activate rejected: garbage",
                    "current_id": "v1", "current_sha256": "c" * 64,
                }), encoding="utf-8")
                with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                    rc = modelctl._ota_wait_ack(
                        "tok-4", 1.0, "activated:v1",
                        expect_sha256="c" * 64)
                self.assertEqual(rc, 1, result)

    def test_ack_pending_then_activated(self):
        """R2: pending_reload 期间继续等，终态 activated 才 rc=0。"""
        import threading
        import time as _time
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            sha = "d" * 64
            status.write_text(json.dumps({
                "last_cmd_token": "tok-5",
                "last_result": "pending_reload:v2", "last_error": "",
            }), encoding="utf-8")

            def flip():
                _time.sleep(0.35)
                status.write_text(json.dumps({
                    "last_cmd_token": "tok-5",
                    "last_result": "activated:v2", "last_error": "",
                    "current_id": "v2", "current_sha256": sha,
                    "reload_count": 1,
                }), encoding="utf-8")
            threading.Thread(target=flip, daemon=True).start()
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                rc = modelctl._ota_wait_ack("tok-5", 3.0, "activated:v2",
                                            expect_sha256=sha)
            self.assertEqual(rc, 0)

    def test_seq_tokens_unique(self):
        with tempfile.TemporaryDirectory() as tmp:
            cmd_file = Path(tmp) / "cmd.json"
            with mock.patch.object(modelctl, "OTA_CMD_FILE", cmd_file):
                a = modelctl._ota_write_cmd({"cmd": "status"})
                b = modelctl._ota_write_cmd({"cmd": "status"})
            self.assertNotEqual(a, b)


class TestOtaPushBinding(unittest.TestCase):
    def _push_args(self, path, force=False):
        import argparse
        return argparse.Namespace(path=str(path), id=None, force=force,
                                  no_wait=False, wait_timeout=1.0)

    def test_push_sibling_evil_file_rejected(self):
        """R2 H1: gate 验 model.txt、payload 推同目录 evil.txt 拒绝，
        且不得写出命令文件。"""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            text = "model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(work, text, sha)
            evil = art / "evil.txt"
            evil.write_text("evil-model\n", encoding="utf-8")
            cmd_file = work / "cmd.json"
            with mock.patch.object(modelctl, "OTA_CMD_FILE", cmd_file):
                rc = modelctl.cmd_ota_push(self._push_args(evil))
            self.assertEqual(rc, 1)
            self.assertFalse(cmd_file.exists())

    def test_push_bound_file_payload_sha_is_eval_sha(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            text = "model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(work, text, sha)
            cmd_file = work / "cmd.json"
            status = work / "status.json"
            # 节点 ack 模拟：命令写入后回 activated + current_sha256
            orig_write = modelctl._ota_write_cmd

            def write_and_ack(payload):
                token = orig_write(payload)
                status.write_text(json.dumps({
                    "last_cmd_token": token,
                    "last_result": "activated:model",
                    "last_error": "", "current_id": "model",
                    "current_sha256": sha, "reload_count": 1,
                }), encoding="utf-8")
                return token
            with mock.patch.object(modelctl, "OTA_CMD_FILE", cmd_file), \
                    mock.patch.object(modelctl, "OTA_STATUS_FILE", status), \
                    mock.patch.object(modelctl, "_ota_write_cmd",
                                      write_and_ack):
                rc = modelctl.cmd_ota_push(self._push_args(art / "model.txt"))
            self.assertEqual(rc, 0)
            payload = json.loads(cmd_file.read_text(encoding="utf-8"))
            self.assertEqual(payload["sha256"], sha)
            self.assertEqual(payload["path"],
                             str((art / "model.txt").resolve()))


class TestGateHashBindingR2(unittest.TestCase):
    def test_closed_loop_missing_hash_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = "model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(Path(tmp), text, sha)
            closed = json.loads(
                (art / "closed_loop_eval.json").read_text(encoding="utf-8"))
            del closed["model_sha256"]
            (art / "closed_loop_eval.json").write_text(
                json.dumps(closed), encoding="utf-8")
            errors = modelctl.promote_gate(art)
            self.assertTrue(
                any("closed_loop" in e and "model_sha256" in e
                    for e in errors), errors)

    def test_closed_loop_hash_mismatch_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = "model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(Path(tmp), text, sha)
            closed = json.loads(
                (art / "closed_loop_eval.json").read_text(encoding="utf-8"))
            closed["model_sha256"] = "0" * 64
            (art / "closed_loop_eval.json").write_text(
                json.dumps(closed), encoding="utf-8")
            errors = modelctl.promote_gate(art)
            self.assertTrue(any("闭环" in e for e in errors), errors)

    def _onnx_artifact(self, work, data_sha_in_shadow):
        import time
        art = work / "models" / "onnx_v001"
        art.mkdir(parents=True)
        (art / "model.onnx").write_bytes(b"onnx-bytes")
        (art / "model.onnx.data").write_bytes(b"weights-v1")
        (art / "manifest.json").write_text(json.dumps({
            "backend": "onnx", "model_path": "model.onnx",
        }), encoding="utf-8")
        shadow = {
            "schema": "flowengine.shadow_eval.v1",
            "created_unix_ms": int(time.time() * 1000),
            "evaluator_result": "PASS",
            "shadow_speed_mae": 0.1, "shadow_n": 100,
            "shadow_steer_mae": 0.01,
            "model_sha256": hashlib.sha256(b"onnx-bytes").hexdigest(),
        }
        if data_sha_in_shadow is not None:
            shadow["model_data_sha256"] = data_sha_in_shadow
        (art / "shadow_eval.json").write_text(
            json.dumps(shadow), encoding="utf-8")
        return art

    def test_onnx_data_missing_hash_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            art = self._onnx_artifact(Path(tmp), None)
            errors = modelctl.promote_gate(art)
            self.assertTrue(
                any("model_data_sha256" in e for e in errors), errors)

    def test_onnx_data_hash_mismatch_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            art = self._onnx_artifact(Path(tmp), "0" * 64)
            errors = modelctl.promote_gate(art)
            self.assertTrue(
                any("onnx.data" in e for e in errors), errors)

    def test_onnx_data_matching_hash_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            data_sha = hashlib.sha256(b"weights-v1").hexdigest()
            art = self._onnx_artifact(Path(tmp), data_sha)
            self.assertEqual(modelctl.promote_gate(art), [])



class TestOtaAckR3(unittest.TestCase):
    def _wait(self, status_dict, seq, expect, sha=None):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps(status_dict), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                return modelctl._ota_wait_ack(seq, 1.0, expect,
                                              expect_sha256=sha)

    def test_ack_prefix_v10_not_v1(self):
        """R3 H2: activated:v10 不得冒充 activated:v1（亲跑实锤形态）。"""
        sha = "e" * 64
        rc = self._wait({
            "last_cmd_token": "tok-r3", "last_result": "activated:v10",
            "last_error": "", "current_id": "v10",
            "current_sha256": sha,
        }, "tok-r3", "activated:v1", sha)
        self.assertEqual(rc, 1)

    def test_ack_current_id_mismatch_rejected(self):
        sha = "e" * 64
        rc = self._wait({
            "last_cmd_token": "tok-r3", "last_result": "activated:v1",
            "last_error": "", "current_id": "v10",
            "current_sha256": sha,
        }, "tok-r3", "activated:v1", sha)
        self.assertEqual(rc, 1)

    def test_ack_busy_rejected_immediate(self):
        rc = self._wait({
            "last_cmd_token": "tok-first",
            "last_result": "pending_reload:v1", "last_error": "",
            "last_rejected_token": "tok-second",
            "last_rejected_result": "busy:pending_reload:v1",
        }, "tok-second", "activated:v2")
        self.assertEqual(rc, 1)

    def test_ack_rollback_current_id_checked(self):
        bad = self._wait({
            "last_cmd_token": "tok-rb", "last_result": "rollback:v0",
            "last_error": "", "current_id": "v9",
        }, "tok-rb", "rollback:")
        self.assertEqual(bad, 1)
        good = self._wait({
            "last_cmd_token": "tok-rb", "last_result": "rollback:v0",
            "last_error": "", "current_id": "v0",
        }, "tok-rb", "rollback:")
        self.assertEqual(good, 0)

    def test_promote_onnx_pair_main_failure_restores_data(self):
        """R3: .onnx.data 已拷、主文件拷贝失败 → 恢复旧 .data 配对。"""
        import argparse
        import time as _time
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            art = work / "models" / "onnx_v001"
            art.mkdir(parents=True)
            (art / "model.onnx").write_bytes(b"onnx-new")
            (art / "model.onnx.data").write_bytes(b"weights-new")
            (art / "manifest.json").write_text(json.dumps({
                "backend": "onnx", "model_path": "model.onnx",
            }), encoding="utf-8")
            (art / "shadow_eval.json").write_text(json.dumps({
                "schema": "flowengine.shadow_eval.v1",
                "created_unix_ms": int(_time.time() * 1000),
                "evaluator_result": "PASS", "shadow_speed_mae": 0.1,
                "shadow_n": 100, "shadow_steer_mae": 0.01,
                "model_sha256": hashlib.sha256(b"onnx-new").hexdigest(),
                "model_data_sha256":
                    hashlib.sha256(b"weights-new").hexdigest(),
            }), encoding="utf-8")
            (art / "closed_loop_eval.json").write_text(json.dumps({
                "created_unix_ms": int(_time.time() * 1000),
                "evaluator_result": "PASS",
                "model_sha256": hashlib.sha256(b"onnx-new").hexdigest(),
                "scenarios": {
                    n: {"result": "PASS"}
                    for n in modelctl.PROMOTE_CLOSED_LOOP_SCENARIOS},
            }), encoding="utf-8")
            runtime = work / "runtime" / "model.onnx"
            runtime.parent.mkdir(parents=True)
            runtime.write_bytes(b"onnx-old")
            data_dest = runtime.with_suffix(".onnx.data")
            data_dest.write_bytes(b"weights-old")
            real_copy = modelctl.atomic_copy_verified

            def flaky_copy(src, dst, sha):
                if Path(dst) == runtime:
                    raise OSError("simulated main copy failure")
                return real_copy(src, dst, sha)
            args = argparse.Namespace(
                artifact=str(art), runtime_model=str(runtime),
                force=False, json=False)
            with mock.patch.object(modelctl, "atomic_copy_verified",
                                   flaky_copy):
                rc = modelctl.cmd_promote(args)
            self.assertEqual(rc, 1)
            self.assertEqual(runtime.read_bytes(), b"onnx-old")
            self.assertEqual(data_dest.read_bytes(), b"weights-old")


class TestOtaAckR4(unittest.TestCase):
    def _wait(self, status_dict, seq, expect, timeout=1.0):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps(status_dict), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                return modelctl._ota_wait_ack(seq, timeout, expect)

    def test_ack_busy_ring_first_rejection_survives_second(self):
        """R4 G1: 两条 BUSY 先后到达，单槽 last_rejected_* 已被第二条
        覆盖，第一条仍须按 rejected[] 环形表立即 rc=1，不等超时。"""
        import time as _time
        start = _time.time()
        rc = self._wait({
            "last_cmd_token": "tok-first",
            "last_result": "pending_reload:v1", "last_error": "",
            "last_rejected_token": "tok-third",
            "last_rejected_result": "busy:pending_reload:v1",
            "rejected": [
                {"token": "tok-second",
                 "result": "busy:pending_reload:v1"},
                {"token": "tok-third",
                 "result": "busy:pending_reload:v1"},
            ],
        }, "tok-second", "activated:v2", timeout=5.0)
        self.assertEqual(rc, 1)
        self.assertLess(_time.time() - start, 2.0)

    def test_ack_busy_ring_malformed_entries_ignored(self):
        """R4: rejected[] 畸形（非 list/非 dict）不崩、不误拒，
        pending 形态继续等到超时 rc=1。"""
        for rejected in ("junk", [42, {"no_token": 1}, None]):
            rc = self._wait({
                "last_cmd_token": "tok-first",
                "last_result": "pending_reload:v1", "last_error": "",
                "rejected": rejected,
            }, "tok-second", "activated:v2", timeout=0.3)
            self.assertEqual(rc, 1, rejected)

    def _onnx_no_data_artifact(self, work):
        import time as _time
        art = work / "models" / "onnx_v002"
        art.mkdir(parents=True)
        (art / "model.onnx").write_bytes(b"onnx-self-contained")
        (art / "manifest.json").write_text(json.dumps({
            "backend": "onnx", "model_path": "model.onnx",
        }), encoding="utf-8")
        sha = hashlib.sha256(b"onnx-self-contained").hexdigest()
        (art / "shadow_eval.json").write_text(json.dumps({
            "schema": "flowengine.shadow_eval.v1",
            "created_unix_ms": int(_time.time() * 1000),
            "evaluator_result": "PASS", "shadow_speed_mae": 0.1,
            "shadow_n": 100, "shadow_steer_mae": 0.01,
            "model_sha256": sha,
        }), encoding="utf-8")
        (art / "closed_loop_eval.json").write_text(json.dumps({
            "created_unix_ms": int(_time.time() * 1000),
            "evaluator_result": "PASS", "model_sha256": sha,
            "scenarios": {n: {"result": "PASS"}
                          for n in modelctl.PROMOTE_CLOSED_LOOP_SCENARIOS},
        }), encoding="utf-8")
        return art

    def test_promote_stale_unpaired_data_removed(self):
        """R4 G5: 源无 .onnx.data、runtime 旁有旧权重 → promote 成功
        后旧 .data 必须清掉，不与新主文件混搭。"""
        import argparse
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            art = self._onnx_no_data_artifact(work)
            runtime = work / "runtime" / "model.onnx"
            runtime.parent.mkdir(parents=True)
            runtime.write_bytes(b"onnx-old")
            data_dest = runtime.with_suffix(".onnx.data")
            data_dest.write_bytes(b"weights-stale")
            args = argparse.Namespace(
                artifact=str(art), runtime_model=str(runtime),
                force=False, json=False)
            rc = modelctl.cmd_promote(args)
            self.assertEqual(rc, 0)
            self.assertEqual(runtime.read_bytes(), b"onnx-self-contained")
            self.assertFalse(data_dest.exists())

    def test_promote_main_failure_keeps_stale_data(self):
        """R4 G5 负例：主文件拷贝失败时旧配对（含旧 .data）保持原样，
        清理只发生在提交点之后。"""
        import argparse
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            art = self._onnx_no_data_artifact(work)
            runtime = work / "runtime" / "model.onnx"
            runtime.parent.mkdir(parents=True)
            runtime.write_bytes(b"onnx-old")
            data_dest = runtime.with_suffix(".onnx.data")
            data_dest.write_bytes(b"weights-stale")
            real_copy = modelctl.atomic_copy_verified

            def flaky_copy(src, dst, sha):
                if Path(dst) == runtime:
                    raise OSError("simulated main copy failure")
                return real_copy(src, dst, sha)
            args = argparse.Namespace(
                artifact=str(art), runtime_model=str(runtime),
                force=False, json=False)
            with mock.patch.object(modelctl, "atomic_copy_verified",
                                   flaky_copy):
                rc = modelctl.cmd_promote(args)
            self.assertEqual(rc, 1)
            self.assertEqual(runtime.read_bytes(), b"onnx-old")
            self.assertEqual(data_dest.read_bytes(), b"weights-stale")

    def test_promote_tiny_does_not_touch_onnx_data(self):
        """R4 G5 边界：tiny_mlp promote 不得删 runtime 旁的
        model.onnx.data（非本配对文件）。"""
        import argparse
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            text = "tiny-model\n"
            sha = hashlib.sha256(text.encode()).hexdigest()
            art = _write_artifact(work, text, sha)
            runtime = work / "runtime" / "model.txt"
            runtime.parent.mkdir(parents=True)
            runtime.write_text("old\n", encoding="utf-8")
            data_dest = runtime.with_suffix(".onnx.data")
            data_dest.write_bytes(b"weights-other-pair")
            args = argparse.Namespace(
                artifact=str(art), runtime_model=str(runtime),
                force=False, json=False)
            rc = modelctl.cmd_promote(args)
            self.assertEqual(rc, 0)
            self.assertEqual(data_dest.read_bytes(), b"weights-other-pair")


class TestOtaAckR5(unittest.TestCase):
    def _wait(self, status_dict, seq, expect, timeout=1.0):
        with tempfile.TemporaryDirectory() as tmp:
            status = Path(tmp) / "status.json"
            status.write_text(json.dumps(status_dict), encoding="utf-8")
            with mock.patch.object(modelctl, "OTA_STATUS_FILE", status):
                return modelctl._ota_wait_ack(seq, timeout, expect)

    def test_stale_rejected_entry_does_not_override_success(self):
        """R5 架构 G1 亲跑形态：同 token 既在 rejected[] 又全对账
        成功，终态判定先于 BUSY，必须 rc=0 不报假失败。"""
        rc = self._wait({
            "last_cmd_token": "tok-reused",
            "last_result": "activated:v2", "last_error": "",
            "current_id": "v2",
            "last_rejected_token": "tok-reused",
            "last_rejected_result": "busy:pending_reload:v1",
            "rejected": [{"token": "tok-reused",
                          "result": "busy:pending_reload:v1"}],
        }, "tok-reused", "activated:v2")
        self.assertEqual(rc, 0)

    def test_stale_rejected_entry_does_not_override_failure(self):
        """R5: 本 token 终态失败同样先于陈旧 BUSY 条目，立即 rc=1
        且不误报 BUSY（失败原因以终态为准）。"""
        rc = self._wait({
            "last_cmd_token": "tok-reused",
            "last_result": "failed", "last_error": "sha mismatch",
            "current_id": "v1",
            "rejected": [{"token": "tok-reused",
                          "result": "busy:pending_reload:v1"}],
        }, "tok-reused", "activated:v2")
        self.assertEqual(rc, 1)

    def test_busy_rejection_still_immediate_while_pending(self):
        """R5 回归：pending 期间被拒（last_cmd_token 是在途命令）
        仍立即 BUSY rc=1，不等超时。"""
        import time as _time
        start = _time.time()
        rc = self._wait({
            "last_cmd_token": "tok-first",
            "last_result": "pending_reload:v1", "last_error": "",
            "rejected": [{"token": "tok-second",
                          "result": "busy:pending_reload:v1"}],
        }, "tok-second", "activated:v2", timeout=5.0)
        self.assertEqual(rc, 1)
        self.assertLess(_time.time() - start, 2.0)


if __name__ == "__main__":
    unittest.main()
