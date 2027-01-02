#!/usr/bin/env python3
"""Behavior tests for demo_evaluator configuration-driven checks."""

import importlib.util
import json
import math
import os
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def load_evaluator():
    spec = importlib.util.spec_from_file_location("demo_evaluator", ROOT / "ci/evaluators/demo_evaluator.py")
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


class DemoEvaluatorTest(unittest.TestCase):
    def test_road_network_projection_prefers_nearest_ramp_over_wider_road(self):
        evaluator = load_evaluator()
        scene = {
            "road_network": {
                "edges": [
                    {
                        "lanes": 1,
                        "lane_width": 3.5,
                        "nodes": [[0.0, 0.0], [100.0, 0.0]],
                    },
                    {
                        "lanes": 4,
                        "lane_width": 3.5,
                        "nodes": [[0.0, 10.0], [100.0, 10.0]],
                    },
                ],
            },
        }

        projection = evaluator._road_network_projection(scene, 50.0, 0.5)

        self.assertIsNotNone(projection)
        _, signed_offset, lane_count, _, _, _, edge_index = projection
        self.assertEqual(lane_count, 1)
        self.assertAlmostEqual(signed_offset, 0.5)
        self.assertEqual(edge_index, 0)

    def test_formal_metrics_report_tracking_comfort_and_timing_groups(self):
        evaluator = load_evaluator()
        samples = [
            {"t_demo": 0.0},
            {"t_demo": 0.1},
            {"t_demo": 0.2},
        ]
        series = [
            {"lane_error": 1.0, "speed": 0.0},
            {"lane_error": 0.5, "speed": 1.0},
            {"lane_error": 0.25, "speed": 2.0},
        ]
        metrics = evaluator.compute_formal_metrics(series, samples)
        self.assertEqual(metrics["trajectory_metric_type"], "closed_loop_lane_tracking")
        self.assertAlmostEqual(metrics["trajectory_ade_m"], 0.583333, places=4)
        self.assertAlmostEqual(metrics["trajectory_fde_m"], 0.25)
        self.assertAlmostEqual(metrics["comfort_accel_rms_mps2"], 10.0, places=4)
        self.assertEqual(metrics["timing_sample_count"], 3)
        self.assertAlmostEqual(metrics["timing_sample_period_mean_s"], 0.1)

    def test_formal_metrics_accept_dashboard_unix_second_timestamps(self):
        evaluator = load_evaluator()
        metrics = evaluator.compute_formal_metrics(
            [{"lane_error": 0.0, "speed": 0.0}] * 3,
            [
                {"timestamp": 1_700_000_000.0},
                {"timestamp": 1_700_000_000.1},
                {"timestamp": 1_700_000_000.2},
            ],
        )
        self.assertAlmostEqual(metrics["timing_sample_period_mean_s"], 0.1)

    def test_formal_metrics_ignores_duplicate_timestamp_tail(self):
        """仿真结束后 collect_samples 重复 append 冻结帧 → 尾部 dt=0 不得灌爆 jerk。"""
        evaluator = load_evaluator()
        samples = [{"t_demo": i * 0.1} for i in range(20)]
        samples += [{"t_demo": 19 * 0.1} for _ in range(30)]  # 冻结尾巴
        series = [{"lane_error": 0.0, "speed": 12.0 + 0.02 * i} for i in range(20)]
        series += [{"lane_error": 0.0, "speed": 12.0 + 0.02 * 19} for _ in range(30)]
        metrics = evaluator.compute_formal_metrics(series, samples)
        # dt=0 被守卫剔除，无除法爆炸
        self.assertLess(metrics["comfort_jerk_max_mps3"], 5.0)
        self.assertAlmostEqual(metrics["timing_sample_period_mean_s"], 0.1, places=6)

    def test_formal_metrics_prefers_sim_clock_when_present(self):
        """t_us 存在时必须用仿真钟：墙钟抖动（微样本）不得污染 period/jerk。"""
        evaluator = load_evaluator()
        samples = []
        for i in range(20):
            wall = [i * 0.1, i * 0.1 + 0.0192, i * 0.1 - 0.64][i % 3]  # 抖动的墙钟
            samples.append({"t_demo": wall, "metrics": {"scene": {"t_us": i * 100_000}}})
        series = [{"lane_error": 0.0, "speed": 12.0 - 0.05 * i} for i in range(20)]
        metrics = evaluator.compute_formal_metrics(series, samples)
        self.assertEqual(metrics["timing_clock"], "sim")
        self.assertAlmostEqual(metrics["timing_sample_period_mean_s"], 0.1, places=6)

    def test_formal_metrics_falls_back_to_wall_clock_without_sim_clock(self):
        """无 t_us 时必须回退墙钟（t_demo），且标注为 wall。"""
        evaluator = load_evaluator()
        samples = [{"t_demo": i * 0.1} for i in range(20)]
        series = [{"lane_error": 0.0, "speed": 12.0} for _ in range(20)]
        metrics = evaluator.compute_formal_metrics(series, samples)
        self.assertEqual(metrics["timing_clock"], "wall")
        self.assertAlmostEqual(metrics["timing_sample_period_mean_s"], 0.1, places=6)

    def test_timestamp_delta_handles_microseconds_without_scaling_seconds(self):
        evaluator = load_evaluator()
        self.assertAlmostEqual(
            evaluator._timestamp_delta_seconds(1_700_000_000.1, 1_700_000_000.0),
            0.1,
            places=6,
        )

    def test_shadow_sidecar_uses_worker_workspace(self):
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as workspace:
            previous = os.environ.get("FLOWENGINE_TEMP_DIR")
            os.environ["FLOWENGINE_TEMP_DIR"] = workspace
            try:
                self.assertEqual(
                    evaluator._shadow_inference_files()[1],
                    Path(workspace) / "flow_tiny_inference.json",
                )
            finally:
                if previous is None:
                    os.environ.pop("FLOWENGINE_TEMP_DIR", None)
                else:
                    os.environ["FLOWENGINE_TEMP_DIR"] = previous
        self.assertAlmostEqual(
            evaluator._timestamp_delta_seconds(1_700_000_000_100_000.0,
                                               1_700_000_000_000_000.0),
            0.1,
            places=6,
        )

    def test_shadow_gate_requires_enough_settled_samples(self):
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as workspace:
            previous = os.environ.get("FLOWENGINE_TEMP_DIR")
            os.environ["FLOWENGINE_TEMP_DIR"] = workspace
            try:
                Path(workspace, "flow_tiny_inference.json").write_text(
                    '{"shadow_delta": -6.0, "shadow_speed_mae": 6.0, '
                    '"shadow_settled_n": 3, '
                    '"shadow_speed_mae_settled": 1.0}\n',
                    encoding="utf-8",
                )
                metrics = evaluator._load_shadow_metrics()
            finally:
                if previous is None:
                    os.environ.pop("FLOWENGINE_TEMP_DIR", None)
                else:
                    os.environ["FLOWENGINE_TEMP_DIR"] = previous

        self.assertFalse(metrics["gate_ready"])
        self.assertIsNone(metrics["mae"])
        self.assertEqual(metrics["settled_n"], 3)
        self.assertAlmostEqual(metrics["full_mae"], 6.0)

    def test_shadow_gate_uses_settled_mae_when_ready(self):
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as workspace:
            previous = os.environ.get("FLOWENGINE_TEMP_DIR")
            os.environ["FLOWENGINE_TEMP_DIR"] = workspace
            try:
                Path(workspace, "flow_tiny_inference.json").write_text(
                    '{"shadow_delta": -1.0, "shadow_speed_mae": 4.0, '
                    '"shadow_settled_n": 20, '
                    '"shadow_speed_mae_settled": 1.5}\n',
                    encoding="utf-8",
                )
                metrics = evaluator._load_shadow_metrics()
            finally:
                if previous is None:
                    os.environ.pop("FLOWENGINE_TEMP_DIR", None)
                else:
                    os.environ["FLOWENGINE_TEMP_DIR"] = previous

        self.assertTrue(metrics["gate_ready"])
        self.assertAlmostEqual(metrics["mae"], 1.5)
        self.assertAlmostEqual(metrics["full_mae"], 4.0)

    def test_shadow_gate_does_not_fail_without_settled_evidence(self):
        evaluator = load_evaluator()
        failures, warnings = evaluator._shadow_gate_issues({
            "delta": -6.0,
            "full_mae": 6.0,
            "mae": None,
            "settled_n": 0,
            "gate_ready": False,
        })
        self.assertEqual(failures, [])
        self.assertEqual(warnings, [])

        failures, warnings = evaluator._shadow_gate_issues({
            "delta": -6.0,
            "full_mae": 6.0,
            "mae": None,
            "settled_n": 3,
            "gate_ready": False,
        })
        self.assertEqual(failures, [])
        self.assertIn("inconclusive", warnings[0])

    def test_shadow_gate_skips_direct_control_output_contract(self):
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as workspace:
            previous = os.environ.get("FLOWENGINE_TEMP_DIR")
            os.environ["FLOWENGINE_TEMP_DIR"] = workspace
            try:
                Path(workspace, "flow_tiny_inference.json").write_text(
                    '{"shadow_delta": -9.0, "shadow_speed_mae": 9.0, '
                    '"shadow_settled_n": 20, '
                    '"shadow_speed_mae_settled": 9.0, '
                    '"prediction_contract": "direct_control", '
                    '"shadow_gate_supported": false}\n',
                    encoding="utf-8",
                )
                metrics = evaluator._load_shadow_metrics()
                failures, warnings = evaluator._shadow_gate_issues(metrics)
            finally:
                if previous is None:
                    os.environ.pop("FLOWENGINE_TEMP_DIR", None)
                else:
                    os.environ["FLOWENGINE_TEMP_DIR"] = previous

        self.assertFalse(metrics["gate_supported"])
        self.assertFalse(metrics["gate_ready"])
        self.assertIsNone(metrics["mae"])
        self.assertEqual(failures, [])
        self.assertIn("direct_control", warnings[0])

    def test_evaluation_payload_has_v1_envelope_and_legacy_summary(self):
        evaluator = load_evaluator()
        summary = {"scenario": "straight_road", "avg_speed_mps": 8.0}
        payload = evaluator.build_evaluation_payload(
            summary=summary,
            result="PASS",
            failures=[],
            warnings=["sample warning"],
            samples=[{"timestamp": 1.0}],
            npc_trajectories={"1": [{"t": 0.0, "x": 2.0}]},
            safety_evidence=None,
            scenario_file="scenarios/straight_road.json",
            mode="closed_loop",
            run_id="run-test-001",
        )

        self.assertEqual(payload["schema_version"], 1)
        self.assertEqual(payload["run"]["run_id"], "run-test-001")
        self.assertEqual(payload["run"]["scenario_id"], "straight_road")
        self.assertEqual(payload["run"]["mode"], "closed_loop")
        self.assertEqual(payload["metrics"], summary)
        self.assertIs(payload["summary"], summary)
        self.assertEqual(payload["npc_trajectories"]["1"][0]["x"], 2.0)

    def test_safety_evidence_contract_accepts_l3_emergency_stop(self):
        evaluator = load_evaluator()
        evidence = {
            "schema_version": 1,
            "fault": {
                "id": "raw_cmd_timeout",
                "type": "data_timeout",
                "component": "safety_control",
                "injected": True,
                "injected_at_us": 1_500_000,
                "detected_at_us": 3_500_001,
            },
            "degrade": {"level": 3, "reason": 9},
            "action": {
                "name": "emergency_stop",
                "immediate_stop": True,
                "command": {"throttle": 0.0, "brake": 1.0, "steer": 0.0},
            },
        }
        self.assertEqual(evaluator.validate_safety_evidence(evidence), [])

    def test_safety_evidence_contract_rejects_missing_brake(self):
        evaluator = load_evaluator()
        evidence = {
            "schema_version": 1,
            "fault": {
                "id": "raw_cmd_timeout",
                "type": "data_timeout",
                "component": "safety_control",
                "injected": True,
                "injected_at_us": 1,
                "detected_at_us": 2,
            },
            "degrade": {"level": 3},
            "action": {
                "name": "emergency_stop",
                "immediate_stop": True,
                "command": {"throttle": 0.0, "brake": 0.5},
            },
        }
        failures = evaluator.validate_safety_evidence(evidence)
        self.assertTrue(failures)
        self.assertIn("brake=1", failures[0])

    def test_safety_state_evidence_contract_accepts_periodic_snapshot(self):
        # L3-P0④：正常场景也带安全证据（周期状态快照）。契约为非故障证据。
        evaluator = load_evaluator()
        evidence = {
            "schema_version": 1,
            "evidence_type": "safety_state",
            "fault": {"id": "none", "type": "none", "component": "safety_control",
                      "injected": False},
            "degrade": {"level": 0, "reason": 0},
            "action": {
                "name": "none",
                "immediate_stop": False,
                "mrm_stop": False,
                "disable_lane_change": False,
                "command": {"throttle": 0.3, "brake": 0.0, "steer": 0.01},
            },
        }
        self.assertEqual(evaluator.validate_safety_evidence(evidence), [])

    def test_safety_state_evidence_rejects_injected_flag(self):
        evaluator = load_evaluator()
        evidence = {
            "schema_version": 1,
            "evidence_type": "safety_state",
            "fault": {"id": "none", "injected": True},
            "degrade": {"level": 0},
            "action": {"command": {"throttle": 0.0, "brake": 0.0}},
        }
        failures = evaluator.validate_safety_evidence(evidence)
        self.assertTrue(failures)
        self.assertIn("must not be injected", failures[0])

    def test_expected_edges_are_generated_from_pipeline(self):
        evaluator = load_evaluator()
        pipeline = {
            "processes": [
                {"name": "producer", "publish": [{"topic": "topic/a", "type": "A"}]},
                {"name": "consumer", "subscribe": ["topic/a"]},
                {"name": "observer", "subscribe": ["topic/missing"]},
            ]
        }

        self.assertEqual(
            evaluator.expected_edges_from_pipeline(pipeline),
            [("producer", "topic/a", "consumer")],
        )

    def test_lane_change_requirement_is_scenario_criteria(self):
        evaluator = load_evaluator()
        sample = {
            "timestamp": 1.0,
            "metrics": {
                "topics": [
                    {"topic": "vehicle/state", "freq": 20.0},
                    {"topic": "sensor/lidar", "freq": 20.0},
                    {"topic": "sensor/gps", "freq": 10.0},
                    {"topic": "fusion/localization", "freq": 20.0},
                    {"topic": "planning/trajectory", "freq": 10.0},
                    {"topic": "control/raw_cmd", "freq": 10.0},
                    {"topic": "control/cmd", "freq": 10.0},
                ],
                "vehicle": {"speed": 10.0, "x": 100.0},
                "scene": {"ego": {"x": 100.0, "y": -1.75, "speed": 10.0}, "obstacles": []},
            },
            "nodes": [],
        }

        failures, _, _ = evaluator.score(
            [sample, sample],
            ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 0.0, "min_avg_speed_mps": 0.0},
            expected_edges=[],
        )
        self.assertFalse(any("lane" in failure for failure in failures))

        failures, _, _ = evaluator.score(
            [sample, sample],
            ROOT / "does-not-exist.log",
            criteria={"required_lane_changes": 1, "min_distance_m": 0.0, "min_avg_speed_mps": 0.0},
            expected_edges=[],
        )
        self.assertTrue(any("lane changes too few" in failure for failure in failures))

    def test_perception_metrics_layered_recognition_rate(self):
        """Task 5: 分层识别率按 vehicle/vru 分层统计，漏检行人时 vru 识别率为 0。"""
        evaluator = load_evaluator()
        # 3 帧：每帧 2 car + 1 pedestrian 真值；perceived 仅匹配 car，漏检 ped
        series = []
        for _ in range(3):
            series.append({
                "x": 0.0, "speed": 10.0,
                "entities": [
                    {"id": 1, "type": "car", "x": 20.0, "y": -1.75},
                    {"id": 2, "type": "car", "x": 40.0, "y": 1.75},
                    {"id": 3, "type": "pedestrian", "x": 5.0, "y": 5.0},
                    {"id": 0, "type": "ego", "x": 0.0, "y": 0.0},
                ],
                # obs_world = 真值障碍（覆盖率分母）；perceived_world = 感知输出
                "obs_world": [
                    {"id": 1, "x": 20.0, "y": -1.75},
                    {"id": 2, "x": 40.0, "y": 1.75},
                    {"id": 3, "x": 5.0, "y": 5.0},
                ],
                "perceived_world": [
                    {"id": 100, "x": 20.5, "y": -1.75},   # 命中 car 1
                    {"id": 101, "x": 39.5, "y": 1.75},    # 命中 car 2
                    # 行人漏检
                ],
            })
        result = evaluator._compute_perception_metrics(series, [0.0, 1.0, 2.0])
        self.assertAlmostEqual(result["recognition_rate_vehicle"], 1.0)
        self.assertAlmostEqual(result["recognition_rate_vru"], 0.0)
        # 3 帧 × (2 car 命中 + 1 ped 漏) = 6 命中 / 9 真值 = 2/3
        self.assertAlmostEqual(result["recognition_rate_overall"], 2.0 / 3.0)
        self.assertEqual(result["truth_count_vehicle"], 6)
        self.assertEqual(result["truth_count_vru"], 3)
        self.assertEqual(result["truth_count_overall"], 9)
        # by_type 细粒度
        self.assertAlmostEqual(result["recognition_rate_by_type"]["car"], 1.0)
        self.assertAlmostEqual(result["recognition_rate_by_type"]["pedestrian"], 0.0)

    def test_recognition_uses_perception_output_not_truth(self):
        """识别率必须来自感知输出：真值有障碍但感知为空 → 0，而不是 1.0。

        2026-09-21 前的实现用 obs_world（monitor 从 vehicle/state 真值构造）当
        perceived，等于真值自比：ground_truth 与 sensor 模式跑出完全相同的
        recognition_rate_overall=1.000，感知链路坏了 CI 也不报。
        """
        evaluator = load_evaluator()
        series = [{
            "x": 0.0, "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 20.0, "y": 0.0},
                         {"id": 2, "type": "pedestrian", "x": 30.0, "y": 0.0}],
            "obs_world": [{"id": 1, "x": 20.0, "y": 0.0},
                          {"id": 2, "x": 30.0, "y": 0.0}],   # 真值两个都在
            "perceived_world": [{"id": 100, "x": 20.5, "y": 0.0}],  # 感知只看到车
        }]
        r = evaluator._compute_perception_metrics(series, [0.0])
        self.assertAlmostEqual(r["recognition_rate_vehicle"], 1.0)
        self.assertAlmostEqual(r["recognition_rate_vru"], 0.0)
        self.assertAlmostEqual(r["recognition_rate_overall"], 0.5)
        self.assertAlmostEqual(r["perception_coverage"], 1.0)
        self.assertAlmostEqual(r["perceived_count_avg"], 1.0)

        # 真值有、感知完全没有 → 覆盖率 0、识别率 0（旧实现这里会是 1.0）
        series[0]["perceived_world"] = []
        r2 = evaluator._compute_perception_metrics(series, [0.0])
        self.assertAlmostEqual(r2["perception_coverage"], 0.0)
        self.assertAlmostEqual(r2["recognition_rate_overall"], 0.0)

    def _write_pipeline(self, mode: str, prod_range_m: float, cons_range_m: float,
                        fov_deg: float = 120.0) -> Path:
        """写一份临时 pipeline 配置并返回路径（供 FLOW_PIPELINE 注入）。"""
        td = tempfile.mkdtemp()
        cfg = Path(td) / "pipeline_test.json"
        cfg.write_text(json.dumps({"processes": [
            {"name": "sensor_model", "params": json.dumps(
                {"lidar_mode": 1, "lidar_fov_deg": fov_deg,
                 "lidar_max_range_m": prod_range_m})},
            {"name": "perception", "params": json.dumps(
                {"mode": mode, "lidar_max_range_m": cons_range_m})},
        ]}))
        return cfg

    def _pin_pipeline(self, cfg: Path) -> None:
        prev = os.environ.get("FLOW_PIPELINE")
        os.environ["FLOW_PIPELINE"] = str(cfg)

        def restore():
            if prev is None:
                os.environ.pop("FLOW_PIPELINE", None)
            else:
                os.environ["FLOW_PIPELINE"] = prev

        self.addCleanup(restore)

    def test_recognition_denominator_excludes_unobservable_truth(self):
        """sensor 模式下锥外真值不计入分母：身后 / 超量程 / 出 FOV 都不算"漏检"。

        旧的"全部真值"分母把物理不可见判成漏检 —— 实测 urban_challenge 只有
        27.2% 的真值落在 ego 前向锥内，于是 sensor 模式无论多准都被压到 ~30% FAIL。
        """
        evaluator = load_evaluator()
        self._pin_pipeline(self._write_pipeline("sensor", 120.0, 120.0))
        series = [{
            "x": 0.0, "y": 0.0, "heading": 0.0, "speed": 10.0,
            "entities": [
                {"id": 1, "type": "car", "x": 50.0, "y": 0.0},     # 锥内（命中）
                {"id": 2, "type": "car", "x": -30.0, "y": 0.0},    # 身后
                {"id": 3, "type": "car", "x": 500.0, "y": 0.0},    # 超 120m 量程
                {"id": 4, "type": "car", "x": 0.0, "y": -5.0},     # 正侧方（±60° 外）
            ],
            "obs_world": [{"id": 1, "x": 50.0, "y": 0.0}],
            "perceived_world": [{"id": 100, "x": 50.5, "y": 0.0}],
        }]
        r = evaluator._compute_perception_metrics(series, [0.0])
        self.assertEqual(r["perception_mode"], "sensor")
        self.assertTrue(r["perception_observability_applied"])
        self.assertEqual(r["truth_count_overall"], 1)   # 只有正前方那辆
        self.assertAlmostEqual(r["recognition_rate_overall"], 1.0)
        self.assertAlmostEqual(r["perception_observable_ratio"], 0.25)
        self.assertAlmostEqual(r["perception_range_m"], 120.0)
        self.assertAlmostEqual(r["perception_fov_deg"], 120.0)

    def test_observability_cone_only_armed_in_sensor_mode(self):
        """ground_truth 模式**不做**锥内化：它的感知输入就是全部真值。

        无条件锥内化会把"actor 全程在视锥外"的场景（city_comprehensive /
        multi_light 各只声明 1~2 辆车）分母打成 0 → 门禁从"虚满分"翻成"无法判定"。
        """
        evaluator = load_evaluator()
        self._pin_pipeline(self._write_pipeline("ground_truth", 120.0, 120.0))
        series = [{
            "x": 0.0, "y": 0.0, "heading": 0.0, "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 500.0, "y": 0.0}],   # 锥外
            "obs_world": [{"id": 1, "x": 500.0, "y": 0.0}],
            "perceived_world": [{"id": 100, "x": 500.0, "y": 0.0}],
        }]
        r = evaluator._compute_perception_metrics(series, [0.0])
        self.assertEqual(r["perception_mode"], "ground_truth")
        self.assertFalse(r["perception_observability_applied"])
        self.assertEqual(r["truth_count_overall"], 1)          # 锥外也计入
        self.assertAlmostEqual(r["recognition_rate_overall"], 1.0)
        self.assertIsNone(r["perception_observable_ratio"])

    def test_recognition_falls_back_without_ego_pose(self):
        """sensor 模式但缺 ego y/heading → 退回旧口径，并标记未生效。

        不允许"静默退回旧口径"：`perception_observability_applied=False` 由
        score() 转成 WARN，否则度量退化无人知晓。
        """
        evaluator = load_evaluator()
        self._pin_pipeline(self._write_pipeline("sensor", 120.0, 120.0))
        series = [{
            "x": 0.0, "speed": 10.0,          # 故意不给 y / heading
            "entities": [{"id": 1, "type": "car", "x": 500.0, "y": 0.0}],
            "obs_world": [{"id": 1, "x": 500.0, "y": 0.0}],
            "perceived_world": [{"id": 100, "x": 500.0, "y": 0.0}],
        }]
        r = evaluator._compute_perception_metrics(series, [0.0])
        self.assertEqual(r["perception_mode"], "sensor")
        self.assertFalse(r["perception_observability_applied"])
        self.assertEqual(r["truth_count_overall"], 1)   # 500m 外也计入（旧口径）
        self.assertAlmostEqual(r["recognition_rate_overall"], 1.0)
        self.assertIsNone(r["perception_observable_ratio"])

    def test_pipeline_spec_takes_min_range_of_producer_and_consumer(self):
        """量程取生产者/消费者两处的 min：分歧时链路实际能看到的是较小者。

        `sensor_model.lidar_max_range_m` 与 `perception.lidar_max_range_m` 各有一份
        量程门（consumer 默认 60m 会把 producer 发的远处点静默丢光）。这里钉住
        "min" 这个语义，防止可观测性分母比链路真实视野更乐观。
        """
        evaluator = load_evaluator()
        cfg = self._write_pipeline("sensor", 120.0, 60.0, fov_deg=100.0)
        self._pin_pipeline(cfg)
        self.assertEqual(evaluator.pipeline_perception_spec(), (True, 100.0, 60.0))
        cfg2 = self._write_pipeline("ground_truth", 120.0, 120.0)
        self._pin_pipeline(cfg2)
        self.assertEqual(evaluator.pipeline_perception_spec(), (False, 120.0, 120.0))

    def test_coverage_denominator_is_cone_aware_in_sensor_mode(self):
        """覆盖率分母同样锥内化：锥外真值不算"该看见"，但锥内真值没输出仍要抓。"""
        evaluator = load_evaluator()
        self._pin_pipeline(self._write_pipeline("sensor", 120.0, 120.0))
        far = [{
            "x": 0.0, "y": 0.0, "heading": 0.0, "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 500.0, "y": 0.0}],   # 锥外
            "obs_world": [{"id": 1, "x": 500.0, "y": 0.0}],
            "perceived_world": [],
        }]
        r = evaluator._compute_perception_metrics(far, [0.0])
        self.assertAlmostEqual(r["perception_coverage"], 1.0)  # 分母为 0 → 约定 1.0

        near = [{
            "x": 0.0, "y": 0.0, "heading": 0.0, "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 30.0, "y": 0.0}],    # 锥内
            "obs_world": [{"id": 1, "x": 30.0, "y": 0.0}],
            "perceived_world": [],
        }]
        r2 = evaluator._compute_perception_metrics(near, [0.0])
        self.assertAlmostEqual(r2["perception_coverage"], 0.0)  # 真掉线，仍抓得住

        # 非 sensor 模式不受影响（旧口径）
        self._pin_pipeline(self._write_pipeline("ground_truth", 120.0, 120.0))
        r3 = evaluator._compute_perception_metrics(far, [0.0])
        self.assertAlmostEqual(r3["perception_coverage"], 0.0)

    def test_perception_metrics_warning_lead_time(self):
        """预警提前量 = TTC 跌破临界时刻 - 首次检测时刻，按**真值身份**跟踪。

        故意让 perception/obstacles 的 id 每帧递增（模拟 perception_points.c 的
        `frame_id*100+ci`）—— 跟踪键是真值实体身份，所以提前量照旧算得出来；用帧内
        局部 id 跟踪会恒 0（2026-09-22 sensor 模式 FAIL 的第一个根因）。
        """
        evaluator = load_evaluator()
        # 固定障碍 x=50；ego 从 x=0 匀速 10m/s，10 帧每秒 1 帧。
        # TTC < 3s 时 ego_x > 20 → 第 5 帧（ego_x=25, TTC=2.5）首次跌破。
        # 首次检测在第 0 帧 → warning_lead = 5.0s。
        series = []
        timestamps = []
        for i in range(10):
            series.append({
                "x": float(i * 5), "speed": 10.0,
                "entities": [{"id": 1, "type": "car", "x": 50.0, "y": 0.0}],
                "obs_world": [{"id": 1, "x": 50.0, "y": 0.0}],
                "perceived_world": [{"id": 100 * i, "x": 50.0, "y": 0.0}],  # 帧内局部 id
            })
            timestamps.append(float(i))
        result = evaluator._compute_perception_metrics(series, timestamps)
        self.assertEqual(result["critical_event_count"], 1)
        self.assertAlmostEqual(result["warning_lead_avg_s"], 5.0, places=2)
        self.assertAlmostEqual(result["warning_lead_min_s"], 5.0, places=2)
        # 末帧 ego_x=45, TTC=5/10=0.5
        self.assertAlmostEqual(result["min_ttc_s"], 0.5, places=2)

    def test_warning_lead_is_zero_when_truth_obstacle_never_detected(self):
        """真值障碍变成临界却从未被感知命中 → 提前量 0（"完全没预警"要 FAIL）。

        第一次检测必须来自"落在该真值匹配半径内"的感知输出；感知输出在别处
        （y=40 离真值 40m）不算命中，于是这个临界事件没有任何预警。
        """
        evaluator = load_evaluator()
        series = [{
            "x": float(i * 5), "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 50.0, "y": 0.0}],
            "obs_world": [{"id": 1, "x": 50.0, "y": 0.0}],
            "perceived_world": [{"id": 100 * i, "x": 50.0, "y": 40.0}],  # 不匹配真值
        } for i in range(10)]
        result = evaluator._compute_perception_metrics(
            series, [float(i) for i in range(10)])
        self.assertEqual(result["critical_event_count"], 1)
        self.assertAlmostEqual(result["warning_lead_min_s"], 0.0, places=2)

    def test_warning_lead_ignores_phantom_detections(self):
        """幻影感知（不与任何真值匹配）不产生 critical event。

        跟踪键是真值身份，所以"真值里不存在的那个障碍"不会凭空造出临界事件。
        （幻影导致幽灵刹车是**假阳性**问题，需要单独的正精度门禁，不在本指标范围。）
        """
        evaluator = load_evaluator()
        series = [{
            "x": float(i * 5), "speed": 10.0,
            "entities": [{"id": 1, "type": "car", "x": 500.0, "y": 0.0}],  # 远，永不临界
            "obs_world": [{"id": 1, "x": 500.0, "y": 0.0}],
            "perceived_world": [{"id": 100 * i, "x": 50.0, "y": 0.0}],     # 真值里没有
        } for i in range(10)]
        result = evaluator._compute_perception_metrics(
            series, [float(i) for i in range(10)])
        self.assertEqual(result["critical_event_count"], 0)

    def test_perception_metrics_no_critical_event(self):
        """无临界事件时 critical_event_count=0，不抛异常。"""
        evaluator = load_evaluator()
        series = [{
            "x": 0.0, "speed": 1.0,
            "entities": [{"id": 1, "type": "car", "x": 100.0, "y": 0.0}],
            "obs_world": [{"id": 1, "x": 100.0, "y": 0.0}],
            "perceived_world": [{"id": 100, "x": 100.0, "y": 0.0}],
        }]
        result = evaluator._compute_perception_metrics(series, [0.0])
        self.assertEqual(result["critical_event_count"], 0)
        self.assertEqual(result["warning_lead_avg_s"], 0.0)
        self.assertEqual(result["warning_lead_min_s"], 0.0)
        # TTC = 100/1 = 100s，远大于临界 3s，min_ttc_s 应为 100
        self.assertAlmostEqual(result["min_ttc_s"], 100.0, places=2)

    def test_sample_metrics_uses_road_network_polyline_for_curved_roads(self):
        evaluator = load_evaluator()
        sample = {
            "metrics": {
                "vehicle": {"speed": 3.0, "x": 206.25},
                "scene": {
                    "ego": {"x": 206.25, "y": -54.0, "heading": 0.0, "speed": 3.0},
                    "lane": {"width": 3.5, "count": 2, "center": 0.0},
                    "obstacles": [],
                    "road_network": {
                        "edges": [
                            {
                                "id": 2,
                                "lanes": 2,
                                "lane_width": 3.5,
                                "nodes": [
                                    [208.0, -28.0, 0.0],
                                    [208.0, -80.0, 0.0],
                                ],
                            }
                        ]
                    },
                },
            }
        }

        metrics = evaluator.sample_metrics(sample, road=None)

        self.assertLess(metrics["lane_error"], 0.2)
        self.assertGreater(metrics["road_edge_margin"], 0.7)

    def test_sample_metrics_marks_lane_change_as_maneuver_window(self):
        evaluator = load_evaluator()
        sample = {
            "metrics": {
                "vehicle": {"speed": 10.0, "x": 0.0},
                "scene": {
                    "ego": {"x": 0.0, "y": 0.0, "heading": 0.0},
                    "lane": {"width": 3.5, "count": 2},
                    "obstacles": [],
                },
                "behavior": {"state": "LEFT_CHANGE"},
            }
        }

        metrics = evaluator.sample_metrics(sample, road=None)

        self.assertEqual(metrics["behavior_state"], "LEFT_CHANGE")
        self.assertTrue(metrics["maneuver_active"])


    def test_pipeline_declares_behavior_planner_flowsim_edges(self):
        """Regression: behavior_planner must subscribe to vehicle/state and scene/frame
        (both published by flowsim).  Missing these in config/pipeline.json or in the
        s_inputs metadata causes the evaluator's topology check to emit:
            missing topology edge flowsim --vehicle/state--> behavior_planner
            missing topology edge flowsim --scene/frame--> behavior_planner
        This test catches the config-level half of that regression (CI run 31196721920).
        """
        import json

        evaluator = load_evaluator()
        pipeline_path = ROOT / "config" / "pipeline.json"
        with pipeline_path.open(encoding="utf-8") as f:
            pipeline = json.load(f)

        edges = evaluator.expected_edges_from_pipeline(pipeline)
        edge_set = {(pub, topic, sub) for pub, topic, sub in edges}

        self.assertIn(
            ("flowsim", "vehicle/state", "behavior_planner"),
            edge_set,
            "pipeline.json must declare flowsim publishing vehicle/state "
            "and behavior_planner subscribing to it",
        )
        self.assertIn(
            ("flowsim", "scene/frame", "behavior_planner"),
            edge_set,
            "pipeline.json must declare flowsim publishing scene/frame "
            "and behavior_planner subscribing to it",
        )

    def test_shadow_sidecar_loads_extended_metrics(self):
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as workspace:
            previous = os.environ.get("FLOWENGINE_TEMP_DIR")
            os.environ["FLOWENGINE_TEMP_DIR"] = workspace
            try:
                Path(workspace, "flow_tiny_inference.json").write_text(
                    '{"shadow_delta": -0.5, "shadow_speed_mae": 1.2, '
                    '"shadow_settled_n": 25, '
                    '"shadow_speed_mae_settled": 0.8, '
                    '"shadow_steer_mae": 0.035, '
                    '"shadow_steer_rmse": 0.048, '
                    '"shadow_ade": 0.42, '
                    '"shadow_fde": 0.85}\n',
                    encoding="utf-8",
                )
                metrics = evaluator._load_shadow_metrics()
            finally:
                if previous is None:
                    os.environ.pop("FLOWENGINE_TEMP_DIR", None)
                else:
                    os.environ["FLOWENGINE_TEMP_DIR"] = previous

        self.assertTrue(metrics["gate_ready"])
        self.assertAlmostEqual(metrics["mae"], 0.8)
        self.assertAlmostEqual(metrics["steer_mae"], 0.035)
        self.assertAlmostEqual(metrics["steer_rmse"], 0.048)
        self.assertAlmostEqual(metrics["ade"], 0.42)
        self.assertAlmostEqual(metrics["fde"], 0.85)

    def test_lateral_excursion_monotonic_lane_changes_not_snaking(self):
        """W1: 单向多车道合法连续变道（y 范围 >4.5m 但方向单调）应 WARN 而非 FAIL；
        来回翻转的蛇形仍 FAIL。"""
        evaluator = load_evaluator()

        def make_sample(y: float):
            return {
                "timestamp": 1.0,
                "metrics": {
                    "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                    "vehicle": {"speed": 10.0, "x": 100.0},
                    "scene": {"ego": {"x": 100.0, "y": y, "speed": 10.0}, "obstacles": []},
                },
                "nodes": [],
            }

        # 单调连续变道：-1.75 → 5.25（跨 3 个车道，单向 4 车道合法超车），方向不翻转。
        mono = [make_sample(-1.75 + 0.7 * i) for i in range(11)]
        failures, warnings, _ = evaluator.score(
            mono,
            ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0},
            expected_edges=[],
        )
        self.assertFalse(
            any("lateral excursion too large" in f for f in failures),
            f"monotonic multi-lane change should not fail, got {failures}",
        )
        self.assertTrue(
            any("lateral excursion" in w for w in warnings),
            f"expected lateral excursion WARN, got warnings={warnings}",
        )

        # 蛇形：-1.75 ↔ 5.25 来回翻转（≥3 次方向翻转），应 FAIL。
        snake = [make_sample(-1.75 if i % 2 == 0 else 5.25) for i in range(11)]
        failures, _, _ = evaluator.score(
            snake,
            ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0},
            expected_edges=[],
        )
        self.assertTrue(
            any("lateral excursion too large" in f for f in failures),
            f"snaking across lanes should fail, got failures={failures}",
        )

    def _behavior_samples(self, states: list) -> list:
        """构造带 metrics.behavior 的样本（模拟 monitor 透传的 behavior/state）。"""
        out = []
        for i, state in enumerate(states):
            out.append({
                "timestamp": 1.0 + 0.25 * i,
                "metrics": {
                    "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                    "vehicle": {"speed": 10.0, "x": 100.0 + 10.0 * i},
                    "scene": {"ego": {"x": 100.0 + 10.0 * i, "y": -1.75, "speed": 10.0},
                              "obstacles": []},
                    "behavior": {"state": state, "committed_lane": 2, "obs_count": 0},
                },
                "nodes": [],
            })
        return out

    def test_behavior_silent_for_whole_run_fails(self):
        """B: behavior/state 全程 NA = 决策块被跳过（空障碍物列表被当"没就绪"）。

        2026-09-23 实测：sensor 编排 straight_road 掉头触发被跳过 30s，车冲出
        路面；既有量活性门禁全绿（车仍在动）→ 必须由这条判据抓住。
        """
        evaluator = load_evaluator()
        samples = self._behavior_samples(["NA"] * 8)
        failures, _, _ = evaluator.score(
            samples, ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
        )
        self.assertTrue(
            any("behavior planner never decided" in f for f in failures),
            f"all-NA behavior state must FAIL, got {failures}",
        )

    def test_behavior_silent_half_run_warns_not_fails(self):
        """半数以上样本 NA → WARN（启动慢/上游稀疏不足以阻断），不得 FAIL。"""
        evaluator = load_evaluator()
        samples = self._behavior_samples(["NA"] * 6 + ["CRUISE"] * 4)
        failures, warnings, _ = evaluator.score(
            samples, ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
        )
        self.assertFalse(
            any("behavior planner never decided" in f for f in failures),
            f"partial silence must not FAIL, got {failures}",
        )
        self.assertTrue(
            any("behavior planner silent" in w for w in warnings),
            f"partial silence should WARN, got {warnings}",
        )

    def test_behavior_gate_skipped_without_behavior_segment(self):
        """样本不带 metrics.behavior（单测构造/无 behavior 的 profile）→ 判据静默跳过。"""
        evaluator = load_evaluator()
        samples = [{
            "timestamp": 1.0 + 0.25 * i,
            "metrics": {
                "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                "vehicle": {"speed": 10.0, "x": 100.0 + 10.0 * i},
                "scene": {"ego": {"x": 100.0 + 10.0 * i, "y": -1.75, "speed": 10.0},
                          "obstacles": []},
            },
            "nodes": [],
        } for i in range(8)]
        failures, warnings, _ = evaluator.score(
            samples, ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
        )
        self.assertFalse(
            any("behavior planner" in f for f in failures + warnings),
            f"absent behavior segment must not trip the gate, got {failures} {warnings}",
        )


    def _gap_samples(self, speed: float, rel_x: float, n: int = 8) -> list:
        """构造"前方同车道有车"的样本：min_forward_gap = rel_x − 4.6（无路网时走 rel 分支）。"""
        return [{
            "timestamp": 1.0 + 0.25 * i,
            "metrics": {
                "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                "vehicle": {"speed": speed, "x": 100.0 + speed * 0.25 * i},
                "scene": {
                    "ego": {"x": 100.0 + speed * 0.25 * i, "y": -1.75, "speed": speed},
                    "obstacles": [{"id": 1, "x": rel_x, "y": 0.0, "len": 4.6, "wid": 2.0}],
                },
            },
            "nodes": [],
        } for i in range(n)]

    def test_gap_criterion_uses_per_frame_speed(self):
        """跟车判据必须与**该帧车速**的期望间距比，而不是整段中位速度。

        2026-09-23 实测（lane_change_traffic）：最差帧 gap=4.96m @ ego 1.0 m/s
        （该速度下期望 6.5m，安全），却被 v_med=9.0 的期望间距 18.5m 判 FAIL；
        同一场景另一趟 run 全程没被压到低速（v_med 16.99）就 PASS —— 结论在
        "这一趟有没有低速段"之间摇摆。逐帧判据下三次实测 0 帧违规、28 帧误报消失。
        """
        evaluator = load_evaluator()
        crit = {"min_avg_speed_mps": 0.0}

        # A. 低速逼近（排队/让行语义）：不得 FAIL
        failures, _, _ = evaluator.score(
            self._gap_samples(1.0, 9.56), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertFalse(
            any("min_forward_gap" in f for f in failures),
            f"creeping at 1.0 m/s behind a lead must not FAIL, got {failures}",
        )

        # B. 高速贴近：必须仍然 FAIL（判据不能因为逐帧化就失去牙）
        failures, _, _ = evaluator.score(
            self._gap_samples(20.0, 14.6), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertTrue(
            any("min_forward_gap" in f for f in failures),
            f"10m gap at 20 m/s (desired 35m) must FAIL, got {failures}",
        )

        # C. 静止排队：gap 3.0m @ 0 m/s（不能算追尾风险）
        failures, _, _ = evaluator.score(
            self._gap_samples(0.0, 7.6), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertFalse(
            any("min_forward_gap" in f for f in failures),
            f"stopped 3m behind a stopped car must not FAIL, got {failures}",
        )

        # D. 真追尾（gap <= 0）在任何速度下都必须 FAIL
        failures, _, _ = evaluator.score(
            self._gap_samples(0.0, 3.0), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertTrue(
            any("rear-end collision risk" in f for f in failures),
            f"gap<=0 must FAIL, got {failures}",
        )

    def _duration_samples(self, wall_span: float, sim_span: float, n: int = 12) -> list:
        """构造带**仿真钟**的样本：墙钟跨度 wall_span、仿真跨度 sim_span。"""
        out = []
        for i in range(n):
            frac = i / (n - 1)
            wall = 1000.0 + wall_span * frac
            sim_us = 5_000_000 + sim_span * 1e6 * frac
            out.append({
                "timestamp": wall,
                "metrics": {
                    "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                    "vehicle": {"speed": 12.0, "x": 10.0 + 10.0 * i},
                    "scene": {
                        "t_us": sim_us,
                        "ego": {"x": 10.0 + 10.0 * i, "y": -1.75, "speed": 12.0},
                        "obstacles": [],
                    },
                },
                "nodes": [],
            })
        return out

    def test_max_duration_judged_on_simulation_time(self):
        """max_duration_s 必须按**仿真钟**判，不能按墙钟跨度。

        2026-09-23 实测 curve_road：墙钟 63.3s（含 demo.sh 启动/收尾与机器负载）
        而仿真只有 59.3s（场景声明 60s）→ 被 +1.0s 容差反复误判
        "exceeded max duration"；A/B 证明与算法改动无关，是度量伪影。
        """
        evaluator = load_evaluator()
        crit = {"min_avg_speed_mps": 0.0, "max_duration_s": 60.0}

        # A. 墙钟超、仿真没超 → 不得 FAIL（应为 WARN）
        failures, warnings, _ = evaluator.score(
            self._duration_samples(63.3, 59.3), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertFalse(
            any("exceeded max duration" in f for f in failures),
            f"wall-clock overshoot with healthy sim time must not FAIL, got {failures}",
        )
        self.assertTrue(
            any("wall-clock span" in w for w in warnings),
            f"wall-clock overshoot should stay visible as WARN, got {warnings}",
        )

        # B. 仿真钟真超了 → 必须 FAIL（真挂死不能被放过）
        failures, _, _ = evaluator.score(
            self._duration_samples(95.0, 92.0), ROOT / "does-not-exist.log",
            criteria=crit, expected_edges=[],
        )
        self.assertTrue(
            any("exceeded max duration" in f for f in failures),
            f"simulation overrun must FAIL, got {failures}",
        )

        # C. 没有仿真钟（老 series）→ 回退墙钟，语义不变
        plain = self._duration_samples(70.0, 68.0)
        for s in plain:
            del s["metrics"]["scene"]["t_us"]
        failures, _, _ = evaluator.score(
            plain, ROOT / "does-not-exist.log", criteria=crit, expected_edges=[],
        )
        self.assertTrue(
            any("exceeded max duration" in f for f in failures),
            f"without sim clock the wall-clock check must still apply, got {failures}",
        )


class L3ExpectationGateTest(unittest.TestCase):
    """L3-P1（方向六）ODD / TOR / MRM 判据：请求与执行都要校验，遥测缺失≠通过。"""

    @staticmethod
    def _frames(mrm_active=False):
        """构造一段最小 series：ODD 退出 → TOR_REQUESTED（倒计时递减）→ 末端状态。"""
        base = {"speed": 20.0, "odd_in_odd": True, "odd_violations": (),
                "tor_state": "ACTIVE", "tor_countdown_s": 0.0,
                "mrm_active": False, "mrm_target_speed": 0.0}
        frames = [dict(base)]
        frames.append({**base, "odd_in_odd": False, "odd_violations": ("visibility",)})
        # 稀疏采样（dt=2.5s）递减：带时基证明速率，R16 聚合界下合法
        for k, cd in enumerate((10.0, 7.5, 5.0, 2.5)):
            frames.append({**base, "odd_in_odd": False, "odd_violations": ("visibility",),
                           "tor_state": "TOR_REQUESTED", "tor_countdown_s": cd,
                           "t_demo": 2.5 * (k + 1)})
        return frames, base

    def test_missing_telemetry_is_inconclusive_not_pass(self):
        """场景声明了 l3_expect 但 monitor 没透传 metrics.odd/tor → 必须 FAIL。

        这是"门禁抓不住已知故障 = PASS 不可信"的直接体现：静默 PASS 会让
        odd_monitor/tor_manager 掉线在 CI 里完全隐形。
        """
        evaluator = load_evaluator()
        series = [{"speed": 10.0, "odd_in_odd": None, "tor_state": ""} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(series, {"odd_exit": True, "tor_requested": True})
        self.assertTrue(any("INCONCLUSIVE" in f for f in out["failures"]),
                        f"absent telemetry must be INCONCLUSIVE, got {out['failures']}")

    def test_full_chain_passes(self):
        evaluator = load_evaluator()
        frames, base = self._frames()
        # 接管分支：TOR_REQUESTED → DRIVER_TAKEOVER，不进 MRM
        frames += [{**base, "odd_in_odd": False, "odd_violations": ("visibility",),
                    "tor_state": "DRIVER_TAKEOVER"} for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"odd_exit": True, "tor_requested": True, "driver_takeover": True})
        self.assertEqual(out["failures"], [], f"full takeover chain must pass: {out['failures']}")

    def test_odd_exit_without_reason_fails(self):
        """in_odd=false 但 violations 空 = 分类器无理由判出域（强制标记嫌疑）。"""
        evaluator = load_evaluator()
        frames, base = self._frames()
        # 所有出域帧都必须无理由，否则并集里仍有别的理由，判据（正确地）不触发
        frames = [{**f, "odd_violations": ()} for f in frames]
        out = evaluator._evaluate_l3_expectations(frames, {"odd_exit": True})
        self.assertTrue(any("violations[] was empty" in f for f in out["failures"]),
                        f"reasonless ODD exit must FAIL, got {out['failures']}")

    def test_countdown_must_not_increase(self):
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames[2] = {**frames[2], "tor_countdown_s": 9.0}
        frames[3] = {**frames[3], "tor_countdown_s": 9.5}  # 倒计时回涨 = 时序 bug
        out = evaluator._evaluate_l3_expectations(frames, {"tor_requested": True})
        self.assertTrue(any("countdown increased" in f for f in out["failures"]),
                        f"non-monotonic countdown must FAIL, got {out['failures']}")

    def test_mrm_request_without_execution_fails(self):
        """tor 发了 mrm.active 但 control 没降速 → 必须 FAIL（跨模块断链）。

        这正是本次实测抓到的真实缺陷：tor_manager 用 "speed" 读 flowsim 的 "spd"
        （字段名不匹配）→ |speed| 恒 0 → MRM 在 20 m/s 时判"已停稳"提前完成。
        只断言 tor.state==MRM 会漏掉它，故必须有"执行后速度必须收敛"这一断言。
        """
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames += [{**base, "odd_in_odd": False, "tor_state": "MRM", "mrm_active": True,
                    "speed": 20.0} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True, "mrm_stop": True})
        self.assertTrue(any("never slowed below 1 m/s" in f for f in out["failures"]),
                        f"unhonoured MRM must FAIL, got {out['failures']}")

    def test_mrm_stop_passes_when_actually_stopped(self):
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames += [{**base, "odd_in_odd": False, "tor_state": "MRM", "mrm_active": True,
                    "speed": s} for s in (8.0, 3.0, 0.8, 0.0, 0.0)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True, "mrm_stop": True})
        self.assertEqual(out["failures"], [], f"honoured MRM must pass: {out['failures']}")

    @staticmethod
    def _r157_frames():
        """⑫ r157 降级链 series：健康巡航 → 注入丢弃 → loc 不可信 → L2 → MRM 停稳。"""
        base = {"speed": 14.0, "odd_in_odd": True, "odd_violations": (),
                "tor_state": "ACTIVE", "tor_countdown_s": 0.0,
                "mrm_active": False, "mrm_target_speed": 0.0,
                "degrade_level": 0, "degrade_reason_name": "none",
                "loc_trustworthy": True, "loc_critical": False,
                "loc_reasons": ("ok",),
                "fault_inject_enabled": True, "fault_inject_dropped": 0,
                "fault_inject_topics": ("sensor/lidar",)}
        frames = [dict(base), dict(base)]
        # 注入开始丢弃，定位尚未转不可信（龄期阈值内）
        frames.append({**base, "fault_inject_dropped": 20})
        # loc 转不可信 + ODD 退出 + TOR
        bad = {**base, "odd_in_odd": False,
               "odd_violations": ("loc_untrustworthy", "degraded"),
               "tor_state": "TOR_REQUESTED", "tor_countdown_s": 9.0,
               "loc_trustworthy": False, "loc_critical": True,
               "loc_reasons": ("lidar_stale",), "fault_inject_dropped": 60}
        frames.append(dict(bad))
        # degrade L2 同帧原因命中
        frames.append({**bad, "degrade_level": 2,
                       "degrade_reason_name": "localization_lost",
                       "fault_inject_dropped": 120})
        # MRM 执行并停稳，末帧定位仍不可信
        for spd in (6.0, 2.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0):
            frames.append({**bad, "degrade_level": 2,
                           "degrade_reason_name": "localization_lost",
                           "tor_state": "MRM", "tor_countdown_s": 0.0,
                           "mrm_active": True,
                           "speed": spd, "fault_inject_dropped": 200})
        return frames

    _R157_EXPECT = {
        "odd_exit": True, "odd_violation": "loc_untrustworthy",
        "tor_requested": True, "mrm_stop": True,
        "degrade_level_min": 2, "degrade_reason": "localization_lost",
        "loc_untrustworthy": True, "loc_reason": "lidar_stale",
        "loc_untrustworthy_final": True,
        "inject_topic": "sensor/lidar", "inject_dropped_min": 100,
        "inject_causal": True, "final_speed_max_mps": 1.0,
    }

    def test_r157_degrade_chain_passes(self):
        evaluator = load_evaluator()
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"r157 degrade chain must pass: {out['failures']}")

    def test_r157_ineffective_injection_fails(self):
        """注入没生效（dropped 恒 0）时即使降级链齐全也不许 PASS。"""
        evaluator = load_evaluator()
        frames = [{**f, "fault_inject_dropped": 0}
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("fault injection" in f for f in out["failures"]),
                        f"ineffective injection must FAIL, got {out['failures']}")

    def test_r157_no_degrade_fails(self):
        """定位不可信但 degrade 没升 L2（旧行为：静默继续行驶）必须 FAIL。"""
        evaluator = load_evaluator()
        frames = [{**f, "degrade_level": 0, "degrade_reason_name": "none"}
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("degrade" in f for f in out["failures"]),
                        f"missing L2 degrade must FAIL, got {out['failures']}")

    def test_r157_wrong_loc_reason_fails(self):
        """loc 不可信但原因不是 lidar_stale（与注入无关）必须 FAIL。"""
        evaluator = load_evaluator()
        frames = [{**f, "loc_reasons": ("covariance_grown",)}
                  if f["loc_trustworthy"] is False else f
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("lidar_stale" in f for f in out["failures"]),
                        f"wrong loc reason must FAIL, got {out['failures']}")

    def test_r157_pre_degraded_causality_fails(self):
        """开局定位就不可信、注入后才丢弃：因果不成立，必须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[0] = {**frames[0], "loc_trustworthy": False,
                     "loc_reasons": ("lidar_stale",)}
        frames[1] = {**frames[1], "loc_trustworthy": False,
                     "loc_reasons": ("lidar_stale",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("causality" in f for f in out["failures"]),
                        f"pre-degraded causality must FAIL, got {out['failures']}")

    def test_r157_transient_loc_flicker_before_injection_ok(self):
        """加速期 speed_mismatch 单帧 loc 闪烁不是注入失效形态，不误杀因果。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[1] = {**frames[1], "loc_trustworthy": False,
                     "loc_critical": True,
                     "loc_reasons": ("speed_mismatch",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"transient flicker must not fail causality: "
                         f"{out['failures']}")

    def test_r157_final_creep_fails(self):
        """MRM 停过但末帧又窜起来：末速停稳断言必须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[-1] = {**frames[-1], "speed": 5.0}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("final speed" in f for f in out["failures"]),
                        f"final creep must FAIL, got {out['failures']}")

    def test_l3_expect_unknown_key_and_bad_type_fail(self):
        """判据键拼错/类型错静默忽略 = 判据不存在却 PASS，必须 FAIL。"""
        evaluator = load_evaluator()
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), {"degrade_level_minn": 2})
        self.assertTrue(any("unknown key" in f for f in out["failures"]),
                        f"unknown key must FAIL, got {out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), {"degrade_level_min": "2"})
        self.assertTrue(any("must be int" in f for f in out["failures"]),
                        f"bad type must FAIL, got {out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), {"inject_dropped_min": 0})
        self.assertTrue(any(">= 1" in f for f in out["failures"]),
                        f"vacuous threshold must FAIL, got {out['failures']}")

    def test_r157_missing_degrade_telemetry_inconclusive(self):
        evaluator = load_evaluator()
        frames = [{k: v for k, v in f.items()
                   if k not in ("degrade_level", "degrade_reason_name")}
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, {"degrade_level_min": 2})
        self.assertTrue(any("INCONCLUSIVE" in f for f in out["failures"]),
                        f"absent degrade telemetry must be INCONCLUSIVE, "
                        f"got {out['failures']}")

    def test_no_expectation_is_noop(self):
        """未声明 l3_expect 的场景（默认路径）不得产生任何判据 —— 零影响。"""
        evaluator = load_evaluator()
        out = evaluator._evaluate_l3_expectations([{"speed": 1.0}], {})
        self.assertEqual(out["failures"], [])
        self.assertEqual(out["warnings"], [])

    # ── ⑫ R10：因果锚整链 / 末帧新鲜度 / 声明形状入口 ──
    # R9 两席 8.9/8.9 差项：链环节在注入前发生、健康帧只在注入后、
    # 末帧遥测死亡、声明写成字符串被入口过滤，旧判据全 PASS。

    def test_r10_chain_before_injection_fails(self):
        """整条链在注入前发生、注入后只拼 loc 转假：因果不成立。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        bad = frames[3]
        pre = [{**bad, "loc_trustworthy": True, "loc_reasons": ("ok",),
                "degrade_level": 2, "degrade_reason_name": "localization_lost",
                "fault_inject_dropped": 0, "speed": 0.0},
               {**bad, "loc_trustworthy": True, "loc_reasons": ("ok",),
                "degrade_level": 2, "degrade_reason_name": "localization_lost",
                "tor_state": "MRM", "mrm_active": True,
                "fault_inject_dropped": 0, "speed": 0.0},
               dict(frames[0])]
        tail = [{**frames[0], "fault_inject_dropped": 150,
                 "loc_trustworthy": False, "loc_reasons": ("lidar_stale",),
                 "speed": 0.0} for _ in range(6)]
        out = evaluator._evaluate_l3_expectations(
            pre + tail, dict(self._R157_EXPECT))
        self.assertTrue(any("causality" in f for f in out["failures"]),
                        f"pre-injection chain must FAIL: {out['failures']}")

    def test_r10_healthy_only_after_drop_fails(self):
        """注入前 loc 不可信+已降级、健康帧注入后才出现：因果不成立。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in (0, 1):
            frames[i] = {**frames[i], "loc_trustworthy": False,
                         "loc_reasons": ("speed_mismatch",),
                         "degrade_level": 2}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("causality" in f for f in out["failures"]),
                        f"healthy-after-drop must FAIL: {out['failures']}")

    def test_r10_pre_drop_degrade_other_fault_fails(self):
        """健康帧后、注入前已因其它故障 L2：降级归因不成立。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[1] = {**frames[1], "degrade_level": 2,
                     "degrade_reason_name": "other_fault"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("already degraded" in f for f in out["failures"]),
                        f"pre-drop degrade must FAIL: {out['failures']}")

    def test_r10_odd_flicker_before_injection_ok_sustained_fails(self):
        """loc 闪烁连带 odd 假退出（真链路实锤）不误杀；持续退出在
        注入前发生则因果不成立。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[1] = {**frames[1], "odd_in_odd": False,
                     "odd_violations": ("loc_untrustworthy",),
                     "loc_trustworthy": False, "loc_critical": True,
                     "loc_reasons": ("speed_mismatch",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"odd flicker must not fail: {out['failures']}")
        # ⑫ R11 口径：注入前持续退出未在注入前回域健康才归因
        # 不成立；已回域恢复的见 R11 对照用例。
        frames = self._r157_frames()
        sustained = [{**frames[0], "odd_in_odd": False,
                      "odd_violations": ("loc_untrustworthy",)}
                     for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            sustained + frames[2:], dict(self._R157_EXPECT))
        self.assertTrue(any("sustained out-of-ODD segment" in f
                            and "causality" in f
                            for f in out["failures"]),
                        f"sustained pre odd exit must FAIL: {out['failures']}")

    def test_r10_final_loc_telemetry_death_fails(self):
        """末帧 loc 遥测死亡不许拿陈旧 false 冒充末帧仍不可信。"""
        evaluator = load_evaluator()
        for tail_none in (1, 4):
            frames = self._r157_frames()
            for i in range(1, tail_none + 1):
                frames[-i] = {**frames[-i], "loc_trustworthy": None}
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(any("final frame" in f for f in out["failures"]),
                            f"tail_none={tail_none} must FAIL: {out['failures']}")

    def test_r10_final_speed_telemetry_death_fails(self):
        """末 5 帧速度缺失/NaN/非数值：停稳无据，INCONCLUSIVE。"""
        evaluator = load_evaluator()
        for val in (float("nan"), None, float("inf"), "0"):
            frames = self._r157_frames()
            for i in range(1, 6):
                frames[-i] = {**frames[-i], "speed": val}
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(any("final_speed" in f for f in out["failures"]),
                            f"speed={val!r} must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in range(1, 6):
            frames[-i] = {k: v for k, v in frames[-i].items() if k != "speed"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("final_speed" in f for f in out["failures"]),
                        f"missing speed must FAIL: {out['failures']}")

    def test_r10_telemetry_domain_invalid_fails(self):
        """degrade 等级 99/2.9、dropped 负值/小数：垃圾遥测显形。"""
        evaluator = load_evaluator()
        for val in (99, 2.9, -1):
            frames = [{**f, "degrade_level": val} if f["degrade_level"] == 2
                      else f for f in self._r157_frames()]
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(any("level telemetry invalid" in f
                                for f in out["failures"]),
                            f"level={val} must FAIL: {out['failures']}")
        frames = self._r157_frames()
        frames[-1] = {**frames[-1], "fault_inject_dropped": -5}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("dropped telemetry invalid" in f
                            for f in out["failures"]),
                        f"negative dropped must FAIL: {out['failures']}")

    def test_r10_multi_topic_dropped_attribution_fails(self):
        """dropped 全局计数 + 多规则：不能归因到声明 topic。"""
        evaluator = load_evaluator()
        frames = [{**f, "fault_inject_topics": ("sensor/lidar", "sensor/gps")}
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("global counter" in f for f in out["failures"]),
                        f"multi-topic must FAIL: {out['failures']}")

    def test_r10_vacuous_declaration_fails(self):
        evaluator = load_evaluator()
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(),
            {**self._R157_EXPECT, "final_speed_max_mps": 1e308})
        self.assertTrue(any("final_speed_max_mps" in f for f in out["failures"]),
                        f"vacuous final speed must FAIL: {out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), {"odd_exit": False, "tor_requested": False})
        self.assertTrue(any("asserts nothing" in f for f in out["failures"]),
                        f"all-false must FAIL: {out['failures']}")
        for bad in ("mrm_stop", [], None, 0, False):
            out = evaluator._evaluate_l3_expectations(
                self._r157_frames(), bad)
            self.assertTrue(any("must be an object" in f
                                for f in out["failures"]),
                            f"l3_expect={bad!r} must FAIL: {out['failures']}")

    def test_r10_declaration_shape_entry_via_score(self):
        """score() 入口：l3_expect/pass_criteria 非 dict 不静默禁用。"""
        evaluator = load_evaluator()
        sample = {"timestamp": 1.0, "nodes": [], "metrics": {
            "vehicle": {"speed": 0.0, "x": 0.0},
            "scene": {"ego": {"x": 0.0, "y": 0.0, "speed": 0.0},
                      "obstacles": []}}}
        for criteria, needle in (
                ({"l3_expect": "mrm_stop"}, "L3 expect must be an object"),
                ({"l3_expect": ["mrm_stop"]}, "L3 expect must be an object"),
                ({"l3_expect": None}, "L3 expect must be an object"),
                ("mrm_stop", "pass_criteria must be an object"),
                (["l3_expect"], "pass_criteria must be an object")):
            failures, _, _ = evaluator.score(
                [sample, sample], ROOT / "does-not-exist.log",
                criteria=criteria, expected_edges=[])
            self.assertTrue(any(needle in f for f in failures),
                            f"criteria={criteria!r} must FAIL {needle!r}: "
                            f"{failures}")

    def test_r10_sample_metrics_domain_extraction(self):
        """提取面：等级/dropped 域外无效显形，速度无效 speed_valid=False。"""
        evaluator = load_evaluator()
        m = evaluator.sample_metrics({"metrics": {
            "degrade": {"level": 99},
            "fault_inject": {"enabled": True, "dropped": -3},
            "vehicle": {}, "scene": {"ego": {}}}})
        self.assertIsNone(m["degrade_level"])
        self.assertTrue(m["degrade_level_invalid"])
        self.assertIsNone(m["fault_inject_dropped"])
        self.assertTrue(m["fault_inject_dropped_invalid"])
        self.assertFalse(m["speed_valid"])
        m = evaluator.sample_metrics({"metrics": {
            "degrade": {"level": 2.9},
            "fault_inject": {"enabled": True, "dropped": 100.9},
            "vehicle": {"speed": float("nan")}, "scene": {"ego": {}}}})
        self.assertIsNone(m["degrade_level"])
        self.assertIsNone(m["fault_inject_dropped"])
        self.assertFalse(m["speed_valid"])
        m = evaluator.sample_metrics({"metrics": {
            "degrade": {"level": 2},
            "fault_inject": {"enabled": True, "dropped": 200},
            "vehicle": {"speed": 0.0}, "scene": {"ego": {}}}})
        self.assertEqual(m["degrade_level"], 2)
        self.assertEqual(m["fault_inject_dropped"], 200)
        self.assertTrue(m["speed_valid"])

    # ── ⑫ R11：环节间序 / ODD 锚同定义 / enabled 时序 / mrm 末段 ──
    # R10 两席 8.9/8.9 差项：TOR/MRM 在 loc/degrade 前执行、ODD
    # 两帧预退出拼凑、健康证据陈旧/遥测空洞、enabled 晚翻、
    # mrm_stop 只证曾经慢过一帧，旧判据全 PASS。

    def test_r11_chain_link_order_fails(self):
        """TOR/MRM 在 loc 转假与 degrade 命中之前执行：拼凑链。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[2] = {**frames[2], "tor_state": "TOR_REQUESTED",
                     "tor_countdown_s": 9.0}
        frames.insert(3, {**frames[0], "fault_inject_dropped": 40,
                          "tor_state": "MRM", "mrm_active": True,
                          "speed": 6.0})
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("chain order" in f for f in out["failures"]),
                        f"out-of-order chain must FAIL: {out['failures']}")
        # 对照：真链路 TOR 先于 degrade L2 命中（TOR 由 loc/ODD
        # 触发、L2 去抖在后）是合法序，不得误杀。
        out = evaluator._evaluate_l3_expectations(
            self._r157_frames(), dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"legal TOR-before-L2 order must pass: "
                         f"{out['failures']}")

    def test_r11_odd_assertion_anchor_same_definition(self):
        """注入前两帧退出 + 注入后从未退出：断言与锚同定义须 FAIL；
        注入前持续退出 violation 后换入同样 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(3, len(frames)):
            frames[i] = {**frames[i], "odd_in_odd": True,
                         "odd_violations": ()}
        pre = [{**frames[0], "odd_in_odd": False,
                "odd_violations": ("loc_untrustworthy",)}
               for _ in range(2)]
        frames = [dict(frames[0])] + pre + [dict(frames[0])] + frames[2:]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("sustained" in f for f in out["failures"]),
                        f"pre odd flicker splice must FAIL: {out['failures']}")
        frames = self._r157_frames()
        pre = [{**frames[0], "odd_in_odd": False,
                "odd_violations": ("weather",)} for _ in range(4)]
        frames = [dict(frames[0]), dict(frames[0])] + pre + frames[2:]
        frames[7] = {**frames[7], "odd_violations": ("weather",)}
        frames[8] = {**frames[8], "odd_violations": ("weather",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("sustained out-of-ODD segment" in f
                            for f in out["failures"]),
                        f"pre sustained odd exit must FAIL: {out['failures']}")
        # 对照：注入前持续退出但已回域健康、注入后持续退出，合法。
        frames = self._r157_frames()
        pre = [{**frames[0], "odd_in_odd": False,
                "odd_violations": ("weather",)} for _ in range(3)]
        frames = pre + [dict(frames[0]), dict(frames[0])] + frames[2:]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"recovered pre odd exit must pass: {out['failures']}")

    def test_r11_health_freshness_and_hole_fail(self):
        """健康帧后遥测空洞/健康证据陈旧：注入时刻健康无据。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        hole = {**frames[0], "loc_trustworthy": None,
                "degrade_level": None, "odd_in_odd": None}
        frames = [dict(frames[0])] + [dict(hole) for _ in range(5)] \
            + frames[2:]
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("telemetry hole" in f for f in out["failures"]),
                        f"health hole must FAIL: {out['failures']}")
        frames = self._r157_frames()
        flick = [{**frames[0], "loc_trustworthy": False,
                  "loc_reasons": ("speed_mismatch",)} for _ in range(4)]
        frames = [dict(frames[0])] + flick + frames[2:]
        frames[5] = {**frames[5], "loc_trustworthy": False,
                     "loc_reasons": ("lidar_stale",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("stale" in f for f in out["failures"]),
                        f"stale health must FAIL: {out['failures']}")

    def test_r11_enabled_topic_timing_fails(self):
        """enabled 全程 false / drop 后才翻 true / topic 晚就位：
        dropped 来源证据与时序没绑进归因，须 FAIL。"""
        evaluator = load_evaluator()
        frames = [{**f, "fault_inject_enabled": False,
                   "fault_inject_topics": ()}
                  for f in self._r157_frames()]
        out = evaluator._evaluate_l3_expectations(
            frames, {"inject_causal": True, "loc_reason": "lidar_stale"})
        self.assertTrue(any("enabled" in f for f in out["failures"]),
                        f"causal without enabled must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in range(3):
            frames[i] = {**frames[i], "fault_inject_enabled": False}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("enabled" in f for f in out["failures"]),
                        f"late enabled must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in range(3):
            frames[i] = {**frames[i], "fault_inject_topics": ()}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("not in place" in f for f in out["failures"]),
                        f"late topic rule must FAIL: {out['failures']}")

    def test_r11_mrm_stop_end_evidence_fails(self):
        """mrm_stop 只证曾经慢过一帧不够：停稳后遥测死亡/重新
        加速须 FAIL（存量 timeout_mrm 组合停稳只靠 mrm_stop）。"""
        evaluator = load_evaluator()
        expect = {"tor_timeout_mrm": True, "mrm_stop": True}
        frames = self._r157_frames()
        for i in range(8, len(frames)):
            frames[i] = {**frames[i], "speed": None}
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("l3_mrm_stop" in f for f in out["failures"]),
                        f"speed death after stop must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in range(8, len(frames)):
            frames[i] = {**frames[i], "speed": 9.0}
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("re-accelerated" in f for f in out["failures"]),
                        f"re-acceleration must FAIL: {out['failures']}")


    # ── ⑫ R12：终态序/互斥/回退、归因持续、健康完整性 ──
    # R11 架构席 8.9 差项：终态环节无序不互斥、非因果整链逆序、
    # 归因证据只绑 first_drop 一帧、健康定义不含 TOR/MRM、
    # 终态全回退，旧判据全 PASS。

    def test_r12_terminal_order_mutex_rollback_fail(self):
        """mrm.active 先于 MRM 状态停稳数帧、接管后进 MRM、
        MRM 后回退 TOR：终态状态机无序/不互斥拼凑须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(5, 10):
            frames[i] = {**frames[i], "tor_state": "TOR_REQUESTED"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("mrm.active first observed" in f
                            for f in out["failures"]),
                        f"active before MRM state must FAIL: "
                        f"{out['failures']}")
        # 对照：active 早 1 帧是两路遥测采样偏差，容忍。
        frames = self._r157_frames()
        frames[5] = {**frames[5], "tor_state": "TOR_REQUESTED",
                     "tor_countdown_s": 8.75}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"1-frame sampling skew must pass: "
                         f"{out['failures']}")
        frames = self._r157_frames()
        for i in range(5, len(frames)):
            frames[i] = {**frames[i], "tor_state": "DRIVER_TAKEOVER"}
        out = evaluator._evaluate_l3_expectations(
            frames, {"odd_exit": True, "tor_requested": True,
                     "driver_takeover": True})
        self.assertTrue(any("mutually exclusive" in f
                            for f in out["failures"]),
                        f"takeover then MRM active must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames[-1] = {**frames[-1], "tor_state": "TOR_REQUESTED"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("rolled back" in f for f in out["failures"]),
                        f"MRM rollback to TOR must FAIL: "
                        f"{out['failures']}")

    def test_r12_noncausal_chain_order_fails(self):
        """非因果存量组合整链逆序（MRM 在最前、ODD/TOR 在
        最后）是 ever-observed 拼凑，须 FAIL。"""
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "MRM",
                    "mrm_active": True, "speed": s}
                   for s in (8.0, 3.0, 0.8, 0.0, 0.0, 0.0)]
        expect = {"odd_exit": True, "tor_requested": True,
                  "tor_timeout_mrm": True, "mrm_stop": True}
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertEqual(out["failures"], [],
                         f"legal timeout chain must pass: "
                         f"{out['failures']}")
        rev = list(reversed(frames))
        for i in range(len(rev) - 3, len(rev)):
            rev[i] = {**rev[i], "speed": 0.0}
        out = evaluator._evaluate_l3_expectations(rev, expect)
        self.assertTrue(any("chain order" in f for f in out["failures"]),
                        f"reversed timeout chain must FAIL: "
                        f"{out['failures']}")

    def test_r12_attribution_growth_and_volume_timing_fail(self):
        """enabled 关闭后 dropped 继续涨、dropped_min 停稳后
        才凑满：归因证据只绑首帧挡不住，须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(3, len(frames)):
            frames[i] = {**frames[i], "fault_inject_enabled": False,
                         "fault_inject_topics": ()}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("dropped grew" in f
                            for f in out["failures"]),
                        f"growth after disable must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        for i, v in enumerate(
                (0, 0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 95, 500)):
            frames[i] = {**frames[i], "fault_inject_dropped": v}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("inject_dropped_min" in f
                            for f in out["failures"]),
                        f"late volume must FAIL: {out['failures']}")
        # 对照：凑满后关闭注入、计数不再涨，合法。
        frames = self._r157_frames()
        for i in range(6, len(frames)):
            frames[i] = {**frames[i], "fault_inject_enabled": False,
                         "fault_inject_topics": ()}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"timed injection close must pass: "
                         f"{out['failures']}")

    def test_r12_pre_drop_tor_health_fails(self):
        """注入前已 TOR（未声明 tor 键）不算健康，须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames[1] = {**frames[1], "tor_state": "TOR_REQUESTED",
                     "tor_countdown_s": 9.0}
        expect = dict(self._R157_EXPECT)
        del expect["tor_requested"]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("already present" in f
                            for f in out["failures"]),
                        f"pre-drop TOR must FAIL: {out['failures']}")

    def test_r12_terminal_rollback_loc_false_fails(self):
        """终态全回退（degrade L0/ODD 回域/TOR 回 ACTIVE）而
        loc 末帧仍不可信：终局拼凑须 FAIL；故障真清后回退
        合法对照保留。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(10, len(frames)):
            frames[i] = {**frames[i], "degrade_level": 0,
                         "degrade_reason_name": "none",
                         "odd_in_odd": True, "odd_violations": (),
                         "tor_state": "ACTIVE", "mrm_active": False,
                         "speed": 0.0}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("terminal state" in f
                            for f in out["failures"]),
                        f"terminal rollback must FAIL: "
                        f"{out['failures']}")

    # ── ⑫ R13：终态存在性配对 / tor 值域 / 终态新鲜度 ──
    # R12 两席 8.9/8.9 差项：mrm_stop 无 MRM 状态、timeout 无
    # active、接管/MRM 回退 ACTIVE、终态遥测末段死亡、tor
    # 垃圾状态/countdown/active 值域，旧判据全 PASS。

    def test_r13_terminal_existence_pairing_fails(self):
        """声明 MRM 终局须状态与执行双双存在，缺一半须 FAIL；
        MRM→OFF 完成终局对照保留。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(5, len(frames)):
            frames[i] = {**frames[i], "tor_state": "TOR_REQUESTED",
                         "tor_countdown_s": 9.0}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("both the MRM state" in f
                            for f in out["failures"]),
                        f"mrm_stop without MRM state must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        for i in range(len(frames)):
            frames[i] = {**frames[i], "mrm_active": False}
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True})
        self.assertTrue(any("both the MRM state" in f
                            for f in out["failures"]),
                        f"timeout MRM without active must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        for i in range(12, len(frames)):
            frames[i] = {**frames[i], "tor_state": "OFF",
                         "mrm_active": False}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"MRM-complete to OFF must pass: "
                         f"{out['failures']}")

    def test_r13_terminal_rollback_and_persistence_fail(self):
        """MRM→ACTIVE、接管→ACTIVE/OFF、MRM 状态下 active
        熄火：终态回退/不保持须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(10, len(frames)):
            frames[i] = {**frames[i], "tor_state": "ACTIVE",
                         "mrm_active": False}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("rolled back" in f
                            for f in out["failures"]),
                        f"MRM rollback to ACTIVE must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        for i in range(10, len(frames)):
            frames[i] = {**frames[i], "mrm_active": False}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("without execution" in f
                            for f in out["failures"]),
                        f"active dying under MRM must FAIL: "
                        f"{out['failures']}")
        for tail_state in ("ACTIVE", "OFF"):
            frames, base = self._frames()
            frames += [{**base, "odd_in_odd": False,
                        "odd_violations": ("visibility",),
                        "tor_state": "DRIVER_TAKEOVER"}
                       for _ in range(3)]
            frames[-1] = {**frames[-1], "tor_state": tail_state}
            out = evaluator._evaluate_l3_expectations(
                frames, {"odd_exit": True, "tor_requested": True,
                         "driver_takeover": True})
            self.assertTrue(any("left DRIVER_TAKEOVER" in f
                                for f in out["failures"]),
                            f"takeover->{tail_state} must FAIL: "
                            f"{out['failures']}")

    def test_r13_tor_domain_fails(self):
        """tor 垃圾状态/countdown NaN·负值·非 TOR 非零/active
        非 bool/target_speed NaN：值域外遥测须 FAIL，提取面
        invalid 标记同口径。"""
        evaluator = load_evaluator()
        for mutate, needle in (
                (lambda f: f.__setitem__(
                    1, {**f[1], "tor_state": "FOO"}), "tor_state"),
                (lambda f: f.__setitem__(
                    3, {**f[3], "tor_countdown_s": float("nan")}),
                 "countdown_s"),
                (lambda f: f.__setitem__(
                    3, {**f[3], "tor_countdown_s": -5.0}),
                 "countdown_s"),
                (lambda f: f.__setitem__(
                    -1, {**f[-1], "tor_countdown_s": 9.0}),
                 "countdown_s"),
                (lambda f: f.__setitem__(
                    -1, {**f[-1], "mrm_active": "yes"}), "mrm.active"),
                (lambda f: f.__setitem__(
                    -1, {**f[-1],
                         "mrm_target_speed": float("nan")}),
                 "target_speed")):
            frames = self._r157_frames()
            mutate(frames)
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(any(needle in f for f in out["failures"]),
                            f"tor domain {needle} must FAIL: "
                            f"{out['failures']}")
        sample = evaluator.sample_metrics({"metrics": {"tor": {
            "state": 123, "countdown_s": "9",
            "mrm": {"active": "true", "target_speed": "0"}}}})
        self.assertEqual(sample["tor_state"], "")
        self.assertTrue(sample["tor_state_invalid"])
        self.assertTrue(sample["tor_countdown_invalid"])
        self.assertTrue(sample["mrm_active_invalid"])
        self.assertTrue(sample["mrm_target_speed_invalid"])

    def test_r13_terminal_freshness_fails(self):
        """终态遥测末段死亡（tor 空/degrade·odd 末帧 None）：
        历史帧拼终局须 INCONCLUSIVE FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(10, len(frames)):
            frames[i] = {**frames[i], "tor_state": "",
                         "mrm_active": None}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("l3_terminal_freshness" in f
                            for f in out["failures"]),
                        f"tor death at tail must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames[-1] = {**frames[-1], "degrade_level": None,
                      "odd_in_odd": None}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("l3_terminal_freshness" in f
                            for f in out["failures"]),
                        f"degrade/odd death at final must FAIL: "
                        f"{out['failures']}")

    # ── ⑫ R14：终段连续性 / 转移边全集 / 末帧内容 / 守卫 ──
    # R13 两席 8.9/8.9 差项：终段中途空洞/回退后末帧恢复、
    # 表外转移边与首帧凭空终态、末帧内容换名、边守卫
    # （超时/接管/回域/完成）与提取强转，旧判据全 PASS。

    def test_r14_terminal_continuity_fails(self):
        """终段遥测空洞、degrade/odd/loc 中途回退后恢复：
        ever-observed + 末帧拼终局须 FAIL。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in (8, 9, 10):
            frames[i] = {**frames[i], "tor_state": "",
                         "mrm_active": None, "degrade_level": None,
                         "odd_in_odd": None, "loc_trustworthy": None,
                         "fault_inject_dropped": None,
                         "fault_inject_enabled": None}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("continuity" in f
                            for f in out["failures"]),
                        f"terminal hole must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in (8, 9):
            frames[i] = {**frames[i], "degrade_level": 0,
                         "degrade_reason_name": "none",
                         "odd_in_odd": True, "odd_violations": (),
                         "loc_trustworthy": True,
                         "loc_critical": False,
                         "loc_reasons": ("ok",)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("terminal continuity" in f
                            for f in out["failures"]),
                        f"terminal rollback must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames[9] = {**frames[9], "degrade_level": 1}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("terminal continuity" in f
                            for f in out["failures"]),
                        f"degrade dip must FAIL: {out['failures']}")

    def test_r14_transition_edge_full_set_fails(self):
        """表外边与首帧凭空终态须 FAIL；生产者合法边
        （含 TOR 回域后第二轮）对照保留。"""
        evaluator = load_evaluator()
        _, base = self._frames()

        def chain(states, cds=None):
            return [{**base,
                     "odd_in_odd": s in ("OFF", "ACTIVE"),
                     "odd_violations": ()
                     if s in ("OFF", "ACTIVE") else ("visibility",),
                     "tor_state": s, "mrm_active": s == "MRM",
                     "tor_countdown_s": (
                         cds[i] if cds else
                         9.0 if s == "TOR_REQUESTED" else 0.0),
                     "speed": 0.0}
                    for i, s in enumerate(states)]

        timeout = {"odd_exit": True, "tor_requested": True,
                   "tor_timeout_mrm": True, "mrm_stop": True}
        takeover = {"odd_exit": True, "tor_requested": True,
                    "driver_takeover": True}
        for states, expect, cds in (
                (["OFF", "TOR_REQUESTED", "MRM", "MRM", "MRM",
                  "MRM"], timeout, [0, 2, 0, 0, 0, 0]),
                (["OFF", "MRM", "MRM", "MRM", "MRM"], timeout, None),
                (["ACTIVE", "DRIVER_TAKEOVER", "DRIVER_TAKEOVER"],
                 takeover, None),
                (["ACTIVE", "TOR_REQUESTED", "OFF"],
                 {"odd_exit": True, "tor_requested": True},
                 [0, 9, 0]),
                (["ACTIVE", "OFF", "ACTIVE", "TOR_REQUESTED",
                  "DRIVER_TAKEOVER"], takeover, [0, 0, 0, 9, 0]),
                (["TOR_REQUESTED", "DRIVER_TAKEOVER"], takeover,
                 [9, 0]),
                (["MRM", "MRM", "MRM", "MRM"], timeout, None)):
            out = evaluator._evaluate_l3_expectations(
                chain(states, cds), expect)
            self.assertTrue(
                any("illegal transition" in f
                    or "first tor_state" in f
                    for f in out["failures"]),
                f"{states} must FAIL: {out['failures']}")
        # 启动期 ACTIVE 被采样混叠的真跑形态（OFF 持续 +
        # odd 持续退出 + countdown 新鲜）有界容忍。
        aliased = chain(
            ["OFF", "OFF", "OFF", "OFF", "TOR_REQUESTED",
             "DRIVER_TAKEOVER"], [0, 0, 0, 0, 9.9, 0])
        for frame in aliased[:4]:
            frame["odd_in_odd"] = False
            frame["odd_violations"] = ("visibility",)
        out = evaluator._evaluate_l3_expectations(aliased, takeover)
        self.assertEqual(out["failures"], [],
                         f"aliased startup TOR must pass: "
                         f"{out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            chain(["OFF", "ACTIVE", "TOR_REQUESTED", "ACTIVE",
                   "TOR_REQUESTED", "DRIVER_TAKEOVER"],
                  [0, 0, 9, 0, 9, 0]), takeover)
        self.assertEqual(out["failures"], [],
                         f"reenter + second TOR must pass: "
                         f"{out['failures']}")

    def test_r14_final_frame_content_fails(self):
        """末帧 degrade 掉级/原因换名、violations 清空、loc
        原因换 ok、target_speed 非停车目标：末帧内容须 FAIL。"""
        evaluator = load_evaluator()
        for mutate in (
                {"degrade_level": 1},
                {"degrade_reason_name": "other"},
                {"odd_violations": ()},
                {"loc_reasons": ("ok",)},
                {"mrm_target_speed": 55.0}):
            frames = self._r157_frames()
            frames[-1] = {**frames[-1], **mutate}
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(out["failures"],
                            f"final content {mutate} must FAIL")

    def test_r14_transition_guards_fail(self):
        """边守卫：倒计时未耗尽且无故障进 MRM、倒计时耗尽
        后接管、MRM 未停稳完成、在域发 TOR，须 FAIL；
        系统故障进 MRM 对照保留。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        for i in range(len(frames)):
            frames[i] = {**frames[i], "degrade_level": 0,
                         "degrade_reason_name": "none"}
        expect = dict(self._R157_EXPECT)
        del expect["degrade_level_min"]
        del expect["degrade_reason"]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"unguarded MRM must FAIL: {out['failures']}")
        frames, base = self._frames()
        for i in range(2, len(frames)):
            frames[i] = {**frames[i], "tor_countdown_s": 0.0}
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "DRIVER_TAKEOVER"}
                   for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"odd_exit": True, "tor_requested": True,
                     "driver_takeover": True})
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"late takeover must FAIL: {out['failures']}")
        frames = self._r157_frames()
        for i in range(10, len(frames)):
            frames[i] = {**frames[i], "tor_state": "OFF",
                         "mrm_active": False, "speed": 9.0}
        expect = dict(self._R157_EXPECT)
        del expect["mrm_stop"]
        del expect["final_speed_max_mps"]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"unstopped complete must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames[3] = {**frames[3], "odd_in_odd": True,
                     "odd_violations": ()}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"TOR in ODD must FAIL: {out['failures']}")

    def test_r14_field_guards_and_extraction_fail(self):
        """类型/一致性守卫与提取强转：垃圾 reason/violations/
        topics、loc 同值、series 形状坏，须 FAIL 不崩溃。"""
        evaluator = load_evaluator()
        out = evaluator._evaluate_l3_expectations(
            [None], dict(self._R157_EXPECT))
        self.assertTrue(any("series must be" in f
                            for f in out["failures"]))
        frames = self._r157_frames()
        frames[-1] = {**frames[-1], "loc_critical": False}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("loc telemetry" in f
                            for f in out["failures"]),
                        f"loc inconsistency must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames[-1] = {**frames[-1],
                      "fault_inject_topics": ("sensor/lidar", 123)}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("fault injection" in f
                            for f in out["failures"]),
                        f"garbage topic must FAIL: {out['failures']}")
        sample = evaluator.sample_metrics({"metrics": {
            "tor": {"state": "MRM", "countdown_s": 0,
                    "mrm": {"active": True, "target_speed": 0}},
            "degrade": {"level": 2, "reason_name": {"x": 1}},
            "localization": {"loc_trustworthy": False,
                             "loc_reasons": [123, None]},
            "odd": {"in_odd": False, "violations": [123]},
            "fault_inject": {"enabled": True, "dropped": 5,
                             "rules": [{"topic": 123},
                                       {"topic": "sensor/lidar"}]}}})
        self.assertEqual(sample["degrade_reason_name"], "")
        self.assertTrue(sample["degrade_reason_invalid"])
        self.assertEqual(sample["loc_reasons"], ())
        self.assertTrue(sample["loc_reasons_invalid"])
        self.assertEqual(sample["odd_violations"], ())
        self.assertTrue(sample["odd_violations_invalid"])
        self.assertEqual(sample["fault_inject_topics"], ())
        self.assertTrue(sample["fault_inject_topics_invalid"])

    # ── ⑫ R15：守卫证据 fail-closed / OFF 段有界 /
    # 非因果内容 / countdown 过程 / 停稳守卫 / timeout 语义 ──
    # R14 两席 8.9/8.9 差项：守卫证据缺失整段跳过、OFF 后
    # 内容清零恢复、非因果 reason/loc 漂移、countdown
    # 跳变/冻结、MRM 0.9 一帧 OFF、故障边冒充 timeout。

    def test_r15_guard_evidence_missing_fails(self):
        """odd/degrade 守卫证据缺席不得跳过边守卫。"""
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames = [{**f, "odd_in_odd": None} for f in frames]
        frames += [{**base, "odd_in_odd": None,
                    "tor_state": "DRIVER_TAKEOVER"}
                   for _ in range(2)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_requested": True,
                     "driver_takeover": True})
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"odd-missing TOR chain must FAIL: "
                        f"{out['failures']}")
        frames = self._r157_frames()
        frames = [{**f, "degrade_level": None,
                   "degrade_reason_name": None} for f in frames]
        for j, cd in enumerate((9.75, 9.5, 9.25, 9.0)):
            frames[3] = {**frames[3], "tor_countdown_s": cd} \
                if j == 0 else frames[3]
        frames.insert(4, {**frames[3], "tor_countdown_s": 9.5})
        frames.insert(5, {**frames[3], "tor_countdown_s": 9.25})
        frames.insert(6, {**frames[3], "tor_countdown_s": 9.0})
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True, "mrm_stop": True})
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"degrade-missing MRM must FAIL: "
                        f"{out['failures']}")
        frames, base = self._frames()
        frames = frames[:3] + [{**base, "odd_in_odd": None}]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_requested": True})
        self.assertTrue(any("TOR guard" in f
                            for f in out["failures"]),
                        f"odd-missing re-entry must FAIL: "
                        f"{out['failures']}")

    def test_r15_off_segment_rollback_bounded(self):
        """OFF 后 degrade/odd 多帧回退再恢复须 FAIL；
        孤立单帧闪烁对照保留。"""
        evaluator = load_evaluator()
        frames = self._r157_frames()
        frames += [dict(frames[-1]) for _ in range(3)]
        for i in range(len(frames) - 3, len(frames)):
            frames[i] = {**frames[i], "tor_state": "OFF",
                         "mrm_active": False, "speed": 0.0}
        frames[-2] = {**frames[-2], "degrade_level": 0,
                      "degrade_reason_name": "none"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"single OFF flicker must pass: "
                         f"{out['failures']}")
        frames.append(dict(frames[-1]))
        frames[-4] = {**frames[-4], "degrade_level": 0,
                      "degrade_reason_name": "none"}
        frames[-3] = {**frames[-3], "degrade_level": 2,
                      "degrade_reason_name": "localization_lost"}
        frames[-2] = {**frames[-2], "degrade_level": 0,
                      "degrade_reason_name": "none"}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"isolated OFF flickers must pass: "
                         f"{out['failures']}")
        for i in range(len(frames) - 3, len(frames) - 1):
            frames[i] = {**frames[i], "degrade_level": 0,
                         "degrade_reason_name": "none",
                         "odd_in_odd": True, "odd_violations": ()}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("OFF flicker" in f
                            for f in out["failures"]),
                        f"OFF rollback must FAIL: "
                        f"{out['failures']}")

    def test_r15_noncausal_content_continuity_fails(self):
        """非因果终态 degrade reason/loc 中途漂移须 FAIL。"""
        evaluator = load_evaluator()
        frames, base = self._frames()
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "DRIVER_TAKEOVER"}
                   for _ in range(3)]
        for i in range(2, len(frames)):
            frames[i] = {**frames[i], "degrade_level": 2,
                         "degrade_reason_name": "localization_lost",
                         "loc_trustworthy": False,
                         "loc_critical": True,
                         "loc_reasons": ("lidar_stale",)}
        frames[-2] = {**frames[-2],
                      "degrade_reason_name": "gps_degraded",
                      "loc_trustworthy": True,
                      "loc_critical": False,
                      "loc_reasons": ("ok",)}
        out = evaluator._evaluate_l3_expectations(
            frames, {"odd_exit": True, "tor_requested": True,
                     "driver_takeover": True,
                     "degrade_level_min": 2,
                     "degrade_reason": "localization_lost",
                     "loc_untrustworthy": True,
                     "loc_reason": "lidar_stale"})
        self.assertTrue(any("terminal continuity" in f
                            for f in out["failures"]),
                        f"noncausal drift must FAIL: "
                        f"{out['failures']}")

    def test_r15_countdown_process_and_timeout_semantics(self):
        """countdown 跳变/冻结、故障边冒充 timeout、
        入口低 countdown 无时长，须 FAIL；故障边只声明
        mrm_stop 对照保留。"""
        evaluator = load_evaluator()
        expect = {"odd_exit": True, "tor_requested": True,
                  "tor_timeout_mrm": True, "mrm_stop": True}
        frames, base = self._frames()
        frames[3] = {**frames[3], "tor_countdown_s": 2.4}
        frames[4] = {**frames[4], "tor_countdown_s": 2.4}
        frames[5] = {**frames[5], "tor_countdown_s": 2.4}
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "MRM", "mrm_active": True,
                    "speed": 0.0} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("countdown jumped" in f
                            for f in out["failures"]),
                        f"countdown jump must FAIL: "
                        f"{out['failures']}")
        frames, base = self._frames()
        frozen = [frames[0], frames[1]] + [
            {**base, "odd_in_odd": False,
             "odd_violations": ("visibility",),
             "tor_state": "TOR_REQUESTED",
             "tor_countdown_s": 9.9} for _ in range(20)] + [
            {**base, "odd_in_odd": False,
             "odd_violations": ("visibility",),
             "tor_state": "TOR_REQUESTED",
             "tor_countdown_s": 2.4}] + [
            {**base, "odd_in_odd": False,
             "odd_violations": ("visibility",),
             "tor_state": "MRM", "mrm_active": True,
             "speed": 0.0} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(frozen, expect)
        self.assertTrue(any("countdown frozen" in f
                            for f in out["failures"]),
                        f"countdown freeze must FAIL: "
                        f"{out['failures']}")
        frames, base = self._frames()
        for j, cd in enumerate((9.75, 9.5, 9.25, 9.0)):
            frames[2 + j] = {**frames[2 + j],
                             "tor_countdown_s": cd,
                             "t_demo": 0.25 * (j + 1),
                             "degrade_level": 1,
                             "degrade_reason_name": "gps_degraded"}
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "MRM", "mrm_active": True,
                    "degrade_level": 1,
                    "degrade_reason_name": "gps_degraded",
                    "speed": 0.0} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("does not prove timeout" in f
                            or "timeout is unproven" in f
                            for f in out["failures"]),
                        f"fault-as-timeout must FAIL: "
                        f"{out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            frames, {"mrm_stop": True})
        self.assertEqual(out["failures"], [],
                         f"fault MRM mrm_stop must pass: "
                         f"{out['failures']}")
        frames, base = self._frames()
        frames = frames[:2] + [
            {**base, "odd_in_odd": False,
             "odd_violations": ("visibility",),
             "tor_state": "TOR_REQUESTED",
             "tor_countdown_s": 2.4}] + [
            {**base, "odd_in_odd": False,
             "odd_violations": ("visibility",),
             "tor_state": "MRM", "mrm_active": True,
             "speed": 0.0} for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(frames, expect)
        self.assertTrue(any("timeout is unproven" in f
                            for f in out["failures"]),
                        f"low entry countdown must FAIL: "
                        f"{out['failures']}")

    def test_r15_mrm_settle_guard_fails(self):
        """MRM 0.9 一帧/停稳一帧即 OFF 须 FAIL。"""
        evaluator = load_evaluator()
        for speeds in ((0.9,), (0.0,), (0.0, 0.0, 0.0)):
            frames, base = self._frames()
            frames += [{**base, "odd_in_odd": False,
                        "odd_violations": ("visibility",),
                        "tor_state": "MRM", "mrm_active": True,
                        "speed": s} for s in speeds]
            frames += [{**base, "odd_in_odd": False,
                        "odd_violations": ("visibility",),
                        "tor_state": "OFF", "speed": 0.0}
                       for _ in range(3)]
            out = evaluator._evaluate_l3_expectations(
                frames, {"tor_timeout_mrm": True})
            self.assertTrue(any("settle" in f
                                for f in out["failures"]),
                            f"settle {speeds} must FAIL: "
                            f"{out['failures']}")


    def test_r16_tolerance_aggregate_bounds_fail(self):
        """容忍界聚合：密集顶格步降/epsilon 微漂/dt 空洞/
        时基倒退/settle 同刻/OFF 交替闪烁/degrade 命中后
        终段前漂移须 FAIL；合法密集与稀疏对照保留。"""
        evaluator = load_evaluator()
        expect = {"odd_exit": True, "tor_requested": True,
                  "tor_timeout_mrm": True, "mrm_stop": True}
        _, base = self._frames()

        def head():
            return [dict(base),
                    {**base, "odd_in_odd": False,
                     "odd_violations": ("visibility",)}]

        def tor(cd, t=None, **kw):
            f = {**base, "odd_in_odd": False,
                 "odd_violations": ("visibility",),
                 "tor_state": "TOR_REQUESTED",
                 "tor_countdown_s": cd, **kw}
            if t is not None:
                f["t_demo"] = t
            return f

        def mrm(spd=0.0, t=None, **kw):
            f = {**base, "odd_in_odd": False,
                 "odd_violations": ("visibility",),
                 "tor_state": "MRM", "mrm_active": True,
                 "speed": spd, **kw}
            if t is not None:
                f["t_demo"] = t
            return f

        bad_cases = {
            "dense rate": head() + [
                tor(cd, t=i * 0.25)
                for i, cd in enumerate((10.0, 7.5, 5.0, 2.5))]
                + [mrm() for _ in range(5)],
            "epsilon drift": head() + [
                tor(cd, t=i * 0.25) for i, cd in enumerate(
                    [9.9 - 0.0001 * i for i in range(24)]
                    + [7.4, 4.9, 2.4])]
                + [mrm() for _ in range(5)],
            "dt hole": head() + [tor(10.0, t=0.0),
                                 tor(0.1, t=100.0)]
                + [mrm() for _ in range(5)],
            "timebase backwards": head() + [
                tor(cd, t=10.0 - i * 0.25)
                for i, cd in enumerate((10.0, 7.5, 5.0, 2.5))]
                + [mrm() for _ in range(5)],
            "near freeze": head() + [
                tor(cd, t=i * 0.25) for i, cd in enumerate(
                    [9.9 - 0.01 * i for i in range(20)]
                    + [7.2, 4.7, 2.4])]
                + [mrm() for _ in range(5)],
            "untimestamped dense": head() + [
                tor(cd) for cd in (10.0, 7.5, 5.0, 2.5)]
                + [mrm() for _ in range(5)],
        }
        for name, frames in bad_cases.items():
            out = evaluator._evaluate_l3_expectations(
                frames, expect)
            self.assertTrue(
                out["failures"],
                f"{name} must FAIL: {out['failures']}")
        # settle 四帧同一时间戳
        frames = head() + [
            tor(cd, t=2.5 * (i + 1))
            for i, cd in enumerate((10.0, 7.5, 5.0, 2.5))]
        frames += [mrm(0.0, t=20.0) for _ in range(4)]
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "OFF", "speed": 0.0,
                    "t_demo": 20.0} for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True})
        self.assertTrue(any("settle" in f
                            for f in out["failures"]),
                        f"same-timestamp settle must FAIL: "
                        f"{out['failures']}")
        # settle 跨度足量对照
        frames = head() + [
            tor(cd, t=2.5 * (i + 1))
            for i, cd in enumerate((10.0, 7.5, 5.0, 2.5))]
        # MRM 入口间隔与 prev cd=2.5 稀疏采样一致（R19
        # 出口间隔界：旧夹具 1.0s 进 MRM 本身即密度矛盾）
        frames += [mrm(0.0, t=12.5 + 0.25 * i)
                   for i in range(4)]
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "OFF", "speed": 0.0,
                    "t_demo": 13.5} for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"tor_timeout_mrm": True})
        self.assertEqual(out["failures"], [],
                         f"spanned settle must pass: "
                         f"{out['failures']}")
        # OFF degrade/odd 交替单帧闪烁（联合从未成立）
        frames = self._r157_frames()
        frames += [dict(frames[-1]) for _ in range(9)]
        for k in range(8):
            i = len(frames) - 9 + k
            frames[i] = {**frames[i], "tor_state": "OFF",
                         "mrm_active": False, "speed": 0.0}
            if k % 2 == 0:
                frames[i] = {**frames[i], "degrade_level": 0,
                             "degrade_reason_name": "none"}
            else:
                frames[i] = {**frames[i], "odd_in_odd": True,
                             "odd_violations": ()}
        frames[-1] = {**frames[-1], "tor_state": "OFF",
                      "mrm_active": False, "speed": 0.0}
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertTrue(any("OFF flicker" in f
                            for f in out["failures"]),
                        f"alternating OFF flicker must FAIL: "
                        f"{out['failures']}")
        # degrade 命中后终段前漂移（非因果）
        frames = head()
        frames.append({**base, "odd_in_odd": False,
                       "odd_violations": ("visibility",),
                       "degrade_level": 2,
                       "degrade_reason_name":
                           "localization_lost"})
        frames.append({**base, "odd_in_odd": False,
                       "odd_violations": ("visibility",),
                       "degrade_level": 2,
                       "degrade_reason_name": "gps_degraded"})
        frames += [tor(cd, t=2.5 * (i + 1), degrade_level=2,
                       degrade_reason_name="localization_lost")
                   for i, cd in enumerate(
                       (10.0, 7.5, 5.0, 2.5))]
        frames += [{**base, "odd_in_odd": False,
                    "odd_violations": ("visibility",),
                    "tor_state": "DRIVER_TAKEOVER",
                    "degrade_level": 2,
                    "degrade_reason_name":
                        "localization_lost"}
                   for _ in range(3)]
        out = evaluator._evaluate_l3_expectations(
            frames, {"odd_exit": True, "tor_requested": True,
                     "driver_takeover": True,
                     "degrade_level_min": 2,
                     "degrade_reason": "localization_lost"})
        self.assertTrue(any("terminal continuity" in f
                            for f in out["failures"]),
                        f"pre-terminal degrade drift must "
                        f"FAIL: {out['failures']}")
        # 合法密集递减对照（cd 走到 0.25 才进 MRM；
        # 旧夹具停在 2.0 即 MRM 是提前 2s，R19 出口界）
        frames = head() + [
            tor(10.0 - 0.25 * i, t=i * 0.25)
            for i in range(40)] + [mrm() for _ in range(5)]
        out = evaluator._evaluate_l3_expectations(
            frames, expect)
        self.assertEqual(out["failures"], [],
                         f"legit dense countdown must pass: "
                         f"{out['failures']}")

    def test_r17_cross_segment_window_interval_bounds_fail(self):
        """容忍界跨段/窗口/区间：TOR 切段重置聚合容忍、
        续段承接旧 countdown、OFF 密度尾部稀释、settle
        端点跨度拼凑须 FAIL；合法重入重置与真实闪烁
        对照保留。"""
        evaluator = load_evaluator()
        expect = {"odd_exit": True, "tor_requested": True,
                  "tor_timeout_mrm": True, "mrm_stop": True}
        _, base = self._frames()

        def head():
            return [dict(base),
                    {**base, "odd_in_odd": False,
                     "odd_violations": ("visibility",)}]

        def frame(state, cd=0.0, t=None, spd=0.0):
            odd = state in ("OFF", "ACTIVE")
            f = {**base, "odd_in_odd": odd,
                 "odd_violations": ()
                 if odd else ("visibility",),
                 "tor_state": state, "tor_countdown_s": cd,
                 "mrm_active": state == "MRM", "speed": spd}
            if t is not None:
                f["t_demo"] = t
            return f

        def segmented(segments, dt):
            frames, t = head(), 0.25
            for k, cds in enumerate(segments):
                for cd in cds:
                    frames.append(
                        frame("TOR_REQUESTED", cd, t))
                    t += dt
                if k < len(segments) - 1:
                    frames.append(frame("ACTIVE", 0.0, t))
                    t += 0.25
            frames += [frame("MRM", 0.0, t + i * 0.25)
                       for i in range(5)]
            return frames

        for name, frames in {
            "segmented splice": segmented(
                [(10, 9, 8, 7), (7, 6, 5, 4),
                 (4, 3, 2, 1)], 0.25),
            "slow continuation": segmented(
                [(10, 9, 8, 7.5), (7.5, 6.5, 5.5, 5.0),
                 (5.0, 4.0, 3.0, 2.5)], 1.0),
            "partial reset fast": segmented(
                [(10, 9, 8, 7.5), (9, 8, 7, 6.5),
                 (9, 8, 7, 6.5)], 0.25),
        }.items():
            out = evaluator._evaluate_l3_expectations(
                frames, expect)
            self.assertTrue(
                any("TOR segment" in f
                    or "across" in f
                    for f in out["failures"]),
                f"{name} must FAIL: {out['failures']}")
        # 合法回域重入：countdown 重置满值、速率合法
        frames, t = head(), 0.25
        for cd in (10, 9, 8):
            frames.append(frame("TOR_REQUESTED", cd, t))
            t += 1.0
        frames.append(frame("ACTIVE", 0.0, t))
        t += 1.0
        for cd in (10, 7.5, 5, 2.5):
            frames.append(frame("TOR_REQUESTED", cd, t))
            t += 2.5
        frames += [frame("MRM", 0.0, t + i * 0.25)
                   for i in range(5)]
        out = evaluator._evaluate_l3_expectations(
            frames, expect)
        self.assertEqual(out["failures"], [],
                         f"legit re-entry must pass: "
                         f"{out['failures']}")
        # settle 区间完整性：同刻+OFF 晚到/空洞/倒退
        for name, times, off_t in (
                ("same+late", [20, 20, 20, 20], 20.75),
                ("hole", [11, 11, 111], 111),
                ("inner backwards",
                 [20.75, 20, 20, 20], 21.5),
                ("oscillation",
                 [20, 25, 20.1, 20.2], 20.8)):
            frames = head() + [
                frame("TOR_REQUESTED", cd, 2.5 * (i + 1))
                for i, cd in enumerate((10, 7.5, 5, 2.5))]
            frames += [frame("MRM", 0.0, t) for t in times]
            frames += [frame("OFF", 0.0, off_t)
                       for _ in range(3)]
            for f in frames[-3:]:
                f["odd_in_odd"] = False
                f["odd_violations"] = ("visibility",)
            out = evaluator._evaluate_l3_expectations(
                frames, {"tor_timeout_mrm": True})
            self.assertTrue(
                any("settle" in f
                    for f in out["failures"]),
                f"settle {name} must FAIL: "
                f"{out['failures']}")
        # OFF 密度窗口：交替回退+好尾巴、BBGGG 整段
        for name, pattern in (
                ("alt+tail", "BG" * 8 + "G" * 40),
                ("bbggg", "BBGGG" * 10 + "G"),
                ("bggg long", "BGGG" * 12 + "G")):
            frames = self._r157_frames()
            template = dict(frames[-1])
            for p in pattern:
                f = {**template, "tor_state": "OFF",
                     "mrm_active": False, "speed": 0.0}
                if p == "B":
                    f = {**f, "degrade_level": 0,
                         "degrade_reason_name": "none"}
                frames.append(f)
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(
                any("OFF flicker" in f
                    for f in out["failures"]),
                f"OFF {name} must FAIL: {out['failures']}")
        # 真实闪烁密度对照（约 6/75、孤立+相邻一对）
        frames = self._r157_frames()
        template = dict(frames[-1])
        pattern = ("G" * 20 + "B" + "G" * 11 + "B" + "G"
                   + "BB" + "G" * 9 + "B" + "G" * 22
                   + "B" + "G" * 10)
        for p in pattern:
            f = {**template, "tor_state": "OFF",
                 "mrm_active": False, "speed": 0.0}
            if p == "B":
                f = {**f, "degrade_level": 0,
                     "degrade_reason_name": "none"}
            frames.append(f)
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"real OFF flicker must pass: "
                         f"{out['failures']}")


    def test_r18_tolerance_cap_cliff_density_bounds_fail(self):
        """重入容忍封顶/段界单调、OFF 密度悬崖、settle
        覆盖密度/倒退容忍：间隔放大容忍、段界时基倒退、
        三档密度悬崖之间的整段回退、稀疏样本凑覆盖须
        FAIL；合法重入与真实闪烁对照保留。"""
        evaluator = load_evaluator()
        expect = {"odd_exit": True, "tor_requested": True,
                  "tor_timeout_mrm": True, "mrm_stop": True}
        _, base = self._frames()

        def head():
            return [dict(base),
                    {**base, "odd_in_odd": False,
                     "odd_violations": ("visibility",)}]

        def frame(state, cd=0.0, t=None, spd=0.0):
            odd = state in ("OFF", "ACTIVE")
            f = {**base, "odd_in_odd": odd,
                 "odd_violations": ()
                 if odd else ("visibility",),
                 "tor_state": state, "tor_countdown_s": cd,
                 "mrm_active": state == "MRM", "speed": spd}
            if t is not None:
                f["t_demo"] = t
            return f

        def reentry(active_t, seg2):
            frames = head()
            for cd, t in [(10, .25), (9, 1.25), (8, 2.25)]:
                frames.append(frame("TOR_REQUESTED", cd, t))
            frames.append(frame("ACTIVE", 0.0, active_t))
            for cd, t in seg2:
                frames.append(frame("TOR_REQUESTED", cd, t))
            # MRM 入口间隔与 prev cd 稀疏采样一致（R19
            # 出口间隔界，旧夹具 .25s 进 MRM 密度矛盾）
            frames += [frame("MRM", 0.0, seg2[-1][1] + 2.5
                             + i * .25) for i in range(5)]
            return frames

        for name, frames in {
            # 入段间隔 8s 放大容忍、入口承接旧值
            "gap-inflated tolerance": reentry(
                3.25, [(2.6, 11.25), (2.5, 11.5)]),
            "entry below cap": reentry(
                3.25, [(7.4, 11.25), (5, 13.75),
                       (2.5, 16.25)]),
            # 段界时基倒退（入段前帧挪早放大间隔）
            "boundary backwards": reentry(
                0.1, [(2.6, 8.1), (2.5, 8.35)]),
            "segment time reversed": reentry(
                13.25, [(10, 0.25), (7.5, 2.75),
                        (5, 5.25), (2.5, 7.75)]),
        }.items():
            out = evaluator._evaluate_l3_expectations(
                frames, expect)
            self.assertTrue(
                any("TOR segment" in f or "boundary" in f
                    for f in out["failures"]),
                f"{name} must FAIL: {out['failures']}")
        # 合法重入重置满值对照
        out = evaluator._evaluate_l3_expectations(
            reentry(3.25, [(10, 4.25), (7.5, 6.75),
                           (5, 9.25), (2.5, 11.75)]),
            expect)
        self.assertEqual(out["failures"], [],
                         f"legit re-entry must pass: "
                         f"{out['failures']}")
        # settle 覆盖密度/倒退容忍
        for name, times, off_t in (
                ("sparse dt1", [20, 21, 22, 23], 24),
                ("sparse dt0.75",
                 [20, 20.75, 21.5, 22.25], 23.0),
                ("backward -0.9",
                 [20, 20.9, 20.0, 20.75], 21.0),
                ("backward recount",
                 [20, 20.7, 20.0, 20.75], 21.0)):
            frames = head() + [
                frame("TOR_REQUESTED", cd, 2.5 * (i + 1))
                for i, cd in enumerate((10, 7.5, 5, 2.5))]
            frames += [frame("MRM", 0.0, t) for t in times]
            frames += [frame("OFF", 0.0, off_t)
                       for _ in range(3)]
            for f in frames[-3:]:
                f["odd_in_odd"] = False
                f["odd_violations"] = ("visibility",)
            out = evaluator._evaluate_l3_expectations(
                frames, {"tor_timeout_mrm": True})
            self.assertTrue(
                any("settle" in f
                    for f in out["failures"]),
                f"settle {name} must FAIL: "
                f"{out['failures']}")
        # OFF 密度悬崖：三档之间的整段回退
        for name, pattern in (
                ("bggg 29", "BGGG" * 7 + "G"),
                ("bggg 20", "BGGG" * 5),
                ("bgggg 31", "BGGGG" * 6 + "G"),
                ("bad3/10", "BBGBGGGGGG"),
                ("bad3/15", "BGGGG" * 3)):
            frames = self._r157_frames()
            template = dict(frames[-1])
            for p in pattern:
                f = {**template, "tor_state": "OFF",
                     "mrm_active": False, "speed": 0.0}
                if p == "B":
                    f = {**f, "degrade_level": 0,
                         "degrade_reason_name": "none"}
                frames.append(f)
            out = evaluator._evaluate_l3_expectations(
                frames, dict(self._R157_EXPECT))
            self.assertTrue(
                any("OFF flicker" in f
                    for f in out["failures"]),
                f"OFF {name} must FAIL: {out['failures']}")
        # 真实闪烁密度对照保留
        frames = self._r157_frames()
        template = dict(frames[-1])
        pattern = ("G" * 20 + "B" + "G" * 11 + "B" + "G"
                   + "BB" + "G" * 9 + "B" + "G" * 22
                   + "B" + "G" * 10)
        for p in pattern:
            f = {**template, "tor_state": "OFF",
                 "mrm_active": False, "speed": 0.0}
            if p == "B":
                f = {**f, "degrade_level": 0,
                     "degrade_reason_name": "none"}
            frames.append(f)
        out = evaluator._evaluate_l3_expectations(
            frames, dict(self._R157_EXPECT))
        self.assertEqual(out["failures"], [],
                         f"real OFF flicker must pass: "
                         f"{out['failures']}")

    def test_r19_tolerance_stacking_gate_switch_dup_bounds(self):
        """容忍叠加总预算/出口间隔、OFF 门禁开关与时间
        密度、settle 重复时间戳：聚合+守卫串联吃满、
        末帧 loc 恢复洗白整段回退、2 坏帧跨长时长、
        同刻复制稀释密度须 FAIL；密集/稀疏/慢仿真/
        真实闪烁/恢复终局对照保留。R20 封口：OFF
        缺时基不关时间加权门禁、settle epsilon 簇
        聚类合并，失败文案点名自纠路径并引用评估器
        容差契约锚点。R21 相邻通道：epsilon 阈值
        外偏移（0.06/0.09s）同簇、OFF 单帧远端时
        基灌大时间占比分母封口，合法长段/均匀稀疏
        采样不误杀。"""
        evaluator = load_evaluator()
        base = {"speed": 20.0, "odd_in_odd": True,
                "odd_violations": (), "tor_state": "ACTIVE",
                "tor_countdown_s": 0.0, "mrm_active": False,
                "mrm_target_speed": 0.0, "degrade_level": 0,
                "degrade_reason_name": "none",
                "loc_trustworthy": True, "loc_reasons": ("ok",)}

        def frame(state, cd=0.0, t=None, spd=0.0, odd=None,
                  deg=0, reason="none", loc=True,
                  loc_reason="ok"):
            if odd is None:
                odd = state in ("OFF", "ACTIVE")
            f = {**base, "tor_state": state,
                 "tor_countdown_s": cd,
                 "mrm_active": state == "MRM", "speed": spd,
                 "odd_in_odd": odd,
                 "odd_violations": ()
                 if odd else ("visibility",),
                 "degrade_level": deg,
                 "degrade_reason_name": reason,
                 "loc_trustworthy": loc,
                 "loc_reasons": (loc_reason,)}
            if t is not None:
                f["t_demo"] = t
            return f

        def head():
            return [frame("ACTIVE", t=-0.5, spd=20.0),
                    frame("ACTIVE", t=-0.25, spd=20.0,
                          odd=False)]

        def mrm_tail(t, n=5):
            return [frame("MRM", t=t + 0.25 * i, odd=False)
                    for i in range(n)]

        timeout = {"odd_exit": True, "tor_requested": True,
                   "tor_timeout_mrm": True, "mrm_stop": True}
        bad = {}
        # 聚合超额 2.5 + 出口剩余 2.5 串联：cd10 密集
        # 5s 走到 2.5 即 MRM，超时提前 5s
        bad["agg+guard stack"] = head() + [
            frame("TOR_REQUESTED", 10 - 0.375 * k,
                  t=0.25 * k, odd=False)
            for k in range(21)] + mrm_tail(5.25)
        # 重入封顶 + 每段聚合 + 守卫三段串联
        frames = head()
        for seg_t, cds in ((0.0, (10, 9, 8, 7.5)),
                           (3.5, (7.5, 6.5, 5.5, 5.0))):
            frames += [frame("TOR_REQUESTED", cd,
                             t=seg_t + 0.25 * k, odd=False)
                       for k, cd in enumerate(cds)]
            frames.append(frame("ACTIVE", t=seg_t + 1.0))
        frames += [frame("TOR_REQUESTED", 7.5 - 0.5 * k,
                         t=7.0 + 0.25 * k, odd=False)
                   for k in range(11)] + mrm_tail(9.75)
        bad["reentry+agg+guard stack"] = frames
        # 入口贴守卫密集段：0.5s 超时、剩余 2.5
        bad["small entry dense"] = head() + [
            frame("TOR_REQUESTED", 2.6, t=0, odd=False),
            frame("TOR_REQUESTED", 2.5, t=0.25, odd=False),
        ] + mrm_tail(0.5)
        # 无时基同叠加（名义跨度对账）
        bad["untimed stack"] = [
            frame("ACTIVE", spd=20.0),
            frame("ACTIVE", spd=20.0, odd=False)] + [
            frame("TOR_REQUESTED", 10 - 0.375 * k, odd=False)
            for k in range(21)] + [
            frame("MRM", odd=False) for _ in range(5)]
        for name, frames in bad.items():
            out = evaluator._evaluate_l3_expectations(
                frames, dict(timeout))
            self.assertTrue(
                any("stacking" in f or "exit sampling" in f
                    for f in out["failures"]),
                f"{name} must FAIL: {out['failures']}")
        ok = {}
        ok["dense"] = head() + [
            frame("TOR_REQUESTED", 10 - 0.25 * k,
                  t=0.25 * k, odd=False)
            for k in range(40)] + mrm_tail(10.0)
        ok["sparse dt2.5"] = head() + [
            frame("TOR_REQUESTED", cd, t=2.5 * k, odd=False)
            for k, cd in enumerate((10, 7.5, 5, 2.5))
        ] + mrm_tail(10.0)
        ok["slow sim 0.5"] = head() + [
            frame("TOR_REQUESTED", 10 - 0.125 * k,
                  t=0.25 * k, odd=False)
            for k in range(79)] + mrm_tail(19.75)
        ok["sparse reentry"] = head() + [
            frame("TOR_REQUESTED", 10, t=0, odd=False),
            frame("TOR_REQUESTED", 7.5, t=2.5, odd=False),
            frame("ACTIVE", t=3.0),
            frame("TOR_REQUESTED", 7.5, t=5.5, odd=False),
            frame("TOR_REQUESTED", 5, t=8.0, odd=False),
            frame("TOR_REQUESTED", 2.5, t=10.5, odd=False),
        ] + mrm_tail(13.0)
        ok["small config dense"] = head() + [
            frame("TOR_REQUESTED", 2.6 - 0.25 * k,
                  t=0.25 * k, odd=False)
            for k in range(11)] + mrm_tail(2.75)
        ok["dense prev2.5 sparse exit"] = head() + [
            frame("TOR_REQUESTED", 10 - 0.25 * k,
                  t=0.25 * k, odd=False)
            for k in range(31)] + mrm_tail(10.0)
        for name, frames in ok.items():
            out = evaluator._evaluate_l3_expectations(
                frames, dict(timeout))
            self.assertEqual(
                out["failures"], [],
                f"{name} must pass: {out['failures']}")
        # OFF 门禁开关/时间密度
        off_expect = {
            "odd_exit": True, "odd_violation": "visibility",
            "tor_requested": True, "mrm_stop": True,
            "degrade_level_min": 2,
            "degrade_reason": "localization_lost",
            "loc_untrustworthy": True,
            "loc_reason": "lidar_stale"}

        def off_chain(off_frames):
            frames = [frame("ACTIVE", t=-0.5, spd=14.0),
                      frame("TOR_REQUESTED", 9.0, t=0,
                            spd=14.0, odd=False, deg=2,
                            reason="localization_lost",
                            loc=False,
                            loc_reason="lidar_stale")]
            frames += [frame("MRM", t=0.25 + 0.25 * i,
                             odd=False, deg=2,
                             reason="localization_lost",
                             loc=False,
                             loc_reason="lidar_stale")
                       for i in range(5)]
            return frames + off_frames

        def off_f(t, bad, loc=False):
            return frame(
                "OFF", t=t, odd=bad, deg=0 if bad else 2,
                reason="none" if bad
                else "localization_lost", loc=loc,
                loc_reason="ok" if loc else "lidar_stale")

        off_bad = {}
        # 整段回退 19 帧 + 末帧 loc 恢复洗白
        off = [off_f(1.5 + 0.25 * i, True)
               for i in range(19)]
        off.append(off_f(6.25, True, loc=True))
        off_bad["loc final-frame recovery"] = (
            off_chain(off), off_expect)
        # loc 缺席 + 无 loc 声明关门禁
        off = []
        for i in range(20):
            f = off_f(1.5 + 0.25 * i, True, loc=True)
            del f["loc_trustworthy"]
            del f["loc_reasons"]
            off.append(f)
        off_bad["loc absent rollback"] = (
            off_chain(off),
            {k: v for k, v in off_expect.items()
             if not k.startswith("loc_")})
        # 2 坏帧跨 50s / 短段 2/5 跨 20s 时间密度
        off = [off_f(1.5, True), off_f(51.5, True)] + [
            off_f(51.75 + 0.25 * i, False)
            for i in range(18)]
        off_bad["bad2 spanning 50s"] = (
            off_chain(off), off_expect)
        off = [off_f(1.5, True), off_f(21.5, True),
               off_f(21.75, False), off_f(22.0, False),
               off_f(22.25, False)]
        off_bad["bad2/5 spanning 20s"] = (
            off_chain(off), off_expect)
        for name, (frames, expect) in off_bad.items():
            out = evaluator._evaluate_l3_expectations(
                frames, dict(expect))
            self.assertTrue(
                any("OFF flicker" in f
                    for f in out["failures"]),
                f"OFF {name} must FAIL: {out['failures']}")
        off_ok = {}
        off_ok["recovery cleared at OFF"] = [
            off_f(1.5 + 0.25 * i, True, loc=True)
            for i in range(20)]
        off_ok["recovery mid-segment"] = [
            off_f(1.5 + 0.25 * i, False)
            for i in range(5)] + [
            off_f(2.75 + 0.25 * i, True, loc=True)
            for i in range(15)]
        pattern = ("G" * 20 + "B" + "G" * 11 + "B" + "G"
                   + "BB" + "G" * 9 + "B" + "G" * 22
                   + "B" + "G" * 10)
        off_ok["real flicker timed"] = [
            off_f(1.5 + 0.25 * i, p == "B")
            for i, p in enumerate(pattern)]
        off_ok["plain bad2/5 registered"] = [
            off_f(1.5 + 0.25 * i, i < 2) for i in range(5)]
        for name, off in off_ok.items():
            out = evaluator._evaluate_l3_expectations(
                off_chain(off), dict(off_expect))
            self.assertEqual(
                out["failures"], [],
                f"OFF {name} must pass: {out['failures']}")
        # ⑫ R20 F1 缺时基不关门禁：2 坏帧跨 50s 对照
        # FAIL，删任意一帧（好帧/坏帧）t_demo 不得退回
        # 帧数密度放行；删光好帧时基使覆盖无界，判
        # INCONCLUSIVE 点名缺时基帧 + 契约锚点。
        import copy as _copy
        _span_off = [off_f(1.5, True),
                     off_f(51.5, True)] + [
            off_f(51.75 + 0.25 * i, False)
            for i in range(18)]
        for _del in range(len(_span_off)):
            _off = _copy.deepcopy(_span_off)
            del _off[_del]["t_demo"]
            out = evaluator._evaluate_l3_expectations(
                off_chain(_off), dict(off_expect))
            self.assertTrue(
                any("OFF flicker" in f
                    for f in out["failures"]),
                f"OFF span50 del t[{_del}] must FAIL: "
                f"{out['failures']}")
        _off = _copy.deepcopy(_span_off)
        for _f in _off[2:]:
            del _f["t_demo"]
        out = evaluator._evaluate_l3_expectations(
            off_chain(_off), dict(off_expect))
        self.assertTrue(
            any("INCONCLUSIVE timebase" in f
                and "docs/EVALUATOR_CONTRACT.md"
                "#off-flicker-gate" in f
                for f in out["failures"]),
            f"OFF span50 del all good t must name "
            f"missing timebase: {out['failures']}")
        # 合法对照不误杀：真实闪烁删一帧好帧时基（坏
        # 覆盖保守归属仍 <=2s）、登记短段删好帧时基
        # 仍 PASS。
        for _del in (21, 30):
            _off = _copy.deepcopy(
                off_ok["real flicker timed"])
            del _off[_del]["t_demo"]
            out = evaluator._evaluate_l3_expectations(
                off_chain(_off), dict(off_expect))
            self.assertEqual(
                out["failures"], [],
                f"OFF real flicker del good t[{_del}] "
                f"must pass: {out['failures']}")
        _off = _copy.deepcopy(
            off_ok["plain bad2/5 registered"])
        del _off[2]["t_demo"]
        out = evaluator._evaluate_l3_expectations(
            off_chain(_off), dict(off_expect))
        self.assertEqual(
            out["failures"], [],
            f"OFF plain bad2/5 del good t must pass: "
            f"{out['failures']}")
        # ⑫ R21 分母灌大封口：2 坏帧跨 50s 对照
        # FAIL，单帧远未来/远过去时基（改末帧、尾
        # 追加一帧/一对、中间插入再回来）不得把坏
        # 覆盖占比稀释到界内；跳变判 INCONCLUSIVE
        # 点名最大跳变帧 + 自纠 + 契约锚点。稀疏
        # 尾巴/渐进拉大间隔同型不放行。
        _far_cases = {}
        _off = _copy.deepcopy(_span_off)
        _off[-1]["t_demo"] = 10000.0
        _far_cases["last far-future"] = _off
        _far_cases["append far-future"] = (
            _copy.deepcopy(_span_off)
            + [off_f(10000.0, False)])
        _far_cases["append far pair"] = (
            _copy.deepcopy(_span_off)
            + [off_f(10000.0, False),
               off_f(10000.25, False)])
        _off = _copy.deepcopy(_span_off)
        _off[2]["t_demo"] = 10000.0
        _far_cases["mid far then back"] = _off
        _off = _copy.deepcopy(_span_off)
        _off[-1]["t_demo"] = -10000.0
        _far_cases["last far-past"] = _off
        _far_cases["ramp doubling gaps"] = (
            _copy.deepcopy(_span_off) + [
                off_f(56 + sum(0.5 * 2 ** k
                               for k in range(i + 1)),
                      False) for i in range(12)])
        for _name, _off in _far_cases.items():
            out = evaluator._evaluate_l3_expectations(
                off_chain(_off), dict(off_expect))
            self.assertTrue(
                any("INCONCLUSIVE timebase jump" in f
                    and "does not inflate" in f
                    and "docs/EVALUATOR_CONTRACT.md"
                    "#off-flicker-gate" in f
                    for f in out["failures"]),
                f"OFF {_name} must name timebase "
                f"jump: {out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            off_chain(_copy.deepcopy(_span_off) + [
                off_f(56 + 10 * i, False)
                for i in range(100)]),
            dict(off_expect))
        self.assertTrue(
            any("credited OFF" in f
                and "do not inflate" in f
                for f in out["failures"]),
            f"OFF sparse tail dt10x100 must FAIL "
            f"credited denominator: {out['failures']}")
        # 合法对照不误杀：真实闪烁均匀稀疏采样
        # dt0.5/1/2.5/5/10、长段密集闪烁 x4 保留
        for _dt in (0.5, 1.0, 2.5, 5.0, 10.0):
            out = evaluator._evaluate_l3_expectations(
                off_chain([
                    off_f(1.5 + _dt * i, p == "B")
                    for i, p in enumerate(pattern)]),
                dict(off_expect))
            self.assertEqual(
                out["failures"], [],
                f"OFF real flicker dt{_dt} must "
                f"pass: {out['failures']}")
        out = evaluator._evaluate_l3_expectations(
            off_chain([
                off_f(1.5 + 0.25 * i, p == "B")
                for i, p in enumerate(pattern * 4)]),
            dict(off_expect))
        self.assertEqual(
            out["failures"], [],
            f"OFF long dense flicker must pass: "
            f"{out['failures']}")
        # settle 重复时间戳稀释密度
        def settle_chain(mrm_times, off_t):
            frames = head() + [
                frame("TOR_REQUESTED", cd, t=2.5 * (k + 1),
                      odd=False)
                for k, cd in enumerate((10, 7.5, 5, 2.5))]
            frames += [frame("MRM", t=t, odd=False)
                       for t in mrm_times]
            frames += [frame("OFF", t=off_t, odd=False)
                       for _ in range(3)]
            return frames

        for name, times, off_t in (
                ("duplicate dilute",
                 [20, 20.75, 20.75, 20.75], 21.5),
                ("oscillation+duplicates",
                 [20, 20.75, 20, 20, 20.75, 20.75], 21.5),
                # ⑫ R20 epsilon 簇：1ms/40ms 孪生帧稀释
                # 0.75s 稀疏三簇，聚类后簇间隔 0.75
                ("epsilon cluster 1ms",
                 [20, 20.001, 20.75, 20.751, 21.5],
                 21.501),
                ("epsilon cluster 40ms",
                 [20, 20.04, 20.75, 20.79, 21.5],
                 21.54),
                # ⑫ R21 eps 上沿 0.1s：0.06/0.09s
                # 偏移孪生帧同簇，阈值外稀释封口
                ("epsilon cluster 60ms",
                 [20, 20.06, 20.75, 20.81, 21.5],
                 21.56),
                ("epsilon cluster 90ms",
                 [20, 20.09, 20.75, 20.84, 21.5],
                 21.59),
                # 整点孪生：恰 0.1s 含界同簇，稀释
                # 通道不许从 1ms 平移到 eps 整点
                ("epsilon cluster 100ms exact",
                 [20, 20.1, 20.75, 20.85, 21.5],
                 21.6)):
            out = evaluator._evaluate_l3_expectations(
                settle_chain(times, off_t),
                {"tor_timeout_mrm": True})
            self.assertTrue(
                any("settle" in f for f in out["failures"]),
                f"settle {name} must FAIL: "
                f"{out['failures']}")
        for name, times, off_t in (
                ("dt0.5 half density",
                 [20, 20.5, 21, 21.5], 22.0),
                ("3 frames span", [20, 20.375, 20.75],
                 21.125),
                ("dense dt0.25",
                 [20, 20.25, 20.5, 20.75], 21.0),
                ("one duplicate dense",
                 [20, 20.25, 20.25, 20.5, 20.75], 21.0),
                ("back jitter",
                 [20, 20.5, 20.25, 20.75], 21.0),
                # 密集 dt=0.04 阶梯锚点聚类逐簇推进，
                # 不整段并簇；抖动密集采样不误杀
                ("dense dt0.04 staircase",
                 [20 + 0.04 * i for i in range(20)],
                 20.8),
                ("jittered dense",
                 [20, 20.26, 20.51, 20.76], 21.01),
                ("dense dt0.06 staircase",
                 [20 + 0.06 * i for i in range(14)],
                 20.84),
                ("jittered dt~0.2",
                 [20, 20.19, 20.41, 20.62], 20.83),
                # 合法密集 dt=0.1 阶梯：含界聚类后
                # epoch 间隔 0.2 仍过密度界，不误杀
                ("dense dt0.1 staircase",
                 [20 + 0.1 * i for i in range(9)],
                 20.9)):
            out = evaluator._evaluate_l3_expectations(
                settle_chain(times, off_t),
                {"tor_timeout_mrm": True})
            self.assertEqual(
                out["failures"], [],
                f"settle {name} must pass: "
                f"{out['failures']}")
        # epsilon 簇失败文案点名 epoch 口径 + 契约锚点
        out = evaluator._evaluate_l3_expectations(
            settle_chain(
                [20, 20.001, 20.75, 20.751, 21.5],
                21.501),
            {"tor_timeout_mrm": True})
        self.assertTrue(
            any("sampling epoch" in f
                and "docs/EVALUATOR_CONTRACT.md"
                "#settle-density" in f
                for f in out["failures"]),
            f"settle epsilon text must name epoch + "
            f"anchor: {out['failures']}")
        # R21 文案同步 <=0.1s（含界聚类口径）
        out = evaluator._evaluate_l3_expectations(
            settle_chain(
                [20, 20.06, 20.75, 20.81, 21.5],
                21.56),
            {"tor_timeout_mrm": True})
        self.assertTrue(
            any("(<=0.1s apart)" in f
                and "sampling epoch" in f
                for f in out["failures"]),
            f"settle eps text must say <=0.1s: "
            f"{out['failures']}")


class LateralTargetChatterTest(unittest.TestCase):
    """2026-10-22 超车摇摆故障的量化门禁（lateral_target_chatter）。

    故障形态：planning target_lane_offset 在相邻车道中心之间每帧阶跃一个
    车道宽，车恰好停在两中心的中点（= 车道线上），所以压线判据全绿。
    门禁必须直接判"目标本身是否在跳"，否则抓不住已知故障。
    """

    def test_fails_on_lane_center_stepping(self):
        """故障实测值：1.40 次/s、幅度中位 2.96m → 必须 FAIL。"""
        evaluator = load_evaluator()
        series = [{"t_demo": i * 0.5,
                   "planning_target_offset": (-5.25 if i % 2 else -1.75),
                   "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                  for i in range(90)]
        out = evaluator.lateral_target_chatter(series)
        self.assertEqual(out["verdict"], "fail", out)
        self.assertGreaterEqual(out["jumps"], 80)
        self.assertAlmostEqual(out["amp_median"], 3.5, places=2)

    def test_passes_on_stable_target(self):
        """目标恒定（健康巡航）→ ok，不得误报。"""
        evaluator = load_evaluator()
        series = [{"t_demo": i * 0.5, "planning_target_offset": -1.75,
                   "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                  for i in range(90)]
        out = evaluator.lateral_target_chatter(series)
        self.assertEqual(out["verdict"], "ok", out)
        self.assertEqual(out["jumps"], 0)

    def test_ignores_maneuvers_and_slow_frames(self):
        """显式变道/掉头/低速帧本就会让目标跳 → 不得计入，否则每次变道都误报。"""
        evaluator = load_evaluator()
        series = [{"t_demo": i * 0.5,
                   "planning_target_offset": (-5.25 if i % 2 else -1.75),
                   "maneuver_active": True, "speed": 20.0, "lane_width": 3.5}
                  for i in range(90)]
        self.assertEqual(evaluator.lateral_target_chatter(series)["verdict"],
                         "insufficient_data")
        slow = [{"t_demo": i * 0.5,
                 "planning_target_offset": (-5.25 if i % 2 else -1.75),
                 "maneuver_active": False, "speed": 0.5, "lane_width": 3.5}
                for i in range(90)]
        self.assertEqual(evaluator.lateral_target_chatter(slow)["verdict"],
                         "insufficient_data")

    def test_ignores_sub_half_lane_noise(self):
        """噪声级抖动（< 0.5·lane_width）不得计入 —— 修复后的真实形态是
        llt_offset 符号过零的小幅抖动（实测幅度中位 0.03m），那不是换道。"""
        evaluator = load_evaluator()
        series = [{"t_demo": i * 0.5,
                   "planning_target_offset": -1.75 + (0.05 if i % 2 else -0.05),
                   "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                  for i in range(90)]
        out = evaluator.lateral_target_chatter(series)
        self.assertEqual(out["verdict"], "ok", out)
        self.assertEqual(out["jumps"], 0)

    def test_missing_timestamp_is_insufficient_not_pass(self):
        """缺时间戳 → span=0 → 不得判 ok（否则是永远绿的假门禁）。

        实测踩过：long_run_lane_keep 采样漏记时间戳，rate 恒 0，任何数据都
        返回 ok。这条用例锁住"无法判定 ≠ 通过"。
        """
        evaluator = load_evaluator()
        # 完全没有 t_demo 字段
        no_ts = [{"planning_target_offset": (-5.25 if i % 2 else -1.75),
                  "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                 for i in range(90)]
        out = evaluator.lateral_target_chatter(no_ts)
        self.assertEqual(out["verdict"], "insufficient_data", out)
        # 时间戳全相同（span=0）同样不能判 ok
        same_ts = [{"t_demo": 0.0,
                    "planning_target_offset": (-5.25 if i % 2 else -1.75),
                    "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                   for i in range(90)]
        self.assertEqual(evaluator.lateral_target_chatter(same_ts)["verdict"],
                         "insufficient_data")

    def test_fault_still_fails_with_timestamps(self):
        """加了时间戳防护后，真故障仍必须 FAIL（防护不得把门禁挡死）。"""
        evaluator = load_evaluator()
        series = [{"t_demo": i * 0.5,
                   "planning_target_offset": (-5.25 if i % 2 else -1.75),
                   "maneuver_active": False, "speed": 20.0, "lane_width": 3.5}
                  for i in range(90)]
        out = evaluator.lateral_target_chatter(series)
        self.assertEqual(out["verdict"], "fail", out)
        self.assertGreater(out["span_s"], 0.0)


class LateralTargetOffgridTest(unittest.TestCase):
    """2026-10-23 掉头/返程参考系反平行 → 横向目标骑线（lateral_target_offgrid）。

    故障形态：planning 巡航分支写 target = ego_d − llt_offset，该式只在 ref 法向
    与 lanelet 法向**同向**时成立；反平行（双向路返程半幅 / 掉头中段）时误差恰为
    −2·llt_offset → 掉头段 target 扫到 +4.08~+4.22 m，而该路车道中心只有
    ±1.75/±5.25/±8.75/±12.25。

    与 chatter 的关键差别：**本判据必须统计机动帧** —— 掉头段的漂移正是发生在
    机动期，而 chatter 把机动帧全豁免了，结构上看不见。
    """

    def test_passes_on_grid_centers(self):
        """目标恰好落在车道中心（健康）→ ok，不得误报。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": v, "lane_width": 3.5}
                  for v in (-1.75, -5.25, -8.75, -12.25) * 25]
        out = evaluator.lateral_target_offgrid(series)
        self.assertEqual(out["verdict"], "ok", out)
        self.assertEqual(out["offgrid"], 0)
        self.assertAlmostEqual(out["phase_m"], 1.75, places=2)

    def test_two_way_centers_share_phase(self):
        """双向路 +1.75/+5.25 与 -1.75/-5.25 同相位 → 不得误报。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": v, "lane_width": 3.5}
                  for v in (1.75, 5.25, -1.75, -5.25) * 25]
        self.assertEqual(evaluator.lateral_target_offgrid(series)["verdict"], "ok")

    def test_fails_on_offgrid_target(self):
        """故障实测值（掉头段 target 扫到 +4.08 / +2.58 / +3.46…）→ 必须 FAIL。"""
        evaluator = load_evaluator()
        vals = ([-1.75] * 60
                + [4.080, 1.027, 2.582, 3.458, -0.422, -0.267] * 5)
        series = [{"planning_target_offset": v, "lane_width": 3.5} for v in vals]
        out = evaluator.lateral_target_offgrid(series)
        self.assertEqual(out["verdict"], "fail", out)
        self.assertGreater(out["offgrid"], 0)
        self.assertGreater(out["ratio"], evaluator.LATERAL_GRID_MAX_RATIO)
        self.assertAlmostEqual(out["phase_m"], 1.75, places=2)

    def test_counts_maneuver_frames_unlike_chatter(self):
        """掉头/变道帧也要算 —— chatter 全豁免它们，本判据不能。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": (4.080 if i % 3 else -1.75),
                   "lane_width": 3.5, "maneuver_active": True, "speed": 20.0}
                  for i in range(90)]
        self.assertEqual(evaluator.lateral_target_chatter(series)["verdict"],
                         "insufficient_data")
        self.assertEqual(evaluator.lateral_target_offgrid(series)["verdict"],
                         "fail")

    def test_systematic_offset_caught_by_phase_legality(self):
        """全部帧被系统性偏同一个量 → 众数法会被骗，必须靠相位合法性兜住。

        车道中心相对道路参考线只能是半整数倍车道宽 → 相位必为 w/2 或 0。
        众数相位不落在二者之一 = 整套目标都被带偏了（如车道中心公式被改错）。
        """
        evaluator = load_evaluator()
        series = [{"planning_target_offset": 4.08, "lane_width": 3.5}
                  for _ in range(50)]
        out = evaluator.lateral_target_offgrid(series)
        self.assertEqual(out["verdict"], "fail", out)
        self.assertFalse(out["phase_legal"])
        self.assertAlmostEqual(out["phase_m"], 0.58, places=2)

    def test_odd_lane_count_zero_phase_is_legal(self):
        """N 奇双向路相位为 0（整数倍车道宽）→ 合法，不得误报。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": v, "lane_width": 3.5}
                  for v in (0.0, -3.5, -7.0, 3.5) * 15]
        out = evaluator.lateral_target_offgrid(series)
        self.assertEqual(out["verdict"], "ok", out)
        self.assertTrue(out["phase_legal"])

    def test_insufficient_frames(self):
        """样本太少 → insufficient_data（不等于通过）。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": 4.08, "lane_width": 3.5}
                  for _ in range(3)]
        self.assertEqual(evaluator.lateral_target_offgrid(series)["verdict"],
                         "insufficient_data")

    def test_missing_lane_width_is_insufficient(self):
        """lane_width 不可用（<=1.0）→ 无网格基准 → insufficient_data。"""
        evaluator = load_evaluator()
        series = [{"planning_target_offset": 4.08, "lane_width": 0.0}
                  for _ in range(50)]
        self.assertEqual(evaluator.lateral_target_offgrid(series)["verdict"],
                         "insufficient_data")


