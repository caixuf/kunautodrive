# A1 设计：demo 口径对齐与可验证证据

- 日期：2026-12-06
- 范围：**仅呈现层与清障**。不改任何节点 C/C++ 逻辑、不改话题契约、不改消息布局、不改参数语义、不改 3D 前端。
- 工作副本：`~/code/kunautodrive`（`~/code/FlowEngine` 是构建沙箱，禁改源码）
- 路线：A（三段）之第一段。A2（场景与交通流）、A3（算法升档）只在本文件 §8 定验收标准，不在本 spec 实现范围。

---

## 1. 问题与证据

| # | 现象 | 证据 | 对技术评审的影响 |
|---|---|---|---|
| 1 | 横幅与实跑不符 | `scripts/demo.sh:682` 印 `dynamics / DBSCAN / SM / Frenet / PID`；实跑 `physics_model=kinematic`（`config/pipeline.json:88`）；感知默认 `mode=0` 走 ground_truth（`perception_node.cpp:697`，`:483` 注释自述旧路径"制造了『感知在算点云』的假象"）；横向是级联 PD 非教科书 Stanley；实跑 `control_debug.mpc_used=false` | 现场被追问即露馅 |
| 2 | `mpc_horizon` 是死配置 | `control_node.cpp` 的 JSON 白名单不解析 `mpc_horizon`；真开关是 `ltv_mpc_enable`（`:1577`）；registry 默认 60（`:1623`）；全仓无任何 config 开启 | 评审看 config 会以为"关了 MPC"是调参结果 |
| 3 | 硬编码成绩单 | `tools/run_flowengine_3d_grand_benchmark.py:40-49` 帧数/碰撞/AEB 全是字面量，`:33` 调用的 `build/bin/test_flow_adas_real_control` 不存在；`runs/flowengine_3d_grand_benchmark_report.json` 含手写 `"ISO 26262 ASIL-D Compliant"` | 一旦被翻到，直接质疑全部数据可信度 |
| 4 | 陈旧 OpenDRIVE 产物入库 | `maps/park_to_park_city.xodr` 为 14 条路，当前场景 15 条；全仓无读取方（`git grep` 仅 README 提到另一文件 `maps/osm_munich/map.xodr`）；运行时由 `modules/adas_nodes/flowsim_xodr_cache.h` 子进程重新生成 | 评审对照场景与地图会发现不一致 |
| 5 | 状态栏 `lat=0us` 误导 | `metrics.latency` 只取 fusion 延迟（`monitor_node.c:1510-1513`），而 fusion 仅在有 `gps_msg` 时记录样本（`fusion_node.cpp:659-663`）；默认旗舰场景 `sensor/gps` 实测 0Hz → 恒 0。各 topic 真实 p50 在 `metrics.topics[].lat_us`（实测 7~387µs） | 看起来像总线零延迟或取数坏了 |
| 6 | 收尾 Summary 信息缺口 | 只打印 Simulation/Fusion/Planning/Control/Behavior；缺感知源与计数、跟踪/预测、ODD/TOR/降级、NPC 数与变道完成数、频率异常 topic。而 monitor 已在产出这些（`/tmp/flow_topology.json`） | 评审关心的硬指标一个看不到 |
| 7 | 文档键名不一致 | `docs/ALGORITHM_STACK.md:46` 写 `use_ltv_mpc`，实际 JSON 键是 `ltv_mpc_enable` | 按文档改配置不生效 |

## 2. 目标与非目标

**目标**
1. demo 的每一句自我描述都与实跑配置一致，且由配置/运行时数据生成，不再硬编码。
2. 评审关心的关键指标在终端可见，语义明确、来源可查。
3. 删除或修正不可信产物。
4. **行为零变化**：A1 结束时所有行为基线不变。

**非目标**
- 不改任何节点 C/C++（含 perception/control/flowsim/npc_ai）。
- 不改话题、消息、参数语义。
- 不改 `config/pipeline.json`（CI 与评估器共用默认）。
- 不启用任何高阶能力（属 A3）。
- 不改 `tools/flowboard/**`（前端）。

## 3. 改动清单

