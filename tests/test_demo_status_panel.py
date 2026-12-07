#!/usr/bin/env python3
"""demo_status_panel 的渲染契约测试（unittest 风格，与 tests/ 下其余 python 测试一致）。

守五件容易被改坏的事：
  1. 栈行盒必须**按配置生成**（感知源、物理模型、MPC 开关都从 pipeline 读），
     不许回退成硬编码文案；盒内各行必须**显示宽度**相等、边框闭合、真实配置值
     不被截断（CJK 是全角，按字符数等宽会让右边框在终端里歪出去）；
  2. 配置里**没声明**的键，标签要写"节点默认"，不许冒充配置写了该键；
  3. 状态行的总线延迟必须取核心链 topic 的 lat_us 最大值（标签 `bus max`），
     **不能**用 metrics.latency（那是 fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，
     会显示成"零延迟"）；宽度不够时按 bus → 安全 → gap 顺序丢尾部。
  4. 显示宽度必须按终端规则算（CJK 全角 2 列），不能按 len() 算。
  5. 收尾证据块九段的**顺序**与**字段**是契约：重排段序、字段被改名、缺字段
     被凭空造数字（`--` 变 `0`）、零频列表口径放宽、感知源标签回退到
     `scene.source` —— 每一条都得让对应用例变红。

运行：python3 -m unittest tests.test_demo_status_panel -v
或：  python3 tests/test_demo_status_panel.py
"""

from __future__ import annotations

import importlib.util
import json
import pathlib
import re
import unittest
import unicodedata

ROOT = pathlib.Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location(
    "demo_status_panel", ROOT / "tools" / "demo_status_panel.py")
panel = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(panel)


def display_width(text):
    """独立于被测实现，按终端规则算显示宽度（CJK 全角算 2 列）。"""
    return sum(2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
               for ch in text)


def _pipeline(perc_mode="ground_truth", ltv=0, physics="kinematic", radar=0,
              declare_mpc=True, declare_mode=True):
    def params(mapping):
        return json.dumps(mapping)

    perc_params = {"frequency_hz": 10.0}
    if declare_mode:
        perc_params["mode"] = perc_mode
    ctl_params = {"pid_kp": 800.0}
    if declare_mpc:
        ctl_params["ltv_mpc_enable"] = ltv
    return {
        "processes": [
            {"name": "flowsim", "params": params({"physics_model": physics})},
            {"name": "perception", "params": params(perc_params)},
            {"name": "control", "params": params(ctl_params)},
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
        # 零频但**无订阅**（真实拓扑里 sim/collision / model_ota/ab_result 就是
        # 这样）：不该被列进"零频"，用来钉住 subs > 0 那一半过滤条件。
        {"topic": "sim/collision", "lat_us": 0, "freq": 0, "subs": 0},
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
            "localization": {"loc_mode": "GNSS_FUSION", "innovation": 0.22,
                            "loc_trustworthy": True, "loc_reasons": ["ok"]},
            "odd": {"in_odd": True},
            "tor": {"state": "ACTIVE"},
            "degrade": {"level": 0},
            "scene": {"perceived": [{}] * 50, "perception_entities": [{}] * 48,
                      "predictions": [], "entities": [{}] * 40,
                      # 前端渲染数据源开关，真实拓扑里恒为 ground_truth；它与
                      # 感知模式无关，绝不能拿它当感知源标签（spec §4.3）。
                      "source": "ground_truth"},
            "topics": topics,
        }
    }


