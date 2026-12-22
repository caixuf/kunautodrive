/**
 * inference_node.cpp — 车端模型推理节点 (车端学习闭环 · Stage 2, FlowCoro 协程版)
 *
 * 从 inference_node.c 迁移而来，采用 CoroutineTask 协程框架：
 *   - co_await sleep_us(period_us) 替代 usleep 定频轮询（可被 stop 取消）
 *   - 保留 on_fusion / on_planning / on_obstacles / on_control_cmd / on_model_ota_active 回调
 *   - MLP 推理 + OTA 热重载 + 影子模式逻辑原样搬入 run()
 *
 * 订阅 fusion/localization → 用内置 tiny-MLP 推理 → 影子模式发布 inference/trajectory。
 * v2 升级: 支持 16 维特征（含障碍物 + 控制状态），支持直接控制模式。
 *
 * 设计要点:
 *   1. 影子模式 (shadow mode): 本节点与 planning_node 并行运行，但**不**接入
 *      control 链路。它只发布 inference/trajectory 供监控/对比，安全永远由
 *      planning → control → safety_control 兜底。这样即使模型是随机权重/未训练，
 *      也不会影响真实控制。
 *   2. 零重型依赖: 推理内核是 tiny_mlp.h（纯 C，单隐层 MLP）。当 model_path 指向的
 *      权重文件存在时加载训练好的模型；否则回退到一个可解释的启发式策略，保证
 *      "模型跑进 pipeline" 这条链路始终可运行。
 *   3. 可替换: 后续把 run_inference() 内部替换为 ONNX Runtime / TensorRT 调用即可，
 *      数据契约 (输入特征 / 输出语义) 保持不变。
 *   4. 三种控制模式:
 *      - shadow:   只发布 inference/trajectory 供监控对比（默认安全模式）
 *      - plan_assist: 影子轨迹附带额外字段，planning_node 可选择性消费
 *      - direct_ctrl: 额外发布 inference/raw_cmd，安全由 safety_control 兜底
 *
 * 采用 CoroutineTask（线程池 resume）：节点做重计算（MLP 推理），同步 resume 会阻塞
 * 消息总线分发线程导致 drops，故改用线程池 resume。
 * flowcoro 核心库为 header-only（INTERFACE），子项目已 include 其头文件目录，
 * 故只需 FLOWCORO_INTEGRATION 定义 + -fcoroutines，无需额外链接 flowcoro 库。
 */

#include "node_plugin.h"
#include "fp_env.h"          /* FTZ/DAZ 防 denormal → strtod 断言崩溃 */
#include "state_machine.h"
#include "inference_latency_guard.h"
#include "adas_msgs_gen.h"
#include "coroutine_task.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "tiny_mlp.h"
#include "ota_txn.h"  /* ota_sha256_file：reload 前核对模型内容（⑯ R2） */
#include "onnx_backend.h"
#include "sdsc_cortex.h"
#include "sdsc_adas_adapter.h"
#include "traffic_light.h"
#include "clock_service.h"
#include <cjson/cJSON.h>
#include "perception_params.h"  /* R14 频率/params 入口单源 */
#include <memory>
#include <atomic>
#include <fstream>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>

namespace {

/* ── 控制模式枚举 ──────────────────────────────────────────────── */

enum CtrlMode {
    CTRL_MODE_SHADOW      = 0,  /* 只发 inference/trajectory（默认安全）*/
    CTRL_MODE_PLAN_ASSIST = 1,  /* 影子轨迹附带额外辅助字段 */
    CTRL_MODE_DIRECT      = 2,  /* 额外发 inference/raw_cmd 直接控制 */
};

/* ── 障碍物类映射 ────────────────────────────────────────────── */

#define OBJ_TYPE_UNKNOWN   0
#define OBJ_TYPE_VEHICLE   1
#define OBJ_TYPE_PEDESTRIAN 2

/* ── 时序滑窗 ────────────────────────────────────────────────── */

#define V2_DIM          16    /* 每帧特征维度 (v2) */
#define V3_DIM          23    /* 每帧特征维度 (v3) */
#define TEMPORAL_WINDOW  5    /* 时序滑窗帧数 (v2: 5×16=80, v3: 5×23=115) */

/* ── 节点本地状态 ───────────────────────────────────────────── */

struct InferenceContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    ReflectiveStateMachine sm{};

    TinyMLP         model{};
    OnnxBackend     onnx{};          /* 可选 ONNX 后端（未加载时 loaded=0） */
    bool            use_onnx{false}; /* true=前向走 ONNX，false=走 tiny-MLP */
    SdscCortex      cortex{};        /* 纯 C11 零 GC 细胞生命体推理内核 (bin 导出的编译内拓扑) */
    bool            use_cortex{false}; /* true=前向走细胞生命体 cortex 后端 */
    bool            cfg_cortex_requested{false}; /* pipeline "backend" 含 cortex */
    pthread_mutex_t model_mutex{};  /* 保护 model/onnx 的并发读写 */
    char    model_path[256]{};
    int     control_mode{CTRL_MODE_SHADOW};  /* enum CtrlMode */

    /* OTA 热重载: model_ota/active 收到 "reload" 信号时置 1。
     * atomic（⑯ R5）：execute 锁外读、回调锁内置位、init 清零，
     * volatile 在弱内存序/TSan 面不成立。pending_* 仍 model_mutex。 */
    std::atomic<int> reload_flag{0};
    /* 待确认 reload 的 id/sha（model_mutex 保护）：重载后回发
     * model_ota/reload_ack，model_ota 对账才报 activated（⑯ R2） */
    char pending_reload_id[64]{};
    char pending_reload_sha256[65]{};
    char pending_reload_nonce[64]{};  /* ack 须回带（⑯ R3） */

    /* v1 特征: 最新 ego 状态（来自 fusion/localization） */
    double ego_x{0}, ego_y{0}, ego_v{0}, ego_heading{0}, ego_yaw_rate{0};
    volatile int has_fusion{0};

    /* v2 特征: 前向障碍物（来自 perception/obstacles） */
    double front0_x{0}, front0_y{0}, front0_vx{0};
    double front0_type{0}, front0_confidence{0};
    double front1_x{0}, front1_y{0}, front1_vx{0};
    double front1_type{0}, front1_confidence{0};
    volatile int has_obstacles{0};

    /* v2 特征: 控制状态（来自 control/cmd） */
    double ctrl_brake{0};
    double ctrl_throttle{0};
    double ctrl_steer{0};
    double ctrl_speed{0};
    int    ctrl_emergency_stop{0};
    volatile int has_control{0};

    /* v3 特征: 场景上下文（来自 road/traffic_lights + road/geometry） */
    double tl_state{-1.0};       /* -1=无, 0=绿, 1=黄, 2=红 */
    double tl_distance{-1.0};    /* 距最近灯距离（m）, -1=无 */
    double road_curvature{0.0};  /* 当前曲率 (1/R) */
    double road_speed_limit{30.0};
    double lane_count{2.0};
    double lane_width{3.5};
    double ego_lane_offset{0.0};
    volatile int has_scene{0};

    /* planning 轨迹（细胞皮层据此算真实跟踪误差，语义同 control_node） */
    Trajectory      plan_traj{};
    pthread_mutex_t traj_mutex{};
    volatile int    has_traj{0};

    /* 影子对比: planning 发布的 target_speed（若存在） */
    double planning_target_speed{0};
    volatile int has_planning{0};

    /* 配置 */
    double cfg_max_speed{20.0};
    double cfg_frequency_hz{20.0};

    /* 时序滑窗缓冲: 保存最近 TEMPORAL_WINDOW 帧的特征向量 */
    float  frame_buf[TEMPORAL_WINDOW][V3_DIM];  /* 5×23，兼容 v2/v3 */
    int    frame_dim{V2_DIM};                   /* 当前帧维度（自动检测） */
    int    frame_head{0};  /* 当前写入位置（环形） */
    int    frame_count{0}; /* 已写入帧数 */

    int infer_count{0};
    int reload_count{0};

    /* 影子 sidecar: 聚合 |shadow_delta| 统计，供 evaluator / promote 门禁消费 */
    char   sidecar_path[256]{};    /* 空串 = 不写 */
    double shadow_abs_sum{0};      /* Σ|delta| */
    double shadow_sq_sum{0};       /* Σ delta² */
    long   shadow_n{0};            /* 有 planning 参照的样本数 */
    /* 稳态窗（仅 |planning_target - ego_v| < SETTLED_BAND 的帧）统计：
     * 增量式模型（pred=ego+(thr-brk)*5，上限 ego+5）在起步/急加速瞬间
     * 无法表达绝对目标速度，|delta| 被瞬态拉大（实测 -14~-19 m/s），
     * 但稳态巡航 delta≈0。门禁应评稳态 MAE，否则 stop-and-go 场景每次误报。 */
    double shadow_settled_abs_sum{0};
    double shadow_settled_sq_sum{0};
    long   shadow_settled_n{0};

    /* 转向角影子统计 (Steering Shadow Metrics) */
    double shadow_steer_abs_sum{0};
    double shadow_steer_sq_sum{0};
    long   shadow_steer_n{0};

    /* 轨迹位移误差统计 (Trajectory ADE/FDE Shadow Metrics) */
    double shadow_ade_sum{0};
    double shadow_fde_sum{0};
    long   shadow_traj_n{0};
    double last_shadow_ade{0};
    double last_shadow_fde{0};

    uint64_t sidecar_last_us{0};   /* 上次落盘时间（限频 1Hz） */

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct inference_Wrapper* task_wrapper{nullptr};
};

InferenceContext g;

/* ── 订阅回调 ────────────────────────────────────────────────── */

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    /* fusion/localization now publishes cJSON */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "x");
        if (cJSON_IsNumber(j)) g.ego_x = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "y");
        if (cJSON_IsNumber(j)) g.ego_y = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "v");
        if (cJSON_IsNumber(j)) g.ego_v = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "heading");
        if (cJSON_IsNumber(j)) g.ego_heading = j->valuedouble;
        cJSON_Delete(root);
    }
    g.has_fusion = 1;
}

