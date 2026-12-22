/**
 * perception_node.cpp — 感知节点插件 (FlowCoro 协程版)
 *
 * 从 perception_node.c 迁移而来，采用 CoroutineTask 协程框架：
 *   - co_await sleep_us(period_us) 替代 usleep 定频轮询（可被 stop 取消）
 *   - 保留 on_vehicle_state 持久回调更新 ego 状态
 *   - DBSCAN 聚类逻辑原样搬入 run()
 *
 * 输入 topics: vehicle/state, sensor/lidar, sensor/lidar_points, road/geometry
 * 输出 topics: perception/obstacles
 *
 * 两种输入模式（params.mode）：
 *   ground_truth（默认）—— 从 vehicle/state JSON 直读 flowsim 真值障碍物
 *   sensor             —— 消费 sensor_model 的 sensor/lidar_points 真点云
 *                          （LidarPointCloud 二进制，传感器系）→ DBSCAN → 障碍物
 *
 * 2026-09 变更（handoff §4.3 仿真感知自证闭环）：sensor 模式原先并不真的用
 * 传感器数据 —— 它拿 vehicle/state 的真值障碍物列表，写死 24 个地面环 + 每
 * 障碍物 8 个表面点，再 DBSCAN 把同样的东西聚回来，属于"自己证自己"。现在
 * sensor 模式的点云必须来自 sensor/lidar_points，本文件不再生成任何点。
 *
 * 算法:
 *   - DBSCAN 点云聚类 (dbscan_cluster.c) — eps=2m, min_pts=4
 *   - 真点云路径关闭地面去除（GROUND_REMOVE_NONE，见 perception_init）
 *   - 纯逻辑（点云守卫 / 聚类→障碍物）在 perception_points.{h,c}，有单测
 *
 * 采用 CoroutineTask（线程池 resume）：节点做重计算（DBSCAN 点云聚类），同步 resume 会阻塞
 * 消息总线分发线程导致 drops，故改用线程池 resume。
 * flowcoro 核心库为 header-only（INTERFACE），子项目已 include 其头文件目录，
 * 故只需 FLOWCORO_INTEGRATION 定义 + -fcoroutines，无需额外链接 flowcoro 库。
 */

#include "node_plugin.h"
#include "dbscan_cluster.h"
#include "perception_points.h"
#include "perception_contract.h"  /* ⑪ 出口失败语义契约 */
#include "road_geometry.h"
#include "adas_msgs_gen.h"
#include "transport.h"
#include "discovery.h"
#include "serializer.h"   /* NOA Phase 2.1: msg_cast 解析 sensor/lidar LidarFrame */
#include "coroutine_task.h"
#include "topic_registry.h"
#include "flowsim/building.h"   /* OSM 建筑 OBB：传感器视线遮挡 */
#include "obs_lane_match_hint.h" /* D2-07 Prefer A: whole-publish obs_lane_match_hint from lane_match.valid */
#include "radar_post.h"          /* 方向一：RadarFrame → ObstacleList 冗余并入 */
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

#include "clock_service.h"
#include "degrade_ladder.h"   /* L3-P2 看门狗 */

#include <cjson/cJSON.h>
#include "perception_params.h"  /* R14 params 入口单源 */

namespace {

/* ── 节点本地状态 ───────────────────────────────────────────── */

struct PerceptionContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* 仿真状态 (通过 vehicle/state topic 更新) */
    double  ego_x{0}, ego_y{0}, ego_z{0}, ego_heading{0};
    double  ego_speed{0};
    int     n_obs{0};
    /* 障碍物世界系位置/速度，从 flowsim vehicle/state 的 ox/oy/oz/ov/ovy 字段接收。
     * 下游 planning/control/safety 经 ego_heading 旋回车体系做几何判断；
     * 速度方向直接用世界系（对向迎面 obs_vx<0 即可识别）。 */
    double  obs_x[128]{}, obs_y[128]{}, obs_z[128]{}, obs_vx[128]{}, obs_vy[128]{};
    /* 障碍物类型与尺寸（来自 vehicle/state 的 ot/ol/ow/oh/ohdg 字段）。
     * 类型必须逐个透传，不能硬编码 —— 行人与车的尺寸差 9 倍，
     * 下游的让行逻辑、碰撞判定、识别率分层全依赖它。 */
    uint8_t obs_type[128]{};
    double  obs_length[128]{}, obs_width[128]{}, obs_height[128]{}, obs_heading[128]{};
    /* 障碍物稳定 id（vehicle/state 的 oid%d = flowsim 实体 id）。
     * 旧实现用 frame_id*100+i 当 id → 每帧都变，下游/评测无法跨帧跟踪同一个目标
     * （demo_evaluator 的"预警提前量"就是按 id 跨帧算的，id 不稳 → 提前量恒 0）。
     * 缺字段时退回 0，取用时再回退到 frame_id*100+i。 */
    uint32_t obs_id[128]{};

    /* 发布帧计数（只在成功发帧时自增，失败停发不制造序号空洞） */
    uint32_t frame_id{0};

    /* ⑪ 出口契约：输入到达时刻 / 最近成功发帧 / 失败计数（health 与新鲜度门） */
    uint64_t last_vehicle_state_us{0};      /* sim 域到达（出口打戳） */
    uint64_t last_vehicle_state_wall_us{0}; /* monotonic 到达（新鲜度门） */
    uint64_t last_publish_wall_us{0};       /* monotonic 最近主模态成功发帧（health） */
    uint64_t last_degraded_publish_wall_us{0}; /* R6 monotonic 最近降级帧（雷达单独） */
    uint64_t started_wall_us{0};            /* monotonic init 时刻（health 宽限） */
    uint32_t bad_frame_count{0};    /* 坏帧停发计数（契约违反/部分坏帧/内容无效） */
    uint32_t ts_clamp_count{0};     /* 输入时间戳修正计数（缺失/未来钳制） */
    uint32_t ts_missing_count{0};   /* ts=0 缺失单账（R4，陈旧门失效面） */
    uint32_t dropped_nonfinite_total{0}; /* 阈值内非有限点丢失累计（R3 显形） */
    uint32_t dropped_events{0};     /* 有丢失的帧数（R4 WARN 首发必报） */
    uint32_t radar_only_count{0};   /* 雷达单独出帧（降级）计数 */
    uint32_t radar_stale_count{0};  /* 雷达帧到达陈旧丢弃计数 */
    uint32_t stale_drop_count{0};   /* 输入陈旧停发计数 */
    uint64_t last_debug_wall_us{0}; /* R5 debug 周期发布（monotonic） */
    uint32_t invalid_slot_count{0}; /* vehicle/state 缺 ox/oy 的槽位计数 */
    uint32_t truncated_total{0};    /* R13 累计截断帧目标下限计数 */
    uint32_t truncated_events{0};   /* R13 有截断的帧数 */

    /* 道路几何缓存（从 road/geometry 订阅，用于 lane_id 赋值） */
    int    lane_count{2};
    double lane_width{3.5};
    int    road_oneway{0};   /* 1=单向路（车道组整体偏 -N·w/2），来自 road/geometry */
    volatile int has_road_geometry{0};
    uint64_t road_geometry_wall_us{0}; /* R7 monotonic 到达（静态辅助新鲜度） */
    uint32_t aux_stale_count{0};       /* R8 辅助曾到达陈旧、回退默认的已发布帧数（一帧多路只计一次） */
    uint32_t aux_reject_count{0};  /* R10 回调线程原子自增（__atomic），主循环原子读 */      /* R9 aux 坏帧拒绝（超值域/部分帧/解析失败，不刷新） */
    uint32_t aux_never_count{0};       /* R9 期望辅助超宽限从未到达的已发布帧数 */
    int      expect_road_geometry{1};  /* R9 期望声明：仓内 pipeline 均有生产者，合法缺席须显式 0 */
    pthread_mutex_t aux_mtx = PTHREAD_MUTEX_INITIALIZER; /* R9 aux 缓存快照（回调写/主循环读防撕裂） */

    /* DBSCAN */
    DbscanCluster dbscan{};

    /* 上一帧有效结果（DBSCAN 超时时复用） */
    ObstacleList  last_obs_list{};
    int           has_last_obs{0};
    uint32_t      overrun_count{0};

    /* 配置参数 */
    double dbscan_eps{2.0};
    int    dbscan_min_pts{4};
    int    lidar_rate_hz{20};
    double lidar_fov_deg{120.0};
    double lidar_max_range_m{120.0};
    double obs_noise_std_m{0.08};
    int    enable_simple_occlusion{1};

    /* OSM 建筑（静态）：从 world/buildings 订阅，供传感器视线遮挡判定。
     * 建筑是静态几何，init 时收到一次即可；遮挡在每帧 LOS 计算时用。 */
    std::vector<flowsim::BuildingOBB> buildings;

    /* NOA Phase 2.1: 感知输入模式
     *   ground_truth (默认): 从 vehicle/state 读真值 ego+obstacles，向后兼容
     *   sensor: 消费 sensor/lidar_points 的真点云（LidarPointCloud 二进制，
     *           传感器系 x 前/y 左/z 上）作为**障碍物的唯一来源**；ego 位姿取
     *           sensor/lidar（LidarFrame，带噪定位估计），缺失时退回真值。
     *           点云本身不含任何位姿信息，因此障碍物位置不泄漏定位真值。 */
    int mode{0};  /* 0 = ground_truth (default) — obstacles from vehicle/state JSON */
    double lid_x{0}, lid_y{0}, lid_z{0};
    double lidar_height_m{1.8};
    volatile int has_lidar{0};
    uint64_t lidar_wall_us{0}; /* R7 monotonic 到达（辅助新鲜度） */