### 3.1 新增 `config/pipeline_demo.json`
- 内容与 `config/pipeline.json` **等价**（processes / subscribe / publish / qos / params 全部相同），仅文件头注释不同。
- 顶层**必须显式**写 `"profile": "default"`：`ci/gates/topic_contract_check.py:169-175` 的 `infer_profile` 只对 `pipeline.json` / `pipeline_windows.json` 缺省为 default，其余缺省会被判成 `experimental`。
- 闸门纳管已核实（均用 `config/pipeline*.json` glob）：`topic_contract_check.py:303`、`sensor_wiring_check.py:138`、`model_takeover_boundary_check.py:81`。
- 注释写明：A1 阶段与 `pipeline.json` 行为等价；A3 升档只改本文件；CI/评估器继续用 `pipeline.json`。

### 3.2 `scripts/demo.sh`
- 默认 `PIPELINE` 改读 `config/pipeline_demo.json`；保留 `FLOW_PIPELINE` 覆盖与 `--manual`（仍用 `pipeline_manual.json`）。
- 横幅改为生成式（§4.1）。
- 状态栏单行，字段见 §4.2。
- 收尾 Summary 扩为证据块（§4.3）。
- **呈现逻辑的落点**：横幅/状态栏/Summary 三处文案统一抽到单一职责的纯 Python 渲染器 `tools/demo_status_panel.py`（子命令 `stack` / `status` / `summary`，纯函数、无副作用、仅标准库），`scripts/demo.sh` 只负责取数与调用。渲染器拥有整个栈行盒（含边框），各行按**终端显示宽度**等宽自适应（CJK 全角算 2 列，不按 `len()`），真实配置值不会被截断；配置里没声明的键标"节点默认"，不冒充配置写了该键。测试用 **unittest** 风格（`tests/` 下既有 python 测试基本都用 unittest，`tests/test_monitor_http_integrity.py` 是纯脚本除外，CI 的 `python3 -m unittest discover -s tests` 依赖它，且 CI job 不安装 pytest）。理由：口径定义只留一处，且"横幅说开了 / 控制日志说没开"这类漂移能被单测挡住。配套 `tests/test_demo_status_panel.py`（unittest，并按仓库既有约定在 `CMakeLists.txt` 注册为 ctest `demo_status_panel`）。
- **不改**：构建、清理、进程管理、replay、manual、record、端口探测、`PIPELINE_EXITED_EARLY` 与 `exit 4` 语义。

### 3.3 删除 `tools/run_flowengine_3d_grand_benchmark.py` 与 `runs/flowengine_3d_grand_benchmark_report.json`
- 同一 commit 物理删除（CLAUDE.md 重构纪律：不做 `_v2` 并存）。
- 已核实全仓无其他引用（仅脚本自身 `:3`、`:63`）。
- 替代的可信口径：`artifacts/kad_stanley_baseline_gate.json` / `kad_baseline_cte.json` / `kad_product_suite_cte.json`（真实跑 `tools/control_sim.py` + `demo_evaluator`，带 `tip_hash` 与 `non_claims`）。

### 3.4 删除 `maps/park_to_park_city.xodr`
- 依据：tracked 但无读取方；运行时重新生成；`.gitignore:201` 已表达"xodr 不应入库"的意图。
- 实施前再 `git grep` 复核一次；若有工具依赖则改为重新生成而非删除。

### 3.5 文档口径修正
- `docs/ALGORITHM_STACK.md:46`：`use_ltv_mpc` → `ltv_mpc_enable`，并补一句默认档实跑组合（kinematic 物理 / ground_truth 感知 / PID+级联 PD / MPC off）。
- 不动 `docs/book/**`（`book_guard.py` 对行号密度与突变有约束）。

## 4. 呈现规格

### 4.1 横幅（生成式）
数据来源：pipeline JSON 的 `flowsim.params.physics_model`、`perception.params.mode`、`control.params.ltv_mpc_enable`、`sensor_model.params.enable_radar`；运行时取 `control_debug.mpc_used`。示例（默认档）：

```
  ┌─ FlowSim ─→ Perception ─→ Behavior ─→ Planning ─→ Control    ┐
  │kinematic    GT(v/state)     FSM      Frenet/ST    PID+PD     │
  │MPC: off (节点默认)   雷达: off (enable_radar=0)              │
  │物理: kinematic (physics_model)   感知: GT(v/state) (节点默认)│
  └──────────────────────────────────────────────────────────────┘
```

> 盒（含上下边框）由渲染器整体输出，各行按**终端显示宽度**等宽、宽度自适应，真实配置值不会被截断；`demo.sh` 不再自己拼边框。示例按 `config/pipeline_demo.json` 的真实声明情况渲染（该文件**没有**声明 `perception.mode` 与 `control.ltv_mpc_enable`，所以显示"节点默认"）。

