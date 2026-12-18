/**
 * bev_detection_node.cpp — BEV 多模态感知检测节点 (FlowCoro 协程版, 影子模式)
 *
 * 架构升级 Phase 4 的主节点：把「DBSCAN + 最近邻」目标级感知，替换/并行为
 * 「BEV 检测头」数据驱动感知。整条链路：
 *
 *   vehicle/state (真值阱物 oxN/oyN/...) + road/geometry (车道数/宽)
 *        │  下落 ego_x/y/heading + 阱物数组                 
 *        ▼
 *   bev_pre_rasterize  →  NCHW 特征图 [1,C,H,W]（占据/速度/类型/存在度）
 *        │
 *        ▼
 *   bev_onnx_backend_forward  →  模型输出张量（heatmap / 回归…，多入多出，保形）
 *        │
 *        ▼
 *   解码 → BevPostDet[]   （真 head 网络的输出语义由具体模型决定，
 *                           此处提供 heatmap 峰值解码占位 + 无模型回退真值直通）
 *        │
 *        ▼
 *   bev_post_to_obstacle_list  →  ObstacleList（老协议，lane_id 公式与
 *                                perception_node 一致）→ 发布 bev/obstacles（shadow）
 *
 * 设计要点（对齐 CLAUDE.md 影子模式纪律）：
 *   1. 影子模式：发布到独立 topic bev/obstacles（非 perception/obstacles），
 *      不接入 control/safety 链路。安全永远由原 perception → planning → control →
 *      safety_control 兜底。模型哪怕随机权重/未训练，也绝不干扰真实控制。
 *   2. 零重型依赖回退：model_path 指向 .onnx 且编译了 HAVE_ONNXRUNTIME 时加载
 *      BEV 检测头；否则走「真值直通」基线（把 vehicle/state 的阱物当作"完美
 *      检测"直接转换成 ObstacleList）。这样．链路始终可运行，模型 drop-in 后
 *      只改「解码」一步。
 *   3. 多模态扩展点：bev_onnx_backend 支持 8 路输入/8 路输出、任意 rank。当前
 *      只喂 1 路（LiDAR 真值 NCHW），相机/IMU 分支后续按 bev_pre 同约定追加。
 *   4. OTA 热重载：接收 model_ota/active 的 "reload" 信号，加锁原子替换模型。
 *
 * 采用 CoroutineTask（线程池 resume）：前向 + 解码为重计算，同步 resume 会阻塞
 * 消息总线分发线程导致 drops，故沿用 inference_node 的线程池 resume 模式。
 * flowcoro 为 header-only（INTERFACE），只需 FLOWCORO_INTEGRATION + -fcoroutines。
 */

#include "node_plugin.h"
#include "fp_env.h"          /* FTZ/DAZ 防 denormal → strtod 断言崩溃 */
#include "state_machine.h"
#include "adas_msgs_gen.h"
#include "coroutine_task.h"
#include "clock_service.h"
#include "bev_onnx_backend.h"
#include "bev_cnn_native.h"
#include "bev_pre.h"
#include "bev_post.h"
#include "perception_contract.h"  /* ⑪ 出口失败语义契约 */
#include "serializer.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>

namespace {

/* ── 节点本地状态 ───────────────────────────────────────────── */

struct BevDetectionContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    ReflectiveStateMachine sm{};

    /* BEV 检测头（可选）。未加载/未编译 ORT 时 loaded=0 → 真值直通回退。 */
    BevCnnModel     cnn_model{};
    BevOnnxBackend  onnx{};
    pthread_mutex_t model_mutex{};
    char    model_path[256]{};

    int     use_sensor_input{0};
    int     enable_shadow{1};   /* 1=发布 bev/obstacles shadow 输出 */
    double  cfg_frequency_hz{10.0};

    /* 真实传感器输入缓存（静态缓冲，避免 41KB LidarPointCloud 进回调栈/协程帧） */
    pthread_mutex_t sensor_mutex = PTHREAD_MUTEX_INITIALIZER;
    LidarPointCloud cloud{};
    BevSensorPoint  sensor_pts[2048]{};
    uint32_t        cloud_seq{0};
    uint32_t        last_cloud_seq{0};     /* 已消费点云序号（防旧云复读） */
    uint64_t        cloud_arrival_us{0};   /* sim 域到达（sensor_mutex 保护） */
    uint64_t        cloud_arrival_wall_us{0}; /* monotonic 到达（新鲜度） */
    uint64_t        cloud_timestamp_us{0}; /* sensor_mutex 保护 */
    /* R8: sensor/lidar 标量缓存已删——lidar_intensity 光栅化
     * 从不读取（死字段），为它加的新鲜度门守的是不存在的
     * 消费面，订阅/字段/门整链移除，特征图逐字节不变。 */
    LidarFrame      camera_frame{};
    int             has_camera_frame{0};
    uint64_t        camera_frame_wall_us{0}; /* R7 monotonic 到达（辅助新鲜度） */

    /* OTA 热重载：model_ota/active 收到 "reload" 信号时置 1 */
    volatile int reload_flag{0};

    /* ego（来自 vehicle/state：x/y/z/hdg/spd） */
    double  ego_x{0}, ego_y{0}, ego_z{0}, ego_heading{0}, ego_speed{0};
    volatile int has_ego{0};
    uint64_t last_ego_us{0};       /* sim 域到达（出口打戳） */
    uint64_t last_ego_wall_us{0};  /* monotonic 到达（新鲜度门） */
    /* ⑪ 出口契约：最近成功发帧 / 启动时刻（monotonic，health）/ 停发计数 */
    uint64_t last_publish_wall_us{0};        /* 最近主模态（sensor 模型）发帧 */
    uint64_t last_degraded_publish_wall_us{0}; /* R7 最近降级帧（直通/真值输入模型） */
    uint64_t started_wall_us{0};
    int      last_publish_fake{0}; /* 最近一帧假源（直通或真值输入，health -1） */
    uint32_t aux_stale_count{0};   /* R8 辅助曾到达陈旧、回退默认的已发布帧数（一帧多路只计一次） */
    uint32_t aux_reject_count{0};  /* R10 回调线程原子自增（__atomic），主循环原子读 */  /* R9 aux 坏帧拒绝（超值域/部分帧/解析失败，不刷新） */
    uint32_t aux_never_count{0};   /* R9 期望辅助超宽限从未到达的已发布帧数 */
    int      expect_road_geometry{1}; /* R9 期望声明：仓内 pipeline 均有生产者，合法缺席须显式 0 */
    int      expect_camera{-1};    /* R9 -1=自动（sensor 模式期望），0/1 显式声明 */
    pthread_mutex_t aux_mtx = PTHREAD_MUTEX_INITIALIZER; /* R9 aux 缓存快照防撕裂 */
    uint32_t bad_frame_count{0};
    uint32_t ts_clamp_count{0};
    uint32_t ts_missing_count{0};   /* ts=0 缺失单账（R4） */
    uint32_t dropped_nonfinite_total{0}; /* 阈值内非有限点丢失累计（R3） */
    uint32_t dropped_events{0};     /* 有丢失的帧数（R4 WARN 首发必报） */
    uint32_t stale_drop_count{0};
    uint64_t last_debug_wall_us{0}; /* R5 debug 周期发布 */
    uint32_t producer_fail_count{0};
    uint32_t passthrough_count{0};
    uint32_t frame_truncated_count{0}; /* R13 本帧解码截断数 */
    uint32_t truncated_total{0};       /* R13 累计截断目标数 */
    uint32_t truncated_events{0};      /* R13 有截断的帧数 */

    /* 阱物真值（来自 vehicle/state：oxN/oyN/ozN/ovN/ovyN/otN/olN/owN/ohN/ohdgN） */
    BevPreObs obs[128]{};
    double    obs_len[128]{};
    double    obs_wid[128]{};
    double    obs_h[128]{};
    double    obs_z[128]{};
    double    obs_heading[128]{};
    int     n_obs{0};

    /* 车道（来自 road/geometry） */
    int     lane_count{2};
    double  lane_width{3.5};
    int     road_oneway{0};   /* 1=单向路（车道组整体偏 -N·w/2） */
    volatile int has_road_geometry{0};
    uint64_t road_geometry_wall_us{0}; /* R7 monotonic 到达（静态辅助新鲜度） */

    /* 前处理配置 + 特征缓冲 */
    BevPreConfig precfg{};
    float*  feat{nullptr};          /* channels*h*w，init 时按 precfg 分配 */
    size_t  feat_elems{0};
    float*  out_buf{nullptr};       /* 模型前向输出缓冲，init 时分配 */
    static constexpr size_t kMaxOutFloats = 128 * 128 * 8;

    /* 解码目标（复用，避免每帧 realloc） */
    BevPostDet dets[BEV_POST_MAX_DET]{};
    int     n_dets{0};

