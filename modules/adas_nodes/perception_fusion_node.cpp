/**
 * perception_fusion_node.cpp — 感知融合节点 (FlowCoro 协程版)
 *
 * 从 perception_fusion_node.c 迁移而来，参照 fusion_node.cpp 范本：
 *   - CoroutineTask 替代 pthread_create(fusion_thread) + 手写 usleep 轮询
 *   - MessageBuffer + message_buffer_latest 替代手写 a_list/b_list + mutex + max_age
 *   - co_await select_for({a,b}, period_us) 替代 usleep(period_us) 定时轮询
 *   - cJSON 替代手写 parse_double/parse_int/parse_string（CLAUDE.md 规范唯一合法入口）
 *
 * 保留不动：fuse_obstacles() / associate_and_track() 业务算法（与执行模型无关）。
 *
 * select_for 超时语义 vs 旧 usleep 等价性（迁移风险点，已核对）：
 *   旧 usleep(period) 是固定 period 节奏；新 select_for(period) 是"有数据即醒、
 *   无数据 period 超时醒"。对 perception_fusion 更合理：有数据时融合延迟最低，
 *   无数据时每 period 超时醒一次（与旧 usleep 等价）。不做额外节流，与范本
 *   fusion_node.cpp 一致。
 *
 * 链路:
 *   lidar_driver   ──▶ perception/obstacles_lidar  ─┐
 *   stereo_vision  ──▶ perception/obstacles_stereo ─┼──▶ [本节点] ──▶ perception/obstacles
 *                                                    │              (持久ID + vx/vy)
 * 算法:
 *   Stage 1 — 空间去重合并（fuse_obstacles）: 两路 ObstacleList → 按距离去重合并
 *   Stage 2 — 跨帧时序追踪（associate_and_track）: 最近邻关联 → 持久 ID + 差分速度
 *
 * 编译依赖: adas_msgs_gen.h (ObstacleList 反序列化/序列化)，随构建生成。
 */

#include "node_plugin.h"
#include "adas_msgs_gen.h"
#include "perception_fusion_core.h"
#include "topic_registry.h"   /* TOPIC_LOCALIZATION_LANE_MATCH（lane_match topic 契约名）*/
#include "transport.h"
#include "discovery.h"
#include "coroutine_task.h"
#include "fusion.h"        /* MessageBuffer: 替代手写 a_list/b_list + mutex */
#include "clock_service.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "hungarian_tracker.h"
#include "fusion_lane_hint.h"
#include "content_range_gate.h" /* 量程单源（⑫ R4/R5） */   /* D2-07: lane_match hint 纯算法（cache + compute_hint + apply_hint）*/
#include <cjson/cJSON.h>

#include <atomic>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>           /* D2-07: LaneMatchCache pthread_mutex 保护 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {

/* ── Phase 2: 跨帧追踪 track（M2 升级至 64 槽） ─────────────────── */
#define PF_MAX_TRACKS 64

typedef struct {
    int      id;              /* 持久 track ID（单调递增） */
    int      active;          /* 此槽位是否在使用 */
    double   x, y, z;         /* 当前位置（车体坐标系） */
    double   vx, vy;          /* EMA 平滑速度 (m/s) */
    double   width, length, height; /* 尺寸 */
    float    heading;         /* 相对航向角 (rad) */
    int8_t   type;            /* ObstacleType */
    float    confidence;
    uint64_t last_update_us;  /* 上次关联时间戳 */
    int      age;             /* 总存活帧数 */
    int      missed;          /* 连续未匹配帧数 */
    int      extrapolated;    /* 是否处于外推模式(超出传感器覆盖) */
    int      extrap_frames;   /* 连续外推帧数 */
} Track;

/* ── 节点状态 ─────────────────────────────────────────────── */

struct PerceptionFusionContext {
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct perception_fusion_Wrapper* task_wrapper{nullptr};

    /* 两路输入 topic 名（可配） */
    char input_a_topic[64];   /* 默认 perception/obstacles_lidar */
    char input_b_topic[64];   /* 默认 perception/obstacles_stereo */
    char output_topic[64];    /* 默认 perception/obstacles */

    /* 融合参数 */
    double merge_dist{1.0};        /* 去重距离阈值 (m) */
    int    publish_hz{10};         /* 发布频率 */
    int    max_age_ms{500};        /* 输入最大新鲜期 (ms)，超期视为失效 */
    int    enabled{1};

    /* 时序追踪参数 */
    double track_assoc_dist{3.0};  /* 最近邻关联距离阈值 (m) */
    int    track_max_missed{3};    /* 连续未匹配帧数上限 */
    double track_ema_alpha{0.3};   /* 速度 EMA 平滑因子 (0-1) */
    int    tracking_enabled{1};

    /* 远距外推参数 */
    int    far_enabled{1};
    int    far_persist_frames{5};
    double far_max_range{30.0};
    double far_conf_decay{0.85};

    /* Track 池 */
    Track  tracks[PF_MAX_TRACKS];
    int    track_count{0};
    int    next_track_id{1};       /* ID 从 1 开始,0 保留 */

    /* 两路输入缓冲：复用 core/fusion.c 的 MessageBuffer（与 fusion_node.cpp 一致） */
    MessageBuffer* a_buf{nullptr};
    MessageBuffer* b_buf{nullptr};

    /* 统计 */
    uint64_t frames_in_a{0};
    uint64_t frames_in_b{0};
    uint64_t frames_out{0};
    uint64_t merges_done{0};
    uint64_t tracks_created{0};
    uint64_t tracks_matched{0};
    uint64_t tracks_killed{0};
    /* ⑫ R5 陈旧/内容门统计与 health 状态 */
    uint64_t invalid_frames{0};
    uint64_t invalid_obstacles{0};
    uint64_t stale_clears{0};
    std::atomic<uint64_t> init_wall_us{0};
    std::atomic<uint64_t> last_fresh_wall_us{0};

