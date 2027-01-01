# KunAutoDrive 可视化架构

> 本文档记录 KunAutoDrive 可视化系统的完整架构：后端 flowmond 监控守护进程 +
> 前端 vis/ 模块树（SceneDirector + Layer 对象树 + ViewRegistry 插件注册 +
> SceneStore 数据契约 + DeadReckon 死推算）。
>
> 前端架构借鉴 Qt QObject 对象树 + 单向依赖思路：定好数据层契约后，建模层
> 像插件一样可热插拔，单个 View 抛错不传染兄弟。

---

## 总览

```
业务节点 → flowmond（HTTP + IPC 桥接 + 文件桥接）→ 浏览器（vis/ 模块树）
                                                         │
                                                         ▼
                              ┌──────────────────────────────────────┐
                              │  app.js (Shell)                      │
                              │  ├─ SSE 接收 → setTopoData           │
                              │  └─ sync2DTarget → DeadReckon        │
                              └──────────────┬───────────────────────┘
                                             │
                                             ▼
                              ┌──────────────────────────────────────┐
                              │  SceneDirector (导演)                 │
                              │  ├─ validateFrame (纯函数校验)       │
                              │  ├─ update() 写 SceneStore +         │
                              │  │   静态 View build（条件分支）     │
                              │  └─ tickAnimation(now) 推进死推算 +  │
                              │      Layer 树递归 update             │
                              └──────────────┬───────────────────────┘
                                             │
                                             ▼
                              ┌──────────────────────────────────────┐
                              │  Layer 树（Qt 对象树 + 错误隔离）    │
                              │  root                                │
                              │  ├── env   (ground, viaduct)         │
                              │  ├── road  (road, streetlight,      │
                              │  │         barrier, connector)       │
                              │  ├── agent (vehicle, label, perception)│
                │  └── infra (trafficLight, etcGate)   │
                              └──────────────┬───────────────────────┘
                                             │
                                             ▼
                              ┌──────────────────────────────────────┐
                              │  View 实例（ViewRegistry 注册）      │
                              │  每个 View 独立 try/catch，抛错     │
                              │  只 log + 跳过，不传染兄弟          │
                              └──────────────────────────────────────┘
```

**数据流（单向，不可逆向）**：

```
SSE tick (5-10Hz)
  → app.js sync2DTarget() → updateDeadReckon() → _dr（死推算状态）
  → app.js setTopoData() → _director.update(topoData)
    → validateFrame()（纯函数校验）
    → 写 SceneStore（ego/entities/roadNetwork）
    → 静态 View build（roadHash 变了才重建）
  → main.js rAF (60fps) → _director.tickAnimation(now)
    → tickDeadReckon()（推进 _dr.smooth*）
    → 写回 store.ego（平滑位置）
    → rootLayer.update(store, now)（递归所有动态 View）
```

---

## 第一部分：后端 flowmond

### 架构原则

```
业务节点 → flowmond（HTTP 仪表盘 + IPC 桥接 + 文件桥接）→ 浏览器仪表盘 (零外部依赖)
```

可视化由统一的 C 语言监控守护进程 **flowmond**（`src/flowmond.c`，编译产物
`build/bin/flowmond`）提供。flowmond 内置 HTTP 服务器并提供两条等价的数据采集链路，
按可用性自动回退：

| 数据来源 | 采集方式 | 适用场景 |
|----------|----------|----------|
| **IPC 桥接**（首选） | 通过 `stats_bridge` / `dashboard_bridge` IPC 通道订阅业务进程统计与仪表盘 JSON | 多进程部署，低延迟 |
| **文件桥接**（回退） | `dashboard_file_watcher_fn` 线程轮询 `/tmp/flow_topology.json`（由 monitor 节点周期性写入） | launch 仿真 / 演示 / 单机 / IPC 不可用时 |

> flowmond 同时启动两条链路：IPC 桥接为主，文件桥接为回退。launch 单进程演示时，
> 业务进程的 monitor 任务会写出 `/tmp/flow_topology.json`，flowmond 通过文件桥接读取，
> 保证演示场景始终有数据。

前端 `tools/flowboard/index.html`（HTML/JS 仪表盘）由 flowmond 通过 `--html-path` 加载并托管。
此外 `modules/adas_nodes/flowmond_node.cpp` 是 flowmond 的 `NodePlugin` 包装版，
可作为节点插件在 pipeline 内运行，功能等价。

### 组件

```
┌────────────────────┐   写状态文件    ┌──────────────────────────┐
│   flow_launcher config/pipeline.json │ ───────────────▶│  /tmp/flow_topology.json  │
│   (业务/仿真节点)   │  monitor 任务   │  (原子 tmp+rename, ~1Hz)  │
│                     │   10Hz 采集     └──────────────────────────┘
│  Message Bus        │           │ 文件桥接(轮询)        ▲ IPC 桥接
│  Transport / Sched  │           │                       │ (stats_bridge /
│  3D 仿真 (ego/障碍/  │           │                       │  dashboard_bridge)
│  LiDAR)             │           │                       │
└────────────────────┘           ▼                       │
                  ┌──────────────────────────┐           │
                  │  flowmond :8800          │◄──────────┘
                  │  (C 监控守护进程)         │
                  │  /api/topology /api/topics│
                  │  /api/stream /api/health │
                  │  + --html-path 前端托管   │
                  └──────────────────────────┘
                                                  │ HTTP SSE
                                                  ▼
                                     ┌──────────────────────────┐
                                     │   FlowBoard Dashboard     │
                                     │   (tools/flowboard/       │
                                     │    index.html, Three.js)  │
                                     │   LIVE / STALE / OFFLINE  │
                                     └──────────────────────────┘
```

### 使用方式

```bash
# 1. 启动监控守护进程（加载前端，同时启用 IPC 桥接 + 文件桥接回退）
./build/bin/flowmond --html-path tools/flowboard/index.html &

# 2. 启动业务/仿真节点（写状态文件 + 发布 IPC 统计）
./build/bin/flow_launcher config/pipeline.json --duration 3600 &

# 3. 浏览器打开仪表盘
open http://localhost:8800

# 或直接使用一键脚本（已改为调用 flowmond）
./scripts/demo.sh
```