    /* shadow 输出 ObstacleList（固定 4496B (wire) / 5144B (struct)） */
    ObstacleList out_list{};

    uint32_t frame_id{0};
    int     infer_count{0};
    int     reload_count{0};

    /* TaskBase 包装器 */
    struct bev_detection_Wrapper* task_wrapper{nullptr};
};

BevDetectionContext g;

/* R9 辅助输入（契约 §9）：判定+帧级标记单源
 * perception_aux_mark_eval，本节点只留落点、快照与日志。
 * aux 缓存（sensor/camera、road/geometry）回调写、主
 * 循环读，aux_mtx 快照防撕裂读（R8 可靠性 G2）。 */
static void aux_clear_if_poisoned(volatile int* has, uint64_t* wall_us,
                                  int snap_has, uint64_t snap_wall_us);
struct AuxRoadSnap { int has; uint64_t wall_us; int lane_count;
                     double lane_width; int oneway; };
static AuxRoadSnap aux_road_snapshot(void) {
    AuxRoadSnap s;
    pthread_mutex_lock(&g.aux_mtx);
    s.has = g.has_road_geometry; s.wall_us = g.road_geometry_wall_us;
    s.lane_count = g.lane_count; s.lane_width = g.lane_width;
    s.oneway = g.road_oneway;
    pthread_mutex_unlock(&g.aux_mtx);
    aux_clear_if_poisoned(&g.has_road_geometry,
                          &g.road_geometry_wall_us, s.has, s.wall_us);
    return s;
}
struct AuxCameraSnap { int has; uint64_t wall_us; float intensity; };
static AuxCameraSnap aux_camera_snapshot(void) {
    AuxCameraSnap s;
    pthread_mutex_lock(&g.aux_mtx);
    s.has = g.has_camera_frame; s.wall_us = g.camera_frame_wall_us;
    s.intensity = g.camera_frame.intensity;
    pthread_mutex_unlock(&g.aux_mtx);
    aux_clear_if_poisoned(&g.has_camera_frame,
                          &g.camera_frame_wall_us, s.has, s.wall_us);
    return s;
}
/* R9 aux 坏帧拒绝显形：计数+节流 WARN 点名 topic。 */
static void aux_reject(const char* name) {
    /* R10 计数同步：多路 aux 回调可并发拒绝、主循环读
     * debug，plain ++ 是数据竞争（丢计数/WARN 节流漂移，
     * TSan 必报）；原子自增取新值判节流。 */
    const uint32_t n =
        __atomic_add_fetch(&g.aux_reject_count, 1u, __ATOMIC_RELAXED);
    if (perception_warn_due(n))
        LOG_WARN("bev_detection",
                 "aux input %s rejected (invalid/out-of-domain, "
                 "rejects=%u) — not refreshing freshness",
                 name, n);
}
/* R10 未来戳毒化清除（契约 §9）：快照检出 arrival 超前
 * 超帽，锁内同代际（wall 仍等于快照值）清 has——回调
 * 已写入新帧则不清。只判 STALE 不清，时钟追上后旧值
 * 复活成 FRESH。快照本身仍返回 has=1，本帧按 STALE
 * 盖章计数，此后按 NEVER/期望处置。 */
static void aux_clear_if_poisoned(volatile int* has, uint64_t* wall_us,
                                  int snap_has, uint64_t snap_wall_us) {
    if (!perception_aux_future_poisoned(
            snap_has, snap_wall_us, clock_now_monotonic_wall_us()))
        return;
    pthread_mutex_lock(&g.aux_mtx);
    if (*has && *wall_us == snap_wall_us) {
        *has = 0;
        *wall_us = 0;
    }
    pthread_mutex_unlock(&g.aux_mtx);
}
/* R10 期望声明严格解析：cJSON 形态映射到契约单源判定，
 * 写错形态返回 0 由 init 失败点名（不静默回默认）。 */
static int parse_expect_param(cJSON* p, const char* key,
                              int allow_auto, int* out) {
    cJSON* j = cJSON_GetObjectItemCaseSensitive(p, key);
    if (!j) return perception_expect_parse(
        PERCEPTION_EXPECT_ABSENT, 0.0, allow_auto, out);
    if (cJSON_IsBool(j)) return perception_expect_parse(
        PERCEPTION_EXPECT_BOOL, cJSON_IsTrue(j) ? 1.0 : 0.0,
        allow_auto, out);
    if (cJSON_IsNumber(j)) return perception_expect_parse(
        PERCEPTION_EXPECT_NUMBER, j->valuedouble, allow_auto, out);
    return perception_expect_parse(
        PERCEPTION_EXPECT_OTHER, 0.0, allow_auto, out);
}
/* R11 params JSON 入口（契约 §11）：非空 params 必须是
 * 合法 JSON 对象（尾随垃圾拒绝）、键不重复、键名在已知
 * 键表内。旧口径解析失败/非对象/拼错键一律静默回默认
 * ——use_sensor_input 写错回真值直通是假源洗白面。
 * 返回 1 且 *out 为对象（缺席/空串 *out=NULL 保留默认），
 * 返回 0 由 init 失败点名。判定单源在契约头，此处只做
 * cJSON 映射（同 parse_expect_param 分工）。 */
static int parse_params_object(const char* params_json,
                               const char* const* known,
                               size_t n_known, cJSON** out) {
    *out = NULL;
    if (!params_json || params_json[0] == '\0') return 1;
    const char* end = NULL;
    cJSON* p = cJSON_ParseWithOpts(params_json, &end, 1);
    if (!p || !cJSON_IsObject(p)) {
        LOG_ERROR("bev_detection",
                  "params_json must be a JSON object: %.64s",
                  params_json);
        cJSON_Delete(p);
        return 0;
    }
    for (cJSON* c = p->child; c; c = c->next) {
        if (!c->string ||
            !perception_param_key_known(c->string, known, n_known)) {
            LOG_ERROR("bev_detection", "unknown params key: %s",
                      c->string ? c->string : "(null)");
            cJSON_Delete(p);
            return 0;
        }
        for (cJSON* d = c->next; d; d = d->next) {
            if (d->string && strcmp(c->string, d->string) == 0) {
                LOG_ERROR("bev_detection",
                          "duplicate params key: %s", c->string);
                cJSON_Delete(p);
                return 0;
            }
        }
    }
    *out = p;
    return 1;
}
/* R11 数值键：缺席保留默认，在场须 number 且量程内。 */
static int parse_number_param(cJSON* p, const char* key,
                              double lo, double hi, int lo_exclusive,
                              int integer, double* out) {
    cJSON* j = cJSON_GetObjectItemCaseSensitive(p, key);
    if (!j) return 1;
    if (!cJSON_IsNumber(j) ||
        !perception_param_number_ok(j->valuedouble, lo, hi,
                                    lo_exclusive, integer)) {
        LOG_ERROR("bev_detection", "params %s out of range/type", key);
        return 0;
    }
    *out = j->valuedouble;
    return 1;
}
/* R11 bool 键：只认 bool 或整数 0/1（同 expect 口径）。 */
static int parse_bool_param(cJSON* p, const char* key, int* out) {
    if (parse_expect_param(p, key, 0, out)) return 1;
    LOG_ERROR("bev_detection", "params %s must be bool or 0/1", key);
    return 0;
}
/* R11 model_path 后缀严格判定：strstr(".bin") 会把
 * "x.bin.txt"/"x.onnx.bin" 误派发到错误加载器。 */
static int path_has_suffix(const char* path, const char* suffix) {
    const size_t n = strlen(path), m = strlen(suffix);
    return n > m && strcmp(path + n - m, suffix) == 0;
}
/* R9 计数时点：发布成功后才计（序列化/发布失败不计数）。 */
static void aux_count_published(const PerceptionAuxFrameMark* mark) {
    if (mark->countable &&
        perception_warn_due(++g.aux_stale_count))
        LOG_WARN("bev_detection",
                 mark->future_poisoned
                     ? "aux input %s future timestamp poisoned "
                       "(skew=%llums aux_stale=%u) — cache cleared, "
                       "published frame stamped AUX_STALE, fell "
                       "back to default"
                     : "aux input %s stale (age=%llums aux_stale=%u) — "
                       "published frame stamped AUX_STALE, fell "
                       "back to default",
                 mark->name, (unsigned long long)mark->age_ms,
                 g.aux_stale_count);
    if (mark->never_countable &&
        perception_warn_due(++g.aux_never_count))
        LOG_WARN("bev_detection",
                 "expected aux input %s never arrived (%llums since "
                 "init, aux_never=%u) — published frame stamped "
                 "AUX_STALE, fell back to default (declare "
                 "expect_*=0 if absence is intended)",
                 mark->never_name,
                 (unsigned long long)mark->never_age_ms,
                 g.aux_never_count);
}

/* ── 订阅回调 ────────────────────────────────────────────────── */