    /* ── D2-07: lane_match hint ───────────────────────────────
     *
     * 订阅 `localization/lane_match` 后，把最新 ego 车道信息 cache 到
     * lm_cache；融合主循环在 publish 前调 check_freshness + apply_hint，
     * 给每个 obs.obs_lane_match_hint 字段打 metadata。
     *
     * 线程模型：
     *   - on_lane_match 回调（transport 线程）：lm_mutex 保护下写
     *     {valid, lane_width, llt_offset, stamp_us}
     *   - 主协程：lm_mutex 保护下读 + 独占写 fresh 标志（已锁住，
     *     不与回调并发）。apply_hint 用本地 snapshot，避免长持锁。
     *
     * 默认 cache.valid = false（向后兼容：M2 时期没 lane_match 输入
     * 时 fusion 必须仍工作，所有 hint=false → 不影响既有消费方）。 */
    LaneMatchCache  lm_cache{};          /* 默认 valid=false → compute_hint → false */
    pthread_mutex_t lm_mutex{};          /* PTHREAD_MUTEX_INITIALIZER for static init */
    uint64_t        lm_max_age_us{1000000ULL};  /* 默认 1s 过期：flowsim 10Hz × 6 个 60Hz fusion 周期 */
    uint64_t        lm_frames_in{0};     /* 统计：收到 lane_match 消息数 */

    };

PerceptionFusionContext g;

/* ── 订阅回调：仅 push 到 MessageBuffer（与 fusion_node.cpp 一致） ──
 * 反序列化推迟到协程体做，避免在 transport 回调线程里做重活。 */

static void on_input_a(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0 || !g.enabled) return;
    if (message_buffer_push(g.a_buf, msg) == 0) g.frames_in_a++;
}

static void on_input_b(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0 || !g.enabled) return;
    if (message_buffer_push(g.b_buf, msg) == 0) g.frames_in_b++;
}

/* ── D2-07: lane_match 回调（cJSON → LaneMatchCache） ──────────
 *
 * cJSON payload 格式（flowsim_node.cpp publish_lane_match，M2 5 字段
 * + M3 5 字段；旧 payload 缺 M3 字段时 cache 自动 invalid → hint 全 false）：
 *   { ll..., valid, curvature, lane_width, left_lanelet_id, right_lanelet_id, flags, ... }
 *
 * 仅取 hint 计算需要的 3 个字段：valid / lane_width / llt_offset。
 * 字段缺失 → 防御性 cache.valid = false（**不**报错，spec §6.1 兼容旧 payload）。
 *
 * 线程：transport 回调线程 → pthread_mutex 保护 cache 写入。 */
static void on_lane_match(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0 || !g.enabled) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) {
        /* payload 不是合法 JSON → 静默忽略（spec §6.1 兼容旧/异常 payload） */
        return;
    }

    bool     valid      = false;
    double   lane_width = 0.0;
    double   llt_offset = 0.0;
    uint64_t stamp_us   = msg->timestamp_us;  /* 用 transport 头时间戳作 cache 时戳 */

    cJSON* j;
    if ((j = cJSON_GetObjectItem(root, "valid")) && cJSON_IsNumber(j)) {
        valid = (j->valueint != 0);
    }
    if ((j = cJSON_GetObjectItem(root, "lane_width")) && cJSON_IsNumber(j)) {
        lane_width = j->valuedouble;
    }
    if ((j = cJSON_GetObjectItem(root, "llt_offset")) && cJSON_IsNumber(j)) {
        llt_offset = j->valuedouble;
    }
    cJSON_Delete(root);

    /* 防御：lane_width 非法（≤0 或 NaN） → cache 失效。spec 不强制，但
     * 否则 compute_hint 会算 abs_lat < 3.0*0 = false（无害），但保留
     * valid=true 会误导 planning（以为"有 lane_match 但 lane 不可信"
     * 与 "没收到 lane_match" 应一致）。 */
    if (!valid || !(lane_width > 0.0) || !isfinite(lane_width) ||
        !isfinite(llt_offset)) {
        valid = false;
    }

    pthread_mutex_lock(&g.lm_mutex);
    g.lm_cache.valid      = valid;
    g.lm_cache.lane_width = valid ? lane_width : 0.0;
    g.lm_cache.llt_offset = llt_offset;
    g.lm_cache.stamp_us   = stamp_us;
    g.lm_cache.fresh      = false;  /* fresh 由主协程 check_freshness 设；此处重置 */
    g.lm_frames_in++;
    pthread_mutex_unlock(&g.lm_mutex);
}

/* ── 融合核心：两路 ObstacleList → 去重合并（原样保留，操作 g.merges_done） ──
 *
 * 算法:
 *   1. 收集两路障碍物到 pool（最多 16）
 *   2. 按前向距离 x 升序排序（近的优先保留）
 *   3. 遍历 pool，对每个障碍物检查是否与已选集合中任一障碍物距离 < merge_dist:
 *      - 是 → 合并（位置取置信度高的，尺寸取大的，置信度取大的），不新增
 *      - 否 → 加入已选集合（最多 8 个）
 *   4. id 重新编号 0..n-1
 */
static void fuse_obstacles(const ObstacleList* a, const ObstacleList* b,
                           double merge_dist, ObstacleList* out) {
    g.merges_done += (uint64_t)pf_fuse_obstacles(a, b, merge_dist, out);
}

/* ── 跨帧时序追踪（原样保留，操作 g.tracks/g.track_*） ──────
 *
 * 对 fuse_obstacles 产出的空间去重检测列表做最近邻跨帧关联:
 *   1. 每个检测找最近的活跃 track（Euclidean ≤ assoc_dist）
 *   2. 匹配成功 → 差分测速 + EMA 平滑,更新 track 位置/尺寸
 *   3. 未匹配 detection → 新建 track (vx=vy=0, 首帧无速度)
 *   4. 本轮未关联的 track → missed++, 超过 max_missed 则删除
 *   5. 按 x 排序输出活跃 track → ObstacleList
 */