class BevObservableTruthTest(unittest.TestCase):
    def test_sensor_mode_excludes_behind_ego_and_out_of_fov_targets(self):
        evaluator = load_evaluator()
        ego_m = {"x": 550.0, "y": -1.75, "heading": 0.0}
        truth_obs = [
            {"x": 500.7, "y": -3.98},  # ~49m behind ego (passed pedestrian)
            {"x": 498.0, "y": 1.75},   # ~52m behind ego (oncoming passed car)
        ]
        self.assertEqual(
            evaluator._count_bev_observable_truth(
                truth_obs, ego_m, use_sensor_input=True, fov_deg=120.0, range_m=60.0
            ),
            0,
        )
        self.assertEqual(
            evaluator._count_bev_observable_truth(
                truth_obs, ego_m, use_sensor_input=False, fov_deg=120.0, range_m=60.0
            ),
            2,
        )

    def test_sensor_mode_counts_forward_in_cone_targets(self):
        evaluator = load_evaluator()
        ego_m = {"x": 20.0, "y": -1.75, "heading": 0.0}
        truth_obs = [
            {"x": 52.0, "y": -1.75},
            {"x": 60.0, "y": -5.25},
            {"x": 70.0, "y": -1.75},
        ]
        self.assertEqual(
            evaluator._count_bev_observable_truth(
                truth_obs, ego_m, use_sensor_input=True, fov_deg=120.0, range_m=60.0
            ),
            3,
        )

    def test_sensor_mode_respects_heading_rotation(self):
        evaluator = load_evaluator()
        ego_m = {"x": 100.0, "y": 1.75, "heading": math.pi}
        truth_obs = [
            {"x": 65.0, "y": 1.75},   # 35m ahead in Westbound heading
            {"x": 135.0, "y": 1.75},  # 35m behind ego
        ]
        self.assertEqual(
            evaluator._count_bev_observable_truth(
                truth_obs, ego_m, use_sensor_input=True, fov_deg=120.0, range_m=60.0
            ),
            1,
        )