static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* ⑪ R2 内容有效性门：x/y/hdg 缺失或非有限（如 {}）不置 has_ego、
     * 不刷新新鲜度；非 sensor 路径另要求 n_obs 有限在域内。 */
    {
        cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
        cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
        cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "hdg");
        cJSON* jn = cJSON_GetObjectItemCaseSensitive(root, "n_obs");
        int ego_ok = cJSON_IsNumber(jx) && isfinite(jx->valuedouble) &&
                     cJSON_IsNumber(jy) && isfinite(jy->valuedouble) &&
                     cJSON_IsNumber(jh) &&
                     perception_heading_ok(jh->valuedouble);
        /* R13 n_obs 在场须整数 0..128（sensor 模式缺席
         * 合法、在场超域/小数/极大值整帧无效——旧口径
         * sensor 路径不查、(int) 强转溢出后静默截断）；
         * obs heading 在场须在 heading 域，超域整帧无效
         * 不刷新（归一化 while 挂死/NaN heading 封死）。 */
        int nobs_ok;
        if (jn) {
            nobs_ok = cJSON_IsNumber(jn) &&
                      perception_param_number_ok(jn->valuedouble,
                                                 0.0, 128.0, 0, 1);
            if (nobs_ok) {
                for (int i = 0; i < (int)jn->valuedouble; i++) {
                    char key[16];
                    snprintf(key, sizeof(key), "ohdg%d", i);
                    cJSON* joh = cJSON_GetObjectItemCaseSensitive(root, key);
                    if (joh && (!cJSON_IsNumber(joh) ||
                                !perception_heading_ok(joh->valuedouble))) {
                        nobs_ok = 0;
                        break;
                    }
                }
            }
        } else {
            nobs_ok = g.use_sensor_input;
        }
        if (!ego_ok || !nobs_ok) {
            if (++g.bad_frame_count % 50 == 1)
                LOG_WARN("bev_detection",
                         "vehicle/state content invalid (ego_ok=%d nobs_ok=%d bad=%u) "
                         "— not refreshing freshness",
                         ego_ok, nobs_ok, g.bad_frame_count);
            cJSON_Delete(root);
            return;
        }
    }
    cJSON* j;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "x")) && cJSON_IsNumber(j))
        g.ego_x = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "y")) && cJSON_IsNumber(j))
        g.ego_y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "hdg")) && cJSON_IsNumber(j))
        g.ego_heading = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
        g.ego_z = j->valuedouble;
    else
        g.ego_z = 0.0;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "spd")) && cJSON_IsNumber(j))
        g.ego_speed = j->valuedouble;

    /* 阱物真值（字段名与 perception_node 完全一致） */
    cJSON* n_obs_j = cJSON_GetObjectItemCaseSensitive(root, "n_obs");
    int no = cJSON_IsNumber(n_obs_j) ? (int)n_obs_j->valuedouble : 0;
    /* R13 入口门已保证 0..128 整数，此处不再静默截断。 */
    int w = 0;  /* 有效槽位压实：缺 ox/oy 的槽位不以 (0,0) 冒充障碍物 */
    for (int i = 0; i < no; i++) {
        char key[16];
        snprintf(key, sizeof(key), "ox%d", i);
        cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "oy%d", i);
        cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ov%d", i);
        cJSON* jvx = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ovy%d", i);
        cJSON* jvy = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ot%d", i);
        cJSON* jt = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ol%d", i);
        cJSON* jl = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ow%d", i);
        cJSON* jw = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "oh%d", i);
        cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "oz%d", i);
        cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, key);
        snprintf(key, sizeof(key), "ohdg%d", i);
        cJSON* jhdg = cJSON_GetObjectItemCaseSensitive(root, key);
        if (cJSON_IsNumber(jx) && cJSON_IsNumber(jy) &&
            isfinite(jx->valuedouble) && isfinite(jy->valuedouble)) {
            g.obs[w].x  = jx->valuedouble;
            g.obs[w].y  = jy->valuedouble;
            g.obs[w].vx = cJSON_IsNumber(jvx) ? jvx->valuedouble : 0.0;
            g.obs[w].vy = cJSON_IsNumber(jvy) ? jvy->valuedouble : 0.0;
            g.obs[w].type = BEV_OBJ_VEHICLE;  /* 仅当无 ot 字段时兼容默认按车 */
            g.obs_len[w] = 4.6;
            g.obs_wid[w] = 2.0;
            g.obs_h[w]   = 1.5;
            g.obs_z[w]   = cJSON_IsNumber(jz) ? jz->valuedouble : 0.0;
            g.obs_heading[w] = cJSON_IsNumber(jhdg) ? jhdg->valuedouble : 0.0;
            if (cJSON_IsString(jt) && jt->valuestring) {
                const char* t = jt->valuestring;
                if (strcmp(t, "car") == 0 || strcmp(t, "vehicle") == 0 ||
                    strcmp(t, "suv") == 0 || strcmp(t, "truck") == 0 ||
                    strcmp(t, "bus") == 0 || strcmp(t, "van") == 0) {
                    g.obs[w].type = BEV_OBJ_VEHICLE;
                } else if (strcmp(t, "pedestrian") == 0) {
                    g.obs[w].type = BEV_OBJ_PEDESTRIAN;
                    g.obs_len[w] = 0.6;
                    g.obs_wid[w] = 0.6;
                } else if (strcmp(t, "cyclist") == 0 || strcmp(t, "bicycle") == 0) {
                    g.obs[w].type = BEV_OBJ_CYCLIST;
                    g.obs_len[w] = 1.8;
                    g.obs_wid[w] = 0.8;
                } else {
                    /* All unrecognized static / unknown obstacles map generically to static box, not vehicle */
                    g.obs[w].type = BEV_OBJ_CONSTRUCTION;
                    g.obs_len[w] = 0.8;
                    g.obs_wid[w] = 0.8;
                }
            }
            if (cJSON_IsNumber(jl) && jl->valuedouble >= 0.08) g.obs_len[w] = jl->valuedouble;
            if (cJSON_IsNumber(jw) && jw->valuedouble >= 0.08) g.obs_wid[w] = jw->valuedouble;
            if (cJSON_IsNumber(jh) && jh->valuedouble >= 0.08) g.obs_h[w]   = jh->valuedouble;
            w++;
        }
    }
    if (no > 0 && w == 0 && !g.use_sensor_input) {
        if (++g.bad_frame_count % 50 == 1)
            LOG_WARN("bev_detection",
                     "vehicle/state n_obs=%d but all slots invalid (bad=%u) "
                     "— not refreshing freshness", no, g.bad_frame_count);
        cJSON_Delete(root);
        return;
    }
    g.n_obs = w;
    g.has_ego = 1;
    g.last_ego_us = clock_now_us();
    g.last_ego_wall_us = clock_now_monotonic_wall_us();
    cJSON_Delete(root);
}

static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) { aux_reject("road/geometry"); return; }  /* R10 空帧同计拒绝 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { aux_reject("road/geometry"); return; }
    /* ⑪ R2+R8 内容有效性：lane_count 须整数/lane_width 在域
     * （单源 perception_road_geometry_ok）、oneway 在场须
     * bool 或数值 0/1，否则整帧无效不置 has_、不刷新；
     * oneway 缺失回默认 0，不保留旧值被新帧续命。 */
    cJSON* jc = cJSON_GetObjectItemCaseSensitive(root, "lane_count");
    cJSON* jw = cJSON_GetObjectItemCaseSensitive(root, "lane_width");
    cJSON* jo = cJSON_GetObjectItemCaseSensitive(root, "oneway");
    int oneway = 0, oneway_ok = 1;
    if (jo) {
        if (cJSON_IsTrue(jo)) oneway = 1;
        else if (cJSON_IsFalse(jo)) oneway = 0;
        else if (cJSON_IsNumber(jo) &&
                 (jo->valuedouble == 0.0 || jo->valuedouble == 1.0))
            oneway = (int)jo->valuedouble;
        else oneway_ok = 0;
    }
    if (!cJSON_IsNumber(jc) || !cJSON_IsNumber(jw) || !oneway_ok ||
        !perception_road_geometry_ok(jc->valuedouble, jw->valuedouble)) {
        aux_reject("road/geometry");  /* R9 拒绝显形 */
        cJSON_Delete(root);
        return;
    }
    pthread_mutex_lock(&g.aux_mtx);
    g.lane_count = (int)jc->valuedouble;
    g.lane_width = jw->valuedouble;
    g.road_oneway = oneway;
    g.road_geometry_wall_us = clock_now_monotonic_wall_us();
    g.has_road_geometry = 1;  /* 先写戳后置 has，防主循环读到 wall=0 */
    pthread_mutex_unlock(&g.aux_mtx);
    cJSON_Delete(root);
}

