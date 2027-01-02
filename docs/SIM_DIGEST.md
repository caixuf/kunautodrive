# Sim Digest — 仿真基础层 invariant 与调试可视化

> 模块: `modules/adas_nodes/flowsim/sim_digest.{h,cpp}`
> 调用方: `flowsim_node.cpp`（init 阶段 + 每帧主循环）
> 目的: 把"眼睛会检查的位置关系"编码为数值断言，错一个符号即 FAIL；
>       附带调试可视化（ASCII 俯视）。

## 1. 数据模型

### 1.1 静态场景 digest — `StaticDigest`

几何变更时构建一次（`flowsim_node.cpp` 在 esmini 网络加载后调用）。

| 字段 | 类型 | 说明 |
|------|------|------|
| `lanes` | `vector<LaneDigest>` | 每条车道的中线采样 + 宽度 + 边界类型 |
| `markings` | `vector<RoadMarkingDigest>` | 路面标线（虚线/实线/双黄） |
| `traffic_lights` | `vector<TrafficLightDigest>` | 红绿灯位置与受控车道 |
| `drivable_poly_x/y` | `vector<double>` | 可行驶区多边形外扩（外沿 +20m 留白） |
| `road_half_width` | `double` | 全局路面半宽（取最大车道数 × 3.5 × 0.5） |

**LaneDigest**:
```cpp
struct LaneDigest {
    int    id, road_id, lane_id;
    std::vector<double> centerline_x, centerline_y;  // 沿 s 每 10m 采样
    double width;                    // 车道宽（标准 3.5m）
    int    left_boundary_type;       // 0=虚线 1=实线 2=双黄
    int    direction;                // +1 正向 / -1 反向
};
```

**TrafficLightDigest**:
```cpp
struct TrafficLightDigest {
    int    id;
    double x, y;          // 灯杆世界坐标（ENU）— ASCII 渲染定位
    double heading;       // 灯杆朝向（rad）— ASCII + invariant 检查
    int    controlled_road_id, controlled_lane_id;
};
```

> **P2 清理 + 闭环调试恢复**：`x / y / heading` 曾在 P2 清理时被移除（认为"无
> 读取者"），但 ASCII 俯视渲染需要位置才能在网格上画灯，导致闭环调试"灯杆落在
> 路面外/不与车辆重叠"问题无从下手。现已恢复 `x / y / heading`（位置静态，
> build_static_digest 一次性填）；动态相位走 `DynamicDigest::traffic_light_states`
> 每帧刷新。仍移除 `z`（灯杆高度，对俯视渲染无意义）和把 `phase` 改名
> `phase_state` 放到 `TrafficLightStateDigest`，避免静态/动态字段混在一个 struct。

### 1.2 红绿灯动态相位 — `TrafficLightStateDigest`

每帧由 `build_dynamic_digest` 从 `Entity::phase_state` 提取，与
`StaticDigest::traffic_lights` 按 id 关联供 `render_ascii_overhead` 画 G/Y/R 字符。

```cpp
struct TrafficLightStateDigest {
    int    id;
    int    phase_state;   // 0=绿 1=黄 2=红（与 Entity::phase_state 一致）
    double phase_timer;   // 当前相位剩余时间 (s)
};
```

### 1.3 动态演员 digest — `DynamicDigest`

每帧构建（digest 块内，每 20 帧 ≈ 1s）。

```cpp
struct ActorDigest {
    int    id, type;              // type: 0=ego 1=car 2=suv 3=truck 4=pedestrian
    double pos[3];                // 世界坐标 [x,y,z]
    double bbox[3];               // 尺寸 [L,W,H]
    double heading;               // 朝向 (rad)
    double vel[2];                // [vx, vy]
    double speed;
    int    road_id, lane_id;
    double lateral_offset;        // 横向偏移
    double s;                     // 沿路里程
    double rotation_y;            // 给 THREE 的 rotation.y
    int    route_dir;             // +1 顺行 / -1 对向 / 0 未上 route
    uint32_t last_teleport_cycle; // 显式传送标记（choreography/recycle_npc）
};

struct DynamicDigest {
    double sim_time;
    int    frame;
    bool   ego_centered;
    double origin[2];
    std::vector<ActorDigest> actors;
    std::vector<TrafficLightStateDigest> traffic_light_states;  // 红绿灯相位（每帧）
};
```

