# KunAutoDrive API 快速参考

## 17 模块 API 地图

本表把后端 17 模块逐个对齐到**公开头文件**（`include/`，共 74 个 `.h`）
与**权威文档**，保证每个模块都有入口；下文各节是高频 API 速查。分数为两席独立评审账（17/17 达标，⑫⑰ 于 2027-01-02 复评 9.1/9.2 转达标，
详见根 README 质量账）。

| # | 模块 | 公开头文件（入口） | 权威文档 | 速查覆盖 |
|---|------|--------------------|----------|----------|
| ① | IPC / 共享内存 / 消息总线 | `message_bus.h` `ipc_channel.h` `shm_arena.h` `topic_bridge.h` `topic_registry.h` | [book/05](book/05_message_bus.md) · [book/07](book/07_ipc_channel.md) | 下文 Message Bus 节 |
| ② | 调度 / 任务 / 协程 / 时钟 | `scheduler.h` `task_interface.h` `task_manager.h` `coroutine_task.h` `clock_service.h` | [book/10](book/10_coroutine.md) · [book/11](book/11_scheduler.md) · [book/09](book/09_clock_service.md) | 下文 Scheduler 节 |
| ③ | 状态机 / 健康 / 降级 / 安全证据 | `state_machine.h` `health.h` `safety_evidence.h` `error_codes.h` | [book/04](book/04_state_machine.md) · [book/18](book/18_safety_envelope.md) · [SAFETY_CASE_L3.md](SAFETY_CASE_L3.md) | 下文 State Machine 节 |
| ④ | 跨机传输 / 发现 / 序列化 / 消息契约 | `transport.h` `network_transport.h` `discovery.h` `serializer.h` `msg_schema.h` `proto_support.h` `net_auth_c.h` | [book/06](book/06_serializer.md) · [book/08](book/08_discovery.md) | 下文 Transport / Discovery / Serializer 节 |
| ⑤ | 配置 / 参数 / 注册中心 | `config_manager.h` `param_registry.h` `param_bridge.h` `flow_registry.h` | [book/03](book/03_registry_and_params.md) | 下文 ParamRegistry / FlowRegistry 节 |
| ⑥ | 节点插件宿主 / 启动器 | `node_plugin.h` `algorithm_plugin.h` `process_interface.h` | [book/02](book/02_plugin_system.md) · [ALGORITHM_INTEGRATION.md](ALGORITHM_INTEGRATION.md) | CLI 节（flowctl） |
| ⑦ | 监控 / 可观测性 | `monitor_server.h` `monitor_freshness.h` `dashboard_bridge.h` `stats_bridge.h` `logger.h` | [MONITORING_ARCHITECTURE.md](MONITORING_ARCHITECTURE.md) · [FLOWBOARD_CONTRACT.md](FLOWBOARD_CONTRACT.md) | 下文 Logger / Stats Bridge 节 |
| ⑧ | 录制 / 回放 | `bag.h` `mcap_reader.h` `mcap_writer.h` `flowrec.h` | [book/12](book/12_bag_recording.md) · [FLOWREC.md](FLOWREC.md) | 下文 Bag 节 |
| ⑨ | 场景 / 地图加载 | `scenario_loader.h` `scenario_router.h` `road_geometry.h` `traffic_light.h` | [book/20](book/20_flowsim_scenario_design.md) · [MAP_GENERATION_MODULE.md](MAP_GENERATION_MODULE.md) | 速查未覆盖 → 见权威文档列 |
| ⑩ | FlowSim 世界 | `modules/adas_nodes/flowsim/`（节点内接口） | [FLOWSIM_PHYSICS.md](FLOWSIM_PHYSICS.md) · [SIMULATION_GUIDE.md](SIMULATION_GUIDE.md) | 速查未覆盖 → 见权威文档列 |
| ⑪ | 感知 | `modules/adas_nodes/` 感知节点 + `src/algorithms/dbscan_cluster.h` `kalman_tracker.h` | [book/13](book/13_lidar_tracking.md) · [BEV_GPU_BACKEND.md](BEV_GPU_BACKEND.md) | 速查未覆盖 → 见权威文档列 |
| ⑫ | 融合 / 定位 / 预测（9.0+ 达标） | `fusion.h` + `src/algorithms/ekf_fusion.h` `frenet_bridge.h` | [book/14](book/14_sensor_fusion.md) · [ALGORITHM_STACK.md](ALGORITHM_STACK.md) | 下文 Fusion 节 |
| ⑬ | 规划 / 行为 | `modules/adas_nodes/` 规划节点 + `src/algorithms/piecewise_jerk_qp` | [book/15](book/15_behavior_decision.md) · [book/16](book/16_trajectory_planning.md) · [PLANNING_SPEED_UPGRADE_DESIGN.md](PLANNING_SPEED_UPGRADE_DESIGN.md) | 速查未覆盖 → 见权威文档列 |
| ⑭ | 控制 / 执行 / 安全仲裁 | `ltv_mpc.h` `serial_port.h` + 执行器节点 | [book/17](book/17_tracking_control.md) · [book/19](book/19_socketcan_actuator.md) · [CALIBRATION_GUIDE.md](CALIBRATION_GUIDE.md) | 速查未覆盖 → 见权威文档列 |
| ⑮ | 算法库 | `src/algorithms/*.h`（DBSCAN / EKF / Kalman / LTV-MPC / NMEA / nuScenes） | [ALGORITHM_STACK.md](ALGORITHM_STACK.md) · [ALGORITHM_INTEGRATION.md](ALGORITHM_INTEGRATION.md) | 速查未覆盖 → 见权威文档列 |
| ⑯ | PEM / OTA / 学习平台节点 | `pem_runtime.h` `pem_log.h` `auto_tuner.h` | [DATA_CLOSED_LOOP.md](DATA_CLOSED_LOOP.md) · [LEARNING_LOOP.md](LEARNING_LOOP.md) · [book/24](book/24_e2e_learning_loop.md) | 速查未覆盖 → 见权威文档列 |
| ⑰ | 构建 / CI 门禁 / 评估器（9.0+ 达标） | `ci/gates/` 门禁脚本 + `flowctl` CLI | [book/23](book/23_demo_evaluator.md) · [ALGORITHM_VERIFY_PATTERN.md](ALGORITHM_VERIFY_PATTERN.md) | 下文 CLI 节 |