static void on_model_ota_active(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "reload");
        if (cJSON_IsBool(j) && cJSON_IsTrue(j))
            g.reload_flag = 1;
        cJSON_Delete(root);
    }
}

static void on_lidar_points(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return;
    pthread_mutex_lock(&g.sensor_mutex);
    if (LidarPointCloud_deserialize(&g.cloud, data, msg->data_size) == 0) {
        g.cloud_seq++;
        g.cloud_arrival_us = clock_now_us();
        g.cloud_arrival_wall_us = clock_now_monotonic_wall_us();
        g.cloud_timestamp_us = g.cloud.timestamp_us;
    }
    pthread_mutex_unlock(&g.sensor_mutex);
}

static void on_sensor_camera(const Message* msg, void* user_data) {
    (void)user_data;
    /* R10 空帧同计拒绝：持续空帧与合法无 camera 不再同形
     * （原直接 return，reject 账为零靠 NEVER 兜底显形）。 */
    if (!msg || msg->data_size == 0) {
        aux_reject("sensor/camera");
        return;
    }
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) { aux_reject("sensor/camera"); return; }
    LidarFrame tmp;
    /* R8 内容有效性：camera intensity 须在生产者域 [0,0.5]
     * （单源 perception_camera_intensity_ok），有限大值不
     * 刷新——旧口径只验有限，visibility=intensity/0.5 可
     * 毒化 BEV 特征面（两席探针实锤）。R9 拒绝计数显形：
     * 持续超域帧不再与合法无 camera 编排同形。 */
    if (LidarFrame_deserialize(&tmp, data, msg->data_size) != 0 ||
        !perception_camera_intensity_ok(tmp.intensity)) {
        aux_reject("sensor/camera");
        return;
    }
    pthread_mutex_lock(&g.aux_mtx);
    g.camera_frame = tmp;
    g.camera_frame_wall_us = clock_now_monotonic_wall_us();
    g.has_camera_frame = 1;
    pthread_mutex_unlock(&g.aux_mtx);
}

/* ── 解码：模型输出 → BevPostDet[] ───────────────────────────── */

/*
 * 真头 BEV 网络（如 CenterPoint / PointPillars / TransFusion）的输出语义是
 * 模型相关的（heatmap + densify/regression 头各不相同），无法在本仓库无模型
 * 前提下硬编码。这里提供两层解码，接口都是「填 g.dets / g.n_dets」：
 *
 *   decode_heatmap()  模型已加载：把 model 首个输出当作 [1,1,H,W] 占据热图，
 *                    扫描峰值 → 每个峰值用最近爪物真值补速度/类型/尺寸（模型
 *                    只给定位，属性由真值挂靠，作为可运行占位；换真模型后
 *                    重写此处即可，下游 ObstacleList 契约不变）。
 *   decode_passthrough() 无模型：真值直通（"完美检测"基线），同时验证了
 *                    bev_pre→bev_post 全链路在无 ORT 情况下也自洽。
 */
static int decode_passthrough(void) {
    g.frame_truncated_count = 0;
    const double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
    int n = 0;
    for (int i = 0; i < g.n_obs; i++) {
        const BevPreObs* o = &g.obs[i];
        double dx = o->x - g.ego_x, dy = o->y - g.ego_y;
        /* 车体系：x 前 / y 左（世界→车体旋转，与 bev_pre 一致） */
        double xb =  dx * ch + dy * sh;
        double yb = -dx * sh + dy * ch;
        /* 剪掉图外的（BEV 只在覆盖范围内"看得见"） */
        if (fabs(xb) > g.precfg.range_x || fabs(yb) > g.precfg.range_y_half) continue;
        BevPostDet* d = &g.dets[n];
        d->x = (float)xb;
        d->y = (float)yb;
        d->vx = (float)(o->vx * ch + o->vy * sh);
        d->vy = (float)(-o->vx * sh + o->vy * ch);
        d->width  = (g.obs_wid[i] >= 0.08) ? (float)g.obs_wid[i] : ((o->type == BEV_OBJ_VEHICLE) ? 2.0f : 0.8f);
        d->length = (g.obs_len[i] >= 0.08) ? (float)g.obs_len[i] : ((o->type == BEV_OBJ_VEHICLE) ? 4.6f : 1.8f);
        d->type = o->type;
        d->confidence = 0.99f;
        d->world_y = (float)(g.ego_y + xb * sh + yb * ch);
        d->z = (float)(g.obs_z[i] - g.ego_z);
        d->height = (float)g.obs_h[i];
        {
            double dh = 0.0;
            if (!perception_heading_normalize(
                    g.obs_heading[i] - g.ego_heading, &dh)) {
                g.n_dets = 0;
                return 0;
            }
            d->heading = (float)dh;
        }
        n++;
    }
    g.n_dets = n;
    return 1;
}

/* 模型输出热图峰值解码。out_seq[0] 视为 [1,1,H,W] 占据热图（H/W 与 precfg 对齐）。
 * R11 返回 1 成功（含确证空）、0 失败（形状/有限性门），
 * 调用方按 producer_fail 处置，不发空帧假清。 */
static int decode_heatmap(const BevOnnxBackend* b, float** out_seq) {
    /* R10 纵深：热图形状与 precfg 不对账不解码（节点 load/
     * OTA 已过契约门，此处防手工拼 backend 直调越界读）。 */
    if (!out_seq || !out_seq[0] ||
        !bev_onnx_bev_contract_ok(b, g.precfg.channels, g.precfg.h,
                                  g.precfg.w, NULL)) {
        g.n_dets = 0;
        return 0;
    }
    const int H = g.precfg.h, W = g.precfg.w;
    const float* hm = out_seq[0];   /* 展平 NCHW，取 [0,0,:,:] → 索引 (r*W+c) */
    /* R11 输出有限性门：热图任一 NaN/Inf 整帧失败。旧口径
     * NaN 峰值不穿透但全 NaN 热图发确证空帧（假清），
     * Inf 峰值钳成置信度 1.0 假目标。 */
    if (!perception_floats_finite(hm, (size_t)H * (size_t)W)) {
        g.n_dets = 0;
        return 0;
    }
    /* R13 热图毛值整段扫描：v=1e30 峰值旧口径钳成置信
     * 度 1.0 假目标、非峰极大压制真峰假清、极负整图
     * 假清，整帧失败与原生 decode 同口径。 */
    if (!perception_heatmap_raw_scan(hm, (size_t)H * (size_t)W)) {
        g.n_dets = 0;
        return 0;
    }
    g.frame_truncated_count = 0;
    const double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
    const double res_x = (2.0 * g.precfg.range_x) / W;
    const double res_y = (2.0 * g.precfg.range_y_half) / H;

    int n = 0;
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            float v = hm[r * W + c];
            /* 局部极大 + 阈值：高于 4-邻域且 >0.5 */
            if (!(v >= 0.5f)) continue;  /* NaN 峰值不得穿透（NaN 比较全假） */
            if (r > 0 && hm[(r - 1) * W + c] > v) continue;
            if (r < H - 1 && hm[(r + 1) * W + c] > v) continue;
            if (c > 0 && hm[r * W + c - 1] > v) continue;
            if (c < W - 1 && hm[r * W + c + 1] > v) continue;
            /* 热图 cell 中心 → 车体系 */
            double xb = -g.precfg.range_x + ((double)c + 0.5) * res_x;
            double yb =  g.precfg.range_y_half - ((double)r + 0.5) * res_y;

            /* R13 截断显形：超容量峰值计数不静默丢弃。 */
            if (n >= BEV_POST_MAX_DET) {
                g.frame_truncated_count++;
                continue;
            }
            BevPostDet* d = &g.dets[n];
            d->x = (float)xb;
            d->y = (float)yb;
            /* 属性（速度/类型/尺寸）挂靠最近爪物真值 —— 占位，真模型自带回归头后去掉 */
            int bi = -1; double bd = 1e9;
            for (int i = 0; i < g.n_obs; i++) {
                double dx = g.obs[i].x - g.ego_x, dy = g.obs[i].y - g.ego_y;
                double obx = dx * ch + dy * sh, oby = -dx * sh + dy * ch;
                double dd = (obx - xb) * (obx - xb) + (oby - yb) * (oby - yb);
                if (dd < bd) { bd = dd; bi = i; }
            }
            if (bi >= 0 && bd < 4.0 * res_x * res_y) {
                const BevPreObs* o = &g.obs[bi];
                d->vx = (float)(o->vx * ch + o->vy * sh);
                d->vy = (float)(-o->vx * sh + o->vy * ch);
                d->type = o->type;
                d->width  = (g.obs_wid[bi] >= 0.08) ? (float)g.obs_wid[bi] : ((o->type == BEV_OBJ_VEHICLE) ? 2.0f : 0.8f);
                d->length = (g.obs_len[bi] >= 0.08) ? (float)g.obs_len[bi] : ((o->type == BEV_OBJ_VEHICLE) ? 4.6f : 1.8f);
                d->z = (float)(g.obs_z[bi] - g.ego_z);
                d->height = (float)g.obs_h[bi];
                {
                    double dh = 0.0;
                    if (!perception_heading_normalize(
                            g.obs_heading[bi] - g.ego_heading, &dh)) {
                        g.n_dets = 0;
                        return 0;
                    }
                    d->heading = (float)dh;
                }
            } else {
                d->vx = 0.f; d->vy = 0.f; d->type = BEV_OBJ_VEHICLE;
                d->width = 2.0f; d->length = 4.6f;
                d->z = 0.0f; d->height = 1.5f; d->heading = 0.0f;
            }
            d->confidence = v > 1.0f ? 1.0f : v;  /* 置信度钳制 [0,1] */
            d->world_y = (float)(g.ego_y + xb * sh + yb * ch);
            n++;
        }
    }
    g.n_dets = n;
    return 1;
}