    /* ── 方向一：雷达冗余接入（默认关闭；enable_radar_fusion=1 才生效）──
     * 雷达目标并入 perception/obstacles：LiDAR 正常时按距离去重（同一目标不
     * 重复计数）；sensor 模式下 LiDAR 无新帧时，雷达仍可单独发一帧 ——
     * 这才是"任一模态失效时剩余模态仍能支撑安全"的实际兑现。 */
    int    enable_radar_fusion{0};
    double radar_max_range_m{200.0};
    float  radar_dedupe_radius_m{2.5f};
    pthread_mutex_t radar_mtx = PTHREAD_MUTEX_INITIALIZER;
    RadarFrame radar{};
    uint32_t radar_seq{0};
    uint32_t last_radar_seq{0};
    uint32_t radar_bad{0};
    uint64_t radar_arrival_us{0};      /* sim 域到达（radar_mtx 保护） */
    uint64_t radar_arrival_wall_us{0}; /* monotonic 到达（radar_mtx 保护） */
    uint32_t radar_merged_total{0};

    /* sensor/lidar_points 真点云缓冲。
     * 回调跑在消息总线分发线程、run() 跑在线程池 → pthread_mutex_t 保护
     * （同 slam_node.cpp 的 g.lock / control_node.cpp 的 ref_path_mtx 惯例）。 */
    pthread_mutex_t cloud_mtx = PTHREAD_MUTEX_INITIALIZER;
    LidarPointCloud cloud{};
    uint32_t cloud_seq{0};        /* 每次收到新点云自增；run() 靠它判断本帧是否有新数据 */
    uint32_t last_cloud_seq{0};
    uint32_t cloud_bad{0};        /* 反序列化失败帧数（不逐帧刷日志） */
    uint64_t cloud_arrival_us{0};      /* sim 域到达（cloud_mtx 保护，出口打戳） */
    uint64_t cloud_arrival_wall_us{0}; /* monotonic 到达（cloud_mtx 保护，新鲜度） */
    uint32_t no_cloud_warn{0};    /* "sensor 模式但没有点云"告警节流 */
    /* DBSCAN 输入点缓冲（真点云，最多 PERCEPTION_MAX_CLOUD_POINTS 点） */
    Point3D  pts[PERCEPTION_MAX_CLOUD_POINTS]{};

    /* D2-07 Prefer A: cache latest localization/lane_match.valid only.
     * Same hint stamped on every Obstacle in a publish (not per-obs).
     * on_lane_match on transport thread → lm_mtx; publish path snapshots. */
    int             lm_valid{0};  /* 0/1 from latest lane_match.valid */
    uint64_t        lm_wall_us{0}; /* R11 lm 到达 monotonic（过期判定） */
    uint64_t        lm_max_age_us{1000000}; /* R11 params 真接线，默认 1s 同 fusion */
    pthread_mutex_t lm_mtx = PTHREAD_MUTEX_INITIALIZER;

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct perception_Wrapper* task_wrapper{nullptr};
};

PerceptionContext g;

/* R9 辅助输入（契约 §9）：判定+帧级标记单源
 * perception_aux_mark_eval，本节点只留落点、快照与日志。
 * aux 缓存（road/geometry、sensor/lidar 位姿）回调写、
 * 主循环读，aux_mtx 快照防撕裂读（新旧混合位姿/车道
 * 参数配新鲜戳，R8 可靠性 G2）。 */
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
struct AuxLidarSnap { int has; uint64_t wall_us; double x, y, z; };
static AuxLidarSnap aux_lidar_snapshot(void) {
    AuxLidarSnap s;
    pthread_mutex_lock(&g.aux_mtx);
    s.has = g.has_lidar; s.wall_us = g.lidar_wall_us;
    s.x = g.lid_x; s.y = g.lid_y; s.z = g.lid_z;
    pthread_mutex_unlock(&g.aux_mtx);
    aux_clear_if_poisoned(&g.has_lidar, &g.lidar_wall_us,
                          s.has, s.wall_us);
    return s;
}
/* R9 aux 坏帧拒绝显形：计数+节流 WARN 点名 topic。持续
 * 坏帧与合法无编排不再同形（debug aux_reject_count）。 */
