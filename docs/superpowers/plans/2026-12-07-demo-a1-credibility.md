# A1 demo 口径对齐与可验证证据 — 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 让 demo 的自我描述与实跑配置完全一致（横幅不再硬编码）、把评审关心的硬指标打到终端、删除不可信产物，且**行为零变化**。

**Architecture:** 呈现逻辑抽到一个单一职责的纯 Python 渲染器 `tools/demo_status_panel.py`（`stack` / `status` / `summary` 三个子命令，纯函数、无副作用、只用标准库），`scripts/demo.sh` 只负责调用它；渲染器有 unittest 单测并注册进 ctest。数据来源分两类：**配置事实**来自生效中的 pipeline JSON，**运行事实**来自 `/tmp/flow_topology.json`（monitor 聚合产物）。不改任何节点 C/C++、话题、消息布局、参数语义与 3D 前端。

**Tech Stack:** Bash 3.2+（`scripts/demo.sh`）、Python 3.10+（仅标准库；测试用 unittest（仓库 `tests/` 下既有约定，CI 用 unittest discover 收集））、JSON 配置驱动管线、cJSON/monitor 产出的拓扑快照。

## Global Constraints

- 工作副本 `~/code/kunautodrive`；`~/code/FlowEngine` 是构建沙箱，**禁止改源码**（`SANDBOX-RULE.md`）。本计划的所有构建与运行都在 `~/code/kunautodrive` 内完成（其 `build/lib/` 已有 37 个节点插件 `.so`，demo 可直接起）。
- 分支：`feat/demo-a1-credibility`（从 `main` 切出）；**不 push**，不直接落 main。
- 不改任何 `modules/`、`src/`、`include/` 下的 C/C++ 源码；不改 `msg/`；不改 `tools/flowboard/**`；不改 `config/pipeline.json`（CI 与评估器共用默认）。
- 新增 `config/pipeline_demo.json` 必须显式含 `"profile": "default"`（`ci/gates/topic_contract_check.py:169-175` 的 `infer_profile` 只对 `pipeline.json` / `pipeline_windows.json` 缺省为 default，其余缺省判为 experimental）。
- 终端指标一律取 `/tmp/flow_topology.json`；**不得**自行派生拓扑未导出的量（如 TTC）。
- `GT|SENSOR` 标签取自 pipeline 中 perception 的 `mode` 参数，**不是** `scene.source`（后者是前端渲染数据源开关，见 `monitor_node.c:1819-1821`）。
- `bus max` 取核心链 topic 的 `lat_us` 最大值；**不再**使用 `metrics.latency`（= fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，见 `fusion_node.cpp:659-663`）。
- 提交规范（`CLAUDE.md`）：commit body 的文件数与行数必须与 `git show --stat` 完全一致；重构类改动同一 commit 内物理删除旧文件。
- 运行需 `env -u LD_LIBRARY_PATH`（IDE 注入的旧 libstdc++ 会让二进制启动即报 version not found）。
- python 测试注册方式沿用仓库既有约定：`CMakeLists.txt` 里 `add_test(NAME ... COMMAND ${Python3_EXECUTABLE} <script>)`；测试风格用 **unittest**（`tests/` 下既有 python 测试基本都用 unittest，`tests/test_monitor_http_integrity.py` 是纯脚本除外；CI 的 `python3 -m unittest discover -s tests` 依赖它，且 CI job 不安装 pytest）。
- 任何面向终端的等宽排版必须按**显示宽度**（CJK 全角 2 列）计算，不能按 `len()`；仓库里有现成做法可参照 `tools/driving_test.py:105`。

---

## Task 0: 建分支 + 采集「改前行为基线」

**Files:**
- Create（不入库，仅本地留证）: `/tmp/a1_baseline/demo_evaluator_pre.json`、`/tmp/a1_baseline/topology_pre.json`

**Interfaces:**
- Consumes: 无
- Produces: `/tmp/a1_baseline/` 下的改前行为基线，供 Task 9 做「行为零变化」对比。

- [ ] **Step 1: 建分支**

```bash
cd ~/code/kunautodrive
git checkout -b feat/demo-a1-credibility main
git status -sb
```

Expected: `## feat/demo-a1-credibility...main`（无 upstream，符合预期）。

- [ ] **Step 2: 确认节点插件已构建（demo 能否启动的前置）**

```bash
cd ~/code/kunautodrive
ls build/lib/*.so | wc -l
ls build/lib/libflowsim_node.so build/lib/libperception_node.so build/lib/libcontrol_node.so
```

Expected: 第一行 ≥ 30；第二行列出三个关键插件。若缺失，执行（仓库 handoff §6 的标准构建法）：

```bash
cd ~/code/kunautodrive
cmake -B build/modules/adas_nodes -S modules/adas_nodes -DFLOWENGINE_BUILD="$PWD/build"
cmake --build build/modules/adas_nodes -j"$(nproc)"
```

- [ ] **Step 3: 采集改前行为基线（demo_evaluator 45s）**

```bash
mkdir -p /tmp/a1_baseline
cd ~/code/kunautodrive
python3 ci/evaluators/demo_evaluator.py --duration 45 --interval 0.5 \
  --json-out /tmp/a1_baseline/demo_evaluator_pre.json 2>&1 | tail -30
```

Expected: 评估器输出 PASS/WARN/FAIL 汇总，并写出 `/tmp/a1_baseline/demo_evaluator_pre.json`。
**注意**：评估器会把 `config/pipeline.json` 的 `scenario_file` 临时改成 `scenarios/park_to_park_city.json` 再于收尾还原（跑完 `git status --short` 应为空）；它跑的是**旗舰场景**（600s 全程），45s 切片在"开到车位"这类判据上必然 FAIL —— 基线比较的是**数值**，不是 PASS/FAIL 判定。

- [ ] **Step 4: 留存改前拓扑快照（用于字段核对与渲染单测）**

```bash
cp /tmp/flow_topology.json /tmp/a1_baseline/topology_pre.json
python3 -c "import json;d=json.load(open('/tmp/a1_baseline/topology_pre.json'));print(sorted(d.get('metrics',{}).keys()))"
```

Expected: 打印 metrics 键列表，含 `scene` / `behavior` / `planning_debug` / `control_debug` / `topics` / `bus` / `odd` / `tor` / `degrade` / `safety_evidence`。

---

## Task 1: 新增 `config/pipeline_demo.json`（A3 高阶档落点）

**Files:**
- Create: `config/pipeline_demo.json`

**Interfaces:**
- Consumes: `config/pipeline.json`（内容源）
- Produces: `config/pipeline_demo.json` —— 顶层含 `"profile": "default"`，多一个 `_comment_demo` 键；`processes[]` 与 `pipeline.json` 逐字段等价。

- [ ] **Step 1: 生成新配置文件**

```bash
cd ~/code/kunautodrive
python3 - <<'PY'
import json, collections
cfg = json.load(open("config/pipeline.json"), object_pairs_hook=collections.OrderedDict)
out = collections.OrderedDict()
out["_comment_demo"] = (
    "demo 专用档：A1 阶段与 pipeline.json 行为等价（仅多一个 _comment_demo 键）；"
    "A3 高阶档（sensor 真点云 / LTV MPC / 动态物理）只改本文件，不动 pipeline.json（CI 与评估器共用）。"
)
for k, v in cfg.items():
    if k.startswith("_comment") or k == "_governance":
        continue
    out[k] = v
out["_governance"] = cfg.get("_governance", "")
json.dump(out, open("config/pipeline_demo.json", "w"), indent=2, ensure_ascii=False)
open("config/pipeline_demo.json", "a").write("\n")
PY
head -6 config/pipeline_demo.json
```

Expected: 首键为 `_comment_demo`，随后 `log_file` / `log_level` / ...，文件内含 `"profile": "default"`。

- [ ] **Step 2: 验证语义等价（忽略 `_comment*` / `_governance`）**

```bash
cd ~/code/kunautodrive
python3 - <<'PY'
import json
def strip(d):
    return {k: v for k, v in d.items() if not k.startswith("_")}
a = strip(json.load(open("config/pipeline.json")))
b = strip(json.load(open("config/pipeline_demo.json")))
assert a == b, "pipeline_demo.json 与 pipeline.json 不等价"
assert b.get("profile") == "default", b.get("profile")
print("OK: 语义等价, profile=default")
PY
```

Expected: `OK: 语义等价, profile=default`（断言失败必须先修配置再继续）。

- [ ] **Step 3: 跑三个会自动纳管新配置的闸门**

```bash
cd ~/code/kunautodrive
python3 ci/gates/topic_contract_check.py
python3 ci/gates/sensor_wiring_check.py
python3 ci/gates/model_takeover_boundary_check.py
```

Expected: 三条都 OK；`topic-contract-gate OK (N config(s))` 的 N 比改前 +1。

- [ ] **Step 4: 提交**

```bash
cd ~/code/kunautodrive
git add config/pipeline_demo.json
git commit -m "feat(config): add pipeline_demo.json — demo 专用档（A1 与 pipeline.json 等价）"
git show --stat HEAD | tail -3
```

