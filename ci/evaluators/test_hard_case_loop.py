"""Unit tests for tools/hard_case_loop.py（难例挖掘闭环）。"""
import json
from pathlib import Path

from tools.hard_case_loop import (
    failure_signature, mine_payloads, score_payload, write_regression_suite,
)


def _p(name, result="PASS", failures=None, warnings=None, summary=None):
    return {"scenario": name, "result": result, "failures": failures or [],
            "warnings": warnings or [], "summary": summary or {}}


def test_fail_scores_highest_and_near_miss_counts():
    assert score_payload(_p("a", "FAIL", ["collision at 12.3m"]))[0] >= 100
    s, r = score_payload(_p("b", summary={"min_road_margin_m": 0.1}))
    assert s == 25 and r[0].startswith("near_miss:min_road_margin_m")
    assert score_payload(_p("c", summary={"min_road_margin_m": 0.9}))[0] == 0


def test_signature_normalizes_numbers():
    a = failure_signature(["collision at 12.3 m, t=4.5"])
    b = failure_signature(["collision at 99.1 m, t=7.0"])
    assert a == b
    assert failure_signature([]) == "near_miss"


def test_mine_dedup_keeps_worst_and_rates():
    payloads = [
        _p("straight_road_fuzz_000001", "FAIL", ["collision at 1m"]),
        _p("straight_road_fuzz_000002", "FAIL", ["collision at 2m"],
           warnings=["stale"]),
        _p("curve_road_fuzz_000003", summary={"max_lane_error_m": 1.5}),
        _p("curve_road_fuzz_000004", summary={"max_lane_error_m": 0.2}),
    ]
    rep = mine_payloads(payloads)
    assert rep["total_runs"] == 4
    assert rep["hard_cases"] == 3
    assert rep["discovery_rate"] == 0.75
    assert rep["unique_signatures"] == 2  # collision 去重 + near_miss
    kept_names = {h["scenario"] for h in rep["kept"]}
    assert "straight_road_fuzz_000002" in kept_names  # 分高者留


def test_write_regression_suite_roundtrip(tmp_path: Path):
    variants = tmp_path / "variants"
    variants.mkdir()
    (variants / "straight_road_fuzz_000001.json").write_text(
        json.dumps({"name": "straight_road_fuzz_000001"}), encoding="utf-8")
    rep = mine_payloads([
        _p("straight_road_fuzz_000001", "FAIL", ["collision"])])
    suite_path = write_regression_suite(rep, variants, tmp_path / "reg")
    suite = json.loads(suite_path.read_text(encoding="utf-8"))
    assert len(suite["scenarios"]) == 1
    entry = suite["scenarios"][0]
    assert entry["enabled"] is True
    assert entry["_hard_case"]["score"] >= 100
    assert (tmp_path / "reg" / "straight_road_fuzz_000001.json").is_file()
    assert (tmp_path / "reg" / "mining_report.json").is_file()