### 鲁棒性设计（解决"离线"反复出现）

flowmond 与前端针对历史上反复出现的"离线"问题做了如下加固：

1. **多连接 HTTP 服务器**：flowmond 的 `monitor_server`（`src/core/monitor_server.c`）
   支持多线程并发连接，SSE 长连接不会饿死 `/api/topology` 等快照/重连请求，
   避免前端因拉取超时翻转为离线并静默显示假数据。
2. **数据新鲜度**：flowmond 记录状态最后更新时间，超过阈值标记为 `stale`，
   并在 `/api/topology`、SSE 快照中返回 `stale` / `age_sec`。
3. **`/api/health` 端点**：返回 `status` / `source` / `age_sec`，便于探活。
4. **SSE 心跳**：周期性发送 `: keep-alive` 注释帧，避免代理断开；连接使用
   墙钟截止时间而非计数循环。
5. **前端三态**：`applyLiveStatus()` 依据 `source`/`stale`/`age_sec` 显示
   **LIVE / STALE / OFFLINE** 三态；数据陈旧时保留最后一帧真实数据，
   **不再静默切换到模拟数据**。
6. **IPC 接收线程与文件桥接解耦**：`recv_thread_fn` 不在持有 `peers_mutex`
   期间 `usleep` 或 `message_bus_publish`，避免饿死轮询状态文件的
   `dashboard_file_watcher_fn` 线程（曾导致状态文件停止更新 → 前端离线）。

### API 端点

```
GET /              → 实时仪表盘 HTML (tools/flowboard/index.html, SSE 自动更新)
GET /api/topology  → Bus 统计 + 拓扑 + 车辆/场景 JSON (含 source/stale/age_sec)
GET /api/topics    → Per-topic 统计 (频率/延迟/订阅者)
GET /api/stream    → SSE 事件流 (含心跳, source/stale 标记)
GET /api/health    → 探活: {status, source, age_sec}
```

---

## 数据流：从仿真到 3D 渲染的完整链路

### 架构演进：旧 → 新

```
┌──────────────────────────────────────────────────────────────────┐
│  flowsim_node (C++ 仿真引擎)                                     │
│                                                                  │
│  ┌─────────────────────┐   ┌──────────────────────────────────┐ │
│  │ vehicle/state (旧)   │   │ scene/frame (新, scene_pub 模块) │ │
│  │ = publish_vehicle_   │   │ = publish_scene_frame()         │ │
│  │   state() 直接发布    │   │   通过 scene_pub.cpp 结构化发布  │ │
│  │                     │   │                                  │ │
│  │ ego: {x,y,spd,hdg,  │   │ road_network: {edges:[...]}     │ │
│  │       thr,brk,tgt,st}│   │ entities: [{type:"ego",x,y,     │ │
│  │ ox0..ox15: 16 NPC   │   │   heading,speed,steer,throttle,  │ │
│  │ max, 无 lights/     │   │   brake,lights,length,width,     │ │
│  │ ai_state/heading    │   │   vx,vy,target_vx},              │ │
│  │                     │   │   {type:"car",...ai_state,...}    │ │
│  │                     │   │   {type:"traffic_light",...}     │ │
│  │                     │   │   ...]  ]                        │ │
│  └─────────┬───────────┘   └──────────────┬───────────────────┘ │
│            │                              │                      │
└────────────┼──────────────────────────────┼──────────────────────┘
             │                              │
             ▼                              ▼
┌──────────────────────────────────────────────────────────────────┐
│  monitor_node (C, 10Hz)                                          │
│                                                                  │
│  on_scene_frame():                    on_vehicle_state():        │
│   ├─ 缓存 road_network  JSON           ├─ 缓存 vehicle/state JSON│
│   ├─ 缓存 entities 数组 JSON           └─ 提取 ego_road_id      │
│   └─ 从 entities 提取 ego JSON *                               │
│                                                                  │
│  export_dashboard_json():                                        │
│    scene.ego = {                                                 │
│      x, y, heading, speed, steer     ← vehicle/state (真值)     │
│      lights, brake, throttle,        ← scene/frame ego (merge)  │
│      vx, vy, target_vx,                                         │
│      length, width, ai_state         ← scene/frame ego (merge)  │
│    }                                                             │
│    scene.entities = [...]            ← scene/frame entities     │
│    scene.road_network = {...}        ← scene/frame road_network  │
│    scene.obstacles = [...]           ← vehicle/state (fallback) │
│                                                                  │
│  输出 → /tmp/flow_topology.json (原子 rename)                    │
└──────────────────────────────┬───────────────────────────────────┘
                               │
                               ▼
┌──────────────────────────────────────────────────────────────────┐
│  flowmond :8800                                                  │
│  ├─ /api/topology  → 读取 flow_topology.json + 注入 source/stale │
│  └─ /api/stream    → SSE 推送（含心跳 + 三态标记）                │
└──────────────────────────────┬───────────────────────────────────┘
                               │ HTTP SSE
                               ▼
┌──────────────────────────────────────────────────────────────────┐
│  FlowBoard 前端 (SceneDirector)                                  │
│                                                                  │
│  store.ego = {                                                   │
│    x, y, z (=viaductOffset), heading, speed,                    │
│    steer, brake, throttle,                                       │
│    lights,     ← 驱动 VehicleView 车灯闪烁 (VehicleLights.js)    │
│    vx, vy,     ← 驱动速度矢量可视化                              │
│    length, width, ai_state                                       │
│  }                                                               │
│  store.entities = entities.filter(e => e.type !== 'ego')         │
│    → 每个 entity 含 lights, ai_state, brake 等完整字段           │
│                                                                  │
│  VehicleView.update():                                           │
│    deriveLightState(ent.lights, ent.brake)                       │
│    → 左转灯 / 右转灯 / 双闪 / 刹车灯 / 近光 / 远光              │
│    → 更新 Three.js mesh 材质 emissive / opacity                  │
└──────────────────────────────────────────────────────────────────┘
```

### 数据字段契约