static void associate_and_track(const ObstacleList* detections,
                                 uint64_t now_us, ObstacleList* out) {
    int nd = (int)detections->count;
    if (nd > PF_MAX_TRACKS) nd = PF_MAX_TRACKS;
    int matched_det[PF_MAX_TRACKS] = {0};  /* detection i 是否已关联到 track */
    int matched_trk[PF_MAX_TRACKS] = {0};  /* track j 本轮是否已关联 */

    /* 收集当前活跃 track 索引 */
    int active_trks[PF_MAX_TRACKS];
    int n_active = 0;
    for (int j = 0; j < PF_MAX_TRACKS; j++) {
        if (g.tracks[j].active) {
            active_trks[n_active++] = j;
        }
    }

    /* ── Pass 1: Kuhn-Munkres 匈牙利算法最优二分图关联 ──────────── */
    if (n_active > 0 && nd > 0) {
        double cost[HUNGARIAN_TRACKER_MAX][HUNGARIAN_TRACKER_MAX];
        for (int r = 0; r < n_active; r++) {
            int j = active_trks[r];
            for (int c = 0; c < nd; c++) {
                const Obstacle* d = &detections->obstacles[c];
                if (fabs((double)d->z - g.tracks[j].z) > 2.2) {
                    cost[r][c] = 1e6;  /* 高程隔离：|dz| > 2.2m 不允许关联 */
                    continue;
                }
                double dx = (double)d->x - g.tracks[j].x;
                double dy = (double)d->y - g.tracks[j].y;
                cost[r][c] = sqrt(dx * dx + dy * dy);
            }
        }

        int row_match[HUNGARIAN_TRACKER_MAX];
        hungarian_solve(n_active, nd, cost, g.track_assoc_dist, row_match);

        for (int r = 0; r < n_active; r++) {
            int c = row_match[r];
            if (c >= 0 && c < nd && cost[r][c] < 1e5) {
                int best_j = active_trks[r];
                const Obstacle* d = &detections->obstacles[c];
                Track* t = &g.tracks[best_j];
                uint64_t dt_us = now_us - t->last_update_us;
                double dt_s = (dt_us > 0) ? (double)dt_us / 1000000.0 : 0.1;

                /* 差分测速 */
                double raw_vx = (dt_s > 1e-6) ? ((double)d->x - t->x) / dt_s : 0.0;
                double raw_vy = (dt_s > 1e-6) ? ((double)d->y - t->y) / dt_s : 0.0;

                /* EMA 平滑 */
                double a = g.track_ema_alpha;
                t->vx = a * raw_vx + (1.0 - a) * t->vx;
                t->vy = a * raw_vy + (1.0 - a) * t->vy;

                t->x = (double)d->x;
                t->y = (double)d->y;
                t->z = (double)d->z;
                t->width   = (double)d->width;
                t->length  = (double)d->length;
                t->height  = (d->height > 0.05f) ? (double)d->height : t->height;
                t->heading = d->heading;
                t->type    = d->type;
                t->confidence    = d->confidence;
                t->last_update_us = now_us;
                t->age++;
                t->missed = 0;

                matched_det[c] = 1;
                matched_trk[best_j] = 1;
                g.tracks_matched++;
            }
        }
    }

    /* ── Pass 2: 未匹配的 detection → 新建 track ───────── */
    for (int i = 0; i < nd; i++) {
        if (matched_det[i]) continue;

        /* 找空闲槽位 */
        int slot = -1;
        for (int j = 0; j < PF_MAX_TRACKS; j++) {
            if (!g.tracks[j].active) { slot = j; break; }
        }
        if (slot < 0) continue;  /* track 池满，丢弃 */

        const Obstacle* d = &detections->obstacles[i];
        Track* t = &g.tracks[slot];
        memset(t, 0, sizeof(*t));
        t->id   = g.next_track_id++;
        t->active = 1;
        t->x = (double)d->x;
        t->y = (double)d->y;
        t->z = (double)d->z;
        t->vx = 0.0;  /* 首帧无速度估计 */
        t->vy = 0.0;
        t->width   = (double)d->width;
        t->length  = (double)d->length;
        t->height  = (d->height > 0.05f) ? (double)d->height : 1.5;
        t->heading = d->heading;
        t->type    = d->type;
        t->confidence    = d->confidence;
        t->last_update_us = now_us;
        t->age    = 1;
        t->missed = 0;

        matched_trk[slot] = 1;
        g.tracks_created++;
    }

    /* ── Pass 3: 本轮未匹配的 track → missed++ / 远距外推 / 删除 ── */
    for (int j = 0; j < PF_MAX_TRACKS; j++) {
        if (!g.tracks[j].active) continue;
        if (matched_trk[j]) {
            /* 刚被匹配: 清除外推状态 */
            g.tracks[j].extrapolated  = 0;
            g.tracks[j].extrap_frames = 0;
            continue;
        }

        g.tracks[j].missed++;

        /* 远距外推：track 离开传感器覆盖但有有效速度时，用常速度模型外推位置，
         * 保持 far_persist_frames 帧后才删除。外推期间置信度逐帧衰减。 */
        int can_extrapolate = g.far_enabled &&
            g.tracks[j].extrap_frames < g.far_persist_frames &&
            (fabs(g.tracks[j].vx) + fabs(g.tracks[j].vy)) > 0.05;

        if (can_extrapolate) {
            /* 估算 dt: publish_hz 的倒数 */
            double dt_s = 1.0 / (g.publish_hz > 0 ? g.publish_hz : 10);
            g.tracks[j].x += g.tracks[j].vx * dt_s;
            g.tracks[j].y += g.tracks[j].vy * dt_s;
            g.tracks[j].extrapolated  = 1;
            g.tracks[j].extrap_frames++;
            g.tracks[j].confidence   *= (float)g.far_conf_decay;

            /* 超出远距上限 → 不再外推,正常走删除逻辑 */
            if (g.tracks[j].x > g.far_max_range ||
                g.tracks[j].x < -g.far_max_range) {
                can_extrapolate = 0;
            }
        }

        if (!can_extrapolate && g.tracks[j].missed > g.track_max_missed) {
            g.tracks[j].active = 0;
            g.tracks_killed++;
        }
    }

    /* ── 收集活跃 track → 输出 ─────────────────────────── */
    int n_out = 0;
    Obstacle sorted[PF_MAX_TRACKS];
    for (int j = 0; j < PF_MAX_TRACKS && n_out < PF_MAX_TRACKS; j++) {
        if (!g.tracks[j].active) continue;
        /* 外推 track 置信度打折,type 标记为 UNKNOWN(远距无法分类) */
        Obstacle o;
        memset(&o, 0, sizeof(o));
        o.id         = (uint32_t)g.tracks[j].id;
        o.x          = (float)g.tracks[j].x;
        o.y          = (float)g.tracks[j].y;
        o.z          = (float)g.tracks[j].z;
        o.vx         = (float)g.tracks[j].vx;
        o.vy         = (float)g.tracks[j].vy;
        o.width      = (float)g.tracks[j].width;
        o.length     = (float)g.tracks[j].length;
        o.height     = (float)((g.tracks[j].height > 0.05) ? g.tracks[j].height : 1.5);
        o.heading    = g.tracks[j].heading;
        o.type       = g.tracks[j].extrapolated ? OBJ_TYPE_UNKNOWN
                                                : (ObstacleType)g.tracks[j].type;
        o.confidence = g.tracks[j].confidence;  /* 外推时已逐帧衰减 */
        sorted[n_out++] = o;
    }

    /* 按前向距离排序 */
    for (int i = 0; i < n_out - 1; i++) {
        for (int j = i + 1; j < n_out; j++) {
            if (sorted[i].x > sorted[j].x) {
                Obstacle tmp = sorted[i];
                sorted[i] = sorted[j];
                sorted[j] = tmp;
            }
        }
    }

    g.track_count = n_out;
    memset(out, 0, sizeof(*out));
    out->count = (uint32_t)n_out;
    for (int i = 0; i < n_out; i++) {
        out->obstacles[i] = sorted[i];
    }
}

