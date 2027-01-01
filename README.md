# KunAutoDrive

> **仿真优先的自动驾驶全栈系统**：自研 C11 中间件内核（零拷贝消息总线、共享内存 / 跨机传输、确定性协程调度）+ C++20 协程插件管线，感知—融合—预测—规划—控制算法栈与 6 自由度车辆物理在闭环仿真中真跑，城市级 OSM 车道地图以 3D 数字孪生实时呈现。

**最终目标效果**：在一台个人 PC 上，把自动驾驶中间件的核心问题——确定性调度、零拷贝传输、fail-closed 契约、降级与安全闭环——做完整、做可复现、做可度量：一条命令拉起 21 节点全栈，车位到车位旗舰场景一镜跑完约 391s 入位停稳（偏差约 0.08m），每一次运行可录制、回放、回归评分与故障注入验证。乘用车量产认证不在承诺范围内；当前内置 RC 小车部署 profile。

一条原则贯穿全栈：**契约收紧一律显式失败（fail-closed），不静默降级、不拿旧数据冒充实时**——数据陈旧就标陈旧，传感器丢失就进降级阶梯，配置缺失就在构建期报错。

[![CI](https://github.com/caixuf/kunautodrive/actions/workflows/ci.yml/badge.svg)](https://github.com/caixuf/kunautodrive/actions)
![License](https://img.shields.io/badge/license-MIT-blue)
![C](https://img.shields.io/badge/C-11-555555)
![C++](https://img.shields.io/badge/C++-20-659ad2)
![Three.js](https://img.shields.io/badge/Three.js-r160_PBR-049ef4)

**体量速览**（2027-01-02 于 main `b285e33` 实测）：`src/`+`modules/` C/C++ 143,762 行 · Python 工具链 / 评估器 / 生态桥接 95,255 行 · 手写前端 3D 数字孪生 60,116 行（`tools/flowboard` 下 86 个非 vendor `.js`）；默认管线 **21 节点**（`config/pipeline.json`，单进程动态加载插件；传感器链 / 车端编排各 19 节点）；**27 条**静态与运行时门禁脚本（`ci/gates/`）+ `npm run vis:check:all` 前端门禁链（`tests/` 下 73 个 `*.test.mjs`）+ **98 处** `add_test`（根 `CMakeLists.txt` 80 + `modules/adas_nodes` 16 + `modules/pem` 2，部分按构建选项条件注册）+ **52 个**仿真场景（`scenarios/*.json` 共 53 个文件，含 `suite.json`，其中 36 个 enabled 进回归基线）/ **8 张**高精地图（`maps/*/map.json`）；配套 **7 部 26 章**技术专著（[docs/BOOK.md](docs/BOOK.md)）。

## 实机演示与多场景数字孪生

<!--
  截图约定：docs/screenshots/*.png 全部来自真实仿真运行中的 FlowBoard 渲染（1600x900 16:9，单张 < 1.2MB），
  2026-12-22 于 v1.0.0 及高架中段拓扑代码真跑 park_to_park_city / npc_cutin / urban_challenge / wet_road_evasion 场景截取，
  严禁使用占位图或伪造遥测。FlowBoard 独占整页模式截取（1600x900），真机 GPU 渲染效果以本地运行为准。
-->

<p align="center">
  <img src="docs/screenshots/dashboard_3d.png" alt="KunAutoDrive 全栈实时 3D 驾驶舱" width="100%">
</p>
<p align="center">
  <sub><b>FlowBoard 实时驾驶舱</b>（旗舰场景 <code>park_to_park_city</code> 高架中段巡航，56km/h）：规划走廊、小地图与驾驶态势 HUD 同屏（<code>http://localhost:8800</code>，独占整页模式）。</sub>
</p>

<table>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/scene_city_avenue.png" alt="城市大道跟车与建筑群" width="100%"><br>
      <sub><b>城市大道跟车</b>（<code>urban_challenge</code>）<br>渠化大道、3D 建筑群与行道树，自车跟随前车行驶，BEV 影子感知计数进 HUD</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/scene_sr_perception.png" alt="SR 世界模型：感知框与多模态预测" width="100%"><br>
      <sub><b>SR 世界模型：感知与预测走廊</b>（<code>npc_cutin</code>）<br>前车 3D 感知框与速度标注、规划走廊，BEV 影子感知计数进 HUD</sub>
    </td>
  </tr>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/scene_viaduct_interchange.png" alt="高架主线中段匝道汇入" width="100%"><br>
      <sub><b>高架中段汇入</b>（<code>park_to_park_city</code>，55km/h）<br>主线贯通两端出画、匝道汇入/分流都在中段；Jersey 防撞墙、真实比例桥墩与加速车道渐变段程序化建模</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/scene_valet_weather.png" alt="湿滑路面低附着避险" width="100%"><br>
      <sub><b>湿滑路面低附着避险</b>（<code>wet_road_evasion</code>）<br>HUD 显示 <code>μ = 0.35</code> 局部摩擦区，6 自由度姿态与载荷转移参与控制</sub>
    </td>
  </tr>
</table>

## 先看这里

| 你想做什么 | 从这里开始 |
|---|---|
| 一键跑起 21 节点全栈仿真与 3D 驾驶舱 | [快速开始](#快速开始) |
| 看系统分层与数据流 | [架构](#架构) |
| 读技术方案：中间件、算法栈、仿真、数字孪生、数据闭环 | [技术方案](#技术方案) |
| 看与 CyberRT 的同层对标（弱项明说） | [与 CyberRT 的关系](#与-cyberrt-的关系同层同题不同量级) |
| 看 17 模块地图与质量账（放行≠达标） | [17 模块地图与质量账](#17-模块地图与质量账) |
| 了解 SAE L3 安全闭环（ODD / TOR / MRM / 故障注入 / EDR / R157） | [L3 安全闭环](#l3-安全闭环) |
| 用键盘接管车辆、诊断轮向 / 车灯 / 动力学 | [游戏诊断模式](#游戏诊断模式) |
| 部署到 RC 小车或 Windows 原生环境 | [车辆部署](#车辆部署) |
| 记录并分析 PEM 车端数据 | [PEM 数据闭环](#pem-数据闭环) |
| 升级 / 混部前核对行为变化 | [行为变化清单](#行为变化清单升级必读) |
| 修改算法 / 前端并执行门禁回归 | [验证与 CI](#验证与-ci) |
| 系统性阅读架构与 26 章专著 | [技术专著](#技术专著与实战教程book) · [核心文档](#核心技术文档) |

## 快速开始

前置：Linux / WSL2（CMake、GCC 11+、Python 3；Windows 原生见[车辆部署](#车辆部署)）。构建时 flowcoro 优先取同级目录 `../flowcoro`，否则按锁定版本 `86ac4b37` 从 GitHub 拉取（需要网络）。

```bash
git clone https://github.com/caixuf/kunautodrive.git
cd kunautodrive

# 一键构建并启动 21 节点默认仿真（默认加载旗舰场景 park_to_park_city，600s 车位到车位全链路）；浏览器打开 http://localhost:8800
bash scripts/demo.sh

# CI / 无头环境指定场景与时长运行（30 秒）
bash scripts/demo.sh --scenario scenarios/straight_road.json --no-browser 30
```

预期输出（2027-01-02 于 main `b285e33`、家里 WSL 真跑复核）：构建 + 30 秒无头演示全程约 1 分 40 秒，退出码 0；日志依次出现 `Build complete`、`Pipeline running`、`Dashboard at http://localhost:8800`，结束打印 `Pipeline Summary`（仿真 / 融合 / 感知 / 行为 / 规划 / 控制 / 安全 / 总线计数）与 `Demo Complete`。

运行后可通过浏览器访问三大前端入口（统一复用同一套 `tools/flowboard/js/vis/` 3D 引擎）：
- **实时全栈驾驶舱**：`http://localhost:8800`（连接实时管线、21 节点拓扑、小地图、参数热调与接管诊断）
- **52 场景离线展厅**：`http://localhost:8800/tools/flowboard/showcase.html`（无需后端算力即可秒切全部 52 个场景并自由切换光照/雨雾天气）
- **OSM 高精大图预览器**：`http://localhost:8800/tools/flowboard/map_preview.html?map=osm_lujiazui_v2&route=main`（支持 `osm_lujiazui_v2`、`osm_munich`、`beijing_guomao`、`osm_zhengdong` 等 8 张地图）

常用运行与调试命令：

```bash
bash scripts/demo.sh --scenario scenarios/valet_parking.json --no-browser 30   # Hybrid A* 代客泊车
bash scripts/demo.sh --scenario scenarios/wet_road_evasion.json --no-browser 30 # 湿滑路面摩擦区避险
bash scripts/demo.sh --record                                                   # 录制 Bag v2 / MCAP
bash scripts/demo.sh --multi                                                    # 多进程 POSIX SHM 模式
./build/bin/flowctl list                                                        # 查看运行中节点与 Topic
./build/bin/flowctl param set control.k_vy 0.40                                 # 运行时热重载控制参数
```

## 架构

系统分五层：中间件内核提供通信与执行地基，协程管线层把节点组织成插件管线，仿真层既是被控对象也是验证场，算法栈在管线节点里闭环，工具链层把全栈状态实时呈现并沉淀为可回放、可训练、可回归的资产。控制指令回到 flowsim 形成闭环——这是仿真优先的卖点。

```mermaid
flowchart TB
    subgraph TOOLS["工具链层"]
        FB["FlowBoard 3D 数字孪生"]
        FM["flowmond 监控"]
        FR["flowrec 录制回放"]
    end
    subgraph ALGO["算法栈层 · 21 节点管线"]
        PER["感知 BEV/推理"] --> FUS["融合定位"] --> PRED["预测"] --> PLAN["行为/规划"] --> CTRL["控制/安全仲裁"]
    end
    subgraph SIM["仿真层"]
        FS["flowsim 世界 · 6DOF 物理"]
        SC["场景/地图加载"]
        FI["故障注入/降级阶梯"]
    end
    subgraph PIPE["协程管线层"]
        FC["flowcoro C++20 协程插件"]
        PT["periodic_tick 绝对网格"]
        JR["JitterRecorder"]
    end
    subgraph KERNEL["中间件内核层 · C11"]
        SCH["M:N 调度器 classic/choreo · tick 1ms"]
        BUS["message bus 同进程"]
        SHM["SHM arena 零拷贝 · epoch 防陈旧"]
        TCP["跨机 TCP + discovery（未真机验证）"]
        SM["状态机/健康/安全证据"]
    end
    FS -->|"vehicle/state · road/geometry · sim/tick"| PER
    CTRL -->|"control/cmd 闭环"| FS
    SC --> FS
    FI -.-> FUS
    ALGO <-->|"topic + QoS 契约"| BUS
    BUS --- SHM --- TCP
    FC --> SCH
    PT --> FC
    JR -.-> SCH
    SM -.->|"fail-closed"| CTRL
    FB -.->|"scene/frame"| FS
    FM -.-> BUS
    FR -.-> BUS
```

| 层级 | 关键模块与能力 |
|---|---|
| **工具链层** | FlowBoard 3D 孪生、`flowmond` 监控、`flowrec` 录制回放、27 条 CI 门禁、52 场景回归 |
| **算法栈层** | 感知（BEV/推理）→ 融合定位 → 预测 → 行为/规划 → 控制/安全仲裁；PEM/OTA 学习节点 |
| **仿真层** | `flowsim` 6-DOF 物理、场景/地图加载（OSM/Lanelet2/XODR）、故障注入与降级阶梯 |
| **协程管线层** | `flowcoro` C++20 协程插件、periodic_tick 绝对网格、JitterRecorder、节点插件宿主 |
| **中间件内核层（C11）** | M:N 调度器（classic/choreo、tick 1ms、配额/预算记账）、message bus、SHM arena 零拷贝（epoch）、跨机 TCP+discovery、状态机/健康/安全证据、配置/参数注册表 |

详细架构见 [算法栈全景](docs/ALGORITHM_STACK.md)、[管线架构](docs/PIPELINE_ARCHITECTURE.md)、[可视化架构](docs/VISUALIZATION_ARCHITECTURE.md)、[监控架构](docs/MONITORING_ARCHITECTURE.md) 与 [数据闭环](docs/DATA_CLOSED_LOOP.md)。

## 技术方案

### 中间件：C11 零拷贝内核 + C++20 协程插件

地基是自研的、零第三方中间件依赖的 C11 内核，C++20 只做节点外壳：

- **零拷贝消息总线** `message_bus`：进程内发布 / 订阅走共享内存 arena 与引用计数，订阅者拿到的是同一份数据的视图而不是拷贝；代际（epoch）校验保证上一轮运行的残留段不会被新进程当作实时数据读走。
- **统一传输层** `transport`：同一套 Topic 语义可跑在进程内 local、POSIX 共享内存（多进程）与跨机紧凑帧 TCP 三种载体上，三档自动路由，节点代码不感知部署形态。跨机服务发现带签名鉴权（与数据面共用预共享密钥、域分离签名），未配钥或签名不符直接拒绝组网，不静默裸奔。跨机真机验证未做，见[残差与路线图](#残差与路线图)。
- **调度与时钟** `scheduler` / `clock_service`：M:N 协程调度器（N worker × M coroutine），classic / choreo 双模式（默认管线 choreo、tick 1000µs），带 RateControl、LatencyTracker（P50/P99）、ResourceQuota 与 dispatch budget 过载记账（LOW 任务超预算跳一次调度，NORMAL 以上永不 shed）；参数经注册中心热重载（`flowctl param set`），改控制增益不用重启管线。
- **确定性周期执行**：周期节点锚定 periodic_tick 绝对网格（Skip miss 策略，miss 显式计数），空闲等待走 idle_wait_hint（有活立刻 tick，否则睡到 timer deadline 与 1ms 较早者），JitterRecorder 记录周期迟到分布。实测见下表。
- **协程插件管线**：节点以动态库插件形式加载（`NodePlugin`），C++20 栈无关协程 `FlowCoro` 让节点用顺序代码写异步等待；反射式状态机管理节点生命周期，健康心跳与降级状态统一上报。
- **监控守护进程** `flowmond`：单二进制汇聚拓扑、遥测与场景数据，经 HTTP + SSE 推给前端；数据新鲜度是契约的一部分——未确认或延迟的数据显式标为陈旧，宁可显示 `--` 也不拿旧值冒充实时。
- 原生支持 **Linux** 与 **Windows（MinGW-w64）**；IDL 定义消息线格式，C 结构体与线格式逐字节对齐并有门禁锁定。QNX 不在当前平台承诺内（未验）。

**调度确定性实测**（每行注明改造前后与场景；复跑入口为对应场景的 `scripts/demo.sh` 与仓内评估器）：

| 数字 | 口径 |
|---|---|
| 20Hz 周期节点漂移 +616~663ms → ~0 | periodic_tick 绝对网格改造前后，七个周期节点（2026-12-22，PR #120） |
| heartbeat late p50 0.605 → 0.078ms（−87%） | flowcoro pin `aaac885e`→`86ac4b37` 升级 AB，车位到车位场景（2026-12-22） |
| flowsim 实际帧率 59.04 → 60.00Hz | 同上 AB，漂移 −1.6% → 0 |
| 上下文切换 −68%、管线 CPU −8.4% | 同上 AB，600s 评估窗 |
| 周期节点 idle CPU −75% | periodic_tick 落地后（2026-12-22） |
| lock-step 重复运行 60=60 一致 | 确定性重复运行一致性，一次验证（2026-12-21） |

诚实边界：heartbeat p99 在 AB 中受机器并行负载抖动影响（B 组 1.87–3.75ms vs A 组 1.34ms），不宣称 p99 改善；p99/p999 抖动直方图与 deadline miss 率长跑数据还没测，列在[路线图](#残差与路线图)第一位。

### 感知—融合—预测

传感器模型先把世界变成数据：16 线 3D LiDAR 几何投影（FOV 裁剪、视线遮挡、高斯测距噪声、3D 旋转包围盒）、毫米波雷达与 GPS / IMU。感知有两条链，**分开标注、不混讲**：

- **真值链（默认管线）**：感知节点直读仿真真值，用于规划 / 控制回归——召回率恒高是真值链的性质，不冒充感知能力。
- **传感器链**（`config/pipeline_sensor.json`）：DBSCAN 点云聚类 + 车道线三次多项式拟合走真实传感器数据；纯 C 实现的 `CenterPoint-Lite` BEV 卷积检测头（6 通道 `[6, 88, 88]` BEV 特征栅格，零外部推理库依赖）以**影子节点**并行运行、独立评测，不进控制回路。影子评测口径：召回 98.82%、位置 MAE 0.21m，PyTorch / ONNX / 纯 C 三端最大绝对误差 `3.81e-5`；BEV 推理已接通 OpenMP（17.99→3.82ms/帧，约 4.7×，输出逐位一致）。

跟踪与预测在两条链之上共用：64 槽 Kuhn-Munkres 匈牙利全局最优关联 + EKF 多目标跟踪（32 目标高噪声漏检下 0 丢槽、ID 切换下降 70.1%）；Frenet 坐标系三模态意图预测（保持车道 / 切入 / 让行减速）输出未来 5s 轨迹包络，切入模态经 ST 图注入速度规划，提前约 1.5s 柔和预减速，而不是等目标压线才急刹。融合层 EKF 做 GPS + IMU 定位与时间对齐，带多径异常门控与航位推算交叉校验；**任一关键传感器单丢必须触发降级**，不带病满血运行。

### 规划—控制

行为层是 8 状态有限状态机（巡航 / 跟车 / 左右变道 / 停车 / 让行 / 掉头 / 紧急），只决定「做什么」；轨迹与速度的唯一权威是规划层，控制层纯跟随、安全层只限幅不改任务性指令——三层职责由跨模块约束与门禁锁定。

- **场景化规划** `ScenarioManager`：巡航跟车 / 变道走 Frenet 横向轨迹 + 90×101 DP 的 ST 图速度规划（红灯墙、动态障碍占据、曲率限速统一进 DP）；开放空间泊车走 Hybrid A* + Reeds-Shepp 解析末端，生成 64 点保换挡尖点的前进 / 倒车轨迹，终态位置误差 < 0.25m、航向误差 < 3°。
- **控制**：纵向 PID + ACC 跟车；横向默认 Stanley + 曲率前馈，LTV MPC 为可选路径（默认关闭，需在管线 JSON 显式 `ltv_mpc_enable=1`，求解失败自动回退 Stanley）；`ManeuverTracker` 以弧长推进 + D/R 挡位状态机闭环泊车与掉头机动。
- **扩散精修（可选，默认关）**：锚定截断扩散小规划器对规则轨迹做去噪精修（参数 planning.diffusion_gain 默认 0），偏离与速度比双钳、起终点不变、不可行逐点回退规则轨迹。
- 学习模型只做**影子建议**：模型输出被规则值区间与置信度门夹住，置信度不足即回退规则主干，模型永远不是唯一权威。

### 安全与降级

安全不是规划的附属品，而是独立一层：`safety_control` 以 FlowCoro 协程做 TTC 安全闸门（前车 / 迎头 / 行人 / 横向交叉沿车头方向投影）与紧急制动；其上是 SAE L3 闭环——ODD 实时监控 → TOR 接管请求倒计时 → MRM 最小风险机动真停，遥测缺失判 `INCONCLUSIVE` 而非伪 `PASS`。降级是单调阶梯（L1 / L2 / L3 只进不退、需条件满足才恢复），多节点心跳表与看门狗超时保护；6 类故障注入（定位 / 感知 / 规划丢失、指令超时、GPS 单源退化、全源丢失）每类都有可观测的降级证据并由 CI 门禁锁定。细节见 [L3 安全闭环](#l3-安全闭环)。

### 仿真：6 自由度物理 + 场景 / 地图资产

`flowsim` 是被控对象，只执行指令不做驾驶决策：运动学自行车与 Pacejka 动力学可选，二阶弹簧阻尼簧载悬架给出俯仰 / 侧倾姿态，纵向载荷转移、道路坡度重力分量、局部路面摩擦区（湿滑 `μ=0.35`、结冰）都参与积分；NPC 交通流用 IDM 跟车 + MOBIL 变道 + 多 OD 路线分配，行人沿路推进。道路几何与车道定位查询走 esmini RoadManager（OpenDRIVE 语义），场景以 JSON 描述（52 个场景、36 个进回归基线），地图资产 8 张（含陆家嘴、慕尼黑、国贸、郑东等 OSM 车道级大图）。地图可导出 OpenDRIVE 1.4（三维高程 / 超高 / 路面摩擦材质）与 Lanelet2，并有静态兼容性与几何一致性门禁；CARLA 双向联合仿真桥与 Foxglove WebSocket 桥接生态工具。

### 3D 数字孪生：FlowBoard

前端是手写的 Three.js r160 PBR 引擎（86 个非 vendor `.js`、约 6.0 万行），与后端经 `metrics.scene` 场景契约对接，同一套引擎支撑实时驾驶舱、52 场景离线展厅与 OSM 大图预览器三个入口：

- **自车**：小米 SU7 meshopt 模型，主销转向与簧载俯仰 / 侧倾联动；转向、刹车直接驱动模型自带灯组（无外贴灯条），游戏诊断模式可逐项核对轮向 / 车灯 / 动力学。
- **SR 世界模型**：3D 感知框、LiDAR 轮廓扫描点、单批次多模态预测轨迹、加塞警示纹与小地图，把算法栈的内部状态变成可看的画面。
- **城市与高架程序化建模**：OSM 车道级路网（8m 物理尺度沥青纹理、路缘石 / 人行道、渠化路口、建筑群）；高架 / 匝道含 Jersey 折面防撞墙、锤头墩与盖梁、桥下影带、伸缩缝、墙顶灯杆、匝道曲率驱动超高。桥面高程以几何节点为单一真相源，追随相机按自车高程平滑跟随，下匝道不钻桥底。
- **诚实口径**：无头软件渲染（SwiftShader）下帧率约 3.9fps（优化前 1.1fps、帧 p50 700→167ms）是 CPU 光栅化下限，真 GPU 帧率以本机浏览器实测为准，不拿软件档冒充真机。

### 数据闭环

每一次运行都可沉淀：Bag（事故复盘权威格式）/ MCAP 录制与回放，旧格式回放须显式放行、默认拒绝静默降级；PEM 双流车端遥测（系统资源 / Topic 吞吐 / 健康心跳 / 降级事件 + 定位里程 / L3 安全事件）带 CRC、关键事件强制 `fsync`、滚动切片与配额清理。学习侧是影子推理 → DAgger 自我对弈回灌 → PPO 的训练链，ONNX 导出带等价性门禁，模型经影子评估与 promote 门禁后才进 OTA 通道；全程模型不接管控制权威（见规划—控制）。

## 与 CyberRT 的关系：同层同题，不同量级

KunAutoDrive 的中间件层与百度 Apollo 的 CyberRT 是同一层的东西，解的是同一组问题：用户态协程调度（classic/choreo 双模式）、同进程总线 / 跨进程共享内存零拷贝 / 跨机传输三档自动路由、组件化节点与声明式管线、监控与录制回放工具链。CyberRT 是工业级运行时，服务真实车辆与庞大生态；KunAutoDrive 是仿真优先的单人全栈系统，量级和生态不在一个档次，这一点不装。

差别在取舍。KunAutoDrive 把仿真闭环做进中间件同仓：flowsim 世界、52 个场景、3D 数字孪生与感知—融合—预测—规划—控制算法栈在同一条管线里真跑；契约一律 fail-closed 并进 CI 门禁（陈旧数据显式标记、共享内存 arena 带 epoch 拒绝旧 incarnation、topic 发布者存在性构建期检查）；调度确定性给可复跑的数字——20Hz 周期节点漂移从 +616~663ms 压到 ~0，heartbeat late p50 0.605→0.078ms，lock-step 重复运行 60=60 一致。

没做到的也明说：跨机传输是自研 TCP 而非 DDS 标准生态且未做跨机真机验证，QNX 不在当前平台承诺内，p99/p999 抖动与 deadline miss 率的长跑数据还没测，17 个后端模块里 2 个是 8.9 放行而非 9.0 达标（见[质量账](#17-模块地图与质量账)）。对标 CyberRT 是为了把问题对齐，不是宣称量级对齐；本项目的数字只与自身改造前后对比，不与 CyberRT 的宣称值跨口径比较。

## 17 模块地图与质量账

质量不靠自评：后端按职责切 17 个模块，每模块两席独立专家评审（架构 / 状态机 + 可靠性 / 安全；内部评审口径），**每席 ≥9.0 才算达标，作者不自评、复评换人**。2026-12-18 至 12-20 逐个打磨并全量合入 main，结果 **15/17 两席 9.0/9.0 真达标**，**⑫ 与 ⑰ 两席 8.9/8.9，是维护者放行而非达标**。**放行与达标分开标**，是这份账的规矩。

| # | 模块 | 两席分数 | 状态 |
|---|---|---|---|
| ① | IPC / 共享内存 / message_bus | 9.0 / 9.0 | 达标 |
| ② | 调度 / 任务 / 协程 / 时钟 | 9.0 / 9.0 | 达标 |
| ③ | 状态机 / 健康 / 降级 / 安全证据 | 9.0 / 9.0 | 达标 |
| ④ | 跨机传输 / 发现 / 序列化 / 消息契约 | 9.0 / 9.0 | 达标 |
| ⑤ | 配置 / 参数 / 注册中心 | 9.0 / 9.0 | 达标 |
| ⑥ | 节点插件宿主 / 启动器 | 9.0 / 9.0 | 达标 |
| ⑦ | 监控 / 可观测性 | 9.0 / 9.0 | 达标 |
| ⑧ | 录制 / 回放 | 9.0 / 9.0 | 达标 |
| ⑨ | 场景 / 地图加载 | 9.0 / 9.0 | 达标 |
| ⑩ | flowsim 世界 | 9.0 / 9.0 | 达标 |
| ⑪ | 感知 | 9.0 / 9.0 | 达标 |
| ⑫ | 融合 / 定位 / 预测 | 8.9 / 8.9 | **放行（非达标）**：评估判据容忍组合放大，真根治需容忍总量聚合 |
| ⑬ | 规划 / 行为 | 9.0 / 9.0 | 达标 |
| ⑭ | 控制 / 执行 / 安全仲裁 | 9.0 / 9.0 | 达标 |
| ⑮ | 算法库 | 9.0 / 9.0 | 达标 |
| ⑯ | PEM / OTA / 学习平台节点 | 9.0 / 9.0 | 达标 |
| ⑰ | 构建 / CI 门禁 / 评估器 | 8.9 / 8.9 | **放行（非达标）**：门禁 shell 文法残口，真根治需真 shell 解析器 |

前端 31 个组件同口径评审：27 个两席 9.0 真达标、4 个放行（HUD/HMI 工程席 8.9，训练/运维控制台体验席 8.9）。合并波终局实测（2026-12-20）：35 场景回归、CTest 74/74、插件 17/17、门禁 43/43、ASAN 绿，CI 双绿。

**旗舰演示**：车位到车位场景 `park_to_park_city`——B1 车位泊出 → 坡道 / ETC → 路口信号灯 → 高架巡航（含下匝道）→ 城市道路 → 寻位 → 倒车入位，全程一镜自然跑（不分段重生、不传送）约 391s 入位停稳，入位偏差约 0.08m；室外段速度 13–15m/s、高架段最高约 20m/s。一键复现：`bash scripts/demo.sh`（默认即该场景）。

**前端性能**：软件渲染（无头 SwiftShader）下三项修复（探针关 MSAA、生产关 shader 程序日志检查、low/ultra 档隐藏装饰实例）使帧率 1.1→3.9fps、帧 p50 700→167ms；真 GPU 帧率以本机浏览器实测为准，软件档约 4fps 是 CPU 光栅化下限，不代表真机。感知 BEV CNN 已真接通 OpenMP（17.99→3.82ms/帧，约 4.7×，输出逐位一致）。

## L3 安全闭环

项目在中间件与算法栈之上构建了完整的 SAE L3 安全闭环，全部由带反向故障注入校验的 CI 门禁锁定：

| 能力 | 内容 | 验证门禁 |
|------|------|------|
| ODD / TOR / MRM | 运行设计域实时监控 → 接管请求倒计时 → 最小风险机动（MRM 真停；遥测缺失判 `INCONCLUSIVE` 而非伪 `PASS`） | `ctest -R tor_mrm_sim` + `l3_odd_exit_*` 场景 |
| 6 类故障注入 | 定位丢失 / 感知丢失 / 规划丢失 / 原始指令超时 / GPS 单源退化 / 全源丢失，每类具备可观测降级证据 | `ci/gates/fault_inject_gate.py`（6/6） |
| 降级阶梯 + 看门狗 | L1/L2/L3 单调降级、多节点心跳表与超时保护 | `ctest -R safety_fault_evidence` |
| 定位冗余校验 | GPS 多径异常门控与航位推算交叉一致性检验（含 5s GPS 断流盲算验证），单源瞬断不误触发全链路瘫痪 | `tools/localization_integrity_sim.py --run-all` |
| 传感器线格式契约 | 16 线 LiDAR 与毫米波雷达量程/FOV/径向速度模型，IDL 线格式与 C 结构体逐字节对齐 | `ctest -R "adas_nodes_logic\|new_module"` |
| EDR 法规事件黑匣子 | L3 关键事件（激活/退出/TOR/MRM/ODD 退出/碰撞）带 CRC + `fsync` 落盘 PEM | `ci/gates/l3_edr_gate.py` |
| UN R157 (ALKS) 场景集 | 旁车切入/切出/前车急刹/施工区收窄/传感器失效等法规场景矩阵 | `scenario_regression.py --baseline`（`scenarios/suite.json` 中 36 个 enabled 场景） |

历史疑难根因沉淀见 [故障模式表](docs/FAILURE_MODES.md)（「现象 → 根因 → 代码位置」），安全论据见 [L3 Safety Case](docs/SAFETY_CASE_L3.md) 与 [L3 Roadmap](docs/ROADMAP_L3.md)。

## 游戏诊断模式

运行 demo 后，点击 FlowBoard 左上角的 **🎮 接管车辆**：

- 使用 `WASD` 或方向键直接控制车辆，`R` 键切换 `D ↔ R` 挡位；再次点击即可平顺交还自动驾驶。
- 游戏 HUD 内支持一键或快捷键（`L/Q/E/H`）切换近光灯、左/右转向灯与双闪，`S/↓` 或空格测试刹车灯联动。
- 实时对比转向输入、前轮主销转角、车身航向与实际速度矢量偏差，快速定位物理积分或航位推算问题。
- 偏离道路时点击**回到车道**，将自车安全复位至最近车道中心线。

仿真统一遵循右手 ENU 约定：`steer > 0` 为左转（heading / y 增大），`steer < 0` 为右转。

## 车辆部署

| Profile | 配置文件 | 用途 |
|---|---|---|
| `simulation` | `config/pipeline.json`（21 节点） / `config/pipeline_sensor.json`（19 节点） | 默认闭环仿真、传感器链路验证与 3D 驾驶舱开发 |
| `rc_car` | `config/pipeline_car.json`（19 节点） | 面向 GPS/IMU/激光雷达/PWM 或 SocketCAN 执行器的 RC 小车实车模板 |

打包可部署产物：

```bash
bash scripts/deploy.sh --package
```

接线、执行器标定与上车前核查见 [RC 小车硬件清单](docs/RC_CAR_HARDWARE_CHECKLIST.md)。

### Windows 原生运行

支持 Windows 原生单进程插件管线（CMake + Ninja + WinLibs MinGW-w64 GCC 11+ + Python）：

```powershell
git clone https://github.com/caixuf/kunautodrive.git
cd kunautodrive
git submodule update --init --depth 1 third_party/esmini
powershell -ExecutionPolicy Bypass -File scripts\demo.ps1 -Duration 30
```

详见 [硬件部署指南](docs/HARDWARE_DEPLOYMENT.md)（Linux → Windows 交叉编译工具链位于 `cmake/mingw-w64-x86_64.cmake`）。

## PEM 数据闭环

`config/pipeline_car.json` 的 production 模式自动启用双流 PEM 车端持久化遥测：

- `monitor_node`：记录系统资源、Topic 吞吐/延迟、健康心跳与降级事件。
- `pem_collector_node`：通过 `FlowCoro` 异步采集定位里程、行驶时长、区域迁移与 L3 安全事件。

两条流均内置 CRC 校验、关键事件强制 `fsync`、按时间/体积滚动切片与目录配额清理：

```bash
python3 tools/pem_dump.py /tmp/kunautodrive_pem_*.pem
python3 tools/pem_dump.py --jsonl --type business /tmp/kunautodrive_pem_business_*.pem
env -u LD_LIBRARY_PATH ctest --test-dir build --output-on-failure -R pem_runtime_smoke
```

## 残差与路线图

登记在账、未达标或未验证的事项，不藏：

| 事项 | 状态 | 下一步 |
|---|---|---|
| ⑫ 融合 8.9 放行 | 评估判据容忍组合放大 | 容忍总量聚合后换人复评冲 9.0 |
| ⑰ 构建门禁 8.9 放行 | shell 文法拼写组合残口 | 接入真 shell 解析器后换人复评冲 9.0 |
| 前端 4 组件放行 | HUD/HMI 工程席 8.9；训练/运维控制台体验席 8.9、真训练/回灌未真跑 | 补 layout-gate 扫描器绕过类、真跑训练回灌、真 GPU 目视 |
| p99/p999 抖动与 deadline miss 率 | 未长跑实测 | JitterRecorder 长跑采样（旗舰+高负载场景各 ≥30min），报告入仓 |
| 确定性重复性 | lock-step 60=60 一次验证 | 同场景连跑 ≥10 次比对关键话题哈希，进回归门禁 |
| 跨机传输 | 自研 TCP + 签名发现已实现，未跨机真机验证 | 双机最小管线测吞吐/延迟/断线重连 |
| QNX | 未验 | 不在当前平台承诺内 |
| 真 GPU 帧率 | 软件渲染下限已测，真机待目视 | 本机浏览器实测后回填数字 |
| 高负载场景 flake | `urban_challenge` 高负载偶发失败，安静时 3/3 过 | 根因定位或隔离登记 |

## 行为变化清单（升级必读）

以下为 2026-12 质量评审合入的行为 / 契约变化，升级与混部前逐项核对：

| 变化 | 影响与处置 |
|---|---|
| **跨机服务发现签名** | 与数据面复用同一 PSK（env `FLOW_NET_AUTH_PSK`，16–128 字符，fail-closed）、域分离签名；**混部即分区**，全队必须同升级、同配钥 |
| **调度 ABI** | `TASK_BASE_ABI_VERSION 2→3`、`NODE_PLUGIN_API_VERSION 3→4`；**仓外插件必须重编** |
| **感知线格式** | `ObstacleList` 新线格式（6688B）；与跨机 / 记录 / 融合同批**全仓重编**，真值 BEV 健康信号合法缺席需配 `expect_*=0` |
| **记录双格式** | bag 为事故复盘权威、MCAP 不双写；**旧 bag 回放须显式 `--replay-allow-legacy`**，默认 strict 拒绝降级 |
| **frenet fail-closed** | Eigen 在场但 frenet 库缺失时 configure 期 FATAL，不再静默降级成 fallback 速度剖面；唯一放行口 `-DFLOWENGINE_ALLOW_NO_EIGEN=ON`（非支持的运行时路径） |
| **融合降级判据** | lidar 单丢必须降级（fail-closed），不再带病满血运行 |
| **demo.sh 端口** | foxglove 桥默认端口 8765→**18765**（`FLOW_FOXGLOVE_PORT` 可覆盖）；启动清理按进程身份校验，只杀自家残留 |
| **出生落点** | `--start-s` 未给 `start_d` 时落最内侧本向车道中心，不再压双黄线 |
| **周期执行网格**（2026-12-22，PR #120） | 周期节点锚定 periodic_tick 绝对网格、miss 显式计数；flowcoro 锁定 `86ac4b37`，升级需全仓重编 |

## 验证与 CI

修改代码后按模块选择对应门禁（完整流水线定义于 `.github/workflows/ci.yml` 与 `windows-ipc.yml`）：

```bash
# 1. C/C++ 单元与集成测试（98 处 add_test，部分按构建选项条件注册）
env -u LD_LIBRARY_PATH ctest --test-dir build --output-on-failure

# 2. 离线管线契约与架构静态门禁（秒级）
python3 tools/pipeline_check.py
python3 ci/gates/zombie_ban_check.py
python3 ci/gates/book_guard.py

# 3. 45 秒闭环运行时行为评估与 36 场景回归基线
python3 ci/evaluators/demo_evaluator.py --duration 45 --interval 0.5
python3 ci/evaluators/scenario_regression.py --baseline

# 4. OpenDRIVE / Lanelet2 高精地图导出与兼容性门禁
python3 tools/xodr_compat_check.py maps/osm_munich/map.xodr --strict

# 5. FlowBoard 3D 前端全量门禁（tests/ 下 73 个 *.test.mjs + showcase 同步检查）
npm run vis:check:all
python3 tools/build_showcase.py --check
```

## 文档导航

完整的中文模块导航、权威文档单一事实源（Single Source of Truth）归属见 **[docs/README.md](docs/README.md)**，按主题速查索引见 **[docs/INDEX.md](docs/INDEX.md)**，核心 API 速查见 **[docs/API_QUICK_REFERENCE.md](docs/API_QUICK_REFERENCE.md)**。

## 技术专著与实战教程（book/）

《KunAutoDrive：从零构建高性能自动驾驶系统与仿真引擎》（全书共 **第零至第六部、26 章**，完整导读见 [docs/BOOK.md](docs/BOOK.md)）：

| 部分 | 主题 | 包含章节 |
|------|---------|---------|
| **第零部** | 先跑起来 | [00 前言](docs/book/00_preface.md) · [00b 构建、演示与 pipeline.json](docs/book/00b_run_pipeline.md) |
| **第一部** | 框架骨架 | [01 用 C 造对象](docs/book/01_oop_in_c.md) · [02 可插拔 .so](docs/book/02_plugin_system.md) · [03 注册中心与参数](docs/book/03_registry_and_params.md) · [04 状态机](docs/book/04_state_machine.md) |
| **第二部** | 通信与时间 | [05 消息总线](docs/book/05_message_bus.md) · [06 序列化与 IDL](docs/book/06_serializer.md) · [07 共享内存 IPC](docs/book/07_ipc_channel.md) · [08 服务发现](docs/book/08_discovery.md) · [09 时钟服务](docs/book/09_clock_service.md) |
| **第三部** | 执行与调度 | [10 C++20 协程](docs/book/10_coroutine.md) · [11 调度器与绑核](docs/book/11_scheduler.md) |
| **第四部** | 录制与回放 | [12 Bag、MCAP 与 flowrec](docs/book/12_bag_recording.md) |
| **第五部** | ADAS 算法栈 | [13 点云聚类与跟踪](docs/book/13_lidar_tracking.md) · [14 定位融合 EKF](docs/book/14_sensor_fusion.md) · [15 行为决策](docs/book/15_behavior_decision.md) · [16 Frenet 轨迹规划](docs/book/16_trajectory_planning.md) · [17 跟踪控制与 MPC](docs/book/17_tracking_control.md) · [18 安全包络与降级](docs/book/18_safety_envelope.md) · [19 执行器 PWM / SocketCAN](docs/book/19_socketcan_actuator.md) |
| **第六部** | 仿真、可视化与学习闭环 | [20 FlowSim 场景设计](docs/book/20_flowsim_scenario_design.md) · [21 VLA 与世界模型前沿](docs/book/21_vla_world_model_frontier.md) · [22 flowmond 3D 监控](docs/book/22_flowmond_3d_vis.md) · [23 黑盒回归评估](docs/book/23_demo_evaluator.md) · [24 端到端学习闭环](docs/book/24_e2e_learning_loop.md) |

---

## 核心技术文档

| 文档 | 主题 |
|-----|-------|
| [Algorithm Stack](docs/ALGORITHM_STACK.md) | 算法栈全景（各模块真实算法 × 源码文件对照） |
| [Pipeline Architecture](docs/PIPELINE_ARCHITECTURE.md) | 21 节点插件管线设计与 Topic 拓扑 |
| [Code Wiki](docs/CODE_WIKI.md) | 源码架构、21 节点职责与控制子系统深度解析 |
| [FlowSim Physics](docs/FLOWSIM_PHYSICS.md) | 6-DOF 簧载悬架动力学、载荷转移、局部摩擦区与碰撞稳定性 |
| [Visualization Architecture](docs/VISUALIZATION_ARCHITECTURE.md) | `flowmond` + `vis/` 架构树与图层体系 |
| [3D Rendering Pipeline](docs/VIS_3D_RENDERING.md) | Three.js r160 PBR、SU7 模型、SR 感知世界模型与天气特效 |
| [3D Lane & OSM Pipeline](docs/VIS_3D_LANE_PIPELINE.md) | OSM 车道级路网几何、8m 物理沥青 UV、渠化路口与高架立交管线 |
| [FlowBoard Scene Contract](docs/FLOWBOARD_SCENE_CONTRACT.md) | `metrics.scene` v2.2 前后端 3D 场景数据契约 |
| [Simulation Guide](docs/SIMULATION_GUIDE.md) | 52 场景仿真测试与生态桥接指南 |
| [Safety Case L3](docs/SAFETY_CASE_L3.md) | SAE L3 安全保证论据（ODD / TOR / MRM / 故障注入 / EDR） |
| [Failure Modes](docs/FAILURE_MODES.md) | 历史疑难故障「现象 → 根因 → 位置」权威速查表 |
| [API Quick Reference](docs/API_QUICK_REFERENCE.md) | C11 / C++20 核心 API 速查 |
| [Hardware Deployment](docs/HARDWARE_DEPLOYMENT.md) | Linux / Windows / 交叉编译与硬件部署指南 |
| [Learning Loop](docs/LEARNING_LOOP.md) | 车端数据采集、模仿学习/RL 训练、影子推理与 OTA 闭环 |

---

## 许可证

MIT License. 产品与仓库名称为 **KunAutoDrive**。`FLOWENGINE_*`、`flowengine_core` 和 `libflowengine_*` 等保留为底层 ABI/API 兼容标识符。

### 第三方组件的实际状态

本仓库自研范围是中间件内核（`message_bus` / `transport` / `scheduler` / `clock_service` / Bag / IDL）与 ADAS 算法节点。以下部分**不是**本仓库代码，按实际状态说明：

- **Jolt Physics**（`third_party/JoltPhysics`，MIT）：`flowsim` 的 6-DOF 物理后端，源码随仓分发，由 `cmake/JoltPhysics.cmake` 编成静态库。
- **esmini RoadManager**：`third_party/esmini` 是**未初始化的 submodule**（目录为空）；实际链接的是仓内预编译库 `lib/libesminiRMLib.so`，道路几何与车道定位查询（`flowsim/road_network.cpp`、`road_position.cpp`）走它。
- **frenet_planner**（`third_party/frenet_planner`）：随仓分发的第三方 Frenet 轨迹代码，**目录内没有 LICENSE 文件**；`src/algorithms/frenet_bridge.cpp` 的注释称其为 Apache-2.0，但仓库内没有对应许可文本，许可状态**未确认**。
- **flowcoro**：**不在本仓库**。构建时优先取同级目录 `../flowcoro`，否则从 `https://github.com/caixuf/flowcoro` 拉取，锁定版本 `86ac4b37e07e969dbf931f3f93a8da9bdc3754b2`（`cmake/KunDepContract.cmake` 的 `KUN_FLOWCORO_PINNED_REV`）。
- **cJSON**（MIT）、**Eigen3**：通过 CMake 引入的真实第三方依赖。
- `third_party/lanelet2` 只有说明性 README，没有源码；需要时用 `-DFLOWENGINE_FETCH_LANELET2=ON` 拉取。
