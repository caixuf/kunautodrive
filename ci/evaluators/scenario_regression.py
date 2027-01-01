#!/usr/bin/env python3
"""FlowEngine scenario-matrix regression harness.

This is the "simulation-as-testing" driver (plan item B2). It runs the whole
scenario suite through ``demo_evaluator.py`` — one full simulation per scenario —
collects each PASS/FAIL result plus its numeric summary, and (optionally) diffs
those numbers against a saved *baseline* so that a code change that quietly
degrades behaviour shows up as a regression.

    # Run the full suite and print a matrix report
    python3 ci/evaluators/scenario_regression.py

    # Record the current results as the regression baseline
    python3 ci/evaluators/scenario_regression.py --update-baseline

    # Run and compare against the saved baseline (fail on regression)
    python3 ci/evaluators/scenario_regression.py --baseline

    # Run scenarios in parallel (different scenarios are isolated by key; the
    # same scenario must never run twice concurrently — they share a worker
    # workspace and would overwrite each other's topology snapshot)
    python3 ci/evaluators/scenario_regression.py --workers 4 --baseline

    # Record a baseline from N repeats per scenario, merged by median (use this
    # for scenarios whose run-to-run spread is wide, so a single lucky/unlucky
    # draw cannot set the gate; the spread lands in ``summary._spread``)
    python3 ci/evaluators/scenario_regression.py --repeats 3 --update-baseline

Exit code is 0 only when every scenario PASSes and (when --baseline is given)
no numeric regression exceeds the suite tolerances.

------------------------------------------------------------------------------
Extending this harness (for follow-up implementers):
  * Add scenarios by editing ``scenarios/suite.json`` — no code change needed.
  * Tighten/loosen numeric regression gates via ``baseline_tolerances`` there.
  * The only two functions worth touching are ``run_scenario`` (how one scenario
    is executed/scored) and ``compare_summary`` (how a regression is decided).
------------------------------------------------------------------------------
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # ci/evaluators/ → 项目根
EVALUATOR = ROOT / "ci" / "evaluators" / "demo_evaluator.py"
DEFAULT_SUITE = ROOT / "scenarios" / "suite.json"
DEFAULT_RESULTS_DIR = Path("/tmp/flow_regression")
DEFAULT_BASELINE_DIR = ROOT / "tests" / "baseline"

# JSON-out payload keys preserved in the slim baseline. compare_summary only reads
# "summary"; failures/warnings are kept for human inspection of the committed file.
# Keep in sync with demo_evaluator.main()'s --json-out payload shape.
BASELINE_KEYS = ("scenario", "result", "failures", "warnings", "summary")
RUN_MANIFEST_SCHEMA = "flowengine.evaluation_run.v1"

# D2-10 closeout scenes (FR-CI-02). Scaffolding filter only — do NOT claim
# 12/12 PASS until #104 consume lands and 4×3 is green.
D2_10_SCENES = ("straight_road", "curve_road", "city_comprehensive", "urban_challenge")
DEFAULT_MAX_LANE_OFFSET_M = 1.65  # lane_width/2 - 0.1 with width=3.5


def load_json(path: Path) -> dict | None:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (FileNotFoundError, json.JSONDecodeError, OSError):
        return None


def load_suite(path: Path) -> dict:
    suite = load_json(path)
    if not isinstance(suite, dict) or not isinstance(suite.get("scenarios"), list):
        raise SystemExit(f"invalid suite manifest: {path}")
    return suite


def sha256_file(path: Path) -> str | None:
    try:
        digest = hashlib.sha256()
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError:
        return None


def git_revision() -> str | None:
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=ROOT,
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return None
    revision = proc.stdout.strip()
    return revision or None


def archive_failed_result(payload: dict, result_path: Path, archive_root: Path,
                          run_stamp: str) -> Path | None:
    """Copy only actionable failed/regressed artifacts into a bounded run folder."""
    if not result_path.is_file():
        return None
    scenario = str(payload.get("scenario", result_path.stem) or result_path.stem)
    destination = archive_root / run_stamp / f"{scenario}.json"
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(result_path, destination)
    return destination


def write_run_manifest(
    results_dir: Path,
    suite_path: Path,
    suite: dict,
    rows: list[dict],
    run_stamp: str,
    worker_count: int = 1,
) -> Path:
    """Write a compact index that points to full results and archived Bad Cases."""
    manifest = {
        "schema": RUN_MANIFEST_SCHEMA,
        "run_id": run_stamp,
        "generated_unix_s": time.time(),
        "git_commit": git_revision(),
        "suite": suite.get("name"),
        "suite_file": str(suite_path),
        "suite_sha256": sha256_file(suite_path),
        "scenario_count": len(rows),
        "worker_count": worker_count,
        "pass_count": sum(row["result"] == "PASS" for row in rows),
        "fail_count": sum(row["result"] != "PASS" for row in rows),
        "regression_count": sum(bool(row["regressions"]) for row in rows),
        "results": rows,
    }
    path = results_dir / "run_manifest.json"
    path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
                    encoding="utf-8")
    return path


def prepare_worker_workspace(results_dir: Path, key: str) -> tuple[Path, dict[str, str]]:
    """Create isolated runtime paths for one evaluator subprocess.

    The simulator itself remains unchanged.  Only the launcher config's
    monitor state path and process-local artifacts are redirected so workers
    cannot overwrite one another's snapshots or cleanup files.
    """
    workspace = results_dir / ".workers" / key
    workspace.mkdir(parents=True, exist_ok=True)
    pipeline_path = workspace / "pipeline.json"
    pipeline = load_json(ROOT / "config" / "pipeline.json")
    if not isinstance(pipeline, dict):
        raise RuntimeError("invalid default pipeline.json")

    for node in pipeline.get("processes", pipeline.get("nodes", [])):
        if not isinstance(node, dict) or node.get("name") != "monitor":
            continue
        params = node.get("params", {})
        if isinstance(params, str):
            params_obj = json.loads(params)
            params_obj["state_file"] = str(workspace / "topology.json")
            node["params"] = json.dumps(params_obj, separators=(",", ":"))
        elif isinstance(params, dict):
            params["state_file"] = str(workspace / "topology.json")
        break
    pipeline_path.write_text(json.dumps(pipeline, indent=2, ensure_ascii=False) + "\n",
                             encoding="utf-8")

    paths = {
        "FLOW_PIPELINE": str(pipeline_path),
        "FLOWENGINE_TEMP_DIR": str(workspace),
        "FLOW_BUILD_LOCK": str(results_dir / ".build.lock"),
        "FLOW_TOPOLOGY_FILE": str(workspace / "topology.json"),
        "FLOW_LOG_DIR": str(workspace / "logs"),
        "FLOWENGINE_DEMO_PID_FILE": str(workspace / "demo.pids"),
        "FLOW_LAUNCHER_STDOUT": str(workspace / "launcher.stdout"),
        "FLOW_LAUNCHER_STDERR": str(workspace / "launcher.stderr"),
        "FLOWMOND_LOG": str(workspace / "flowmond.log"),
        "FOXGLOVE_LOG": str(workspace / "foxglove.log"),
        "FLOW_ENVIRONMENT_FILE": str(workspace / "flow_environment.json"),
        "FLOW_BEH_LOG": str(workspace / "behavior.log"),
        "FLOW_SKIP_SERVICES": "1",
        "FLOW_SKIP_GLOBAL_CLEANUP": "1",
    }
    return workspace, paths


def merge_repeats(payloads: list[dict], repeats: int) -> dict:
    """把同一场景的 N 次重复合并成一份"代表结果"。

    为什么需要：单样本基线在抖动大的场景上不成立 —— `lane_change_traffic` 实测
    `avg_speed_mps` 三趟 9.506 / 13.353 / 13.409（极差 ≈29%）。若拿某一次当基线，
    门槛会随运气漂（采到慢的那趟 = 把门禁放松）。故数值字段取**中位**。

    - 数值字段：中位；同时把 `[min, max]` 记进 `summary["_spread"]`，
      `summary["_repeats"]` 记样本数（下划线前缀，`compare_summary` 会跳过，不参与门禁）。
    - 非数值字段（如 `behavior_state`）：取首次出现值。
    - 判定：**全部重复都 PASS 才算 PASS** —— 用中位抹平偶发 FAIL 等于放水。
    - failures/warnings：并集去重（保留各次重复各自的证据）。
    """
    if repeats <= 1 or len(payloads) <= 1:
        return payloads[0]

    merged = dict(payloads[0])
    merged["result"] = "PASS" if all(p.get("result") == "PASS" for p in payloads) else "FAIL"

    def _union(field: str) -> list:
        out: list = []
        for p in payloads:
            for item in p.get(field) or []:
                if item not in out:
                    out.append(item)
        return out

    merged["failures"] = _union("failures")
    merged["warnings"] = _union("warnings")

    summaries: list[dict] = []
    for p in payloads:
        s = p.get("summary")
        summaries.append(s if isinstance(s, dict) else {})
    keys: set = set()
    for s in summaries:
        keys.update(s.keys())
    out_summary: dict = {}
    spread: dict = {}
    for k in keys:
        vals = [s[k] for s in summaries
                if isinstance(s.get(k), (int, float)) and not isinstance(s.get(k), bool)]
        if len(vals) == len(summaries) and vals:
            out_summary[k] = statistics.median(vals)
            if len(vals) > 1 and min(vals) != max(vals):
                spread[k] = [min(vals), max(vals)]
        else:
            for s in summaries:
                if k in s:
                    out_summary[k] = s[k]
                    break
    out_summary["_repeats"] = len(payloads)
    if spread:
        out_summary["_spread"] = spread
    merged["summary"] = out_summary
    return merged



def resolve_suite_max_lane_offset_m(suite: dict, entry: dict | None = None) -> float:
    """Per-scenario override wins; else suite default; else 1.65."""
    if isinstance(entry, dict) and entry.get("max_lane_offset_m") is not None:
        try:
            v = float(entry["max_lane_offset_m"])
            if v > 0.0:
                return v
        except (TypeError, ValueError):
            pass
    if isinstance(suite, dict) and suite.get("max_lane_offset_m") is not None:
        try:
            v = float(suite["max_lane_offset_m"])
            if v > 0.0:
                return v
        except (TypeError, ValueError):
            pass
    return DEFAULT_MAX_LANE_OFFSET_M


def collect_fixture_payload(payload: dict, fixtures_dir: Path, key: str,
                            repeat_idx: int | None = None) -> Path:
    """Write a slim fixture payload for offline gate/replay (scaffolding).

    Keeps BASELINE_KEYS plus max_abs_llt_offset_m echo when present in summary.
    Full samples stay in results_dir; fixtures are reviewable diffs.
    """
    fixtures_dir.mkdir(parents=True, exist_ok=True)
    slim = {k: payload.get(k) for k in BASELINE_KEYS}
    name = f"{key}.json" if repeat_idx is None else f"{key}__r{repeat_idx}.json"
    path = fixtures_dir / name
    path.write_text(json.dumps(slim, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return path



def enabled_scenarios(suite: dict) -> list[dict]:
    return [s for s in suite["scenarios"]
            if isinstance(s, dict) and s.get("file") and s.get("enabled", True)]


def scenario_key(entry: dict) -> str:
    """Stable identifier for a scenario (its file stem)."""
    return Path(entry["file"]).stem


def run_scenario(entry: dict, default_duration: int, interval: float,
                 results_dir: Path, max_lane_offset_m: float | None = None,
                 enforce_max_lane_offset: bool = False) -> dict:
    """Run one scenario through demo_evaluator and return its result payload.

    Returns the dict written by ``demo_evaluator --json-out``:
        {scenario, result, failures, warnings, summary}
    On launch failure a synthetic FAIL payload is returned so the matrix stays
    complete rather than aborting the whole suite.
    """
    key = scenario_key(entry)
    out_path = results_dir / f"{key}.json"
    duration = int(entry.get("duration_s", default_duration))
    _, worker_env = prepare_worker_workspace(results_dir, key)
    topology_path = Path(worker_env["FLOW_TOPOLOGY_FILE"])
    cmd = [
        sys.executable, str(EVALUATOR),
        "--scenario", entry["file"],
        "--duration", str(duration),
        "--interval", str(interval),
        "--json-file", str(topology_path),
        "--json-out", str(out_path),
    ]
    if max_lane_offset_m is not None:
        cmd.extend(["--max-lane-offset-m", str(max_lane_offset_m)])
    if enforce_max_lane_offset:
        cmd.append("--enforce-max-lane-offset")
    print(f"\n─── running scenario '{key}' ({duration}s) ───", flush=True)
    # 超时兜底：demo_evaluator 理论上不会挂（select 限时读取），但冷构建
    # （adas_nodes 子项目 ~2.5min）+ 运行 + 收尾可能很长，给足余量后仍超时
    # 就判 FAIL 而不是无限等待。demo.sh 自身有 start_new_session + killpg 清理。
    try:
        env = os.environ.copy()
        env.update(worker_env)
        proc = subprocess.run(cmd, cwd=ROOT, env=env, timeout=duration + 420)
    except subprocess.TimeoutExpired:
        return {
            "scenario": key,
            "result": "FAIL",
            "failures": [f"evaluator timed out after {duration + 420}s (hang?)"],
            "warnings": [],
            "summary": {},
        }
    payload = load_json(out_path)
    if payload is None:
        payload = {
            "scenario": key,
            "result": "FAIL",
            "failures": [f"evaluator produced no result (exit={proc.returncode})"],
            "warnings": [],
            "summary": {},
        }
    return payload


def compare_summary(baseline: dict, current: dict, tolerances: dict) -> list[str]:
    """Return a list of regression messages (empty == no regression).

    Only keys present in ``tolerances`` are gated. Supported gate types:
      * ``min_ratio``          — current >= baseline - |baseline| * (1 - ratio)
                                   (equals baseline * ratio when baseline >= 0,
                                    and avoids tightening negative baselines)
      * ``max_abs_increase``   — current <= baseline + delta
    Missing/non-numeric values are skipped (they cannot regress meaningfully).
    """
    regressions: list[str] = []
    for metric, rule in tolerances.items():
        if metric.startswith("_") or not isinstance(rule, dict):
            continue
        base = baseline.get(metric)
        cur = current.get(metric)
        if not isinstance(base, (int, float)) or not isinstance(cur, (int, float)):
            continue
        if "min_ratio" in rule:
            ratio = rule["min_ratio"]
            threshold = base * ratio if base >= 0 else base - abs(base) * (1.0 - ratio)
            if cur < threshold:
                regressions.append(
                    f"{metric}: {cur:.3f} < {threshold:.3f} "
                    f"(baseline {base:.3f}, min_ratio {ratio})"
                )
        if "max_abs_increase" in rule:
            threshold = base + rule["max_abs_increase"]
            if cur > threshold:
                regressions.append(
                    f"{metric}: {cur:.3f} > {threshold:.3f} "
                    f"(baseline {base:.3f} + {rule['max_abs_increase']})"
                )
    return regressions


def scenario_tolerances(suite_tolerances: dict, entry: dict) -> dict:
    """Merge suite-wide numeric gates with optional per-scenario overrides."""
    merged = dict(suite_tolerances)
    overrides = entry.get("baseline_tolerances")
    if isinstance(overrides, dict):
        merged.update(overrides)
    return merged


def print_report(rows: list[dict]) -> None:
    print("\n==================== Regression Matrix ====================")
    header = f"{'scenario':<26} {'result':<6} {'regress':<8} notes"
    print(header)
    print("-" * len(header))
    for row in rows:
        note = ""
        if row["failures"]:
            note = row["failures"][0]
        elif row["regressions"]:
            note = row["regressions"][0]
        print(f"{row['scenario']:<26} {row['result']:<6} "
              f"{('YES' if row['regressions'] else '-'):<8} {note}")
    # 可观测性：矩阵只显示首条 failure，其余失败/回归原因在 CI 日志里
    # 全部展开，避免 nightly 红了只看到 total=N 无法定位（12 天连红教训）。
    # warnings 同样进日志：PASS+WARN（如 park spike 62.4m/s）只进 result
    # JSON 时 nightly 日志不可见，可观测性没闭环。
    for row in rows:
        # notes 已占首条：有 failures 时 regressions 全展开；
        # regression-only 时首条已在 notes，展开从第二条起，避免重复。
        extra = list(row["failures"][1:])
        extra += list(row["regressions"] if row["failures"]
                      else row["regressions"][1:])
        for msg in extra:
            print(f"  [{row['scenario']}] {msg}")
        for msg in row.get("warnings", []) or []:
            print(f"  [{row['scenario']}] WARN {msg}")
    print("=" * len(header))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--suite", type=Path, default=DEFAULT_SUITE,
                        help="scenario suite manifest (default: scenarios/suite.json)")
    parser.add_argument("--interval", type=float, default=0.25,
                        help="sample interval passed to demo_evaluator")
    parser.add_argument("--workers", type=int, default=1,
                        help="number of isolated evaluator workers (default: 1)")
    parser.add_argument("--repeats", type=int, default=1,
                        help="每个场景重复跑 N 次（同一场景始终串行，避免共用 worker 工作区）；"
                             "数值字段取中位、极差记进 summary._spread。配合 --update-baseline "
                             "防『单次采样定阈值』（抖动大的场景见 HANDOFF §16.2）")
    parser.add_argument("--results-dir", type=Path, default=DEFAULT_RESULTS_DIR,
                        help="where per-scenario result JSON is written")
    parser.add_argument("--archive-dir", type=Path, default=Path("/tmp/flow_bad_cases"),
                        help="where failed/regressed full results are archived")
    parser.add_argument("--no-archive", action="store_true",
                        help="do not copy failed/regressed results to archive-dir")
    parser.add_argument("--baseline-dir", type=Path, default=DEFAULT_BASELINE_DIR,
                        help="directory holding baseline result JSON files")
    parser.add_argument("--baseline", action="store_true",
                        help="compare results against the saved baseline and fail on regression")
    parser.add_argument("--update-baseline", action="store_true",
                        help="write the current results into the baseline directory and exit 0")
    parser.add_argument("--only", type=str, default=None,
                        help="run only the scenario whose file stem matches this value")
    parser.add_argument("--dry-run", action="store_true",
                        help="list the scenarios that would run without executing the demo")
    parser.add_argument("--d2-10-scenes", action="store_true",
                        help="scaffold filter: only straight_road/curve_road/city_comprehensive/urban_challenge "
                             "(D2-10 4x3 set); also turns on --enforce-max-lane-offset for closeout FAIL")
    parser.add_argument("--collect-fixtures", type=Path, default=None,
                        help="write slim result fixtures under this dir (payload collection for D2-10 gate prep; non-blocking)")
    args = parser.parse_args()
    if args.workers < 1:
        raise SystemExit("--workers must be at least 1")
    if args.repeats < 1:
        raise SystemExit("--repeats must be at least 1")
    repeats = args.repeats

    suite = load_suite(args.suite)
    scenarios = enabled_scenarios(suite)
    if args.only:
        only_keys = {k.strip() for k in args.only.split(",") if k.strip()}
        scenarios = [s for s in scenarios if scenario_key(s) in only_keys]
        if not scenarios:
            raise SystemExit(f"no enabled scenario matches --only {args.only!r}")
    if args.d2_10_scenes:
        scenarios = [s for s in scenarios if scenario_key(s) in D2_10_SCENES]
        if not scenarios:
            raise SystemExit("no enabled D2-10 scenes in suite (expected "
                             + ", ".join(D2_10_SCENES) + ")")
    enforce_mlo = bool(args.d2_10_scenes)
    default_duration = int(suite.get("default_duration_s", 30))
    raw_tolerances = suite.get("baseline_tolerances")
    tolerances = raw_tolerances if isinstance(raw_tolerances, dict) else {}

    if args.dry_run:
        print(f"suite: {suite.get('name')} ({len(scenarios)} scenarios); "
              f"suite max_lane_offset_m="
              f"{resolve_suite_max_lane_offset_m(suite, None)}")
        for entry in scenarios:
            mlo = resolve_suite_max_lane_offset_m(suite, entry)
            print(f"  - {scenario_key(entry):<26} "
                  f"{entry.get('duration_s', default_duration)}s  "
                  f"max_lane_offset_m={mlo}  {entry['file']}")
        return 0

    args.results_dir.mkdir(parents=True, exist_ok=True)

    rows: list[dict] = []
    run_stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    baseline_slims: dict[str, dict] = {}  # key -> slim payload（仅 --update-baseline 填充）
    payloads: dict[str, dict] = {}
    active_workers = min(args.workers, len(scenarios)) if scenarios else 0

    def run_scenario_repeats(entry: dict) -> dict:
        """同一场景的 N 次重复**串行**跑：worker 工作区按场景 key 隔离，
        同场景并发会互相覆写 topology.json（见 HANDOFF §15）。
        两次以上时数值字段取中位、极差记进 summary._spread。"""
        mlo = resolve_suite_max_lane_offset_m(suite, entry)
        if repeats <= 1:
            payload = run_scenario(entry, default_duration, args.interval,
                                   args.results_dir, max_lane_offset_m=mlo, enforce_max_lane_offset=enforce_mlo)
            if args.collect_fixtures is not None:
                collect_fixture_payload(payload, args.collect_fixtures, scenario_key(entry))
            return payload
        payloads_r = []
        for ri in range(repeats):
            p = run_scenario(entry, default_duration, args.interval,
                             args.results_dir, max_lane_offset_m=mlo, enforce_max_lane_offset=enforce_mlo)
            if args.collect_fixtures is not None:
                collect_fixture_payload(p, args.collect_fixtures, scenario_key(entry), ri)
            payloads_r.append(p)
        return merge_repeats(payloads_r, repeats)

    if repeats > 1:
        print(f"repeats: {repeats} per scenario（数值取中位，极差记入 summary._spread）")
    if args.workers == 1 or len(scenarios) <= 1:
        for entry in scenarios:
            key = scenario_key(entry)
            payloads[key] = run_scenario_repeats(entry)
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=active_workers) as executor:
            futures = {
                executor.submit(run_scenario_repeats, entry): scenario_key(entry)
                for entry in scenarios
            }
            for future in concurrent.futures.as_completed(futures):
                payloads[futures[future]] = future.result()

    for entry in scenarios:
        key = scenario_key(entry)
        payload = payloads[key]
        # 结果 payload 已在内存，--update-baseline 直接投影，避免二次读盘解析 28MB JSON。
        # 用 payload[k] 而非 .get(k)：契约违约（缺 key）必须出声，不能静默写 null baseline。
        if args.update_baseline:
            baseline_slims[key] = {k: payload[k] for k in BASELINE_KEYS}
        summary = payload.get("summary", {}) if isinstance(payload.get("summary"), dict) else {}
        failures = payload.get("failures", []) or []
        regressions: list[str] = []

        if args.baseline:
            baseline_payload = load_json(args.baseline_dir / f"{key}.json")
            if baseline_payload is None:
                regressions.append("no baseline recorded for this scenario")
            else:
                base_summary = baseline_payload.get("summary", {})
                regressions = compare_summary(base_summary, summary, scenario_tolerances(tolerances, entry))

        rows.append({
            "scenario": key,
            "result_path": str(args.results_dir / f"{key}.json"),
            "result": payload.get("result", "FAIL"),
            "failures": failures,
            "warnings": payload.get("warnings", []) or [],
            "regressions": regressions,
        })

    if args.update_baseline:
        # 只写精简版（BASELINE_KEYS），丢弃 samples / npc_trajectories。
        # baseline 只被 compare_summary 读 summary，全量 28MB/场景只会让 repo 膨胀、
        # baseline 失去可读 diff。完整结果仍在 results_dir。slim 在主循环已投影好，
        # 这里只负责落盘。
        args.baseline_dir.mkdir(parents=True, exist_ok=True)
        for key, slim in baseline_slims.items():
            (args.baseline_dir / f"{key}.json").write_text(
                json.dumps(slim, indent=2, ensure_ascii=False) + "\n",
                encoding="utf-8")
        print(f"\nupdated slim baseline in {args.baseline_dir} "
              f"({len(baseline_slims)} scenarios)")
        write_run_manifest(args.results_dir, args.suite, suite, rows, run_stamp, active_workers)
        return 0

    if not args.no_archive:
        for row in rows:
            if row["result"] == "PASS" and not row["regressions"]:
                continue
            payload = load_json(Path(row["result_path"])) or {}
            archived = archive_failed_result(
                payload, Path(row["result_path"]), args.archive_dir, run_stamp
            )
            row["bad_case_path"] = str(archived) if archived else None
    write_run_manifest(args.results_dir, args.suite, suite, rows, run_stamp, active_workers)
    print_report(rows)

    failed = [r for r in rows if r["result"] != "PASS"]
    regressed = [r for r in rows if r["regressions"]]
    if failed:
        print(f"\n{len(failed)} scenario(s) FAILED behavioral checks.")
    if args.baseline and regressed:
        print(f"{len(regressed)} scenario(s) REGRESSED vs baseline.")
    if failed or (args.baseline and regressed):
        return 2
    print("\nALL scenarios PASS within the regression envelope.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
