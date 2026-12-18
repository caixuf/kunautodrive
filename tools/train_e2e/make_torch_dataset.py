#!/usr/bin/env python3
"""make_torch_dataset.py — 采集 JSONL → PyTorch dataset 目录

把 data_recorder_node 的采集样本（/tmp/flow_train_samples.jsonl）转成
torch_train.py 的 load_dataset 目录格式（samples.jsonl + metadata.json）。

用法:
  python3 tools/train_e2e/make_torch_dataset.py \
      --input /tmp/flow_train_samples.jsonl --output /tmp/torch_ds
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from feature_schema import (  # noqa: E402
    FEATURE_NAMES_V3, LABEL_NAMES, _finite_number,
    defaulted_mask_of, features_from_sample,
)


def _fsync_dir(path: Path) -> None:
    """目录 fsync：rename 掉电持久性（不支持的平台尽力而为）。"""
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(fd)
    except OSError:
        pass
    finally:
        os.close(fd)


def _preflight_targets(out_dir: Path) -> None:
    """提交前预检：目标是目录等不可 replace 形态时在动任何
    文件之前失败，既有 dataset 原样保留（R14）。"""
    for name in ("samples.jsonl", "metadata.json"):
        target = out_dir / name
        if target.is_dir() and not target.is_symlink():
            raise IsADirectoryError(
                f"output target is a directory: {target}")


def _backup_target(target: Path, out_dir: Path) -> Path | None:
    """既有目标备份（同目录硬链接优先、拷贝兜底）；目标不
    存在返回 None。提交失败时据此回滚。"""
    if not os.path.lexists(target):
        return None
    fd, name = tempfile.mkstemp(dir=out_dir,
                                 prefix=f".{target.name}.bak")
    os.close(fd)
    backup = Path(name)
    backup.unlink()
    try:
        os.link(target, backup)
    except OSError:
        shutil.copyfile(target, backup)
        with backup.open("rb") as bf:
            os.fsync(bf.fileno())
    return backup


def _restore_target(target: Path, backup: Path | None) -> None:
    if backup is None:
        target.unlink(missing_ok=True)
    elif os.path.lexists(target) and os.path.samefile(backup, target):
        # 目标未被换过（硬链接备份与目标同 inode）：rename 同
        # 文件到自身是 no-op 会留备份名，直接删备份
        backup.unlink(missing_ok=True)
    else:
        os.replace(backup, target)


def _commit_dataset(tmp_samples: Path, tmp_metadata: Path,
                    out_dir: Path) -> None:
    """双文件提交：预检 → 备份既有 pair → replace samples →
    replace metadata（提交标记）→ 目录 fsync。任一步失败回滚
    既有 pair，不留新 samples + 旧/缺 metadata 的半成品
    （R14）。进程恰在两次 replace 之间崩溃仍可能错配——双
    文件无单次原子换名，metadata.sample_count 与 samples
    行数对账可检出，宣称不冒充真原子。"""
    _preflight_targets(out_dir)
    samples_target = out_dir / "samples.jsonl"
    metadata_target = out_dir / "metadata.json"
    bak_samples = _backup_target(samples_target, out_dir)
    try:
        bak_metadata = _backup_target(metadata_target, out_dir)
    except BaseException:
        if bak_samples is not None:
            bak_samples.unlink(missing_ok=True)
        raise
    try:
        os.replace(tmp_samples, samples_target)
        os.replace(tmp_metadata, metadata_target)
    except BaseException:
        # 回滚既有 pair（best effort，两处都试）
        errors = []
        for target, backup in ((samples_target, bak_samples),
                               (metadata_target, bak_metadata)):
            try:
                _restore_target(target, backup)
            except OSError as exc:  # noqa: PERF203
                errors.append(str(exc))
        _fsync_dir(out_dir)
        if errors:
            raise OSError(
                "dataset commit failed and rollback incomplete: "
                + "; ".join(errors))
        raise
    for backup in (bak_samples, bak_metadata):
        if backup is not None:
            backup.unlink(missing_ok=True)
    _fsync_dir(out_dir)


def main() -> int:
    ap = argparse.ArgumentParser(description="JSONL → torch dataset")
    ap.add_argument("--input", required=True, help="采集 JSONL")
    ap.add_argument("--output", required=True, help="输出 dataset 目录")
    ap.add_argument("--features", default="v3", choices=["v2", "v3"],
                    help="特征集（v3=23 维含场景上下文）")
    ap.add_argument("--drop-defaulted", action="store_true",
                    help="丢弃 scene_context 有 defaulted_fields 置位"
                         "的样本（默认值=未知，不当观测学）；"
                         "缺该键的旧样本未知、保留并单列计数")
    args = ap.parse_args()

    in_path = Path(args.input)
    out_dir = Path(args.output)
    out_dir.mkdir(parents=True, exist_ok=True)

    from feature_schema import FEATURE_NAMES_V2
    feature_names = (FEATURE_NAMES_V3 if args.features == "v3"
                     else FEATURE_NAMES_V2)
    n_feat = len(feature_names)
    n = 0
    n_defaulted = 0
    n_unknown_ctx = 0
    n_dropped_defaulted = 0
    # 损坏行不静默消失：跳过计数+原因进 metadata 并打印，
    # 数据丢失可见（R12）
    skipped: dict[str, int] = {}

    def skip(reason: str) -> None:
        skipped[reason] = skipped.get(reason, 0) + 1

    # 单写者锁（R14）：并发两写者 replace 交错会产出 samples/
    # metadata 错配 pair，后到者显式失败不碰 dataset。崩溃残留
    # 锁文件须人工确认无写者后删除，报错点名路径。
    lock_path = out_dir / ".make_torch_dataset.lock"
    try:
        lock_fd = os.open(lock_path,
                          os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except FileExistsError:
        print(f"error: another writer holds {lock_path} "
              f"(remove it only if no writer is running)",
              file=sys.stderr)
        return 1
    os.write(lock_fd, f"{os.getpid()}\n".encode())
    os.close(lock_fd)
    # 原子输出（R13/R14）：先写同目录临时文件（mkstemp O_EXCL
    # 随机名，不跟随预置 symlink），全部成功后备份+replace
    # 提交（metadata 最后换、作提交标记），replace 失败回滚
    # 既有 pair；失败删临时文件，不留半成品 samples。输入恰为
    # out_dir/samples.jsonl 时也不先截断再读。
    tmp_samples = tmp_metadata = None
    try:
        _preflight_targets(out_dir)
        fd, name = tempfile.mkstemp(dir=out_dir,
                                     prefix=".samples.jsonl.tmp")
        os.close(fd)
        tmp_samples = Path(name)
        fd, name = tempfile.mkstemp(dir=out_dir,
                                     prefix=".metadata.json.tmp")
        os.close(fd)
        tmp_metadata = Path(name)
        # 二进制逐行读：录制崩溃撕裂尾行的非法 UTF-8 按行计数
        # 跳过（invalid_utf8），不整表 UnicodeDecodeError 崩溃（R13）
        with in_path.open("rb") as src, \
             tmp_samples.open("w", encoding="utf-8") as dst:
            for raw in src:
                try:
                    line = raw.decode("utf-8-sig").strip()
                except UnicodeDecodeError:
                    skip("invalid_utf8")
                    continue
                if not line:
                    continue
                try:
                    obj = json.loads(line)
                except (ValueError, RecursionError):
                    # 深嵌套 JSON 抛 RecursionError 同属损坏行，
                    # 计数跳过不整表崩（R14）
                    skip("invalid_json")
                    continue
                if not isinstance(obj, dict):
                    skip("not_object")
                    continue
                y = obj.get("label")
                # _finite_number 单源：超大整数 label（10**400）
                # 计 bad_label 跳过，不 OverflowError 整表崩（R14）
                if not _finite_number(y):
                    skip("bad_label")
                    continue
                if args.features == "v3":
                    # 不直用烘焙 features_v3：defaulted 置位/未知样本
                    # 经 features_from_sample 归一未知哨兵，默认值不
                    # 当观测学（--drop-defaulted 仍可整条丢弃）。
                    try:
                        x = features_from_sample(obj, FEATURE_NAMES_V3)
                    except (TypeError, ValueError):
                        skip("bad_features")
                        continue
                else:
                    x = obj.get("features_v2") or obj.get("features")
                    if not isinstance(x, list) or len(x) != n_feat or any(
                            not _finite_number(v) for v in x):
                        skip("bad_features")
                        continue
                    x = [float(v) for v in x]
                if len(x) != n_feat or not all(
                        math.isfinite(v) for v in x):
                    skip("non_finite_features")
                    continue
                mask = defaulted_mask_of(obj)
                if mask:
                    if args.drop_defaulted:
                        # 被丢弃的不计入保留样本的 defaulted 计数
                        n_dropped_defaulted += 1
                        continue
                    n_defaulted += 1
                elif mask is None:
                    n_unknown_ctx += 1
                dst.write(json.dumps({"features": x, "label": float(y)}) + "\n")
                n += 1
            dst.flush()
            os.fsync(dst.fileno())

        n_skipped = sum(skipped.values())
        if n < 10:
            print(f"error: 有效样本仅 {n} 条 "
                  f"(skipped={n_skipped} {skipped})", file=sys.stderr)
            return 1

        metadata = {
            "schema_version": "flowengine.e2e_dataset.v1",
            "feature_names": feature_names,
            "label_names": LABEL_NAMES,
            "sample_count": n,
            "scene_context_defaulted_count": n_defaulted,
            "scene_context_unknown_count": n_unknown_ctx,
            "scene_context_dropped_defaulted": n_dropped_defaulted,
            "skipped_count": n_skipped,
            "skipped_reasons": skipped,
            "source": str(in_path),
        }
        with tmp_metadata.open("w", encoding="utf-8") as mf:
            mf.write(json.dumps(metadata, indent=2,
                                ensure_ascii=False) + "\n")
            mf.flush()
            os.fsync(mf.fileno())
        _commit_dataset(tmp_samples, tmp_metadata, out_dir)
    except OSError as exc:
        print(f"error: dataset output failed: {exc}",
              file=sys.stderr)
        return 1
    finally:
        # 成功提交后临时路径已不存在；失败/样本不足时清掉，
        # 既有 dataset 不被半成品覆盖；释放单写者锁
        if tmp_samples is not None:
            tmp_samples.unlink(missing_ok=True)
        if tmp_metadata is not None:
            tmp_metadata.unlink(missing_ok=True)
        lock_path.unlink(missing_ok=True)
    print(f"dataset: {n} samples → {out_dir} "
          f"(defaulted_ctx={n_defaulted} unknown_ctx={n_unknown_ctx} "
          f"dropped_defaulted={n_dropped_defaulted} "
          f"skipped={n_skipped} {skipped})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
