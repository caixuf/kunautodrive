#!/usr/bin/env python3
"""demo_status_panel 的渲染契约测试。

守三件容易被改坏的事：
  1. 横幅/栈行必须**按配置生成**（感知源、物理模型、MPC 开关都从 pipeline 读），
     不许回退成硬编码文案；
  2. 状态行的总线延迟必须取核心链 topic 的 lat_us，**不能**用 metrics.latency
     （那是 fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，会显示成"零延迟"）；
  3. 窄终端必须按固定顺序丢可选尾部字段，且缺字段时显示 "--" 而不是抛异常。

运行：python3 -m pytest tests/test_demo_status_panel.py -v
或：  python3 tests/test_demo_status_panel.py
"""

from __future__ import annotations

import importlib.util
import json
import pathlib
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location(
    "demo_status_panel", ROOT / "tools" / "demo_status_panel.py")
panel = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(panel)


def _pipeline(perc_mode="ground_truth", ltv=0, physics="kinematic", radar=0):
    def params(d):
        return json.dumps(d)
    return {
        "processes": [
            {"name": "flowsim", "params": params({"physics_model": physics})},
            {"name": "perception", "params": params({"mode": perc_mode})},
            {"name": "control", "params": params({"ltv_mpc_enable": ltv})},
            {"name": "sensor_model", "params": params({"enable_radar": radar})},
        ]
    }


def _topology(latency_avg=0, core_lat=(191, 250, 20, 57)):
    topics = [
        {"topic": "vehicle/state", "lat_us": core_lat[0], "freq": 59.0, "subs": 22},
        {"topic": "perception/obstacles", "lat_us": core_lat[1], "freq": 19.9, "subs": 19},
        {"topic": "planning/trajectory", "lat_us": core_lat[2], "freq": 20.8, "subs": 11},
        {"topic": "control/cmd", "lat_us": core_lat[3], "freq": 20.7, "subs": 9},
        {"topic": "sensor/gps", "lat_us": 0, "freq": 0, "subs": 3},
    ]
    return {
        "metrics": {
            "latency": {"avg_us": latency_avg},
            "bus": {"published": 100, "delivered": 200, "dropped": 0},
            "vehicle": {"speed": 12.34},
            "behavior": {"state": "CRUISE", "committed_lane": 1, "best_gap": 9.5},
            "planning_debug": {"active_scenario": "LaneFollowScenario", "n_wp": 19,
                               "command_speed": 9.0},
            "control_debug": {"mode": "ACCEL", "mpc_used": False, "lat_error": 0.01},
            "odd": {"in_odd": True},
            "tor": {"state": "ACTIVE"},
            "degrade": {"level": 0},
            "scene": {"perceived": [{}] * 50, "perception_entities": [{}] * 48,
                      "predictions": [], "entities": [{}] * 40},
            "topics": topics,
        }
    }


def test_stack_reflects_perception_mode():
    out = panel.render_stack(_pipeline(perc_mode="sensor"))
    assert "sensor(DBSCAN)" in out
    assert "GT(v/state)" not in out


def test_stack_reflects_ground_truth_mode():
    out = panel.render_stack(_pipeline(perc_mode="ground_truth"))
    assert "GT(v/state)" in out


def test_stack_reflects_mpc_switch():
    assert "LTV-MPC" not in panel.render_stack(_pipeline(ltv=0))
    assert "LTV-MPC" in panel.render_stack(_pipeline(ltv=1))


def test_stack_reflects_physics_model():
    assert "kinematic" in panel.render_stack(_pipeline(physics="kinematic"))
    assert "dynamic" in panel.render_stack(_pipeline(physics="dynamic"))


def test_stack_lines_have_fixed_inner_width():
    for line in panel.render_stack(_pipeline()).splitlines():
        assert len(line) == 64, f"栈行内宽不一致: {len(line)}"


def test_status_uses_core_topic_latency_not_fusion_latency():
    out = panel.render_status(_topology(latency_avg=0), "GT", 200)
    assert "bus p50 250us" in out
    assert "lat=0" not in out


def test_status_shows_perception_source_and_counts():
    out = panel.render_status(_topology(), "SENSOR", 200)
    assert "perc 50 SENSOR" in out
    assert "trk 48" in out
    assert "pred 0" in out


def test_status_drops_optional_tail_when_narrow():
    wide = panel.render_status(_topology(), "GT", 400)
    narrow = panel.render_status(_topology(), "GT", 70)
    assert "bus p50" in wide
    assert "bus p50" not in narrow
    assert "v 12.3m/s" in narrow


def test_status_handles_missing_fields_without_raising():
    out = panel.render_status({"metrics": {}}, "GT", 200)
    assert "--" in out
    assert out.strip()


def test_status_reports_mpc_runtime_flag():
    topo = _topology()
    topo["metrics"]["control_debug"]["mpc_used"] = True
    assert "mpc=on" in panel.render_status(topo, "GT", 200)


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-v"]))