static void aux_reject(const char* name) {
    /* R10 计数同步：多路 aux 回调可并发拒绝、主循环读
     * debug，plain ++ 是数据竞争（丢计数/WARN 节流漂移，
     * TSan 必报）；原子自增取新值判节流。 */
    const uint32_t n =
        __atomic_add_fetch(&g.aux_reject_count, 1u, __ATOMIC_RELAXED);
    if (perception_warn_due(n))
        LOG_WARN("perception",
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
 * ——mode 写错回 ground_truth 是假源洗白面，仓内
 * pipeline 已传的 frequency_hz/dbscan_min_pts/
 * lm_max_age_us 还被静默忽略。判定单源在契约头，此处
 * 只做 cJSON 映射（同 parse_expect_param 分工）。 */
static int parse_params_object(const char* params_json,
                               const char* const* known,
                               size_t n_known, cJSON** out) {
    return perception_params_parse_object("perception", params_json,
                                          known, n_known, out);
}
/* R11 数值键：缺席保留默认，在场须 number 且量程内。 */
static int parse_number_param(cJSON* p, const char* key,
                              double lo, double hi, int lo_exclusive,
                              int integer, double* out) {
    return perception_params_number("perception", p, key, lo, hi,
                                    lo_exclusive, integer, out);
}
/* R11 bool 键：只认 bool 或整数 0/1（同 expect 口径）。 */
static int parse_bool_param(cJSON* p, const char* key, int* out) {
    if (parse_expect_param(p, key, 0, out)) return 1;
    LOG_ERROR("perception", "params %s must be bool or 0/1", key);
    return 0;
}
/* R9 计数时点：发布成功后才计（序列化/发布失败不计数）。 */
static void aux_count_published(const PerceptionAuxFrameMark* mark) {
    if (mark->countable &&
        perception_warn_due(++g.aux_stale_count))
        LOG_WARN("perception",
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
        LOG_WARN("perception",
                 "expected aux input %s never arrived (%llums since "
                 "init, aux_never=%u) — published frame stamped "
                 "AUX_STALE, fell back to default (declare "
                 "expect_*=0 if absence is intended)",
                 mark->never_name,
                 (unsigned long long)mark->never_age_ms,
                 g.aux_never_count);
}

/* ── vehicle/state 订阅 ──────────────────────────────────────── */

/* world/buildings：flowsim_node 在 init 时发布一次静态建筑 OBB 列表。
 * 解析为本地 vector，供每帧视线遮挡判定（ego→障碍物 线段穿过建筑则遮挡）。 */
static void on_world_buildings(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    flowsim::load_buildings((const char*)((const uint8_t*)message_bus_message_data(msg)), g.buildings);
    if (!g.buildings.empty()) {
        LOG_INFO("perception", "received %d OSM buildings for LOS occlusion",
                 (int)g.buildings.size());
    }
}

/* D2-07 Prefer A: subscribe localization/lane_match; cache valid only.
 * Parse fail / missing valid / valid==0 → lm_valid=0 (hint=0).
 * Soft: never block publish. */
static void on_lane_match(const Message* msg, void* user_data) {
    (void)user_data;
    int valid = 0;
    if (msg && msg->data_size > 0) {
        cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
        if (root) {
            cJSON* j = cJSON_GetObjectItem(root, "valid");
            if (j && cJSON_IsNumber(j) && j->valueint == 1)
                valid = 1;
            cJSON_Delete(root);
        }
        /* parse fail → valid stays 0 */
    }
    pthread_mutex_lock(&g.lm_mtx);
    g.lm_valid = valid;
    /* R11 到达戳：hint 过期判定（lm_max_age_us），旧口径
     * lm_valid 永不过期，lane_match 死亡后 hint 永久 1。 */
    g.lm_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.lm_mtx);
}

static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* ⑪ R2 内容有效性门：关键字段缺失/非有限（如 {} 空 JSON）不更新
     * ego、不刷新新鲜度——传输新鲜 != 内容有效，空帧刷活整条链封死。
     * GT 模式另要求 n_obs 为有限数字（确证空场景是 n_obs=0，不是缺字段）。 */
    {
        cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
        cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
        cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "hdg");
        cJSON* jn = cJSON_GetObjectItemCaseSensitive(root, "n_obs");
        int ego_ok = cJSON_IsNumber(jx) && isfinite(jx->valuedouble) &&
                     cJSON_IsNumber(jy) && isfinite(jy->valuedouble) &&
                     cJSON_IsNumber(jh) &&
                     perception_heading_ok(jh->valuedouble);
        /* R13 n_obs 在场须整数 0..128（sensor 缺席合法、
         * 在场超域整帧无效，不静默截断/(int) 强转溢出）；
         * obs heading 在场须在 heading 域。 */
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
            nobs_ok = (g.mode != 0);
        }
        if (!ego_ok || !nobs_ok) {
            if (++g.bad_frame_count % 50 == 1)
                LOG_WARN("perception",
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
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
        g.ego_z = j->valuedouble;
    else
        g.ego_z = 0.0;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "hdg")) && cJSON_IsNumber(j))
        g.ego_heading = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "spd")) && cJSON_IsNumber(j))
        g.ego_speed = j->valuedouble;
    /* ground_truth 模式：从 vehicle/state JSON 读取障碍物（oxN/oyN/ovN/ovyN） */
    cJSON* n_obs_j = cJSON_GetObjectItemCaseSensitive(root, "n_obs");
    if (cJSON_IsNumber(n_obs_j)) {
        int no = (int)n_obs_j->valuedouble;
        /* R13 入口门已保证 0..128 整数，不再静默截断。 */
        int valid_idx[128];
        int w = 0;  /* 有效槽位计数：缺 ox/oy 不计数、不保留旧坐标复读 */
        for (int i = 0; i < no; i++) {
            char key[16];
            snprintf(key, sizeof(key), "oid%d", i);
            g.obs_id[i] = 0;
            cJSON* jid = cJSON_GetObjectItemCaseSensitive(root, key);
            if (cJSON_IsNumber(jid) && jid->valuedouble > 0.0)
                g.obs_id[i] = (uint32_t)jid->valuedouble;
            snprintf(key, sizeof(key), "ox%d", i);
            cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "oy%d", i);
            cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "ov%d", i);
            cJSON* jvx = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "ovy%d", i);
            cJSON* jvy = cJSON_GetObjectItemCaseSensitive(root, key);
            /* ot/ol/ow：flowsim 一直在发（flowsim_node.cpp 的 ot%d/ol%d/ow%d），
             * 但此前无人解析 —— ground_truth 分支把所有障碍物硬编码成
             * OBJ_TYPE_VEHICLE，于是场景里的行人在整条链路上从不存在：
             * VRU 真值统计恒为 0 → 识别率分母为 0 → 报告打印"感知 100%"，
             * 而 safety_control 的行人让行逻辑一次都没被触发过。 */
            snprintf(key, sizeof(key), "ot%d", i);
            cJSON* jt = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "ol%d", i);
            cJSON* jl = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "ow%d", i);
            cJSON* jw = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "oh%d", i);
            cJSON* joh = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "oz%d", i);
            cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, key);
            snprintf(key, sizeof(key), "ohdg%d", i);
            cJSON* jhdg = cJSON_GetObjectItemCaseSensitive(root, key);
            if (cJSON_IsNumber(jx) && cJSON_IsNumber(jy) &&
                isfinite(jx->valuedouble) && isfinite(jy->valuedouble)) {
                valid_idx[w++] = i;
                g.obs_x[i] = jx->valuedouble;
                g.obs_y[i] = jy->valuedouble;
                g.obs_vx[i]= cJSON_IsNumber(jvx) ? jvx->valuedouble : 0.0;
                g.obs_vy[i]= cJSON_IsNumber(jvy) ? jvy->valuedouble : 0.0;
                g.obs_z[i] = cJSON_IsNumber(jz) ? jz->valuedouble : 0.0;
                g.obs_heading[i] = cJSON_IsNumber(jhdg) ? jhdg->valuedouble : 0.0;
                /* Unrecognized static tags map generically to OBJ_TYPE_UNKNOWN while keeping measured OBB size */
                g.obs_type[i]   = OBJ_TYPE_VEHICLE;
                g.obs_length[i] = 4.6;
                g.obs_width[i]  = 2.0;
                g.obs_height[i] = 1.5;
                if (cJSON_IsString(jt) && jt->valuestring) {
                    const char* t = jt->valuestring;
                    if (strcmp(t, "car") == 0 || strcmp(t, "vehicle") == 0 ||
                        strcmp(t, "suv") == 0 || strcmp(t, "truck") == 0 ||
                        strcmp(t, "bus") == 0 || strcmp(t, "van") == 0) {
                        g.obs_type[i] = OBJ_TYPE_VEHICLE;
                        if (strcmp(t, "truck") == 0) g.obs_height[i] = 4.0;
                    } else if (strcmp(t, "pedestrian") == 0) {
                        g.obs_type[i]   = OBJ_TYPE_PEDESTRIAN;
                        g.obs_length[i] = 0.6;
                        g.obs_width[i]  = 0.6;
                        g.obs_height[i] = 1.75;
                    } else if (strcmp(t, "cyclist") == 0 || strcmp(t, "bicycle") == 0) {
                        g.obs_type[i]   = OBJ_TYPE_CYCLIST;
                        g.obs_length[i] = 1.8;
                        g.obs_width[i]  = 0.8;
                        g.obs_height[i] = 1.7;
                    } else if (strcmp(t, "construction") == 0 || strcmp(t, "cone") == 0) {
                        g.obs_type[i]   = OBJ_TYPE_CONSTRUCTION;
                        g.obs_length[i] = 1.0;
                        g.obs_width[i]  = 1.0;
                        g.obs_height[i] = 1.0;
                    } else if (strcmp(t, "sign") == 0 || strcmp(t, "speed_limit") == 0 ||
                               strcmp(t, "stop_sign") == 0 || strcmp(t, "crosswalk_warn") == 0 ||
                               strcmp(t, "curve_warn") == 0 || strcmp(t, "slope_warn") == 0 ||
                               strcmp(t, "height_limit") == 0 || strcmp(t, "exit_sign") == 0) {
                        g.obs_type[i]   = OBJ_TYPE_SIGN;
                        g.obs_length[i] = 0.55;
                        g.obs_width[i]  = 0.85;
                        g.obs_height[i] = 2.60;
                    } else {
                        g.obs_type[i]   = OBJ_TYPE_UNKNOWN;
                        g.obs_length[i] = 0.8;
                        g.obs_width[i]  = 0.8;
                        g.obs_height[i] = 1.0;
                    }
                }
                if (cJSON_IsNumber(jl) && jl->valuedouble >= 0.08) g.obs_length[i] = jl->valuedouble;
                if (cJSON_IsNumber(jw) && jw->valuedouble >= 0.08) g.obs_width[i]  = jw->valuedouble;
                if (cJSON_IsNumber(joh) && joh->valuedouble >= 0.05) g.obs_height[i] = joh->valuedouble;
            }
        }
        /* 压实到 [0,w)：无效槽位的旧坐标绝不进入出口 */
        for (int k = 0; k < w; k++) {
            int i = valid_idx[k];
            if (i == k) continue;
            g.obs_x[k]=g.obs_x[i]; g.obs_y[k]=g.obs_y[i]; g.obs_z[k]=g.obs_z[i];
            g.obs_vx[k]=g.obs_vx[i]; g.obs_vy[k]=g.obs_vy[i];
            g.obs_type[k]=g.obs_type[i]; g.obs_id[k]=g.obs_id[i];
            g.obs_length[k]=g.obs_length[i]; g.obs_width[k]=g.obs_width[i];
            g.obs_height[k]=g.obs_height[i]; g.obs_heading[k]=g.obs_heading[i];
        }
        if (w < no) g.invalid_slot_count += (uint32_t)(no - w);
        if (no > 0 && w == 0) {
            /* 声明有障碍但槽位全无效：坏帧，不刷新新鲜度、不发空帧假清 */
            if (++g.bad_frame_count % 50 == 1)
                LOG_WARN("perception",
                         "vehicle/state n_obs=%d but all slots invalid (bad=%u) "
                         "— not refreshing freshness", no, g.bad_frame_count);
            cJSON_Delete(root);
            return;
        }
        g.n_obs = w;
    } else {
        g.n_obs = 0;
    }
    g.last_vehicle_state_us = clock_now_us();
    g.last_vehicle_state_wall_us = clock_now_monotonic_wall_us();
    cJSON_Delete(root);
}

/* ── sensor/lidar 订阅（NOA Phase 2.1: sensor 模式） ──────────
 * 解析 sensor_model 发布的 LidarFrame 二进制消息，取其 (x,y) 作为传感器测量
 * 的 ego 位置。sensor 模式下用它替代 vehicle/state 的真值定位。
 * 注意：障碍物不再来自这里 —— 点云走 sensor/lidar_points（见 on_lidar_points）。 */
static void on_sensor_lidar(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) { aux_reject("sensor/lidar"); return; }  /* R10 空帧同计拒绝 */
    /* 直接走 _msg_cast_impl：C++ 编译器会优先匹配 serializer.h 的 msg_cast 模板
     * (要求 T::TYPE_ID 形式)，故按 fusion_node.cpp 的写法显式调用底层实现。 */
    const LidarFrame* f = (const LidarFrame*)_msg_cast_impl(msg, LIDARFRAME_TYPE_ID, sizeof(LidarFrame), "LidarFrame");
    if (!f) { aux_reject("sensor/lidar"); return; }
    /* R7+R8 内容有效性：位姿非有限或超值域（x=1e30 类有限
     * 大值）不置 has、不刷新辅助新鲜度（契约 §9）；R9 拒绝
     * 计数显形，不与合法无编排同形。 */
    if (!perception_aux_pose_ok(f->x, f->y, f->z)) {
        aux_reject("sensor/lidar");
        return;
    }
    pthread_mutex_lock(&g.aux_mtx);
    g.lid_x = (double)f->x;
    g.lid_y = (double)f->y;
    g.lid_z = (double)f->z;
    g.lidar_wall_us = clock_now_monotonic_wall_us();
    g.has_lidar = 1;  /* 先写戳后置 has，防主循环读到 wall=0 */
    pthread_mutex_unlock(&g.aux_mtx);
}