class TestStack(unittest.TestCase):
    def test_stack_reflects_perception_mode(self):
        out = panel.render_stack(_pipeline(perc_mode="sensor"))
        self.assertIn("sensor(DBSCAN)", out)
        self.assertNotIn("GT(v/state)", out)

    def test_stack_reflects_ground_truth_mode(self):
        self.assertIn("GT(v/state)", panel.render_stack(_pipeline(perc_mode="ground_truth")))

    def test_stack_reflects_mpc_switch(self):
        self.assertNotIn("LTV-MPC", panel.render_stack(_pipeline(ltv=0)))
        self.assertIn("LTV-MPC", panel.render_stack(_pipeline(ltv=1)))

    def test_stack_reflects_physics_model(self):
        self.assertIn("kinematic", panel.render_stack(_pipeline(physics="kinematic")))
        self.assertIn("dynamic", panel.render_stack(_pipeline(physics="dynamic")))

    def test_stack_box_is_closed_and_evenly_widened(self):
        lines = panel.render_stack(_pipeline()).splitlines()
        self.assertEqual(5, len(lines))
        self.assertEqual(1, len(set(display_width(line) for line in lines)))
        self.assertTrue(lines[0].startswith("  ┌") and lines[0].endswith("┐"), lines[0])
        self.assertTrue(lines[-1].startswith("  └") and lines[-1].endswith("┘"), lines[-1])
        for line in lines[1:-1]:
            self.assertTrue(line.startswith("  │") and line.endswith("│"), line)

    def test_stack_box_aligns_in_display_columns_for_cjk_rows(self):
        # 含中文的盒子必须按显示宽度对齐：右竖线的终端列必须一致。
        lines = panel.render_stack(_pipeline()).splitlines()
        columns = []
        for line in lines:
            columns.append(display_width(line[:-1]))
        self.assertEqual(1, len(set(columns)), columns)

    def test_stack_does_not_truncate_real_config_values(self):
        out = panel.render_stack(_pipeline(physics="kinematic_bicycle", ltv=1))
        self.assertIn("kinematic_bicycle", out)
        self.assertIn("LTV-MPC", out)

    def test_stack_marks_declared_vs_default_provenance(self):
        declared = panel.render_stack(_pipeline(declare_mpc=True, ltv=1))
        self.assertIn("ltv_mpc_enable=1", declared)
        undeclared = panel.render_stack(_pipeline(declare_mpc=False))
        self.assertNotIn("ltv_mpc_enable=", undeclared)
        self.assertIn("节点默认", undeclared)


class TestPerceptionSource(unittest.TestCase):
    def test_perception_source_derives_tag_from_pipeline_mode(self):
        self.assertEqual("SENSOR",
                         panel.perception_source(_pipeline(perc_mode="sensor")))
        self.assertEqual("GT",
                         panel.perception_source(_pipeline(perc_mode="ground_truth")))
        # 配置没声明 mode 时用节点默认值（ground_truth），不是配置写了它
        self.assertEqual("GT",
                         panel.perception_source(_pipeline(declare_mode=False)))


class TestStatus(unittest.TestCase):
    def test_status_uses_core_topic_latency_not_fusion_latency(self):
        out = panel.render_status(_topology(latency_avg=0), "GT", 400)
        self.assertIn("bus max 250us", out)
        self.assertNotIn("bus max 0us", out)

    def test_status_shows_perception_source_and_counts(self):
        out = panel.render_status(_topology(), "SENSOR", 400)
        self.assertIn("perc 50 SENSOR", out)
        self.assertIn("trk 48", out)
        self.assertIn("pred 0", out)

    def test_status_drops_optional_tail_when_narrow(self):
        wide = panel.render_status(_topology(), "GT", 400)
        narrow = panel.render_status(_topology(), "GT", len(wide) - 10)
        self.assertIn("bus max", wide)
        self.assertNotIn("bus max", narrow)
        self.assertIn("v 12.3m/s", narrow)

    def test_status_respects_width_when_even_core_exceeds_it(self):
        out = panel.render_status(_topology(), "GT", 70)
        self.assertLessEqual(len(out), 70)
        self.assertTrue(out.endswith("…"), out)

    def test_status_zero_width_returns_empty(self):
        self.assertEqual("", panel.render_status(_topology(), "GT", 0))

    def test_status_handles_missing_fields_without_raising(self):
        out = panel.render_status({"metrics": {}}, "GT", 400)
        self.assertIn("--", out)
        self.assertTrue(out.strip())

    def test_status_reports_mpc_runtime_flag(self):
        topo = _topology()
        topo["metrics"]["control_debug"]["mpc_used"] = True
        self.assertIn("mpc=on", panel.render_status(topo, "GT", 400))