static void on_planning(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* 二进制 Trajectory 反序列化（已从 JSON 迁移到二进制） */
    Trajectory traj;
    if (Trajectory_deserialize(&traj, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
        if (traj.point_count > 0 && traj.valid) {
            g.planning_target_speed = (double)traj.points[0].v;
            pthread_mutex_lock(&g.traj_mutex);
            g.plan_traj = traj;
            g.has_traj = 1;
            pthread_mutex_unlock(&g.traj_mutex);
        }
    }
    g.has_planning = 1;
}

/* ── v2: 障碍物订阅回调 ─────────────────────────────────────── */

static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    /* 尝试二进制反序列化 */
    {
        ObstacleList list;
        if (ObstacleList_deserialize(&list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
            /* 取前 2 个障碍物作为 front0/front1 */
            int n = list.count > 2 ? 2 : list.count;
            int fi = 0;
            for (int i = 0; i < n && fi < 2; i++) {
                /* Obstacle.x/y 是车体坐标系（msg/perception.msg），
                 * 不能再减世界系 ego_x；否则地图原点外几乎全部被当成后方。 */
                if (list.obstacles[i].x < 0) continue;
                double type_f = (double)(int)list.obstacles[i].type;
                if (fi == 0) {
                    g.front0_x = list.obstacles[i].x;
                    g.front0_y = list.obstacles[i].y;
                    g.front0_vx = list.obstacles[i].vx;
                    g.front0_type = type_f;
                    g.front0_confidence = list.obstacles[i].confidence;
                } else {
                    g.front1_x = list.obstacles[i].x;
                    g.front1_y = list.obstacles[i].y;
                    g.front1_vx = list.obstacles[i].vx;
                    g.front1_type = type_f;
                    g.front1_confidence = list.obstacles[i].confidence;
                }
                fi++;
            }
            /* 未满的 slot 用"远处无车"占位（type=1, conf=1 与训练分布一致）。
             * 旧实现 fill 0 → type/confidence 的 norm_scale≈1e-6 时 (0-1)/1e-6≈-1e6
             * → tanh 饱和 → 模型输出冻结成常量（"变死鸭子"）。远处占位 + 前向钳制
             * 双保险。 */
            if (fi <= 0) { g.front0_x = 500.0; g.front0_y = 0; g.front0_vx = 0; g.front0_type = 1; g.front0_confidence = 1; }
            if (fi <= 1) { g.front1_x = 520.0; g.front1_y = 0; g.front1_vx = 0; g.front1_type = 1; g.front1_confidence = 1; }
            g.has_obstacles = 1;
            return;
        }
    }

    /* Fallback: 文本 JSON 解析。
     * 2026-08-05 修复：deserialize 失败的消息不一定是文本（可能是格式
     * 异常的二进制），直接 strstr+sscanf 会在随机字节上解析 → sscanf
     * 内部 strtod 断言崩溃（glibc 必现，CI integration smoke 偶发）。
     * 先用 cJSON_Parse 验证合法 JSON，失败则安全跳过（占位保持远处无车）。 */
    cJSON* jroot = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!jroot) {
        g.has_obstacles = 1;  /* 保持远处占位 */
        return;
    }
    cJSON_Delete(jroot);
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    /* 默认"远处无车"占位（type=1, conf=1），避免未知障碍物 type/conf=0 归一化爆炸 */
    g.front0_x = 500.0; g.front0_y = 0; g.front0_vx = 0; g.front0_type = 1; g.front0_confidence = 1;
    g.front1_x = 520.0; g.front1_y = 0; g.front1_vx = 0; g.front1_type = 1; g.front1_confidence = 1;
    const char* p;
    for (int i = 0; i < 2; i++) {
        char key[16];
        snprintf(key, sizeof(key), "\"x\":");
        p = strstr(d, key);
        double *ox = (i == 0) ? &g.front0_x : &g.front1_x;
        double *oy = (i == 0) ? &g.front0_y : &g.front1_y;
        if (p) sscanf(p + 3, "%lf", ox);
        snprintf(key, sizeof(key), "\"y\":");
        if ((p = strstr(d, key))) sscanf(p + 3, "%lf", oy);
        /* 跳过后方（body-frame x） */
        if (*ox < 0.0) continue;
    }
    g.has_obstacles = 1;
}

/* ── v2: 控制状态订阅回调 ────────────────────────────────────── */

static void on_control_cmd(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    /* 二进制反序列化 */
    {
        ControlCmd cmd;
        if (ControlCmd_deserialize(&cmd, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
            g.ctrl_brake = cmd.brake;
            g.ctrl_throttle = cmd.throttle;
            g.ctrl_steer = cmd.steering;
            g.ctrl_emergency_stop = cmd.emergency_stop ? 1 : 0;
            g.has_control = 1;
            return;
        }
    }

    /* 文本回退 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "brake");
        if (cJSON_IsNumber(j)) g.ctrl_brake = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "throttle");
        if (cJSON_IsNumber(j)) g.ctrl_throttle = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "steer");
        if (cJSON_IsNumber(j)) g.ctrl_steer = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "mode");
        if (cJSON_IsString(j) && j->valuestring)
            g.ctrl_emergency_stop = (strstr(j->valuestring, "AEB") != NULL
                                     || strstr(j->valuestring, "BRAKE") != NULL) ? 1 : 0;
        cJSON_Delete(root);
    }
    g.has_control = 1;
}

/* ── OTA 热重载回调 ──────────────────────────────────────────── */

/*
 * model_ota_node 在激活新版本后发布 model_ota/active。
 * 收到 "reload" 信号时，设置 reload_flag；inference 协程在下一个周期
 * 检测到 flag 后加锁重载模型（保证推理线程内原子更新）。
 */
static void publish_reload_ack(Transport* transport, const char* id,
                               const char* sha256, const char* nonce,
                               bool ok, const char* reason,
                               int reload_count);

static void on_model_ota_active(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "reload");
        if (cJSON_IsBool(j) && cJSON_IsTrue(j)) {
            char new_id[64] = {0}, new_sha[65] = {0}, new_nonce[64] = {0};
            cJSON* jid = cJSON_GetObjectItemCaseSensitive(root, "id");
            if (cJSON_IsString(jid) && jid->valuestring) {
                strncpy(new_id, jid->valuestring, sizeof(new_id) - 1);
            }
            cJSON* jsha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
            if (cJSON_IsString(jsha) && jsha->valuestring) {
                strncpy(new_sha, jsha->valuestring, sizeof(new_sha) - 1);
            }
            cJSON* jnonce = cJSON_GetObjectItemCaseSensitive(root, "nonce");
            if (cJSON_IsString(jnonce) && jnonce->valuestring) {
                strncpy(new_nonce, jnonce->valuestring,
                        sizeof(new_nonce) - 1);
            }
            pthread_mutex_lock(&g.model_mutex);
            /* 单槽忙碌拒绝（⑯ R3/R4）：上一条 reload 尚未被 execute
             * 消费时新信号不得覆盖 pending。判定、pending 写入与
             * reload_flag 置位同一临界区——旧实现 flag 锁外置位，
             * 并发回调可双双判不忙、后者覆盖前者、第一条永不回
             * ack（⑯ R4 G2）。同 id+sha+nonce 重发幂等放行。 */
            int busy = g.reload_flag.load(std::memory_order_acquire) &&
                g.pending_reload_id[0] &&
                !(strcmp(new_id, g.pending_reload_id) == 0 &&
                  strcmp(new_sha, g.pending_reload_sha256) == 0 &&
                  strcmp(new_nonce, g.pending_reload_nonce) == 0);
            char busy_pending_id[64] = {0};
            if (busy) {
                strncpy(busy_pending_id, g.pending_reload_id,
                        sizeof(busy_pending_id) - 1);
            } else {
                strncpy(g.pending_reload_id, new_id,
                        sizeof(g.pending_reload_id) - 1);
                g.pending_reload_id[sizeof(g.pending_reload_id) - 1] = '\0';
                strncpy(g.pending_reload_sha256, new_sha,
                        sizeof(g.pending_reload_sha256) - 1);
                g.pending_reload_sha256[sizeof(g.pending_reload_sha256) - 1] = '\0';
                strncpy(g.pending_reload_nonce, new_nonce,
                        sizeof(g.pending_reload_nonce) - 1);
                g.pending_reload_nonce[sizeof(g.pending_reload_nonce) - 1] = '\0';
                g.reload_flag.store(1, std::memory_order_release);  /* 锁内置位 */
            }
            int reload_count_snap = g.reload_count;
            pthread_mutex_unlock(&g.model_mutex);
            if (busy) {
                /* 日志用锁内快照，不解锁后读 pending（⑯ R4）。 */
                LOG_WARN("inference",
                         "OTA reload '%s' rejected BUSY: '%s' pending",
                         new_id, busy_pending_id);
                publish_reload_ack(g.transport, new_id, new_sha, new_nonce,
                                   false, "busy", reload_count_snap);
            }
        }
        cJSON_Delete(root);
    }
}

/* 回发 reload 确认：ok=true 只在新模型真加载进推理状态后发；
 * cortex 忽略/维度不支持/加载失败/sha 不符都发 ok=false 带 reason，
 * model_ota 据此置 reload_failed，ack 不再只证 OTA 受理（⑯ R2）。 */
static void publish_reload_ack(Transport* transport, const char* id,
                               const char* sha256, const char* nonce,
                               bool ok, const char* reason,
                               int reload_count) {
    if (!transport || !id[0]) return;  /* 无 id 的旧信号无从对账 */
    cJSON* root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "id", id);
    cJSON_AddStringToObject(root, "sha256", sha256);
    cJSON_AddStringToObject(root, "nonce", nonce ? nonce : "");
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "reason", reason);
    cJSON_AddNumberToObject(root, "reload_count", reload_count);
    char* str = cJSON_PrintUnformatted(root);
    if (str) {
        transport_publish(transport, "model_ota/reload_ack",
                          (const uint8_t*)str, (uint32_t)strlen(str) + 1);
        free(str);
    }
    cJSON_Delete(root);
}

/* ── v3: 红绿灯状态回调 ─────────────────────────────────────── */

static void on_traffic_lights(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* JSON 解析统一走 traffic_light.h 的共享 traffic_lights_parse() */
    TrafficLightCache c;
    traffic_lights_parse((const char*)((const uint8_t*)message_bus_message_data(msg)), &c);

    /* 找最近的红灯（语义与旧实现一致：红>黄>绿，忽略后方灯） */
    double nearest_red = 1e9;
    int has_red = 0;
    for (int i = 0; i < c.count; i++) {
        double dist = c.x[i] - g.ego_x;
        if (dist < 0) continue;  /* 后方灯忽略 */
        if (c.state[i] == TL_RED) {
            if (dist < nearest_red) {
                nearest_red = dist;
                has_red = 1;
            }
        } else if (c.state[i] == TL_YELLOW) {
            /* 黄灯也视为减速信号，但优先级低于红灯 */
            if (!has_red && dist < nearest_red) {
                nearest_red = dist;
            }
        } else {
            /* 绿灯：只记录第一个 */
            if (!has_red && g.tl_state < 0.0) {
                g.tl_state = 0.0;
                g.tl_distance = dist;
            }
        }
    }
    if (has_red) {
        g.tl_state = 2.0;
        g.tl_distance = nearest_red;
    } else if (g.tl_state < 0.0) {
        g.tl_state = 0.0;  /* 有灯但都是绿灯 */
    }
    g.has_scene = 1;
}

/* ── v3: 道路几何回调 ───────────────────────────────────────── */

static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j;
    j = cJSON_GetObjectItem(root, "lane_width");
    if (cJSON_IsNumber(j)) g.lane_width = j->valuedouble;
    j = cJSON_GetObjectItem(root, "lane_count");
    if (cJSON_IsNumber(j)) g.lane_count = j->valuedouble;
    /* 从 curve_offset_m 估算曲率 */
    j = cJSON_GetObjectItem(root, "curve_offset_m");
    if (cJSON_IsNumber(j)) {
        double off = j->valuedouble;
        j = cJSON_GetObjectItem(root, "curve_length_m");
        double len = cJSON_IsNumber(j) ? j->valuedouble : 0.0;
        if (len > 1.0) {
            /* 小角度近似: offset ≈ L²·k/2 → k = 2·offset/L² */
            g.road_curvature = 2.0 * fabs(off) / (len * len);
        }
    }
    g.has_scene = 1;
    cJSON_Delete(root);
}