/* ── sensor/lidar_points 订阅（真点云，sensor 模式障碍物唯一来源） ────
 * producer 是 sensor_model 的 lidar_mode=1 路径（射线投射 + 距离噪声 + 丢失率），
 * 点已在传感器（车体）系。这里只做反序列化 + 换缓冲，不做任何位姿变换；
 * 守卫/聚类在 perception_points.{h,c}（有单测）。
 *
 * 不调用 lidar_point_cloud_validate()：它要求 count>=3，而空场景（前方真的
 * 没有东西）必须能发出 count=0 的点云 —— 那正是"本帧无障碍物"的唯一信号，
 * 下游要靠它发空 ObstacleList 清跟踪。 */
static void on_lidar_points(const Message* msg, void* user_data) {
    (void)user_data;
    /* 不要用 sizeof(LidarPointCloud) 做长度门槛：那是**自然对齐**的 C 结构体
     * 大小（40984），而线格式是紧密排布的 40980（msg_codegen 的 size 计算不含
     * 填充）。长度校验交给生成的 deserialize（内部检查 < 40980），否则会把每一
     * 帧都当成"太短"静默丢掉。 */
    if (!msg || msg->data_size == 0) return;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return;

    LidarPointCloud tmp;
    if (LidarPointCloud_deserialize(&tmp, data, msg->data_size) != 0) {
        if (++g.cloud_bad % 100 == 1) {
            LOG_WARN("perception", "LidarPointCloud deserialize failed (size=%u, count=%u)",
                     msg->data_size, g.cloud_bad);
        }
        return;
    }
    pthread_mutex_lock(&g.cloud_mtx);
    g.cloud = tmp;
    g.cloud_seq++;
    g.cloud_arrival_us = clock_now_us();
    g.cloud_arrival_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.cloud_mtx);
}

/* ── sensor/radar 订阅（方向一）— 仅在 enable_radar_fusion=1 时缓存 ──── */
static void on_sensor_radar(const Message* msg, void* user_data) {
    (void)user_data;
    if (!g.enable_radar_fusion || !msg || msg->data_size == 0) return;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return;

    RadarFrame tmp;
    if (RadarFrame_deserialize(&tmp, data, msg->data_size) != 0) {
        if (++g.radar_bad % 100 == 1) {
            LOG_WARN("perception", "RadarFrame deserialize failed (size=%u, bad=%u)",
                     msg->data_size, g.radar_bad);
        }
        return;
    }
    pthread_mutex_lock(&g.radar_mtx);
    g.radar = tmp;
    g.radar_seq++;
    g.radar_arrival_us = clock_now_us();
    g.radar_arrival_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.radar_mtx);
}

/* 取一帧"新到达"的雷达并转成车体系 ObstacleList。
 * 返回 false = 本帧没有新雷达（含 enable_radar_fusion=0）。last_radar_seq 的
 * 推进收敛在这里：两条使用路径（LiDAR 断流单独出帧 / 正常帧去重并入）共用
 * 同一份新鲜度语义，避免两处各写一遍加锁+比较。 */
static bool take_new_radar(ObstacleList* out) {
    if (!g.enable_radar_fusion || !out) return false;
    uint32_t rseq;
    RadarFrame rf;
    uint64_t arrival_us, arrival_wall_us;
    pthread_mutex_lock(&g.radar_mtx);
    rf = g.radar;
    rseq = g.radar_seq;
    arrival_us = g.radar_arrival_us;
    arrival_wall_us = g.radar_arrival_wall_us;
    pthread_mutex_unlock(&g.radar_mtx);
    if (rseq == g.last_radar_seq) return false;
    g.last_radar_seq = rseq;
    /* ⑪ R2 雷达到达新鲜度门（monotonic）：排队旧帧不配旧/未来时间戳出帧 */
    if (!perception_input_fresh(arrival_wall_us, clock_now_monotonic_wall_us(),
                                PERCEPTION_INPUT_MAX_AGE_US)) {
        if (++g.radar_stale_count % 50 == 1)
            LOG_WARN("perception", "radar frame arrival stale (drops=%u) — dropping",
                     g.radar_stale_count);
        return false;
    }
    radar_frame_to_obstacles(&rf, g.radar_max_range_m, out);
    int ts_kind = PERCEPTION_TS_OK;
    out->timestamp_us = perception_resolve_input_timestamp_ex(
        rf.timestamp_us, arrival_us, PERCEPTION_INPUT_MAX_AGE_US, &ts_kind);
    if (out->timestamp_us == 0) {
        /* 采样陈旧（旧雷达帧重放）：整帧拒绝，不洗成新鲜帧（R3） */
        if (++g.radar_stale_count % 50 == 1)
            LOG_WARN("perception",
                     "radar sample timestamp stale (drops=%u) — dropping",
                     g.radar_stale_count);
        return false;
    }
    if (ts_kind != PERCEPTION_TS_OK) {
        g.ts_clamp_count++;
        if (ts_kind == PERCEPTION_TS_MISSING &&
            perception_warn_due(++g.ts_missing_count))
            LOG_WARN("perception",
                     "radar timestamp missing (ts=0, count=%u) — staleness "
                     "gate blind, falling back to arrival", g.ts_missing_count);
    }
    /* R6 整帧盖章：雷达帧 source=RADAR + 降级模态位（单独出帧
     * 时随帧下发；并入主帧时 source 不覆盖主模态，见 run()）。 */
    out->source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    /* R13/R15/R16 保留 radar_frame_to_obstacles 的全部
     * 盖章位与超域丢弃账，整表重写盖章不得把显形抹掉
     * （旧口径 dropped 清零，雷达坏量测丢弃在盖章面
     * 蒸发）。源位全保留（或运算不覆盖），再叠本帧
     * PARTIAL/MODALITY/ts 事实位；雷达单独出帧
     * MODALITY 位保留（并入主帧时才按源描述不传播，
     * 见 perception_merged_stamp_bits）。 */
    {
        const uint32_t radar_dropped = out->dropped_nonfinite;
        const int radar_truncated =
            (out->degraded & PERCEPTION_DEGRADED_TRUNCATED) != 0;
        out->degraded = (uint8_t)(out->degraded |
            perception_degraded_bits_ex(
                radar_dropped, 0, 1, ts_kind, 0,
                radar_truncated));
        out->dropped_nonfinite = radar_dropped;
    }
    return true;
}

/* 发布一帧障碍物（统一入口）：whole-publish lane hint + 序列化 + publish。
 * 常规路径与"LiDAR 掉线、仅雷达"路径共用，避免两处各写一份 hint/序列化逻辑
 * （本仓库已多次因多发点漏字段/漏 hint 栽跟头）。 */
/* refresh_health=0 用于雷达单独出帧（降级）：不刷新 health/心跳，
 * 主模态失效必须在 health 面可见（⑪ R2）。 */
static bool publish_obstacles(ObstacleList* obs_list, bool refresh_health = true) {
    int lm_valid_snap = 0;
    pthread_mutex_lock(&g.lm_mtx);
    /* R11 hint 新鲜度：超 lm_max_age_us 的 lm_valid 不再
     * 盖章（perception_aux_state 单源，未来戳超帽同判
     * 陈旧）；lm_max_age_us=0 表示收到即过期（显式关闭）。 */
    lm_valid_snap = g.lm_valid &&
        perception_aux_state(1, g.lm_wall_us,
                             clock_now_monotonic_wall_us(),
                             g.lm_max_age_us) ==
            PERCEPTION_AUX_FRESH;
    pthread_mutex_unlock(&g.lm_mtx);
    obs_lane_match_hint_apply(obs_list,
        obs_lane_match_hint_from_valid(lm_valid_snap));

    uint8_t obs_buf[sizeof(ObstacleList)];  /* wire = 16 + 128*35; sizeof has alignment pad */
    size_t obs_len = 0;
    if (ObstacleList_serialize(obs_list, obs_buf, &obs_len) == 0 && obs_len > 0 &&
        transport_publish(g.transport, "perception/obstacles", obs_buf,
                          (uint32_t)obs_len) == 0) {
        if (refresh_health) {
            g.last_publish_wall_us = clock_now_monotonic_wall_us();
            /* 心跳 monotonic 与 ③ 的 tick 域对齐，⑪③ 须同批合并（契约 §2） */
            degrade_supervisor_record_heartbeat(
                "perception_node", (int64_t)(g.last_publish_wall_us / 1000));
        } else {
            /* R6：降级帧单独记戳，debug degraded_publishing
             * 显形，不冒充主模态 publishing/health。 */
            g.last_degraded_publish_wall_us = clock_now_monotonic_wall_us();
        }
        return true;
    }
    return false;  /* R9 序列化/发布失败：调用方不计 aux 发布帧账 */
}

/* ⑪ R5 debug 周期独立发布：主循环驱动、与成功发帧解耦，停发期
 * 计数照样可见；R6 publishing=主模态发帧在 health 窗内，
 * degraded_publishing=雷达单独降级帧在 health 窗内（分开显形，
 * 雷达持续出帧时不再误报 publishing 语义含混）。 */