/* ── 输入内容门（⑫ R5）──────────────────────────────────────
 * 到达 ≠ 有效：坏帧不算新鲜、不入融合。count 超 wire 容量、反序列化
 * 失败、非空但无一有效障碍 = 坏帧；部分坏条目剔除计数、有效子集
 * 照常融合（与 tracker/prediction 同口径同量程单源）。 */
static int pf_obstacle_valid(const Obstacle* o) {
    return isfinite(o->x) && isfinite(o->y) && isfinite(o->z) &&
           isfinite(o->vx) && isfinite(o->vy) &&
           isfinite(o->width) && isfinite(o->length) &&
           isfinite(o->height) && isfinite(o->heading) &&
           isfinite(o->confidence) &&
           fabsf(o->x) <= (float)GATE_OBJ_POS_MAX_M &&
           fabsf(o->y) <= (float)GATE_OBJ_POS_MAX_M &&
           fabsf(o->z) <= (float)GATE_OBJ_Z_MAX_M &&
           fabsf(o->vx) <= (float)GATE_OBJ_VEL_MAX_MPS &&
           fabsf(o->vy) <= (float)GATE_OBJ_VEL_MAX_MPS &&
           o->width >= 0.0f && o->width <= (float)GATE_OBJ_DIM_MAX_M &&
           o->length >= 0.0f && o->length <= (float)GATE_OBJ_DIM_MAX_M &&
           o->height >= 0.0f && o->height <= (float)GATE_OBJ_DIM_MAX_M &&
           fabsf(o->heading) <= (float)GATE_HEADING_ABS_MAX_RAD &&
           o->confidence >= (float)GATE_CONFIDENCE_MIN &&
           o->confidence <= (float)GATE_CONFIDENCE_MAX;
}

/* 返回 1=有效帧（out 已剔除坏条目），0=坏帧。 */
static int pf_gate_frame(ObstacleList* io, int count_invalid) {
    if (io->count > 128u) return 0;
    const uint32_t n = io->count;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (pf_obstacle_valid(&io->obstacles[i])) {
            io->obstacles[kept++] = io->obstacles[i];
        } else if (count_invalid) {
            g.invalid_obstacles++;
        }
    }
    if (n > 0 && kept == 0) return 0;
    io->count = kept;
    return 1;
}

/* ── 协程任务 ────────────────────────────────────────────── */

class PerceptionFusionTask : public CoroutineTask {
public:
    PerceptionFusionTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport,
                     MessageBuffer* a_buf, MessageBuffer* b_buf) {
        transport_ = transport;
        a_buf_ = a_buf;
        b_buf_ = b_buf;
    }