/* 将当前时刻 ego + obstacles + control + scene context 打包成帧。
 * dim 为实际帧维度：
 *   V2_DIM=16 → 仅填充 v2 基础特征
 *   V3_DIM=23 → 额外填充场景上下文（7维）
 */
static void build_frame(float frame[V3_DIM], int dim) {
    memset(frame, 0, sizeof(float) * dim);
    /* ── v2 基础特征（索引 0-15）── */
    frame[0]  = (float)g.ego_v;
    frame[1]  = (float)g.ego_y;
    frame[2]  = (float)g.ego_heading;
    frame[3]  = (float)g.ego_yaw_rate;
    frame[4]  = (float)g.front0_x;
    frame[5]  = (float)g.front0_y;
    frame[6]  = (float)g.front0_vx;
    frame[7]  = (float)g.front0_type;
    frame[8]  = (float)g.front0_confidence;
    frame[9]  = (float)g.front1_x;
    frame[10] = (float)g.front1_y;
    frame[11] = (float)g.front1_vx;
    frame[12] = (float)g.front1_type;
    frame[13] = (float)g.front1_confidence;
    frame[14] = (float)g.ctrl_brake;
    frame[15] = (float)g.ctrl_emergency_stop;

    /* ── v3 场景上下文（索引 16-22，共 7 维）── */
    if (dim >= V3_DIM) {
        frame[16] = (float)g.tl_state;
        frame[17] = (float)g.tl_distance;
        frame[18] = (float)g.road_curvature;
        frame[19] = (float)g.road_speed_limit;
        frame[20] = (float)g.lane_count;
        frame[21] = (float)g.lane_width;
        if (g.has_traj && g.plan_traj.point_count > 0) {
            double dx = (double)g.plan_traj.points[0].x - g.ego_x;
            double dy = (double)g.plan_traj.points[0].y - g.ego_y;
            g.ego_lane_offset = sin(g.ego_heading) * dx - cos(g.ego_heading) * dy;
        } else {
            g.ego_lane_offset = g.ego_y;  /* 默认道路参考线在 y=0 */
        }
        frame[22] = (float)g.ego_lane_offset;
    }
}

/* 将当前帧压入环形缓冲 */
static void push_frame(void) {
    build_frame(g.frame_buf[g.frame_head], g.frame_dim);
    g.frame_head = (g.frame_head + 1) % TEMPORAL_WINDOW;
    if (g.frame_count < TEMPORAL_WINDOW) g.frame_count++;
}

/* ── 后端选择辅助 ────────────────────────────────────────────── */

/* model_path 是否以给定后缀结尾（大小写不敏感）。 */
static bool path_has_suffix(const char* path, const char* suffix) {
    size_t lp = strlen(path), ls = strlen(suffix);
    if (ls > lp) return false;
    return strcasecmp(path + lp - ls, suffix) == 0;
}

/* 输入/输出维度是否落在推理链路支持集内（与 run_inference 的分支一致）。
 * in ∈ {4,16,80,115}（单帧 v1/v2 或 5 帧时序 v2/v3）。
 * out：run_inference 按 n>=9/>=5/>=4/>=2/==1 处理任意正 out_dim，tiny-MLP 路径
 * 亦然，故 ONNX 门禁对齐为 out_dim>=1（旧版只收 {1,2,4,5,9}，与 onnx_backend.h
 * 声明的"可切换、语义一致"契约不符——同一 out_dim=3/6/7/8 模型 tiny 能跑 ONNX 被拒）。 */
static bool dims_supported(int in_dim, int out_dim) {
    /* 2026-08-05: 加 23（V3 特征）；59 为 Flow-Matching 归一化单帧状态向量；
     * 123 为 BEV+路网拓扑+语义意图扩展状态向量。
     * 80 = 5 帧 V2 时序窗口, 115 = 5 帧 V3 时序窗口。 */
    bool in_ok  = (in_dim == 4 || in_dim == 16 || in_dim == 23 ||
                   in_dim == 59 || in_dim == 80 || in_dim == 115 ||
                   in_dim == 123);
    bool out_ok = (out_dim >= 1);
    return in_ok && out_ok;
}

static void build_state_59(float out59[59]) {
    memset(out59, 0, 59 * sizeof(float));
    build_frame(out59, V3_DIM);
    /* 与 train_a100_single.py build_state_vector_59 对齐：st[1] 归一化为 ego_lane_offset */
    out59[1] = (float)g.ego_lane_offset;

    const double ch = cos(g.ego_heading);
    const double sh = sin(g.ego_heading);
    auto fill_obs_slot = [&](int slot, double ox, double oy, double ovx, double otype, double oconf) {
        int base = 23 + slot * 6;
        double dx = ox - g.ego_x;
        double dy = oy - g.ego_y;
        out59[base + 0] = (float)(dx * ch + dy * sh);
        out59[base + 1] = (float)(-dx * sh + dy * ch);
        out59[base + 2] = (float)(ovx * ch);
        out59[base + 3] = (float)(-ovx * sh);
        out59[base + 4] = (float)otype;
        out59[base + 5] = (float)oconf;
    };
    int obs_cnt = 0;
    if (g.has_obstacles) {
        if (g.front0_confidence > 0.0 || g.front0_x != 0.0 || g.front0_y != 0.0) {
            fill_obs_slot(obs_cnt++, g.front0_x, g.front0_y, g.front0_vx, g.front0_type, g.front0_confidence);
        }
        if (g.front1_confidence > 0.0 || g.front1_x != 0.0 || g.front1_y != 0.0) {
            fill_obs_slot(obs_cnt++, g.front1_x, g.front1_y, g.front1_vx, g.front1_type, g.front1_confidence);
        }
    }

    out59[47] = (float)g.ego_v;
    out59[48] = (float)g.ego_yaw_rate;
    out59[49] = (float)g.ctrl_throttle;
    out59[50] = (float)g.ctrl_brake;
    out59[51] = (float)g.ctrl_steer;
    out59[52] = (float)(g.has_planning ? g.planning_target_speed : g.ego_v);
    out59[53] = (float)g.road_speed_limit;
    out59[54] = (float)g.road_curvature;
    out59[55] = (float)g.lane_count;
    out59[56] = (float)g.lane_width;
    out59[57] = (float)g.ego_lane_offset;
    out59[58] = (float)obs_cnt;
}

static void build_state_123(float out123[123]) {
    memset(out123, 0, 123 * sizeof(float));
    build_state_59(out123);

    /* [59..90]: 4(横向) × 8(纵向) = 32 维 BEV 占据栅格，从已转自车系的 front0/1 填充 */
    for (int slot = 0; slot < 2; ++slot) {
        int b = 23 + slot * 6;
        float lx = out123[b + 0];
        float ly = out123[b + 1];
        float lvx = out123[b + 2];
        float conf = out123[b + 5];
        if (conf > 0.0f && lx >= 0.0f && lx < 80.0f && ly >= -14.0f && ly < 14.0f) {
            int ix = std::min(7, std::max(0, (int)(lx / 10.0f)));
            int iy = std::min(3, std::max(0, (int)((ly + 14.0f) / 7.0f)));
            int cell = 59 + iy * 8 + ix;
            float rel_closing = std::max(0.0f, (float)g.ego_v - lvx);
            float risk = std::min(2.0f, conf * (1.0f / (1.0f + lx / 20.0f)) + 0.05f * rel_closing);
            if (risk > out123[cell]) out123[cell] = risk;
        }
    }

    /* [91..106]: 16 维路网与路口拓扑特征 */
    int tl_s = (int)round(g.tl_state);
    double slim = g.road_speed_limit > 1.0 ? g.road_speed_limit : 15.0;
    double lw = g.lane_width > 0.5 ? g.lane_width : 3.5;
    double tgt_v = g.has_planning ? g.planning_target_speed : g.ego_v;
    out123[91]  = (tl_s == 0) ? 1.0f : 0.0f;
    out123[92]  = (tl_s == 1) ? 1.0f : 0.0f;
    out123[93]  = (tl_s == 2) ? 1.0f : 0.0f;
    out123[94]  = (tl_s < 0)  ? 1.0f : 0.0f;
    out123[95]  = (g.tl_distance >= 0.0) ? (float)std::min(1.0, g.tl_distance / 100.0) : 1.0f;
    out123[96]  = (float)g.road_curvature;
    out123[97]  = (float)fabs(g.road_curvature);
    out123[98]  = (float)(slim / 30.0);
    out123[99]  = (float)(g.ego_v / slim);
    out123[100] = (float)(g.lane_count / 6.0);
    out123[101] = (float)(lw / 4.0);
    out123[102] = (float)(g.ego_lane_offset / lw);
    out123[103] = (fabs(g.road_curvature) > 0.015) ? 1.0f : 0.0f;
    out123[104] = (float)(tgt_v / 30.0);
    out123[105] = (float)((tgt_v - g.ego_v) / 10.0);
    out123[106] = ((tl_s == 1 || tl_s == 2) && g.tl_distance >= 0.0 && g.tl_distance <= 50.0) ? 1.0f : 0.0f;

    /* [107..122]: 16 维行为意图先验 */
    out123[107] = (float)g.ctrl_throttle;
    out123[108] = (float)g.ctrl_brake;
    out123[109] = (float)g.ctrl_steer;
    out123[110] = (float)fabs(g.ctrl_steer);
    out123[111] = (float)g.ego_yaw_rate;
    out123[112] = (g.ctrl_brake > 0.1) ? 1.0f : 0.0f;
    out123[113] = (fabs(g.ctrl_steer) > 0.08) ? 1.0f : 0.0f;
    out123[114] = (g.ctrl_steer > 0.08) ? 1.0f : 0.0f;
    out123[115] = (g.ctrl_steer < -0.08) ? 1.0f : 0.0f;
    out123[116] = (g.ego_v < 0.5) ? 1.0f : 0.0f;
    out123[117] = (tgt_v > g.ego_v + 1.0) ? 1.0f : 0.0f;
    out123[118] = (tgt_v < g.ego_v - 1.0) ? 1.0f : 0.0f;
}

/* ── 影子 sidecar 落盘 ───────────────────────────────────────── */

/*
 * 把最新 shadow_delta + 累计 |delta| 统计原子写到 g.sidecar_path。
 * 与 tools/train_e2e/torch_sidecar.py 输出对称（demo_evaluator._load_shadow_delta
 * 读 "shadow_delta" 字段）；额外的聚合字段供 modelctl promote 门禁消费：
 *   shadow_speed_mae  = mean(|pred_speed - planning_target_speed|)，仅适用于
 *                       target_speed 输出契约；direct_control 模型仍保留该
 *                       观测值，但通过 shadow_gate_supported=false 禁止误用。
 *   shadow_speed_rmse = sqrt(mean(delta²))
 * 限频 1Hz，tmp+rename 原子替换，避免读端撕裂。
 */
