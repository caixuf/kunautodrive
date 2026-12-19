/**
 * object_tracker_node.c — Multi-Object Kalman Tracker Node Plugin
 *
 * Subscribes to raw ObstacleList (binary), assigns persistent IDs across frames
 * via Kalman filter + Hungarian association, classifies static/dynamic targets,
 * and outputs TrackedObjectList (cJSON).
 *
 * Input:  perception/obstacles  — binary ObstacleList (type_id=0x308f5f71)
 * Output: perception/tracked_objects — cJSON TrackedObjectList
 *
 * Algorithm:
 *   1. ktracker_predict() — propagate all tracks
 *   2. Parse incoming cJSON → KTrackDetection[]
 *   3. ktracker_associate_and_update() — Hungarian matching
 *   4. Build cJSON output from CONFIRMED tracks
 */

#include "node_plugin.h"
#include "kalman_tracker.h"
#include "adas_msgs_gen.h"
#include "logger.h"
#include "params_contract.h" /* params 契约单源（⑫ R8） */
#include "clock_service.h"
#include "degrade_ladder.h"   /* L3-P2 看门狗 */
#include "content_range_gate.h" /* 量程单源（⑫ R4） */
#include <cjson/cJSON.h>

#include <math.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* ── Constants ────────────────────────────────────────────────── */
#define TRACKER_TOPIC_IN       "perception/obstacles"
#define TRACKER_TOPIC_EGO      "vehicle/state"
#define TRACKER_TOPIC_OUT      "perception/tracked_objects"
#define TRACKER_DEFAULT_HZ     20.0f
#define STATIC_SPEED_THRESHOLD 0.5f   /**< m/s below which target is candidate-static */
#define STATIC_FRAMES_MIN      20u    /**< consecutive low-speed frames to declare static */
/* 输入过期阈值：与定位完整性 LOC_SOURCE_STALE_MS 同口径。超龄后 misses
 * 照常累计、轨迹 coasting 到期删除，旧目标不得无限外推续命。 */
#define TRACKER_INPUT_STALE_MS 500.0
/* 内容量程门（⑫ R3，R4 单源）：数值只在 content_range_gate.h 定义
 * 一份，此处本地名别名引用，与 prediction/fusion GPS 门同源。 */
#define TRACKER_EGO_POS_MAX_M    GATE_EGO_POS_MAX_M
#define TRACKER_EGO_SPEED_MIN    GATE_EGO_SPEED_MIN_MPS
#define TRACKER_EGO_SPEED_MAX    GATE_EGO_SPEED_MAX_MPS
#define TRACKER_HEADING_ABS_MAX  GATE_HEADING_ABS_MAX_RAD
#define TRACKER_OBS_POS_MAX_M    GATE_OBJ_POS_MAX_M
#define TRACKER_OBS_VEL_MAX_MPS  GATE_OBJ_VEL_MAX_MPS
#define TRACKER_OBS_Z_MAX_M      GATE_OBJ_Z_MAX_M
#define TRACKER_OBS_DIM_MAX_M    GATE_OBJ_DIM_MAX_M

/* ── Per-track static classification state ───────────────────── */
typedef struct {
    int  track_id;     /**< KalmanTrack::id this entry belongs to; -1 = unused */
    int  counter;      /**< consecutive frames with |v| < STATIC_SPEED_THRESHOLD */
} TrackStaticEntry;