protected:
    Task run() override {
        LOG_INFO("perception_fusion", "FlowCoro perception fusion started (thread-pool resume)");
        long period_us = 1000000L / (g.publish_hz > 0 ? g.publish_hz : 10);

        /* BusQueueBridge 常驻订阅，替代 select_for 每次循环反复注册/退订 */
        BusQueueBridge pf_bridge(bus(), {g.input_a_topic, g.input_b_topic});

        /* 已消费帧身份（msg_id 全局单调唯一）：同一最新帧不重复
         * 关联/重发（⑫ R5）。旧实现每 wake 把同一帧再 associate，
         * missed 永不清零计数、速度 EMA 被同位置重复帧衰减向 0，
         * 且输出 timestamp 刷成 now 给下游假新鲜。 */
        uint32_t consumed_a_id = 0, consumed_b_id = 0;
        int stale_announced = 0;
        int prev_has_a = -1, prev_has_b = -1;

        while (!should_stop()) {
            /* recv_any_for: 等任一输入或 period 超时；超时作 watchdog */
            (void)co_await pf_bridge.recv_any_for((uint64_t)period_us);
            if (should_stop() || !g.enabled) break;

            /* 龄期用 monotonic 墙钟：msg timestamp_us 是墙钟（见
             * message_bus.h），旧实现拿 sim 时钟 clock_now_us() 相减，
             * 仿真模式下两域混算龄期判定失效（⑫ R5）。 */
            const uint64_t now = clock_now_monotonic_wall_us();
            const uint64_t max_age_us = (uint64_t)g.max_age_ms * 1000ULL;

            ObstacleList a_copy, b_copy;
            int has_a = 0, has_b = 0, new_a = 0, new_b = 0;
            uint64_t newest_src_ts = 0;

            auto eval_source = [&](MessageBuffer* buf, ObstacleList* out,
                                   uint32_t* consumed_id,
                                   int* has, int* is_new) {
                const Message* m = message_buffer_latest(buf);
                if (!m) return;
                const int fresh = m->timestamp_us <= now &&
                                  (now - m->timestamp_us) < max_age_us;
                if (!fresh) return;
                const int seen = (m->msg_id == *consumed_id);
                if (ObstacleList_deserialize(
                        out, (const uint8_t*)message_bus_message_data(m),
                        m->data_size) != 0 || !pf_gate_frame(out, !seen)) {
                    /* 坏帧不算新鲜、不入融合，龄期自然走向陈旧；
                     * 同一坏帧只计一次 */
                    if (!seen) {
                        *consumed_id = m->msg_id;
                        g.invalid_frames++;
                    }
                    return;
                }
                *has = 1;
                if (!seen) {
                    *consumed_id = m->msg_id;
                    *is_new = 1;
                }
                if (m->timestamp_us > newest_src_ts)
                    newest_src_ts = m->timestamp_us;
            };
            eval_source(a_buf_, &a_copy, &consumed_a_id, &has_a, &new_a);
            eval_source(b_buf_, &b_copy, &consumed_b_id, &has_b, &new_b);

            if (has_a || has_b)
                g.last_fresh_wall_us.store(now, std::memory_order_relaxed);
            if (prev_has_a >= 0 &&
                (has_a != prev_has_a || has_b != prev_has_b)) {
                LOG_WARN("perception_fusion",
                         "source freshness a=%d b=%d (invalid_frames=%lu)",
                         has_a, has_b, (unsigned long)g.invalid_frames);
            }
            prev_has_a = has_a;
            prev_has_b = has_b;

            if (!has_a && !has_b) {
                /* 双源陈旧/坏帧：清 track 防源恢复时旧身份复活。不发
                 * 空 ObstacleList——下游会读成确证无障碍并刷新龄期；
                 * 停发 + health 不健康，下游 tracker 陈旧契约闭环。 */
                if (!stale_announced && g.frames_out > 0) {
                    memset(g.tracks, 0, sizeof(g.tracks));
                    g.track_count = 0;
                    g.stale_clears++;
                    stale_announced = 1;
                    LOG_WARN("perception_fusion",
                             "both sources stale/invalid: tracks cleared, "
                             "output stopped (invalid_frames=%lu)",
                             (unsigned long)g.invalid_frames);
                }
                continue;
            }
            if (!new_a && !new_b) continue;  /* 无新帧不重复关联/重发 */
            stale_announced = 0;

            /* Stage 1: 空间融合（两路去重） */
            ObstacleList fused;
            fuse_obstacles(has_a ? &a_copy : nullptr,
                           has_b ? &b_copy : nullptr,
                           g.merge_dist, &fused);

            /* Stage 2: 跨帧时序追踪 → 持久 ID + 差分速度 */
            ObstacleList tracked;
            if (g.tracking_enabled) {
                associate_and_track(&fused, now, &tracked);
            } else {
                tracked = fused;  /* 不追踪，直接透传（向后兼容） */
            }

            /* D2-07: lane_match hint 注入（track 完成后才打，仅 metadata，
             * 不下结论、不删 obs）。lm_mutex 锁住 → 拷贝 cache 到本地 snapshot
             * → 释放锁 → check_freshness（单线程独占写 fresh 标志）→ apply_hint。
             *
             * 关键不变量：
             *   - obs 总数不变（fusion_apply_hint 仅设 obs_lane_match_hint）
             *   - hint=false 不代表"对向/远处"，只代表 cache 失效/陈旧/obs 未分配
             *   - planning 自己消费 hint + lane_match 决策（CLAUDE.md 职责铁律） */
            {
                pthread_mutex_lock(&g.lm_mutex);
                /* 本地 snapshot：避免持锁 O(N) 遍历 obs */
                LaneMatchCache snap = g.lm_cache;
                pthread_mutex_unlock(&g.lm_mutex);
                /* check_freshness 改 snap.fresh（局部变量，无并发） */
                fusion_lane_hint_cache_check_freshness(&snap, now, g.lm_max_age_us);
                fusion_apply_hint(&tracked, &snap);
            }

            /* 序列化 + 发布 */
            tracked.frame_id     = (uint32_t)(g.frames_out & 0xFFFFFFFFu);
            /* 输出时间戳绑最新源帧，不刷成 now 冒充新鲜（⑫ R5） */
            tracked.timestamp_us = newest_src_ts ? newest_src_ts : now;

            uint8_t buf[sizeof(ObstacleList)];  /* D2-07 M3: ObstacleList 序列化 16+128*35 wire (加 obs_lane_match_hint); sizeof 5144B 含 alignment padding 一定够用 */
            size_t len = 0;
            if (ObstacleList_serialize(&tracked, buf, &len) == 0 && len > 0) {
                transport_publish(transport_, g.output_topic, buf, (uint32_t)len);
                g.frames_out++;
            }

            /* 周期性日志（每 50 次,含追踪统计） */
            if (g.frames_out % 50 == 1) {
                LOG_INFO("perception_fusion", "out #%lu: a=%d b=%d fused=%d "
                         "trk=%d(created=%lu matched=%lu killed=%lu) merges=%lu",
                         (unsigned long)g.frames_out,
                         has_a ? (int)a_copy.count : -1,
                         has_b ? (int)b_copy.count : -1,
                         (int)fused.count,
                         g.track_count,
                         (unsigned long)g.tracks_created,
                         (unsigned long)g.tracks_matched,
                         (unsigned long)g.tracks_killed,
                         (unsigned long)g.merges_done);
            }
        }

        LOG_INFO("perception_fusion", "FlowCoro perception fusion stopped (out=%lu)",
                 (unsigned long)g.frames_out);
    }

private:
    Transport*     transport_;
    MessageBuffer* a_buf_;
    MessageBuffer* b_buf_;
};

/* ── TaskBase 包装器（宏生成）— 必须在 fusion_init 前展开 ──────── */
EXPORT_COROUTINE_TASK(PerceptionFusionTask, perception_fusion)