static int active_output_dim(void) {
    if (g.use_cortex) return 2;  /* steer_n + accel_n */
    return g.use_onnx ? g.onnx.out_dim : g.model.out_dim;
}

static bool shadow_speed_gate_supported(void) {
    /* out<5 的模型首个输出是 target_speed；out>=5 是 throttle/brake/...。 */
    if (g.use_cortex) return true;  /* cortex 输出 pred_speed=ego_v+accel*dt，契约兼容 */
    const bool active_loaded = g.use_onnx ? (g.onnx.loaded != 0)
                                         : (g.model.loaded != 0);
    if (!active_loaded) return true;  /* heuristic fallback emits target_speed */
    const int out_dim = active_output_dim();
    return out_dim > 0 && out_dim < 5;
}

static void write_shadow_sidecar(double shadow_delta, double pred_speed,
                                 const char* model_name) {
    if (!g.sidecar_path[0]) return;
    uint64_t now = clock_now_realtime_us();
    if (g.sidecar_last_us && now - g.sidecar_last_us < 1000000ULL) return;
    g.sidecar_last_us = now;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "source", "inference_node");
    cJSON_AddStringToObject(root, "model", model_name);
    cJSON_AddStringToObject(root, "model_path", g.model_path);
    const bool gate_supported = shadow_speed_gate_supported();
    cJSON_AddStringToObject(root, "prediction_contract",
                            gate_supported ? "target_speed" : "direct_control");
    cJSON_AddBoolToObject(root, "shadow_gate_supported", gate_supported);
    if (!gate_supported) {
        cJSON_AddStringToObject(root, "shadow_gate_reason",
                                "model outputs control actions, not target_speed");
    }
    cJSON_AddNumberToObject(root, "t_unix", (double)now / 1e6);
    cJSON_AddNumberToObject(root, "infer_count", g.infer_count);
    cJSON_AddNumberToObject(root, "pred_speed", pred_speed);
    cJSON_AddNumberToObject(root, "planning_speed", g.planning_target_speed);
    cJSON_AddNumberToObject(root, "shadow_delta", shadow_delta);
    if (g.shadow_n > 0) {
        cJSON_AddNumberToObject(root, "shadow_n", (double)g.shadow_n);
        cJSON_AddNumberToObject(root, "shadow_speed_mae", g.shadow_abs_sum / (double)g.shadow_n);
        cJSON_AddNumberToObject(root, "shadow_speed_rmse", sqrt(g.shadow_sq_sum / (double)g.shadow_n));
    }
    /* 稳态窗 MAE：门禁主口径（避免起步瞬态把增量模型 delta 拉爆）。 */
    cJSON_AddNumberToObject(root, "shadow_settled_n", (double)g.shadow_settled_n);
    if (g.shadow_settled_n > 0) {
        cJSON_AddNumberToObject(root, "shadow_speed_mae_settled",
                                g.shadow_settled_abs_sum / (double)g.shadow_settled_n);
        cJSON_AddNumberToObject(root, "shadow_speed_rmse_settled",
                                sqrt(g.shadow_settled_sq_sum / (double)g.shadow_settled_n));
    }
    if (g.shadow_steer_n > 0) {
        cJSON_AddNumberToObject(root, "shadow_steer_n", (double)g.shadow_steer_n);
        cJSON_AddNumberToObject(root, "shadow_steer_mae",
                                g.shadow_steer_abs_sum / (double)g.shadow_steer_n);
        cJSON_AddNumberToObject(root, "shadow_steer_rmse",
                                sqrt(g.shadow_steer_sq_sum / (double)g.shadow_steer_n));
    }
    if (g.shadow_traj_n > 0) {
        cJSON_AddNumberToObject(root, "shadow_traj_n", (double)g.shadow_traj_n);
        cJSON_AddNumberToObject(root, "shadow_ade", g.last_shadow_ade);
        cJSON_AddNumberToObject(root, "shadow_fde", g.last_shadow_fde);
        cJSON_AddNumberToObject(root, "shadow_ade_mean",
                                g.shadow_ade_sum / (double)g.shadow_traj_n);
        cJSON_AddNumberToObject(root, "shadow_fde_mean",
                                g.shadow_fde_sum / (double)g.shadow_traj_n);
    }
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return;

    char tmp_path[280];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g.sidecar_path);
    FILE* f = fopen(tmp_path, "w");
    if (f) {
        fputs(s, f);
        fputc('\n', f);
        fclose(f);
        if (rename(tmp_path, g.sidecar_path) != 0) unlink(tmp_path);
    }
    free(s);
}

/* ── 推理核心 ────────────────────────────────────────────────── */

/*
 * 细胞生命体 (SDSC-BIN) 特征构建。
 *
 * 契约与 kun-cellular tools/train_adas_cortex.py 逐字对齐：
 * inputs[6]:
 *   0 cte_n    横向跟踪误差 / 2.0      (正 = 目标路径在车左侧)
 *   1 dpsi_n   航向误差 / 0.5 rad
 *   2 kappa_n  前视曲率 * 20.0
 *   3 v_n      车速 / 20.0
 *   4 verr_n   (v_target - v) / 5.0
 *   5 danger_n 危险度 = 1 - min(ttc,10)/10
 * outputs[2]:
 *   0 steer_n  [-1,1] → steer = steer_n * steer_limit(v)
 *   1 accel_n  [-1,1] → accel = accel_n>0 ? accel_n*3.5 : accel_n*6.0
 */
static void cortex_build_features(double f[6]) {
    /* planning 轨迹快照 */
    Trajectory traj;
    int have_traj = 0;
    if (g.has_traj) {
        pthread_mutex_lock(&g.traj_mutex);
        traj = g.plan_traj;
        have_traj = (traj.point_count > 0);
        pthread_mutex_unlock(&g.traj_mutex);
    }

    double cte = 0.0, dpsi = 0.0, kappa = 0.0;
    double v_target = (g.has_planning && g.planning_target_speed > 0.0)
                          ? g.planning_target_speed : g.cfg_max_speed;

    if (have_traj) {
        /* 最近点 → CTE / 航向误差（语义同 control_node Stanley：
         * cte 正 = 目标路径在车左侧） */
        int best_i = 0;
        double best_d2 = 1e18;
        for (int i = 0; i < traj.point_count; ++i) {
            double dx = (double)traj.points[i].x - g.ego_x;
            double dy = (double)traj.points[i].y - g.ego_y;
            double d2 = dx * dx + dy * dy;
            if (d2 < best_d2) { best_d2 = d2; best_i = i; }
        }
        const TrajectoryPoint* np = &traj.points[best_i];
        double hx = -sin(g.ego_heading), hy = cos(g.ego_heading);
        cte = ((double)np->x - g.ego_x) * hx + ((double)np->y - g.ego_y) * hy;

        /* 航向误差 wrap 到 [-pi,pi]，正 = 路径朝向偏车左侧 */
        dpsi = (double)np->heading - g.ego_heading;
        /* R14 有界归一化单源：while 逐圈减 2π 对有限极大
         * 角近乎死循环；非有限保持原值不伪造对齐。 */
        double dpsi_norm = 0.0;
        if (perception_heading_normalize(dpsi, &dpsi_norm))
            dpsi = dpsi_norm;

        /* 前视曲率：沿轨迹前进 max(5m, v*0.8) 取该点 kappa */
        double lookahead = fmax(5.0, g.ego_v * 0.8);
        kappa = (double)np->kappa;
        for (int i = best_i; i < traj.point_count; ++i) {
            kappa = (double)traj.points[i].kappa;
            if ((double)traj.points[i].s - (double)np->s >= lookahead) break;
        }

        /* 纵向目标速度：轨迹最近点速度优先 */
        if (np->v > 0.0f) v_target = (double)np->v;
    }

    /* 前向危险度：TTC（语义同 control_node 跟车） */
    double dist = g.front0_x;  /* body-frame longitudinal gap */
    double rel_v = g.front0_vx - g.ego_v;
    double ttc = (rel_v < -0.1 && dist > 0.0) ? dist / (-rel_v) : 99.0;
    double danger = 1.0 - fmin(ttc, 10.0) / 10.0;

    f[0] = cte / 2.0;
    f[1] = dpsi / 0.5;
    f[2] = kappa * 20.0;
    f[3] = g.ego_v / 20.0;
    f[4] = (v_target - g.ego_v) / 5.0;
    f[5] = danger;
}

/*
 * 计算模型输出。
 *
 * 输入特征维度 (in_dim) 由 model.txt 自动决定：
 *   in_dim=4   → v1: [ego_v, ego_y, ego_heading, ego_yaw_rate]（单帧）
 *   in_dim=16  → v2: v1 + front0/1 + control（单帧）
 *   in_dim=80  → v2: 5帧×16维时序滑窗
 *   in_dim=115 → v3: 5帧×23维时序滑窗（场景上下文）
 *
 * 输出维度 (out_dim) 由 model.txt 决定：
 *   out_dim=1 → target_speed
 *   out_dim=2 → target_speed + lateral_d
 *   out_dim=4 → target_speed + lateral_d + throttle + steer
 *   out_dim=5 → throttle + brake + steer + lane_change + confidence（direct_ctrl 完整输出）
 *   out_dim=9 → throttle + brake + steer + lane_change + confidence + k_v_lat_delta + lat_kp_delta + lat_kd_heading_delta + yaw_damping_delta（控制调参）
 */
