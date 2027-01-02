# Changelog

本文件记录 KunAutoDrive 的正式版本。版本号遵循语义化版本（SemVer）；
`CMakeLists.txt` 中 `project(KunAutoDrive VERSION ...)` 与最新正式 tag 保持一致。

## [Unreleased]

## [v1.2.0] - 2027-01-02

- **优化波 + nightly 全矩阵转绿**：后端 17/17、前端 31/31 双席
  评审达标；README/文档重写，调度性能证据账（600s 长跑
  control 100Hz miss 0.010%）。nightly schedule CI 连红 12 天
  真回归逐层修复（park 弦向误判、r157 横向过冲、offroute
  穿盒、cbd 对向回收/跟车口径、left_turn 曲率帽、launcher
  fork 孤儿竞态），run 53304193321 全矩阵 27/27 job 全绿，
  park/cut_out/cbd/left_turn/urban 全 PASS 无 regress。
  残差：分流接缝 spike WARN（36.1m/s）登记未修；真 GPU
  fps 待 Windows 目视。

- **cbd dip + park 三面整合**（2027-01-02，分支
  `fix/nightly-cbd-park-20270102`）：park heading 传送窗豁免
  （`park-heading-fix-20270102`）与 cbd 两修合流。
  - **ACC 保险杠口径**：behavior/lane-follow 跟车 gap 旧拿中心距
    比保险杠距 desired，稳态裕量被吃掉 4.6/2.3m，慢 runner
    滞后一 dip 即破 nightly cbd 2.38m；改与评估器同式。
    pipeline 四个高频 topic depth 1→4 吸收慢 runner 抖动。
  - **红灯/停点距离感知减速剖面**：ST 图停点制动曲线旧按
    A_MAX=4.0 画，14m/s 距停点 24.5m 才压速且要求立刻满
    4.0m/s²，滞后放大成全刹越线。改舒适减速度
    `STG_A_BRAKE_COMFORT=2.6` 提前平滑介入（DP 转移上限
    仍 4.0 留纠偏余量）；红灯虚拟墙注入与红灯前变道抑制门
    同步距离口径，黄灯仍按硬刹停判定。试过 2.0：过早打乱
    绿波相位，中位速 13.5→10.3 两把复现，弃。判据未降。
  - **验证**：单测 139/139（含新增停点剖面例）；cbd_avenue
    本地两把 PASS，min_forward_gap 8.28/8.29m（行人帧，per-frame
    判据过）、中位速 13.7m/s、drops 1/0；park_to_park_city 修后
    本地 600s 全程 PASS、[INV] 零行、drops 6。
  - **残差登记**：park drops CI 219 为负载型（本地同场景 drops
    2/6），depth4 改善待合并后 nightly dispatch 复核，不预判；
    Stanley baseline 因 planning_node 改动 lock 过期，合并后
    pack×6 重测；sensor-mode / driving-school / long-run soak
    三步上轮未跑，随 nightly dispatch 一并看终局。nightly 全
    矩阵待合并后 dispatch 实跑，未转绿不报绿。

- **park heading snap 定因修复**（2027-01-02，分支
  `park-heading-fix-20270102`）：park_to_park_city 600s 本地跑
  invariant FAIL 仅 actor37 朝向瞬变 total=2。定因：recycle_npc
  传送重生落位朝向取新路段切线（与旧切线可差 >1.6rad），
  temporal invariant 的 Δpos/accel 已豁免传送采样窗、Δheading
  检查 3 却不豁免——设计内位姿不连续被误判 snap。修法判据不降、
  阈值不动：检查 3 与 Δpos 同理豁免传送窗（旧朝向在新位置无物理
  意义，recycle 同步清零 speed；强行 0.6rad/s blend 只会蟹行数秒）；
  非传送帧 snap（lane0 h 翻转/seam 跳变）与过期传送标记照常 FAIL，
  ego 机动不豁免 heading。recycle 另加传送帧一致性兜底：road_pos
  不可用/world() 失败时用 route 几何切线同帧落位朝向，不把 snap
  漏到传送窗外。新增 `test_temporal_invariant` 五例（传送窗豁免/
  无传送 FAIL/过期标记 FAIL/ego 机动不豁免/连续转角通过）。