### 4.2 单行状态栏

字段顺序固定（便于 diff 与习惯），来源均为 `/tmp/flow_topology.json`：

```
⏱ <t>s | v <vehicle.speed> | beh <behavior.state> L<committed_lane>
  | perc <len(scene.perceived)> <GT|SENSOR> | trk <len(scene.perception_entities)>
  | pred <len(scene.predictions)> | plan <planning_debug.active_scenario>/<n_wp>wp v*<command_speed>
  | ctl <control_debug.mode> mpc=<on|off> cte=<control_debug.lat_error>
  | gap <behavior.best_gap> | odd <IN|OUT> tor <tor.state> deg<degrade.level>
  | bus max <核心链 topics.lat_us 最大值>us drop <bus.dropped>
```

语义约定（必须写进渲染器 `tools/demo_status_panel.py` 的文档字符串/注释，避免下一个人误读）：
- `scene.perceived` = perception_node **原始输出**；`scene.perception_entities` = object_tracker **已确认航迹**；`scene.predictions` = `prediction/tracks` 透传；`scene.entities` / `scene.obstacles` = 仿真真值。依据 `monitor_node.c:2116-2195` 注释。
- `GT|SENSOR` 标签取自 pipeline 的 perception `mode` 参数，**不是** `scene.source`——后者是前端渲染数据源开关（`monitor_node.c:1819-1821`），默认恒为 `ground_truth`，与感知模式无关。
- `bus max` 取核心链（`vehicle/state`、`perception/obstacles`、`planning/trajectory`、`control/cmd`）的 `topics[].lat_us` **最大值**；**不再使用** `metrics.latency`（= fusion GPS 路径延迟，无 GPS 样本时为 0）。标签写 `bus max` 不写 `p50`——本仓库里 p50 一律指百分位，最大值不能挂 p50 的名字。
- **不显示 TTC**：拓扑未导出 TTC 字段（monitor 无 ttc），不自行派生以免误导；安全侧展示 `best_gap` + `odd` / `tor` / `degrade`。
- 窄终端按顺序丢弃尾部可选字段：`bus` → `odd/tor/deg` → `gap`；**内容预算 = 终端宽 − 固定外壳开销**（外壳 = 行首 `⏱ <t>s |` 前缀 + 行尾空格）。渲染器只拿得到**内容预算**：把整行终端宽传给它，状态行会超出终端宽而折行——这正是实现过程中踩到、并在修复轮里修掉的缺陷。终端宽取 `tput cols` 与 `COLUMNS` 的较大者（两者皆无则缺省 120）；逐组丢弃直到放得下；连核心字段仍超宽时截断并以 `…` 标注（不让终端悄悄折行）。
- `bus max` 是**可选组**，窄终端下第一个被丢（见上一条的丢弃顺序）；总线证据不依赖状态行——收尾证据块的 `Bus` 段不受宽度限制、恒显示 `pub/del/drop`，并（有零频 topic 时）列出零频 topic。
- 任一字段缺失或类型不符显示 `--`，不抛异常、不中断循环。

### 4.3 收尾证据块
在现有 Summary 基础上补齐（保留现有 Logs / Dashboard / Topology 行）：

| 段 | 字段 |
|---|---|
| 仿真 | speed、x、z、pitch、roll |
| 定位 | loc_mode、innovation、loc_trustworthy、loc_reasons |
| 感知 | 源（GT/SENSOR）、perceived 数、tracks 数、predictions 数 |
| 行为 | state、committed_lane、history 条数 |
| 规划 | active_scenario / active_stage、command_speed、n_wp、traj_swept_hits |
| 控制 | mode、mpc_used、lat_error、steer、throttle |
| 安全 | safety_evidence.degrade.level / reason、odd.in_odd、tor.state |
| NPC | `len(scene.entities)-1`、`traffic_density.spawned`、`npc.lane_changes_completed` |
| 总线 | published / delivered / dropped；**频率异常 topic 原样列出**（`freq == 0` 且 `subs > 0`），不做判定 |

## 5. 错误处理
- 拓扑 JSON 缺失或解析失败：状态栏退回 `waiting for data...`（保持现状）；Summary 打印"无拓扑数据"，不打印半截空值。
- 字段缺失/类型不符：显示 `--`。
- 不新增任何会改变退出码的分支；`PIPELINE_EXITED_EARLY`、`SKIP_SERVICES` 的 `exit 4` 逻辑保持不变。