static void run_inference(double* out_speed, double* out_d,
                          double* out_throttle, double* out_brake,
                          double* out_steer, double* out_lc, double* out_conf,
                          double* out_kv, double* out_kp, double* out_kd, double* out_yd,
                          bool* out_immune_lock = nullptr,
                          double* out_traj_x = nullptr, double* out_traj_y = nullptr,
                          int* out_traj_n = nullptr) {
    constexpr int kInferMaxOut = 128;
    float y[kInferMaxOut] = {0};
    *out_lc = 0.0;
    *out_conf = 0.0;
    *out_kv = 0.0; *out_kp = 0.0; *out_kd = 0.0; *out_yd = 0.0;
    if (out_immune_lock) *out_immune_lock = false;
    if (out_traj_n) *out_traj_n = 0;

    /* 后端 0: 细胞生命体 cortex（6 感受器 → steer/accel 双效应器） */
    if (g.use_cortex) {
        double f[6];
        cortex_build_features(f);
        float cin[6] = {(float)f[0], (float)f[1], (float)f[2],
                        (float)f[3], (float)f[4], (float)f[5]};
        float cout[2] = {0.0f, 0.0f};
        sdsc_cortex_forward(&g.cortex, cin, cout);
        float steer_n = cout[0];
        float accel_n = cout[1];

        /* 语义同 control_node steer_limit_for_speed + physics.cpp 标定 */
        float steer_lim = sdsc_cortex_steer_limit((float)g.ego_v, 1.4f);
        double steer = (double)steer_n * steer_lim;
        double accel = (accel_n > 0.0f) ? accel_n * 3.5f : accel_n * 6.0f;

        *out_throttle = (accel > 0.0) ? fmin(accel / 3.5, 1.0) : 0.0;
        *out_brake    = (accel < 0.0) ? fmin(-accel / 8.0, 1.0) : 0.0;
        *out_steer    = steer;
        *out_speed    = std::clamp(g.ego_v + accel * 0.05, 0.0, g.cfg_max_speed);
        *out_d        = 0.0;
        *out_conf     = 1.0;
        return;
    }

    /* 选定当前活跃后端：ONNX / tiny-MLP / heuristic fallback */
    bool active_loaded = g.use_onnx ? (g.onnx.loaded != 0) : (g.model.loaded != 0);
    int  active_in_dim = g.use_onnx ? g.onnx.in_dim : g.model.in_dim;

    if (active_loaded) {
        float x[TINY_MLP_MAX_IN] = {0};

        if (active_in_dim == 123) {
            /* BEV + 路网拓扑 + 语义意图 123 维状态向量 */
            build_state_123(x);
        } else if (active_in_dim == 59) {
            /* Flow-Matching 59 维归一化状态向量 */
            build_state_59(x);
        } else if (active_in_dim == 115) {
            /* v3: 时序滑窗 5×23 = 115 维（不足 5 帧时前向填充当前帧） */
            float cur[V3_DIM] = {0};
            build_frame(cur, V3_DIM);
            if (g.frame_count >= TEMPORAL_WINDOW) {
                int idx = 0;
                for (int w = 0; w < TEMPORAL_WINDOW; w++) {
                    int fi = (g.frame_head + w) % TEMPORAL_WINDOW;
                    for (int d = 0; d < V3_DIM; d++) {
                        x[idx++] = g.frame_buf[fi][d];
                    }
                }
            } else {
                int have = g.frame_count;
                int pad = TEMPORAL_WINDOW - have;
                int idx = 0;
                for (int w = 0; w < pad; w++) {
                    for (int d = 0; d < V3_DIM; d++) x[idx++] = cur[d];
                }
                for (int w = 0; w < have; w++) {
                    for (int d = 0; d < V3_DIM; d++) x[idx++] = g.frame_buf[w][d];
                }
            }
        } else if (active_in_dim == 80) {
            /* v2: 时序滑窗 5×16 = 80 维（不足 5 帧时前向填充当前帧） */
            float cur[V2_DIM] = {0};
            build_frame(cur, V2_DIM);
            if (g.frame_count >= TEMPORAL_WINDOW) {
                int idx = 0;
                for (int w = 0; w < TEMPORAL_WINDOW; w++) {
                    int fi = (g.frame_head + w) % TEMPORAL_WINDOW;
                    for (int d = 0; d < V2_DIM; d++) {
                        x[idx++] = g.frame_buf[fi][d];
                    }
                }
            } else {
                int have = g.frame_count;
                int pad = TEMPORAL_WINDOW - have;
                int idx = 0;
                for (int w = 0; w < pad; w++) {
                    for (int d = 0; d < V2_DIM; d++) x[idx++] = cur[d];
                }
                for (int w = 0; w < have; w++) {
                    for (int d = 0; d < V2_DIM; d++) x[idx++] = g.frame_buf[w][d];
                }
            }
        } else if (active_in_dim == 23) {
            /* v3: 单帧 23 维 */
            build_frame(x, V3_DIM);
        } else if (active_in_dim >= 16) {
            /* v2: 单帧 16 维 */
            build_frame(x, V2_DIM);
        } else {
            /* v1: 单帧 4 维 */
            x[0] = (float)g.ego_v;
            x[1] = (float)g.ego_y;
            x[2] = (float)g.ego_heading;
            x[3] = (float)g.ego_yaw_rate;
        }

        int n = g.use_onnx ? onnx_backend_forward(&g.onnx, x, y)
                           : tiny_mlp_forward(&g.model, x, y);
        if ((active_in_dim == 59 || active_in_dim == 123) && n >= 60) {
            /* Flow-Matching 15~30 步 × [lx, ly, v, dh] 自车系 3s 轨迹输出（抽样成 15 步覆盖 3.0s） */
            const int total_steps = std::min(30, n / 4);
            const int stride = (total_steps >= 30) ? 2 : 1;
            const int out_steps = std::min(15, (total_steps + stride - 1) / stride);
            const double ch = cos(g.ego_heading);
            const double sh = sin(g.ego_heading);
            if (out_traj_x && out_traj_y && out_traj_n) {
                for (int s = 0; s < out_steps; ++s) {
                    int src = std::min(total_steps - 1, s * stride);
                    double lx = (double)y[src * 4 + 0];
                    double ly = (double)y[src * 4 + 1];
                    out_traj_x[s] = g.ego_x + lx * ch - ly * sh;
                    out_traj_y[s] = g.ego_y + lx * sh + ly * ch;
                }
                *out_traj_n = out_steps;
            }
            int ref_idx = std::min(5, total_steps - 1);
            *out_speed = std::clamp((double)y[ref_idx * 4 + 2], 0.0, g.cfg_max_speed);
            *out_d     = (double)y[ref_idx * 4 + 1];
            *out_conf  = 1.0;
            *out_steer = std::clamp((double)y[ref_idx * 4 + 3], -0.5, 0.5);
            *out_throttle = (*out_speed > g.ego_v + 0.2) ? 0.3 : 0.0;
            *out_brake    = (*out_speed < g.ego_v - 0.5) ? 0.3 : 0.0;
        } else if (n >= 9) {
            /* direct_ctrl + 控制调参输出 */
            *out_throttle = y[0];
            *out_brake    = y[1];
            *out_steer    = y[2];
            *out_lc       = y[3];
            *out_conf     = y[4];
            *out_kv       = y[5];  /* mpc_q_y_delta */
            *out_kp       = y[6];  /* mpc_q_theta_delta */
            *out_kd       = y[7];  /* mpc_r_a_delta — 注意：旧语义为 lat_kd_heading, 现重映射 */
            *out_yd       = y[8];  /* mpc_r_ddelta_delta */
            *out_speed    = g.ego_v + (y[0] - y[1]) * 5.0;
            *out_d        = 0.0;
        } else if (n >= 5) {
            /* direct_ctrl 完整输出 */
            *out_throttle = y[0];
            *out_brake    = y[1];
            *out_steer    = y[2];
            *out_lc       = y[3];
            *out_conf     = y[4];
            *out_speed    = g.ego_v + (y[0] - y[1]) * 5.0;  /* 从 thr/brk 推算参考速度 */
            *out_d        = 0.0;
        } else if (n >= 4) {
            *out_speed    = y[0];
            *out_d        = y[1];
            *out_throttle = y[2];
            *out_steer    = y[3];
        } else if (n >= 2) {
            *out_speed = y[0];
            *out_d     = y[1];
            *out_throttle = 0.5;  /* 回退保守油门 */
            *out_steer = atan2(0.5 * (float)y[1], fmax((float)g.ego_v, 3.0f));
        } else if (n == 1) {
            *out_speed = y[0];
            *out_d     = 0.0;
        } else {
            *out_speed = g.ego_v;
            *out_d     = 0.0;
        }
    } else {
        /* 回退启发式 */
        double target = g.ego_v + 1.0;
        if (target > g.cfg_max_speed) target = g.cfg_max_speed;
        *out_speed    = target;
        *out_d        = 0.0;
        *out_throttle = 0.0;
        *out_brake    = 0.0;
        *out_steer    = 0.0;
    }

    /* 安全夹紧 */
    if (*out_speed < 0.0)              *out_speed = 0.0;
    if (*out_speed > g.cfg_max_speed)  *out_speed = g.cfg_max_speed;
    if (*out_d >  6.0)                 *out_d = 6.0;
    if (*out_d < -6.0)                 *out_d = -6.0;
}

/* ── 从推理输出生成直接控制指令 ───────────────────────────────── */

static void build_control_raw(double pred_speed, double pred_d,
                              double pred_throttle, double pred_brake,
                              double pred_steer, double pred_lc, double pred_conf,
                              uint8_t* buf, size_t* len, const char* mode_tag) {
    (void)pred_lc;
    double throttle = pred_throttle, brake = pred_brake, steer = pred_steer;

    /* 模型未输出有效控制时回退到 PD 推算 */
    if (throttle == 0.0 && brake == 0.0 && steer == 0.0) {
        double error = pred_speed - g.ego_v;
        if (error > 0) {
            throttle = fmin(error / 5.0, 1.0);
            brake = 0.0;
        } else {
            throttle = 0.0;
            brake = fmin((-error) / 8.0, 1.0);
        }
        steer = atan2(0.5 * pred_d, fmax(g.ego_v, 3.0));
    }

    if (steer > 0.22) steer = 0.22;
    if (steer < -0.22) steer = -0.22;
    if (throttle > 1.0) throttle = 1.0;
    if (brake > 1.0) brake = 1.0;

    ControlRaw raw;
    memset(&raw, 0, sizeof(raw));
    raw.seq      = (uint32_t)g.infer_count;
    raw.throttle = (float)throttle;
    raw.brake    = (float)brake;
    raw.steering = (float)steer;
    raw.speed    = (float)g.ego_v;
    raw.target   = (float)pred_speed;
    raw.error    = (float)(pred_speed - g.ego_v);
    /* 方向四：模型自评置信度随命令下发，safety_arbiter 据此决定是否接管。
     * 旧实现 pred_conf 被 (void) 丢弃，仲裁层只能看转向包络——低置信度模型
     * 照样能驱动，违背"达标再逐步接管"。 */
    raw.confidence = (float)(pred_conf < 0.0 ? 0.0 : (pred_conf > 1.0 ? 1.0 : pred_conf));
    snprintf(raw.mode, sizeof(raw.mode), "%s", mode_tag);

    ControlRaw_serialize(&raw, buf, len);
}

/* ── 协程任务 ────────────────────────────────────────────────── */

class InferenceTask : public CoroutineTask {
public:
    InferenceTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport, double frequency_hz) {
        transport_ = transport;
        period_us_ = perception_period_us(frequency_hz, 20.0);
    }