### 头文件分层约定

- `include/*.h` 是公开 API 面；带 `_internal` 后缀（如 `discovery_internal.h`、`task_lifecycle_internal.h`）
  与 `compat/`、`compat_win/` 下的头文件是实现细节，外部节点不要直接依赖。
- 平台收口层（`platform_compat.h` / `platform_pal.h` / `platform_paths.h`）的差异说明见
  [PLATFORM_ABSTRACTION.md](PLATFORM_ABSTRACTION.md)。
- 策略类头文件（`*_policy.h`：车道/速度/汇入/轨迹有效性等）是纯函数策略面，
  改动必须同步 [FAILURE_MODES.md](FAILURE_MODES.md) 对应行与回归基线。

## Message Bus

```c
MessageBus* bus = message_bus_create("name");

// 发布/订阅
message_bus_publish(bus, "topic", "sender", &data, sizeof(data));
message_bus_subscribe(bus, "topic", callback, user_data);

// 零拷贝
message_bus_publish_zero_copy(bus, "topic", "sender", &data, sizeof(data));
message_bus_subscribe_zero_copy(bus, "topic", zc_callback, user_data);

// 异步 loaned buffer（大帧；成功后所有权转移）
transport_publish_loaned(transport, "sensor/stereo", buffer, size,
                         release_buffer, release_ctx);
const void* payload = message_bus_message_data(msg);

// 请求/应答
message_bus_register_service(bus, "service", handler, user_data);
message_bus_request(bus, "service", "sender", &req, sizeof(req), &reply, 2000);

// QoS
message_bus_set_topic_qos(bus, "topic", &(TopicQos){.depth=32, .policy=QOS_DROP_OLDEST});
message_bus_get_topic_stats(bus, "topic", &stats);
message_bus_list_topics(bus, topics, 64);

// 统计
message_bus_get_stats(bus, &pub, &del, &drop);
message_bus_destroy(bus);
```