/* ── Module state ─────────────────────────────────────────────── */
static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 tracker_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase    taskbase;

    KalmanTracker  kt;
    float          rate_hz;
    _Atomic int    health_degraded; /* 本周期诊断计数增长 */
    uint32_t       frame_id;

    /* ── Incoming detection buffer (body-frame raw, written by callback, read by thread) ── */
    double obs_bx[KTRACKER_MAX_DETS];      /* body-frame x (forward) */
    double obs_by[KTRACKER_MAX_DETS];      /* body-frame y (left) */
    double obs_bz[KTRACKER_MAX_DETS];      /* relative z (obs_z - ego_z) */
    double obs_bvx[KTRACKER_MAX_DETS];     /* body-frame vx (absolute, projected) */
    double obs_bvy[KTRACKER_MAX_DETS];     /* body-frame vy (absolute, projected) */
    double obs_width[KTRACKER_MAX_DETS];
    double obs_length[KTRACKER_MAX_DETS];
    double obs_height[KTRACKER_MAX_DETS];
    double obs_bheading[KTRACKER_MAX_DETS];
    double obs_confidence[KTRACKER_MAX_DETS];
    int    obs_cls[KTRACKER_MAX_DETS];
    int    obs_lane_id[KTRACKER_MAX_DETS];
    int    obs_count;
    volatile int has_new_data;
    uint64_t last_obs_wall_us;   /* perception/obstacles 到达墙钟 */
    uint64_t last_ego_wall_us;   /* vehicle/state 到达墙钟 */
    uint64_t init_wall_us;
    uint32_t invalid_input_count;
    /* 最近一帧 obstacles 有条目被丢弃（部分无效/超容量截断/全无效）：
     * 输出 degraded 直到下一帧干净帧，不冒充确证无障碍。 */
    volatile int obs_partial_invalid;

    pthread_mutex_t mutex;

    /* ── Static classification lookup (track-id-keyed) ── */
    TrackStaticEntry static_cache[KTRACKER_MAX_TRACKS];
    int              n_static_cache;

    /* ── Ego pose (world frame, for coordinate transform) ── */
    double ego_x, ego_y, ego_z, ego_heading, ego_v;
    volatile int has_ego;
} g;

/* ── Subscription callback: vehicle/state (ego pose in world frame, JSON) ── */
static void on_ego_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { g.invalid_input_count++; return; }
    /* 内容有效性新鲜度（⑫ R2）：x/y/hdg/spd 必填且有限才刷新 ego 龄期。
     * 旧实现缺字段沿用旧值照样刷新——{} 10Hz 即可让陈旧 ego 永生。
     * z 可选（存量生产者都发），出现则必须有限。 */
    cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "hdg");
    cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "spd");
    cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, "z");
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
        !cJSON_IsNumber(jh) || !cJSON_IsNumber(jv) ||
        !isfinite(jx->valuedouble) || !isfinite(jy->valuedouble) ||
        !isfinite(jh->valuedouble) || !isfinite(jv->valuedouble) ||
        fabs(jx->valuedouble) > TRACKER_EGO_POS_MAX_M ||
        fabs(jy->valuedouble) > TRACKER_EGO_POS_MAX_M ||
        fabs(jh->valuedouble) > TRACKER_HEADING_ABS_MAX ||
        jv->valuedouble < TRACKER_EGO_SPEED_MIN ||
        jv->valuedouble > TRACKER_EGO_SPEED_MAX ||
        (jz && (!cJSON_IsNumber(jz) || !isfinite(jz->valuedouble) ||
                fabs(jz->valuedouble) > TRACKER_OBS_Z_MAX_M))) {
        g.invalid_input_count++;
        cJSON_Delete(root);
        return;
    }
    const double nx = jx->valuedouble, ny = jy->valuedouble;
    const double nz = jz ? jz->valuedouble : g.ego_z;
    const double nh = jh->valuedouble, nv = jv->valuedouble;
    g.ego_x = nx; g.ego_y = ny; g.ego_z = nz; g.ego_heading = nh; g.ego_v = nv;
    g.last_ego_wall_us = clock_now_monotonic_wall_us();
    if (!g.has_ego) {
        LOG_INFO("tracker", "Got ego from vehicle/state: x=%.1f y=%.1f hdg=%.2f v=%.1f",
                 g.ego_x, g.ego_y, g.ego_heading, g.ego_v);
    }
    g.has_ego = 1;
    cJSON_Delete(root);
}

/* ── Subscription callback: perception/obstacles (binary ObstacleList, body frame) ──
 * Stores raw body-frame detections. Coordinate transform to world frame is done
 * in the main loop using the latest ego pose, ensuring temporal consistency. */
