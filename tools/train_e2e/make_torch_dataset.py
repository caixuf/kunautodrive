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
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from feature_schema import (  # noqa: E402
    FEATURE_NAMES_V3, LABEL_NAMES, defaulted_mask_of,
    features_from_sample,
)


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

    # 原子输出（R13）：先写同目录临时文件，全部成功后 os.replace
    # 提交（metadata 最后换、作提交标记）；失败删临时文件，既有
    # dataset 原样保留，不留无 metadata 背书的半成品 samples。
    # 输入恰为 out_dir/samples.jsonl 时也不先截断再读。
    tmp_samples = out_dir / f".samples.jsonl.tmp{os.getpid()}"
    tmp_metadata = out_dir / f".metadata.json.tmp{os.getpid()}"
    try:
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
                except ValueError:
                    skip("invalid_json")
                    continue
                if not isinstance(obj, dict):
                    skip("not_object")
                    continue
                y = obj.get("label")
                if isinstance(y, bool) or not isinstance(y, (int, float)) \
                        or not math.isfinite(y):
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
                            isinstance(v, bool)
                            or not isinstance(v, (int, float)) for v in x):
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
        os.replace(tmp_samples, out_dir / "samples.jsonl")
        os.replace(tmp_metadata, out_dir / "metadata.json")
    finally:
        # 成功提交后临时路径已不存在；失败/样本不足时清掉，
        # 既有 dataset 不被半成品覆盖
        tmp_samples.unlink(missing_ok=True)
        tmp_metadata.unlink(missing_ok=True)
    print(f"dataset: {n} samples → {out_dir} "
          f"(defaulted_ctx={n_defaulted} unknown_ctx={n_unknown_ctx} "
          f"dropped_defaulted={n_dropped_defaulted} "
          f"skipped={n_skipped} {skipped})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