/* ⑪ R5 debug 周期独立发布：主循环驱动、与成功发帧解耦，停发期
 * 计数照样可见；R6 publishing=主模态发帧在 health 窗内，
 * degraded_publishing=降级帧在 health 窗内；R7 改双时间戳
 * （原单戳+最后一帧类型布尔，模型/直通交替时先到那类标志
 * 被后到帧清掉，与契约 §7 差一格），主模态=sensor 模型帧，
 * 降级=直通/真值输入模型帧（假源）。 */
static void publish_debug_if_due(Transport* transport) {
    if (!transport) return;
    uint64_t now_wall_us = clock_now_monotonic_wall_us();
    if (!perception_debug_due(g.last_debug_wall_us, now_wall_us)) return;
    g.last_debug_wall_us = now_wall_us;
    char dbg[512];
    int dn = perception_format_debug_json_ex(
        dbg, sizeof(dbg), "bev_detection", g.frame_id, now_wall_us,
        perception_input_fresh(g.last_publish_wall_us, now_wall_us,
                               PERCEPTION_HEALTH_MAX_AGE_US),
        perception_input_fresh(g.last_degraded_publish_wall_us, now_wall_us,
                               PERCEPTION_HEALTH_MAX_AGE_US),
        g.dropped_nonfinite_total, g.dropped_events, g.ts_clamp_count,
        g.ts_missing_count, g.bad_frame_count, g.stale_drop_count,
        g.aux_stale_count,
        __atomic_load_n(&g.aux_reject_count, __ATOMIC_RELAXED),
        g.aux_never_count, g.truncated_total, g.truncated_events);
    if (dn > 0)
        transport_publish(transport, "perception/debug",
                          (const uint8_t*)dbg, (uint32_t)dn + 1u);
}

/* ── 协程任务 ────────────────────────────────────────────────── */

class BevDetectionTask : public CoroutineTask {
public:
    BevDetectionTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport, double frequency_hz) {
        transport_ = transport;
        /* R12 频率下界纵深：<1Hz period 超 health 窗且
         * 极小值强转溢出，域外回默认 10Hz（params 入口
         * 已拒绝，此处防直调）。 */
        period_us_ = (long)(1e6 / (perception_frequency_ok(frequency_hz)
                                       ? frequency_hz : 10.0));
    }