- **nightly 新红两修**（2027-01-02，run 53263352886 后续）：
  - **cbd_avenue invariant total=15**：对向 NPC 回收落点在 ego
    大环 route 末端的单向 off-ramp，逆行穿两条匝道再逆穿 671m
    虚拟跳段，匝道起点 heading 翻转 + z 浮空。对向回收改在当前
    双向段内循环；中央分支对向车逆行进入长虚拟段（>60m）/单向段
    时回收，路口 fillet 虚拟段合法穿越不拦。判据未降。
  - **unprotected_left_turn stagnation 回归**（CI 13.349s、本地
    复现 13.849s > 阈值 6.503s）：曲率速度帽不分距离，左转
    fillet 一进 40m horizon 就把 command_speed 从巡航压到弯心速
    全程爬行。改距离感知刹车剖面帽（80m horizon，a_brake=2.0）：
    弯心限速不变，不再提前全程爬行。planning/behavior 两处
    同口径。修后本地单跑 PASS 无 regress，stagnation 3.517s；
    cbd_avenue 本地单跑 PASS（--baseline）。
  - **评审必须修收口**：对向 stretch 双向扩+跳过 <30m 短桩
    （短尾段/首桩短不再回退旧落点，三形态单测）；occupancy
    防叠步进钳回 stretch 上界；拦截/回退加人话 WARN 日志
    （actor/段类型/落点）。
  - **残差登记**：cbd_avenue message drops 39、min_forward_gap
    WARN 未修（非 FAIL）；nightly 全矩阵待本分支合并后
    dispatch 实跑转绿（sensor/driving-school/soak 三步上轮
    未跑），未转绿不报绿。

- **CI 三红修复**（2027-01-02，分支 `fix/ci-three-red-20270102`）：
  - **mingw libatomic 工具链漂移**：msys2 mingw gcc16.2 不再随 gcc
    提供 libatomic，根 CMake WIN32 无条件 `-latomic` 让纯 C IPC
    测试链接期 `ld: cannot find -latomic`。改 `check_library_exists`
    探测后链：存在才链，不存在跳过并 STATUS 明说；C++ atomic
    符号真缺失仍在链接期以 undefined reference 暴露，不掩盖。
  - **BEV shadow 判定口径**：dead 分支改配对比例制（truth>1 帧
    ≥3 且零占比 ≥80%），堵单帧救活近死头（19 零+1 非零判死），
    合法 city flake（truth>1 为少数帧、median count 0）放行；
    容差分支配对化（paired 中位数 + 全局中位对中位，容差
    max(7, 50%) 不变），大 truth 少数帧不再被 median-vs-max
    非配对比较误杀；failure 文案带分支名与配对帧证据
    （truth>1 帧数/零帧数）。<3 配对帧证据不足不判 dead，
    standalone bev_shadow_check 注入零 A/B 兜底。
  - **Stanley baseline 重测 + cte 漂移点名**：nightly 修复改了
    lock 面后 pack×6 真重测全 PASS；与上一版 artifact 相比
    straight cte_mean 0.189→0.252（+33%）、curve p95 +26%，
    gate 只查 PASS 不查 cte 阈值（既有弱点），漂移在此明说
    不静默吸收，判据未动。
  - **epoch 测试泄漏收口**：test_bridges epoch 绑定测试全路径
    goto-cleanup（此前仅修一条 ASSERT 泄漏路径，其余约 15 处
    仍级联 "already has a live publisher"），healed 超时 FAIL
    带 old/current epoch、reconnect_count、已等时长诊断。
  - **launcher/config 报错**：topic/depends 超限报错补实际值、
    上限（16/8）与节点名，契约测试 pattern 锚回
    `config.processes[N].` 全路径。

- **nightly 场景回归修复 + 可观测性闭环**（2027-01-02）：park
  invariant 弦向误判改中心差分、NPC 跨段 seam 过渡、cut_out 变道
  过冲五修（判据未降）；[INV] 明细/spike argmax/warnings 全进 CI
  日志。残差登记：offroute 路口跳移 spike WARN（62.4m/s）未修；
  流程待拍——nightly 红进晨报/监督清单，或 scenario regression
  子集提进 push CI（约 +12min），二选一未定。

- **offroute 路口穿盒过渡**（2027-01-02）：支路 NPC 续接中央 route
  不再瞬移到 fillet 修剪后的段端点（15.4m 跳移），改为世界系直行
  穿过路口盒后落位，位置全程连续、不打 teleport 豁免。park 单跑
  PASS，路口跳移消失；spike WARN 残差转为分流接缝 37.2m/s，
  另行登记。
