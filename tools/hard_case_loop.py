#!/usr/bin/env python3
"""hard_case_loop.py — 难例挖掘数据闭环（大升级线④）。

闭环四步，全部复用仓内既有件，不另造判定口径：
  1. batch   场景批量跑：suite 启用场景 × scenario_fuzzer 确定性变体
             → 生成临时 suite → ci/evaluators/scenario_regression.py 真跑
  2. mine    失败/近失难例挖掘：FAIL、warnings、近失指标（路缘余量、
             车道误差、停滞）打分分级，按失败签名去重留最重一例
  3. suite   回归集生成：难例变体场景文件 + suite.json，可直接回放
  4. replay  回放回归集：scenario_regression.py 跑生成 suite

量化口径（报告里明说，不冒充）：
  难例发现率 = 难例数 / 批量总跑数；唯一签名率 = 去重后签名 / 难例数。
  近失阈值是挖掘阈值（比 PASS 判据严），不是通过判据，不改任何 gate。

公开数据接入评估见 docs/hard-case-loop.md（nuScenes mini 已有下载脚本，
KITTI 有 run_kitti.sh；NAVSIM/Waymo 需账号与大体积，PC 极限下暂缓）。

用法：
  python3 tools/hard_case_loop.py batch --variants 2 --duration-cap 30 \
      --out artifacts/hard_cases/run1
  python3 tools/hard_case_loop.py mine --results artifacts/hard_cases/run1/results \
      --variants-dir artifacts/hard_cases/run1/variants \
      --out artifacts/hard_cases/run1/regression
  python3 tools/hard_case_loop.py replay \
      --suite artifacts/hard_cases/run1/regression/suite.json
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

# 近失挖掘阈值：比 PASS 判据严一档，只用于"值得进回归集"分级。
NEAR_MISS = {
    "min_road_margin_m": ("lt", 0.30),      # 路缘余量 <0.30m
    "max_lane_error_m": ("gt", 1.20),       # 车道误差 >1.20m
    "stagnation_duration_s": ("gt", 3.0),   # 停滞 >3s
    "steer_flip_rate_hz": ("gt", 1.0),      # 转向抖动
}


def _num(v: Any) -> float | None:
    return float(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else None


def failure_signature(failures: list[str]) -> str:
    """归一化失败签名：抹掉数字/路径，留失败类别，供去重。"""
    if not failures:
        return "near_miss"
    text = failures[0].lower()
    text = re.sub(r"[-+]?\d+(\.\d+)?", "#", text)
    text = re.sub(r"[^a-z_# ]+", " ", text)
    return " ".join(text.split())[:80] or "unknown"


def score_payload(payload: dict) -> tuple[int, list[str]]:
    """难例打分：FAIL 100 起，近失逐项加分；0 分 = 非难例。"""
    score = 0
    reasons: list[str] = []
    if str(payload.get("result", "")).upper() == "FAIL":
        score += 100
        reasons.append("fail")
    for w in payload.get("warnings") or []:
        if "message drops detected" in str(w):
            continue  # 0.01% 级丢包是噪声，不算难例信号
        score += 10
        reasons.append(f"warning:{str(w)[:40]}")
    summary = payload.get("summary") or {}
    for metric, (op, thr) in NEAR_MISS.items():
        val = _num(summary.get(metric))
        if val is None:
            continue
        hit = val < thr if op == "lt" else val > thr
        if hit:
            score += 25
            reasons.append(f"near_miss:{metric}={val:.3f}")
    return score, reasons


def mine_payloads(payloads: list[dict]) -> dict:
    """挖掘+去重：同 (基场景, 签名) 留分数最高一例。"""
    total = len(payloads)
    hard: list[dict] = []
    for p in payloads:
        score, reasons = score_payload(p)
        if score <= 0:
            continue
        name = str(p.get("scenario") or (p.get("run") or {}).get("scenario_id") or "unknown")
        base = re.sub(r"_fuzz_\d+$", "", name)
        hard.append({
            "scenario": name,
            "base_scenario": base,
            "score": score,
            "reasons": reasons,
            "signature": failure_signature(list(p.get("failures") or [])),
            "result": p.get("result"),
            "failures": list(p.get("failures") or []),
            "summary": p.get("summary") or {},
        })
    dedup: dict[tuple[str, str], dict] = {}
    for h in hard:
        key = (h["base_scenario"], h["signature"])
        if key not in dedup or h["score"] > dedup[key]["score"]:
            dedup[key] = h
    kept = sorted(dedup.values(), key=lambda h: -h["score"])
    return {
        "total_runs": total,
        "hard_cases": len(hard),
        "discovery_rate": round(len(hard) / total, 4) if total else 0.0,
        "unique_signatures": len(kept),
        "unique_rate": round(len(kept) / len(hard), 4) if hard else 0.0,
        "kept": kept,
    }


def load_result_payloads(results_dir: Path) -> list[dict]:
    payloads = []
    for f in sorted(results_dir.glob("*.json")):
        try:
            data = json.loads(f.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if isinstance(data, dict) and "result" in data:
            data.setdefault("scenario", f.stem)
            payloads.append(data)
    return payloads


def write_regression_suite(report: dict, variants_dir: Path | None,
                           out_dir: Path, duration_s: int = 45) -> Path:
    """生成可回放回归集：难例场景文件拷入 + suite.json。"""
    out_dir.mkdir(parents=True, exist_ok=True)
    entries = []
    for h in report["kept"]:
        name = h["scenario"]
        src = None
        if variants_dir is not None:
            for cand in (variants_dir / f"{name}.json",
                         variants_dir / f"{h['base_scenario']}.json"):
                if cand.is_file():
                    src = cand
                    break
        if src is None:
            base_file = ROOT / "scenarios" / f"{h['base_scenario']}.json"
            src = base_file if base_file.is_file() else None
        if src is None:
            continue
        dst = out_dir / f"{name}.json"
        dst.write_bytes(src.read_bytes())
        try:
            rel = dst.resolve().relative_to(ROOT.resolve())
            file_ref = str(rel)
        except ValueError:
            file_ref = str(dst)
        entries.append({
            "file": file_ref,
            "duration_s": duration_s,
            "enabled": True,
            "_hard_case": {"score": h["score"], "reasons": h["reasons"],
                           "signature": h["signature"]},
        })
    suite = {
        "name": "hard_case_regression",
        "description": "难例挖掘回归集：batch 失败/近失去重后生成，replay 回放。",
        "default_duration_s": duration_s,
        "scenarios": entries,
    }
    suite_path = out_dir / "suite.json"
    suite_path.write_text(json.dumps(suite, ensure_ascii=False, indent=2),
                          encoding="utf-8")
    (out_dir / "mining_report.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return suite_path


def cmd_batch(args: argparse.Namespace) -> int:
    from tools.scenario_fuzzer import fuzz_scenario, get_enabled_suite_scenarios
    from tools.scenarioctl import load_json

    out = args.out
    variants_dir = out / "variants"
    variants_dir.mkdir(parents=True, exist_ok=True)
    bases = get_enabled_suite_scenarios()
    if args.only:
        bases = [b for b in bases if args.only in b.stem]
    entries = []
    for base in bases:
        data = load_json(base)
        for i in range(args.variants):
            seed = args.seed + i * 7919 + (abs(hash(base.stem)) % 1000)
            variant = fuzz_scenario(data, seed)
            name = variant["name"]
            vpath = variants_dir / f"{name}.json"
            vpath.write_text(json.dumps(variant, ensure_ascii=False, indent=2),
                             encoding="utf-8")
            try:
                rel = str(vpath.resolve().relative_to(ROOT.resolve()))
            except ValueError:
                rel = str(vpath)
            entries.append({"file": rel, "duration_s": args.duration_cap,
                            "enabled": True})
    suite_path = out / "batch_suite.json"
    suite_path.write_text(json.dumps(
        {"name": "hard_case_batch", "default_duration_s": args.duration_cap,
         "scenarios": entries}, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"[hard_case_loop] batch: {len(bases)} base x {args.variants} "
          f"variants = {len(entries)} runs -> {suite_path}")
    if args.dry_run:
        return 0
    rc = subprocess.run(
        [sys.executable, str(ROOT / "ci/evaluators/scenario_regression.py"),
         "--suite", str(suite_path), "--results-dir", str(out / "results"),
         "--no-archive"], cwd=ROOT).returncode
    print(f"[hard_case_loop] scenario_regression rc={rc} (FAIL 场景会让 rc 非零，"
          "挖掘继续)")
    return cmd_mine(argparse.Namespace(
        results=out / "results", variants_dir=variants_dir,
        out=out / "regression", duration=max(45, args.duration_cap)))


def cmd_mine(args: argparse.Namespace) -> int:
    payloads = load_result_payloads(args.results)
    if not payloads:
        print(f"[hard_case_loop] no result payloads in {args.results}",
              file=sys.stderr)
        return 2
    report = mine_payloads(payloads)
    suite_path = write_regression_suite(report, args.variants_dir, args.out,
                                        duration_s=args.duration)
    print(json.dumps({k: report[k] for k in
                      ("total_runs", "hard_cases", "discovery_rate",
                       "unique_signatures", "unique_rate")},
                     ensure_ascii=False))
    for h in report["kept"]:
        print(f"  [{h['score']:>3}] {h['scenario']} {h['reasons']}")
    print(f"[hard_case_loop] regression suite -> {suite_path}")
    return 0


def cmd_replay(args: argparse.Namespace) -> int:
    return subprocess.run(
        [sys.executable, str(ROOT / "ci/evaluators/scenario_regression.py"),
         "--suite", str(args.suite), "--no-archive"], cwd=ROOT).returncode


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("batch", help="fuzz 变体批量真跑 + 挖掘")
    b.add_argument("--variants", type=int, default=2)
    b.add_argument("--seed", type=int, default=20261222)
    b.add_argument("--duration-cap", type=int, default=30)
    b.add_argument("--only", type=str, default=None, help="基场景名子串过滤")
    b.add_argument("--out", type=Path,
                   default=ROOT / "artifacts/hard_cases/run")
    b.add_argument("--dry-run", action="store_true")
    b.set_defaults(fn=cmd_batch)
    m = sub.add_parser("mine", help="对已有 results 挖掘生成回归集")
    m.add_argument("--results", type=Path, required=True)
    m.add_argument("--variants-dir", type=Path, default=None)
    m.add_argument("--out", type=Path, required=True)
    m.add_argument("--duration", type=int, default=45)
    m.set_defaults(fn=cmd_mine)
    r = sub.add_parser("replay", help="回放回归集")
    r.add_argument("--suite", type=Path, required=True)
    r.set_defaults(fn=cmd_replay)
    args = parser.parse_args()
    return args.fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