class ParkToParkEvaluatorTest(unittest.TestCase):
    @staticmethod
    def _make_sample(t_s: float, x: float, y: float, speed: float, z: float = 0.0,
                     active_scenario: str = "LANE_FOLLOW", selected_slot_index=None) -> dict:
        topics = [
            {"topic": "vehicle/state", "freq": 20.0},
            {"topic": "sensor/lidar", "freq": 20.0},
            {"topic": "sensor/gps", "freq": 10.0},
            {"topic": "fusion/localization", "freq": 20.0},
            {"topic": "planning/trajectory", "freq": 10.0},
            {"topic": "control/raw_cmd", "freq": 10.0},
            {"topic": "control/cmd", "freq": 10.0},
        ]
        return {
            "timestamp": t_s,
            "metrics": {
                "topics": topics,
                "vehicle": {"speed": speed, "x": x},
                "scene": {
                    "t_us": int(round(t_s * 1e6)),
                    "ego": {"x": x, "y": y, "z": z, "heading": 0.0, "speed": speed},
                    "obstacles": [],
                },
                "planning_debug": {
                    "active_scenario": active_scenario,
                    "selected_slot_index": selected_slot_index,
                },
            },
            "nodes": [],
        }

    def test_min_active_duration_excludes_stationary_tail(self):
        evaluator = load_evaluator()
        samples = [self._make_sample(float(i), 260.0 + i * 10.0, -1.75, 10.0) for i in range(10)]
        # Append 200 seconds parked at v=0; active duration stays 9s, NOT 209s.
        for j in range(10, 21):
            samples.append(self._make_sample(float(j * 20), 350.0, -1.75, 0.0))

        failures, _, summary = evaluator.score(
            samples,
            ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 10.0, "min_avg_speed_mps": 0.0, "min_active_duration_s": 180.0},
            expected_edges=[],
        )
        self.assertAlmostEqual(summary["active_duration_s"], 9.0, places=2)
        self.assertTrue(any("active driving duration too short" in f for f in failures))

        long_samples = [self._make_sample(float(i * 10), 260.0 + i * 100.0, -1.75, 10.0) for i in range(20)]
        failures_ok, _, summary_ok = evaluator.score(
            long_samples,
            ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 10.0, "min_avg_speed_mps": 0.0, "min_active_duration_s": 180.0},
            expected_edges=[],
        )
        self.assertAlmostEqual(summary_ok["active_duration_s"], 190.0, places=2)
        self.assertFalse(any("active driving duration too short" in f for f in failures_ok))

    def test_expected_slot_index_resolution_and_mismatch(self):
        evaluator = load_evaluator()
        slots = [
            {"id": 0, "x": 3218.0, "y": -3.75, "heading": 1.20},
            {"id": 1, "x": 3226.5, "y": -3.75, "heading": 1.20},
            {"id": 2, "x": 3235.15, "y": -3.75, "heading": 1.20},
        ]
        series = [{"x": 3235.15, "y": -3.75, "heading": 1.20, "speed": 0.0, "selected_slot_index": 2}]
        res_ok = evaluator._evaluate_parking_goal_expectations(
            series,
            {"enabled": True, "x": 0.0, "y": 0.0, "heading": 0.0},
            {"expected_slot_index": 2, "max_pos_err_m": 0.2, "max_heading_err_deg": 2.0},
            parking_slots=slots,
        )
        self.assertEqual(res_ok["selected_slot_index"], 2)
        self.assertEqual(res_ok["failures"], [])

        series_wrong = [{"x": 3235.15, "y": -3.75, "heading": 1.20, "speed": 0.0, "selected_slot_index": 1}]
        res_bad = evaluator._evaluate_parking_goal_expectations(
            series_wrong,
            {"enabled": True, "x": 3235.15, "y": -3.75, "heading": 1.20},
            {"expected_slot_index": 2},
            parking_slots=slots,
        )
        self.assertTrue(any("parking slot selection" in f for f in res_bad["failures"]))

    def test_commute_return_accepts_home_and_the_leg_between(self):
        evaluator = load_evaluator()
        office = {"enabled": True, "x": 3225.5, "y": -6.5, "heading": 1.5708}
        expect = {"max_pos_err_m": 0.45, "max_heading_err_deg": 8.0}
        home = {"commute_return": True, "x": 12.0, "y": -17.3, "heading": 1.5708}
        held = [
            {"x": 3225.5, "y": -6.5, "heading": 1.5708, "speed": 0.0, "selected_slot_index": 2},
            {"x": 12.0, "y": -17.3, "heading": 1.5708, "speed": 0.0, "selected_slot_index": -1},
        ]
        res_home = evaluator._evaluate_parking_goal_expectations(
            held, office, expect, home_slot=home,
        )
        self.assertEqual(res_home["failures"], [])

        driving = [
            {"x": 3225.5, "y": -6.5, "heading": 1.5708, "speed": 0.0, "selected_slot_index": 2},
            {"x": 1800.0, "y": 40.0, "heading": 3.14, "speed": 12.0, "selected_slot_index": -1},
        ]
        res_leg = evaluator._evaluate_parking_goal_expectations(
            driving, office, expect, home_slot=home,
        )
        self.assertEqual(res_leg["failures"], [])

        missed = [{"x": 100.0, "y": 0.0, "heading": 0.0, "speed": 8.0, "selected_slot_index": -1}]
        res_miss = evaluator._evaluate_parking_goal_expectations(
            missed, office, expect, home_slot=home,
        )
        self.assertTrue(any("never stopped at the office" in f for f in res_miss["failures"]))

    def test_park_out_window_exempts_bays_but_catches_midroute_road_departure(self):
        evaluator = load_evaluator()
        p2p_scenario = {
            "park_out": {"enabled": True, "slot_x": 12.0, "slot_y": -6.8, "exit_x": 26.0, "exit_y": -1.75},
            "parking_slots": [{"id": 2, "x": 600.0, "y": -3.75, "heading": 1.20}],
            "parking_goal": {"enabled": True, "x": 600.0, "y": -3.75, "heading": 1.20},
            "road_network": {
                "edges": [
                    {"id": 0, "lanes": 2, "lane_width": 3.5, "speed_limit": 15.0, "nodes": [[0.0, 0.0], [700.0, 0.0]]},
                ]
            },
        }
        # B1 excursion at x=12, y=-6.8 (z=-4.5) is exempted; mid-route x=300..350 at y=-9.0 fails road departure.
        samples = [
            self._make_sample(0.0, 12.0, -6.8, 1.5, z=-4.5, active_scenario="PARK_OUT"),
            self._make_sample(1.0, 200.0, -1.75, 10.0),
        ]
        for k in range(12):
            samples.append(self._make_sample(2.0 + k * 0.5, 250.0 + k * 10.0, -9.0, 10.0))
        samples.append(self._make_sample(10.0, 600.0, -3.75, 0.0, active_scenario="VALET_PARKING", selected_slot_index=2))

        failures, _, _ = evaluator.score(
            samples,
            ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 10.0, "min_avg_speed_mps": 0.0},
            scenario=p2p_scenario,
            expected_edges=[],
        )
        self.assertTrue(any("road departure" in f for f in failures), f"expected road departure, got {failures}")

    def test_green_phase_stop_exempts_pedestrian_yield_but_catches_deadlock(self):
        evaluator = load_evaluator()
        tl_def = [{"id": 0, "x": 100.0, "y_lane": -1.75}]
        scenario = {
            "road_network": {
                "edges": [{"id": 0, "lanes": 2, "lane_width": 3.5, "speed_limit": 15.0, "nodes": [[0.0, 0.0], [200.0, 0.0]]}]
            },
            "traffic_lights": tl_def,
        }

        def make_frame(t, x, speed, with_ped=False):
            s = self._make_sample(t, x, -1.75, speed)
            ents = [{"type": "tl", "scenario_id": 0, "x": 100.0, "y": -1.75, "stop_x": 100.0, "stop_y": -1.75, "state": "green"}]
            if with_ped:
                ents.append({"id": 18, "type": "pedestrian", "x": x + 6.0, "y": -1.5, "z": 0.0, "speed": 1.2})
            s["metrics"]["scene"]["entities"] = ents
            return s

        # Case 1: yielding to pedestrian on crosswalk for 6s during green -> NOT deadlock
        yield_samples = [make_frame(k * 0.5, 95.0, 0.0, with_ped=True) for k in range(14)]
        yield_samples.append(make_frame(7.5, 115.0, 8.0, with_ped=False))
        f_yield, _, m_yield = evaluator.score(
            yield_samples, ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 5.0, "min_avg_speed_mps": 0.0},
            traffic_lights=tl_def, scenario=scenario, expected_edges=[],
        )
        self.assertFalse(any("stuck during green" in f for f in f_yield), f"unexpected deadlock: {f_yield}")
        self.assertEqual(m_yield.get("green_phase_max_stop_s", 0.0), 0.0)

        # Case 2: stopped 6s during green with NO obstacle ahead -> MUST fail stuck during green
        deadlock_samples = [make_frame(k * 0.5, 95.0, 0.0, with_ped=False) for k in range(14)]
        deadlock_samples.append(make_frame(7.5, 115.0, 8.0, with_ped=False))
        f_dead, _, m_dead = evaluator.score(
            deadlock_samples, ROOT / "does-not-exist.log",
            criteria={"min_distance_m": 5.0, "min_avg_speed_mps": 0.0},
            traffic_lights=tl_def, scenario=scenario, expected_edges=[],
        )
        self.assertTrue(any("stuck during green" in f for f in f_dead), f"expected deadlock, got {f_dead}")
        self.assertGreater(m_dead.get("green_phase_max_stop_s", 0.0), 5.0)

    def _npc_samples(self, entity_positions):
        """entity_positions: [(x, y), ...]，id=25 的 NPC 逐样本位置。"""
        return [{
            "timestamp": 1.0 + 0.25 * i,
            "metrics": {
                "topics": [{"topic": "vehicle/state", "freq": 20.0}],
                "vehicle": {"speed": 10.0, "x": 100.0 + 2.5 * i},
                "scene": {
                    "ego": {"x": 100.0 + 2.5 * i, "y": -1.75, "speed": 10.0},
                    "obstacles": [],
                    "entities": [{"id": 25, "type": "car",
                                  "x": ex, "y": ey}],
                },
            },
            "nodes": [],
        } for i, (ex, ey) in enumerate(entity_positions)]

    def test_invariant_detail_lines_carried_into_failure(self):
        # [INV] 明细必须进 failure 字符串（nightly 连红 12 天只见 total=N
        # 的病根），重构吞掉明细时本用例响。
        evaluator = load_evaluator()
        with tempfile.TemporaryDirectory() as td:
            log = Path(td) / "launcher.log"
            log.write_text(
                "[INV] motion_direction cycle=7560 dot=-0.949\n"
                "  FAIL id=218 road=6 lane=1 s=220.0 heading=0.1 lane_h=2.9\n"
                "[INV] summary total=3 scenario=park actors=5 roads=9\n",
                encoding="utf-8")
            failures, _, _ = evaluator.score(
                self._npc_samples([(150.0, 1.75)] * 8), log,
                criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
                scenario_declared=False,
            )
        inv = [f for f in failures if "flowsim invariant failed" in f]
        self.assertEqual(len(inv), 1, failures)
        self.assertIn("total=3", inv[0])
        self.assertIn("motion_direction cycle=7560", inv[0])
        self.assertIn("FAIL id=218 road=6", inv[0])

    def test_npc_motion_spike_warning_carries_argmax(self):
        # 横向跳移 4m/0.25s=16m/s>12 → motion spike，warning 须带
        # argmax id/t/pos 才能归因到 entity。
        evaluator = load_evaluator()
        positions = [(150.0, 1.75)] * 4 + [(150.0, 5.75)] * 4
        _, warnings, _ = evaluator.score(
            self._npc_samples(positions), ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
            scenario_declared=False,
        )
        spike = [w for w in warnings if "npc motion spike" in w]
        self.assertEqual(len(spike), 1, warnings)
        self.assertIn("id=25", spike[0])
        self.assertIn("pos=(150.0,5.8)", spike[0])

    def test_npc_respawn_jump_warning_carries_argmax(self):
        # 纵向跳移 10m/0.25s=40m/s>1.5×限速、横向不动 → respawn jump
        # 分支，同样须带 argmax（与 motion spike 同口径）。
        evaluator = load_evaluator()
        positions = [(150.0, 1.75)] * 4 + [(160.0, 1.75)] * 4
        _, warnings, _ = evaluator.score(
            self._npc_samples(positions), ROOT / "does-not-exist.log",
            criteria={"min_avg_speed_mps": 0.0}, expected_edges=[],
            scenario_declared=False,
        )
        jump = [w for w in warnings if "npc respawn jump" in w]
        self.assertEqual(len(jump), 1, warnings)
        self.assertIn("id=25", jump[0])
        self.assertIn("pos=(160.0,1.8)", jump[0])