static void publish_debug_if_due(Transport* transport) {
    if (!transport) return;
    uint64_t now_wall_us = clock_now_monotonic_wall_us();
    if (!perception_debug_due(g.last_debug_wall_us, now_wall_us)) return;
    g.last_debug_wall_us = now_wall_us;
    char dbg[512];
    int dn = perception_format_debug_json_ex(
        dbg, sizeof(dbg), "perception", g.frame_id, now_wall_us,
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

/* LiDAR 不可用（无新帧/坏帧/超时）时雷达单独出帧：独立模态新鲜度不依赖
 * LiDAR。只在雷达确有目标时发，避免空列表误清跟踪。返回是否已发帧。 */
static bool try_publish_radar_only(void) {
    ObstacleList radar_only;
    if (!take_new_radar(&radar_only) || radar_only.count == 0) return false;
    radar_only.frame_id = g.frame_id;
    /* 降级标记：雷达 id 命名空间（radar_post 已打）+ 计数/WARN；
     * 不刷新 health/心跳，LiDAR 失效不被掩盖。 */
    if (++g.radar_only_count % 50 == 1)
        LOG_WARN("perception",
                 "radar-only degraded frame (lidar unavailable, count=%u) "
                 "— health not refreshed", g.radar_only_count);
    g.last_obs_list = radar_only;
    g.has_last_obs = 1;
    publish_obstacles(&radar_only, false);
    g.frame_id++;
    return true;
}

/* ── road/geometry 订阅 — 获取车道参数（用于 lane_id 赋值） ──── */
static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) { aux_reject("road/geometry"); return; }  /* R10 空帧同计拒绝 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { aux_reject("road/geometry"); return; }
    /* ⑪ R2+R8 内容有效性：lane_count 须整数/lane_width 在域
     * （单源 perception_road_geometry_ok，2.9 不再静默截断）、
     * oneway 在场须 bool 或数值 0/1，否则整帧无效不置 has_、
     * 不刷新；oneway 缺失回默认 0，不保留旧值被新帧续命
     * （部分帧整表刷新是两席 G4）。空 JSON 不得冒充已到达。 */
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
    g.has_road_geometry = 1;
    pthread_mutex_unlock(&g.aux_mtx);
    cJSON_Delete(root);
}

/* ── 协程任务 ────────────────────────────────────────────────── */

static ClockLockstepSlot g_lockstep = {-1, 0};

class PerceptionTask : public CoroutineTask {
public:
    PerceptionTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport, int lidar_rate_hz) {
        transport_ = transport;
        period_us_ = perception_period_us((double)lidar_rate_hz, 20.0);
    }