> **P2 清理**：移除了 `ActorDigest::yaw_rate / accel / ai_state` —
> yaw_rate/accel 仅 `build_dynamic_digest` 写入（恒为 0），invariant 检查用
> `(ca.heading - pa->heading) / dt` 本地计算；ai_state 由 `scene_pub.cpp::npc_state_str()`
> 独立发布到前端，与 digest 无关。

## 2. Invariant 检查

`flowsim_node.cpp` 每 20 帧跑一次完整 invariant，避免每帧序列化开销过大。
失败详情写入 stderr 供 `demo_evaluator.py` 捕获。

### 2.1 静态 invariant — `check_static_invariants(sd)`

| # | 检查 | 容差 |
|---|------|------|
| 1 | 车道宽 ∈ [2.5, 4.0]m | 硬约束 |
| 2 | 边界类型自洽（同向分隔=虚线、外沿=实线、对向=双黄） | 枚举匹配 |
| 3 | 虚线段长 ~3m，间距 ~6–9m | ±10% |
| 4 | 可行驶区多边形闭合、不自交 | 几何检查 |
| 5 | 红绿灯朝向 · 车道方向 < 0（面向来车） | 点积符号 |
| 6 | 没有物体堆在 (0,0,0) | 坐标非零 |
| 7 | 每条 lane 中线落在可行驶多边形内 | 几何包含 |

> P2 清理：原检查 5"路面高程连续"已删除 — 其依赖的 `height_samples_z` 从未被填充，
> 该 if 块恒不执行属死分支。

### 2.2 单帧空间 invariant — `check_spatial_invariants(dd, sd, roads)`

| # | 检查 | 容差 |
|---|------|------|
| 1 | `|z − roadHeight(x,y)| < ε` | 浮空/埋地 | ε=0.5m |
| 2 | `|lateral_offset| ≤ 半路宽 + 裕量` | 飞出路面 | ε=1.0m |
| 3 | `rotationY == headingToRotationY(heading)` | ENU→THREE 符号翻错 | 精确 |
| 4 | `0 ≤ speed ≤ 1.5×限速` | 超速/呆滞 | 限速=22 m/s |
| 5 | `bbox ≈ 标准尺寸` | 尺度错 | Car=[4.5,1.8,1.5] Ped=[0.5,0.5,1.7] |
| 6 | 两 actor bbox 不重叠 | 穿模/重叠 | OBB SAT |

### 2.3 运动方向 invariant — `check_motion_direction(dd, sd, roads)`

| # | 检查 | 阈值 |
|---|------|------|
| 1 | `dot(forward(heading), vel/|vel|) > cos(30°)` | 车头≈前进方向 |
| 2 | `dot(forward(heading), lane_dir) > cos(45°)` | 与车道方向一致 |
| 3 | `sign(lane 允许方向) == sign(沿 s 前进)` | 不逆行 |

### 2.4 时序 invariant — `check_temporal_invariants(prev, curr, dt)`

需要连续两帧，从第 2 帧开始（`flowsim_node.cpp` 在 cycle=1 初始化 prev）。

| # | 检查 | 容差 |
|---|------|------|
| 1 | `Δpos ≈ vel × dt` | 不瞬移 | ε=1.0m |
| 2 | `|Δpos| ≤ v_max × dt` | 不超速瞬移 | v_max=50 m/s |
| 3 | `|Δheading| ≤ yaw_max × dt` | 朝向不瞬变 | yaw_max=π rad/s |
| 4 | `accel ∈ [−8, +4] m/s²` | 运动学可行 | 硬约束 |

**传送窗豁免**：`ActorDigest::last_teleport_cycle` 标记 choreography beat 或
`recycle_npc` 传送的 cycle。传送落在 [prev.frame, curr.frame] 采样窗内时，
该 actor 本间隔的检查 1/2（Δpos）、3（Δheading）、4（accel）一并跳过——
传送是位姿（位置+朝向）整体不连续，落位朝向取新路段切线、与旧切线可差
任意角，旧朝向在新位置无物理意义，recycle 同步清零 speed 从静止起步
（设计内不连续，非 bug）。豁免不是静默的：本会 FAIL 的 Δheading 豁免
计入 `InvariantResult::teleport_exemptions` 并在 details 留
`EXEMPT actor… Δheading=…` 明细行，误豁免可审计。窗外/过期标记的
朝向 snap（lane0 h 翻转、seam 跳变等非传送跳变）照常 FAIL，ego 机动
不豁免 heading。offroute 穿盒落位是物理连续到达，不打传送标记（§2.5）。

