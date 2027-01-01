#!/usr/bin/env python3
"""Inspect and promote FlowEngine learning-loop model artifacts."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from shadow_contract import (  # noqa: E402
    PROMOTE_NUMERIC_CHECKS,
    PROMOTE_SHADOW_MAE_MAX,
    PROMOTE_SHADOW_MIN_N,
    shadow_value,
)

DEFAULT_MODELS_DIR = ROOT / "models"
DEFAULT_RUNTIME_MODEL = ROOT / "tools" / "train" / "model.txt"
TRAINING_STATE_DIR = DEFAULT_MODELS_DIR / ".training"
TRAINING_STATUS_FILE = TRAINING_STATE_DIR / "status.json"
TRAINING_PIDFILE = TRAINING_STATE_DIR / "job.pid"
TRAINING_LOGFILE = TRAINING_STATE_DIR / "job.log"


def load_manifest(artifact_dir: Path) -> dict:
    manifest_path = artifact_dir / "manifest.json"
    if not manifest_path.exists():
        return {}
    try:
        return json.loads(manifest_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return {"_error": "invalid manifest.json"}


def load_metrics(artifact_dir: Path) -> dict | None:
    metrics_path = artifact_dir / "metrics.json"
    if not metrics_path.exists():
        return None
    try:
        return json.loads(metrics_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return {"_error": "invalid metrics.json"}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def atomic_copy_verified(source: Path, dest: Path, expected_sha256: str) -> str:
    """原子复制并验哈希：tmp(mkstemp 同目录)+fsync+rename+fsync(目录)，
    落盘后复算 dest 哈希与期望一致才算成功。失败抛 OSError/ValueError，
    dest 保持原样（rename 前中止）或明确报错（rename 后校验失败）。"""
    import tempfile
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=dest.name + ".tmp", dir=str(dest.parent))
    tmp = Path(tmp_name)
    try:
        h = hashlib.sha256()
        with os.fdopen(fd, "wb") as out, source.open("rb") as inp:
            for chunk in iter(lambda: inp.read(65536), b""):
                h.update(chunk)
                out.write(chunk)
            out.flush()
            os.fsync(out.fileno())
        actual = h.hexdigest()
        if actual != expected_sha256:
            raise ValueError(
                f"content hash mismatch: {source} sha256={actual} "
                f"!= expected {expected_sha256} (evaluated file was swapped?)"
            )
        os.chmod(tmp, 0o644)
        os.replace(tmp, dest)
        # replace 后目录 fsync 失败 = 已提交、耐久性未证，不得抛错让
        # 调用方以为未落盘（⑯ R2，与 ota_txn.h 返回码 1 同口径）。
        try:
            dir_fd = os.open(str(dest.parent), os.O_RDONLY)
            try:
                os.fsync(dir_fd)
            finally:
                os.close(dir_fd)
        except OSError as e:
            print(f"warning: {dest} committed but dir fsync failed "
                  f"(durability unproven): {e}", file=sys.stderr)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    landed = sha256_file(dest)
    if landed != expected_sha256:
        raise ValueError(
            f"landed file hash mismatch: {dest} sha256={landed} "
            f"!= expected {expected_sha256}"
        )
    return landed


def iter_artifacts(models_dir: Path) -> list[tuple[Path, dict]]:
    if not models_dir.exists():
        return []
    artifacts = []
    for path in sorted(models_dir.iterdir()):
        if path.is_dir() and (path / "manifest.json").exists():
            artifacts.append((path, load_manifest(path)))
    return artifacts


def model_file_for_artifact(artifact_dir: Path, manifest: dict) -> Path:
    return artifact_dir / manifest.get("model_path", "model.txt")


def describe_artifact(artifact_dir: Path, manifest: dict) -> str:
    backend = manifest.get("backend", "unknown")
    model_format = manifest.get("model_format", "unknown")
    model_path = model_file_for_artifact(artifact_dir, manifest)
    dataset = manifest.get("dataset", {}) if isinstance(manifest.get("dataset"), dict) else {}
    sample_count = dataset.get("sample_count", "?")
    scenario = dataset.get("scenario", "unknown")
    runtime_note = "runtime-promotable" if backend in ("tiny_mlp", "onnx") else "sidecar/eval only"
    exists = "ok" if model_path.exists() else "missing-model"
    return (
        f"  {artifact_dir.name:<28} backend={backend:<9} format={model_format:<22} "
        f"samples={sample_count!s:<5} scenario={scenario:<12} {runtime_note} {exists}"
    )


def cmd_list(args: argparse.Namespace) -> int:
    runtime_model = Path(args.runtime_model)
    models_dir = Path(args.models_dir)

    print("FlowEngine models")
    print(f"  runtime tiny : {runtime_model}")
    print(f"  runtime state: {'present' if runtime_model.exists() else 'missing'}")
    print(f"  artifact dir : {models_dir}")

    artifacts = iter_artifacts(models_dir)
    if not artifacts:
        print("  artifacts    : none")
        return 0

    print("  artifacts:")
    for artifact_dir, manifest in artifacts:
        print(describe_artifact(artifact_dir, manifest))
    return 0


def cmd_inspect(args: argparse.Namespace) -> int:
    artifact_dir = Path(args.artifact)
    if not artifact_dir.is_dir():
        raise SystemExit(f"error: artifact directory not found: {artifact_dir}")

    manifest = load_manifest(artifact_dir)
    metrics = load_metrics(artifact_dir)

    print(f"artifact : {artifact_dir}")
    print(f"backend  : {manifest.get('backend', 'unknown')}")
    print(f"format   : {manifest.get('model_format', 'unknown')}")

    dataset = manifest.get("dataset", {}) if isinstance(manifest.get("dataset"), dict) else {}
    if dataset:
        dataset_desc = (
            f"{dataset.get('path', '?')} "
            f"({dataset.get('sample_count', '?')} samples, "
            f"scenario={dataset.get('scenario', '?')}, "
            f"schema={dataset.get('schema_version', '?')})"
        )
        print(f"dataset  : {dataset_desc}")

    training = manifest.get("training", {}) if isinstance(manifest.get("training"), dict) else {}
    if training:
        parts = [f"epochs={training.get('epochs', '?')}", f"lr={training.get('lr', '?')}",
                 f"hidden={training.get('hidden', '?')}"]
        if training.get("init_from"):
            parts.append(f"init_from={training['init_from']}")
        if training.get("final_mse_norm") is not None:
            parts.append(f"final_mse_norm={training['final_mse_norm']:.6f}")
        print(f"training : {', '.join(parts)}")

    in_schema = manifest.get("input_schema", {})
    out_schema = manifest.get("output_schema", {})
    if in_schema:
        features = in_schema.get("features", [])
        print(f"features : {len(features)} dims — {features}")
    if out_schema:
        print(f"labels   : {out_schema.get('labels', [])}")

    if metrics:
        print("\nmetrics:")
        skip = {"schema_version", "model", "dataset", "sample_count"}
        for key, value in metrics.items():
            if key in skip:
                continue
            print(f"  {key:<28} {value:.6f}" if isinstance(value, float) else f"  {key:<28} {value}")
    else:
        print("\nmetrics : not available (run temporal_train.py with --eval to generate)")

    return 0


# Epsilon for floating-point improvement comparison in diff output.
_METRIC_EPSILON = 1e-6
_DIFF_METRICS = [
    "mae_target_speed",
    "rmse_target_speed",
    "std_error",
    "mean_error",
    "max_abs_error",
    "p50_abs_error",
    "p90_abs_error",
    "p95_abs_error",
    "p99_abs_error",
]


def cmd_diff(args: argparse.Namespace) -> int:
    dir_a = Path(args.artifact_a)
    dir_b = Path(args.artifact_b)
    for path in (dir_a, dir_b):
        if not path.is_dir():
            raise SystemExit(f"error: artifact directory not found: {path}")

    manifest_a = load_manifest(dir_a)
    manifest_b = load_manifest(dir_b)
    metrics_a = load_metrics(dir_a)
    metrics_b = load_metrics(dir_b)

    def _fmt_backend(m: dict) -> str:
        return f"{m.get('backend', '?')} / {m.get('model_format', '?')}"

    def _fmt_samples(m: dict) -> str:
        d = m.get("dataset", {}) if isinstance(m.get("dataset"), dict) else {}
        return f"{d.get('sample_count', '?')} samples, scenario={d.get('scenario', '?')}"

    col = 32
    print(f"{'':>{col}}  {'A':>14}  {'B':>14}  {'delta':>14}")
    print(f"  {'artifact':<{col-2}}  {dir_a.name:>14}  {dir_b.name:>14}")
    print(f"  {'backend':<{col-2}}  {_fmt_backend(manifest_a):>14}  {_fmt_backend(manifest_b):>14}")
    print(f"  {'dataset':<{col-2}}  {_fmt_samples(manifest_a):>14}  {_fmt_samples(manifest_b):>14}")

    if metrics_a is None and metrics_b is None:
        print("\n  (no metrics.json in either artifact — run temporal_train.py with --eval)")
        return 0

    print()
    for key in _DIFF_METRICS:
        va = metrics_a.get(key) if metrics_a else None
        vb = metrics_b.get(key) if metrics_b else None
        if va is None and vb is None:
            continue
        sa = f"{va:.4f}" if isinstance(va, float) else "n/a"
        sb = f"{vb:.4f}" if isinstance(vb, float) else "n/a"
        if isinstance(va, float) and isinstance(vb, float):
            delta = vb - va
            sd = f"{delta:+.4f}"
            # Highlight improvement (lower error = better)
            marker = " ✓" if delta < -_METRIC_EPSILON else (" ✗" if delta > _METRIC_EPSILON else "")
            print(f"  {key:<{col-2}}  {sa:>14}  {sb:>14}  {sd:>14}{marker}")
        else:
            print(f"  {key:<{col-2}}  {sa:>14}  {sb:>14}")

    return 0


def cmd_promote(args: argparse.Namespace) -> int:
    # --json: read params from stdin (HTTP bridge path)
    if args.json:
        try:
            payload = json.loads(sys.stdin.read())
        except json.JSONDecodeError as e:
            print(json.dumps({"ok": False, "error": f"invalid JSON: {e}"}))
            return 1
        name = str(payload.get("name", "")).strip()
        if not name or not all(c.isalnum() or c in "._-" for c in name):
            print(json.dumps({"ok": False, "error": "invalid model name"}))
            return 1
        args.artifact = name
        if payload.get("runtime_model"):
            args.runtime_model = str(payload["runtime_model"])

    artifact_path = Path(args.artifact)
    runtime_model = Path(args.runtime_model)

    artifact_dir = artifact_path
    if not artifact_dir.is_dir():
        artifact_dir = DEFAULT_MODELS_DIR / args.artifact
        if not artifact_dir.is_dir():
            raise SystemExit(f"error: artifact not found: {args.artifact}")

    manifest = load_manifest(artifact_dir)
    backend = manifest.get("backend")
    # 2026-08-05: backend=onnx 也可 promote —— 训练侧导出 ONNX（含输入归一化
    # + 输出反归一化折叠），inference_node 用 onnx_backend 加载（HAVE_ONNXRUNTIME）。
    # pytorch/temporal 仍需 torch_sidecar（不进 C runtime）。
    if backend not in ("tiny_mlp", "onnx"):
        raise SystemExit(
            f"error: only backend=tiny_mlp/onnx artifacts can be promoted to C runtime; got {backend!r}. "
            "Use torch_sidecar.py for PyTorch artifacts."
        )

    source = model_file_for_artifact(artifact_dir, manifest)
    if not source.exists():
        raise SystemExit(f"error: model file not found: {source}")
    data_src = source.with_suffix(".onnx.data") if source.suffix == ".onnx" else None

    # 哈希在 gate 前算：gate 判完再算，gate 期间换文件会被绑成
    # 「评估对象」（⑯ R2）。非 force 时复制期望哈希取评估绑定值。
    source_sha256_before = sha256_file(source)
    data_sha256_before = (sha256_file(data_src)
                          if data_src is not None and data_src.exists() else None)

    # ── 晋级门禁（Phase 2.2）──
    gate_errors = promote_gate(artifact_dir, force=getattr(args, "force", False))
    if gate_errors:
        for err in gate_errors:
            print(f"  GATE FAIL: {err}", file=sys.stderr)
        raise SystemExit(
            "error: promote rejected by gate. Run "
            f"`python3 tools/learning_loop.py --eval-only {artifact_dir.name}` "
            "to refresh shadow_eval.json, or use --force to override (not recommended)."
        )

    # 内容哈希绑定：非 force 时期望哈希 = shadow_eval 绑定值（gate 已
    # 验当前文件与它一致）；force 时绑 gate 前现算值。复制边拷边验、
    # 落盘复算，评估后/gate 中换文件在此被拒。
    if getattr(args, "force", False):
        source_sha256 = source_sha256_before
        data_sha256 = data_sha256_before
    else:
        shadow = {}
        try:
            shadow = json.loads(
                (artifact_dir / "shadow_eval.json").read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            pass
        source_sha256 = shadow.get("model_sha256") or source_sha256_before
        data_sha256 = shadow.get("model_data_sha256") or data_sha256_before
    # ONNX 外置权重：torch.onnx.export 可能把权重写 model.onnx.data
    #（实测 23→64→32 模型 14KB 权重外置）。不拷则 runtime 加载报
    # "External data path does not exist"。文件名保持 .onnx.data 后缀。
    # 双文件非原子收口（⑯ R3）：先双验源哈希（任一不符 dest 全不动），
    # 再拷 .data（旧 .data 先备份），最后拷主文件为提交点；主文件失败
    # 恢复旧 .data，绝不留「新主文件+旧权重」或反之的混搭静默成功。
    data_dest = runtime_model.with_suffix(".onnx.data")
    has_data = data_src is not None and data_src.exists()
    if has_data:
        if not data_sha256 or sha256_file(data_src) != data_sha256:
            print("error: promote .onnx.data hash mismatch; "
                  "runtime untouched", file=sys.stderr)
            return 1
    if sha256_file(source) != source_sha256:
        print("error: promote model hash mismatch; runtime untouched",
              file=sys.stderr)
        return 1
    data_backup = None
    if has_data and data_dest.exists():
        data_backup = data_dest.with_suffix(".onnx.data.bak")
        shutil.copyfile(data_dest, data_backup)
    try:
        if has_data:
            atomic_copy_verified(data_src, data_dest, data_sha256)
        atomic_copy_verified(source, runtime_model, source_sha256)
    except (OSError, ValueError) as e:
        # 主文件未提交：恢复旧 .data（或删除新 .data），保持旧配对
        try:
            if has_data:
                if data_backup is not None and data_backup.exists():
                    os.replace(data_backup, data_dest)
                elif data_dest.exists():
                    data_dest.unlink()
        except OSError as restore_err:
            print(f"error: promote failed AND .onnx.data restore "
                  f"failed: {restore_err}; runtime pair may be mixed, "
                  f"manual check required", file=sys.stderr)
            return 1
        print(f"error: promote copy failed: {e}; runtime pair unchanged",
              file=sys.stderr)
        return 1
    if data_src is not None and not has_data and data_dest.exists():
        # 源无 .onnx.data 而 runtime 旁有旧权重：新主文件若引用外置
        # 数据名会混搭旧权重静默加载（⑯ R4 G5）。主文件提交点后清掉
        # 无配对旧 .data；清理失败明说不假成功。
        try:
            data_dest.unlink()
            print(f"removed stale unpaired {data_dest}")
        except OSError as e:
            print(f"error: promoted {runtime_model} but failed to remove "
                  f"stale unpaired {data_dest}: {e}; manual check required",
                  file=sys.stderr)
            return 1
    if data_backup is not None:
        data_backup.unlink(missing_ok=True)
    if has_data:
        print(f"promoted {data_src} -> {data_dest}")
    print(f"promoted {source} -> {runtime_model} sha256={source_sha256}")
    return 0


# ─────────────────────────────────────────────────────────────
#  Promote 门禁 (Phase 2.2)
# ─────────────────────────────────────────────────────────────

# 影子门禁阈值唯一事实源 = tools/shadow_contract.py（与 evaluate_shadow_mode、
# learning_loop 共用）。这里只保留"年龄/闭环场景"这类 promote 专属常量。
# shadow_eval.json 最大年龄（秒）：过旧的评估结论不能为当前代码/场景背书。
PROMOTE_SHADOW_MAX_AGE_S = 7 * 24 * 3600
# 闭环安全评估 (eval_closed_loop.py) 结果最大年龄（秒）。
# 这是"能不能用"的硬门禁：模型会倒车/横漂/冲出路面/撞车 = 不可用，
# 即使影子 MAE 好看也禁止 promote。过旧或缺失 = 无法判定，按 require 拒绝。
PROMOTE_CLOSED_LOOP_MAX_AGE_S = 7 * 24 * 3600
# 闭环评估必须覆盖的场景（缺任一 = 覆盖不全，按 require 拒绝）。
PROMOTE_CLOSED_LOOP_SCENARIOS = ("cruise", "lead", "emergency")
# 场景矩阵 baseline 目录（scenario_regression.py --update-baseline 生成）。
SCENARIO_BASELINE_DIR = ROOT / "tests" / "baseline"


def promote_gate(artifact_dir: Path, force: bool = False) -> list[str]:
    """晋级门禁：无法判定 ≠ 通过（require 语义，与 evaluator 门禁哲学一致）。

    返回拒绝原因列表；空列表 = 放行。--force 只打印警告不拦截。
    """
    errors: list[str] = []

    shadow_path = artifact_dir / "shadow_eval.json"
    if not shadow_path.exists():
        errors.append(
            f"missing {shadow_path.name} — 未做影子评估。先跑 tools/learning_loop.py"
        )
    else:
        try:
            shadow = json.loads(shadow_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            shadow = None
        if not isinstance(shadow, dict):
            errors.append(f"invalid {shadow_path.name}")
        else:
            age = time.time() - float(shadow.get("created_unix_ms", 0)) / 1000.0
            if age > PROMOTE_SHADOW_MAX_AGE_S:
                errors.append(
                    f"shadow_eval.json 已过期 ({age / 86400.0:.1f} 天前) — 重新评估"
                )
            if shadow.get("evaluator_result") != "PASS":
                errors.append(
                    f"影子评估 evaluator 结果 = {shadow.get('evaluator_result')!r} (要求 PASS)"
                )
            # 内容哈希绑定：评估结论只对评估时那份模型文件有效。
            # 缺哈希 = 无法判定评估的是不是当前文件，按 require 拒绝；
            # 哈希不符 = 评估后换过文件，拒绝。--force 可覆盖并留痕。
            eval_sha = shadow.get("model_sha256")
            if not eval_sha:
                errors.append(
                    "shadow_eval.json 缺 model_sha256 — 评估未绑模型内容，"
                    "无法确认评估对象即当前文件。重新跑 learning_loop 影子评估"
                )
            else:
                manifest0 = load_manifest(artifact_dir)
                model_file0 = model_file_for_artifact(artifact_dir, manifest0)
                if not model_file0.exists():
                    errors.append(f"模型文件不存在: {model_file0}")
                elif sha256_file(model_file0) != eval_sha:
                    errors.append(
                        "模型内容与影子评估不一致 (sha256 mismatch) — "
                        "评估后文件被替换，重新评估"
                    )
            if not shadow.get("shadow_gate_supported", True):
                # direct_control 模型：shadow_speed_mae 物理无意义，本次放过；
                # 闭环门禁（下方）独立判定，不依赖本字段。
                pass
            else:
                mae = shadow.get("shadow_speed_mae_settled")
                n   = shadow.get("shadow_settled_n")
                if mae is None:
                    mae = shadow.get("shadow_speed_mae")
                    n   = shadow.get("shadow_n")
                if mae is None:
                    errors.append("shadow_speed_mae 缺失 — sidecar 未生成，模型没真正跑过影子")
                elif float(mae) > PROMOTE_SHADOW_MAE_MAX:
                    errors.append(
                        f"shadow_speed_mae={float(mae):.2f} m/s 超阈值 {PROMOTE_SHADOW_MAE_MAX:.1f}"
                    )
                if n is not None and int(n) < PROMOTE_SHADOW_MIN_N:
                    errors.append(f"shadow_n={n} < {PROMOTE_SHADOW_MIN_N}，评估样本太少不可信")

                # 横向/轨迹指标：门禁表在 shadow_contract.PROMOTE_NUMERIC_CHECKS，
# 与 evaluate_shadow_mode 的阈值同源。missing_required=True 的项
# （转向偏差）缺字段即"无法判定"→ 拒绝；其余有则判、无则跳过。
                for key, alias, limit, unit, required in PROMOTE_NUMERIC_CHECKS:
                    value = shadow_value(shadow, key, alias)
                    if value is None:
                        if required:
                            errors.append(
                                f"{key} 缺失 — sidecar 未采集该指标，无法判定"
                                f"模型与规则控制的一致性"
                            )
                        continue
                    if float(value) > limit:
                        errors.append(
                            f"{key}={float(value):.3f} {unit} 超阈值 "
                            f"{limit:.2f} {unit}"
                        )

    # ONNX 外置权重绑定（⑯ R2）：.onnx.data 是模型本体的一部分，
    # 评估只绑 .onnx 时换 data 文件等于换模型。存在 data 即要求
    # shadow_eval 带 model_data_sha256 且与当前文件一致。
    manifest_d = load_manifest(artifact_dir)
    model_file_d = model_file_for_artifact(artifact_dir, manifest_d)
    if model_file_d.suffix == ".onnx":
        data_file_d = model_file_d.with_suffix(".onnx.data")
        if data_file_d.exists():
            shadow_d = {}
            try:
                shadow_d = json.loads(
                    shadow_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                pass
            eval_data_sha = shadow_d.get("model_data_sha256") if isinstance(shadow_d, dict) else None
            if not eval_data_sha:
                errors.append(
                    "shadow_eval.json 缺 model_data_sha256 — .onnx.data "
                    "未绑评估内容，无法确认评估对象即当前权重。重新评估")
            elif sha256_file(data_file_d) != eval_data_sha:
                errors.append(
                    ".onnx.data 内容与影子评估不一致 (sha256 mismatch) — "
                    "评估后权重被替换，重新评估")

    # 闭环安全评估门禁（Phase 0 — 2026-08）。
    # 影子 MAE 只衡量"像不像 teacher"，不衡量"能不能用"。模型会倒车/横漂/冲路沿/
    # 撞车时，必须由 eval_closed_loop.py 的闭环场景判定 FAIL。缺失/过期/覆盖不全
    # 均按 require 拒绝（无法判定 ≠ 通过）。
    # ONNX teacher 当前只输出 target_speed，不直接产生 throttle/brake/steer，
    # 因而不适用执行量模型的自行车闭环门禁；它仍必须通过真实 demo 影子门禁。
    manifest = load_manifest(artifact_dir)
    requires_closed_loop = manifest.get("backend") != "onnx"
    closed_path = artifact_dir / "closed_loop_eval.json"
    if requires_closed_loop and not closed_path.exists():
        errors.append(
            f"missing {closed_path.name} — 未做闭环安全评估。先跑 "
            f"`python3 tools/train_e2e/eval_closed_loop.py --model {artifact_dir.name}/model.txt "
            f"--output {artifact_dir.name}/closed_loop_eval.json`"
        )
    elif requires_closed_loop:
        try:
            closed = json.loads(closed_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            closed = None
        if not isinstance(closed, dict):
            errors.append(f"invalid {closed_path.name}")
        else:
            age = time.time() - float(closed.get("created_unix_ms", 0)) / 1000.0
            if age > PROMOTE_CLOSED_LOOP_MAX_AGE_S:
                errors.append(
                    f"closed_loop_eval.json 已过期 ({age / 86400.0:.1f} 天前) — 重新评估"
                )
            if closed.get("evaluator_result") != "PASS":
                failed = [n for n, r in closed.get("scenarios", {}).items()
                          if r.get("result") == "FAIL"]
                err = (f"闭环评估 = {closed.get('evaluator_result')!r} (要求 PASS)"
                       + (f"；FAIL 场景: {failed}" if failed else ""))
                errors.append(err)
            scenarios = closed.get("scenarios", {})
            missing = [s for s in PROMOTE_CLOSED_LOOP_SCENARIOS if s not in scenarios]
            if missing:
                errors.append(f"闭环评估覆盖不全，缺场景: {missing}")
            # 闭环结论绑模型内容（⑯ R2）：旧版不绑哈希，PASS 可对应
            # 另一份模型。缺哈希/不符按 require 拒绝。
            closed_sha = closed.get("model_sha256")
            if not closed_sha:
                errors.append(
                    "closed_loop_eval.json 缺 model_sha256 — 闭环结论未绑"
                    "模型内容，无法确认评估对象即当前文件。重新跑闭环评估")
            else:
                model_file_c = model_file_for_artifact(
                    artifact_dir, load_manifest(artifact_dir))
                if not model_file_c.exists():
                    errors.append(f"模型文件不存在: {model_file_c}")
                elif sha256_file(model_file_c) != closed_sha:
                    errors.append(
                        "模型内容与闭环评估不一致 (sha256 mismatch) — "
                        "评估后文件被替换，重新跑闭环评估")

    # 场景矩阵不退化 hook：baseline 存在才启用（Phase 1 交付后自动生效）。
    # baseline 缺失时明示跳过而不是静默通过——但不算拒绝理由（该门禁归 CI）。
    if not SCENARIO_BASELINE_DIR.is_dir() or not any(SCENARIO_BASELINE_DIR.glob("*.json")):
        print("  gate note: 场景矩阵 baseline 缺失 (tests/baseline/)，跳过该检查 "
              "(先 `python3 ci/evaluators/scenario_regression.py --update-baseline`)")

    if errors and force:
        for err in errors:
            print(f"  GATE OVERRIDDEN (--force): {err}", file=sys.stderr)
        return []
    return errors


# ─────────────────────────────────────────────────────────────
#  Training 子命令 (Stage 0: 后台训练协调)
# ─────────────────────────────────────────────────────────────

def _write_status(status: dict) -> None:
    TRAINING_STATE_DIR.mkdir(parents=True, exist_ok=True)
    tmp = TRAINING_STATUS_FILE.with_name("status.json.tmp")
    tmp.write_text(json.dumps(status, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(TRAINING_STATUS_FILE)


def _load_status() -> dict:
    """Load training status, always returns a dict with at least {"running": False}."""
    if TRAINING_STATUS_FILE.exists():
        try:
            s = json.loads(TRAINING_STATUS_FILE.read_text(encoding="utf-8"))
            s.setdefault("running", False)
            return s
        except json.JSONDecodeError:
            pass
    return {"running": False}


def _is_pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except (OSError, ProcessLookupError):
        return False


def _tail_logfile(lines: int = 50) -> list[str]:
    # 前端形状校验要求 log_tail 为字符串数组；此前返回整段字符串，
    # 训练一完成 status 即被判形状异常、UI 状态未知/列表不可用。
    if not TRAINING_LOGFILE.exists():
        return []
    try:
        content = TRAINING_LOGFILE.read_text(encoding="utf-8", errors="replace")
        return content.splitlines()[-lines:]
    except Exception:
        return []


def _supervisor_process(command: list[str], model_name: str, backend: str) -> None:
    TRAINING_STATE_DIR.mkdir(parents=True, exist_ok=True)
    logfile = TRAINING_LOGFILE.open("w", encoding="utf-8", buffering=1)
    try:
        proc = subprocess.Popen(command, stdout=logfile, stderr=subprocess.STDOUT, cwd=ROOT, text=True)
        TRAINING_PIDFILE.write_text(str(proc.pid) + "\n", encoding="utf-8")
        returncode = proc.wait()
        status = {
            "running": False,
            "command": command,
            "model_name": model_name,
            "backend": backend,
            "started_at": _load_status().get("started_at"),
            "pid": proc.pid,
            "returncode": returncode,
            "log_tail": _tail_logfile(100),
            "error": None if returncode == 0 else f"training exited with code {returncode}",
        }
    except Exception as e:
        status = {
            "running": False,
            "command": command,
            "model_name": model_name,
            "backend": backend,
            "started_at": _load_status().get("started_at"),
            "pid": None,
            "returncode": None,
            "log_tail": _tail_logfile(100),
            "error": str(e),
        }
    finally:
        logfile.close()
    _write_status(status)
    TRAINING_PIDFILE.unlink(missing_ok=True)


def _validate_model_name(name: str) -> str:
    name = name.strip()
    if not name or not all(c.isalnum() or c in "._-" for c in name):
        raise ValueError(f"invalid model name: {name!r}")
    return name


def _safe_int(value, param_name: str, min_val: int, max_val: int) -> int | None:
    if value is None:
        return None
    try:
        v = int(value)
        if not min_val <= v <= max_val:
            raise ValueError(f"{param_name} must be {min_val}–{max_val}, got {v}")
        return v
    except (ValueError, TypeError) as e:
        raise ValueError(f"invalid {param_name}: {e}") from e


def cmd_train_start(args: argparse.Namespace) -> int:
    # --json: read params from stdin (HTTP bridge path)
    if args.json:
        try:
            payload = json.loads(sys.stdin.read())
        except json.JSONDecodeError as e:
            print(json.dumps({"ok": False, "error": f"invalid JSON: {e}"}))
            return 1
        args.backend = str(payload.get("backend", "torch"))
        name = str(payload.get("name", "")).strip()
        if not name or not all(c.isalnum() or c in "._-" for c in name):
            print(json.dumps({"ok": False, "error": "invalid model name"}))
            return 1
        args.name = name
        if payload.get("epochs") is not None:
            args.epochs = int(payload["epochs"])
        if payload.get("hidden") is not None:
            args.hidden = int(payload["hidden"])
        if payload.get("run_demo_seconds") is not None:
            args.run_demo_seconds = int(payload["run_demo_seconds"])
        if payload.get("init_from"):
            args.init_from = str(payload["init_from"])

    backend = args.backend
    if backend not in ("torch", "tiny"):
        raise ValueError("backend must be torch or tiny")
    model_name = _validate_model_name(args.name)
    epochs = _safe_int(args.epochs, "epochs", 1, 100000)
    hidden = _safe_int(args.hidden, "hidden", 1, 4096)
    run_demo = _safe_int(args.run_demo_seconds, "run_demo_seconds", 1, 3600)
    input_file = args.input or str(Path("/tmp/flow_train_samples.jsonl"))

    status = _load_status()
    if status.get("running"):
        raise SystemExit("error: training job is already running")

    command = [sys.executable, "tools/train_demo_model.py", "--backend", backend, "--name", model_name]
    if epochs is not None:
        command.extend(["--epochs", str(epochs)])
    if hidden is not None:
        command.extend(["--hidden", str(hidden)])
    if run_demo is not None:
        command.extend(["--run-demo", str(run_demo)])
    if args.init_from:
        command.extend(["--init-from", args.init_from])

    status = {
        "running": True,
        "command": command,
        "model_name": model_name,
        "backend": backend,
        "started_at": int(time.time()),
        "pid": None,
        "returncode": None,
        "log_tail": [],
        "error": None,
    }
    _write_status(status)

    pid = os.fork()
    if pid == 0:
        os.setsid()
        child_pid = os.fork()
        if child_pid == 0:
            _supervisor_process(command, model_name, backend)
            sys.exit(0)
        else:
            sys.exit(0)
    else:
        os.waitpid(pid, 0)

    print(json.dumps({"ok": True, "job": status}, indent=2))
    return 0


def cmd_train_status(args: argparse.Namespace) -> int:
    models_dir = Path(args.models_dir)
    status = _load_status()
    if isinstance(status.get("log_tail"), str):
        # 旧状态文件 log_tail 为整段字符串，归一化为字符串数组契约
        status["log_tail"] = status["log_tail"].splitlines()

    if status.get("running") and status.get("pid"):
        if not _is_pid_alive(status["pid"]):
            status["running"] = False
            _write_status(status)

    artifacts = []
    if models_dir.exists():
        for path in sorted(models_dir.iterdir()):
            if path.is_dir() and path.name != ".training" and (path / "manifest.json").exists():
                manifest = load_manifest(path)
                backend = manifest.get("backend", "unknown")
                dataset = manifest.get("dataset", {}) if isinstance(manifest.get("dataset"), dict) else {}
                metrics_path = path / "metrics.json"
                metrics = None
                if metrics_path.exists():
                    try:
                        metrics = json.loads(metrics_path.read_text(encoding="utf-8"))
                    except Exception:
                        metrics = None
                artifacts.append({
                    "name": path.name,
                    "backend": backend,
                    "promotable": backend == "tiny_mlp",
                    # 前端 renderModelList 读 m.mtime/m.sample_count 顶层，
                    # 此前只在 manifest.dataset 里，列表永远「样本 ?」。
                    "mtime": (path / "manifest.json").stat().st_mtime,
                    "sample_count": dataset.get("sample_count"),
                    "manifest": manifest,
                    "metrics": metrics,
                })

    result = {
        "job": status,
        "models": artifacts,
    }
    print(json.dumps(result, indent=2))
    return 0


# ─────────────────────────────────────────────────────────────
#  OTA 子命令 (Stage 4: model_ota_node 交互)
# ─────────────────────────────────────────────────────────────

# 可用环境变量指向非默认实例（多实例/测试隔离）；节点侧对应 params
# cmd_file/status_file。默认仍是 /tmp 固定路径。
OTA_CMD_FILE    = Path(os.environ.get("FLOW_OTA_CMD_FILE",
                                      "/tmp/flow_ota_cmd.json"))
OTA_STATUS_FILE = Path(os.environ.get("FLOW_OTA_STATUS_FILE",
                                      "/tmp/flow_ota_status.json"))


def _ota_write_cmd(payload: dict) -> str:
    """原子写 OTA 命令（mkstemp+rename，JSON 序列化防引号注入），带唯一
    seq token 供 ack 对账。旧 seq=毫秒时间戳同毫秒并发串话（⑯ R2）。
    返回 token。写完不等于执行成功——调用方须等 ack。"""
    import secrets
    import tempfile
    seq = f"{time.time_ns()}-{os.getpid()}-{secrets.token_hex(4)}"
    payload = {**payload, "seq": seq}
    fd, tmp_name = tempfile.mkstemp(prefix="flow_ota_cmd.",
                             dir=str(OTA_CMD_FILE.parent))
    tmp = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(json.dumps(payload) + "\n")
            fh.flush()
            os.fsync(fh.fileno())
        os.chmod(tmp, 0o644)
        os.replace(tmp, OTA_CMD_FILE)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    print(f"OTA command queued -> {OTA_CMD_FILE} seq={seq}")
    return seq


def _ota_wait_ack(seq: str, timeout_s: float, expect_prefix: str,
                  expect_sha256: str | None = None) -> int:
    """等 model_ota_node 在 status 文件确认本 token 的执行结果。

    成功须同时：last_cmd_token==seq、last_result 与期望**精确相等**
    （expect_prefix 带 id 时；activated:v10 不得冒充 activated:v1，
    ⑯ R3 H2 亲跑实锤）、current_id 与期望 id 一致（ab_test 除外）、
    last_error 为空、（给定时期望）current_sha256 一致。expect 无 id
    （rollback:）时要求 result 形如 rollback:<id> 且 current_id==<id>。
    pending* 继续等；failed/reload_failed/reload_unconfirmed 立即失败
    ——后两者语义为「已提交未确认」：registry/runtime 已是新模型、
    inference 未证换模型，rc=1 不是「没变更」（⑯ R3 定案）。
    pending 期间被 BUSY 拒绝的命令按 rejected[] 环形表（回退
    last_rejected_token 单槽）立即 rc=1；但本 token 终态（成功
    全对账/失败）判定先于 BUSY，陈旧拒绝条目不压当前裁决（R5）。
    节点报错/超时返回 1，不假成功。"""
    deadline = time.time() + timeout_s
    last_seen = None
    while time.time() < deadline:
        try:
            status = json.loads(OTA_STATUS_FILE.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            status = None
        if isinstance(status, dict):
            last_seen = status
            # 终态判定先于 BUSY（⑯ R5）：环形表记的是拒绝历史，
            # 同 token 先被拒、后被接受并全对账成功（旧数字 seq
            # 客户端复用 token）时，成功是当前裁决、陈旧拒绝条目
            # 不得压过它报假失败（R4 架构 G1 亲跑实锤）。节点侧
            # 接受命令时亦清除同 token 旧条目，双保险。
            token = status.get("last_cmd_token")
            if token is None:  # 旧节点回退数字 seq 字符串比对
                token = status.get("last_cmd_seq")
            if str(token) == str(seq):
                result = str(status.get("last_result", ""))
                # pending 期间不判终态，落到下方 BUSY 判定：同 token
                # 与在途命令相同而被拒时，拒绝条目是唯一证据，跳过
                # 会借在途命令的 ack 假成功。节点 R5 接受时清除同
                # token 旧条目，distinct token 在途不会误判。
                if not result.startswith("pending"):
                    expect_id = expect_prefix.split(":", 1)[1] \
                        if ":" in expect_prefix else ""
                    if expect_id:
                        result_ok = result == expect_prefix
                        # ab_test:on/off 的后缀不是版本 id，不查 current_id
                        id_ok = (expect_prefix.startswith("ab_test:")
                                 or status.get("current_id") == expect_id)
                    else:
                        # rollback: —— result 须 rollback:<id> 且 current 对账
                        suffix = result[len(expect_prefix):] \
                            if result.startswith(expect_prefix) else ""
                        result_ok = bool(suffix)
                        id_ok = bool(suffix) and \
                            status.get("current_id") == suffix
                    if (result_ok and id_ok
                            and not status.get("last_error")
                            and (expect_sha256 is None
                                 or status.get("current_sha256")
                                 == expect_sha256)):
                        print(f"OTA ack ok: {result} "
                              f"current={status.get('current_id')} "
                              f"reload_count={status.get('reload_count')}")
                        return 0
                    print(f"error: OTA command failed: "
                          f"last_result={result!r} "
                          f"last_error={status.get('last_error')!r} "
                          f"current_id={status.get('current_id')!r} "
                          f"current_sha256={status.get('current_sha256')!r}",
                          file=sys.stderr)
                    if result.startswith(("reload_failed:",
                                          "reload_unconfirmed:")):
                        print("note: activation COMMITTED but inference "
                              "unconfirmed — registry/runtime already hold "
                              "the new model, inference may still run the "
                              "previous one, node health is degraded. "
                              "Retry push/rollback to re-confirm, or "
                              "restart inference on runtime. rc=1 does "
                              "NOT mean 'nothing changed'.",
                              file=sys.stderr)
                    return 1
            # BUSY 拒绝查环形表 rejected[]（⑯ R4）：单槽
            # last_rejected_* 会被第二条拒绝覆盖，第一条错过立即
            # 拒绝。旧节点无 rejected[] 时回退单槽字段。容量 32
            # （R5）：同一 pending 窗口超过 32 条拒绝时最旧被覆盖，
            # 该调用方退化为等满超时 rc=1（假失败非假成功）。
            busy_result = None
            if str(status.get("last_rejected_token", "")) == str(seq):
                busy_result = status.get("last_rejected_result") or "busy"
            else:
                rejected = status.get("rejected")
                if isinstance(rejected, list):
                    for entry in rejected:
                        if isinstance(entry, dict) and \
                                str(entry.get("token", "")) == str(seq):
                            busy_result = entry.get("result") or "busy"
                            break
            if busy_result is not None:
                print(f"error: OTA command rejected BUSY: "
                      f"{busy_result!r} "
                      f"(another activation awaiting inference ack; "
                      f"retry after it confirms)", file=sys.stderr)
                return 1
        time.sleep(0.1)
    print(f"error: OTA ack timeout after {timeout_s:.0f}s (seq={seq}); "
          f"model_ota_node may not be running or rejected the command. "
          f"last status: {last_seen}", file=sys.stderr)
    return 1

def _ota_dispatch(payload: dict, args: argparse.Namespace,
                  expect_prefix: str,
                  expect_sha256: str | None = None) -> int:
    seq = _ota_write_cmd(payload)
    if getattr(args, "no_wait", False):
        print("WARNING: --no-wait: command queued but UNCONFIRMED; "
              "check `modelctl ota status` for last_result/last_error",
              file=sys.stderr)
        return 0
    return _ota_wait_ack(seq, float(getattr(args, "wait_timeout", 35.0)),
                         expect_prefix, expect_sha256)


def cmd_ota_push(args: argparse.Namespace) -> int:
    """加载并激活一个新模型版本（通过 model_ota_node）。

    OTA 是模型**真正上车**的最后一道门 —— 此前它直接写命令文件，
    完全不问 promote_gate，等于影子评估/闭环门禁可以被 `ota push` 绕过。
    现在默认要求 path 所在目录是可验证 artifact（有 manifest.json）且
    promote_gate 放行；`--force` 保留人工逃生口（会打印被覆盖的原因）。
    命令带内容 sha256，节点激活时验哈希；默认等节点 ack 才报成功。

    ⑯ R2：path 必须就是 manifest 绑定的模型文件——旧实现 gate 验
    artifact 的 model.txt、payload 却推同目录任意 evil.txt（验 A 推 B，
    可靠性席亲跑 rc=0）。payload sha 非 force 取评估绑定值。
    """
    path = Path(args.path)
    if not path.exists():
        raise SystemExit(f"error: model file not found: {path}")

    artifact_dir = path.parent
    manifest = load_manifest(artifact_dir)
    gate_errors: list[str] = []
    if (artifact_dir / "manifest.json").is_file():
        bound = model_file_for_artifact(artifact_dir, manifest)
        if path.resolve() != bound.resolve():
            gate_errors.append(
                f"push 路径 {path} 不是 manifest 绑定模型文件 {bound} — "
                f"gate 评估对象与推送对象必须同一文件（验 A 推 B 拒绝）")
        gate_errors += promote_gate(artifact_dir)
    else:
        gate_errors = [
            f"{artifact_dir} 不是可验证 artifact（缺 manifest.json）—— 无法确认它"
            f"通过了影子/闭环门禁。先 `modelctl promote` 或用 --force 人工放行"
        ]

    if gate_errors:
        label = "OVERRIDDEN (--force)" if args.force else "REJECT"
        for err in gate_errors:
            print(f"  OTA GATE {label}: {err}", file=sys.stderr)
        if not args.force:
            print("error: OTA push blocked by promote gate", file=sys.stderr)
            return 1

    if args.force:
        payload_sha256 = sha256_file(path)
    else:
        shadow = {}
        try:
            shadow = json.loads(
                (artifact_dir / "shadow_eval.json").read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            pass
        payload_sha256 = shadow.get("model_sha256") if isinstance(shadow, dict) else None
        if not payload_sha256:
            print("error: shadow_eval.json 缺 model_sha256，拒绝 push",
                  file=sys.stderr)
            return 1

    version_id = args.id or path.stem
    # 绝对路径：节点 cwd 与 modelctl cwd 可能不同，相对路径会指错文件；
    # 节点侧另有 model_root 收紧校验。
    payload = {
        "cmd": "load",
        "id": version_id,
        "path": str(path.resolve()),
        "sha256": payload_sha256,
    }
    return _ota_dispatch(payload, args, f"activated:{version_id}",
                         expect_sha256=payload_sha256)


def cmd_ota_rollback(args: argparse.Namespace) -> int:
    """回滚到上一个模型版本（通过 model_ota_node），等 ack。"""
    return _ota_dispatch({"cmd": "rollback"}, args, "rollback:")


def cmd_ota_ab_test(args: argparse.Namespace) -> int:
    """开启或关闭 A-B 测试模式（通过 model_ota_node），等 ack。"""
    enable = not args.disable
    payload: dict = {"cmd": "ab_test", "enable": enable}
    if args.ratio is not None:
        if not (0.0 <= args.ratio <= 1.0):
            print(f"error: ratio {args.ratio} outside [0,1]", file=sys.stderr)
            return 1
        payload["ratio"] = args.ratio
    if args.model_b:
        mb = Path(args.model_b)
        if not mb.exists():
            raise SystemExit(f"error: model_b file not found: {mb}")
        payload["model_b_path"] = str(mb.resolve())
    return _ota_dispatch(payload, args,
                         f"ab_test:{'on' if enable else 'off'}")


def cmd_ota_status(args: argparse.Namespace) -> int:
    """显示 model_ota_node 当前状态（读取 /tmp/flow_ota_status.json）。"""
    del args  # no arguments needed
    if not OTA_STATUS_FILE.exists():
        print("OTA status file not found. Is model_ota_node running?")
        print(f"  Expected: {OTA_STATUS_FILE}")
        return 1

    try:
        status = json.loads(OTA_STATUS_FILE.read_text(encoding="utf-8"))
    except json.JSONDecodeError as e:
        raise SystemExit(f"error: invalid status file: {e}") from e

    print("model_ota_node status")
    for key, value in status.items():
        print(f"  {key:<24} {value}")

    # 如果注册表存在，也显示
    registry_path = ROOT / "models" / "registry.json"
    if registry_path.exists():
        try:
            registry = json.loads(registry_path.read_text(encoding="utf-8"))
            versions = registry.get("versions", [])
            if versions:
                print(f"\n  version registry ({len(versions)} entries):")
                for v in versions:
                    active_mark = " ← active" if v.get("active") else ""
                    print(f"    {v.get('id','?'):<20} {v.get('path','?')}{active_mark}")
        except json.JSONDecodeError:
            pass
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="FlowEngine model artifact manager")
    sub = parser.add_subparsers(dest="command", required=True)

    list_parser = sub.add_parser("list", help="Show runtime model and known artifacts")
    list_parser.add_argument("--runtime-model", default=str(DEFAULT_RUNTIME_MODEL))
    list_parser.add_argument("--models-dir", default=str(DEFAULT_MODELS_DIR))
    list_parser.set_defaults(func=cmd_list)

    train_start_parser = sub.add_parser("train-start", help="Start a background training job")
    train_start_parser.add_argument("--backend", choices=["torch", "tiny"], default="torch")
    train_start_parser.add_argument("--name", help="Model name (required unless --json)")
    train_start_parser.add_argument("--epochs", type=int, default=None)
    train_start_parser.add_argument("--hidden", type=int, default=None)
    train_start_parser.add_argument("--run-demo-seconds", type=int, default=None)
    train_start_parser.add_argument("--init-from", default=None)
    train_start_parser.add_argument("--input", default=None)
    train_start_parser.add_argument("--json", action="store_true",
                                     help="Read params from stdin as JSON (for HTTP bridge)")
    train_start_parser.set_defaults(func=cmd_train_start)

    train_status_parser = sub.add_parser("train-status", help="Query training job status and artifacts")
    train_status_parser.add_argument("--models-dir", default=str(DEFAULT_MODELS_DIR))
    # monitor 对所有子命令无条件追加 --json（exec_python_tool），
    # train-start/promote 都声明了唯独这里漏了：argparse 报错进 stderr
    # 被合并进 HTTP body，training/status 永远非 JSON、UI 启动被禁。
    train_status_parser.add_argument("--json", action="store_true",
                                     help="Accepted for HTTP bridge parity")
    train_status_parser.set_defaults(func=cmd_train_status)

    inspect_parser = sub.add_parser("inspect", help="Show detailed manifest and metrics for an artifact")
    inspect_parser.add_argument("artifact", help="Artifact directory containing manifest.json")
    inspect_parser.set_defaults(func=cmd_inspect)

    diff_parser = sub.add_parser("diff", help="Compare metrics between two artifacts")
    diff_parser.add_argument("artifact_a", help="Baseline artifact directory")
    diff_parser.add_argument("artifact_b", help="New artifact directory to compare against baseline")
    diff_parser.set_defaults(func=cmd_diff)

    promote_parser = sub.add_parser("promote", help="Promote a tiny-MLP artifact to the C runtime model")
    promote_parser.add_argument("artifact", nargs="?", help="Artifact name or directory (required unless --json)")
    promote_parser.add_argument("--runtime-model", default=str(DEFAULT_RUNTIME_MODEL))
    promote_parser.add_argument("--force", action="store_true",
                                help="Override promote gate failures (not recommended)")
    promote_parser.add_argument("--json", action="store_true",
                                help="Read params from stdin as JSON (for HTTP bridge)")
    promote_parser.set_defaults(func=cmd_promote)

    # ── OTA 子命令 ────────────────────────────────────────────────
    ota_sub = sub.add_parser("ota", help="Model OTA operations (requires model_ota_node running)")
    ota_cmds = ota_sub.add_subparsers(dest="ota_command", required=True)

    ota_push = ota_cmds.add_parser("push", help="Load and activate a new model version via OTA")
    ota_push.add_argument("path", help="Path to the model file (.txt for tiny-MLP)")
    ota_push.add_argument("--id", default=None, help="Version ID (defaults to filename stem)")
    ota_push.add_argument("--force", action="store_true",
                          help="Skip promote gate (manual override, prints every bypassed reason)")
    ota_push.add_argument("--no-wait", action="store_true",
                          help="queue only, do not wait for node ack (UNCONFIRMED)")
    ota_push.add_argument("--wait-timeout", type=float, default=35.0,
                          help="seconds to wait for node ack (default 35, "
                               "covers node 30s reload-confirm deadline)")
    ota_push.set_defaults(func=cmd_ota_push)

    ota_rollback = ota_cmds.add_parser("rollback", help="Rollback to the previous model version")
    ota_rollback.add_argument("--no-wait", action="store_true",
                              help="queue only, do not wait for node ack (UNCONFIRMED)")
    ota_rollback.add_argument("--wait-timeout", type=float, default=35.0)
    ota_rollback.set_defaults(func=cmd_ota_rollback)

    ota_ab = ota_cmds.add_parser("ab-test", help="Enable or disable A-B model comparison")
    ota_ab.add_argument("--disable", action="store_true", help="Disable A-B test (default: enable)")
    ota_ab.add_argument("--ratio", type=float, default=None,
                        help="Fraction of inferences using model A (0.0–1.0, default 0.5)")
    ota_ab.add_argument("--model-b", dest="model_b", default=None,
                        help="Path to model B for comparison")
    ota_ab.add_argument("--no-wait", action="store_true",
                        help="queue only, do not wait for node ack (UNCONFIRMED)")
    ota_ab.add_argument("--wait-timeout", type=float, default=10.0)
    ota_ab.set_defaults(func=cmd_ota_ab_test)

    ota_status = ota_cmds.add_parser("status", help="Show current OTA node status")
    ota_status.set_defaults(func=cmd_ota_status)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