/* ── NodePlugin 实现 ─────────────────────────────────────── */

static const char* s_inputs[]  = { "perception/obstacles_lidar",
                                    "perception/obstacles_stereo",
                                    "localization/lane_match",      /* D2-07: ego lane 上下文 → obs_lane_match_hint */
                                    nullptr };
static const char* s_outputs[] = { "perception/obstacles", nullptr };

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾，供 init/start 引用 */


/* 参数类型门（⑫ R6）：已知键出现必须类型正确，类型不符静默走默认
 * 与拼错键同族（max_age_ms:"5000" 以为改了实际没改）。整数键须
 * 整数值（10.5 截断、1e20 转 int 都是静默改义），topic 键须非空
 * 且不超缓冲（snprintf 截断会把配置的身份换成另一个 topic），
 * "*" 是订阅通配身份、不是具体 topic。重复键同样拒绝（取值只认
 * 首个、后一个静默无效）。bool 键（enable/tracking_enabled/
 * far_enabled）只许 0/1：类型对不等于域合法，2/-1 按真值静默
 * 改义与量程门同族（⑫ R7）。 */
static int pf_params_type_ok(cJSON* root) {
    enum { PF_STRING, PF_DOUBLE, PF_INT, PF_BOOL };
    static const struct { const char* name; int kind; } spec[] = {
        {"input_a_topic", PF_STRING}, {"input_b_topic", PF_STRING},
        {"output_topic", PF_STRING},
        {"merge_dist", PF_DOUBLE}, {"publish_hz", PF_INT},
        {"max_age_ms", PF_INT}, {"enable", PF_BOOL},
        {"track_assoc_dist", PF_DOUBLE}, {"track_max_missed", PF_INT},
        {"track_ema_alpha", PF_DOUBLE}, {"tracking_enabled", PF_BOOL},
        {"far_enabled", PF_BOOL}, {"far_persist_frames", PF_INT},
        {"far_max_range", PF_DOUBLE}, {"far_conf_decay", PF_DOUBLE},
        {"lm_max_age_ms", PF_INT},
    };
    for (cJSON* k = root->child; k; k = k->next) {
        const int nspec = (int)(sizeof(spec) / sizeof(spec[0]));
        int idx = -1;
        for (int i = 0; i < nspec; i++)
            if (k->string && strcmp(k->string, spec[i].name) == 0) idx = i;
        if (idx < 0) {
            LOG_ERROR("perception_fusion", "unknown param '%s'",
                      k->string ? k->string : "?");
            return 0;
        }
        for (cJSON* o = k->next; o; o = o->next)
            if (o->string && strcmp(o->string, k->string) == 0) {
                LOG_ERROR("perception_fusion", "duplicate param '%s'", k->string);
                return 0;
            }
        int ok = 0;
        if (spec[idx].kind == PF_STRING) {
            ok = cJSON_IsString(k) && k->valuestring &&
                 k->valuestring[0] != '\0' &&
                 strlen(k->valuestring) < 64 &&
                 strcmp(k->valuestring, "*") != 0;
        } else if (spec[idx].kind == PF_DOUBLE) {
            ok = cJSON_IsNumber(k) && isfinite(k->valuedouble);
        } else if (spec[idx].kind == PF_BOOL) {
            ok = cJSON_IsNumber(k) &&
                 (k->valuedouble == 0.0 || k->valuedouble == 1.0);
        } else {
            ok = cJSON_IsNumber(k) && isfinite(k->valuedouble) &&
                 k->valuedouble == trunc(k->valuedouble) &&
                 k->valuedouble >= (double)INT_MIN &&
                 k->valuedouble <= (double)INT_MAX;
        }
        if (!ok) {
            LOG_ERROR("perception_fusion", "param '%s' has wrong type/value",
                      k->string);
            return 0;
        }
    }
    return 1;
}