---

## Task 2: `scripts/demo.sh` 默认改读 demo 档

**Files:**
- Modify: `scripts/demo.sh:209`、`scripts/demo.sh:246`

**Interfaces:**
- Consumes: `config/pipeline_demo.json`（Task 1）
- Produces: demo 默认使用 demo 档；`FLOW_PIPELINE` 仍可覆盖；`--manual` 仍用 `pipeline_manual.json`。

- [ ] **Step 1: 改默认配置路径**

`scripts/demo.sh:209`：

```bash
PIPELINE="${FLOW_PIPELINE:-$ROOT/config/pipeline.json}"
```

改为：

```bash
# 默认用 demo 专用档（A3 高阶档落点）；FLOW_PIPELINE 仍可覆盖。
PIPELINE="${FLOW_PIPELINE:-$ROOT/config/pipeline_demo.json}"
```

`scripts/demo.sh:246`：

```bash
  PIPELINE_ORIG="${FLOW_PIPELINE:-$ROOT/config/pipeline.json}"
```

改为：

```bash
  PIPELINE_ORIG="${FLOW_PIPELINE:-$ROOT/config/pipeline_demo.json}"
```

- [ ] **Step 2: 确认 `--manual` 分支未被牵连**

```bash
cd ~/code/kunautodrive
grep -n "pipeline_manual.json\|pipeline_demo.json\|config/pipeline.json" scripts/demo.sh
```

Expected: `pipeline_manual.json` 出现在 `--manual` 分支（加注释后约 236/243 行）；`pipeline_demo.json` 出现在两个默认点（约 210/247 行）；**不应**再有指向 `config/pipeline.json` 的默认值。

> **Step 1 的注释行是硬要求**：注释行会把它之后的行号整体 +1（默认点 209/246 → 210/247，`--manual` 235/242 → 236/243）。上面的行号是加了注释之后的期望值；若不加注释，Step 1 的"只改两行"与本步的行号期望同时成立，但注释缺失会让后来人看不出"为什么默认换成 demo 档"，所以注释必须写。

- [ ] **Step 3: 跑一次 demo 验证可启动可停（在本工作副本内跑）**

```bash
cd ~/code/kunautodrive
env -u LD_LIBRARY_PATH timeout 240 bash scripts/demo.sh 20 --no-browser 2>&1 | tail -25
```

Expected: 正常起停，出现 `Pipeline Summary` 与 `Cleanup`。若缺插件，回到 Task 0 Step 2 构建。

- [ ] **Step 4: 提交**

```bash
cd ~/code/kunautodrive
git add scripts/demo.sh
git commit -m "feat(demo): default pipeline -> config/pipeline_demo.json"
git show --stat HEAD | tail -3
```

---

## Task 3: 新增渲染器 `tools/demo_status_panel.py` + 单测

**Files:**
- Create: `tools/demo_status_panel.py`
- Create: `tests/test_demo_status_panel.py`
- Modify: `CMakeLists.txt`（注册 ctest）

**Interfaces:**
- Consumes: pipeline JSON（`stack`）、`/tmp/flow_topology.json`（`status`）
- Produces: 命令行接口 `python3 tools/demo_status_panel.py stack <pipeline.json>` 与 `... status <topology.json> <perc_src> [width]`，两者输出都以换行结尾、失败时退出码非 0 且 stderr 有原因。可被 `scripts/demo.sh` 与 CI 的 `python3 -m unittest discover -s tests` 直接调用。

- [ ] **Step 1: 写失败的测试**

Create `tests/test_demo_status_panel.py`：

```python
#!/usr/bin/env python3
"""demo_status_panel 的渲染契约测试（unittest 风格，与 tests/ 下其余 python 测试一致）。

守四件容易被改坏的事：
  1. 栈行盒必须**按配置生成**（感知源、物理模型、MPC 开关都从 pipeline 读），
     不许回退成硬编码文案；盒内各行必须**显示宽度**相等、边框闭合、真实配置值
     不被截断（CJK 是全角，按字符数等宽会让右边框在终端里歪出去）；
  2. 配置里**没声明**的键，标签要写"节点默认"，不许冒充配置写了该键；
  3. 状态行的总线延迟必须取核心链 topic 的 lat_us 最大值（标签 `bus max`），
     **不能**用 metrics.latency（那是 fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，
     会显示成"零延迟"）；宽度不够时按 bus → 安全 → gap 顺序丢尾部。
  4. 显示宽度必须按终端规则算（CJK 全角 2 列），不能按 len() 算。

运行：python3 -m unittest tests.test_demo_status_panel -v
或：  python3 tests/test_demo_status_panel.py
"""

from __future__ import annotations

import importlib.util
import json
import pathlib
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


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行测试确认失败**

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -15
```

Expected: FAIL（`FileNotFoundError` / `No module named demo_status_panel`），因为 `tools/demo_status_panel.py` 还不存在。

- [ ] **Step 3: 写最小实现**

Create `tools/demo_status_panel.py`：