protected:
    Task run() override {
        fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */

        while (!should_stop()) {
            co_await sleep_us(period_us_);
            if (should_stop()) break;
            publish_debug_if_due(transport_);  /* R5 停发期计数可见 */

            /* OTA 热重载：model_ota_node 发来 reload 信号时原子替换模型 */
            if (g.reload_flag) {
                g.reload_flag = 0;
                pthread_mutex_lock(&g.model_mutex);
                if (path_has_suffix(g.model_path, ".bin")) {
                    BevCnnModel nb{};
                    const char* reason = NULL;
                    /* R10 模型契约：新模型先过契约（形状与
                     * precfg 对账/权重有限）才替换，不合规
                     * 保留旧模型，不带病上岗发空帧假清。 */
                    if (bev_cnn_load(&nb, g.model_path) == 0 &&
                        bev_cnn_model_contract_ok(&nb, &g.precfg,
                                                  &reason)) {
                        bev_cnn_free(&g.cnn_model);
                        g.cnn_model = nb;
                        g.reload_count++;
                        LOG_INFO("bev_detection", "OTA hot-reload #%d BIN from %s",
                                 g.reload_count, g.model_path);
                    } else {
                        LOG_WARN("bev_detection",
                                 "OTA BIN hot-reload rejected (%s): %s "
                                 "— keeping previous model",
                                 reason ? reason : "load failed",
                                 g.model_path);
                        bev_cnn_free(&nb);
                    }
                } else if (path_has_suffix(g.model_path, ".onnx")) {
                    BevOnnxBackend nb{};
                    const char* reason = NULL;
                    if (bev_onnx_backend_load(&nb, g.model_path) == 0 &&
                        bev_onnx_bev_contract_ok(
                            &nb, g.precfg.channels, g.precfg.h,
                            g.precfg.w, &reason)) {
                        bev_onnx_backend_free(&g.onnx);
                        g.onnx = nb;
                        g.reload_count++;
                        LOG_INFO("bev_detection", "OTA hot-reload #%d ONNX from %s",
                                 g.reload_count, g.model_path);
                    } else {
                        LOG_WARN("bev_detection",
                                 "OTA ONNX hot-reload rejected (%s): %s "
                                 "— keeping previous model",
                                 reason ? reason : "load failed",
                                 g.model_path);
                        bev_onnx_backend_free(&nb);
                    }
                }
                pthread_mutex_unlock(&g.model_mutex);
            }

            /* ⑪ 新鲜度门：ego（vehicle/state）断流停发，不拿旧 ego/旧真值
             * 复读；sensor 模式另要求点云有新帧且到达新鲜（见下）。 */
            const uint64_t now_wall_us = clock_now_monotonic_wall_us();
            if (!perception_input_fresh(g.last_ego_wall_us, now_wall_us,
                                        PERCEPTION_INPUT_MAX_AGE_US)) {
                if (++g.stale_drop_count % 50 == 1) {
                    LOG_WARN("bev_detection",
                             "vehicle/state stale/never arrived (drops=%u) — not publishing",
                             g.stale_drop_count);
                }
                continue;
            }
            uint64_t input_ts_us = g.last_ego_us;  /* GT 路径出口时间戳 */
            /* R6 整帧盖章事实（sensor 分支填充，盖章在后处理）。 */
            uint32_t frame_dropped_nonfinite = 0;
            int frame_ts_kind = PERCEPTION_TS_OK;
            PerceptionAuxFrameMark frame_aux{};  /* R9 标记单源 */

            /* ── 1) 前处理：传感器/真值 → NCHW 特征图 ── */
            if (g.use_sensor_input) {
                int n_pts = 0;
                uint32_t cloud_seq_snap;
                uint64_t cloud_arrival_snap, cloud_arrival_wall_snap, cloud_ts_snap;
                pthread_mutex_lock(&g.sensor_mutex);
                n_pts = (int)g.cloud.count;
                cloud_seq_snap = g.cloud_seq;
                cloud_arrival_snap = g.cloud_arrival_us;
                cloud_arrival_wall_snap = g.cloud_arrival_wall_us;
                cloud_ts_snap = g.cloud_timestamp_us;
                if (n_pts >= 0 && n_pts <= 2048) {
                    for (int i = 0; i < n_pts; ++i) {
                        g.sensor_pts[i].x = g.cloud.points[i].x;
                        g.sensor_pts[i].y = g.cloud.points[i].y;
                        g.sensor_pts[i].z = g.cloud.points[i].z;
                        g.sensor_pts[i].intensity = g.cloud.points[i].intensity;
                    }
                }
                pthread_mutex_unlock(&g.sensor_mutex);
                /* ⑪：无新点云不拿旧云重算复读；count 超契约是坏帧不静默截断。 */
                if (cloud_seq_snap == g.last_cloud_seq ||
                    !perception_input_fresh(cloud_arrival_wall_snap, now_wall_us,
                                            PERCEPTION_INPUT_MAX_AGE_US)) {
                    if (++g.stale_drop_count % 50 == 1) {
                        LOG_WARN("bev_detection",
                                 "sensor: no fresh lidar_points (drops=%u) — not publishing",
                                 g.stale_drop_count);
                    }
                    continue;
                }
                g.last_cloud_seq = cloud_seq_snap;
                /* ⑪ R3 BEV sensor 部分坏帧门 + R4 valid 量程口径：
                 * valid = 有限且在光栅化网格内（bev_pre 同源统计），
                 * 与 perception 的"有限且量程内"同口径。量程外有限点
                 * 不再凑 valid——51 量程外 + 49 NaN 判坏帧停发，不发
                 * 空 bev/空 obstacles 刷 health。 */
                uint32_t valid_pts = 0, dropped_nonfinite = 0;
                if (n_pts >= 0 && n_pts <= 2048) {
                    bev_pre_sensor_cloud_stats(&g.precfg, g.sensor_pts,
                                               n_pts, &valid_pts,
                                               &dropped_nonfinite, nullptr);
                }
                const int frame_valid = perception_cloud_frame_valid(
                    n_pts > 0 ? (uint32_t)n_pts : 0u, valid_pts,
                    dropped_nonfinite,
                    (n_pts < 0 || n_pts > 2048) ? 1 : 0);
                if (perception_decide_exit(1, frame_valid, 1) !=
                    PERCEPTION_PUBLISH) {
                    if (++g.bad_frame_count % 50 == 1) {
                        LOG_WARN("bev_detection",
                                 "sensor: bad lidar_points frame (count=%d "
                                 "valid=%u nonfinite=%u bad=%u) — not publishing",
                                 n_pts, valid_pts, dropped_nonfinite,
                                 g.bad_frame_count);
                    }
                    continue;
                }
                {
                    int ts_kind = PERCEPTION_TS_OK;
                    frame_dropped_nonfinite = dropped_nonfinite;
                    input_ts_us = perception_resolve_input_timestamp_ex(
                        cloud_ts_snap, cloud_arrival_snap,
                        PERCEPTION_INPUT_MAX_AGE_US, &ts_kind);
                    if (input_ts_us == 0) {
                        if (++g.stale_drop_count % 50 == 1)
                            LOG_WARN("bev_detection",
                                     "sensor: cloud sample stale (drops=%u)"
                                     " — dropping, not restamping",
                                     g.stale_drop_count);
                        continue;
                    }
                    frame_ts_kind = ts_kind;
                    if (ts_kind != PERCEPTION_TS_OK) {
                        g.ts_clamp_count++;
                        if (ts_kind == PERCEPTION_TS_MISSING &&
                            perception_warn_due(++g.ts_missing_count))
                            LOG_WARN("bev_detection",
                                     "sensor: cloud timestamp missing "
                                     "(ts=0, count=%u) — staleness gate "
                                     "blind, falling back to arrival",
                                     g.ts_missing_count);
                    }
                }
                /* R5 dropped 计数时点：过采样校验、确将发布后才记，
                 * 与 perception 同口径（旧时点帧可能被 stale 门拒）。 */
                if (dropped_nonfinite > 0) {
                    g.dropped_nonfinite_total += dropped_nonfinite;
                    if (perception_warn_due(++g.dropped_events))
                        LOG_WARN("bev_detection",
                                 "sensor: dropped %u nonfinite point(s) this frame"
                                 " (total=%u) — publishing degraded frame",
                                 dropped_nonfinite, g.dropped_nonfinite_total);
                }

                BevSensorInput sin{};
                sin.points = g.sensor_pts;
                sin.n_points = n_pts;
                /* R7+R8 辅助新鲜度：camera 标量曾到达但陈旧
                 * 不得冒充当前量测，回退默认且本帧置 AUX_STALE
                 * 位（契约 §9）；从未到达回退 1.0 是合法编排
                 * 形态不置位。intensity 已在回调过值域，
                 * visibility ∈[0,1]。 */
                const AuxCameraSnap camera = aux_camera_snapshot();
                sin.camera_visibility =
                    perception_aux_mark_eval(
                        &frame_aux, camera.has, camera.wall_us,
                        clock_now_monotonic_wall_us(),
                        PERCEPTION_INPUT_MAX_AGE_US, "sensor/camera",
                        0,
                        g.expect_camera >= 0 ? g.expect_camera
                                             : g.use_sensor_input,
                        g.started_wall_us,
                        PERCEPTION_AUX_EXPECT_GRACE_US)
                        ? (camera.intensity / 0.5f) : 1.0f;
                sin.ego_speed = (float)g.ego_speed;

                bev_pre_rasterize_sensors(&g.precfg, &sin, g.feat);
            } else {
                size_t n_f = bev_pre_rasterize(&g.precfg, g.ego_x, g.ego_y, g.ego_heading,
                                               g.obs, g.n_obs, g.feat);
                if (n_f != g.feat_elems) {
                    LOG_ERROR("bev_detection", "rasterize elems mismatch (%zu != %zu)", n_f, g.feat_elems);
                    continue;
                }
            }

            /* ── 2) 模型前向（若加载）→ 解码；否则真值直通 ── */
            if (g.enable_shadow) {
                pthread_mutex_lock(&g.model_mutex);
                int has_cnn = g.cnn_model.loaded;
                int has_onnx = g.onnx.loaded;  /* R10 load/OTA 已过单入单出契约门 */
                int producer_ok = 1;
                int passthrough = 0;
                if (has_cnn) {
                    /* R11 容量随调用传入 + 输出有限性门在
                     * forward/decode 内：任一失败 producer_ok=0
                     * 停发，不发空帧假清。 */
                    const size_t out_elems =
                        (size_t)10 * (size_t)g.precfg.h *
                        (size_t)g.precfg.w;
                    if (bev_cnn_forward(&g.cnn_model, g.feat,
                                        g.feat_elems, g.out_buf,
                                        out_elems) == 0) {
                        g.n_dets = bev_cnn_decode(
                            &g.cnn_model, g.out_buf, out_elems,
                            &g.precfg, g.ego_heading, g.ego_y,
                            g.dets, BEV_POST_MAX_DET,
                            &g.frame_truncated_count);
                        if (g.n_dets < 0) {
                            g.n_dets = 0;
                            producer_ok = 0;
                        }
                    } else {
                        producer_ok = 0;  /* 前向失败：停发，不发空帧假清 */
                    }
                } else if (has_onnx) {
                    float* in_bufs[BEV_ONNX_MAX_IN]  = { g.feat };
                    const size_t in_caps[BEV_ONNX_MAX_IN] =
                        { g.feat_elems };
                    const int64_t in_shape[4] = { 1, g.precfg.channels, g.precfg.h, g.precfg.w };
                    const int64_t* in_shp[BEV_ONNX_MAX_IN] = { in_shape };
                    int in_rk[BEV_ONNX_MAX_IN] = { 4 };

                    /* R10 契约单输出：只给 out_seq[0]=out_buf
                     * （原 8 路全别名同一缓冲，多输出互相
                     * 覆盖、decode 读到的不是首个热图）。
                     * R11 容量=单批热图：动态批实际批 >1
                     * 在 forward 容量门整帧拒绝。 */
                    float* out_seq[BEV_ONNX_MAX_OUT] = { g.out_buf };
                    const size_t out_caps[BEV_ONNX_MAX_OUT] =
                        { (size_t)g.precfg.h * (size_t)g.precfg.w };

                    int n_out = bev_onnx_backend_forward(
                        &g.onnx, in_bufs, in_caps, in_shp, in_rk,
                        out_seq, out_caps);
                    if (n_out >= 1 && decode_heatmap(&g.onnx, out_seq)) {
                        /* 热图有限性门在 decode_heatmap 内 */
                    } else if (!g.use_sensor_input) {
                        /* 非 sensor 前向失败 → 直通基线（打标）；
                         * 直通自身失败（heading 域）停发。 */
                        if (decode_passthrough())
                            passthrough = 1;
                        else
                            producer_ok = 0;
                    } else {
                        producer_ok = 0;  /* sensor 前向失败：停发 */
                    }
                } else if (!g.use_sensor_input) {
                    /* 无模型直通基线（打标，非检测结果） */
                    if (decode_passthrough())
                        passthrough = 1;
                    else
                        producer_ok = 0;
                } else {
                    producer_ok = 0;  /* sensor 无模型：停发，不发空帧/不直通 */
                }
                pthread_mutex_unlock(&g.model_mutex);

                /* frame_valid 已在 sensor 入口过门（R3）；GT 直通无点云坏帧面 */
                if (perception_decide_exit(1, 1, producer_ok) != PERCEPTION_PUBLISH) {
                    if (++g.producer_fail_count % 50 == 1) {
                        LOG_WARN("bev_detection",
                                 "producer failed/no model (sensor=%d fails=%u) — not publishing",
                                 g.use_sensor_input, g.producer_fail_count);
                    }
                    continue;
                }
                if (passthrough && ++g.passthrough_count % 100 == 1) {
                    LOG_WARN("bev_detection",
                             "passthrough baseline (truth direct, ids tagged 0x%08x, count=%u)",
                             PERCEPTION_ID_NS_BEV_PASSTHROUGH, g.passthrough_count);
                }

                /* ── 3) 后处理：解码目标 → ObstacleList（复用 g.out_list 省栈）── */
                memset(&g.out_list, 0, sizeof(g.out_list));
                /* R7+R8 road/geometry 静态辅助新鲜度：陈旧回退
                 * 默认车道参数、本帧置 AUX_STALE 位，不拿旧
                 * 几何算 lane_id。 */
                const AuxRoadSnap road = aux_road_snapshot();
                const int road_fresh = perception_aux_mark_eval(
                    &frame_aux, road.has, road.wall_us,
                    clock_now_monotonic_wall_us(),
                    PERCEPTION_AUX_STATIC_MAX_AGE_US, "road/geometry",
                    0, g.expect_road_geometry, g.started_wall_us,
                    PERCEPTION_AUX_STATIC_EXPECT_GRACE_US);
                /* R12 det 值域门在 bev_post 内：拒绝即
                 * producer_fail 停发，不发空帧假清（旧口径
                 * 返回值被忽略、超域 det 直发）。 */
                uint32_t post_truncated = 0;
                if (bev_post_to_obstacle_list_ex(
                        &g.out_list, g.dets, g.n_dets, g.frame_id,
                        road_fresh ? road.lane_count : 2,
                        road_fresh ? road.lane_width : 3.5,
                        road_fresh ? road.oneway : 0,
                        &post_truncated) < 0) {
                    if (++g.producer_fail_count % 50 == 1)
                        LOG_WARN("bev_detection",
                                 "det domain rejected — not publishing");
                    continue;
                }
                /* ⑪ 时基统一 clock_now_us + 输入采样时刻；假源 id 打标。 */
                g.out_list.timestamp_us = input_ts_us;
                /* R6 整帧盖章 + R7 真值洗白封死：非 sensor 路径
                 * 模型吃的是真值栅格，输出不是真实检测——source
                 * 保留 BEV_MODEL 表示生产者，但 FAKE_SOURCE 位
                 * 必须置（契约 §8 假位权威）、id 打 GT 命名空间、
                 * 只记 degraded_publishing、health 降级。直通同
                 * 为假源（source=BEV_PASSTHROUGH）。sensor 模型
                 * 帧才是完好主模态。 */
                const int fake_input = passthrough || !g.use_sensor_input;
                g.out_list.source = (uint8_t)(passthrough
                    ? PERCEPTION_SOURCE_BEV_PASSTHROUGH
                    : PERCEPTION_SOURCE_BEV_MODEL);
                const uint32_t frame_truncated =
                    g.frame_truncated_count + post_truncated;
                if (frame_truncated > 0) {
                    g.truncated_total += frame_truncated;
                    if (perception_warn_due(++g.truncated_events))
                        LOG_WARN("bev_detection",
                                 "truncated %u det(s) over capacity "
                                 "(total=%u) — publishing partial frame",
                                 frame_truncated, g.truncated_total);
                }
                g.out_list.degraded = (uint8_t)perception_degraded_bits_ex(
                    frame_dropped_nonfinite, fake_input, 0, frame_ts_kind,
                    frame_aux.stamp, frame_truncated > 0);
                g.out_list.dropped_nonfinite = frame_dropped_nonfinite;
                if (fake_input) {
                    const uint32_t ns = passthrough
                        ? PERCEPTION_ID_NS_BEV_PASSTHROUGH
                        : PERCEPTION_ID_NS_GROUND_TRUTH;
                    for (uint32_t i = 0; i < g.out_list.count; i++)
                        g.out_list.obstacles[i].id |= ns;
                }

                /* 影子发布（独立 topic，不覆盖 perception/obstacles） */
                static thread_local uint8_t tx_buf[sizeof(ObstacleList)];
                size_t len = sizeof(tx_buf);
                if (ObstacleList_serialize(&g.out_list, tx_buf, &len) == 0 &&
                    len > 0 &&
                    transport_publish(transport_, "bev/obstacles", tx_buf,
                                      (uint32_t)len) == 0)
                    aux_count_published(&frame_aux);  /* R9 发布成功才计数 */
                /* R7 双戳：假源帧只记降级戳，不冒充主模态
                 * publishing/health（同 perception 雷达口径）。 */
                if (fake_input)
                    g.last_degraded_publish_wall_us =
                        clock_now_monotonic_wall_us();
                else
                    g.last_publish_wall_us = clock_now_monotonic_wall_us();
                g.last_publish_fake = fake_input;
            }

#if 0  /* 调试用：每 25 帧打一条链路摘要 */
            if (g.infer_count % 25 == 1) {
                LOG_INFO("bev_detection",
                         "#%d model=%s n_obs=%d n_dets=%d ego=(%.1f,%.1f) h=%.2f feat=%zu",
                         g.infer_count, loaded ? "onnx" : "passthrough",
                         g.n_obs, g.n_dets, g.ego_x, g.ego_y, g.ego_heading, n_f);
            }
#endif

            g.frame_id++;
            g.infer_count++;
        }

        statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
        statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    }