class BevShadowFailureTest(unittest.TestCase):
    """Pin bev_shadow_failure morphologies (CI three-red review 2027-01-02).

    Dead branch is ratio-based (>=80% zero over >=3 truth>1 frames);
    tolerance branches compare paired medians. Each failure message
    must name its branch and carry paired-frame evidence.
    """

    def verdict(self, counts, truths):
        evaluator = load_evaluator()
        return evaluator.bev_shadow_failure(counts, truths)

    def test_legit_flake_minority_truth_frames_passes(self):
        # CI flake shape: median count 0, max truth 3, but BEV sees
        # targets on every truth>1 frame.
        truths = [0] * 14 + [1] * 3 + [3] * 3
        counts = [0] * 14 + [1] * 3 + [3] * 3
        self.assertIsNone(self.verdict(counts, truths))

    def test_injected_zero_dense_fails_dead_branch(self):
        msg = self.verdict([0] * 10, [3] * 10)
        self.assertIsNotNone(msg)
        self.assertIn("dead branch", msg)
        self.assertIn("10/10", msg)

    def test_near_dead_single_rescued_frame_still_fails(self):
        # 19 zero + 1 count=1: all() would be rescued, ratio must not.
        msg = self.verdict([0] * 19 + [1], [3] * 20)
        self.assertIsNotNone(msg)
        self.assertIn("dead branch", msg)
        self.assertIn("19/20", msg)

    def test_dead_ratio_boundary_80_percent(self):
        # Exactly 80% zero (16/20) is dead; 75% (15/20) is not, and
        # the surviving frames keep tolerance branches quiet.
        msg = self.verdict([0] * 16 + [3] * 4, [3] * 20)
        self.assertIsNotNone(msg)
        self.assertIn("dead branch", msg)
        self.assertIsNone(self.verdict([0] * 15 + [3] * 5, [3] * 20))

    def test_fewer_than_3_paired_frames_insufficient_evidence(self):
        # 2 truth>1 frames, both zero: no dead verdict (documented
        #口径; standalone injected-zero A/B is the backstop).
        truths = [0] * 18 + [3] * 2
        counts = [0] * 20
        self.assertIsNone(self.verdict(counts, truths))

    def test_large_truth_matching_count_passes(self):
        self.assertIsNone(self.verdict([28] * 10, [30] * 10))

    def test_large_truth_undercount_fails_paired_tolerance(self):
        msg = self.verdict([10] * 10, [30] * 10)
        self.assertIsNotNone(msg)
        self.assertIn("paired tolerance branch", msg)
        self.assertIn("median count 10 vs median truth 30", msg)
        self.assertIn("zero-count 0/10", msg)

    def test_large_truth_minority_frames_not_false_fired(self):
        # Large truth on a minority of frames, BEV tracking it: the
        # old median-vs-max form false-fired here.
        truths = [1] * 17 + [30] * 3
        counts = [2] * 17 + [28] * 3
        self.assertIsNone(self.verdict(counts, truths))

    def test_hallucinated_count_on_empty_frames_fails_global(self):
        msg = self.verdict([20] * 10, [0] * 10)
        self.assertIsNotNone(msg)
        self.assertIn("global tolerance branch", msg)

    def test_static_return_envelope_passes(self):
        # Roadside static returns: count ~7 over zero truth is the
        # measured envelope, inside the +-7 floor.
        self.assertIsNone(self.verdict([7] * 10, [0] * 10))

    def test_empty_samples_no_verdict(self):
        self.assertIsNone(self.verdict([], []))


if __name__ == "__main__":
    unittest.main()