```python
#!/usr/bin/env python3
"""demo_status_panel — demo 终端呈现渲染器（纯函数，无副作用）。

demo.sh 只负责取数与清屏，**所有**"给人看的文案"都在这里渲染，好处：
  1. 横幅/状态行/摘要的字段来源可单测（tests/test_demo_status_panel.py）；
  2. 口径只在一处定义，不会出现"横幅说 MPC 开了、控制日志说没开"。

三个子命令：
  stack   <pipeline.json>                     → 五行栈行盒（含上下边框）
  status  <topology.json> <perc_src> [width]  → 一行实时状态
  summary <topology.json> <perc_src>          → 收尾证据块

口径铁律（改代码前先读）：
  * 感知源标签来自 pipeline 里 perception 的 `mode` 参数，**不是** 拓扑里的
    `scene.source`——后者是前端渲染数据源开关（monitor_node.c:1819-1821），
    默认恒为 ground_truth，与感知是否走真点云无关。
  * 总线延迟取核心链 topic 的 `topics[].lat_us` **最大值**；`metrics.latency` 是
    fusion 的 GPS 路径延迟（fusion_node.cpp:659-663，无 GPS 样本时恒 0），
    拿它当总线延迟会把"没有 GPS 样本"显示成"零延迟"。标签写 `bus max`，
    不写 `p50`——本仓库里 p50 一律指百分位，最大值不能挂 p50 的名字。
  * 拓扑未导出的量（如 TTC）不派生、不显示，宁可少一个字段也不给假数。
  * 配置里没声明的参数，标签写"节点默认"，不冒充配置写了该键。
  * 盒宽按**终端显示宽度**算（中文全角算 2 列），不按字符数——按字符数算会
    让右边框在终端里歪 6~8 列。
"""

from __future__ import annotations

import json
import sys
import unicodedata

CORE_TOPICS = ("vehicle/state", "perception/obstacles", "planning/trajectory", "control/cmd")

# 栈行盒的上边框文案；盒宽自适应，保证各行等宽且真实配置值不被截断。
STACK_TOP_TEXT = "─ FlowSim ─→ Perception ─→ Behavior ─→ Planning ─→ Control "

# 配置里没声明该键时生效的节点默认值（与各节点 param_register 的默认值一致）。
DEFAULTS = {
    ("perception", "mode"): "ground_truth",
    ("control", "ltv_mpc_enable"): 0,
    ("sensor_model", "enable_radar"): 0,
    ("flowsim", "physics_model"): "kinematic",
}


def display_width(text):
    """终端显示宽度：CJK 全角/宽字符算 2 列，其余算 1 列。"""
    return sum(2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
               for ch in text)


def _pad(text, width):
    """按显示宽度右侧补空格，使文本在终端里占满 width 列。"""
    return text + " " * max(0, width - display_width(text))


def _params(cfg, name):
    for proc in cfg.get("processes") or []:
        if proc.get("name") == name:
            raw = proc.get("params")
            if not raw:
                return {}
            try:
                return json.loads(raw)
            except (TypeError, ValueError):
                return {}
    return {}


def _declared(params, key, default):
    """返回 (有效值, 是否由配置声明)。"""
    if key in params:
        return params[key], True
    return default, False


def _num(value, nd=1, dash="--"):
    try:
        return f"{float(value):.{nd}f}"
    except (TypeError, ValueError):
        return dash


def _get(dct, key, dash="--"):
    value = (dct or {}).get(key)
    return dash if value is None else value


def _truthy(value):
    return str(value).lower() in ("1", "true", "yes")


# ── stack：按生效配置生成栈行盒 ─────────────────────────────

def render_stack(cfg):
    """渲染五行栈行盒：上边框 + 三行内容 + 下边框，各行显示宽度相等。

    盒宽自适应（取上边框文案与最长内容行的显示宽度较大值），所以真实配置值
    （physics_model=kinematic、mode=sensor 等）永远不会被截断。
    """
    if not isinstance(cfg, dict):
        raise TypeError("pipeline 顶层必须是对象")

    flow = _params(cfg, "flowsim")
    perc = _params(cfg, "perception")
    ctl = _params(cfg, "control")
    sens = _params(cfg, "sensor_model")

    physics, physics_declared = _declared(flow, "physics_model",
                                           DEFAULTS[("flowsim", "physics_model")])
    mode, mode_declared = _declared(perc, "mode", DEFAULTS[("perception", "mode")])
    mpc_flag, mpc_declared = _declared(ctl, "ltv_mpc_enable",
                                        DEFAULTS[("control", "ltv_mpc_enable")])
    radar, radar_declared = _declared(sens, "enable_radar",
                                       DEFAULTS[("sensor_model", "enable_radar")])

    perc_label = "sensor(DBSCAN)" if str(mode) == "sensor" else "GT(v/state)"
    ctl_label = "LTV-MPC" if _truthy(mpc_flag) else "PID+PD"

    content1 = (f"{str(physics):<12} {perc_label:<15} {'FSM':<8} "
                f"{'Frenet/ST':<12} {ctl_label:<8}")
    content2 = (f"MPC: {'on' if _truthy(mpc_flag) else 'off'} "
                f"({f'ltv_mpc_enable={mpc_flag}' if mpc_declared else '节点默认'})"
                f"   雷达: {'on' if _truthy(radar) else 'off'} "
                f"({f'enable_radar={radar}' if radar_declared else '节点默认'})")
    content3 = (f"物理: {physics} "
                f"({'physics_model' if physics_declared else '节点默认'})"
                f"   感知: {perc_label} ({'mode' if mode_declared else '节点默认'})")

    width = max(display_width(STACK_TOP_TEXT),
                display_width(content1), display_width(content2), display_width(content3))
    return "\n".join([
        "  ┌" + _pad(STACK_TOP_TEXT, width) + "┐",
        "  │" + _pad(content1, width) + "│",
        "  │" + _pad(content2, width) + "│",
        "  │" + _pad(content3, width) + "│",
        "  └" + "─" * width + "┘",
    ])


# ── status：一行实时状态 ────────────────────────────────────

def render_status(topology, perc_src, width=120):
    """把拓扑快照渲染成一行状态；宽度不足时按 bus → 安全 → gap 顺序丢尾部。

    丢完可选字段仍超宽时截断并以 "…" 标注——绝不让终端悄悄折行，
    也不让被截掉的字段看起来还在。
    """
    if not isinstance(topology, dict):
        raise TypeError("topology 顶层必须是对象")

    metrics = topology.get("metrics") or {}
    veh = metrics.get("vehicle") or {}
    beh = metrics.get("behavior") or {}
    plan = metrics.get("planning_debug") or {}
    ctl = metrics.get("control_debug") or {}
    scene = metrics.get("scene") or {}
    odd = metrics.get("odd") or {}
    tor = metrics.get("tor") or {}
    deg = metrics.get("degrade") or {}
    bus = metrics.get("bus") or {}

    core = [
        f"v {_num(veh.get('speed'))}m/s",
        f"beh {_get(beh, 'state')} L{_get(beh, 'committed_lane')}",
        f"perc {len(scene.get('perceived') or [])} {perc_src}",
        f"trk {len(scene.get('perception_entities') or [])}",
        f"pred {len(scene.get('predictions') or [])}",
        f"plan {_get(plan, 'active_scenario')}/{_get(plan, 'n_wp')}wp"
        f" v*{_num(plan.get('command_speed'))}",
        f"ctl {_get(ctl, 'mode')} mpc={'on' if ctl.get('mpc_used') else 'off'}"
        f" cte={_num(ctl.get('lat_error'), 2)}",
    ]
    opt_gap = [f"gap {_num(beh.get('best_gap'))}"]
    opt_safety = [f"odd {'IN' if odd.get('in_odd') else 'OUT'}",
                  f"tor {_get(tor, 'state')}",
                  f"deg{_get(deg, 'level')}"]
    lats = [t.get("lat_us") for t in (metrics.get("topics") or [])
            if t.get("topic") in CORE_TOPICS and isinstance(t.get("lat_us"), (int, float))]
    bus_max = int(max(lats)) if lats else None
    opt_bus = [f"bus max {bus_max}us" if bus_max is not None else "bus max --",
               f"drop {_get(bus, 'dropped')}"]

    # 从最宽到最窄依次尝试：先保留全部，宽度不够再按 bus → 安全 → gap 丢尾部。
    groups = [core + opt_gap + opt_safety + opt_bus,
              core + opt_gap + opt_safety,
              core + opt_gap,
              core]
    out = ""
    for group in groups:
        out = " | ".join(group)
        if len(out) <= width:
            return out
    if width <= 0:
        return ""
    return out[:max(width - 1, 0)] + "…"


# ── CLI ─────────────────────────────────────────────────────

def _main(argv):
    if len(argv) < 3:
        print("usage: demo_status_panel.py {stack|status|summary} <input> [args]",
              file=sys.stderr)
        return 2
    cmd, path = argv[1], argv[2]
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as exc:
        print(f"demo_status_panel: 无法读取 {path}: {exc}", file=sys.stderr)
        return 1
    if not isinstance(data, dict):
        print(f"demo_status_panel: {path} 顶层必须是 JSON 对象", file=sys.stderr)
        return 1
    if cmd == "stack":
        try:
            print(render_stack(data))
        except TypeError as exc:
            print(f"demo_status_panel: {exc}", file=sys.stderr)
            return 1
        return 0
    if cmd == "status":
        perc_src = argv[3] if len(argv) > 3 else "--"
        width = int(argv[4]) if len(argv) > 4 and argv[4].isdigit() else 120
        try:
            print(render_status(data, perc_src, width))
        except TypeError as exc:
            print(f"demo_status_panel: {exc}", file=sys.stderr)
            return 1
        return 0
    print(f"demo_status_panel: 未知子命令 {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(_main(sys.argv))
```