#### scene.ego（monitor_node 合并输出）

| 字段 | 来源 | 类型 | 说明 |
|------|------|------|------|
| x, y | vehicle/state | float64 | 世界坐标（物理仿真真值） |
| heading | vehicle/state | float64 | 朝向弧度（物理仿真真值） |
| speed | vehicle/state | float64 | 车速 m/s（物理仿真真值） |
| steer | vehicle/state | float64 | 方向盘转角（物理仿真真值） |
| lights | scene/frame | int32 | 车灯位掩码（BCM 车身域控）：bit0=左转, bit1=右转, bit2=双闪, bit3=远光, bit4=近光, bit5=示廓灯, bit6=倒车, bit7=雾灯 |
| brake | scene/frame | float64 | 刹车量 0..1 |
| throttle | scene/frame | float64 | 油门量 0..1 |
| vx, vy | scene/frame | float64 | 速度分量 m/s |
| target_vx | scene/frame | float64 | 巡航目标速度 m/s |
| length, width | scene/frame | float64 | 车身尺寸 m |
| ai_state | scene/frame | string | AI 状态（ego 通常为空） |

#### scene.entities[i]（scene/frame 透传）

| 字段 | 类型 | 说明 |
|------|------|------|
| type | string | "car"/"truck"/"suv"/"pedestrian"/"traffic_light"/"etc_gate"/"stop_line" |
| ai_state | string | NPC AI 状态（小写）："cruise"/"follow"/"stop_for_tl"/"lane_change"/"cutin"/"stopped"/"yield"（来源：`scene_pub.cpp::npc_state_str()` 映射 `NpcState` 枚举） |
| lights | int32 | 车灯位掩码（同 ego） |
| x, y, heading, speed | float64 | 世界坐标 + 朝向 + 速度 |
| vx, vy | float64 | 速度分量 |
| length, width | float64 | 尺寸 |
| steer, brake, throttle | float64 | 控制量 |
| state | string | 红绿灯 phase："green"/"yellow"/"red" |
| progress | float64 | 红绿灯剩余时间 s |
| parked | bool | 行人是否停止 |
| remain_s | float64 | ETC 门架剩余时间 |

#### 旧架构问题（已修复）

| 问题 | 根因 | 修复 |
|------|------|------|
| ego 无车灯渲染 | monitor_node 从 vehicle/state 提取 ego，该 topic 无 lights 字段 | 从 scene/frame entities 提取 ego JSON，合并到 scene.ego |
| ego 无刹车灯/油门动画 | 同上，无 brake/throttle/vx/vy | 同上 |
| NPC 车灯渲染 | scene/frame entities 已包含 lights，但旧障碍物池从 vehicle/state 走 | 前端优先消费 scene.entities，scene.obstacles 仅作 fallback |

---

## 第二部分：前端 vis/ 模块树架构

> 这是本系统的核心架构。借鉴 Qt QObject 对象树 + 单向依赖思路，解决
> "一个模块坏了整个 3D 就坏了"的痛点。

### 目录结构

