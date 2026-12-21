# KunAutoDrive 全书索引

> 本书（[BOOK.md](BOOK.md)）的附录 C。按「任务」和「主题」两种方式检索，
> 每条指向权威文档。通读用[目录](BOOK.md)，检索用本页。

## 一、按任务：我想做 X，看哪？

### 运行 / 构建
| 我想… | 去 |
|------|-----|
| 一键跑通 demo | [根 README](../README.md) → `bash scripts/demo.sh` |
| 升级/混部前核对行为变化 | [根 README 行为变化清单](../README.md#行为变化清单升级必读) |
| 看 17 模块质量账与 p2p 演示 | [根 README 旗舰演示与质量账](../README.md#旗舰演示与质量账2026-12-21) |
| 不装依赖跑仿真 | [SIMULATION_GUIDE.md](SIMULATION_GUIDE.md)（三层体系 + 场景矩阵） |
| 构建主框架 / 节点插件 | [CODE_WIKI.md](CODE_WIKI.md) §8.2 |
| 跨平台（macOS/Linux）编译差异 | [PLATFORM_ABSTRACTION.md](PLATFORM_ABSTRACTION.md) |

### 改代码 / 加功能
| 我想… | 去 |
|------|-----|
| 加一个新节点 | [book/02_plugin_system.md](book/02_plugin_system.md) |
| 加一个新 topic / 消息类型 | [book/05_message_bus.md](book/05_message_bus.md) + [book/06_serializer.md](book/06_serializer.md) |
| 加一个可调参数 | [API_QUICK_REFERENCE.md](API_QUICK_REFERENCE.md)（ParamRegistry） |
| 接第三方算法库（YOLO/Eigen…） | [ALGORITHM_INTEGRATION.md](ALGORITHM_INTEGRATION.md) |
| 让节点跨进程通信 | [book/07_ipc_channel.md](book/07_ipc_channel.md) |
| 写一个状态机 | [book/04_state_machine.md](book/04_state_machine.md) |
| 新增一个仿真场景 | [book/20_flowsim_scenario_design.md](book/20_flowsim_scenario_design.md) |
| 新增一个地图 | [MAP_GENERATION_MODULE.md](MAP_GENERATION_MODULE.md) + [MAP_ENGINE_ROUTING.md](MAP_ENGINE_ROUTING.md) |
| 新增一个 3D View | [VIS_MODULE_GUIDE.md](VIS_MODULE_GUIDE.md) |
| 调控制器参数（仿真/真车） | [CALIBRATION_GUIDE.md](CALIBRATION_GUIDE.md) |
| 训练并部署一个驾驶模型 | [LEARNING_LOOP.md](LEARNING_LOOP.md) + [book/24_e2e_learning_loop.md](book/24_e2e_learning_loop.md) |

### 调试 / 验证
| 我想… | 去 |
|------|-----|
| 改完代码快速检查管道 | [ALGORITHM_VERIFY_PATTERN.md](ALGORITHM_VERIFY_PATTERN.md)（`pipeline_check.py`） |
| 整条链 45s 行为回归 | [book/23_demo_evaluator.md](book/23_demo_evaluator.md) |
| 场景矩阵批量回归 | [SIMULATION_GUIDE.md](SIMULATION_GUIDE.md)（scenario_regression） |
| 检查地图连通性 | [MAP_ENGINE_ROUTING.md](MAP_ENGINE_ROUTING.md)（check_map_connectivity） |
| 前端 3D 门禁 | [VIS_MODULE_GUIDE.md](VIS_MODULE_GUIDE.md)（`npm run vis:check:all`） |
| 排查 3D 仪表盘黑屏/挂死 | [TROUBLESHOOTING_3D_DASHBOARD.md](TROUBLESHOOTING_3D_DASHBOARD.md) |
| 行为异常对号入座（转向灯反/该停不停/刹停到 0…） | [FAILURE_MODES.md](FAILURE_MODES.md) |
| 事故逐层追溯 | [ALGORITHM_VERIFY_PATTERN.md](ALGORITHM_VERIFY_PATTERN.md)（trace_incident） |
| 复现一次采样 | [SIMULATION_GUIDE.md](SIMULATION_GUIDE.md)（scenarioctl replay） |

### 部署 / 硬件
| 我想… | 去 |
|------|-----|
| 部署到真车 | [HARDWARE_DEPLOYMENT.md](HARDWARE_DEPLOYMENT.md) |
| 组装 RC 小车 | [RC_CAR_HARDWARE_CHECKLIST.md](RC_CAR_HARDWARE_CHECKLIST.md) |
| 接 CAN 执行器 | [book/19_socketcan_actuator.md](book/19_socketcan_actuator.md) |
| 接真实 SLAM | [HARDWARE_DEPLOYMENT.md](HARDWARE_DEPLOYMENT.md)（FAST-LIO2） |
| 看硬件调试命令 | [HARDWARE_DEPLOYMENT.md](HARDWARE_DEPLOYMENT.md) §调试 |

## 二、按主题：概念在哪讲

| 主题 | 教程（原理/入门） | 参考（契约/细节） |
|------|------------------|-------------------|
| C 面向对象 | [book/01_oop_in_c.md](book/01_oop_in_c.md) | [CODE_WIKI.md](CODE_WIKI.md) |
| 消息总线 | [book/05_message_bus.md](book/05_message_bus.md) | [API_QUICK_REFERENCE.md](API_QUICK_REFERENCE.md) §Message Bus |
| 传输/IPC | [book/07_ipc_channel.md](book/07_ipc_channel.md) | [MONITORING_ARCHITECTURE.md](MONITORING_ARCHITECTURE.md) |
| 时钟/时间 | [book/09_clock_service.md](book/09_clock_service.md) | [API_QUICK_REFERENCE.md](API_QUICK_REFERENCE.md) |
| 序列化 | [book/06_serializer.md](book/06_serializer.md) | [FLOWBOARD_SCENE_CONTRACT.md](FLOWBOARD_SCENE_CONTRACT.md) |
| 状态机 | [book/04_state_machine.md](book/04_state_machine.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（8 状态 FSM） |
| 协程 | [book/10_coroutine.md](book/10_coroutine.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md) |
| 融合/定位 | [book/14_sensor_fusion.md](book/14_sensor_fusion.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（EKF） |
| 感知/跟踪/预测 | [book/13_lidar_tracking.md](book/13_lidar_tracking.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（M1 CenterPoint-Lite BEV CNN / M2 64 槽匈牙利 KF + Frenet 三模态预测） |
| 行为决策 | [book/15_behavior_decision.md](book/15_behavior_decision.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（8 状态 FSM） |
| 规划（轨迹+速度+泊车） | [book/16_trajectory_planning.md](book/16_trajectory_planning.md) · [PLANNING_SPEED_UPGRADE_DESIGN.md](PLANNING_SPEED_UPGRADE_DESIGN.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（M3 ScenarioManager / ST 图 DP / Hybrid A* 代客泊车） |
| 控制 | [book/17_tracking_control.md](book/17_tracking_control.md) · [CALIBRATION_GUIDE.md](CALIBRATION_GUIDE.md) | [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（级联 PD / LTV MPC / ManeuverTracker） |
| 安全与 L3 法规 | [book/18_safety_envelope.md](book/18_safety_envelope.md) | [SAFETY_CASE_L3.md](SAFETY_CASE_L3.md) · [ROADMAP_L3.md](ROADMAP_L3.md)（ODD/TOR/MRM/EDR/R157） |
| 仿真物理（6-DOF） | [FLOWSIM_PHYSICS.md](FLOWSIM_PHYSICS.md) | [SIM_DIGEST.md](SIM_DIGEST.md) · [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（M4 簧载悬架 / 轴荷转移 / 湿滑摩擦区） |
| OSM 大地图与桥接 | [MAP_GENERATION_MODULE.md](MAP_GENERATION_MODULE.md) | [MAP_ENGINE_ROUTING.md](MAP_ENGINE_ROUTING.md) · [ALGORITHM_STACK.md](ALGORITHM_STACK.md)（M6 OpenDRIVE 1.4 / Lanelet2 / CARLA 6-DOF） |
| 可视化/3D 数字孪生 | [VISUALIZATION_ARCHITECTURE.md](VISUALIZATION_ARCHITECTURE.md) | [VIS_3D_RENDERING.md](VIS_3D_RENDERING.md) · [VIS_3D_LANE_PIPELINE.md](VIS_3D_LANE_PIPELINE.md)（M5 SR 世界模型 + OSM 大地图） |
| 学习闭环 | [book/24_e2e_learning_loop.md](book/24_e2e_learning_loop.md) | [LEARNING_LOOP.md](LEARNING_LOOP.md) |
| 数据采集 | [FLOWREC.md](FLOWREC.md) | [DATA_CLOSED_LOOP.md](DATA_CLOSED_LOOP.md) |
| 验证/门禁 | [book/23_demo_evaluator.md](book/23_demo_evaluator.md) | [ALGORITHM_VERIFY_PATTERN.md](ALGORITHM_VERIFY_PATTERN.md) |

## 三、按文件：每个文档一句话定位

> 完整目录与导读见 [BOOK.md](BOOK.md)。这里按文件名速查定位。

| 文档 | 一句话定位 |
|------|-----------|
| [ALGORITHM_INTEGRATION.md](ALGORITHM_INTEGRATION.md) | 第三方算法库如何接成插件节点（步骤 + 推荐/不推荐做法） |
| [ALGORITHM_STACK.md](ALGORITHM_STACK.md) | 当前代码里真实跑着的 M1~M6 全栈算法总览 + 跨模块铁律 |
| [ALGORITHM_VERIFY_PATTERN.md](ALGORITHM_VERIFY_PATTERN.md) | 分层验证阶梯（L0~L3）+ Python 仿真先行流程 |
| [API_QUICK_REFERENCE.md](API_QUICK_REFERENCE.md) | 中间件 API 速查（工具书） |
| [CALIBRATION_GUIDE.md](CALIBRATION_GUIDE.md) | 控制参数标定（仿真/真车双路径） |
| [CODE_WIKI.md](CODE_WIKI.md) | 代码地图：默认 20 节点 pipeline、M1~M6 模块、控制子系统详解、构建运行 |
| [DATA_CLOSED_LOOP.md](DATA_CLOSED_LOOP.md) | PEM 与车端数据采集链路 |
| [FAILURE_MODES.md](FAILURE_MODES.md) | 运行期故障模式表（106 行「现象 → 根因 → 位置」，按 6 类分节；仓库权威副本） |
| [FLOWBOARD_CONTRACT.md](FLOWBOARD_CONTRACT.md) | FlowBoard /api/topology 归一化数据契约 |
| [FLOWBOARD_SCENE_CONTRACT.md](FLOWBOARD_SCENE_CONTRACT.md) | road_network schema + 6-DOF/SR 预测/湿滑区场景帧字段（唯一权威） |
| [FLOWREC.md](FLOWREC.md) | flowrec 配置化留存节点 |
| [FLOWSIM_PHYSICS.md](FLOWSIM_PHYSICS.md) | 车辆物理模型（运动学/2-DOF/6-DOF 簧载悬架）+ 湿滑摩擦区 + 碰撞/护栏/重力 |
| [HARDWARE_DEPLOYMENT.md](HARDWARE_DEPLOYMENT.md) | 真车部署 + Windows 原生编译 + 硬件调试 + FAST-LIO2 |
| [LEARNING_LOOP.md](LEARNING_LOOP.md) | 车端学习闭环总纲（四阶段 + 契约 + OTA） |
| [LTV_MPC_DESIGN.md](LTV_MPC_DESIGN.md) | LTV MPC 横向控制器设计（Riccati 递推 + 失败兜底） |
| [MAP_GENERATION_MODULE.md](MAP_GENERATION_MODULE.md) | 地图生成 DSL 单一枢纽架构 + 五条铁律 |
| [MONITORING_ARCHITECTURE.md](MONITORING_ARCHITECTURE.md) | flowmond 监控 + IPC/文件桥接 + HTTP/SSE |
| [PIPELINE_ARCHITECTURE.md](PIPELINE_ARCHITECTURE.md) | 历史 pipeline 设计说明（实时拓扑以 `config/pipeline.json` 20 节点为准） |
| [PLANNING_SPEED_UPGRADE_DESIGN.md](PLANNING_SPEED_UPGRADE_DESIGN.md) | ST 图 + DP 速度规划与交互切入预制动设计 |
| [PLATFORM_ABSTRACTION.md](PLATFORM_ABSTRACTION.md) | Linux / macOS / Windows (MinGW-w64) 平台差异收口层 |
| [RC_CAR_HARDWARE_CHECKLIST.md](RC_CAR_HARDWARE_CHECKLIST.md) | RC 小车组装/验收清单 |
| [ROAD_MARKINGS_MODULE.md](ROAD_MARKINGS_MODULE.md) | 道路标线（虚线/实线/双黄）生成与渲染 |
| [SAFETY_CASE_L3.md](SAFETY_CASE_L3.md) | SAE L3 安全案例（ODD/TOR/MRM/故障注入/EDR/UN R157） |
| [SIMULATION_GUIDE.md](SIMULATION_GUIDE.md) | 仿真三层体系 + 38 个场景库 + 场景矩阵回归 |
| [SIM_DIGEST.md](SIM_DIGEST.md) | 仿真 digest + invariant 断言 |
| [TROUBLESHOOTING_3D_DASHBOARD.md](TROUBLESHOOTING_3D_DASHBOARD.md) | 3D 仪表盘故障排查 |
| [VISUALIZATION_ARCHITECTURE.md](VISUALIZATION_ARCHITECTURE.md) | 前端 3D 52 模块分层架构 + SR 世界模型 + OSM 大地图渲染 + 帧契约 |
| [VIS_3D_LANE_PIPELINE.md](VIS_3D_LANE_PIPELINE.md) | 权威车道级/OSM 大地图 3D 渲染管线（米制沥青 UV/路缘人行道/路口渠化/高架） |
| [VIS_3D_RENDERING.md](VIS_3D_RENDERING.md) | 3D 渲染沉淀（6-DOF SU7/SR 感知光带/大地图走廊 LOD/相机/PHM） |
| [VIS_MODULE_GUIDE.md](VIS_MODULE_GUIDE.md) | 新增 View 的规范 + 6 组前端门禁 |
| [map_engine_boundary.md](map_engine_boundary.md) | esmini vs 自研 MapEngine 职责边界 |
| book/00–24 | 26 篇循序渐进系统实战专章（第零至第六部，见 [BOOK.md](BOOK.md)） |