protected:
    Task run() override {
        fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */

        /* periodic_tick 绝对网格替代相对 sleep_us(period)：推理工作时间
         * 不再累积漂移，miss 计数 + 抖动分位见 NodePeriodic。 */
        NodePeriodic periodic{"inference", (uint64_t)period_us_};
        while (!should_stop()) {
            co_await periodic.tick();
            if (should_stop()) break;

            /* OTA 热重载（⑯ R5 移出临界区）：锁内只快照 pending 并
             * 清槽，sha 计算与模型加载在锁外做（旧实现持 model_mutex
             * 做哈希+加载，回调 BUSY ack 被重载时长阻塞无界）。锁外
             * 加载期间新信号可入 pending 单槽、下一周期消费；本轮
             * 内容以加载前后双 sha 对账绑定 ack_sha，文件被下一轮
             * 激活替换则 sha_after 不符、丢弃临时模型不冒充确认。
             * 交换模型仍锁内（与回调 pending 判定互斥；推理同协程线程）。 */
            if (g.reload_flag.load(std::memory_order_acquire)) {
                char ack_id[64], ack_sha[65], ack_nonce[64];
                char model_path_snap[256];
                bool use_cortex_snap;
                pthread_mutex_lock(&g.model_mutex);
                g.reload_flag.store(0, std::memory_order_release);
                strncpy(ack_id, g.pending_reload_id, sizeof(ack_id) - 1);
                ack_id[sizeof(ack_id) - 1] = '\0';
                strncpy(ack_sha, g.pending_reload_sha256, sizeof(ack_sha) - 1);
                ack_sha[sizeof(ack_sha) - 1] = '\0';
                strncpy(ack_nonce, g.pending_reload_nonce,
                        sizeof(ack_nonce) - 1);
                ack_nonce[sizeof(ack_nonce) - 1] = '\0';
                strncpy(model_path_snap, g.model_path,
                        sizeof(model_path_snap) - 1);
                model_path_snap[sizeof(model_path_snap) - 1] = '\0';
                use_cortex_snap = g.use_cortex;
                g.pending_reload_id[0] = '\0';
                g.pending_reload_sha256[0] = '\0';
                g.pending_reload_nonce[0] = '\0';
                pthread_mutex_unlock(&g.model_mutex);

                bool ack_ok = false;
                const char* ack_reason = "load_failed";
                int ack_reload_count = 0;
                /* 内容对账：信号带 sha 时，model_path 当前文件必须就是
                 * 激活的那份，否则不重载（防 runtime 被换后误报确认）。 */
                char file_sha[65] = {0};
                bool sha_mismatch = ack_sha[0] &&
                    (ota_sha256_file(model_path_snap, file_sha) != 0 ||
                     strcmp(file_sha, ack_sha) != 0);
                if (sha_mismatch) {
                    ack_reason = "sha_mismatch";
                    LOG_WARN("inference",
                             "OTA reload rejected: %s sha256 != signal sha256",
                             model_path_snap);
                } else if (use_cortex_snap) {
                    /* cortex 拓扑编译期内固化（bin → C11 头），无运行时文件可热载 */
                    ack_reason = "cortex_ignored";
                    LOG_INFO("inference", "OTA reload ignored: cortex topology is compile-time fixed");
                } else if (path_has_suffix(model_path_snap, ".onnx")) {
                    OnnxBackend nb{};
                    if (onnx_backend_load(&nb, model_path_snap) == 0 &&
                        dims_supported(nb.in_dim, nb.out_dim)) {
                        /* 加载后复算 sha：锁外窗口文件被替换则丢弃。 */
                        char sha_after[65] = {0};
                        if (ack_sha[0] &&
                            (ota_sha256_file(model_path_snap, sha_after) != 0 ||
                             strcmp(sha_after, ack_sha) != 0)) {
                            ack_reason = "sha_mismatch";
                            onnx_backend_free(&nb);
                            LOG_WARN("inference",
                                     "OTA reload discarded: %s changed during load",
                                     model_path_snap);
                        } else {
                            pthread_mutex_lock(&g.model_mutex);
                            onnx_backend_free(&g.onnx);
                            g.onnx = nb;
                            g.use_onnx = true;
                            g.reload_count++;
                            ack_reload_count = g.reload_count;
                            /* 重载可能跨越维度边界（16↔115）：frame_dim 只
                             * init 时设过一次，不重算会让 build_frame 按旧
                             * 列数写缓冲、新模型读满 23 列。同时重置时序
                             * 窗口，避免新旧维度帧混在 5×23 缓冲里。 */
                            g.frame_dim = (g.onnx.in_dim == 23 ||
                                           g.onnx.in_dim == 115)
                                          ? V3_DIM : V2_DIM;
                            g.frame_head = 0;
                            g.frame_count = 0;
                            pthread_mutex_unlock(&g.model_mutex);
                            ack_ok = true;
                            ack_reason = "ok";
                            LOG_INFO("inference", "OTA hot-reload #%d ONNX from %s (in=%d out=%d)",
                                     ack_reload_count, model_path_snap,
                                     nb.in_dim, nb.out_dim);
                        }
                    } else {
                        onnx_backend_free(&nb);
                        LOG_WARN("inference", "OTA ONNX hot-reload failed/维度错: %s", model_path_snap);
                    }
                } else {
                    TinyMLP new_model;
                    if (tiny_mlp_load(&new_model, model_path_snap) == 0) {
                        if (!dims_supported(new_model.in_dim, new_model.out_dim)) {
                            ack_reason = "dims_unsupported";
                            LOG_WARN("inference", "OTA hot-reload 维度不支持: in=%d out=%d (%s)",
                                     new_model.in_dim, new_model.out_dim, model_path_snap);
                        } else {
                            char sha_after[65] = {0};
                            if (ack_sha[0] &&
                                (ota_sha256_file(model_path_snap, sha_after) != 0 ||
                                 strcmp(sha_after, ack_sha) != 0)) {
                                ack_reason = "sha_mismatch";
                                LOG_WARN("inference",
                                         "OTA reload discarded: %s changed during load",
                                         model_path_snap);
                            } else {
                                pthread_mutex_lock(&g.model_mutex);
                                g.model = new_model;
                                g.use_onnx = false;
                                g.reload_count++;
                                ack_reload_count = g.reload_count;
                                /* 同上：重载跨维度边界时重算 frame_dim +
                                 * 重置时序窗口 */
                                g.frame_dim = (g.model.in_dim == 23 ||
                                               g.model.in_dim == 115)
                                              ? V3_DIM : V2_DIM;
                                g.frame_head = 0;
                                g.frame_count = 0;
                                pthread_mutex_unlock(&g.model_mutex);
                                ack_ok = true;
                                ack_reason = "ok";
                                LOG_INFO("inference", "OTA hot-reload #%d from %s (in=%d hid=%d out=%d)",
                                         ack_reload_count, model_path_snap,
                                         new_model.in_dim, new_model.hid_dim,
                                         new_model.out_dim);
                            }
                        }
                    } else {
                        LOG_WARN("inference", "OTA hot-reload failed: %s", model_path_snap);
                    }
                }
                if (!ack_ok) {
                    pthread_mutex_lock(&g.model_mutex);
                    ack_reload_count = g.reload_count;
                    pthread_mutex_unlock(&g.model_mutex);
                }
                publish_reload_ack(transport_, ack_id, ack_sha, ack_nonce,
                                   ack_ok, ack_reason, ack_reload_count);
            }

            if (!g.has_fusion) continue;

            /* 将当前帧压入时序缓冲 */
            push_frame();

            double pred_speed = 0.0, pred_d = 0.0;
            double pred_throttle = 0.0, pred_brake = 0.0, pred_steer = 0.0;
            double pred_lc = 0.0, pred_conf = 0.0;
            double pred_kv = 0.0, pred_kp = 0.0, pred_kd = 0.0, pred_yd = 0.0;
            bool   pred_immune_lock = false;
            double pred_traj_x[15]{};
            double pred_traj_y[15]{};
            int pred_traj_n = 0;
            const uint64_t infer_t0_us = clock_now_us();
            run_inference(&pred_speed, &pred_d,
                          &pred_throttle, &pred_brake, &pred_steer,
                          &pred_lc, &pred_conf,
                          &pred_kv, &pred_kp, &pred_kd, &pred_yd,
                          &pred_immune_lock,
                          pred_traj_x, pred_traj_y, &pred_traj_n);
            const uint64_t infer_dt_us = clock_now_us() - infer_t0_us;
            latency_guard_.record(infer_dt_us);
            const bool latency_budget_exceeded = latency_guard_.p99_exceeds_budget(50000);
            if (latency_guard_.hard_timeout(100000)) {
                pred_conf = 0.0;
                if (g.infer_count % 20 == 0) {
                    LOG_WARN("inference",
                             "inference latency hard timeout: last=%llu us p99=%llu us (>100ms), forcing conf=0",
                             (unsigned long long)infer_dt_us,
                             (unsigned long long)latency_guard_.p99_us());
                }
            } else if (latency_budget_exceeded && g.infer_count % 50 == 0) {
                LOG_WARN("inference",
                         "inference P99 latency %llu us exceeds 50ms budget",
                         (unsigned long long)latency_guard_.p99_us());
            }

            /* 影子对比: 与 planning 输出的目标速度差 */
            double shadow_delta = g.has_planning
                ? (pred_speed - g.planning_target_speed) : 0.0;
            if (g.has_planning) {
                g.shadow_abs_sum += fabs(shadow_delta);
                g.shadow_sq_sum  += shadow_delta * shadow_delta;
                g.shadow_n++;
                /* 稳态窗：仅当自车速度已接近 planning 目标（|plan−ego| 小）时，
                 * delta 才是"模型想不想跟上车"的公平度量；起步/急加速瞬态
                 * （ego 远低于 plan）增量模型表达不了绝对目标，剔除不纳入。 */
                const double SETTLED_BAND = 4.0;  /* m/s */
                if (fabs(g.planning_target_speed - g.ego_v) < SETTLED_BAND) {
                    g.shadow_settled_abs_sum += fabs(shadow_delta);
                    g.shadow_settled_sq_sum  += shadow_delta * shadow_delta;
                    g.shadow_settled_n++;
                }
            }

            /* 影子对比: 与 control 输出的转向角偏差 */
            if (g.has_control) {
                double steer_delta = pred_steer - g.ctrl_steer;
                g.shadow_steer_abs_sum += fabs(steer_delta);
                g.shadow_steer_sq_sum  += steer_delta * steer_delta;
                g.shadow_steer_n++;
            }

            /* 优先采用 Flow-Matching 15 步真实轨迹，否则回退运动学外推 (10 步，dt=0.3s) */
            constexpr int kMaxRolloutSteps = 15;
            const int rollout_steps = (pred_traj_n > 0) ? std::min(pred_traj_n, kMaxRolloutSteps) : 10;
            constexpr double kDt = 0.3;
            constexpr double kWheelbase = 2.8;
            double rollout_x[kMaxRolloutSteps]{};
            double rollout_y[kMaxRolloutSteps]{};
            if (pred_traj_n > 0) {
                for (int step = 0; step < rollout_steps; ++step) {
                    rollout_x[step] = pred_traj_x[step];
                    rollout_y[step] = pred_traj_y[step];
                }
            } else {
                double sim_x = g.ego_x;
                double sim_y = g.ego_y;
                double sim_psi = g.ego_heading;
                double sim_v = g.ego_v;
                for (int step = 0; step < rollout_steps; ++step) {
                    sim_v += (pred_speed - sim_v) * 0.3;
                    double psi_dot = (sim_v / kWheelbase) * tan(pred_steer);
                    sim_psi += psi_dot * kDt;
                    sim_x += sim_v * cos(sim_psi) * kDt;
                    sim_y += sim_v * sin(sim_psi) * kDt;
                    rollout_x[step] = sim_x;
                    rollout_y[step] = sim_y;
                }
            }

            if (g.has_traj) {
                pthread_mutex_lock(&g.traj_mutex);
                int plan_cnt = g.plan_traj.point_count;
                if (plan_cnt > 0) {
                    double dist_sum = 0.0;
                    for (int step = 0; step < rollout_steps; ++step) {
                        double min_d2 = 1e18;
                        for (int pi = 0; pi < plan_cnt; ++pi) {
                            double dx = (double)g.plan_traj.points[pi].x - rollout_x[step];
                            double dy = (double)g.plan_traj.points[pi].y - rollout_y[step];
                            double d2 = dx * dx + dy * dy;
                            if (d2 < min_d2) min_d2 = d2;
                        }
                        dist_sum += sqrt(min_d2);
                    }
                    double ade = dist_sum / (double)rollout_steps;
                    double fde_min_d2 = 1e18;
                    for (int pi = 0; pi < plan_cnt; ++pi) {
                        double dx = (double)g.plan_traj.points[pi].x - rollout_x[rollout_steps - 1];
                        double dy = (double)g.plan_traj.points[pi].y - rollout_y[rollout_steps - 1];
                        double d2 = dx * dx + dy * dy;
                        if (d2 < fde_min_d2) fde_min_d2 = d2;
                    }
                    double fde = sqrt(fde_min_d2);

                    g.last_shadow_ade = ade;
                    g.last_shadow_fde = fde;
                    g.shadow_ade_sum += ade;
                    g.shadow_fde_sum += fde;
                    g.shadow_traj_n++;
                }
                pthread_mutex_unlock(&g.traj_mutex);
            }

            const char* model_name = g.use_cortex ? "sdsc-cortex"
                                   : g.use_onnx ? (g.onnx.loaded ? "onnx" : "heuristic")
                                                : (g.model.loaded ? "tiny-mlp" : "heuristic");
            const bool speed_contract = shadow_speed_gate_supported();
            write_shadow_sidecar(shadow_delta, pred_speed, model_name);

            /* 所有模式下都发布 inference/trajectory 供监控 */
            {
                cJSON* tj_root = cJSON_CreateObject();
                cJSON* pts_arr = cJSON_CreateArray();
                for (int step = 0; step < rollout_steps; ++step) {
                    cJSON* pt = cJSON_CreateObject();
                    cJSON_AddNumberToObject(pt, "x", rollout_x[step]);
                    cJSON_AddNumberToObject(pt, "y", rollout_y[step]);
                    cJSON_AddItemToArray(pts_arr, pt);
                }
                cJSON_AddItemToObject(tj_root, "trajectory", pts_arr);
                if (g.shadow_traj_n > 0) {
                    cJSON_AddNumberToObject(tj_root, "shadow_ade", g.last_shadow_ade);
                    cJSON_AddNumberToObject(tj_root, "shadow_fde", g.last_shadow_fde);
                }
                cJSON_AddStringToObject(tj_root, "type", "inference");
                cJSON_AddStringToObject(tj_root, "model", model_name);
                cJSON_AddStringToObject(tj_root, "prediction_contract",
                                        speed_contract ? "target_speed" : "direct_control");
                cJSON_AddBoolToObject(tj_root, "shadow_gate_supported", speed_contract);
                cJSON_AddNumberToObject(tj_root, "infer", g.infer_count);
                cJSON_AddTrueToObject(tj_root, "shadow");
                cJSON_AddNumberToObject(tj_root, "target_speed", pred_speed);
                cJSON_AddNumberToObject(tj_root, "lateral_d", pred_d);
                cJSON_AddNumberToObject(tj_root, "shadow_delta", shadow_delta);
                cJSON_AddNumberToObject(tj_root, "throttle", pred_throttle);
                cJSON_AddNumberToObject(tj_root, "brake", pred_brake);
                cJSON_AddNumberToObject(tj_root, "steer", pred_steer);
                cJSON_AddNumberToObject(tj_root, "lane_change", pred_lc);
                cJSON_AddNumberToObject(tj_root, "confidence", pred_conf);
                cJSON_AddBoolToObject(tj_root, "immune_lock", pred_immune_lock);
                cJSON_AddNumberToObject(tj_root, "latency_us", (double)infer_dt_us);
                cJSON_AddNumberToObject(tj_root, "latency_p99_us", (double)latency_guard_.p99_us());
                cJSON_AddBoolToObject(tj_root, "latency_budget_exceeded", latency_budget_exceeded);
                cJSON* ego_obj = cJSON_CreateObject();
                cJSON_AddNumberToObject(ego_obj, "x", g.ego_x);
                cJSON_AddNumberToObject(ego_obj, "y", g.ego_y);
                cJSON_AddNumberToObject(ego_obj, "v", g.ego_v);
                cJSON_AddItemToObject(tj_root, "ego", ego_obj);

                if (g.has_obstacles) {
                    cJSON* front0_obj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(front0_obj, "x", g.front0_x);
                    cJSON_AddNumberToObject(front0_obj, "y", g.front0_y);
                    cJSON_AddNumberToObject(front0_obj, "vx", g.front0_vx);
                    cJSON_AddNumberToObject(front0_obj, "type", g.front0_type);
                    cJSON_AddItemToObject(tj_root, "front0", front0_obj);
                }

                char* tj_s = cJSON_PrintUnformatted(tj_root);
                transport_publish(transport_, "inference/trajectory",
                                  (const uint8_t*)tj_s, (uint32_t)strlen(tj_s) + 1);
                free(tj_s);
                cJSON_Delete(tj_root);
            }

            /* 发布 MPC 权重调参增量（学习闭环输出 → control_node） */
            {
                cJSON* cd_root = cJSON_CreateObject();
                cJSON_AddNumberToObject(cd_root, "mpc_q_y_delta", pred_kv);
                cJSON_AddNumberToObject(cd_root, "mpc_q_theta_delta", pred_kp);
                cJSON_AddNumberToObject(cd_root, "mpc_r_a_delta", pred_kd);
                cJSON_AddNumberToObject(cd_root, "mpc_r_ddelta_delta", pred_yd);
                cJSON_AddNumberToObject(cd_root, "infer", g.infer_count);
                char* cd_s = cJSON_PrintUnformatted(cd_root);
                transport_publish(transport_, "inference/control_delta",
                                  (const uint8_t*)cd_s, (uint32_t)strlen(cd_s) + 1);
                free(cd_s);
                cJSON_Delete(cd_root);
            }

            /* plan_assist 模式: 额外发布结构化轨迹供 planning 消费 */
            if (g.control_mode == CTRL_MODE_PLAN_ASSIST) {
                cJSON* as_root = cJSON_CreateObject();
                cJSON_AddStringToObject(as_root, "type", "assist");
                cJSON_AddNumberToObject(as_root, "speed", pred_speed);
                cJSON_AddNumberToObject(as_root, "d", pred_d);
                /* 方向四：planning 的 model_assist 消费速度建议（speed 已在上方）+ 置信度。 */
                cJSON_AddNumberToObject(as_root, "confidence", pred_conf);
                cJSON_AddNumberToObject(as_root, "throttle", pred_throttle);
                cJSON_AddNumberToObject(as_root, "steer", pred_steer);
                cJSON_AddNumberToObject(as_root, "infer", g.infer_count);
                char* as_s = cJSON_PrintUnformatted(as_root);
                transport_publish(transport_, "inference/assist",
                                  (const uint8_t*)as_s, (uint32_t)strlen(as_s) + 1);
                free(as_s);
                cJSON_Delete(as_root);
            }

            /* direct_ctrl 模式: 发布推理控制指令（safety_control 兜底） */
            if (g.control_mode == CTRL_MODE_DIRECT) {
                uint8_t raw_buf[64];
                size_t  raw_len = sizeof(raw_buf);
                const char* mode_tag = pred_immune_lock ? "AEB_IMMUNE" : "INFER";
                build_control_raw(pred_speed, pred_d,
                                  pred_throttle, pred_brake, pred_steer,
                                  pred_lc, pred_conf,
                                  raw_buf, &raw_len, mode_tag);
                transport_publish(transport_, "inference/raw_cmd",
                                  raw_buf, (uint32_t)raw_len);
            }

            g.infer_count++;

            if (g.infer_count % 25 == 1) {
                const char* mode_str = "shadow";
                if (g.control_mode == CTRL_MODE_PLAN_ASSIST) mode_str = "plan_assist";
                else if (g.control_mode == CTRL_MODE_DIRECT) mode_str = "direct_ctrl";
                LOG_INFO("inference",
                    "#%d [%s%s] mode=%s ego_v=%.1f → speed=%.1f d=%.2f (shadow Δ=%.2f vs planning)",
                    g.infer_count, model_name, pred_immune_lock ? " [IMMUNE_LOCK]" : "", mode_str,
                    g.ego_v, pred_speed, pred_d, shadow_delta);
            }
        }

        periodic.log_summary();
        LOG_INFO("inference", "stopped (%d inferences, state=%s)",
                 g.infer_count, statem_state_name(&g.sm, g.sm.current));
        statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
        statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    }