- [ ] **Step 4: 运行测试确认通过**

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -20
```

Expected: 全部 PASS（15 个用例：TestStack 8 + TestStatus 7）。

- [ ] **Step 5: 注册 ctest（沿用仓库既有约定）**

在 `CMakeLists.txt` 里紧跟现有 python 测试注册（搜 `add_test(NAME monitor_http_integrity`，约 1581 行）之后追加：

```cmake
add_test(NAME demo_status_panel
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demo_status_panel.py)
set_tests_properties(demo_status_panel PROPERTIES TIMEOUT 60)
```

- [ ] **Step 6: 重新 configure 并确认 ctest 收得到**

```bash
cd ~/code/kunautodrive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release > /dev/null && \
  ctest --test-dir build --output-on-failure -R demo_status_panel
```

Expected: `1/1 Test #...: demo_status_panel ... Passed`。

- [ ] **Step 7: 提交**

```bash
cd ~/code/kunautodrive
git add tools/demo_status_panel.py tests/test_demo_status_panel.py CMakeLists.txt
git commit -m "feat(tools): add demo_status_panel renderer with unittest coverage"
git show --stat HEAD | tail -5
```

---

## Task 4: `scripts/demo.sh` 接入渲染器（横幅 + 状态栏）

**Files:**
- Modify: `tools/demo_status_panel.py`（新增 public `perception_source(cfg)`；`render_stack` 改用它派生标签）
- Modify: `tests/test_demo_status_panel.py`（新增 `TestPerceptionSource` 1 例）
- Modify: `scripts/demo.sh`（文件头注释第 5 行、栈行区、状态行区）

**Interfaces:**
- Consumes: `tools/demo_status_panel.py`（Task 3）、`$PIPELINE`、`$JSON_FILE`
- Produces: 横幅按配置生成；状态行按拓扑生成；感知源标签只有一个来源（渲染器的 `perception_source`）。

> **本任务的行号以内容为准**：下面给出的行号是计划撰写时的快照，之后文件已漂移
> （实测当前：栈行区 682-685、状态行区 736-753、Summary 段 766-800）。**按代码内容
> 定位替换**，不要按行号盲改。

- [ ] **Step 1: 渲染器新增 `perception_source(cfg)`（感知源标签的唯一来源）**

**为什么先做这一步**：`demo.sh` 要给状态栏一个 `GT|SENSOR` 标签，而横幅里的
`GT(v/state)` / `sensor(DBSCAN)` 也从同一个 `perception.mode` 派生。若在 demo.sh 里
另写一份「读 mode → 映射标签」的解析，就有了两处口径：节点默认值一改，横幅与状态栏
的标签就会打架——这正是 A1 要消灭的病。所以把「mode → 感知源标签」这条规则收进
渲染器，`demo.sh` 只调用，不自己解析。

先写失败的测试（追加到 `tests/test_demo_status_panel.py` 的 `TestStack` 之后）：

```python
class TestPerceptionSource(unittest.TestCase):
    def test_perception_source_derives_tag_from_pipeline_mode(self):
        self.assertEqual("SENSOR",
                         panel.perception_source(_pipeline(perc_mode="sensor")))
        self.assertEqual("GT",
                         panel.perception_source(_pipeline(perc_mode="ground_truth")))
        # 配置没声明 mode 时用节点默认值（ground_truth），不是配置写了它
        self.assertEqual("GT",
                         panel.perception_source(_pipeline(declare_mode=False)))
```

运行测试确认失败：

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -8
```

Expected: FAIL（`AttributeError: module 'demo_status_panel' has no attribute 'perception_source'`）。

在 `tools/demo_status_panel.py` 的 `# ── stack：按生效配置生成栈行盒 ──` 段之前插入：

```python
def perception_source(cfg):
    """感知源标签：GT（ground_truth 直读 vehicle/state）或 SENSOR（真点云）。

    这是感知源标签的**唯一来源**：横幅（render_stack 的 perc_label）与状态栏
    （render_status 的 `perc N GT|SENSOR`）都从这里派生。demo.sh 不自己解析
    `perception.mode`——两处各写一份，节点默认值一改就会漂移。

    取自 pipeline 里 perception 的 `mode` 参数，**不是** 拓扑里的 `scene.source`
    （后者是前端渲染数据源开关，默认恒为 ground_truth）。
    """
    if not isinstance(cfg, dict):
        raise TypeError("pipeline 顶层必须是对象")
    mode, _declared_flag = _declared(_params(cfg, "perception"), "mode",
                                      DEFAULTS[("perception", "mode")])
    return "SENSOR" if str(mode) == "sensor" else "GT"
```

并把 `render_stack` 里的

```python
    perc_label = "sensor(DBSCAN)" if str(mode) == "sensor" else "GT(v/state)"
```

改为

```python
    perc_label = ("sensor(DBSCAN)" if perception_source(cfg) == "SENSOR"
                  else "GT(v/state)")
```

再跑测试确认通过：

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -8
```

Expected: 全部 PASS（16 个用例 = 原有 15 + 新增 1）。

- [ ] **Step 2: 修文件头注释的档位漂移 + 替换栈行区**

**同一步顺带修掉文件头注释的口径漂移**（Task 2 收尾时审阅发现，属 A1 造成的漂移，必须在本任务一并修掉）：`scripts/demo.sh:5` 仍写 `使用 flow_launcher + pipeline.json 启动全链路节点插件。`，而默认档已改成 `config/pipeline_demo.json`。把这一行改成指向 demo 档的表述（并保留 `FLOW_PIPELINE` 可覆盖这一事实），其余文件头内容不动。

然后把栈行区那三行硬编码

```bash
echo "  ┌─ FlowSim ─→ Perception ─→ Behavior ─→ Planning ─→ Control ┐"
echo "  │  dynamics      DBSCAN        SM        Frenet       PID      │"
echo "  └──────────────────────────────────────────────────────────────┘"
echo ""
```

替换为：

```bash
# ── 栈行：按生效配置生成，不硬编码 ──────────────────────────
# 口径铁律：横幅必须与实跑一致。物理/感知/控制标签一律从 pipeline JSON 读；
# MPC 开关读 ltv_mpc_enable（control_node.cpp:1577 的真键，mpc_horizon 是死配置）。
# 感知源标签（GT/SENSOR）由渲染器的 perception_source() 独家给出——demo.sh 不自己
# 解析 perception.mode，否则节点默认值一改，横幅与状态栏的标签就会打架。
PERC_SRC="$(python3 - "$PIPELINE" "$ROOT/tools/demo_status_panel.py" 2>/dev/null <<'PY'
import importlib.util, json, sys
try:
    spec = importlib.util.spec_from_file_location("demo_status_panel", sys.argv[2])
    panel = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(panel)
    cfg = json.load(open(sys.argv[1], encoding="utf-8"))
except Exception:
    raise SystemExit(1)
print(panel.perception_source(cfg))
PY
)" || true
[ -n "$PERC_SRC" ] || PERC_SRC="GT"
# 状态行的宽度预算（修复轮 a4de276d 落地的形式；早先版本把整宽 TERM_COLS 直接
# 传给渲染器，会让状态行超出终端宽而折行 —— 见 spec §4.2 的内容预算口径）
TERM_COLS="$(tput cols 2>/dev/null || echo '')"
case "$TERM_COLS" in ''|*[!0-9]*) TERM_COLS='' ;; esac
_cols_env="${COLUMNS:-}"
case "$_cols_env" in ''|*[!0-9]*) _cols_env='' ;; esac
if [ -n "$_cols_env" ]; then
  if [ -z "$TERM_COLS" ] || [ "$(( 10#$_cols_env ))" -gt "$(( 10#$TERM_COLS ))" ]; then
    TERM_COLS="$_cols_env"
  fi
fi
case "$TERM_COLS" in ''|*[!0-9]*) TERM_COLS=120 ;; esac

# ── 状态行的宽度预算 ────────────────────────────────────────────
# 渲染器只知道自己输出的那段内容有多宽，不知道外面还套着固定前缀和末尾空格；
# 把整行终端宽原样交给它，窄终端下状态行会超出终端宽而折行（spec §4.2
# 「不让终端悄悄折行」），可选字段（mpc=off / bus max）也会被挤掉。
# 所以先把固定开销量出来，只把剩下的宽度交给渲染器。
#
# 开销 = 前缀 + 末尾，按「显示列数」与「UTF-8 字节数」取大者：⏱ 是 3 字节
# 但只占 1 列（East-Asian Ambiguous，本仓库按 1 列计，同 tools/driving_test.py
# 的 _disp_width），取字节数兜底，终端把它当宽字形渲染时也不会超宽。
# 前缀里的 %3ds 至少渲染 3 位数字，但**不截断**：秒数 ≥1000 时前缀多占 1 列
# （显示列 999→13、1000→14、10000→15、100000→16；字节 15/16/17/18）。
# 开销按字节上界 15 预留（真实显示宽 13，余 2 列），所以整行宽在 1000~9999 秒
# 时 ≤ cols−1、10000~99999 秒时 ≤ cols，仅 ≥100000 秒（27.8 小时）才超 1 列。
# demo 默认 15~30 秒，--manual 无限模式到 10000 秒之前也不触发。
STATUS_PREFIX='  ⏱ %3ds  |  '   # 状态行前缀（printf 格式片段）
STATUS_SUFFIX='  '               # 状态行末尾
STATUS_OVERHEAD="$(python3 - "$ROOT/tools/demo_status_panel.py" "$STATUS_PREFIX" "$STATUS_SUFFIX" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("demo_status_panel", sys.argv[1])
panel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(panel)
prefix = sys.argv[2] % 999          # %3ds → 999s（3 位秒数样本；≥1000 秒时前缀更宽）
suffix = sys.argv[3]
def span(text):
    # 显示列数与 UTF-8 字节数取大者
    return max(panel.display_width(text), len(text.encode("utf-8")))
print(span(prefix) + span(suffix))
PY
)" || true
case "$STATUS_OVERHEAD" in ''|*[!0-9]*) STATUS_OVERHEAD=0 ;; esac
if [ "$STATUS_OVERHEAD" -eq 0 ]; then
  # python 不可用时退回同一对字符串的 UTF-8 字节长度（字节数 >= 显示列数，
  # 宁可少显示，也不折行）。只用 bash 内建：LC_ALL=C 下 ${#s} 按字节计，
  # 不依赖 PATH 上的 wc/tr，PATH 坏了也不会把余量退化成 0。
  _pre_rendered="$(printf "$STATUS_PREFIX" 999 2>/dev/null || true)"
  _pre_bytes="$(LC_ALL=C; printf '%s' "${#_pre_rendered}")"
  case "$_pre_bytes" in ''|*[!0-9]*) _pre_bytes=0 ;; esac
  if [ "$_pre_bytes" -eq 0 ]; then
    # printf 也不行时退回未展开 %3ds 的字面量长度（同样 >= 显示列数）。
    _pre_bytes="$(LC_ALL=C; printf '%s' "${#STATUS_PREFIX}")"
    case "$_pre_bytes" in ''|*[!0-9]*) _pre_bytes=0 ;; esac
  fi
  _suf_bytes="$(LC_ALL=C; printf '%s' "${#STATUS_SUFFIX}")"
  case "$_suf_bytes" in ''|*[!0-9]*) _suf_bytes=0 ;; esac
  STATUS_OVERHEAD=$(( _pre_bytes + _suf_bytes ))