- **offroute hold 超时逃逸 + R2 必须修**（2027-01-02，分支
  `fix/offroute-seam-20270102`）：到达落点被占 / `speed==0` / 低速
  蠕行无进展（<0.5 m/s，含 0.01–0.1 m/s IDM 蠕行）统一累计 hold
  计时，无解释停滞 2s WARN 一次、5s 超时逃逸（硬环 2.5m 内无人
  落位、有人放弃交回重试）；合法红灯/排队/让行逃逸拉长到 120s
  （WARN 105s，越过场景最长 `red_s=100s`），不把排队车经
  stub-loop 传送走。relocate 失败补
  WARN（`reason=relocate_failed`）；到达半径封顶到 hold 前实际
  步长且绝对上限 0.9m（不用 `target_vx` 放大、高速急停冻结步长
  也不放大，防静止单 tick 跳超 temporal 静止阈值 1.0m）；hold
  WARN 跨 episode 30s 冷却限频；落位
  heading 残差跨 tick 以 0.6 rad/s 限速对齐不 snap；WARN 改报
  `actor=<scenario_id>` + 占用者 actor/距离，首条 hold WARN 带
  逃逸方向，`reason` 原文全集登记 SIM_DIGEST §2.5。硬环 2.5m
  为中心距小于车长，超时落位车身可能与前方占用者重叠，属逃逸
  取舍已在 §2.5 明说。park 复跑 PASS（scenario_regression --only park_to_park_city --baseline 单跑），message drops 9（rate 0.00%，前任登记的 65 已复核不复现），spike WARN 残差仍在：36.7 m/s（id=9，max_lateral 36.1 m/s，pos=(2141.3,222.8)），登记未修；本跑未见 offroute hold WARN。

- **flowcoro pin bump** `aaac885e` → `86ac4b37`（flowcoro PR #31 合并后
  main，含 rt 周期网格/等待提示/deadline miss 统计与七模块修复波）+
  **rt 三件套全周期节点落地**：`node_pump` 固定 200µs 轮询换
  `idle_wait_hint(1ms)`（空闲唤醒 5000/s→1000/s 每节点、空闲 CPU −75%，
  timer 睡到 deadline，外部事件最坏响应 1ms ≪ 50ms 对齐窗）；周期节点
  （pem/bev/inference/perception/behavior/safety/flowsim 实时模式）迁
  `periodic_tick` 绝对网格（NodePeriodic 助手，flowsim/PEM 同网格），
  相对 sleep 漂移与手写自适应 sleep 防漂移退役；deadline miss Skip
  策略显式计数 + JitterRecorder p50/p95/p999 退出总账；
  `node_executor_drain` 收尾打印 `timer_stats` deadline miss 账。
  AB 量化：rt_heartbeat late p50 0.605ms → 0.078ms（20Hz，5s×3）；
  `tools/rt_ab_bench.cpp` 20Hz 漂移 10s +0.62s→~0、stall 后 2 拍回网格
  （旧法相位永久偏移）、空闲 wakeup 3.5k/s→0.85k/s。
  取消体系/Channel 迁移评估结论：不迁，bus/bridge 与 C ABI 保持不动。

## [v1.1.0] - 2026-12-22

v1.0.0 同日大升级波：个人 PC 极限口径对标审计后六线并行落地，
高架拓扑按真实国内快速路重做，新增 CBD 综合道路，README 脸面重写。
自 v1.0.0 以来 27 个提交，main CI 全绿后定版。

### 大升级六线

- **3DGS 照片级背景层原型**（默认关，页面加 `?splat=1` 懒加载）：
  GaussianSplats3D 与几何场景同深度混合渲染，几何道路正确遮挡
  splat 背景；样本为 Tanks&Temples Truck（121 万 splat，非商业许可，
  仅验管线，fetch 脚本拉取不入仓）。无头软件渲染约 2.3fps，
  真 GPU 帧率以本机为准；二期换 CC-BY 街景样本对齐道路。
- **真图像 → BEV 占用小模型第一刀**：仿真相机真渲染 RGB → 轻量
  CNN → BEV 占用栅格 → ONNX 导出，与几何链同栅格对账。留出集
  IoU 0.368（几何基线 0.716），ORT CPU p50 0.91ms。合成数据域
  差距未消除、未接 C++ 热路径，明说为管线与量级验证。
- **Diffusion 小规划器原型**（默认关，`planning.diffusion_gain=0`
  零行为变化）：7 条机动锚锚定截断扩散精修 Frenet/ST 规则轨迹，
  不可行/不优/非有限逐点回退规则轨迹，横向偏离钳车道安全带、
  速度比钳 [0.6, 1.2] 且不绕限速、起终点逐点原样。真仿真 A/B
  车道余量 1.49→1.59m，单帧 11–37us。锚与代价权重为手工先验，
  是学习式规划接口与安全壳，去噪步可换小网络不换契约。