private:
    Transport* transport_;
    long       period_us_;
    adas_infer::InferenceLatencyGuard latency_guard_{};
};

/* ── TaskBase 包装器（宏生成） — 必须在 inference_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(InferenceTask, inference)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = {
    "fusion/localization",
    "planning/trajectory",
    "perception/obstacles",   /* v2 */
    "control/cmd",            /* v2 */
    "model_ota/active",       /* OTA 热重载信号 */
    "road/traffic_lights",    /* v3 场景上下文 */
    "road/geometry",          /* v3 场景上下文 */
    nullptr
};
static const char* s_outputs[] = {
    "inference/trajectory",
    "inference/assist",       /* plan_assist 模式 */
    "inference/raw_cmd",      /* direct_ctrl 模式 */
    "model_ota/reload_ack",   /* OTA reload 确认（⑯ R2） */
    nullptr
};

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾 */

static int inference_init(MessageBus* bus, Transport* transport,
                          DiscoveryManager* discovery, Scheduler* scheduler,
                          const char* params_json) {
    /* 清零并重新初始化 */
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;
    g.control_mode = CTRL_MODE_SHADOW;  /* 默认安全模式 */

    /* init 清 flag 与 pending 残留（⑯ R5）：旧实现只清 flag，
     * pending id/sha/nonce 残留可让首条信号误判 BUSY/幂等。 */
    g.reload_flag.store(0, std::memory_order_release);
    g.pending_reload_id[0] = '\0';
    g.pending_reload_sha256[0] = '\0';
    g.pending_reload_nonce[0] = '\0';

    g.ego_x = g.ego_y = g.ego_v = g.ego_heading = g.ego_yaw_rate = 0.0;
    g.has_fusion = 0;

    g.front0_x = g.front0_y = g.front0_vx = 0.0;
    g.front0_type = g.front0_confidence = 0.0;
    g.front1_x = g.front1_y = g.front1_vx = 0.0;
    g.front1_type = g.front1_confidence = 0.0;
    g.has_obstacles = 0;

    g.ctrl_brake = 0.0;
    g.ctrl_emergency_stop = 0;
    g.has_control = 0;

    g.planning_target_speed = 0.0;
    g.has_planning = 0;

    /* v3 场景上下文 */
    g.tl_state = -1.0;
    g.tl_distance = -1.0;
    g.road_curvature = 0.0;
    g.road_speed_limit = 30.0;
    g.lane_count = 2.0;
    g.lane_width = 3.5;
    g.ego_lane_offset = 0.0;
    g.has_scene = 0;
    g.frame_head = 0;
    g.frame_count = 0;
    memset(g.frame_buf, 0, sizeof(g.frame_buf));

    g.infer_count = 0;
    g.reload_count = 0;
    g.sidecar_path[0] = '\0';
    g.shadow_abs_sum = 0.0;
    g.shadow_sq_sum = 0.0;
    g.shadow_n = 0;
    g.sidecar_last_us = 0;

    /* 默认参数 */
    g.cfg_max_speed    = 20.0;
    g.cfg_frequency_hz = 20.0;  /* 和 control 对齐，时序滑窗需要更高帧率 */
    strncpy(g.model_path, "tools/train/model.txt", sizeof(g.model_path) - 1);

    /* R14 params 入口（契约 §11 全出口同口径）：合法
     * JSON 对象/键不重复/已知键表，frequency_hz
     * [1,200]Hz init 拒绝——旧口径 1e-12 静默接受
     * period 强转溢出近乎永睡、拼错键回默认。 */
    {
        static const char* const kKnown[] = {
            "max_speed", "frequency_hz", "model_path",
            "control_mode", "backend", "shadow_sidecar_path",
        };
        cJSON* p = NULL;
        if (!perception_params_parse_object(
                "inference", params_json, kKnown,
                sizeof(kKnown) / sizeof(kKnown[0]), &p))
            return -1;
        if (p) {
            cJSON* j;
            if (!perception_params_frequency(
                    "inference", p, "frequency_hz",
                    &g.cfg_frequency_hz)) {
                cJSON_Delete(p);
                return -1;
            }
            j = cJSON_GetObjectItemCaseSensitive(p, "max_speed");
            if (cJSON_IsNumber(j)) g.cfg_max_speed = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "model_path");
            if (cJSON_IsString(j) && j->valuestring) {
                strncpy(g.model_path, j->valuestring, sizeof(g.model_path) - 1);
                g.model_path[sizeof(g.model_path) - 1] = '\0';
            }
            j = cJSON_GetObjectItemCaseSensitive(p, "control_mode");
            if (cJSON_IsString(j) && j->valuestring) {
                if (strcmp(j->valuestring, "plan_assist") == 0)
                    g.control_mode = CTRL_MODE_PLAN_ASSIST;
                else if (strcmp(j->valuestring, "direct_ctrl") == 0)
                    g.control_mode = CTRL_MODE_DIRECT;
            }
            /* 推理后端选择："cortex" → 细胞生命体（编译内 bin 导出拓扑）。
             * 其余值/缺省 → 按 model_path 后缀自动选 ONNX / tiny-MLP。 */
            j = cJSON_GetObjectItemCaseSensitive(p, "backend");
            if (cJSON_IsString(j) && j->valuestring &&
                strstr(j->valuestring, "cortex"))
                g.cfg_cortex_requested = true;
            /* 影子 sidecar 输出路径（供 demo_evaluator / modelctl promote 门禁）。
             * 未配置时按后端自动决定（真实模型才写，heuristic 不写，见下）。 */
            j = cJSON_GetObjectItemCaseSensitive(p, "shadow_sidecar_path");
            if (cJSON_IsString(j) && j->valuestring) {
                strncpy(g.sidecar_path, j->valuestring, sizeof(g.sidecar_path) - 1);
                g.sidecar_path[sizeof(g.sidecar_path) - 1] = '\0';
            }
            cJSON_Delete(p);
        }
    }

    pthread_mutex_init(&g.model_mutex, nullptr);
    pthread_mutex_init(&g.traj_mutex, nullptr);

    /* 按 model_path 后缀选后端：.onnx → ONNX Runtime，其余（.txt）→ tiny-MLP。
     * 加载后校验 in/out 维度∈支持集，不符则拒绝并降级：ONNX 失败/维度错/未编译
     * → 回退 tiny-MLP（此时 .onnx 路径对 tiny_mlp_load 必然失败 → heuristic），
     * 保证「模型跑进 pipeline」这条链路永远可运行。 */
    g.use_onnx = false;
    g.use_cortex = false;

    if (g.cfg_cortex_requested ||
        strstr(g.model_path, "cortex") != nullptr) {
        /* 细胞生命体后端：拓扑由 kun-cellular 训练产物 (.bin) 经
         * export_sdsc_cortex.py 导出为 C11 头，编译期固化，零堆分配。 */
        sdsc_cortex_init_default_adas(&g.cortex);
        g.use_cortex = true;
        LOG_INFO("inference",
                 "SDSC cellular organism initialized (Zero-GC C11 kernel, cells=%d in=%d out=2)",
                 (int)SDSC_CELL_COUNT, (int)SDSC_RECEPTOR_COUNT);
    } else if (path_has_suffix(g.model_path, ".onnx")) {
        if (onnx_backend_load(&g.onnx, g.model_path) == 0 &&
            dims_supported(g.onnx.in_dim, g.onnx.out_dim)) {
            g.use_onnx = true;
            LOG_INFO("inference", "ONNX model loaded from %s (in=%d out=%d)",
                     g.model_path, g.onnx.in_dim, g.onnx.out_dim);
        } else {
            if (g.onnx.loaded)
                LOG_WARN("inference", "ONNX %s 维度不支持 (in=%d out=%d)，降级 tiny-MLP",
                         g.model_path, g.onnx.in_dim, g.onnx.out_dim);
            else
                LOG_WARN("inference", "ONNX 加载失败/未编译 %s，降级 tiny-MLP/heuristic",
                         g.model_path);
            onnx_backend_free(&g.onnx);
            g.model.loaded = (tiny_mlp_load(&g.model, g.model_path) == 0) ? 1 : 0;
        }
    } else if (tiny_mlp_load(&g.model, g.model_path) == 0) {
        if (!dims_supported(g.model.in_dim, g.model.out_dim)) {
            LOG_WARN("inference", "model %s 维度不支持 (in=%d out=%d)，拒绝加载",
                     g.model_path, g.model.in_dim, g.model.out_dim);
            memset(&g.model, 0, sizeof(g.model));
        } else {
            LOG_INFO("inference", "model loaded from %s (in=%d hid=%d out=%d)",
                     g.model_path, g.model.in_dim, g.model.hid_dim, g.model.out_dim);
        }
    } else {
        g.model.loaded = 0;
        LOG_INFO("inference",
                 "no model at %s — using heuristic policy (train via tools/train/)",
                 g.model_path);
    }

    /* 根据活跃后端的输入维度自动选择帧维度 */
    int active_in = g.use_onnx ? g.onnx.in_dim : g.model.in_dim;
    g.frame_dim = (active_in == 23 || active_in == 115) ? V3_DIM : V2_DIM;

    /* sidecar 默认策略：加载了真实模型才写（heuristic 的 delta 不该进 shadow 门禁）。
     * worker 评测通过 FLOWENGINE_TEMP_DIR 隔离 sidecar，避免并发场景互读。 */
    if (!g.sidecar_path[0] && (g.use_onnx ? g.onnx.loaded : g.model.loaded)) {
        const char* temp_dir = getenv("FLOWENGINE_TEMP_DIR");
        if (temp_dir && temp_dir[0]) {
            snprintf(g.sidecar_path, sizeof(g.sidecar_path),
                     "%s/flow_tiny_inference.json", temp_dir);
        } else {
            strncpy(g.sidecar_path, "/tmp/flow_tiny_inference.json",
                    sizeof(g.sidecar_path) - 1);
        }
        g.sidecar_path[sizeof(g.sidecar_path) - 1] = '\0';
    }

    transport_subscribe(transport, "fusion/localization", on_fusion, nullptr);
    transport_subscribe(transport, "planning/trajectory", on_planning, nullptr);
    transport_subscribe(transport, "perception/obstacles", on_obstacles, nullptr);  /* v2 */
    transport_subscribe(transport, "control/cmd", on_control_cmd, nullptr);         /* v2 */
    transport_subscribe(transport, "model_ota/active", on_model_ota_active, nullptr); /* OTA */
    /* v3 场景上下文 */
    transport_subscribe(transport, "road/traffic_lights", on_traffic_lights, nullptr);
    transport_subscribe(transport, "road/geometry", on_road_geometry, nullptr);
    transport_advertise(transport, "inference/trajectory", 0x1F5E2A10u);
    transport_advertise(transport, "model_ota/reload_ack", 0x4F544104u);
    if (g.control_mode >= CTRL_MODE_PLAN_ASSIST)
        transport_advertise(transport, "inference/assist", 0x1F5E2A11u);
    if (g.control_mode >= CTRL_MODE_DIRECT)
        transport_advertise(transport, "inference/raw_cmd", 0x2D95C6E0u);

    discovery_advertise(discovery, "fusion/localization", 0xF0ED10C0u,
                        CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "inference/trajectory", 0x1F5E2A10u,
                        CAP_PUBLISHER, g.cfg_frequency_hz);

    statem_init(&g.sm, nullptr, SM_STATE_INITIALIZED, "inference");
    statem_send_event(&g.sm, SM_EVENT_START, nullptr);

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "inference");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = inference_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("inference", "inference_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport, g.cfg_frequency_hz);
    s_plugin.taskbase = inference_get_base(g.task_wrapper);

    const char* mode_str = "shadow";
    if (g.control_mode == CTRL_MODE_PLAN_ASSIST) mode_str = "plan_assist";
    else if (g.control_mode == CTRL_MODE_DIRECT) mode_str = "direct_ctrl";
    LOG_INFO("inference", "initialized (FlowCoro, mode=%s, %.0f Hz, max=%.0f m/s, %s)",
             mode_str, g.cfg_frequency_hz, g.cfg_max_speed,
             g.use_onnx ? "onnx loaded"
                        : (g.model.loaded ? "tiny-mlp loaded" : "heuristic fallback"));
    return 0;
}

static int inference_start(void) {
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) LOG_WARN("inference", "node_start_managed failed: %d", rc);
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("inference", "started (managed mode) [state=%s]", statem_state_name(&g.sm, g.sm.current));
    return 0;
}

static void inference_stop(void) {
    if (g.task_wrapper) {
        inference_stop(&g.task_wrapper->base);
    }
}

static void inference_cleanup(void) {
    if (g.task_wrapper) {
        inference_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    onnx_backend_free(&g.onnx);
    g.use_cortex = false;
    pthread_mutex_destroy(&g.model_mutex);
    statem_cleanup(&g.sm);
    LOG_INFO("inference", "cleanup done (reloads=%d)", g.reload_count);
}

static int inference_health(void) { return 0; }

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "inference",
    "2.1.0",
    "On-vehicle MLP inference (v2: 16-dim + OTA hot-reload) [FlowCoro]",
    s_inputs,
    s_outputs,
    inference_init,
    inference_start,
    inference_stop,
    inference_cleanup,
    inference_health,
    nullptr,  /* taskbase: 在 init() 中通过 inference_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