protected:
    Task run() override {
        LOG_INFO("perception", "FlowCoro perception started (%ld us period)", period_us_);
        NodePeriodic periodic{"perception", (uint64_t)period_us_};

        while (!should_stop()) {
            /* L3-P2 看门狗心跳只在成功发帧时打（publish_obstacles 内，
             * monotonic 墙钟与 ③ tick 域对齐，波6对账）：断流/坏帧
             * 停发期间循环顶心跳照常会让看门狗看不见感知失效，故
             * 不在此打。 */
            /* 替代 usleep：sleep_us 自动注入 cancel_token_，stop() 可立即唤醒 */
            if (!clock_lockstep_sync(&g_lockstep, 100)) {
                LOG_ERROR("perception", "lock-step sync failed — explicit stop, not running unsynchronized");
                break;
            }
            /* periodic_tick 绝对网格替代相对 sleep_us(period)：感知工作
             * 时间不再累积漂移，miss 计数 + 抖动分位见 NodePeriodic。 */
            co_await periodic.tick();
            if (should_stop()) break;
            publish_debug_if_due(transport_);  /* R5 停发期计数可见 */

            ObstacleList obs_list;
            memset(&obs_list, 0, sizeof(obs_list));
            obs_list.frame_id = g.frame_id;
            /* R6 整帧盖章事实（sensor 分支填充，分支后统一盖章；
             * clusters_to_obstacles 会 memset 清章，故必须后盖）。 */
            uint32_t frame_dropped_nonfinite = 0;
            int frame_ts_kind = PERCEPTION_TS_OK;
            int frame_heading_bad = 0;  /* R13 heading 归一化失败停发 */
            PerceptionAuxFrameMark frame_aux{};  /* R9 标记单源（盖章+计数） */
            /* 打时间戳：Obstacle 是车体系坐标，消费方（monitor/evaluator）要把它
             * 映射回世界系时必须配**同一时刻**的 ego 位姿，否则一个感知周期的滞后
             * 在 20m/s 下就是米级偏移（旧代码留 0 = "无时间信息"）。 */
            obs_list.timestamp_us = clock_now_us();

            if (g.mode == 0) {
                /* ⑪ 新鲜度门：vehicle/state 断流时停发，不拿旧真值配新
                 * 时间戳复读。出口时间戳 = 输入到达时刻。 */
                if (perception_decide_exit(
                        perception_input_fresh(g.last_vehicle_state_wall_us,
                                               clock_now_monotonic_wall_us(),
                                               PERCEPTION_INPUT_MAX_AGE_US),
                        1, 1) != PERCEPTION_PUBLISH) {
                    if (++g.stale_drop_count % 50 == 1) {
                        LOG_WARN("perception",
                                 "ground_truth: vehicle/state stale/never arrived "
                                 "(drops=%u) — not republishing old frame",
                                 g.stale_drop_count);
                    }
                    continue;
                }
                obs_list.timestamp_us = g.last_vehicle_state_us;
                /* ── ground_truth：vehicle/state JSON 直出（默认路径） ──
                 * 这里不再构造"地面环 + 障碍物表面点"的假点云跑 DBSCAN：旧实现那趟
                 * 聚类的结果本来就被这个分支丢弃，只是白烧 CPU，还制造了"感知在算
                 * 点云"的假象。sensor 模式才是真的吃点云（见下面的 else）。 */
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
                int lc = road_fresh ? road.lane_count : 2;
                double lw = road_fresh ? road.lane_width : 3.5;
                for (int i = 0; i < g.n_obs && obs_list.count < 128; i++) {
                    Obstacle* ob = &obs_list.obstacles[obs_list.count++];
                    /* 优先用 flowsim 实体 id（跨帧稳定）；缺失时退回帧内唯一 id。
                     * ⑪ R2：GT 出口打命名空间标记，与真实检测可区分
                     * （低 24 位保留实体 id，跨帧稳定性不变）。 */
                    ob->id = PERCEPTION_ID_NS_GROUND_TRUTH |
                             ((g.obs_id[i] ? g.obs_id[i]
                                           : (uint32_t)(g.frame_id * 100 + (uint32_t)i))
                              & 0x00FFFFFFu);
                    /* 世界坐标 → 车体坐标（Obstacle 约定车体系） */
                    double dx = g.obs_x[i] - g.ego_x;
                    double dy = g.obs_y[i] - g.ego_y;
                    double ch = cos(g.ego_heading), sh = sin(g.ego_heading);
                    ob->x = (float)(dx * ch + dy * sh);
                    ob->y = (float)(-dx * sh + dy * ch);
                    ob->vx = (float)(g.obs_vx[i] * ch + g.obs_vy[i] * sh);
                    ob->vy = (float)(-g.obs_vx[i] * sh + g.obs_vy[i] * ch);
                    ob->type = (ObstacleType)g.obs_type[i];
                    ob->width = (float)g.obs_width[i];
                    ob->length = (float)g.obs_length[i];
                    ob->height = (float)g.obs_height[i];
                    ob->z = (float)(g.obs_z[i] - g.ego_z);
                    {
                        double dh = 0.0;
                        if (!perception_heading_normalize(
                                g.obs_heading[i] - g.ego_heading, &dh)) {
                            frame_heading_bad = 1;
                            break;
                        }
                        ob->heading = (float)dh;
                    }
                    ob->confidence = 1.0f;
                    /* lane_id：从世界系 y 计算（含单向路 side_offset，与 planning/behavior 同源） */
                    const int idx = lane_idx_from_y(
                        g.obs_y[i], lc, lw, 0.0,
                        lane_group_side_offset(lc, lw,
                                               road_fresh ? road.oneway : 0));
                    ob->lane_id = (int8_t)idx;
                }
            } else {
                /* ── sensor：sensor/lidar_points 真点云 → DBSCAN ──
                 * ego 位姿取 sensor/lidar 的定位估计（带噪），没有则退回真值。
                 * 点云本身是传感器系的，不含位姿信息。 */
                /* R7+R8 sensor/lidar 位姿辅助新鲜度：陈旧定位
                 * 估计不得冒充当前位姿，回退真值 ego；陈旧或
                 * 从未到达都置 AUX_STALE 位（真值参与的帧不
                 * 得以完好真实帧下发），计数只数曾到达陈旧。 */
                const AuxLidarSnap lidar = aux_lidar_snapshot();
                const int lidar_fresh = perception_aux_mark_eval(
                    &frame_aux, lidar.has, lidar.wall_us,
                    clock_now_monotonic_wall_us(),
                    PERCEPTION_INPUT_MAX_AGE_US, "sensor/lidar",
                    1, 0, 0, 0);
                const double ego_ref_x = lidar_fresh ? lidar.x : g.ego_x;
                const double ego_ref_y = lidar_fresh ? lidar.y : g.ego_y;

                /* 取本帧点云快照（回调在线程总线线程写，这里加锁只做拷贝） */
                uint32_t seq;
                uint64_t cloud_arrival_us, cloud_arrival_wall_us;
                pthread_mutex_lock(&g.cloud_mtx);
                LidarPointCloud cloud = g.cloud;
                seq = g.cloud_seq;
                cloud_arrival_us = g.cloud_arrival_us;
                cloud_arrival_wall_us = g.cloud_arrival_wall_us;
                pthread_mutex_unlock(&g.cloud_mtx);

                if (seq == g.last_cloud_seq) {
                    /* 没有新点云：多半是 sensor_model 的 lidar_mode 没开，或该节点
                     * 不在这份编排里。此时不能拿旧点云继续发，也不能凭空发障碍物。 */
                    if (++g.no_cloud_warn % 50 == 1) {
                        LOG_WARN("perception",
                                 "sensor mode: no fresh sensor/lidar_points (frame=%u, misses=%u)"
                                 " — check sensor_model params lidar_mode=1",
                                 g.frame_id, g.no_cloud_warn);
                    }
                    try_publish_radar_only();
                    continue;
                }
                g.last_cloud_seq = seq;

                /* ⑪ 新鲜度门：排队过久的点云不发（数据时刻已陈旧）。 */
                if (!perception_input_fresh(cloud_arrival_wall_us,
                                            clock_now_monotonic_wall_us(),
                                            PERCEPTION_INPUT_MAX_AGE_US)) {
                    if (++g.stale_drop_count % 50 == 1) {
                        LOG_WARN("perception",
                                 "sensor: lidar_points arrival stale (drops=%u) — dropping",
                                 g.stale_drop_count);
                    }
                    try_publish_radar_only();
                    continue;
                }

                /* min_range=0.5m：近场盲区（模拟 LiDAR 自车遮挡/自反射）。
                 * 另外当障碍物 AABB 把 ego 原点包住时 ray_aabb_t 会返回
                 * 出射距离（tmax>0）而不是入射距离，那些点也落在这段盲区里。 */
                PerceptionCloudStats cloud_stats;
                uint32_t np = perception_points_from_cloud_ex(
                        &cloud, g.pts, PERCEPTION_MAX_CLOUD_POINTS,
                        g.lidar_max_range_m, /* min_range_m = */ 0.5,
                        &cloud_stats);
                /* ⑪ 坏帧门（R2 部分坏帧）：契约违反、有效点为零但有非有限
                 * 丢弃（障碍点全 NaN+其余量程外）、非有限过半 = 坏帧停发，
                 * 绝不发空帧假清。全量程外（无非有限）/count=0 = 确证空帧。 */
                const int frame_valid = perception_cloud_frame_valid(
                    cloud.count, np, cloud_stats.dropped_nonfinite,
                    cloud_stats.contract_violation);
                if (perception_decide_exit(1, frame_valid, 1) != PERCEPTION_PUBLISH) {
                    if (++g.bad_frame_count % 50 == 1) {
                        LOG_WARN("perception",
                                 "sensor: bad lidar_points frame (count=%u "
                                 "nonfinite=%u bad=%u) — not publishing empty frame",
                                 cloud.count, cloud_stats.dropped_nonfinite,
                                 g.bad_frame_count);
                    }
                    try_publish_radar_only();
                    continue;
                }
                /* ⑪ R3 采样时刻校验：陈旧采样（旧云重放）整帧拒绝，
                 * 不回退到达时刻洗成新鲜帧。 */
                int ts_kind = PERCEPTION_TS_OK;
                const uint64_t cloud_ts_us =
                    perception_resolve_input_timestamp_ex(
                        cloud.timestamp_us, cloud_arrival_us,
                        PERCEPTION_INPUT_MAX_AGE_US, &ts_kind);
                if (cloud_ts_us == 0) {
                    if (++g.stale_drop_count % 50 == 1)
                        LOG_WARN("perception",
                                 "sensor: lidar_points sample stale (drops=%u)"
                                 " — dropping, not restamping",
                                 g.stale_drop_count);
                    try_publish_radar_only();
                    continue;
                }
                if (ts_kind != PERCEPTION_TS_OK) {
                    g.ts_clamp_count++;
                    if (ts_kind == PERCEPTION_TS_MISSING &&
                        perception_warn_due(++g.ts_missing_count))
                        LOG_WARN("perception",
                                 "sensor: lidar_points timestamp missing "
                                 "(ts=0, count=%u) — staleness gate blind, "
                                 "falling back to arrival",
                                 g.ts_missing_count);
                }
                /* 阈值内非有限丢失显形（R3 计数，R4 首发必报+debug 导出）：
                 * 不与完好帧无声同形。 */
                frame_dropped_nonfinite = cloud_stats.dropped_nonfinite;
                frame_ts_kind = ts_kind;
                if (cloud_stats.dropped_nonfinite > 0) {
                    g.dropped_nonfinite_total += cloud_stats.dropped_nonfinite;
                    if (perception_warn_due(++g.dropped_events))
                        LOG_WARN("perception",
                                 "sensor: dropped %u nonfinite point(s) this frame"
                                 " (total=%u) — publishing degraded frame",
                                 cloud_stats.dropped_nonfinite,
                                 g.dropped_nonfinite_total);
                }

                /* 建筑遮挡：producer 的射线只对障碍物 AABB 投射，不含 world/buildings，
                 * 这里对收到的点补一次视线检查（点已在车体系，反变换回世界系做
                 * 线段相交，与旧实现的坐标约定一致）。 */
                if (g.enable_simple_occlusion && !g.buildings.empty() && np > 0) {
                    const double c = cos(g.ego_heading), s = sin(g.ego_heading);
                    uint32_t keep = 0;
                    for (uint32_t i = 0; i < np; i++) {
                        const double rx = g.pts[i].x, ry = g.pts[i].y;
                        const double ox = ego_ref_x + rx * c - ry * s;
                        const double oy = ego_ref_y + rx * s + ry * c;
                        int blocked = 0;
                        for (size_t bi = 0; bi < g.buildings.size(); ++bi) {
                            if (flowsim::segment_intersects_building(
                                    ego_ref_x, ego_ref_y, ox, oy, g.buildings[bi])) {
                                blocked = 1;
                                break;
                            }
                        }
                        if (!blocked) g.pts[keep++] = g.pts[i];
                    }
                    np = keep;
                }


                /* ── DBSCAN 时间预算保护 ── */
                uint64_t t_dbscan_start = clock_now_monotonic_wall_us();

                int n_clusters = dbscan_run(&g.dbscan, g.pts, (int)np);
                if (n_clusters < 0) {
                    /* DBSCAN 失败（参数/OOM）：停发本帧复用上一帧，
                     * 不把 -1 当确证空帧发布（旧实现 clusters=nullptr
                     * 照常 publish 空 ObstacleList，下游当无障碍） */
                    if ((g.frame_id % 100u) == 0)
                        LOG_WARN("perception",
                                 "DBSCAN failed (eps=%.3f pts=%u) — reusing last frame, not publishing empty",
                                 g.dbscan_eps, np);
                    g.frame_id++;
                    continue;
                }
                if ((g.dbscan.clusters_truncated > 0 ||
                     g.dbscan.dropped_nonfinite > 0) &&
                    (g.frame_id % 100u) == 0) {
                    LOG_WARN("perception",
                             "DBSCAN degraded: truncated=%d dropped_nonfinite=%d clusters=%d",
                             g.dbscan.clusters_truncated,
                             g.dbscan.dropped_nonfinite, n_clusters);
                }

                uint64_t t_dbscan_end = clock_now_monotonic_wall_us();
                long dbscan_us = (long)(t_dbscan_end - t_dbscan_start);
                long budget_warn_us = (long)(period_us_ * 8 / 10);

                if (dbscan_us > period_us_) {
                    g.overrun_count++;
                    LOG_WARN("perception",
                             "DBSCAN overrun #%u: %ldus > period %ldus (pts=%u) — dropping frame (not reusing last)",
                             g.overrun_count, dbscan_us, period_us_, np);
                    try_publish_radar_only();
                    continue;
                } else if (dbscan_us > budget_warn_us) {
                    LOG_WARN("perception",
                             "DBSCAN budget warning: %ldus > 80%% of period %ldus (pts=%u)",
                             dbscan_us, period_us_, np);
                }

                /* 聚类在实例内连续存放，dbscan_get_cluster(0) 即数组首地址 */
                const ClusterBounds* clusters = (n_clusters > 0)
                                              ? dbscan_get_cluster(&g.dbscan, 0)
                                              : nullptr;
                PerceptionFramePose pose;
                pose.frame_id    = g.frame_id;
                pose.ego_y       = ego_ref_y;
                pose.ego_heading = g.ego_heading;
                const AuxRoadSnap road = aux_road_snapshot();
                const int road_fresh = perception_aux_mark_eval(
                    &frame_aux, road.has, road.wall_us,
                    clock_now_monotonic_wall_us(),
                    PERCEPTION_AUX_STATIC_MAX_AGE_US, "road/geometry",
                    0, g.expect_road_geometry, g.started_wall_us,
                    PERCEPTION_AUX_STATIC_EXPECT_GRACE_US);
                pose.lane_count  = road_fresh ? road.lane_count : 2;
                pose.lane_width  = road_fresh ? road.lane_width : 3.5;
                pose.road_oneway = road_fresh ? road.oneway : 0;
                pose.ego_z       = lidar_fresh ? lidar.z : g.ego_z;
                pose.lidar_mount_height_m = g.lidar_height_m;
                pose.timestamp_us = cloud_ts_us;  /* R3 已校验采样时刻 */
                /* 速度由 object_tracker 节点通过 KF 跟踪提供
                 * （ALGORITHM_REFACTOR_PLAN §4：移除 ground truth 速度匹配）。 */
                perception_clusters_to_obstacles(clusters, n_clusters, &pose, &obs_list);
            }

            if (frame_heading_bad) {
                if (++g.bad_frame_count % 50 == 1)
                    LOG_WARN("perception",
                             "heading normalize failed (bad=%u) "
                             "— not publishing", g.bad_frame_count);
                continue;
            }
            /* R13/R17 sensor 聚类盖章位在
             * clusters_to_obstacles 内置（TRUNCATED/
             * AUX_STALE/PARTIAL_DROP + 簇丢弃账），
             * 盖章整表重写前先摘出合并——只摘
             * TRUNCATED 时几何超域/pose 不可用的
             * AUX 位被整表重写覆盖、显形只在直调面
             * 成立（R16 架构席实锤）。GT 分支 obs_list
             * memset 后 degraded/dropped 恒 0，摘位
             * 无副作用。 */
            const uint32_t cluster_bits = obs_list.degraded;
            const uint32_t cluster_dropped =
                obs_list.dropped_nonfinite;
            const int frame_truncated =
                (cluster_bits & PERCEPTION_DEGRADED_TRUNCATED) != 0;
            if (frame_truncated) {
                g.truncated_total++;
                if (perception_warn_due(++g.truncated_events))
                    LOG_WARN("perception",
                             "cluster truncation over capacity "
                             "(events=%u) — publishing partial frame",
                             g.truncated_events);
            }
            /* R6 整帧盖章（契约 §8）：GT=假源位+source 显形，
             * sensor 按本帧丢点/ts 事实组装 degraded 位。 */
            if (g.mode == 0) {
                obs_list.source = (uint8_t)PERCEPTION_SOURCE_GROUND_TRUTH;
                obs_list.degraded = (uint8_t)(cluster_bits |
                    perception_degraded_bits_ex(
                        cluster_dropped, 1, 0, PERCEPTION_TS_OK,
                        frame_aux.stamp, frame_truncated));
                obs_list.dropped_nonfinite = cluster_dropped;
            } else {
                obs_list.source = (uint8_t)PERCEPTION_SOURCE_LIDAR_DBSCAN;
                /* 簇丢弃账与点云丢弃账饱和合并，位与账
                 * 一致（PARTIAL 位在账必 >=1）。 */
                const uint32_t total_dropped =
                    cluster_dropped >
                            UINT32_MAX - frame_dropped_nonfinite
                        ? UINT32_MAX
                        : frame_dropped_nonfinite + cluster_dropped;
                obs_list.degraded = (uint8_t)(cluster_bits |
                    perception_degraded_bits_ex(
                        total_dropped, 0, 0, frame_ts_kind,
                        frame_aux.stamp, frame_truncated));
                obs_list.dropped_nonfinite = total_dropped;
            }

            /* 方向一：雷达冗余并入（enable_radar_fusion 默认 0 → 零行为变化）。
             * 按车体系距离去重：与已有 LiDAR/视觉目标重合的雷达点不再追加，
             * 保证"多一个模态"不会把一个物理目标变成两个障碍物。 */
            ObstacleList radar_obs;
            if (take_new_radar(&radar_obs)) {
                const uint32_t added = radar_merge_into_obstacles(
                    &radar_obs, &obs_list, g.radar_dedupe_radius_m);
                g.radar_merged_total += added;
                /* R6/R16：雷达并入不改主帧 source；盖章位
                 * 全位合并传播在 radar_merge_into_obstacles
                 * 内单源完成（含 TS/FAKE/AUX/MODALITY，
                 * 不以 added>0 为条件），此处不再手抄
                 * TS 一位特例分叉。 */
                if ((obs_list.degraded & PERCEPTION_DEGRADED_TRUNCATED) &&
                    !frame_truncated) {
                    g.truncated_total++;
                    if (perception_warn_due(++g.truncated_events))
                        LOG_WARN("perception",
                                 "radar merge truncated over capacity "
                                 "(events=%u) — partial frame",
                                 g.truncated_events);
                }
                if (added > 0 && (g.frame_id % 100u) == 0) {
                    LOG_INFO("perception",
                             "radar redundancy: +%u target(s) (total=%u, list=%u)",
                             added, g.radar_merged_total, obs_list.count);
                }
            }

            g.last_obs_list = obs_list;
            g.has_last_obs  = 1;

            /* D2-07 Prefer A: whole-publish hint from latest lane_match.valid.
             * 方向一：雷达目标也走同一入口，保持"整帧统一 hint"语义。 */
            if (publish_obstacles(&obs_list))
                aux_count_published(&frame_aux);  /* R9 发布成功才计数 */

            g.frame_id++;
        }

        periodic.log_summary();
        LOG_INFO("perception", "FlowCoro perception stopped (%u frames)", g.frame_id);
    }