static int fusion_init(MessageBus* bus, Transport* transport,
                       DiscoveryManager* discovery, Scheduler* scheduler,
                       const char* params_json) {
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;
    snprintf(g.input_a_topic, sizeof(g.input_a_topic), "%s", "perception/obstacles_lidar");
    snprintf(g.input_b_topic, sizeof(g.input_b_topic), "%s", "perception/obstacles_stereo");
    snprintf(g.output_topic,  sizeof(g.output_topic),  "%s", "perception/obstacles");
    g.merge_dist        = 1.0;
    g.publish_hz        = 10;
    g.max_age_ms        = 500;
    g.enabled           = 1;
    g.track_assoc_dist  = 3.0;
    g.track_max_missed  = 3;
    g.track_ema_alpha   = 0.3;
    g.tracking_enabled  = 1;
    g.far_enabled       = 1;
    g.far_persist_frames= 5;
    g.far_max_range     = 30.0;
    g.far_conf_decay    = 0.85;
    /* D2-07: lane_match cache 默认 invalid（向后兼容 M2 时期无 lane_match 输入）*/
    fusion_lane_hint_cache_init(&g.lm_cache);
    g.lm_max_age_us     = 1000000ULL;  /* 1s: 60Hz fusion 时 60 个周期内 cache 仍 fresh */
    g.lm_frames_in      = 0;
    pthread_mutex_init(&g.lm_mutex, nullptr);
    memset(g.tracks, 0, sizeof(g.tracks));
    g.track_count   = 0;
    g.next_track_id = 1;
    g.frames_in_a = g.frames_in_b = g.frames_out = 0;
    g.merges_done = g.tracks_created = g.tracks_matched = g.tracks_killed = 0;

    g.init_wall_us.store(clock_now_monotonic_wall_us(),
                         std::memory_order_relaxed);
    g.last_fresh_wall_us.store(0, std::memory_order_relaxed);

    /* cJSON 参数解析（替代手写 parse_*，CLAUDE.md 规范唯一合法入口） */
    if (params_json) {
        cJSON* root = cJSON_Parse(params_json);
        if (!root) {
            LOG_ERROR("perception_fusion", "params_json parse failed");
            return -1;
        }
        if (!cJSON_IsObject(root) || !pf_params_type_ok(root)) {
            /* 未知键/类型不符/重复键拒绝：静默走默认与 ⑤ 参数契约
             * 同族（⑫ R5/R6）。 */
            if (!cJSON_IsObject(root))
                LOG_ERROR("perception_fusion", "params_json is not an object");
            cJSON_Delete(root);
            return -1;
        }
        if (root) {
            cJSON* j;
            if ((j = cJSON_GetObjectItem(root, "input_a_topic")) && cJSON_IsString(j))
                snprintf(g.input_a_topic, sizeof(g.input_a_topic), "%s", j->valuestring);
            if ((j = cJSON_GetObjectItem(root, "input_b_topic")) && cJSON_IsString(j))
                snprintf(g.input_b_topic, sizeof(g.input_b_topic), "%s", j->valuestring);
            if ((j = cJSON_GetObjectItem(root, "output_topic")) && cJSON_IsString(j))
                snprintf(g.output_topic, sizeof(g.output_topic), "%s", j->valuestring);
            if ((j = cJSON_GetObjectItem(root, "merge_dist")) && cJSON_IsNumber(j))
                g.merge_dist = j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "publish_hz")) && cJSON_IsNumber(j))
                g.publish_hz = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "max_age_ms")) && cJSON_IsNumber(j))
                g.max_age_ms = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "enable")) && cJSON_IsNumber(j))
                g.enabled = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "track_assoc_dist")) && cJSON_IsNumber(j))
                g.track_assoc_dist = j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "track_max_missed")) && cJSON_IsNumber(j))
                g.track_max_missed = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "track_ema_alpha")) && cJSON_IsNumber(j))
                g.track_ema_alpha = j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "tracking_enabled")) && cJSON_IsNumber(j))
                g.tracking_enabled = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "far_enabled")) && cJSON_IsNumber(j))
                g.far_enabled = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "far_persist_frames")) && cJSON_IsNumber(j))
                g.far_persist_frames = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "far_max_range")) && cJSON_IsNumber(j))
                g.far_max_range = j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "far_conf_decay")) && cJSON_IsNumber(j))
                g.far_conf_decay = j->valuedouble;
            /* D2-07: lane_match 陈旧度阈值（默认 1s；60Hz fusion × 6 周期仍 fresh） */
            if ((j = cJSON_GetObjectItem(root, "lm_max_age_ms")) && cJSON_IsNumber(j))
                g.lm_max_age_us = (uint64_t)(j->valueint) * 1000ULL;
            cJSON_Delete(root);
        }
    }

    /* 参数量程门（⑫ R5）：max_age_ms 负值曾转 uint64 巨窗永不陈旧，
     * lm_max_age_ms 负值同族；其余参数离谱值静默生效一并拒。 */
    if (!isfinite(g.merge_dist) || g.merge_dist <= 0.0 || g.merge_dist > 10.0 ||
        g.publish_hz < 1 || g.publish_hz > 100 ||
        g.max_age_ms < 50 || g.max_age_ms > 5000 ||
        !isfinite(g.track_assoc_dist) || g.track_assoc_dist <= 0.0 ||
        g.track_assoc_dist > 20.0 ||
        g.track_max_missed < 0 || g.track_max_missed > 30 ||
        !isfinite(g.track_ema_alpha) || g.track_ema_alpha <= 0.0 ||
        g.track_ema_alpha > 1.0 ||
        g.far_persist_frames < 0 || g.far_persist_frames > 60 ||
        !isfinite(g.far_max_range) || g.far_max_range <= 0.0 ||
        g.far_max_range > 500.0 ||
        !isfinite(g.far_conf_decay) || g.far_conf_decay <= 0.0 ||
        g.far_conf_decay > 1.0 ||
        g.lm_max_age_us < 100000ULL || g.lm_max_age_us > 10000000ULL ||
        g.input_a_topic[0] == '\0' || g.input_b_topic[0] == '\0' ||
        g.output_topic[0] == '\0') {
        LOG_ERROR("perception_fusion",
                  "param out of range (merge=%.3f hz=%d max_age=%dms "
                  "assoc=%.3f missed=%d ema=%.3f far_persist=%d "
                  "far_range=%.3f far_decay=%.3f lm_max_age=%lums)",
                  g.merge_dist, g.publish_hz, g.max_age_ms,
                  g.track_assoc_dist, g.track_max_missed, g.track_ema_alpha,
                  g.far_persist_frames, g.far_max_range, g.far_conf_decay,
                  (unsigned long)(g.lm_max_age_us / 1000ULL));
        return -1;
    }

    /* topic 身份互异（⑫ R6）：output 与任一输入同名 = 节点消费
     * 自己输出，1 帧自激无限输出、陈旧清 track 与 health 永不
     * 触发（假新鲜换入口复活，探针亲跑 1.5s 5009 帧）；input_a
     * 与 input_b 同名是同一源冒充双源冗余；三者与 lane_match
     * 输入同名同理。enable=0 也拒：配置身份错不因禁用变合法。 */
    if (strcmp(g.output_topic, g.input_a_topic) == 0 ||
        strcmp(g.output_topic, g.input_b_topic) == 0 ||
        strcmp(g.input_a_topic, g.input_b_topic) == 0 ||
        strcmp(g.output_topic, TOPIC_LOCALIZATION_LANE_MATCH) == 0 ||
        strcmp(g.input_a_topic, TOPIC_LOCALIZATION_LANE_MATCH) == 0 ||
        strcmp(g.input_b_topic, TOPIC_LOCALIZATION_LANE_MATCH) == 0) {
        LOG_ERROR("perception_fusion",
                  "topic identity collision (a=%s b=%s out=%s lane_match=%s)",
                  g.input_a_topic, g.input_b_topic, g.output_topic,
                  TOPIC_LOCALIZATION_LANE_MATCH);
        return -1;
    }

    if (!g.enabled) {
        LOG_INFO("perception_fusion", "disabled by config (enable=0)");
        return 0;
    }

    /* 创建两路 MessageBuffer（capacity=4 足够最新值轮询；window_us 对齐 max_age） */
    g.a_buf = message_buffer_create(g.input_a_topic, OBSTACLELIST_TYPE_ID, 4,
                                    (uint64_t)g.max_age_ms * 1000ULL);
    g.b_buf = message_buffer_create(g.input_b_topic, OBSTACLELIST_TYPE_ID, 4,
                                    (uint64_t)g.max_age_ms * 1000ULL);
    if (!g.a_buf || !g.b_buf) {
        LOG_ERROR("perception_fusion", "message_buffer_create failed (OOM?)");
        return -1;
    }

    /* 订阅两路输入 — 回调仅 push 到 buf，协程 select_for 负责唤醒 */
    transport_subscribe(transport, g.input_a_topic, on_input_a, nullptr);
    transport_subscribe(transport, g.input_b_topic, on_input_b, nullptr);
    discovery_advertise(discovery, g.input_a_topic, OBSTACLELIST_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, g.input_b_topic, OBSTACLELIST_TYPE_ID, CAP_SUBSCRIBER, 0);

    /* D2-07: 订阅 ego lane 上下文（cJSON payload；不需 type_id，discovery 跳过 schema 检查）*/
    transport_subscribe(transport, TOPIC_LOCALIZATION_LANE_MATCH, on_lane_match, nullptr);
    discovery_advertise(discovery, TOPIC_LOCALIZATION_LANE_MATCH, 0u, CAP_SUBSCRIBER, 0);

    /* 发布融合结果 */
    discovery_advertise(discovery, g.output_topic, OBSTACLELIST_TYPE_ID, CAP_PUBLISHER,
                        (double)g.publish_hz);

    /* 构造协程任务（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "perception_fusion");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = perception_fusion_create(&tcfg, bus);
    if (!g.task_wrapper) return -1;
    g.task_wrapper->impl->set_params(transport, g.a_buf, g.b_buf);
    s_plugin.taskbase = perception_fusion_get_base(g.task_wrapper);

    LOG_INFO("perception_fusion", "initialized (FlowCoro): a=%s b=%s → out=%s "
             "merge=%.2fm hz=%d max_age=%dms tracking=%s(assoc=%.1fm "
             "max_missed=%d ema=%.2f) far=%s(persist=%d max_range=%.0fm "
             "conf_decay=%.2f) lane_match_hint=%s(lm_max_age=%lums)",
             g.input_a_topic, g.input_b_topic, g.output_topic,
             g.merge_dist, g.publish_hz, g.max_age_ms,
             g.tracking_enabled ? "on" : "off",
             g.track_assoc_dist, g.track_max_missed, g.track_ema_alpha,
             g.far_enabled ? "on" : "off",
             g.far_persist_frames, g.far_max_range, g.far_conf_decay,
             "on",   /* D2-07: lane_match hint 始终启用；cache 失效时退化为 all-false */
             (unsigned long)(g.lm_max_age_us / 1000ULL));
    return 0;
}

static int fusion_start(void) {
    if (!g.enabled) return 0;
    if (!g.task_wrapper) return -1;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("perception_fusion", "node_start_managed failed: %d", rc);
    }
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("perception_fusion", "started (managed mode)");
    return 0;
}

static void fusion_stop(void) {
    if (g.task_wrapper) {
        perception_fusion_stop(&g.task_wrapper->base);  /* 宏生成：设 impl->set_stop() */
    }
}

/* health 真（⑫ R5）：旧实现 health_check=nullptr 永不报病。启用后
 * 5s 启动宽限；此后双源都无新鲜有效帧超 2s = 不健康（单源新鲜是
 * 冗余生效，仍健康，与定位完整性口径一致）。 */
static int fusion_health(void) {
    if (!g.enabled) return 0;
    const uint64_t now = clock_now_monotonic_wall_us();
    const uint64_t init = g.init_wall_us.load(std::memory_order_relaxed);
    const uint64_t fresh = g.last_fresh_wall_us.load(std::memory_order_relaxed);
    if (init && now - init < 5000000ULL && !fresh) return 0;
    if (!fresh || now - fresh > 2000000ULL) return 1;
    return 0;
}

static void fusion_cleanup(void) {
    /* 先销毁包装器（task_start 创建的线程在 execute 返回后自动退出，
     * perception_fusion_destroy 会 delete impl + free 包装器内存） */
    if (g.task_wrapper) {
        perception_fusion_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    if (g.a_buf) { message_buffer_destroy(g.a_buf); g.a_buf = nullptr; }
    if (g.b_buf) { message_buffer_destroy(g.b_buf); g.b_buf = nullptr; }
    /* D2-07: lm_mutex 销毁（transport 回调已不再被调，cleanup 在 stop 之后） */
    pthread_mutex_destroy(&g.lm_mutex);
    LOG_INFO("perception_fusion", "cleanup: in_a=%lu in_b=%lu out=%lu merges=%lu "
             "trk_created=%lu trk_matched=%lu trk_killed=%lu lm_in=%lu",
             (unsigned long)g.frames_in_a, (unsigned long)g.frames_in_b,
             (unsigned long)g.frames_out, (unsigned long)g.merges_done,
             (unsigned long)g.tracks_created, (unsigned long)g.tracks_matched,
             (unsigned long)g.tracks_killed,
             (unsigned long)g.lm_frames_in);
    LOG_INFO("perception_fusion",
             "invalid_frames=%lu invalid_obstacles=%lu stale_clears=%lu",
             (unsigned long)g.invalid_frames,
             (unsigned long)g.invalid_obstacles,
             (unsigned long)g.stale_clears);
}

/* ── 导出入口（同 fusion_node.cpp 风格，手工构造 s_plugin） ──
 * s_plugin 定义在匿名命名空间内（与 forward decl / fusion_start 引用同实体），
 * 匿名命名空间对文件作用域隐式 using-directive，故文件尾的 node_get_plugin
 * 可见 s_plugin。 */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "perception_fusion",
    "1.0.0",
    "Perception fusion + tracking (LiDAR+Stereo merge → NN association → persistent IDs + vx/vy) [FlowCoro]",
    s_inputs,
    s_outputs,
    fusion_init,
    fusion_start,
    fusion_stop,
    fusion_cleanup,
    fusion_health,
    nullptr,  /* taskbase: 在 init() 中通过 perception_fusion_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