### 2.5 offroute 路口穿盒过渡契约 — `step_offroute_transition_core`

支路 NPC（`route_dir == 0`）在无连接道路边界续接中央 route 时的过渡契约，
实现在 `modules/adas_nodes/flowsim/offroute_continue.h`。核心不变量：
**全程位置连续、不打 teleport 豁免**，§2.4 时序 invariant 对过渡全程可检。

**触发**：`select_offroute_route_continuation` 按接缝几何选续接段端点
（沿轨间隙 approach 侧 ≤25m、overshoot ≤2m、横向偏差 ≤12m、
`cos(Δheading) > 0.85`、高程差 ≤2.2m），选方向车道后落点须过
15m 登记净空（`has_spawn_clearance`）。落点距当前位置 >1.5m 时不瞬移：
登记落点（`offroute_transition = true`，`route_dir` 保持 0），由
`step_offroute_transition` 世界系直行穿过路口盒；≤1.5m 直接落位。
穿盒每 tick 位移 ≤ `speed*dt`（先撤销 `step_bicycle` 本 tick 的重复积分，
防双倍速），heading 向行驶方向渐变、z 向落点插值；落位时 relocate 到
落点段，heading 向车道切线以 0.6 rad/s 限速对齐——落位 tick 对不完的
残差由 `offroute_heading_align` 标记，`npc_ai` 后续 tick 继续以同一速率
向当前道路切线 blend（切线随位置更新），不无条件覆写 snap；直接落位
（≤1.5m）同样走这条对齐路径。

**hold**：以下三种情形都累计 `offroute_wait_time`，不再只认 `speed == 0`：

- 到达落点（距离 ≤ 到达半径）但落点 6m 到达净空被占（同高程层车辆；
  NPC 身后排队的跟随车不算占用——落点在其前方）：速度清零停在盒口；
- 盒内 `speed == 0`（前车/信号灯停住）；
- 低速蠕行无进展：`speed < 0.5 m/s`（含 0.01–0.1 m/s 的 IDM 蠕行）。
  蠕行期间仍按 `speed*dt` 前进、只是计时不重置；`speed ≥ 0.5 m/s`
  才算有效移动并清零计时。穿盒距离有界（≤25m 接缝间隙），0.5 m/s
  以上必然在有限时间内到达，不存在慢速活锁。

**合法停车区分（设计取舍）**：停滞若能被自身 AI 状态解释为合法交通
行为——`StopForTL`（红灯）、`Follow` 且有前车（排队）、`Yield`
（让行）——逃逸从 5s 拉长到 **120s**（越过场景最长红灯
`urban_challenge` 的 `red_s=100s` + 排队消散），WARN 阈值同步拉长到
105s，连 100s 长红灯也不刷屏、不被传送。理由：
放弃过渡会把车交回 continuation / stub-loop 重试，stub-loop 是传送——
把合法排队/等红灯的车传送走比让它多等更伤。代价：互让死锁这类
「状态合法但实际卡死」的情形最长在盒内停 120s（105s WARN 点名），
有界且可观测。无解释停滞（Cruise/Stopped、无前车的 Follow 等）
维持 2s WARN 一次、5s 逃逸。到达 hold 的占用者若自身处于
红灯/排队/让行状态，放弃超时同样拉长到 120s（硬环一空仍从 5s 起
可落位，见下表）。

**到达半径封顶**：hold 期间到达半径放宽到**进入 hold 前最后一 tick 的
实际步长**（`offroute_pre_hold_step_m`，hold episode 内冻结），净空一
释放即可落位、不依赖 AI 先加速；不用 `target_vx*dt` 放大——静止车辆
`target_vx=25` 时旧口径单 tick 跳 1.25m，会自爆 §2.4 temporal
invariant。高速接近急停冻结的步长本身也可达 1.25m（25 m/s），故
hold 期到达半径另加**绝对上限 0.9m**（低于 §2.4 静止阈值 1.0m）：
静止落位单 tick 跳距永不超过 0.9m。没移动过就进 hold 的车辆到达
半径只有 0.05m 地板，恢复靠 AI 重新加速穿盒。