```
tools/flowboard/js/
├── app.js                    # Shell：SSE 接收 + fan-out 到 3D/2D/charts
├── scene2d.js                # 2D Canvas 渲染（俯视图）
├── models.js                 # glTF 车辆模型工厂（车灯/车轮节点约定）
├── charts.js                # D3 图表
├── utils.js                  # safeCall / reportDiag
└── vis/                      # 3D 可视化模块树（69 个 ES Module；flowboard 非 vendor JS 共 86 个，零构建工具直跑）
    ├── main.js               # 3D 入口：Three.js r160 scene + GTAO/Bloom/SMAA + rAF 循环
    ├── MinimapHUD.js         # 右上角 2D Canvas 航向锁定小地图叠加层
    ├── core/                 # 核心抽象（View 只能 import，不能修改）
    │   ├── Layer.js          # Qt 对象树节点（父子 + 递归 dispose + 错误隔离）
    │   ├── ViewRegistry.js   # View 插件注册 + 工厂实例化 + safeCall
    │   ├── AssetFactory.js   # 共享几何体/材质工厂（getBox/getCylinder/...）
    │   ├── Constants.js      # 车道宽/默认车道数/道路类型/隧道判定常量
    │   ├── DeadReckon.js     # 死推算引擎（帧率无关指数平滑）
    │   ├── Renderer.js       # WebGL 渲染器 + EffectComposer（high/medium/low/ultra 四档）
    │   ├── PerfMonitor.js    # 独立 watchdog 帧率监控与自动降档保护
    │   ├── CameraRig.js      # 7 种相机模式（chase/top/driver/front/map/orbit/bev）
    │   ├── Lighting.js       # 太阳光 + 半球光 + 2048/4096 级联阴影管理
    │   ├── SkyEnv.js         # 天空穹顶 + 时段光照 + 统一雨丝/涟漪/雪花天气系统
    │   └── WorkerBridge.js   # Web Worker 异步拓扑预处理桥接
    ├── math/                 # 数学工具（坐标/曲线/高程/轨迹/几何合并）
    │   ├── Coord.js          # ENU↔THREE 唯一坐标映射（worldToThree/headingToRotationY）
    │   ├── Curve.js          # 自适应道路曲线采样（sampleEdgeNodes）
    │   ├── RoadHeight.js     # 路面高程贴地插值（roadHeightAt）
    │   ├── Trajectory.js     # 机动段与规划轨迹几何工具
    │   ├── MapProjection.js  # 地图投影与坐标换算
    │   └── GeometryMerge.js  # mergeGeometries（静态批量合批降 draw call）
    ├── model/                # 道路拓扑与权威大地图数据层
    │   ├── MapData.js        # 权威 HD Map 走廊裁剪、分段加载与内部连接路过滤
    │   ├── RoadAxis.js       # 道路中心脊线/半宽唯一事实源（computeEdgeAxis/sampleCleanPolyline）
    │   └── TopologyModel.js  # 路口多边形/臂廊切线/裁剪区间单一事实源
    ├── hud/
    │   └── DrivingStatus.js  # 驾驶舱底部 HUD 态势聚合纯函数（车速/L3/姿态/μ/TTC/ODD）
    ├── theme/
    │   ├── tokens.js         # 3D 场景与 UI 语义配色单一事实源（SCENE token 门禁守护）
    │   └── roadStyle.js      # 声明式道路样式表（real 写实风 / sr 科技风一键切换）
    ├── utils/
    │   └── CanvasTextureFactory.js # 缓存式程序化 Canvas 纹理工厂
    ├── worker/
    │   └── TopologyWorker.js # 后台拓扑计算 Worker
    ├── store/
    │   └── SceneStore.js     # 单一数据源（ego 6-DOF / entities / predictions / roadNetwork）
    ├── director/
    │   ├── SceneDirector.js  # 导演：校验 + 写 store + 静态 build + tickAnimation
    │   └── FrameValidator.js # 纯函数 validateFrame（零 THREE 依赖，可单测）
    └── view/                 # View 模块（插件式，每个独立错误隔离）
        ├── RoadView.js       # 8m 世界米制沥青 PBR 路面 + 车道级标线 + 花岗岩路缘/人行道/绿化带
        ├── GroundView.js     # 程序化草地 / 权威城市基底地面（静态 build）
        ├── VehicleView.js    # Xiaomi SU7 meshopt + 6-DOF 簧上/簧下分离 + kingpin 转向 + GA36 绿牌
        ├── ConnectorView.js  # 无缝渠化路口多边形 + 斑马线/停止线/转向引导弧 + 匝道汇入 + 桥墩
        ├── JunctionDetect.js # 路口几何聚类兜底（归口供 TopologyModel 调用）
        ├── TrafficLightView.js # 红绿灯（动态 update，emissive 相位切换）
        ├── ETCGateView.js    # ETC 门架（动态 update，boom 抬杆）
        ├── ViaductView.js    # 多层高架桥面与横梁支撑（静态 build）
        ├── StreetlightView.js # 路灯（InstancedMesh 沿 clippedRanges 静态布设）
        ├── StreetFurnitureView.js # 城市街道家具（InstancedMesh 静态布设）
        ├── BarrierView.js    # 双波镀锌钢护栏（InstancedMesh 路口自动断开）
        ├── ConstructionView.js # 施工区（黄黑锥桶/围挡/警示灯）
        ├── RoadFacilityView.js # 场景设施（代客泊车发光车位框/导向箭头/湿滑结冰区贴花）
        ├── LaneDiagView.js   # 车道四层对账诊断叠加层（快捷键 K）
        ├── TreeView.js       # 行道树（InstancedMesh 静态 build）
        ├── BuildingView.js   # OSM 真实建筑轮廓挤出 + 程序化高层退台天际线
        ├── VehicleLights.js  # 纯函数：BCM 车灯位掩码 → 状态（零 THREE 依赖）
        ├── LabelView.js      # 实体距离/速度悬浮标签
        ├── PerceptionView.js # SR 感知世界模型（8 角三轴角标框 + 柔和 LiDAR 轮廓点云 + 多模态 3D 预测流光带）
        ├── EffectView.js     # 车周物理与安全贴地特效（制动红晕/双闪/切入双 V 警示翼/雨天轮胎水雾）
        ├── TrajectoryView.js # 自车规划走廊与速度编码轨迹带
        └── StatsView.js      # 性能诊断面板（FPS/Draw/Tri/内存，快捷键 P 切换显示）
```
> 另有 `MinimapHUD.js`（小地图 + HUD 叠加层，Canvas 2D）位于 vis/ 根目录，非 view/。

### SceneStore — 单一数据契约

`vis/store/SceneStore.js` 是唯一数据源，所有 View 只读不写。

```javascript
{
  roadNetwork: {              // road_network hash 变了才重建静态 View
    edges: [{ id, type, lanes, lane_width, length, nodes: [[x,y,z]...] }],
    junctions: [...],
  },
  roadHash: 'abc123',         // roadNetworkHash(rn) 结果，diff 用
  isViaduct: false,           // 高架场景标志（决定路灯/护栏是否布置）
  ego: {                      // 主车（tickAnimation 每帧覆盖 x/y/heading/speed）
    x, y, z,                  // ENU 世界坐标；View 渲染时才转换为 THREE
    heading, speed,           // 弧度 + m/s
    steer, brake, throttle,  // 控制量
    lights,                   // 车灯位掩码（见 VehicleLights.js）
    vx, vy,                   // 速度分量
    length, width,            // 尺寸
    ai_state,                 // AI 状态字符串
    _simX, _visualX, _wrapOffset, // 高架场景循环回绕用
  },
  entities: [                 // NPC + 红绿灯 + ETC 门架等（已过滤 ego）
    { id, type, x, y, z, heading, speed, ... }
  ],
}
```

**铁律**：
- View 只读 `store`，绝不反向调 SceneDirector 方法（单向依赖）
- View 不能直接读 `topoData` / `window.*` / DOM
- View 状态必须闭包在 factory 函数内，不能创建全局变量

### SceneDirector — 导演

`vis/director/SceneDirector.js` 负责三件事：

1. **数据校验** — `validateFrame(topoData)`（纯函数，零 THREE 依赖）校验
   schema，失败只 warn 一次（`_warnOnce`，避免 20Hz 刷屏），不抛错。
2. **写 store + 静态 View build** — `update(topoData)` 解包 frame，写
   SceneStore。roadNetwork hash 变了才重建静态 View（高架 vs 普通道路分支不同）。
3. **tickAnimation(now)** — 每帧推进死推算 + 把平滑结果写回 store.ego +
   递归调 Layer 树 update 所有动态 View。

```javascript
function tickAnimation(now) {
  tickDeadReckon();                    // 推进 _dr.smooth*
  if (store.ego && _dr.init) {
    store.ego.x = _dr.smoothX;         // 覆盖 x/y/heading/speed
    store.ego.y = _dr.smoothZ;
    store.ego.heading = _dr.smoothHeading;
    store.ego.speed = _dr.smoothSpeed;
  }
  rootLayer.update(store, now);       // 递归 agent/infra 层所有动态 View
}
```

### Layer 对象树 — Qt 风格