## Serializer

```c
adas_msgs_register_all();  // 注册 ADAS 类型

// 类型安全访问
const LidarFrame* f = msg_cast<LidarFrame>(msg);       // C++
const LidarFrame* f = msg_cast(msg, TYPE_ID, sizeof(LidarFrame)); // C

// 类型化消息构造
msg_init_typed(&msg, "topic", "sender", TYPE_ID, SCHEMA_VERSION, &data, sizeof(data));

// 运行时注册表
serializer_register_type(&entry);
serializer_lookup_type(type_id);
serializer_type_count();
```

## Scheduler

```c
Scheduler* sched = scheduler_create(&(SchedulerConfig){
    .mode = SCHEDULER_MODE_CHOREO
});
scheduler_set_choreo_bus(sched, bus);
scheduler_register_task(sched, task, "name");
scheduler_set_params(sched, tid, TASK_PRIORITY_CRITICAL, 0x01, 10.0);
scheduler_set_execution_budget(sched, tid, 5000);  // 5 ms per dispatch

// Choreo
scheduler_choreo_trigger_on(sched, tid, "topic");
scheduler_choreo_wait(sched, tid, 500000);

// 监控
scheduler_get_latency(sched, tid);
scheduler_get_rate_control(sched, tid);
SchedulerTaskStats task_stats;
scheduler_get_task_stats(sched, tid, &task_stats);
scheduler_start(sched);
```

`scheduler_run_loop()` dispatches CRITICAL → HIGH → NORMAL → LOW, with
round-robin fairness inside each priority band. A budget records overruns
after a callback returns (it never forcibly preempts C code). When a LOW task
exceeds its budget, its next eligible dispatch is shed; higher-priority tasks
are only observed, never shed. Choreo tasks which execute after
`scheduler_choreo_wait()` should call
`scheduler_record_execution(sched, tid, elapsed_us)` once their callback
finishes, enabling the same accounting and one-trigger low-priority shedding.
`ResourceQuota` remains a hard opt-in cap; denied dispatches are reported in
`SchedulerTaskStats.quota_denied_count`.

## State Machine

```c
statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "task");
statem_send_event(&sm, SM_EVENT_START, task);

// 反射
statem_can_transition(&sm, SM_EVENT_STOP);
statem_allowed_events(&sm, events, 16);
statem_dump_table(&sm);          // 打印完整表
statem_export_json(&sm);         // JSON 导出

// 动态控制
statem_set_guard(&sm, my_guard);
statem_add_transition(&sm, from, ev, to, "desc");
statem_set_trace(&sm, true);
```

## Transport（统一）

```c
Transport* t = transport_create(bus, discovery, TRANSPORT_AUTO);
transport_advertise(t, "topic", TYPE_ID);
transport_publish(t, "topic", &data, sizeof(data));
transport_subscribe(t, "topic", callback, user_data);
transport_start(t);
```

## Discovery

```c
DiscoveryManager* dm = discovery_create("node", CAP_PUBLISHER);
discovery_advertise(dm, "topic", TYPE_ID, CAP_PUBLISHER, 10.0);
discovery_start(dm);
discovery_get_topology(dm);
discovery_export_json(dm);
discovery_print_graph(dm);
```

## Fusion

生产范式：FlowCoroTask + MessageBuffer（范本见 modules/adas_nodes/fusion_node.cpp）。
回调仅 push 到 MessageBuffer，协程体用 select_for 等输入 + message_buffer_find_nearest 时间对齐。

```cpp
class MyFusion : public FlowCoroTask {
    MessageBuffer* lidar_buf_;
    Task run() override {
        while (!should_stop()) {
            co_await select_for({"sensor/lidar", "sensor/gps"}, 100000); // 100ms 超时作 watchdog
            const Message* lidar = message_buffer_latest(lidar_buf_);
            if (!lidar) continue;
            const Message* gps = message_buffer_find_nearest(gps_buf_, lidar->timestamp_us, 50000);
            // ... fuse + transport_publish ...
        }
    }
};
// 回调仅 push，不做计算（避免阻塞总线分发线程）
static void on_lidar(const Message* m, void*) { message_buffer_push(g.lidar_buf, m); }
```