private:
    Transport* transport_;
    long       period_us_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 perception_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(PerceptionTask, perception)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = { "vehicle/state", "sensor/lidar", "sensor/lidar_points",
                                   "road/geometry",
                                   TOPIC_LOCALIZATION_LANE_MATCH,  /* D2-07 Prefer A */
                                   "sensor/radar",                 /* 方向一：冗余模态 */
                                   nullptr };
static const char* s_outputs[] = { "perception/obstacles", nullptr };

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾 */

static int perception_init(MessageBus* bus, Transport* transport,
                           DiscoveryManager* discovery, Scheduler* scheduler,
                           const char* params_json) {
    /* 清零并重新初始化 */
    g.ego_x = g.ego_y = g.ego_z = g.ego_heading = g.ego_speed = 0.0;
    g.n_obs = 0;
    g.frame_id = 0;
    g.has_last_obs = 0;
    g.overrun_count = 0;
    g.dbscan_eps = 2.0;
    g.dbscan_min_pts = 4;
    g.lidar_rate_hz = 20;
    g.lidar_fov_deg = 120.0;
    g.lidar_max_range_m = 60.0;
    g.obs_noise_std_m = 0.08;
    g.enable_simple_occlusion = 1;
    g.mode         = 0;       /* 默认 ground_truth 模式 — 从 vehicle/state 读障碍物 */
    g.enable_radar_fusion = 0;   /* 方向一：默认不并入雷达（行为零变化） */
    g.radar_max_range_m = 200.0;
    g.radar_dedupe_radius_m = 2.5f;
    g.radar_seq = 0;
    g.last_radar_seq = 0;
    g.radar_bad = 0;
    g.radar_merged_total = 0;
    g.has_lidar    = 0;
    g.lidar_wall_us = 0;
    g.has_road_geometry = 0;
    g.road_geometry_wall_us = 0;
    g.lane_count = 2;
    g.lane_width = 3.5;
    g.road_oneway = 0;
    g.aux_stale_count = 0;
    __atomic_store_n(&g.aux_reject_count, 0u, __ATOMIC_RELAXED);
    g.aux_never_count = 0;
    g.expect_road_geometry = 1;  /* R9 默认期望，params 可声明合法缺席 */
    g.lid_x = g.lid_y = g.lid_z = 0.0;
    g.lidar_height_m = 1.8;
    g.cloud_seq = 0;
    g.last_cloud_seq = 0;
    g.cloud_bad = 0;
    g.no_cloud_warn = 0;
    g.cloud_arrival_us = 0;
    g.last_vehicle_state_us = 0;
    g.last_publish_wall_us = 0;
    g.last_degraded_publish_wall_us = 0;
    g.bad_frame_count = 0;
    g.ts_clamp_count = 0;
    g.ts_missing_count = 0;
    g.dropped_nonfinite_total = 0;
    g.dropped_events = 0;
    g.stale_drop_count = 0;
    g.last_debug_wall_us = 0;
    g.invalid_slot_count = 0;
    g.truncated_total = 0;
    g.truncated_events = 0;
    g.started_wall_us = clock_now_monotonic_wall_us();
    g.transport    = transport;
    g.discovery    = discovery;
    g.scheduler    = scheduler;

    /* R11 params 入口（契约 §11）：已知键表 + 类型/量程
     * 严格，解析失败/拼错键/写错形态 init 失败点名，
     * 不静默回默认。仓内 pipeline 已传的 frequency_hz/
     * dbscan_min_pts/lm_max_age_us 本轮真接线（旧口径
     * 静默忽略，配置与实际行为分叉）。 */
    g.lm_valid = 0;
    g.lm_wall_us = 0;
    g.lm_max_age_us = 1000000;
    {
        static const char* const kKnown[] = {
            "frequency_hz", "dbscan_eps", "dbscan_min_pts",
            "lidar_rate_hz", "lidar_fov_deg", "lidar_max_range_m",
            "obs_noise_std_m", "lidar_height_m",
            "enable_simple_occlusion", "mode",
            "expect_road_geometry", "enable_radar_fusion",
            "radar_max_range_m", "radar_dedupe_radius_m",
            "lm_max_age_us",
        };
        cJSON* p = NULL;
        if (!parse_params_object(params_json, kKnown,
                                 sizeof(kKnown) / sizeof(kKnown[0]),
                                 &p))
            return -1;
        if (p) {
            double v = 0.0;
            int ok = 1;
            /* frequency_hz 与 lidar_rate_hz 同为发布周期：
             * 只给其一以它为准，两者都给须一致（仓内
             * pipeline 给 frequency_hz=10，旧口径忽略后
             * 实际 20Hz 与配置分叉）。 */
            const int has_freq =
                cJSON_GetObjectItemCaseSensitive(p, "frequency_hz") != NULL;
            const int has_rate =
                cJSON_GetObjectItemCaseSensitive(p, "lidar_rate_hz") != NULL;
            double freq = 0.0, rate = 0.0;
            ok = ok && parse_number_param(p, "frequency_hz",
                                          PERCEPTION_FREQ_MIN_HZ,
                                          PERCEPTION_FREQ_MAX_HZ,
                                          0, 1, &freq);
            ok = ok && parse_number_param(p, "lidar_rate_hz",
                                          PERCEPTION_FREQ_MIN_HZ,
                                          PERCEPTION_FREQ_MAX_HZ,
                                          0, 1, &rate);
            if (ok && has_freq && has_rate && freq != rate) {
                LOG_ERROR("perception",
                          "frequency_hz (%g) != lidar_rate_hz (%g)",
                          freq, rate);
                ok = 0;
            }
            if (ok && (has_freq || has_rate))
                g.lidar_rate_hz = (int)(has_rate ? rate : freq);
            ok = ok && parse_number_param(p, "dbscan_eps", 0.01,
                                          20.0, 0, 0, &g.dbscan_eps);
            v = g.dbscan_min_pts;
            if (ok && parse_number_param(p, "dbscan_min_pts", 0.0,
                                         128.0, 1, 1, &v))
                g.dbscan_min_pts = (int)v;
            else ok = 0;
            ok = ok && parse_number_param(p, "lidar_fov_deg", 1.0,
                                          360.0, 0, 0,
                                          &g.lidar_fov_deg);
            /* R12 range 量级下界：max_range 极小正数把全部
             * 量测判量程外发确证空帧，与写错同形。 */
            ok = ok && parse_number_param(p, "lidar_max_range_m",
                                          1.0, 1000.0, 0, 0,
                                          &g.lidar_max_range_m);
            ok = ok && parse_number_param(p, "obs_noise_std_m",
                                          0.0, 10.0, 0, 0,
                                          &g.obs_noise_std_m);
            ok = ok && parse_number_param(p, "lidar_height_m",
                                          0.0, 10.0, 0, 0,
                                          &g.lidar_height_m);
            ok = ok && parse_bool_param(p, "enable_simple_occlusion",
                                        &g.enable_simple_occlusion);
            /* mode 枚举严格：写错回 ground_truth 是假源
             * 洗白面（sensor 意图丢失发真值帧）。 */
            cJSON* jm = cJSON_GetObjectItemCaseSensitive(p, "mode");
            if (ok && jm) {
                if (cJSON_IsString(jm) && jm->valuestring &&
                    strcmp(jm->valuestring, "sensor") == 0)
                    g.mode = 1;
                else if (cJSON_IsString(jm) && jm->valuestring &&
                         strcmp(jm->valuestring,
                                "ground_truth") == 0)
                    g.mode = 0;
                else {
                    LOG_ERROR("perception",
                              "mode must be \"sensor\" or "
                              "\"ground_truth\"");
                    ok = 0;
                }
            }
            if (ok && !parse_expect_param(p, "expect_road_geometry",
                                          0,
                                          &g.expect_road_geometry)) {
                LOG_ERROR("perception",
                          "expect_road_geometry must be bool or 0/1");
                ok = 0;
            }
            ok = ok && parse_bool_param(p, "enable_radar_fusion",
                                        &g.enable_radar_fusion);
            ok = ok && parse_number_param(p, "radar_max_range_m",
                                          1.0, 2000.0, 0, 0,
                                          &g.radar_max_range_m);
            double dedupe = g.radar_dedupe_radius_m;
            ok = ok && parse_number_param(p, "radar_dedupe_radius_m",
                                          0.0, 50.0, 0, 0, &dedupe);
            if (ok) g.radar_dedupe_radius_m = (float)dedupe;
            double lm_age = (double)g.lm_max_age_us;
            ok = ok && parse_number_param(p, "lm_max_age_us", 0.0,
                                          60000000.0, 0, 1, &lm_age);
            if (ok) g.lm_max_age_us = (uint64_t)lm_age;
            cJSON_Delete(p);
            if (!ok) return -1;
        }
    }

    /* eps 参数门：配错在 init 显式失败，不等每帧 dbscan -1
     * 被当空帧（与 dbscan_run 量程 [1e-3,1000] 同口径） */
    if (!isfinite(g.dbscan_eps) || g.dbscan_eps < 1e-3 ||
        g.dbscan_eps > 1000.0 || g.dbscan_min_pts < 1) {
        LOG_ERROR("perception", "invalid dbscan params eps=%.3f min_pts=%d",
                  g.dbscan_eps, g.dbscan_min_pts);
        return -1;
    }
    /* Fixed seed for reproducibility — flowsim_node drives deterministic time */
    srand(42u);
    dbscan_init(&g.dbscan, (float)g.dbscan_eps, g.dbscan_min_pts);
    if (g.mode == 1) {
        /* 真点云只有障碍物命中点、没有地面回波（producer 侧 elevation 固定 0），
         * RANSAC 会拟合出 z=0 平面并把整帧当内点清掉 → 0 聚类。详见
         * src/algorithms/dbscan_cluster.h 的 dbscan_set_ground_mode 与
         * tests/test_adas_nodes_logic.c 的回归用例。 */
        dbscan_set_ground_mode(&g.dbscan, GROUND_REMOVE_NONE);
    } else {
        dbscan_set_ransac(&g.dbscan, 100, 0.2f, 0.3f);
    }

    transport_subscribe(transport, "vehicle/state", on_vehicle_state, nullptr);
    /* sensor 模式额外消费 sensor/lidar（ground_truth 模式下订阅无害，仅更新 has_lidar） */
    transport_subscribe(transport, "sensor/lidar", on_sensor_lidar, nullptr);
    /* 真点云：sensor 模式下障碍物的唯一来源 */
    transport_subscribe(transport, TOPIC_SENSOR_LIDAR_POINTS, on_lidar_points, nullptr);
    /* 订阅 road/geometry 获取车道参数（用于 Obstacle.lane_id 赋值） */
    transport_subscribe(transport, "road/geometry", on_road_geometry, nullptr);
    /* 订阅 OSM 建筑（静态，init 时发布一次），供视线遮挡 */
    transport_subscribe(transport, TOPIC_WORLD_BUILDINGS, on_world_buildings, nullptr);
    /* D2-07 Prefer A: subscribe lane_match for obs_lane_match_hint (soft). */
    transport_subscribe(transport, TOPIC_LOCALIZATION_LANE_MATCH, on_lane_match, nullptr);
    /* 方向一：雷达冗余（enable_radar_fusion=0 时回调直接 return，零开销） */
    transport_subscribe(transport, "sensor/radar", on_sensor_radar, nullptr);

    discovery_advertise(discovery, "vehicle/state",         0x1C0E5A7Eu, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, "sensor/lidar",          LIDARFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_SENSOR_LIDAR_POINTS, LIDARPOINTCLOUD_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "road/geometry",         0x80AD5C12u, CAP_SUBSCRIBER,  0);
    discovery_advertise(discovery, TOPIC_LOCALIZATION_LANE_MATCH, 0u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/radar", RADARFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "perception/obstacles",  OBSTACLELIST_TYPE_ID, CAP_PUBLISHER, 20.0);

    transport_advertise(transport, "perception/obstacles", OBSTACLELIST_TYPE_ID);
    transport_advertise(transport, "perception/debug", 0u);  /* R4 JSON 计数 */

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "perception");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = perception_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("perception", "perception_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport, g.lidar_rate_hz);
    if (!clock_lockstep_init(&g_lockstep)) {
        LOG_ERROR("perception", "lock-step register failed — refusing to run unsynchronized");
        return -1;
    }
    s_plugin.taskbase = perception_get_base(g.task_wrapper);

    LOG_INFO("perception", "initialized (FlowCoro, mode=%s, DBSCAN eps=%.1f pts=%d, LiDAR %dHz FOV=%.0fdeg range=%.0fm occ=%d)",
             g.mode == 1 ? "sensor" : "ground_truth",
             g.dbscan_eps, g.dbscan_min_pts, g.lidar_rate_hz, g.lidar_fov_deg,
             g.lidar_max_range_m, g.enable_simple_occlusion);
    return 0;
}

static int perception_start(void) {
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) LOG_WARN("perception", "node_start_managed failed: %d", rc);
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("perception", "started (managed mode)");
    return 0;
}

static void perception_stop(void) {
    clock_lockstep_deinit(&g_lockstep);
    if (g.task_wrapper) {
        perception_stop(&g.task_wrapper->base);
    }
}

static void perception_cleanup(void) {
    if (g.task_wrapper) {
        perception_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    LOG_INFO("perception", "cleanup done");
}

static int perception_health(void) {
    /* ⑪ health 改真：最近成功发帧距今，断流/坏帧持续停发即 -1。 */
    return perception_health_from_last_publish(g.last_publish_wall_us,
                                               g.started_wall_us,
                                               clock_now_monotonic_wall_us());
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "perception",
    "1.0.0",
    "LiDAR/GPS/Camera simulation + DBSCAN clustering [FlowCoro]",
    s_inputs,
    s_outputs,
    perception_init,
    perception_start,
    perception_stop,
    perception_cleanup,
    perception_health,
    nullptr,  /* taskbase: 在 init() 中通过 perception_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