private:
    Transport* transport_;
    long       period_us_;
};

/* ── TaskBase 包装器（宏生成） ───────────────────────────────── */
EXPORT_COROUTINE_TASK(BevDetectionTask, bev_detection)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = {
    "vehicle/state",
    "road/geometry",
    "model_ota/active",       /* OTA 热重载信号 */
    "sensor/lidar_points",
    "sensor/camera",
    nullptr
};
static const char* s_outputs[] = {
    "bev/obstacles",          /* shadow（不覆盖 perception/obstacles） */
    nullptr
};

extern NodePlugin s_plugin;

static int bev_detection_init(MessageBus* bus, Transport* transport,
                              DiscoveryManager* discovery, Scheduler* scheduler,
                              const char* params_json) {
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;

    g.reload_flag = 0;
    g.ego_x = g.ego_y = g.ego_heading = g.ego_speed = 0.0;
    g.has_ego = 0;
    g.has_camera_frame = 0;
    g.camera_frame_wall_us = 0;
    g.cloud_seq = 0;
    g.last_cloud_seq = 0;
    g.cloud_arrival_us = 0;
    g.cloud_arrival_wall_us = 0;
    g.cloud_timestamp_us = 0;
    g.last_ego_us = 0;
    g.last_ego_wall_us = 0;
    g.last_publish_wall_us = 0;
    g.last_degraded_publish_wall_us = 0;
    g.last_publish_fake = 0;
    g.aux_stale_count = 0;
    __atomic_store_n(&g.aux_reject_count, 0u, __ATOMIC_RELAXED);
    g.aux_never_count = 0;
    g.expect_road_geometry = 1;  /* R9 默认期望，params 可声明合法缺席 */
    g.expect_camera = -1;        /* R9 自动：sensor 模式期望 */
    g.bad_frame_count = 0;
    g.ts_clamp_count = 0;
    g.ts_missing_count = 0;
    g.dropped_nonfinite_total = 0;
    g.dropped_events = 0;
    g.stale_drop_count = 0;
    g.last_debug_wall_us = 0;
    g.producer_fail_count = 0;
    g.passthrough_count = 0;
    g.frame_truncated_count = 0;
    g.truncated_total = 0;
    g.truncated_events = 0;
    g.started_wall_us = clock_now_monotonic_wall_us();
    g.use_sensor_input = 0;
    g.n_obs = 0;
    g.lane_count = 2;
    g.lane_width = 3.5;
    g.road_oneway = 0;
    g.has_road_geometry = 0;
    g.road_geometry_wall_us = 0;
    g.frame_id = 0;
    g.infer_count = 0;
    g.reload_count = 0;
    g.n_dets = 0;
    g.enable_shadow = 1;

    /* 默认参数 */
    g.cfg_frequency_hz = 10.0;
    strncpy(g.model_path, "", sizeof(g.model_path) - 1);

    /* R11 params 入口（契约 §11）：已知键表 + 类型/量程
     * 严格，解析失败/拼错键/写错形态 init 失败点名，
     * 不静默回默认（use_sensor_input 写错回直通假源）。 */
    {
        static const char* const kKnown[] = {
            "frequency_hz", "model_path", "use_sensor_input",
            "expect_road_geometry", "expect_camera", "enable",
        };
        cJSON* p = NULL;
        if (!parse_params_object(params_json, kKnown,
                                 sizeof(kKnown) / sizeof(kKnown[0]),
                                 &p))
            return -1;
        if (p) {
            int ok = parse_number_param(p, "frequency_hz",
                                        PERCEPTION_FREQ_MIN_HZ,
                                        PERCEPTION_FREQ_MAX_HZ, 0, 0,
                                        &g.cfg_frequency_hz) &&
                     parse_bool_param(p, "use_sensor_input",
                                      &g.use_sensor_input) &&
                     parse_bool_param(p, "enable", &g.enable_shadow);
            /* R9/R10 期望声明严格解析（expect_camera 另认
             * -1=自动），写错形态 init 失败点名。 */
            if (ok && !parse_expect_param(p, "expect_road_geometry",
                                          0, &g.expect_road_geometry)) {
                LOG_ERROR("bev_detection",
                          "expect_road_geometry must be bool or 0/1");
                ok = 0;
            }
            if (ok && !parse_expect_param(p, "expect_camera", 1,
                                          &g.expect_camera)) {
                LOG_ERROR("bev_detection",
                          "expect_camera must be bool, 0/1 or -1 (auto)");
                ok = 0;
            }
            cJSON* j = cJSON_GetObjectItemCaseSensitive(p, "model_path");
            if (ok && j) {
                if (!cJSON_IsString(j) || !j->valuestring ||
                    strlen(j->valuestring) >= sizeof(g.model_path) ||
                    (j->valuestring[0] != '\0' &&
                     !path_has_suffix(j->valuestring, ".bin") &&
                     !path_has_suffix(j->valuestring, ".onnx"))) {
                    LOG_ERROR("bev_detection",
                              "model_path must be a .bin/.onnx path "
                              "shorter than %zu chars",
                              sizeof(g.model_path));
                    ok = 0;
                } else {
                    strcpy(g.model_path, j->valuestring);
                }
            }
            cJSON_Delete(p);
            if (!ok) return -1;
        }
    }

    /* 前处理配置 + 特征缓冲预分配 */
    bev_pre_config_default(&g.precfg);
    g.precfg.h = 88;
    g.precfg.w = 88;
    if (g.use_sensor_input) g.precfg.channels = 6;
    /* 允许通过环境变量覆盖栅格尺寸（与大 BEV 模型对齐）。
     * R11 严格解析：整串整数 1..BEV_PRE_MAX_DIM，旧 atoi
     * 把 "88x"/"99999999" 静默接受（后者 feat 分配溢出/
     * 巨分配），写错 init 失败点名。 */
    {
        const char* envs[2] = { getenv("BEV_GRID_W"),
                                getenv("BEV_GRID_H") };
        int* dims[2] = { &g.precfg.w, &g.precfg.h };
        const char* names[2] = { "BEV_GRID_W", "BEV_GRID_H" };
        for (int i = 0; i < 2; ++i) {
            if (!envs[i]) continue;
            char* endp = NULL;
            long v = strtol(envs[i], &endp, 10);
            if (!endp || *endp != '\0' || v < 1 ||
                v > BEV_PRE_MAX_DIM) {
                LOG_ERROR("bev_detection", "%s must be integer "
                          "1..%d: %s", names[i], BEV_PRE_MAX_DIM,
                          envs[i]);
                return -1;
            }
            *dims[i] = (int)v;
        }
    }
    g.feat_elems = (size_t)g.precfg.channels * g.precfg.h * g.precfg.w;
    g.feat = (float*)calloc(g.feat_elems, sizeof(float));
    if (!g.feat) {
        LOG_ERROR("bev_detection", "feat alloc failed (%zu floats)", g.feat_elems);
        return -1;
    }
    g.out_buf = (float*)calloc((size_t)10 * (size_t)g.precfg.h * (size_t)g.precfg.w, sizeof(float));
    if (!g.out_buf) {
        LOG_ERROR("bev_detection", "out_buf alloc failed");
        return -1;
    }

    pthread_mutex_init(&g.model_mutex, nullptr);
    pthread_mutex_init(&g.sensor_mutex, nullptr);

    /* 加载模型：.bin 走纯 C 原生核；.onnx 走 ORT；否则回退直通 */
    if (g.model_path[0]) {
        if (path_has_suffix(g.model_path, ".bin")) {
            const char* reason = NULL;
            /* R10 模型契约第一刀：load 成功还要与 precfg
             * 对账（in_c/h/w、out 10 通道热图）才上岗；
             * 不合规释放走既有无模型路径（sensor 停发、
             * 非 sensor 直通打标），不带病发空帧假清。
             * 非 sensor precfg channels=4 与模型 in_c=6
             * 不对账时由此拒绝（原 forward 越界读 feat）。 */
            if (bev_cnn_load(&g.cnn_model, g.model_path) == 0 &&
                bev_cnn_model_contract_ok(&g.cnn_model, &g.precfg,
                                          &reason)) {
                LOG_INFO("bev_detection", "BEV CNN native model loaded from %s (layers=%u)",
                         g.model_path, g.cnn_model.n_layers);
            } else {
                LOG_WARN("bev_detection",
                         "BEV CNN model rejected (%s) from %s "
                         "(precfg C=%d %dx%d) — no-model path",
                         reason ? reason : "load failed", g.model_path,
                         g.precfg.channels, g.precfg.h, g.precfg.w);
                bev_cnn_free(&g.cnn_model);
            }
        } else if (path_has_suffix(g.model_path, ".onnx")) {
            const char* reason = NULL;
            if (bev_onnx_backend_load(&g.onnx, g.model_path) == 0 &&
                bev_onnx_bev_contract_ok(&g.onnx, g.precfg.channels,
                                         g.precfg.h, g.precfg.w,
                                         &reason)) {
                LOG_INFO("bev_detection", "BEV ONNX loaded from %s (in=%d out=%d)",
                         g.model_path, g.onnx.n_in, g.onnx.n_out);
            } else {
                LOG_WARN("bev_detection",
                         "BEV ONNX model rejected (%s) at %s "
                         "(or ORT not compiled) — passthrough baseline",
                         reason ? reason : "load failed", g.model_path);
                bev_onnx_backend_free(&g.onnx);
            }
        }
    } else {
        LOG_INFO("bev_detection", "no model_path configured — passthrough baseline");
    }

    transport_subscribe(transport, "vehicle/state", on_vehicle_state, nullptr);
    transport_subscribe(transport, "road/geometry", on_road_geometry, nullptr);
    transport_subscribe(transport, "model_ota/active", on_model_ota_active, nullptr);
    transport_subscribe(transport, "sensor/lidar_points", on_lidar_points, nullptr);
    transport_subscribe(transport, "sensor/camera", on_sensor_camera, nullptr);

    if (g.enable_shadow)
        transport_advertise(transport, "bev/obstacles", 0x4BE1DEa3u);
    transport_advertise(transport, "perception/debug", 0u);  /* R4 JSON 计数 */

    discovery_advertise(discovery, "vehicle/state", 0xF0ED1110u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/lidar_points", LIDARPOINTCLOUD_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/camera", LIDARFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "bev/obstacles", 0x4BE1DEa3u,
                        CAP_PUBLISHER, g.cfg_frequency_hz);

    statem_init(&g.sm, nullptr, SM_STATE_INITIALIZED, "bev_detection");
    statem_send_event(&g.sm, SM_EVENT_START, nullptr);

    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "bev_detection");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = bev_detection_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("bev_detection", "bev_detection_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport, g.cfg_frequency_hz);
    s_plugin.taskbase = bev_detection_get_base(g.task_wrapper);

    LOG_INFO("bev_detection",
             "initialized (FlowCoro, shadow=%s, %.0f Hz, grid=%dx%d C=%d, %s)",
             g.enable_shadow ? "on" : "off", g.cfg_frequency_hz,
             g.precfg.w, g.precfg.h, g.precfg.channels,
             g.cnn_model.loaded ? "cnn native loaded" : (g.onnx.loaded ? "onnx loaded" : "passthrough baseline"));
    return 0;
}