static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    ObstacleList obs_list;
    int deser_rc = ObstacleList_deserialize(&obs_list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size);
    if (deser_rc != 0) {
        LOG_WARN("tracker", "ObstacleList deserialize failed rc=%d size=%u", deser_rc, msg->data_size);
        g.invalid_input_count++;
        g.obs_partial_invalid = 1;
        return;
    }

    pthread_mutex_lock(&g.mutex);

    int n = (int)obs_list.count;
    if (n > KTRACKER_MAX_DETS) n = KTRACKER_MAX_DETS;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        const Obstacle* o = &obs_list.obstacles[i];
        /* 全字段有限+量程（⑫ R3）：旧实现只查 x/y/vx/vy，z/width/
         * length/height/heading/confidence 为 NaN 照样入轨进关联与
         * 发布面。尺寸 0 合法（部分生产者不填），负值/超限拒绝；
         * confidence 须在 [0,1]。坏条目丢弃计 partial_invalid，
         * 全坏帧不刷新龄期（下同 R2）。 */
        if (!isfinite(o->x) || !isfinite(o->y) || !isfinite(o->z) ||
            !isfinite(o->vx) || !isfinite(o->vy) ||
            !isfinite(o->width) || !isfinite(o->length) ||
            !isfinite(o->height) || !isfinite(o->heading) ||
            !isfinite(o->confidence) ||
            fabsf(o->x) > TRACKER_OBS_POS_MAX_M ||
            fabsf(o->y) > TRACKER_OBS_POS_MAX_M ||
            fabsf(o->z) > TRACKER_OBS_Z_MAX_M ||
            fabsf(o->vx) > TRACKER_OBS_VEL_MAX_MPS ||
            fabsf(o->vy) > TRACKER_OBS_VEL_MAX_MPS ||
            o->width < 0.0f || o->width > TRACKER_OBS_DIM_MAX_M ||
            o->length < 0.0f || o->length > TRACKER_OBS_DIM_MAX_M ||
            o->height < 0.0f || o->height > TRACKER_OBS_DIM_MAX_M ||
            fabsf(o->heading) > TRACKER_HEADING_ABS_MAX ||
            o->confidence < (float)GATE_CONFIDENCE_MIN ||
            o->confidence > (float)GATE_CONFIDENCE_MAX) {
            g.invalid_input_count++;
            continue;
        }
        const int k = kept++;
        g.obs_bx[k]        = (double)o->x;
        g.obs_by[k]        = (double)o->y;
        g.obs_bz[k]        = (double)o->z;
        g.obs_bvx[k]       = (double)o->vx;
        g.obs_bvy[k]       = (double)o->vy;
        g.obs_width[k]     = (double)o->width;
        g.obs_length[k]    = (double)o->length;
        g.obs_height[k]    = (o->height > 0.05f) ? (double)o->height : 1.5;
        g.obs_bheading[k]  = (double)o->heading;
        g.obs_cls[k]       = (int)o->type;
        g.obs_confidence[k]= (double)o->confidence;
        g.obs_lane_id[k]   = (int)o->lane_id;
    }
    /* 全坏帧（count>0 但 kept==0）不是确证无障碍：不刷新输入龄期、
     * 不置 has_new_data，龄期自然超限走 input_stale 空 associate；
     * 部分坏帧刷新但 degraded 标记到下一干净帧（⑫ R2）。 */
    g.obs_partial_invalid = (kept < (int)obs_list.count);
    if ((int)obs_list.count > 0 && kept == 0) {
        pthread_mutex_unlock(&g.mutex);
        return;
    }
    g.obs_count = kept;
    g.last_obs_wall_us = clock_now_monotonic_wall_us();

    g.has_new_data = 1;
    pthread_mutex_unlock(&g.mutex);
}

/* ── Helper: map numerical class → string label ──────────────── */
static const char* type_to_string(int cls) {
    switch (cls) {
        case 1: return "VEHICLE";
        case 2: return "PEDESTRIAN";
        case 3: return "CYCLIST";
        case 4: return "CONSTRUCTION";
        case 5: return "SIGN";
        default: return "UNKNOWN";
    }
}

/* ── Static cache helpers ────────────────────────────────────── */
static int static_cache_find_or_create(int track_id) {
    for (int i = 0; i < g.n_static_cache; i++) {
        if (g.static_cache[i].track_id == track_id)
            return i;
    }
    /* Create new entry */
    if (g.n_static_cache < KTRACKER_MAX_TRACKS) {
        int idx = g.n_static_cache++;
        g.static_cache[idx].track_id = track_id;
        g.static_cache[idx].counter  = 0;
        return idx;
    }
    return -1; /* should never happen */
}

static void static_cache_prune(void) {
    int write = 0;
    for (int i = 0; i < g.n_static_cache; i++) {
        int found = 0;
        for (int j = 0; j < g.kt.n_tracks; j++) {
            if (g.kt.tracks[j].id == g.static_cache[i].track_id) {
                found = 1;
                break;
            }
        }
        if (found) {
            if (write != i)
                g.static_cache[write] = g.static_cache[i];
            write++;
        }
    }
    g.n_static_cache = write;
}

/* ── Managed-mode main processing loop ──────────────────────── */
static int tracker_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "obj_tracker");

    const long period_us = (long)(1000000.0 / g.rate_hz);

    while (!task->should_stop) {
        /* L3-P2 看门狗：跟踪层掉线 → 障碍物列表陈旧，属感知链。 */
        degrade_supervisor_record_heartbeat("object_tracker_node",
                                            (int64_t)(clock_now_monotonic_wall_us() / 1000));
        usleep((unsigned long)period_us);
        if (task->should_stop) break;

        /* ── Snapshot incoming detections + ego pose under lock ── */
        pthread_mutex_lock(&g.mutex);
        const int   has_data = g.has_new_data;
        const int   n_dets   = g.obs_count;
        const int   obs_partial_invalid = g.obs_partial_invalid;
        /* Snapshot ego pose at the same moment as detections */
        const double ego_x_snap  = g.ego_x;
        const double ego_y_snap  = g.ego_y;
        const double ego_h_snap  = g.ego_heading;
        KTrackDetection dets[KTRACKER_MAX_DETS];
        if (has_data && n_dets > 0 && g.has_ego) {
            const double ch = cos(ego_h_snap);
            const double sh = sin(ego_h_snap);
            for (int i = 0; i < n_dets; i++) {
                /* body-frame (x forward, y left) → world frame */
                const double bx  = g.obs_bx[i];
                const double by  = g.obs_by[i];
                const double bvx = g.obs_bvx[i];
                const double bvy = g.obs_bvy[i];
                dets[i].x          = (float)(ego_x_snap + bx * ch - by * sh);
                dets[i].y          = (float)(ego_y_snap + bx * sh + by * ch);
                dets[i].vx         = (float)(bvx * ch - bvy * sh);
                dets[i].vy         = (float)(bvx * sh + bvy * ch);
                dets[i].width      = (float)g.obs_width[i];
                dets[i].length     = (float)g.obs_length[i];
                dets[i].cls        = g.obs_cls[i];
                dets[i].confidence = (float)g.obs_confidence[i];
                dets[i].z          = (float)(g.ego_z + g.obs_bz[i]);
                dets[i].height     = (float)g.obs_height[i];
                dets[i].heading    = (float)(g.ego_heading + g.obs_bheading[i]);
            }
        }
        g.has_new_data = 0;
        pthread_mutex_unlock(&g.mutex);

        /* Skip if no ego pose yet */
        const int has_ego = g.has_ego;
        const uint64_t now_wall_us = clock_now_monotonic_wall_us();
        const double input_age_ms = g.last_obs_wall_us
            ? (double)(now_wall_us - g.last_obs_wall_us) / 1000.0 : -1.0;
        const double ego_age_ms = g.last_ego_wall_us
            ? (double)(now_wall_us - g.last_ego_wall_us) / 1000.0 : -1.0;
        const int input_stale = input_age_ms < 0.0 ||
            input_age_ms > TRACKER_INPUT_STALE_MS;
        const int ego_stale = !has_ego || ego_age_ms < 0.0 ||
            ego_age_ms > TRACKER_INPUT_STALE_MS;

        /* ── Step a: Predict ── */
        const int rej_before = g.kt.rejected_frames;
        const int upd_before = g.kt.update_rejected;
        const int det_before = g.kt.rejected_dets;
        const int drop_before = g.kt.dropped_tracks;
        ktracker_predict(&g.kt);

        /* ── Step b+c: Associate & update ──
         * 输入超龄/ego 超龄时以空检测 associate：misses 照常累计，
         * CONFIRMED→COASTING→删除，旧目标不再无限外推 + 新鲜时间戳发布。 */
        if (has_data && !ego_stale) {
            ktracker_associate_and_update(&g.kt, dets, n_dets);
        } else if (input_stale || ego_stale) {
            ktracker_associate_and_update(&g.kt, dets, 0);
        }
        /* 诊断计数零消费者修复：整帧拒绝/update 失败/检测全坏
         * 洪水/轨迹丢弃任一增长即 health 降级（旧 tracker_health
         * 恒 0；后只看前两项，rejected_dets 洪水仍报绿） */
        atomic_store(&g.health_degraded,
                     (g.kt.rejected_frames != rej_before ||
                      g.kt.update_rejected != upd_before ||
                      g.kt.rejected_dets != det_before ||
                      g.kt.dropped_tracks != drop_before)
                         ? 1 : 0);

        /* ── 日志：每10帧打一次track状态 ── */
        if (g.frame_id % 10 == 0) {
            int n_total = g.kt.n_tracks;
            int n_confirmed = 0, n_tentative = 0, n_coasting = 0;
            for (int i = 0; i < n_total; i++) {
                switch (g.kt.tracks[i].state) {
                    case TRACK_CONFIRMED: n_confirmed++; break;
                    case TRACK_TENTATIVE: n_tentative++; break;
                    case TRACK_COASTING:  n_coasting++;  break;
                    default: break;
                }
            }
            LOG_INFO("tracker", "frame=%u has_data=%d n_dets=%d tracks(total=%d conf=%d tent=%d coast=%d)",
                     g.frame_id, has_data, n_dets, n_total, n_confirmed, n_tentative, n_coasting);

            /* 有障碍物但没确认track时，额外打印hits_streak信息 */
            if (has_data && n_dets > 0 && n_confirmed == 0) {
                for (int i = 0; i < n_total && i < 5; i++) {
                    const KTrack* t = &g.kt.tracks[i];
                    LOG_INFO("tracker", "  track[%d]: id=%d state=%d hits=%d streak=%d misses=%d age=%d "
                             "pos(%.1f,%.1f) vel(%.1f,%.1f)",
                             i, t->id, t->state, t->hits, t->hits_streak, t->misses, t->age,
                             t->x[0], t->x[1], t->x[2], t->x[3]);
                }
            }
        }

        /* ── Snapshot ego pose for world→body transform (no lock needed, double is atomic enough for tracking) ── */
        const double ego_h = g.ego_heading;
        const double ego_xx = g.ego_x;
        const double ego_yy = g.ego_y;
        const double ego_zz = g.ego_z;
        const double ch_out = cos(ego_h);
        const double sh_out = sin(ego_h);

        /* ── Step d: Build cJSON output ── */
        cJSON* root      = cJSON_CreateObject();
        cJSON* j_objects = cJSON_AddArrayToObject(root, "objects");

        cJSON_AddNumberToObject(root, "frame_id",     (double)g.frame_id);
        cJSON_AddNumberToObject(root, "timestamp_us", (double)clock_now_us());
        cJSON_AddBoolToObject(root, "degraded",
            input_stale || ego_stale || obs_partial_invalid);
        cJSON_AddNumberToObject(root, "input_age_ms", input_age_ms);
        cJSON_AddNumberToObject(root, "ego_age_ms", ego_age_ms);
        cJSON_AddNumberToObject(root, "invalid_input_count",
                                (double)g.invalid_input_count);
        /* 置信度随输入龄期衰减，超龄清零（与 degraded 同口径） */
        const double conf_decay = input_stale ? 0.0
            : (input_age_ms > 0.0 ? 1.0 - input_age_ms / TRACKER_INPUT_STALE_MS : 1.0);

        for (int i = 0; !ego_stale && i < g.kt.n_tracks; i++) {
            const KTrack* trk = &g.kt.tracks[i];
            if (trk->state != TRACK_CONFIRMED) continue;

            /* world-frame absolute state from Kalman filter */
            const double wx = trk->x[0];
            const double wy = trk->x[1];
            const double wvx = trk->x[2];
            const double wvy = trk->x[3];
            const float speed = sqrtf(wvx * wvx + wvy * wvy);

            /* ── Static / dynamic classification ── */
            int sidx = static_cache_find_or_create(trk->id);
            if (sidx >= 0) {
                if (speed < STATIC_SPEED_THRESHOLD) {
                    g.static_cache[sidx].counter++;
                } else {
                    g.static_cache[sidx].counter = 0;
                }
            }
            const int is_static = (sidx >= 0 &&
                (unsigned int)g.static_cache[sidx].counter >= STATIC_FRAMES_MIN) ? 1 : 0;

            /* world → body (Ego-centered, x-forward, y-left) */
            const double dx = wx - ego_xx;
            const double dy = wy - ego_yy;
            const double bx = dx * ch_out + dy * sh_out;
            const double by = -dx * sh_out + dy * ch_out;
            /* absolute velocity (inertial) projected onto body axes */
            const double bvx = wvx * ch_out + wvy * sh_out;
            const double bvy = -wvx * sh_out + wvy * ch_out;

            double bheading = (double)trk->heading - ego_h;
            while (bheading >  M_PI) bheading -= 2.0 * M_PI;
            while (bheading < -M_PI) bheading += 2.0 * M_PI;

            cJSON* obj = cJSON_CreateObject();
            cJSON_AddNumberToObject(obj, "id",         (double)trk->id);
            cJSON_AddNumberToObject(obj, "track_age",  (double)trk->age);
            cJSON_AddStringToObject(obj, "type",       type_to_string(trk->cls));
            cJSON_AddNumberToObject(obj, "x",          bx);
            cJSON_AddNumberToObject(obj, "y",          by);
            cJSON_AddNumberToObject(obj, "z",          (double)trk->z - ego_zz);
            cJSON_AddNumberToObject(obj, "vx",         bvx);
            cJSON_AddNumberToObject(obj, "vy",         bvy);
            cJSON_AddNumberToObject(obj, "vz",         0.0);
            cJSON_AddNumberToObject(obj, "ax",         0.0);
            cJSON_AddNumberToObject(obj, "ay",         0.0);
            cJSON_AddNumberToObject(obj, "heading",    bheading);
            cJSON_AddNumberToObject(obj, "width",      (double)trk->width);
            cJSON_AddNumberToObject(obj, "length",     (double)trk->length);
            cJSON_AddNumberToObject(obj, "height",     (trk->height > 0.05f) ? (double)trk->height : 1.5);
            cJSON_AddNumberToObject(obj, "confidence",
                                    (double)trk->confidence * conf_decay);
            cJSON_AddNumberToObject(obj, "misses", (double)trk->misses);
            cJSON_AddNumberToObject(obj, "lane_id",    -1);
            cJSON_AddBoolToObject(obj,  "is_static",   is_static);
            cJSON_AddBoolToObject(obj,  "is_on_road",  1);

            cJSON_AddItemToArray(j_objects, obj);
        }

        /* ── Prune stale static cache entries ── */
        static_cache_prune();

        /* ── 日志：输出障碍物计数 ── */
        {
            int out_count = cJSON_GetArraySize(j_objects);
            if (out_count > 0 || g.frame_id % 10 == 0) {
                LOG_INFO("tracker", "publishing %d tracked objects (frame=%u)", out_count, g.frame_id);
            }
        }

        /* ── Publish ── */
        char* json_str = cJSON_PrintUnformatted(root);
        if (json_str) {
            transport_publish(g.transport, TRACKER_TOPIC_OUT,
                              json_str, (uint32_t)strlen(json_str) + 1);
            free(json_str);
        }
        cJSON_Delete(root);

        g.frame_id++;
    }

    LOG_INFO("tracker", "stopped (%u frames)", g.frame_id);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface tracker_vtable = {
    .execute = tracker_execute,
};

/* ── NodePlugin lifecycle ────────────────────────────────────── */
static const char* s_inputs[]  = { TRACKER_TOPIC_IN, TRACKER_TOPIC_EGO, NULL };
static const char* s_outputs[] = { TRACKER_TOPIC_OUT, NULL };

static NodePlugin s_plugin;

static int tracker_init(MessageBus* bus, Transport* transport,
                        DiscoveryManager* discovery, Scheduler* scheduler,
                        const char* params_json) {
    (void)bus;

    memset(&g, 0, sizeof(g));
    g.init_wall_us = clock_now_monotonic_wall_us();
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;

    g.rate_hz = TRACKER_DEFAULT_HZ;

    /* params 契约（⑫ R7/R8 表驱动单源 + 波6量程交集）：只认
     * rate_hz 一键，量程 [1,200] = ⑮ kalman dt=1/rate∈(0,1]
     * 要求 rate>=1（0.1 会给 dt=10 出域）∩ ⑫ 上限 200。
     * （params_contract.h）——未知/重复/类型错/量程外/垃圾 JSON/
     * 尾随垃圾（{"rate_hz":10}XYZ 旧 cJSON_Parse 接受后半截
     * 静默丢弃）一律 init 失败。pipeline 配置核过只传 rate_hz。 */
    {
        static const ParamSpec kSpecs[] = {
            {"rate_hz", PARAM_DOUBLE, 1.0, 200.0, 0, 0, 0, NULL},
        };
        cJSON* root = NULL;
        if (params_contract_parse("tracker", params_json, kSpecs, 1,
                                  &root) != 0)
            return -1;
        if (root) {
            cJSON* j = cJSON_GetObjectItem(root, "rate_hz");
            if (j) g.rate_hz = (float)j->valuedouble;
            cJSON_Delete(root);
        }
    }
    /* 量程已由 params 契约表校验 [1,200]（波6交集，见上）；
     * 此处保留作纵深。 */
    if (!(g.rate_hz >= 1.0f) || g.rate_hz > 200.0f) {
        LOG_WARN("tracker", "invalid rate_hz %.3f", (double)g.rate_hz);
        return -1;
    }

    /* mutex 须在订阅前初始化：回调一到就 lock（与 prediction R5
     * 同口径，旧序靠静态零初始化侥幸）。 */
    pthread_mutex_init(&g.mutex, NULL);

    /* ── Initialize Kalman tracker ── */
    ktracker_init(&g.kt, (double)(1.0 / g.rate_hz));

    /* ── Subscriptions ── */
    transport_subscribe(transport, TRACKER_TOPIC_IN, on_obstacles, NULL);
    transport_subscribe(transport, TRACKER_TOPIC_EGO, on_ego_state, NULL);
    transport_advertise(transport, TRACKER_TOPIC_OUT, 0xDA7A7A11u);

    /* ── Discovery ── */
    discovery_advertise(discovery, TRACKER_TOPIC_IN,  0x0B5A010Eu, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TRACKER_TOPIC_EGO, 0u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TRACKER_TOPIC_OUT, 0xDA7A7A11u, CAP_PUBLISHER, g.rate_hz);

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 喂给调度器 RateControl，与 execute() 内 usleep 周期一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "object_tracker");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)g.rate_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &tracker_vtable, &cfg) != 0) {
        LOG_WARN("tracker", "task_base_init failed");
        return -1;
    }

    LOG_INFO("tracker", "initialized (%.1f Hz, dt=%.3f s)", g.rate_hz, g.kt.dt);
    return 0;
}

static int tracker_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * tracker_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("tracker", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("tracker", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void tracker_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（tracker_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void tracker_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源。节点互斥锁 g.mutex 与 taskbase 无关，
     * 单独销毁。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    pthread_mutex_destroy(&g.mutex);
    LOG_INFO("tracker", "cleanup done");
}

static int tracker_health(void) {
    /* 波6语义合并：⑮ dt 域/health_degraded 诊断（-1）与 ⑫ 输入
     * 新鲜度（1，启动宽限 5s）叠加，任一坏都不报健康。 */
    if (!(g.kt.dt > 0.0)) return -1;
    if (atomic_load(&g.health_degraded)) return -1;
    const uint64_t now = clock_now_monotonic_wall_us();
    if (g.init_wall_us && now - g.init_wall_us < 5000000ULL &&
        !g.last_obs_wall_us) return 0;
    if (!g.last_obs_wall_us || now - g.last_obs_wall_us > 2000000ULL) return 1;
    if (!g.last_ego_wall_us || now - g.last_ego_wall_us > 2000000ULL) return 1;
    return 0;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "object_tracker",
    .version       = "1.0.0",
    .description   = "Multi-object Kalman tracker with static/dynamic classification",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = tracker_init,
    .start         = tracker_start,
    .stop          = tracker_stop,
    .cleanup       = tracker_cleanup,
    .health        = tracker_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