**hold WARN 限频**：每 episode 一次之外另有跨 episode 30s 冷却
（`offroute_warn_cooldown_s`）——间歇蠕行反复重置 episode 闩锁曾
120s 刷 24 条 WARN；冷却内抑制 hold WARN，放弃/超时 WARN 不抑制。

**超时逃逸**：hold 累计达超时不再无限冻结在路口盒内——

| 情形 | 逃逸动作 |
|------|----------|
| 到达 hold（≥5s），落点硬净空环 2.5m 内无人 | 落位（WARN `reason=arrival_hold_timeout_land`） |
| 到达 hold，硬环 2.5m 内仍有人 | 放弃过渡（占用者排队中 120s、否则 5s）：`offroute_transition = false`，`route_dir` 保持 0，交回 continuation / stub-loop 重试；重新登记需 15m 净空，落点仍被占时不会立即再进 hold |
| 盒内 `speed == 0` / 蠕行无进展超时 | 放弃过渡，同上交回重试（合法停车 120s、无解释 5s） |
| 落位 relocate 失败 | 放弃过渡，计时清零，WARN `reason=relocate_failed` |

**硬环 2.5m 的逃逸取舍**：2.5m 是中心距、小于车长（4.6m），超时落位时
占用者在同车道前方 2.5–6m 处，车身可能重叠——这不是净空保证，而是
「宁可贴着队列落位、由后续跟车 IDM / 碰撞冷却处理，也不在路口盒内
永久冻结」的逃逸取舍。硬环只防中心近乎重合的叠车；放大硬环会让
到达 hold 更常走放弃→stub-loop 传送，代价更大，故保留 2.5m 并在此
明说残差。

**WARN 契约**：放弃、超时落位、relocate 失败都打 WARN，无静默状态
残留；hold 每 episode 只 WARN 一次。所有 WARN 以 `actor=<scenario_id>`
（场景 actor 号）定位车辆，附 `pool_id`、落点、等待时长、`reason`、
占用者 `occupant_actor=<scenario_id> occupant_dist=<距落点 m>`；
无占用者时写 `occupant_actor=none occupant_dist=none`（不打
`occupant=-1`）。首条 hold WARN 附 `escape=...` 写明逃逸方向与时限。
`reason` 原文全集（日志与本文互链，改字符串须同步本节）：

| reason | 含义 |
|--------|------|
| `arrival_occupied` | hold：到达落点但 6m 净空被占 |
| `speed_zero` | hold：盒内速度为 0 |
| `creep_no_progress` | hold：低速蠕行无进展（<0.5 m/s） |
| `arrival_hold_timeout_land` | 超时逃逸：硬环无人，落位 |
| `arrival_occupied_hard_blocked` | 放弃：硬环仍有人 |
| `speed_zero_timeout` | 放弃：速度为 0 超时 |
| `creep_no_progress_timeout` | 放弃：蠕行无进展超时 |
| `relocate_failed` | 放弃：落位 relocate 失败 |

恢复移动、落位、放弃、recycle 均清零计时与 WARN 闩锁。

**与 seam 过渡的区别**：`seam_transition` 是 route 内 NPC
（`route_dir != 0`）跨段接缝时参考线 offset 台阶的横向渐变吸收——
全程留在 Frenet / `road_pos` 坐标内，只动横向 offset；offroute 过渡
是无 route 归属的 NPC 在世界系纵横向穿盒、落位后才重新加入 route。
两者触发条件、坐标系、状态字段互不共享，不要混用。

## 3. 调试可视化

### 3.1 ASCII 俯视渲染 — `render_ascii_overhead(sd, dd, w=80, h=40)`

终端调试用，无需 GUI。3D pipeline 运行时 `flowsim_node.cpp` 自动调用，
每秒覆盖写入 `/tmp/flow_ascii_overhead.txt`。