- **难例挖掘数据闭环**：场景批量 fuzz → FAIL/近失打分挖掘 →
  失败签名去重 → 回归集自动生成 → 回放验证。首轮即挖到真缺陷
  （见下 ODD 天气白名单），已修复并入回归集。
- **GPU 推理后端**：BEV ONNX 执行提供者选择
  `FLOW_BEV_EP=auto|cpu|migraphx|rocm|dml|cuda`，显式 GPU EP
  挂不上直接失败不静默落 CPU。RX 6750 GRE 实测：ROCm fp16
  单帧 1.04ms、DirectML 0.60ms，约为对应 CPU 路径 4.4×/23×；
  WSL 无 GPU 时显式 GPU 失败、auto 落 CPU 并打日志，已验证。
- **对标审计**（个人 PC 极限口径）：五域不落后（中间件/规划控制/
  仿真/工具链/安全方法）、两域真落后（感知真图像链、数据闭环），
  量产亿级数据与万卡训练为资源墙不计落后；本版六线即按其
  补强排序落地。

### 高架中段拓扑重做

- 病根修复：匝道不再接高架起终点。主线 2011.6m 贯通两端出画
  只走中段，汇入/分流都在中段，头尾不建模；加速车道 160m +
  渐变 50m、减速车道 80m + 渐变，按 CJJ 129-2009。
- 真实比例单一真相源 `BridgeDims`：主线梁高 2.0m、悬臂钳 3.5m、
  墩柱 Ø1.6m、盖梁 1.55×2.1m、支座+垫石栈高 0.25m、墩距 30m
  标准跨；混凝土同色系、梁底 AO、桥下影带、远景雾、北侧
  声屏障、桥下中央绿化带；匝道超高按 CJJ 11（emax 6%）。
- 标线与轨迹对账治压线：加减速车道改平行段 + 鼻端圆顺渐变，
  导流斜纹只进鼻端三角区，汇入段主路边线虚线开口。p2p 全链
  真跑入位偏差 0.098m、航向 1.15°、碰撞 0、368s；车道余量
  2435 帧采样最小 +0.204m，巡航负帧 0，未压线。
- 匝道全单向（汇入只进、分流只出），箭头/标线方向对账，
  旧「对向车道」断言已取代。

### CBD 综合道路

- 新增 `scenarios/cbd_avenue.json`（suite enabled 35→36）：东西
  6 车道主干道 1700m 两端出画只走中段，南北两条 4 车道支路
  真十字交叉，双信号灯间距 520m、相位差 40s 绿波；贴街楼群
  峡谷（楼群 111、行道树 318、路灯 92）。
- 南侧高架 900m 两端出画，上下匝道邻近成对、双匝道全单向、
  汇入分流都在高架中段。
- ego 真仿真 PASS：130.1s 穿行 1026.98m、碰撞 0、闯红灯 false。

### README 与文档

- 技术方案段面向读者按架构重写，内部 plan 代号（M1–M6）清零
  （grep 零残留）；5 张截图全换真仿真新图（高架中段汇入、
  城市大道、SR 感知、湿滑路面、驾驶舱），无兜底横幅无弹窗，
  图注与画面对账。

### Fixed

- ODD 天气白名单纳入 rain/fog（能见度 ≥150m 门仍独立守边界，
  snow 与低能见度仍 out-of-ODD）：此前任何雨/雾场景 t=0 即判
  ODD 退出，TOR 接管释放自动化后车无驾驶员滑行停滞/压线
  （难例挖掘首轮挖出）。修复后回归集三例全 PASS，curve 车道
  误差 1.743→0.067m，判据未改。
- FetchContent 锁 SHA 改全量克隆，修浅克隆拉非 tip rev 必断。

### 已知残差（明说）

- ⑫ 融合 / ⑰ 构建仍为 8.9/8.9 放行而非达标，残差同 v1.0.0。
- 3DGS 样本非街景非商业、真 GPU 帧率未测；BEV 小模型 IoU
  0.368 低于几何基线、未接热路径；Diffusion 权重手工先验、
  p2p 全链 gain=1 入位 A/B 未做，默认关。
- CBD 匝道脚汇入几何为简化版（无加速车道 taper）；声屏障
  中段两端断头、桥下辅道未做，登记放行。
- QNX / 跨机真机未验；HUD 间歇 `kmh=--` 仍在登记。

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