> 注：core/fusion.c 的 FusionNode C API 为历史 API，新代码请用上述 FlowCoroTask 范式（FusionNodeCpp C++ 基类已移除）。

## Logger

```c
log_init(LOG_INFO, NULL);
LOG_INFO("module", "message %d", value);
LOG_WARN("module", "warning: %s", reason);
LOG_ERROR("module", "error: %d", code);
log_set_module_level("discovery", LOG_WARN);
log_shutdown();
```

## FlowRegistry

```c
flow_registry_register_task("name", "desc", "plugin.so", inputs, outputs, params);
flow_registry_register_topic("name", TYPE_ID, NULL);
flow_registry_register_plugin("name", "path.so", tasks, types);
flow_registry_get_task("name");
flow_registry_export_json();
```

## ParamRegistry

```c
param_register_int("control.max_speed", 120, 0, 200, "Max speed km/h");
param_register_float("fusion.max_delta_ms", 50.0, 10.0, 500.0, "Window");
param_register_bool("control.aeb", true, "Enable AEB");

int speed = param_get_int("control.max_speed");
param_set_int("control.max_speed", 100);  // 已校验
param_enable_hot_reload("control.max_speed");
```

## Stats Bridge（跨进程 IPC）

```c
// 发布端 —— 在业务进程启动时调用一次
IpcChannel* ch = stats_bridge_publisher_open();

// 序列化 MessageBus 统计并发送给 flowmond（周期性调用，例如每 5 秒）
stats_bridge_publish(ch, bus, "flow_launcher");

// 订阅端 —— 在 flowmond 中调用；在发布端打开通道前返回 NULL
IpcChannel* sub = stats_bridge_subscriber_open(on_stats_callback, user_data);
if (sub) ipc_channel_start(sub);   // 启动非阻塞后台接收线程

// 清理
ipc_channel_close(ch);
ipc_channel_close(sub);
```

回调签名：

```c
void on_stats_callback(const Message* msg, void* user_data) {
    const StatsPacket* pkt = (const StatsPacket*)msg->data;
    // pkt->source_name —— 发送进程（如 "flow_launcher"）
    // pkt->topic_count —— pkt->topics[] 中的条目数
    // pkt->bus_pub / bus_del / bus_drop —— 总线聚合计数器
}
```

## Bag

```c
BagWriter* w = bag_writer_open("out.bag");
bag_writer_attach(w, bus);
bag_writer_close(w);

BagReader* r = bag_reader_open("out.bag");
bag_reader_info(r, &count, &duration);
bag_reader_play(r, bus, 1.0f);
bag_reader_get_topics(r, topics, 64, counts);
BagReplayOptions opt = {.bus = bus, .topic_filter = "sensor/gps", .start_offset_us = 1000000};
bag_reader_play_with_options(r, &opt, &played);
bag_reader_close(r);
```

## CLI

```bash
flowctl list tasks|topics|plugins
flowctl graph
flowctl state <task>
flowctl topic stats <topic>
flowctl bag info|check <file>
flowctl bag play <file> [--config config/pipeline.json] [--multi]
                     [--rate 1.0] [--topic <topic>] [--start <sec>]
                     [--end <sec>] [--loop] [--duration <sec>]
flowctl schema <type>
flowctl param list|get|set     # 打到运行中的 flow_launcher，set 下一帧生效
flowctl registry
flowctl dashboard
flowctl version
```

## 启动配置

```json
{
  "scheduler": {"mode": "choreo"},
  "nodes": [{
    "name": "perception",
    "plugin": "lib/libperception.so",
    "publish": [{"topic": "sensor/lidar", "qos": {"depth": 32, "policy": "drop_oldest"}}],
    "scheduling": {"priority": "critical", "cpu_affinity": [0], "max_frequency_hz": 10.0},
    "resources": {"max_memory_mb": 256}
  }]
}
```