`vis/core/Layer.js` 实现 Qt QObject 风格的 View 容器节点，三大特性：

1. **父子关系** — `addChild` 自动设 parent + 从原 parent 移除（Qt reparent）；
   `findChild` / `findDescendant` 按名字查找。
2. **单向依赖** — 子只读 store + 持 parent 引用，绝不反向调父方法。
3. **递归 dispose** — 父 dispose 自动递归子层（深度优先，孙先销毁），
   view 若有 `dispose()` 则调，否则退化为 `clear()`。幂等。

SceneDirector 构造时建 4-Layer 树，View 全部挂到对应层（映射见
`SceneDirector.js` 的 `[layerName, viewNames]` 表）：

```
root
├── env     (ground, viaduct)                            — 环境层
├── road    (road, streetlight, barrier, connector, tree, construction, roadFacility) — 道路层
├── agent   (vehicle, label, perception, effect, trajectory)  — 智能体层（含 NPC 标签 + 感知标注 + 特效/轨迹）
└── infra   (trafficLight, etcGate)                      — 路侧设施层
```

**17 个 View 注册**（`ViewRegistry.register`）：road/ground/vehicle/connector/
trafficLight/etcGate/viaduct/streetlight/barrier/construction/tree/building/
roadFacility/label/perception/effect/trajectory。其中 16 个挂入 4-Layer 树；`building` 单独
`build` 不入层。旧的 `mapOverlay` 已更名为 `MinimapHUD`（Canvas 2D HUD，独立于
Layer 树）。

**关键 API**：
- `build(ctx)` / `update(store, now)` / `clear()` — 递归调用所有后代
- `dispose()` — 递归销毁（孙先，子后，幂等）
- `markFailed()` / `resetFailure()` — 失败标记跳过后续调用
- `getRootLayer()` / `getLayer(name)` — SceneDirector 暴露的调试 API

### ViewRegistry — 插件注册

`vis/core/ViewRegistry.js` 实现 View 工厂注册 + 实例化 + 错误隔离调用：

```javascript
ViewRegistry.register('road', createRoadView);     // 注册工厂
ViewRegistry.instantiateAll(scene);                 // 批量实例化（try/catch）
const roadView = ViewRegistry.get('road');           // 取实例
ViewRegistry.safeCall('road', 'build', rn);          // 安全调用（抛错只 log）
```

**与 Layer 的分工**：
- ViewRegistry 管"插件注册 + 工厂实例化"
- Layer 管"运行时父子树 + 递归调用 + dispose"
- 一个 View 被 registry 实例化后挂到某 Layer 下作为 child

### 错误隔离机制（核心）

这是"一个模块坏了整个 3D 就坏了"的解药：

1. **ViewRegistry.instantiateAll** — 工厂本身抛错只 log + 标记 `_failed`，
   不传染其他 View 的实例化。
2. **Layer.build/update/clear/dispose** — 每个 view/child 调用包 try/catch，
   单个抛错只 log + 跳过，兄弟继续渲染。
3. **ViewRegistry.safeCall** — SceneDirector 里静态 View 的 build 调用走
   safeCall，抛错只 log + 标记 `_failed`。
4. **update 抛错不标记 _failed** — 60fps 偶发错可能下次自愈，只 log 不永久跳过。
5. **build 抛错标记 _failed** — 静态 View build 失败后跳过后续 build/update，
   避免每帧刷屏；`resetFailures()` 可重试。

```javascript
// Layer.update 内部
for (const v of views) {
  if (typeof v.update !== 'function') continue;
  try { v.update(store, now); }
  catch (err) {
    console.error('[Layer ' + name + '] view.update threw:', err);
    // 不标记 _failed —— 60fps 偶发错可能下次自愈
  }
}
for (const c of children) {
  try { c.update(store, now); }
  catch (err) { console.error('[Layer ' + name + '] child ' + c.name + '.update threw:', err); }
}
```

### DeadReckon — 帧率无关死推算

`vis/core/DeadReckon.js` 解决 5-10Hz SSE 数据 → 60fps 渲染的平滑问题：

- **`updateDeadReckon(x, z, speed, heading)`** — SSE 数据到达时调，写 ground-truth
- **`tickDeadReckon()`** — 每帧 rAF 调，推进 `_dr.smooth*`
- **帧率无关平滑** — `α = 1 - exp(-λ·dt)`，λ_pos=8，λ_heading=6
- **dt 钳位 0.1s** — 浏览器 tab 后台 10s 后切回，不会把车弹飞 100m
- **heading 最短路径** — 跨 ±π 时归一化到 [-π, π]，不整圈旋转
- **首帧 snap** — `init=false` 时 smooth* 直接设为 ground-truth，避免从 (0,0) lerp

3D 和 2D 共享同一 `_dr` 全局单例，保证两个视图 ego 位置完全同步。

### 坐标映射 — ENU ↔ THREE