**渲染规则**：
- 等比缩放保持纵横比，沿车道中心线 + 红绿灯位置扫描极值 + 20m 留白
  （灯杆落在路面外侧 7m+，不纳入扫描会被裁出画面）
- 车道线：`-` 普通车道，`#` 双黄线
- 红绿灯：`G` 绿 `Y` 黄 `R` 红（位置取 `sd.traffic_lights[i].(x,y)`，
  相位取 `dd.traffic_light_states` 按 id 关联）
- 演员标记：
  - `E` = ego
  - `*` = pedestrian
  - `> < ^ v` = 车辆朝向（cos/sin > 0.7 主方向）
  - `7 L J \` = 对角朝向
- 绘制顺序：车道线 → 红绿灯 → 演员（车辆字符会覆盖同格灯字符，看到 `E`/`C`
  覆盖 `G/Y/R` 即说明灯杆落在路面内与车重叠，是闭环调试要抓的 bug）
- Unicode 边框 `┌─┐│└─┘` + 图例 + frame/time 信息

**示例输出**（`straight_road.json` frame 80, time 3.95s）：
```
┌──────────────────────────────────────────────────────────────────────────────┐
│ E>>*-<------------------------------------------------------------------------ │
│                                                                                │
│ ...                                                                             │
└──────────────────────────────────────────────────────────────────────────────┘
E=ego C=car *=pedestrian ><^v=朝向 -=车道线 #=双黄 G/Y/R=灯(绿黄红)
frame:80 time:3.950000
```

> **闭环调试恢复**：原 P2 清理移除了红绿灯 RYG 标记（连带 `TrafficLightDigest::x/y/phase`
> 字段），导致"灯杆落在路面内与车重叠"问题在 ASCII 视图里看不到。现已恢复
> （`x/y/heading` 回到 `TrafficLightDigest`，相位走 `TrafficLightStateDigest`），
> 可直接 `cat /tmp/flow_ascii_overhead.txt` 看灯杆与车辆相对位置。

### 3.2 查看方式

```bash
# 3D pipeline 运行时
cat /tmp/flow_ascii_overhead.txt
watch -n 1 cat /tmp/flow_ascii_overhead.txt   # 实时刷新
```

## 4. 调用流程

```cpp
// flowsim_node.cpp init 阶段
g.static_digest = flowsim::build_static_digest(g.roads, g.route, g.pool);
auto static_inv = flowsim::check_static_invariants(g.static_digest);
if (static_inv.failed > 0) { /* LOG_WARN + stderr */ }

// flowsim_node.cpp 主循环（每 20 帧）
if (g.cycle % 20 == 0 && g.digest_initialized) {
    auto dd = flowsim::build_dynamic_digest(g.pool, sim_time_s, g.cycle, true);
    // 单帧 invariant
    flowsim::check_spatial_invariants(dd, g.static_digest, &g.roads);
    flowsim::check_motion_direction(dd, g.static_digest, &g.roads);
    // 时序 invariant（需 prev）
    if (g.prev_dynamic_digest.actors.size() > 0) {
        flowsim::check_temporal_invariants(g.prev_dynamic_digest, dd, DT * 20);
    }
    // ASCII 俯视自动写入 /tmp/flow_ascii_overhead.txt
    auto ascii = flowsim::render_ascii_overhead(g.static_digest, dd, 80, 40);
    /* fopen + fputs + fclose */
    g.prev_dynamic_digest = std::move(dd);
} else if (!g.digest_initialized && g.cycle == 1) {
    g.prev_dynamic_digest = flowsim::build_dynamic_digest(g.pool, sim_time_s, 0, true);
    g.digest_initialized = true;
}
```

## 5. 相关文件

| 文件 | 角色 |
|------|------|
| `modules/adas_nodes/flowsim/sim_digest.h` | 公开 API：结构体 + 函数声明 |
| `modules/adas_nodes/flowsim/sim_digest.cpp` | 实现：digest 构建 + invariant + ASCII |
| `modules/adas_nodes/flowsim_node.cpp` | 调用方：init 构建 static_digest，主循环每 20 帧跑 invariant + 写 ASCII |
| `ci/evaluators/demo_evaluator.py` | 解析 stderr 的 invariant 失败详情 |