## 6. 验证

1. **行为零变化**（A1 的核心验收）：
   - `python3 ci/evaluators/demo_evaluator.py --duration 45 --interval 0.5` 与改前对比；
   - `python3 ci/evaluators/scenario_regression.py --baseline` 0 回归；
   - `python3 ci/gates/determinism_gate.py`；
   - 静态闸门全量（含新 config 的 topic_contract / sensor_wiring / model_takeover_boundary）。
2. **呈现自检**：跑 40s demo，逐字段核对状态栏与 Summary 是否与 `/tmp/flow_topology.json` 一致；核对横幅与 pipeline 参数一致。
3. **删除项复核**：删除后 `git grep` 确认无引用；`bash scripts/demo.sh 20` 仍正常起停。
4. 前端本轮不改，`npm run vis:check:all` 预期绿（仅作回归确认）。

## 7. 风险与回滚

| 风险 | 缓解 |
|---|---|
| `pipeline_demo.json` 与 `pipeline.json` 不等价导致行为变化 | 实施时用 JSON 语义 diff 校验 + 评估器对比；单独 commit 便于 `git revert` |
| 删除 tracked 文件（xodr / benchmark 脚本与报告） | 各自独立 commit，`git revert` 可恢复 |
| 状态栏字段被误读 | 脚本注释 + 本 spec §4.2 语义约定 |
| 横幅生成逻辑引入新 bug | 纯读取 pipeline JSON，失败时回退打印原始参数文本，不影响启动 |

## 8. A2 / A3 验收标准（roadmap，不在本 spec 实现）

**A2 场景与交通流**
- A2-1「OSM 场景可展示」：当前 `scenarios/osm_lujiazui_v2.json` 实测 45s 内 ego ~1 m/s、`lat_err=-7.16m`、control 进 `ROAD_GUARD`、`obs 0`；先定位根因（路线/车道匹配、走廊裁剪、车道 ID 对齐等），再定量化判据。
- A2-2「NPC 行为」：按 CLAUDE.md 的 Python 仿真先行流程，先在 Python 侧验证反应延迟、感知噪声/遮挡、标准 IDM 交互项、路口路权规则（让行标志/环岛）、实线约束，再移植 `npc_ai`；IDM/MOBIL 参数补 JSON 入口（现状 `ai_cfg` 只有 `lane_width` 可从 params 解析，`same_lane_tol` / `look_ahead` 仅是默认值，IDM/MOBIL 全部常量无入口，见 `flowsim_node.cpp:3783-3786` 与 `:3792-3810`）；验收 `npc_multi_route_check.py`、`determinism_gate.py` 与场景基线。

**A3 算法升档**（顺序固定，每步独立验收）
- A3-1 sensor 真点云链：先清 `perception_node` 自造点（24 地面环 + 8×N 点 fakery）并接 `sensor/lidar_points`（`docs/archive/handoff/HANDOFF_2026-09-21.md` §5.2 的 P0）；注意 sensor 模式必须 `GROUND_REMOVE_NONE`，否则 0 聚类（`perception_node.cpp:765`）。
- A3-2 LTV MPC：Python 仿真先行 + 小流量场景验证，**仅进 `config/pipeline_demo.json`**，不动 2026-08-15 的默认裁决（`control_node.cpp:1690`）。
- A3-3 dynamic / pacejka 物理 + 横向增益重整定（`docs/CALIBRATION_GUIDE.md:45-56` 已列三条已知边界）。
- BEV 若仍无消费者，在 demo 中明确标注为影子节点，不作为能力宣称。

## 9. 已核实与未决

**已核实**
- `config/pipeline*.json` 会被 `topic_contract_check.py`、`sensor_wiring_check.py`、`model_takeover_boundary_check.py` 自动纳管；新配置必须显式 `"profile": "default"`。
- `metrics.latency` 只含 fusion 延迟；fusion 仅在有 GPS 样本时记录。
- 拓扑**未导出** TTC；`scene.source` 与感知模式无关。
- 三个待删文件均为 tracked，且 benchmark 脚本与报告无外部引用；`maps/park_to_park_city.xodr` 无读取方。

**未决**
- `maps/park_to_park_city.xodr` 删除前需再做一次 `git grep` 复核（可能存在未纳入本次检索范围的读取方）。
- 状态栏是否落盘 JSON 证据报告：已决定**不做**（保持单行状态栏 + 收尾证据块）。