# spec §4.3 的九段顺序：仿真 → 定位 → 感知 → 行为 → 规划 → 控制 → 安全 →
# NPC → 总线
SUMMARY_SECTIONS = ("Simulation", "Fusion", "Perception", "Behavior",
                    "Planning", "Control", "Safety", "Traffic", "Bus")


def _section_label(line):
    """取摘要一行的段标签（形如 "  Simulation : ..."）；不像摘要行则返回 None。"""
    match = re.match(r"^ {2}(\S+)\s+:", line)
    return match.group(1) if match else None


class TestSummary(unittest.TestCase):
    def test_summary_has_all_sections(self):
        # 段名**和顺序**都是契约：只断言"出现过这个字符串"的话，重排九段照样
        # 通过，所以这里断言逐行提取到的段标签序列与 spec §4.3 完全一致。
        out = panel.render_summary(_topology(), "GT")
        labels = [_section_label(line) for line in out.splitlines()]
        self.assertEqual(list(SUMMARY_SECTIONS), labels)

    def test_summary_pins_key_fields_per_section(self):
        # 每段的关键字段都要钉住：只保留段名的话，把某段字段改名/改值照样通过。
        out = panel.render_summary(_topology(), "GT")
        lines = out.splitlines()
        expected = {
            "Simulation": "12.3 m/s",
            "Fusion": "GNSS_FUSION",
            "Perception": "source=GT raw=50 tracks=48 predictions=0",
            "Behavior": "CRUISE, lane 1",
            "Planning": "LaneFollowScenario",
            "Control": "mpc=off",
            "Safety": "tor=ACTIVE",
            "Traffic": "entities=40",
            "Bus": "drop=0",
        }
        for section, needle in expected.items():
            line = next((l for l in lines if _section_label(l) == section), None)
            self.assertIsNotNone(line, f"缺少 {section} 段")
            self.assertIn(needle, line, f"{section} 段缺少字段 {needle!r}：{line!r}")

    def test_summary_lists_zero_frequency_topics_without_judgement(self):
        # 口径 = freq == 0 且 subs > 0（spec §4.3），且**恰好等于**这份集合：
        # 只断言"包含"的话，把过滤条件放宽成"所有 freq==0"照样通过。
        out = panel.render_summary(_topology(), "GT")
        match = re.search(r"零频\(有订阅, 原样列出\):\s*(.*)$", out)
        self.assertIsNotNone(match, out)
        listed = [t.strip() for t in match.group(1).split(",") if t.strip()]
        self.assertEqual(["sensor/gps"], listed)
        # 零频但**无订阅**的 topic 不属于"有订阅"，不该被列进零频清单。
        self.assertNotIn("sim/collision", out)

    def test_summary_handles_missing_metrics(self):
        out = panel.render_summary({"metrics": {}}, "GT")
        self.assertIn("Simulation", out)
        # 缺字段一律 "--"（spec §4.3）：不许凭空造数字，也不许拿 "?" 当占位。
        # _num 取的字段（速度）与 _get 取的字段（lane）各盯一半——两半默认占位
        # 各自被改成 "0" 都得变红。
        self.assertIn("-- m/s", out)
        self.assertNotIn("0 m/s", out)
        self.assertIn("lane --", out)
        self.assertNotIn("lane 0", out)
        self.assertNotIn("?", out)

    def test_summary_perception_source_comes_from_parameter_not_scene_source(self):
        # 夹具里 scene.source = "ground_truth"（前端渲染数据源开关，真实拓扑恒为
        # 它）；感知源标签只能来自 pipeline 的 perception.mode，即 perc_src 参数。
        # 任何从 scene.source 派生的实现都会在这里露馅。
        out = panel.render_summary(_topology(), "SENSOR")
        self.assertIn("source=SENSOR", out)
        self.assertNotIn("source=ground_truth", out)
        out_gt = panel.render_summary(_topology(), "GT")
        self.assertIn("source=GT", out_gt)
        self.assertNotIn("source=ground_truth", out_gt)


if __name__ == "__main__":
    unittest.main()