static int bev_detection_start(void) {
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) LOG_WARN("bev_detection", "node_start_managed failed: %d", rc);
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void bev_detection_stop(void) {
    if (g.task_wrapper)
        bev_detection_stop(&g.task_wrapper->base);
}

static void bev_detection_cleanup(void) {
    if (g.task_wrapper) {
        bev_detection_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    bev_cnn_free(&g.cnn_model);
    bev_onnx_backend_free(&g.onnx);
    if (g.feat) { free(g.feat); g.feat = nullptr; }
    if (g.out_buf) { free(g.out_buf); g.out_buf = nullptr; }
    pthread_mutex_destroy(&g.model_mutex);
    pthread_mutex_destroy(&g.sensor_mutex);
    statem_cleanup(&g.sm);
}

static int bev_detection_health(void) {
    if (!g.enable_shadow) return 0;
    /* ⑪ R2+R7：假源帧（真值直通 / 真值输入模型）不是真实
     * 检测结果，health 降级 -1（同 dry_run 口径），打标/盖章
     * 之外再给一条机器可读的消费信号；sensor 模型帧恢复后
     * 自动回正。 */
    if (g.last_publish_fake) return -1;
    /* health 改真（monotonic）：最近成功发帧距今；断流停发即 -1。 */
    return perception_health_from_last_publish(g.last_publish_wall_us,
                                               g.started_wall_us,
                                               clock_now_monotonic_wall_us());
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "bev_detection",
    "0.1.0",
    "BEV multi-modal perception detection head (shadow mode) [FlowCoro]",
    s_inputs,
    s_outputs,
    bev_detection_init,
    bev_detection_start,
    bev_detection_stop,
    bev_detection_cleanup,
    bev_detection_health,
    nullptr,  /* taskbase: 在 init() 中设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }