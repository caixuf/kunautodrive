# Changelog

本文件记录 KunAutoDrive 的正式版本。版本号遵循语义化版本（SemVer）；
`CMakeLists.txt` 中 `project(KunAutoDrive VERSION ...)` 与最新正式 tag 保持一致。

## [Unreleased]

### Changed

- 高架真实比例与整体构成重做（观感线）：箱梁/桥墩尺寸收敛到
  `BridgeDims` 单一真相源——主线梁高 2.0m、悬臂钳 3.5m、墩柱
  Ø1.6m、盖梁 1.55×2.1m、支座+垫石栈高 0.25m（旧值梁高钳
  1.6m、悬臂约 6.3m、柱上口 Ø0.85m）；混凝土同色系、梁底 AO
  提亮、桥下影带柔化、远景雾效加强；主线北侧中段声屏障与桥下
  中央绿化带；匝道超高按 CJJ 11（emax 6%、渐变段 L=b·Δi/ε）。
- 汇入/分流标线对账：加减速车道改平行段+鼻端圆顺渐变（旧全程
  斜线切过行车轨迹），导流斜纹只进鼻端三角区，汇入段主路边线
  与匝道鼻端边线改虚线开口，并线不再压实线。

### Fixed

- ODD 天气白名单纳入 rain/fog（能见度 ≥150m 门仍独立守边界，snow 与
  低能见度仍 out-of-ODD）：此前任何雨天场景 t=0 即判 ODD 退出，
  TOR 接管释放自动化后车以机动低速无驾驶员滑行停滞（hard-case straight_road_fuzz_20261979
  rain/dusk/vis150，20s 均速 1.4 m/s；
  修复后 45s 回放 PASS，均速 6.72 m/s，U_TURN ~14s 完成；
  curve_road_fuzz_20269581 fog/vis1200 同类 TOR 滑行压线一并修复）。

## [v1.0.0] - 2026-12-22

首个正式版。自 v0.5.0（2026-11-17）以来 653 个提交的收口：后端 17 模块
逐个打磨合入、前端 31 组件收尾、旗舰 p2p 场景全链稳定、CI 双绿。

### 旗舰演示

- `park_to_park_city` 车位到车位一镜自然跑（不分段 spawn、不 teleport）：
  B1 泊出 → 坡道/ETC → 路口信号灯 → 高架巡航（含下匝道）→ 城市道路 →
  寻位 → 倒车入位，约 391s 入位停稳，入位偏差约 0.08m；修复 EKF χ² 门
  分通道锁死后，串行 3 轮全链入位偏差 0.085–0.093m，高负载下显式重锚
  而非锁死。一键复现：`bash scripts/demo.sh`。

### 后端 17 模块质量账

- 2026-12-18 至 12-20 按「每模块两席独立专家评审（架构/状态机 +
  可靠性/安全），每席 ≥9.0 才算达标」逐个打磨并全量合入 main：
  **15/17 两席 9.0/9.0 真达标**（IPC 含 message_bus、调度、状态机/降级、
  跨机、配置、宿主、监控、记录、场景地图、flowsim、感知、规划、控制、
  算法、平台）。
- **⑫ 融合与 ⑰ 构建两席 8.9/8.9，为维护者放行而非达标**：登记残差分别
  为判据容忍组合放大与 shell 文法残口（真根治需换真 shell 解析器），
  无存量假过。
- 合并波终局实测：35 场景回归、CTest 74/74、插件 17/17、gate 43/43、
  ASAN 绿，CI 双绿（KunAutoDrive CI + Windows IPC）。

### 前端与性能

- 前端 31 组件：27 两席 9.0 真达标 + 4 放行（放行 ≠ 达标），已合 main。
- 软件渲染（无头 SwiftShader）三刀修复（探针关 MSAA、生产关 shader
  程序日志检查、low/ultra 档隐藏装饰实例）：帧率 1.1→3.9fps、帧 p50
  700→167ms。真 GPU 帧率以本机浏览器实测为准，软件档约 4fps 是 CPU
  光栅化下限，不代表真机。
- 感知 BEV CNN 真接通 OpenMP：17.99→3.82ms/帧（约 4.7×），输出逐位一致。
- SU7 转向/刹车直接驱动模型自带灯组；高架/匝道程序化建模（Jersey
  防撞墙、锤头墩、桥下影带、匝道超高、灯杆）；下匝道追随相机按 ego
  高程平滑跟随，不钻桥底。

### 行为变化（升级必读）

| 变化 | 影响与处置 |
|---|---|
| ④ 跨机 discovery 签名 | 与数据面复用同一 PSK（env `FLOW_NET_AUTH_PSK`，16–128 字符，fail-closed）、域分离签名；**混部即分区**，全队必须同升级、同配钥 |
| ② 调度 ABI | `TASK_BASE_ABI_VERSION 2→3`、`NODE_PLUGIN_API_VERSION 3→4`；**仓外插件必须重编** |
| ⑪ 感知 wire | `ObstacleList` 盖章新 wire（6688B）；与 ④⑧⑫ 同批**全仓重编**，GT BEV health 合法缺席需配 `expect_*=0` |
| ⑧ 记录双格式 | bag 为事故复盘权威、MCAP 不双写；**旧 bag 回放须显式 `--replay-allow-legacy`**，默认 strict 拒绝降级 |
| frenet 缺失 fail-closed | Eigen 在场但 frenet 库缺失时 configure 期 FATAL，杜绝静默降级 fallback 速度剖面；唯一放行口 `-DFLOWENGINE_ALLOW_NO_EIGEN=ON` |
| ⑫ 融合降级判据 | r157 形态下 lidar 单丢必须降级（fail-closed），不再容忍单传感器缺席硬撑 |
| foxglove 端口 | 默认 8765→**18765**（`FLOW_FOXGLOVE_PORT` 可覆盖）；demo.sh 端口清理按进程身份校验，不误杀异己进程 |
| spawn 落点 | 默认落车道中心，不再压双黄线 |

### 已知残差（明说）

- ⑫ 判据容忍可被相邻维度组合放大；⑰ shell 文法残口（无界，真根治换
  解析器/AST）。两模块均无存量假过，但未达 9.0。
- QNX / 跨机真机未验（无硬件）；ONNX 真模型前向未验。
- 真 GPU 帧率待本机浏览器实测；HUD 间歇 `kmh=--` 仍在登记。
- 感知无真图像链、数据闭环为仿真自产——个人 PC 极限口径下与社区/
  量产的真差距，见大升级路线（3DGS 背景层、真图像 + BEV 小模型、
  Diffusion 小规划器）。

## [v0.5.0] - 2026-11-17

8 车道高架、加速车道汇入、分车型限速、通勤返程，CI 全绿。

## [v0.4.0] - 2026-08-09

Native Windows runtime support。

## [v0.3.0] - 2026-08-01

学习闭环一键化 + 可视化操作台 + 稳定性收敛。

[v1.0.0]: https://github.com/caixuf/kunautodrive/releases/tag/v1.0.0
[v0.5.0]: https://github.com/caixuf/kunautodrive/releases/tag/v0.5.0
[v0.4.0]: https://github.com/caixuf/kunautodrive/releases/tag/v0.4.0
[v0.3.0]: https://github.com/caixuf/kunautodrive/releases/tag/v0.3.0