fi
# 内容预算 = 终端宽 - 固定开销；窄到 <= 0 时退成 0（渲染器对 width<=0 返回空串，
# 下面已有 "waiting for data..." 兜底），绝不给渲染器负宽度。
STATUS_WIDTH=$(( 10#$TERM_COLS - 10#$STATUS_OVERHEAD ))
if [ "$STATUS_WIDTH" -lt 0 ]; then
  STATUS_WIDTH=0
fi

# 栈行盒（含上下边框）由渲染器整体输出，demo.sh 不再自己拼边框——
# 边框宽度与内容宽度同源，不可能对不齐。
STACK_LINES="$(python3 "$ROOT/tools/demo_status_panel.py" stack "$PIPELINE" 2>/dev/null || true)"
if [ -n "$STACK_LINES" ]; then
  printf '%s\n' "$STACK_LINES"
else
  echo "  (pipeline 读取失败，无法生成栈行；检查 config/pipeline_demo.json)"
fi
echo ""
```

- [ ] **Step 3: 替换状态行区**

把状态行区那整段

```bash
  if [ -f "$JSON_FILE" ]; then
    STATS=$(python3 -c "
import json
with open('$JSON_FILE') as f:
    d=json.load(f)
m=d.get('metrics',{})
b=m.get('bus',{})
l=m.get('latency',{})
v=m.get('vehicle',{})
beh=m.get('behavior',{})
state=beh.get('state','?')
lane=beh.get('committed_lane',-1)
print(f\"pub={b.get('published',0)} del={b.get('delivered',0)} lat={l.get('avg_us',0)}us speed={v.get('speed',0):.1f}m/s beh={state} lane={lane}\")
" 2>/dev/null)
    printf "\r${STATUS_PREFIX}%s${STATUS_SUFFIX}" "$ELAPSED" "$STATS"
  else
    printf "\r${STATUS_PREFIX}waiting for data..." "$ELAPSED"
  fi
```

替换为：

```bash
  if [ -f "$JSON_FILE" ]; then
    # 总线延迟由渲染器从核心链 topic 的 lat_us 取，不再用 metrics.latency
    # （那是 fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，会显示成"零延迟"）。
    STATS=$(python3 "$ROOT/tools/demo_status_panel.py" status "$JSON_FILE" "$PERC_SRC" "$STATUS_WIDTH" 2>/dev/null || true)
    [ -n "$STATS" ] || STATS="waiting for data..."
    printf "\r  ⏱ %3ds  |  %s  " "$ELAPSED" "$STATS"
  else
    printf "\r  ⏱ %3ds  |  waiting for data..." "$ELAPSED"
  fi
```

- [ ] **Step 4: 离线验证渲染器输出（不启动 demo）**

```bash
cd ~/code/kunautodrive
python3 tools/demo_status_panel.py stack config/pipeline_demo.json
python3 tools/demo_status_panel.py status /tmp/a1_baseline/topology_pre.json GT 200
python3 tools/demo_status_panel.py status /tmp/a1_baseline/topology_pre.json GT 70
```

Expected: 第一条输出**五行盒**（上边框 + 三行内容 + 下边框，各行显示宽度相等；内容含 `kinematic` / `GT(v/state)` / `PID+PD` / `MPC: off` 与来源标注）；第二条含 `perc 49 GT`、`trk 50`、`bus max <非零>us`；第三条不含 `bus max`（窄屏降级）。

- [ ] **Step 5: 跑 demo 看横幅与状态栏**

```bash
cd ~/code/kunautodrive
env -u LD_LIBRARY_PATH timeout 240 bash scripts/demo.sh 25 --no-browser 2>&1 | grep -E "FlowSim ─→|⏱" | tail -8
```

Expected: 五行盒显示 `kinematic / GT(v/state) / FSM / Frenet/ST / PID+PD`、`MPC: off (节点默认)` 与来源标注（`config/pipeline_demo.json` 未声明 `control.ltv_mpc_enable`，故标"节点默认"，不冒充配置写了该键）；状态行含 `perc N GT`、`trk N`、`mpc=off`、`bus max ...us`。

注意：`scripts/demo.sh` 开了 `set -e`（第 21 行），渲染器调用必须都有 `|| true` 兜底，
否则渲染器一旦非零退出会把整个 demo 带崩。改完先确认 demo 能真正跑到状态行。

- [ ] **Step 6: 提交**

```bash
cd ~/code/kunautodrive
git add scripts/demo.sh tools/demo_status_panel.py tests/test_demo_status_panel.py
git commit -m "feat(demo): render stack banner and status line via demo_status_panel"
git show --stat HEAD | tail -3
```

---

## Task 5: 收尾证据块（summary 子命令）

**Files:**
- Modify: `tools/demo_status_panel.py`（新增 `render_summary` + `summary` 子命令）
- Modify: `tests/test_demo_status_panel.py`（新增 summary 用例）
- Modify: `scripts/demo.sh`（Summary 段改为调用渲染器；**按内容定位**，行号会因 Task 4 的改动漂移）

**Interfaces:**
- Consumes: `/tmp/flow_topology.json`、`$PERC_SRC`
- Produces: `python3 tools/demo_status_panel.py summary <topology.json> <perc_src>`，输出九段摘要（仿真/定位/感知/行为/规划/控制/安全/车流/总线）。

- [ ] **Step 1: 写失败的测试（追加到 `tests/test_demo_status_panel.py`）**

```python
class TestSummary(unittest.TestCase):
    def test_summary_has_all_sections(self):
        out = panel.render_summary(_topology(), "GT")
        for section in ("Simulation", "Fusion", "Perception", "Behavior",
                        "Planning", "Control", "Safety", "Traffic", "Bus"):
            self.assertIn(section, out)

    def test_summary_lists_zero_frequency_topics_without_judgement(self):
        out = panel.render_summary(_topology(), "GT")
        self.assertIn("sensor/gps", out)
        self.assertIn("零频", out)

    def test_summary_handles_missing_metrics(self):
        out = panel.render_summary({"metrics": {}}, "GT")
        self.assertIn("Simulation", out)
        self.assertTrue("?" in out or "--" in out)
```

（必须是 `unittest.TestCase` 子类：CI 的 `python3 -m unittest discover -s tests`
只收集 TestCase，模块级 `def test_*` 函数不会被收集，等于没写。）

- [ ] **Step 2: 运行测试确认失败**

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -12
```

Expected: FAIL（`AttributeError: module 'demo_status_panel' has no attribute 'render_summary'`）。

- [ ] **Step 3: 实现 `render_summary`**

在 `tools/demo_status_panel.py` 的 `# ── CLI ──` 段之前插入：

```python
# ── summary：收尾证据块 ────────────────────────────────────

def render_summary(topology, perc_src):
    """九段收尾摘要：评审关心什么就给什么，不派生拓扑没有的量。"""
    metrics = topology.get("metrics") or {}
    veh = metrics.get("vehicle") or {}
    loc = metrics.get("localization") or {}
    plan = metrics.get("planning_debug") or {}
    ctl = metrics.get("control_debug") or {}
    beh = metrics.get("behavior") or {}
    bev = metrics.get("bev") or {}
    scene_all = metrics.get("scene") or {}
    ego = scene_all.get("ego") or {}
    odd = metrics.get("odd") or {}
    tor = metrics.get("tor") or {}
    deg = metrics.get("degrade") or {}
    safe = metrics.get("safety_evidence") or {}
    bus = metrics.get("bus") or {}
    density = scene_all.get("traffic_density") or {}
    npc = scene_all.get("npc") or {}

    reasons = loc.get("loc_reasons")
    if isinstance(reasons, (list, tuple)):
        reasons = ", ".join(str(r) for r in reasons)
    loc_reasons = f", reasons={reasons}" if reasons else ""
    zero_freq = [t.get("topic") for t in (metrics.get("topics") or [])
                 if t.get("freq") == 0 and (t.get("subs") or 0) > 0]

    lines = [
        f"  Simulation : {_num(veh.get('speed', ego.get('speed')))} m/s, "
        f"x={_num(ego.get('x', plan.get('ego_x')), 0)}m z={_num(ego.get('z'), 1)}m "
        f"pitch={_num(ego.get('pitch'), 3)}rad roll={_num(ego.get('roll'), 3)}rad",
        f"  Fusion     : {_get(loc, 'loc_mode')} "
        f"(innovation {_num(loc.get('innovation'), 2)}, "
        f"{'trustworthy' if loc.get('loc_trustworthy') else 'degraded'}{loc_reasons})",
        f"  Perception : source={perc_src} "
        f"raw={len(scene_all.get('perceived') or [])} "
        f"tracks={len(scene_all.get('perception_entities') or [])} "
        f"predictions={len(scene_all.get('predictions') or [])} "
        f"(bev shadow {_get(bev, 'count')})",
        f"  Behavior   : {_get(beh, 'state')}, lane {_get(beh, 'committed_lane')}, "
        f"obs {_get(beh, 'obs_count', 0)}, transitions {len(beh.get('history') or [])}",
        f"  Planning   : {_get(plan, 'seq', 0)} cycles, "
        f"{_get(plan, 'active_scenario')}/{_get(plan, 'active_stage')}, "
        f"v*={_num(plan.get('command_speed'))}m/s, {_get(plan, 'n_wp', 0)} wp, "
        f"d={_num(plan.get('ego_d'), 2)}m, swept_hits={_get(plan, 'traj_swept_hits', 0)}",
        f"  Control    : {_get(ctl, 'seq', 0)} cycles, {_get(ctl, 'mode')}, "
        f"mpc={'on' if ctl.get('mpc_used') else 'off'}, "
        f"lat_err={_num(ctl.get('lat_error'), 2)}m, steer={_num(ctl.get('steer'), 3)}, "
        f"throttle={_num(ctl.get('throttle'), 2)}",
        f"  Safety     : degrade L{_get(deg, 'level', 0)} ({_get(deg, 'reason_name')}), "
        f"odd={'IN' if odd.get('in_odd') else 'OUT'}, tor={_get(tor, 'state')}, "
        f"fault={_get(safe.get('fault') or {}, 'id')}",
        f"  Traffic    : entities={len(scene_all.get('entities') or [])} (含 ego/设施), "
        f"spawned={_get(density, 'spawned', 0)}, "
        f"npc_route_spawned={_get(density, 'npc_route_spawned', 0)}, "
        f"lane_changes_completed={_get(npc, 'lane_changes_completed', 0)}",
        f"  Bus        : pub={_get(bus, 'published', 0)} del={_get(bus, 'delivered', 0)} "
        f"drop={_get(bus, 'dropped', 0)}"
        + (f", 零频(有订阅, 原样列出): {', '.join(zero_freq)}" if zero_freq else ""),
    ]
    return "\n".join(lines)
```

并在 `_main` 的 `if cmd == "status":` 之后插入：

```python
    if cmd == "summary":
        perc_src = argv[3] if len(argv) > 3 else "--"
        print(render_summary(data, perc_src))
        return 0
```

- [ ] **Step 4: 运行测试确认通过**

```bash
cd ~/code/kunautodrive
python3 -m unittest tests.test_demo_status_panel -v 2>&1 | tail -12
```

Expected: 全部 PASS（19 个用例 = 现有 16 个 + 新增 3 个 summary）。

- [ ] **Step 5: 替换 demo.sh 的 Summary 段**

把 Summary 段那整块 python heredoc（从 `python3 - "$JSON_FILE" <<'PY' || true` 到该块的 `PY` 行）替换为：

```bash
python3 "$ROOT/tools/demo_status_panel.py" summary "$JSON_FILE" "$PERC_SRC" || true
```

（保留其后的 `echo ""`、`Logs` / `Dashboard` / `Topology` 三行不动。）

- [ ] **Step 6: 离线验证 + 跑 demo**

```bash
cd ~/code/kunautodrive
python3 tools/demo_status_panel.py summary /tmp/a1_baseline/topology_pre.json GT
env -u LD_LIBRARY_PATH timeout 240 bash scripts/demo.sh 25 --no-browser 2>&1 | sed -n '/Pipeline Summary/,/CI Status/p'
```

Expected: 离线输出九段齐全、含 `零频(有订阅, 原样列出): sensor/radar, model_ota/active`
（真实基线拓扑里 freq==0 且有订阅的是这两个；`sensor/gps` 的 freq 是 9.576，**有**数据，
不在零频列表里——单测 fixture 里它才是零频，别把两者混为一谈）；demo 收尾同样输出九段，
且 `Control` 段 `mpc=off`、`Perception` 段 `source=GT`。

- [ ] **Step 7: 提交**

```bash
cd ~/code/kunautodrive
git add tools/demo_status_panel.py tests/test_demo_status_panel.py scripts/demo.sh
git commit -m "feat(demo): render reviewer-oriented teardown summary via demo_status_panel"
git show --stat HEAD | tail -5
```

---

## Task 6: 删除硬编码 benchmark 脚本与报告

**Files:**
- Delete: `tools/run_flowengine_3d_grand_benchmark.py`
- Delete: `runs/flowengine_3d_grand_benchmark_report.json`

**Interfaces:**
- Consumes: 无
- Produces: 仓库中不再存在「硬编码成绩单」；可信口径改为 `artifacts/kad_*.json` + `tools/bench_kad_stanley_baseline_gate.py` / `tools/bench_kad_baseline_cte.py`。

- [ ] **Step 1: 删除前确认无其他引用**

```bash
cd ~/code/kunautodrive
git grep -n "run_flowengine_3d_grand_benchmark\|flowengine_3d_grand_benchmark_report" -- . ':!tools/run_flowengine_3d_grand_benchmark.py' ':!runs/flowengine_3d_grand_benchmark_report.json'
echo "exit=$?"
```

Expected: 无输出（exit=1）。若 CI 或文档有引用，先改引用方再删。

- [ ] **Step 2: 同一 commit 物理删除**

```bash
cd ~/code/kunautodrive
git rm tools/run_flowengine_3d_grand_benchmark.py runs/flowengine_3d_grand_benchmark_report.json
git commit -m "chore(tools): remove hardcoded 3D grand-benchmark script and report"
git show --stat HEAD | tail -6
```

Expected: `--stat` 出现两行 `D`。

- [ ] **Step 3: 确认替代口径仍可用**

```bash
cd ~/code/kunautodrive
python3 tools/bench_kad_stanley_baseline_gate.py --help | head -15
ls -la artifacts/kad_stanley_baseline_gate.json artifacts/kad_baseline_cte.json artifacts/kad_product_suite_cte.json
```

Expected: `--help` 正常打印；三份 artifacts 存在（真实跑出来的 CTE 基线，带 `tip_hash` / `non_claims`）。

---

## Task 7: 删除陈旧 `maps/park_to_park_city.xodr`

**Files:**
- Delete: `maps/park_to_park_city.xodr`

**Interfaces:**
- Consumes: 无
- Produces: 仓库不再入库陈旧 OpenDRIVE 产物；运行时由 `modules/adas_nodes/flowsim_xodr_cache.h` 在**临时目录**重新生成（`flow_temp_path` → `flowsim_<base>.xodr`，不写回 `maps/`）。

- [ ] **Step 1: 确认无读取方**

```bash
cd ~/code/kunautodrive
git grep -n "park_to_park_city\.xodr" -- . ':!maps/park_to_park_city.xodr'
echo "exit=$?"
```

Expected: 无输出。

- [ ] **Step 2: 删除**

```bash
cd ~/code/kunautodrive
git rm maps/park_to_park_city.xodr
git commit -m "chore(maps): drop stale park_to_park_city.xodr (runtime regenerates in temp dir)"
git show --stat HEAD | tail -4
```

- [ ] **Step 3: 验证运行时仍能生成路网**

```bash
cd ~/code/kunautodrive
env -u LD_LIBRARY_PATH timeout 240 bash scripts/demo.sh 20 --no-browser >/tmp/a1_xodr_check.log 2>&1
grep -i "json_to_xodr" /tmp/flow_logs/flowsim.log | head -5
ls -la /tmp/flowsim_park_to_park_city.xodr
```

Expected: flowsim 日志出现 `json_to_xodr: ... → /tmp/flowsim_park_to_park_city.xodr`，临时 xodr 存在。

- [ ] **Step 4: 确认 maps/ 没有被写回**

```bash
cd ~/code/kunautodrive
git status --short maps/
```

Expected: 无输出。

---

## Task 8: 文档口径修正

**Files:**
- Modify: `docs/ALGORITHM_STACK.md`（控制-横向行 + 「模块 × 算法一览」表格下方补一段默认档说明）
- Modify: `docs/BOOK.md`（配置清单"六份"→"七份"，加 `config/pipeline_demo.json`）
- Modify: `CLAUDE.md`（Pipeline profiles 表加 `config/pipeline_demo.json` 一行）
- Modify: `config/pipeline_demo.json`（`_comment_demo` 文案消歧）

**Interfaces:**
- Consumes: 无
- Produces: 文档中的 MPC 开关名与实际 JSON 键一致；文档明示默认档实跑组合。

- [ ] **Step 1: 改键名**

`docs/ALGORITHM_STACK.md` 的「控制-横向」行原文：

```
| 控制-横向 | Stanley + kappa 前馈（默认）；LTV MPC（`use_ltv_mpc` 参数启用，机动模式跳过） | `control_node.cpp` `ltv_mpc.c` | MPC 求解前注入真实 steer 限幅（内外限幅必须一致） |
```

改为：

```
| 控制-横向 | Stanley + kappa 前馈（默认）；LTV MPC（pipeline JSON 键 `ltv_mpc_enable=1` 启用，机动模式跳过；预测步数 `control.mpc_horizon` 恒为 param_registry 默认 60——它**不在** JSON 白名单里，写进配置不生效） | `control_node.cpp` `ltv_mpc.c` | MPC 求解前注入真实 steer 限幅（内外限幅必须一致） |
``````

- [ ] **Step 2: 补「默认档实跑组合」一段**

在 `docs/ALGORITHM_STACK.md` 的「模块 × 算法一览」表格**下方**插入：

```markdown
> **默认档实跑组合（`config/pipeline.json` / `config/pipeline_demo.json`，2026-12）**：物理=运动学自行车（`flowsim.params.physics_model=kinematic`）；感知=ground_truth 直读 `vehicle/state`（**配置未声明** `perception.mode`，取节点默认 `ground_truth`；DBSCAN 仅在 `mode=sensor` 下执行，见 `config/pipeline_sensor.json`）；控制=纵向 PID + 横向级联 PD（**配置未声明** `control.ltv_mpc_enable`，取节点默认 0 → LTV MPC 关闭）；BEV 为影子节点（`bev/obstacles` 无下游消费者）。demo 的横幅/状态栏/收尾摘要由 `tools/demo_status_panel.py` **按上述配置动态生成**，不再硬编码；配置里没声明的键，渲染器标"节点默认"而不冒充配置写了该键。
```

- [ ] **Step 2b: 补齐新增配置后的文档清单（Task 1 审阅提出，必须做）**

`config/pipeline_demo.json` 加入后，仓库里两处配置清单已经过期：

- `docs/BOOK.md` 中把 pipeline 配置集合描述为"六份"并附文件列表的地方（约 151、169 行）：改为七份，并把 `config/pipeline_demo.json` 加进列表，标注用途（demo 专用档，A1 阶段与 `pipeline.json` 等价）。
- `CLAUDE.md` 的 "Pipeline profiles（`config/` 是配置驱动启动的唯一真相源）" 表（约 226-234 行）：加一行 `config/pipeline_demo.json` | `default` | demo 专用档（A1 等价副本，A3 高阶档落点；CI 与评估器仍用 `pipeline.json`）。

改之前先读实际行文，按该文件既有措辞与表格格式改写，不要照抄本条的字面表述。

- [ ] **Step 2c: 消歧 `_comment_demo` 与 `config/pipeline_sensor.json` 的职责**

`config/pipeline_demo.json` 的 `_comment_demo` 里写了 A3 会做"sensor 真点云"，而 `CLAUDE.md` 已把 `config/pipeline_sensor.json` 记录为真点云（sensor 编排）配置。为免两份配置被误认为同一件事：
- 在 `config/pipeline_demo.json` 的 `_comment_demo` 文案里点明它与 `config/pipeline_sensor.json` 的区别（前者是 default profile 的 demo 档，后者是 16 节点的 sensor 编排变体）；
- 在 Step 2b 补的 `CLAUDE.md` 表格行描述里同样点明区别。

- [ ] **Step 3: 跑文档闸门**

```bash
cd ~/code/kunautodrive
python3 ci/gates/book_guard.py --warn-only
git diff --stat
```

Expected: `book_guard` 不因本次改动报错（本轮未动 `docs/book/**`）；`git diff --stat` 恰好四个文件：
`docs/ALGORITHM_STACK.md`、`docs/BOOK.md`、`CLAUDE.md`、`config/pipeline_demo.json`。

- [ ] **Step 4: 提交**

```bash
cd ~/code/kunautodrive
git add docs/ALGORITHM_STACK.md docs/BOOK.md CLAUDE.md config/pipeline_demo.json
git commit -m "docs(algorithms): fix ltv_mpc switch name and state the default-stack truth"
git show --stat HEAD | tail -6
```

---

## Task 9: A1 总验证（行为零变化 + 全闸门）

**Files:**
- Modify: 无（只产出验证记录；若 `artifacts/` 下生成需入库的新文件，单独提交）

**Interfaces:**
- Consumes: Task 0 的 `/tmp/a1_baseline/demo_evaluator_pre.json`
- Produces: 可复述的验证结论。

- [ ] **Step 1: 重测 pack×6（A1 引入的 LOCK 闸门失效，唯一合规出路）**

**必须先做这一步，否则 Step 2 的 `kad_stanley_baseline_gate_check` 必然失败。**

`scripts/demo.sh` 是 `ci/gates/kad_stanley_baseline_gate_check.py:55-70` 的
LOCK_SURFACE。A1 的 Task2（默认档改 pipeline_demo.json）+ Task4（横幅/状态栏接入）
改了 demo.sh，于是闸门报：
`tip_hash 07d30bd2 stale: lock surfaces changed since measure (scripts/demo.sh) —
remeasure required (no greenwash)`。

归属已实测确认：main 相对测量点 07d30bd2 的 LOCK_SURFACES 漂移为空（闸门在 main 上
通过），A1 只改了 LOCK_SURFACES 里的 demo.sh 一个文件 → **失败由 A1 引入**。

闸门语义（`kad_stanley_baseline_gate_check.py:214-238`）：`tip_hash` 必须是 HEAD 的
祖先，且 LOCK_SURFACES 自测量点起未漂移。两条出路里，把 demo.sh 移出 LOCK_SURFACES
等于削弱既有门禁，不采纳；走重测。

**这次重测同时就是 A1「行为零变化」的直接证据** —— 改了 demo.sh 之后 pack×6 仍全 PASS。

```bash
cd ~/code/kunautodrive
FLOW_SKIP_BUILD=1 python3 tools/bench_kad_stanley_baseline_gate.py \
  --out artifacts/kad_stanley_baseline_gate.json
```

Expected: 六个场景（straight_road 45s / curve_road 60s / lane_change_traffic 45s /
r157_cut_in 40s / oncoming 45s / dense_npc 45s）依次 PASS，合计约 5 分钟；
`artifacts/kad_stanley_baseline_gate.json` 的 `tip_hash` 更新为当前 HEAD。

跑完立刻验证闸门转绿：

```bash
cd ~/code/kunautodrive
python3 ci/gates/kad_stanley_baseline_gate_check.py
```

Expected: PASS。

注意：**必须在 Task 5（也改 demo.sh）落地之后再重测**，否则 tip_hash 又会过期。
另外 `artifacts/kad_product_suite_cte.json` 的 tip `d12e0a64` 在 KNOWN_LOCK_TIPS
白名单里，product_suite 闸门不受 demo.sh 漂移影响，**不要**动它。

- [ ] **Step 2: 静态闸门全量**

`lanelet_consistency_check` 有**前置生成步骤**：大地图
`maps/osm_zhengdong/lanelet.osm` 被 `.gitignore:194` 有意忽略（63MB+，不入库），
必须先由 `tools/build_lanelet.sh` 生成。CI 的 lanelet-consistency-gate job
（`.github/workflows/ci.yml:253-260`）就是先生成再跑闸门 —— **照 CI 顺序执行**，
否则闸门会误报 "missing: .../lanelet.osm"（该文件在 main 上同样不存在，非回归）。

```bash
cd ~/code/kunautodrive
bash tools/build_lanelet.sh --quiet          # 前置：生成缺失的 lanelet.osm（约 26s）
for g in kad_product_suite_lock_check kad_stanley_baseline_gate_check topic_contract_check \
         msg_layout_check frame_unit_contract_check virtual_clock_audit sensor_wiring_check \
         zombie_ban_check ci_eigen_check behavior_fsm_check lateral_settle_gate \
         model_takeover_boundary_check lanelet_consistency_check; do
  echo "--- $g"; python3 "ci/gates/$g.py" || echo "FAILED: $g";
done
python3 ci/gates/lane_match_schema_check.py --self-test
python3 ci/gates/book_guard.py --warn-only
```

Expected: 无 `FAILED:` 行。

- [ ] **Step 3: 集成闸门**

```bash
cd ~/code/kunautodrive
python3 ci/gates/plugin_symbol_check.py
python3 ci/gates/determinism_gate.py
python3 ci/gates/npc_multi_route_check.py
python3 ci/gates/plant_determinism_gate.py
ctest --test-dir build --output-on-failure -R demo_status_panel
```

Expected: 全部通过。

- [ ] **Step 4: 行为零变化对比（核心验收）**

```bash
cd ~/code/kunautodrive
python3 ci/evaluators/demo_evaluator.py --duration 45 --interval 0.5 \
  --json-out /tmp/a1_baseline/demo_evaluator_post.json 2>&1 | tail -20
python3 - <<'PY'
import json
pre = json.load(open("/tmp/a1_baseline/demo_evaluator_pre.json"))
post = json.load(open("/tmp/a1_baseline/demo_evaluator_post.json"))
# 评估器 JSON 结构：{result, metrics:{...}, failures, warnings, samples, run}
# 指标在 metrics.* 下；result 是总判定（PASS/FAIL）。
pm, qm = pre.get("metrics") or {}, post.get("metrics") or {}
print("result: pre=%s post=%s" % (pre.get("result"), post.get("result")))

# ── 行为零变化的判据 ────────────────────────────────────────
# 仿真受墙钟 pacing 影响（非确定性），故分三类给容差；result 前后一致是硬判据。
#
# EXACT：计数/布尔/事件类——行为不该变，必须完全相等。
# RATIO ：速率/频率/比率类——相对容差。
# ABS   ：位置/速度/误差类——绝对+相对容差（pacing 噪声）。
#
# 分组的依据是**该指标在多次运行间是否稳定**，不是它"看起来像"什么：
# 三个 recognition_rate_* 长得像比率、也确实按比率分组——它们在 5 次串行运行里
# 取到 0.983/0.992/0.980/0.974/0.973（与代码版本、配置档都无关），
# 放 EXACT 必然误报，故归 RATIO。其余 19 个 EXACT 指标在同样 5 次里逐项稳定。
EXACT = [
    "lane_change_count", "npc_lane_changes_completed", "critical_event_count",
    "red_light_violation", "collision_topic_pub", "blocked", "reached_noa",
    "left_turn_completed", "has_noa_route", "has_traffic_lights",
    "perception_coverage", "lane_match_coverage",
    "safety_evidence_present", "safety_fault_evidence_present",
    "inference_topic_active", "route_lane_active", "worthwhile",
    "behavior_state", "driver_modes_seen",
]
RATIO = {
    "avg_speed_mps": 0.20,
    "max_speed_mps": 0.20,
    "inference_freq_hz": 0.05,
    "bev_obstacles_hz": 0.20,
    "heading_flip_rate_hz": 0.35,
    "perceived_count_avg": 0.20,
    "perceived_track_count": 0.20,
    "traffic_density_spawned": 0.20,
    "npc_route_spawned": 0.20,
    # 识别率是**比率**（recognized/truth），不是计数：仿真受墙钟 pacing 影响，
    # 自车轨迹逐次微差会让感知关联的边界样本判定微差。控制器实测 5 次串行运行
    # （老代码/新代码 × pipeline.json/demo 档 × 复跑）得 0.983 / 0.992 / 0.980 /
    # 0.974 / 0.973 —— 与代码版本、配置档都无关；同期 truth_count_* 恒为
    # 2912/2639/273、samples 恒为 91，差异不来自采样量。
    # 故不能放进 EXACT（要求完全相等必然误报）。观测最大相对偏差 1.73%，
    # 取 5% 相对容差（约 3 倍余量）。
    "recognition_rate_overall": 0.05,
    "recognition_rate_vehicle": 0.05,
    "recognition_rate_vru": 0.05,
}
ABS = {
    "max_lane_error_m": (0.25, 1.0),
    "max_lane_offset_m": (0.25, 1.0),
    "max_abs_llt_offset_m": (0.25, 1.0),
    "min_road_margin_m": (0.30, 2.0),
    "yaw_rate_rms_radps": (0.30, 0.02),
    "max_yaw_rate_radps": (0.30, 0.02),
    "max_npc_speed_mps": (0.30, 3.0),
    "max_npc_lateral_speed_mps": (0.30, 3.0),
    "max_steer_rate_per_s": (0.30, 0.10),
    "steer_rate_rms_per_s": (0.30, 0.02),
    "stagnation_duration_s": (0.30, 5.0),
    "min_ttc_s": (0.30, 0.3),
    "desired_gap_m": (0.30, 3.0),
    "warning_lead_avg_s": (0.30, 3.0),
    "x_delta_m": (0.10, 10.0),
    # steer_flip_rate_hz 的分子是**符号翻转次数**（阈值 0.03 的小整数计数），
    # 45 秒里约 2 次 → 比率的相对容差在分子为 0 时完全失效。
    # 控制器实测 5 次串行运行：0.04295 / 0.04286 / **0** / 0.04241 / 0.04339，
    # 观测波动 100%，远超 RATIO 组 35% 的容差 → 归绝对容差。
    # abs_tol=0.08 覆盖观测波动（余量 84%）；真正的 bang-bang 抖动是 ~9~10 flips/s
    # （评估器自己注释里的量级），比容差大两个数量级，仍会被抓住。
    "steer_flip_rate_hz": (0.30, 0.08),
}

deltas = []

def check(name, ok, detail):
    mark = "OK" if ok else "DELTA!"
    print(f"  [{name}] {detail} {mark}")
    if not ok:
        deltas.append(name)

print("── EXACT（必须完全相等）──")
for k in EXACT:
    a, b = pm.get(k), qm.get(k)
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        check(k, a == b, f"pre={a:.6g} post={b:.6g}")
    elif isinstance(a, (list, dict, str, bool)) or isinstance(b, (list, dict, str, bool)):
        check(k, a == b, f"pre={a!r} post={b!r}")
    else:
        print(f"  [{k}] pre={a!r} post={b!r} (缺项)")

print("── RATIO（相对容差）──")
for k, rel in RATIO.items():
    a, b = pm.get(k), qm.get(k)
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        check(k, abs(a - b) <= rel * max(abs(a), 1e-9), f"pre={a:.6g} post={b:.6g} tol={rel:.0%}")
    else:
        print(f"  [{k}] pre={a!r} post={b!r} (缺项)")

print("── ABS（绝对+相对容差）──")
for k, (rel, abs_tol) in ABS.items():
    a, b = pm.get(k), qm.get(k)
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        tol = max(rel * abs(a), abs_tol)
        check(k, abs(a - b) <= tol, f"pre={a:.6g} post={b:.6g} tol={tol:.4g}")
    else:
        print(f"  [{k}] pre={a!r} post={b!r} (缺项)")

# 其余数值键未列入分组：打印出来供人工核对，不自动判 DELTA（pacing 噪声大）。
covered = set(EXACT) | set(RATIO) | set(ABS)
rest = sorted(k for k, v in pm.items()
              if isinstance(v, (int, float)) and k not in covered)
print(f"── 其余 {len(rest)} 个数值键（未分组，仅供人工核对）──")
for k in rest:
    print(f"  {k:38} pre={pm.get(k)} post={qm.get(k)}")

print()
print(f"DELTA 合计: {len(deltas)}")
if deltas:
    print("  " + ", ".join(deltas))
    print("  → 出现 DELTA 说明可能引入了行为变化，必须回查 Task 2/4/5 是否误改行为路径。")
else:
    print("  → 无 DELTA")
PY
```

Expected: `result` 前后一致（改前基线为 FAIL——45s 切片跑不完 600s 旗舰场景"开到车位"的判据，属预期，**比较的是数值不是判定**）；数值项均 `OK`。若出现 `DELTA!`，说明引入了行为变化，必须回查 Task 2/4/5 是否误改行为路径。

Expected: `DELTA 合计: 0`。容差表覆盖 EXACT(19) + RATIO(12) + ABS(16) = 47 个指标
（评估器 metrics 共 109 键 / 88 数值键；其余 41 个数值键受墙钟 pacing 噪声影响大，
只打印供人工核对，不自动判 DELTA）。若出现 `DELTA!`，说明引入了行为变化，
必须回查 Task 2/4/5 是否误改行为路径。

- [ ] **Step 5: 场景矩阵回归**

```bash
cd ~/code/kunautodrive
python3 ci/evaluators/scenario_regression.py --baseline --workers 1
```

Expected: 全部 PASS，0 回归。

- [ ] **Step 6: 前端门禁（本轮未改前端，仅作回归确认）**

```bash
cd ~/code/kunautodrive
npm run vis:check:all
```

Expected: 全绿。

- [ ] **Step 7: 提交验证产物（若确有新增被跟踪文件）**

```bash
cd ~/code/kunautodrive
git status --short
```

- 有需要入库的 `artifacts/` 新文件时：

```bash
git add artifacts/
git commit -m "chore(artifacts): refresh A1 verification artifacts"
```

- `git status --short` 为空则**不提交**（禁止空提交）。

- [ ] **Step 8: 汇报（写进最终回复，不新建文档）**

汇报须包含：分支名与 commit 列表、静态/集成闸门结果、行为零变化 pre/post 对比表、场景矩阵结果、**以及仍未验证的项**（A2 的 OSM 场景可展示性、A3 的高阶档本轮均未动）。

---

## 自查记录（对照 spec 逐条核对）

- spec §3.1 新增 `pipeline_demo.json` → Task 1 ✅
- spec §3.2 demo.sh 默认改读 demo 档 → Task 2 ✅
- spec §3.3 删除硬编码 benchmark 脚本与报告 → Task 6 ✅
- spec §3.4 删除陈旧 xodr → Task 7 ✅
- spec §3.5 文档口径修正 → Task 8 ✅
- spec §4.1 生成式横幅 → Task 3（`render_stack`）+ Task 4（demo.sh 接入）✅
- spec §4.2 单行状态栏 + 语义约定 + 窄屏降级 → Task 3（`render_status`）+ 单测 + Task 4 ✅
- spec §4.3 收尾证据块九段 → Task 5 ✅
- spec §5 错误处理（缺失显示 `--`、不改退出码）→ `render_*` 的 `_num/_get` 兜底；demo.sh 退出码分支未触碰 ✅
- spec §6 行为零变化 + 闸门全量 + 删除项复核 + 呈现自检 → Task 0（基线）+ Task 9 ✅
- spec §7 风险与回滚（独立 commit 可 revert）→ 每个 Task 独立 commit ✅
- spec §8 A2/A3 验收 → 明确不在本计划范围，Task 9 Step 7 声明未验证 ✅
- spec §9 未决（xodr 删除前复核）→ Task 7 Step 1 ✅
- 实现细化（相对 spec 的补充，非行为变更）：呈现逻辑抽到 `tools/demo_status_panel.py` 并配 **unittest** 测试 + ctest 注册，理由是让「横幅/状态栏口径」可单测；spec 已同步补充说明。等宽排版按**终端显示宽度**计算（CJK 全角 2 列），不按 `len()`。