`vis/math/Coord.js` 是唯一转换入口：
`world(x, y, z) → three(x, z, -y)`，`headingToRotationY(heading) = heading`。
完整字段语义见 [FlowBoard Scene 契约](FLOWBOARD_SCENE_CONTRACT.md#坐标系约定)。

**重要约定**：
- `sampleEdgeNodes`（Curve.js）内部已做 ENU→THREE 交换，所以
  StreetlightView/BarrierView 直接用 `p.x`/`p.z`，**不调 worldToThree**（否则双交换）
- 其他 View（VehicleView/TrafficLightView/ETCGateView）消费 entity 坐标时调 `worldToThree`

`headingToRotationY(heading)` 把 ENU heading（弧度，逆时针正）转 THREE Y 旋转。

---

## 第三部分：View 接口契约

每个 View 模块导出一个 factory 函数：

```javascript
// vis/view/XxxView.js
import { getBox, getStdMaterial, createEmissiveMaterial } from '../core/AssetFactory.js';
import { worldToThree, headingToRotationY } from '../math/Coord.js';

export function createXxxView(scene) {
  const pool = new Map();  // id → { group, ... } 闭包状态

  // 可选：静态布局 build（静态 View 用，road_network 变了才调）
  function build(rn) { /* InstancedMesh 沿路布置 */ }

  // 必选：每帧 update（动态 View 用，由 Layer 树递归调）
  function update(store, simTime) {
    // 1. 从 store 读数据（entities/ego/roadNetwork）
    // 2. diff：删除消失的实例
    // 3. 创建/更新
  }

  // 必选：清空所有实例（场景重建时调）
  function clear() {
    for (const [, entry] of pool) scene.remove(entry.group);
    pool.clear();
  }

  // 可选：销毁（Layer.dispose 递归调；若无则退化为 clear）
  function dispose() { clear(); /* 释放 geometry/material */ }

  return { build, update, clear, dispose };  // 按需导出
}
```

**View 分两类**：
- **静态布局 View**（road/ground/connector/streetlight/barrier/viaduct）— 只 `build`，
  roadNetwork hash 变了才重建。不挂 Layer 树的 update 路径（无 update 方法被跳过）。
- **动态更新 View**（vehicle/trafficLight/etcGate）— 每帧 `update`，
  挂到 Layer 树由 `tickAnimation → rootLayer.update` 递归调用。

---

## 第四部分：扩展指南 — 加新 View

### 加一个动态 View（每帧更新，如行人）

1. 写 `vis/view/PedestrianView.js`，导出 `createPedestrianView(scene)` 返回 `{ update, clear }`
2. 在 SceneDirector.js 顶部 `ViewRegistry.register('pedestrian', createPedestrianView)`
3. 在 Layer 挂载表加一行：`['agent', ['vehicle', 'pedestrian']]`
4. 完成。`tickAnimation` 会自动每帧调 `pedestrian.update(store, now)`，
   抛错只 log 不传染 vehicle。

### 加一个静态 View（沿路布置，如路牌）

1. 写 `vis/view/SignpostView.js`，导出 `createSignpostView(scene)` 返回 `{ build, clear }`
2. SceneDirector.js 注册 + 挂到 road Layer（`['road', [..., 'signpost']]`）
3. 在 `update()` 的普通道路分支加 `signpostView.build(rn)`（走 `ViewRegistry.safeCall`）
4. 完成。

### 换一辆车模型

`VehicleView.js` 的 `GLTF_TYPE_MAP` 控制车型映射：

```javascript
const GLTF_TYPE_MAP = {
  ego: 'su7',    // ego 用 SU7
  car: 'sedan',
  suv: 'suv',
  truck: 'truck',
};
```

1. 把新 glTF 文件（如 `porsche.glb`）丢到 `tools/flowboard/models/`
2. 改 `GLTF_TYPE_MAP.ego = 'porsche'`
3. 只要新模型符合节点命名约定（`wheel_FL/FR/RL/RR`、`brakelight_L/R`、
   `turnsignal_FL/...`），车灯闪烁、车轮滚动、刹车灯都会自动联动

当前 ego 默认使用 `tools/flowboard/models/su7/sm_car.gltf`。这是来自
[Yechuanjie/xiaomi-su7](https://github.com/Yechuanjie/xiaomi-su7) 的授权展示资产，
使用 `EXT_meshopt_compression`，由 `bootstrap.js` 注册的 MeshoptDecoder 解码。
该模型把左右轮合并为前后两个轮轴网格，`models.js` 在加载时包装为
`axle_front/axle_rear`，因此仍复用统一的前轴转向、全轮滚动和灯光契约。前端消费
scene 的 `speed`（m/s）字段按真实渲染帧间隔推进轮胎，并将 `steer` 1:1 映射到
前轴；加载失败时回退到
现有的程序化 `su7.gltf`。

SU7 运行时有两条性能/材质保护：缓存模型只在车辆首次切换到 glTF 时 clone，
不会在每帧复制整车层级；每个实例拥有独立材质，车漆升级会保留原始 glTF
纹理、透明度和多材质分组，黑色内饰/饰件不强制转换成高反射车漆。这样既避免
软件 WebGL 下的 CPU 卡顿，也避免材质被共享实例或错误的 PBR 转换污染。
默认还启用 clean exterior：移除带文字的车漆 AO 贴图以及独立车牌/Logo 网格，
保留原车漆、车灯、轮毂和车身结构。SU7 原始资产的 `Light/LightGlass` 节点会直接复用真实灯罩材质，分别承接近光灯和
刹车灯；只有原资产没有左右语义的转向灯才补四角 overlay，避免替换真实灯具。
`lights` 位掩码和 `brake` 字段驱动亮灭，转向灯按 1.5 Hz 闪烁。真实灯罩保留原始 emissive 纹理，
但使用非色调映射的独立强度（近光 8、刹车 6）和双面材质，确保在白天 HDRI/ACES 场景中仍清晰可见。

---

## 第五部分：历史记录（Phase 2-4 增量重构，已落地）

### `scene` 数据结构（真实 3D 仿真）

`monitor` 在 `metrics.scene` 导出真实仿真场景，FlowBoard 据此渲染车辆、道路、
设施和 LiDAR。字段、坐标系与兼容规则由
[FlowBoard Scene 契约](FLOWBOARD_SCENE_CONTRACT.md)唯一规定；本历史章节不再复制
schema，避免架构说明与数据契约分叉。

### 共享道路几何（Phase 2 — 已落地）

此前 `control` / `planning` / `monitor` 三个节点各自调用 `scenario_load()` 读取弯道参数，导致：

1. **数据不一致** — 修改场景文件后，三节点可能读到不同版本（缓存、路径差异）。
2. **字段名冲突** — vehicle/state JSON 中混入 `road_curve_sx/len/off`，污染车辆遥测。
3. **启动顺序依赖** — 后启动的节点可能错过初始弯道参数。

**修复方案：**
- 新增 `road/geometry` topic（Type ID `0x80AD5C12u`），JSON 格式：
  ```json
  {"curve_start_x":150.0,"curve_length_m":260.0,"curve_offset_m":9.0,
   "lane_width":3.5,"lane_count":2}
  ```
- `sim_world_node` 为**唯一发布者** — init 时立即发布一次，之后每 50 cycle（≈1Hz）重发。
- `control` / `planning` / `monitor` 移除 `scenario_load()` 中的弯道读取，改为订阅 `road/geometry`。

**关键教训：** dlopen 单进程模式下所有节点共享同一个 `MessageBus`，订阅者总数受 `MSG_BUS_MAX_SUBSCRIBERS`（默认 32）限制。本轮重构中 monitor 的 `road/geometry` 订阅因总订阅数（33）溢出而静默失败，已上调至 128。

### 统一航位推算（Phase 3 — 已落地）

前端以 ~10Hz 接收 SSE 数据，但渲染以 60fps 运行。如果每帧直接渲染最新数据，车辆会在数据帧之间**冻结**。此前的航位推算状态分散在三个模块中。

**修复方案 — 单一引擎 `vis/core/DeadReckon.js`：**

```text
数据到达 (SSE ~10Hz)
    │
    ▼
app.js sync2DTarget()
    ├─ updateDeadReckon(x, z, speed, heading)   ← 写入 ground-truth
    │   (dedup + first-sample snap)
    │
    └─ 每帧 rAF (3D 和 2D 各自调用)
        │
        ▼
    tickDeadReckon()
        ├─ 速度外推: targetX = lastX + speed * elapsed
        ├─ 帧率无关平滑: smooth += (target - smooth) * (1 - exp(-λ·dt))
        └─ 角度环绕: dh 归一化到 [-π, π]
        │
        ▼
    vis/main.js (3D) + scene2d.js (2D) 读 _dr.smooth*
```

**关键设计决策：**
1. **帧率无关平滑公式** — `α = 1 - exp(-λ·dt)`，λ=8（位置）、λ=6（heading）
2. **dt 钳位 0.1s** — 浏览器 tab 后台 10s 后切回，不会把车弹飞 100m
3. **单一馈入点** — `app.js sync2DTarget()` 是唯一调用 `updateDeadReckon()` 的地方
4. **首帧 snap** — `init=false` 时 `_dr.smooth*` 直接设为 ground-truth
5. **heading 最短路径** — `while (dh > π) dh -= 2π; while (dh < -π) dh += 2π;`

### 单一 `window.flowboard` 命名空间（Phase 4 — 已落地）

此前每个模块文件底部做 `window.X = X` 一连串 monkey-patch（30+ 个全局），导致命名冲突、Node.js 加载报错。

**修复方案 — 单一 `window.flowboard` 命名空间 + ES Module 内部通信：**

`app.js` 顶部统一 import 所有模块，fan-out `setTopoData(d)` 到 3D/2D/charts。
HTML inline `onclick` 全部改走 `window.flowboard.X()`，集中式重命名安全。

### vis/ 模块树重构（Phase 4+ — 已落地）

历史上 3D 渲染集中在 `scene3d.js` 一个 God Object（~2000 行），导致：
- 一个 View 坏了整个 3D 崩
- 难以定位 bug（所有逻辑耦合在一个文件）
- 无法单独测试某个 View 的逻辑

**重构方案 — 6 步小步快走**（详见 git log）：

1. SceneDirector 数据校验（`_warnOnce` + 8 项 schema）
2. DeadReckon 下沉到 `vis/core/DeadReckon.js`，`tickAnimation` 内聚到 SceneDirector
3. `Coord.worldToThree` 统一坐标映射
4. StreetlightView + BarrierView（InstancedMesh 沿路布置）
5. 纯函数抽离（VehicleLights + FrameValidator，可单测）
6. 文档 + 进度索引

**架构升级 — Layer 对象树 + ViewRegistry 插件化**：
- 引入 `Layer.js`（Qt 对象树 + 递归 dispose + 错误隔离）
- SceneDirector 改用 4-Layer 树驱动每帧 update
- 所有 10 个 View 挂到完整 Layer 树，`dispose()` 递归清理
- ViewRegistry 管插件注册，新增 View 只需 `register + addView`

**测试覆盖**（6 个测试文件，188 case，CI vis-js-tests job 守护）：
- `vis_director_validation.test.mjs` (46) — validateFrame 纯函数
- `vis_director_layer.test.mjs` (42) — SceneDirector × Layer 集成
- `vis_layer.test.mjs` (40) — Layer 对象树行为
- `vis_view_registry.test.mjs` (37) — ViewRegistry 插件注册
- `vis_vehicle_lights.test.mjs` (18) — 车灯位掩码
- `vis_geometry.test.mjs` (5) — 坐标映射 + 顶点法线

---

## 第六部分：感知标注覆盖层（2D + 3D 对称，Phase 5 — 已落地）

2D 和 3D 视图共享同一套感知标注风格，数据源一致（`store.entities`），视觉风格统一为绿色调 `#00ff88`。

### 2D 感知标注（`scene2d.js`）

```
2D 俯视图叠加层：
├── 雷达扫描扇形     — 半透明绿色扇形，从 ego 向前扫描，前沿线跟随动画旋转
├── 传感器 FOV 锥体  — 浅蓝色锥形覆盖区，带虚线边缘（前方摄像头/LiDAR 覆盖范围）
├── 检测射线         — 从 ego 到每个目标的虚线，绿色渐变（近淡→远亮），虚线流动动画
└── 感知角标框       — 替换原来朴素的简单矩形框：
    ├─ 四角绿色 bracket（带 shadowBlur 辉光）
    ├─ 前方脉动指示条（每个实体独立相位）
    ├─ 左上角 TYPE 标签
    ├─ 右下角 距离标签（单位 m）
    └─ 相对速度箭头（相对 ego 运动方向）
```

**实现细节**：
- 角标框使用 `ctx.shadowColor` + `shadowBlur` 实现辉光效果，不额外消耗 draw call
- 脉动指示条使用 `0.5 + sin(frame * 0.08 + i) * 0.3` 独立相位，避免所有实体同步闪烁
- 检测射线使用 `lineDashOffset` 动画实现流动效果
- 雷达扫描使用 `RadialGradient` 渐变填充，降低视觉侵入性

### 3D SR 感知与车周特效层（`PerceptionView.js` + `EffectView.js`）

```
3D SR 世界模型覆盖层（注册到 agent 层，每帧更新）：
├── 3D 三轴角标框      — 单 THREE.LineSegments draw call 渲染最多 32 个感知目标
│   ├─ 每个目标 8 个顶/底三轴短臂 L 角标（48 顶点/目标，随车体朝向旋转并贴合路面高程）
│   └─ 距离衰减与配色统一取自 tokens.js (SCENE)
├── 柔和精灵 LiDAR 点云 — 0.12m 世界尺度径向渐变圆点（支持真实点云高度渐变 + 目标受照面轮廓扫描点）
├── 多模态 3D 预测流光带 — 单索引网格合批渲染 Frenet 多模态轨迹（lane_keep / cut_in / yield_decel）
│   ├─ 主模态宽 0.21m→0.14m，次模态宽 0.14m→0.09m，贴地抬升 0.15m
│   └─ BEV 正交视角自动按 1.8× 拓宽保证远距清晰可读
├── 传感器前视视场包络  — 前保险杠 36m 扇区 + 距离脉冲弧 + 贴地弱目标连线
└── 车周贴地安全/天气特效（EffectView.js）
    ├─ 旁车切入贴地双 V 警示翼（切入侧法线贴地边条 + 双 V 导流翼标）
    ├─ 紧急制动车尾贴地红光晕 & 双闪警示
    └─ 雨暴天气双后轮高速轮胎水雾尾迹（全局雨丝/涟漪归口 SkyEnv.js 统一渲染，零重复粒子）
```

**关键实现细节**：
- 所有几何体使用 `BufferGeometry` + `BufferAttribute`，每帧更新 position 而不重建
- `setDrawRange` 控制可见顶点数，避免空实体浪费 draw call
- 角标框 4 个角 × 每个角 2 条线段（竖 + 横）= 8 条线段 × 2 端点 = 16 顶点/实体
- 检测射线使用 `vertexColors` 材质，一次 draw call 包含多条射线

---

## 综合 3D 场景展示（Scenario Showcase）

`tools/flowboard/showcase.html` 是一个**综合展示页**：无需启动 C 管道，直接在
浏览器里 3D 预览 `scenarios/*.json` 里的**全部场景**，左侧列表点选切换。

天空穹顶使用相机相对方向计算渐变，因此车辆沿长道路行驶时地平线不会随世界
坐标漂移；`visibility_m` 作为 FogExp2 的 5% 透射距离，和传感器/评测使用的
场景能见度保持同一量纲。默认 chase 视角采用略宽 FOV 和较小俯角，保留道路
消失点与车辆比例的真实驾驶构图。时段太阳角按东升、正午天顶、西落映射，
保证正午光照不会错误地贴在地平线上；草地使用确定性低频程序纹理提供近景
尺度线索，不增加外部资源依赖。

### 为什么可行

3D 渲染（`SceneDirector`）完全数据驱动，只消费一帧 `metrics.scene`
（`road_network` + `ego` + `entities` + `construction_zones` + `lighting` +
`weather` + `visibility_m`）。FlowBoard 场景标题栏可切换白天/黄昏/夜晚及
晴/阴/雨/雪/雾；设置经 `/api/environment` 写入 flowsim，flowsim 再发布
权威 `environment/state`。感知模型按能见度降低 camera 有效信息量，planning
按雨雪/低能见度降低轨迹速度，车辆在黄昏、夜间、雨雪和雾天自动开启近光灯，
浓雾自动开启雾灯。
而每个 `scenarios/*.json` 已携带 `road_network` / `ego` / `actors` /
`traffic_lights` / `construction_zones`——与后端 flowsim 运行时发布的 scene 帧
**同源**。因此把「静态场景定义」转成「一帧快照」即可复用整条渲染链路。

### 数据链路

```
scenarios/*.json  ──build_showcase.py──►  showcase/index.json + scenes/<stem>.json 分片
                                                   │ (浏览器先拉清单，点选才拉分片；地图 maps/<id>.json 去重一份)
                                                   ▼
                          js/showcase/sceneAdapter.scenarioToTopoData(raw)
                                                   │
                                                   ▼
                              vis/main.js update3D({metrics:{scene}})
                                                   │
                                                   ▼
                                        SceneDirector 渲染
```

### 关键文件

| 文件 | 作用 |
|------|------|
| `tools/flowboard/showcase.html` | 展示页（场景列表 + 3D 画布 + 相机切换） |
| `tools/flowboard/js/showcase/sceneAdapter.js` | **转换唯一事实源**：场景 JSON → scene 帧（纯函数） |
| `tools/flowboard/js/showcase/main.js` | 展示控制器：拉清单、建列表、点选渲染 |
| `tools/build_showcase.py` | 由 scenarios + suite 生成 `showcase/index.json` + 场景/地图分片（首屏只拉清单+当前场景） |
| `tests/vis_showcase_scenes.test.mjs` | 门禁：每个场景都能无异常 update+tick，且 index/分片未过期 |

### 静态快照约定

展示页不跑仿真，`sceneAdapter` 把 actor/ego 的速度分量 `vx/vy` 归零——否则
死推算（`DeadReckon`）会用速度逐帧外推位置，车辆会永久漂走。车头 `heading`
在归零前由速度向量（或显式字段）算好并写入，保证朝向正确。

### 用法

```bash
python3 tools/build_showcase.py         # 场景改动后重新生成清单
# 启动 flowmond（scripts/demo.sh 或 ./build/bin/flowmond --html-path ...）后：
#   浏览器打开 http://localhost:8800/tools/flowboard/showcase.html
#   （或从主面板 FlowBoard 左上角「综合 3D 场景展示」入口进入）
```

### 门禁

`tests/vis_showcase_scenes.test.mjs` 已并入 `npm run vis:check:smoke` /
`vis:check:all`：逐个把磁盘上的 `scenarios/*.json` 经 `sceneAdapter` 喂进
`SceneDirector` 做 update + 连续 tick，任一帧抛错即 FAIL；并校验
`showcase/scenes/<stem>.json` 分片内嵌 raw 与磁盘一致（防 `build_showcase.py` 忘跑）。
