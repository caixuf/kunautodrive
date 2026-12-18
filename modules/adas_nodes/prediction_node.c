/**
 * prediction_node.c — 地图与交互感知的多模态运动预测节点插件 (Milestone M2)
 *
 * 订阅:
 *   perception/tracked_objects  — 跨帧跟踪目标 (cJSON TrackedObjectList)
 *   fusion/localization         — 自车定位 (cJSON ego pose)
 *   road/geometry               — 道路弯道几何参数 (cJSON)
 *   road/ref_path               — 道路中心参考线折线 (cJSON)
 *
 * 输出:
 *   prediction/tracks           — 多模态轨迹预测列表 (cJSON)
 *
 * 预测模态:
 *   1. Lane Keeping (LK)      — 沿道路曲率与当前车道偏移行驶
 *   2. Cut-in (Left / Right)  — 横向切入自车中心线，评估 t_enter
 *   3. Yield / Decel          — 减速让行模态
 *
 * 参考线三级优雅回退:
 *   Level 1: road/ref_path 样点折线
 *   Level 2: road/geometry 弯道平滑曲线
 *   Level 3: 车体系切线推演
 */

#include "node_plugin.h"
#include "logger.h"
#include "clock_service.h"
#include "content_range_gate.h" /* 量程单源（⑫ R4） */
#include <cjson/cJSON.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* ── Constants ────────────────────────────────────────────────── */
#define PRED_TOPIC_IN_TRACKS    "perception/tracked_objects"
#define PRED_TOPIC_IN_LOC       "fusion/localization"
#define PRED_TOPIC_IN_GEOM      "road/geometry"
#define PRED_TOPIC_IN_REF_PATH  "road/ref_path"
#define PRED_TOPIC_OUT          "prediction/tracks"
#define PRED_DEFAULT_HZ         10.0f

#define PRED_N_WAYPOINTS        10u     /**< 每个模态预测 10 个未来样点 */
#define PRED_WAYPOINT_DT_S      0.5f    /**< 点间距 0.5s */
#define PRED_HORIZON_S          5.0f    /**< 总时域 5.0s */
#define PRED_MAX_KEY_OBJECTS    12u     /**< 最多输出关键动态目标数，控制 JSON 体积 < 16KB */
#define PRED_MAX_REF_PTS        128u    /**< 参考线缓存点上限 */
/* 输入过期阈值：与定位完整性/tracker 同口径 500ms。超龄发空 tracks +
 * degraded，旧轨迹不得 10Hz 无限重发续命。 */
#define PRED_INPUT_STALE_MS     500.0
/* 内容量程门（⑫ R3，R4 单源）：数值只在 content_range_gate.h 定义
 * 一份，此处本地名别名引用，与 tracker/fusion GPS 门同源。 */
#define PRED_EGO_POS_MAX_M      GATE_EGO_POS_MAX_M
#define PRED_EGO_SPEED_MIN      GATE_EGO_SPEED_MIN_MPS
#define PRED_EGO_SPEED_MAX      GATE_EGO_SPEED_MAX_MPS
#define PRED_HEADING_ABS_MAX    GATE_HEADING_ABS_MAX_RAD
#define PRED_OBJ_POS_MAX_M      GATE_OBJ_POS_MAX_M
#define PRED_OBJ_VEL_MAX_MPS    GATE_OBJ_VEL_MAX_MPS
/* geometry/ref_path latch 新鲜度（⑫ R4）：flowsim ref_path 每 cycle
 * 发布（60Hz），与其它输入同 500ms；geometry 变化时发 + 每 150 cycle
 * 重发（2.5s），阈值取 2 倍重发周期。超龄 latch 不再参与推演，
 * 回退下一级参考线并 degraded 显形；从未到达不 degraded（无几何
 * 场景的切线回退是设计内形态，与生产者中途停发可区分）。 */
#define PRED_REF_PATH_STALE_MS  500.0
#define PRED_GEOM_STALE_MS      5000.0

/* ── 参考线样点结构 ─────────────────────────────────────────── */
typedef struct {
    double x;
    double y;
    double h;
    double kappa;
    double s;
} RefPoint;

/* ── Module state ─────────────────────────────────────────────── */
static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    TaskBase    taskbase;
    float       rate_hz;
    uint32_t    frame_id;

    /* ── Latch: tracked objects ── */
    char*         tracks_json;
    volatile int  has_tracks;
    uint64_t      last_tracks_wall_us;
    uint64_t      last_ego_wall_us;
    uint64_t      init_wall_us;
    _Atomic uint32_t invalid_input_count; /* 回调/execute 多线程自增（⑫ R5） */

    /* ── Latch: ego state (world frame) ── */
    double ego_x, ego_y, ego_v, ego_heading;
    volatile int has_ego;

    /* ── Latch: road/geometry ── */
    double curve_start_x;
    double curve_length_m;
    double curve_offset_m;
    double lane_width;
    volatile int has_geom;
    uint64_t last_geom_wall_us;

    /* ── Latch: road/ref_path ── */
    RefPoint ref_pts[PRED_MAX_REF_PTS];
    int      n_ref_pts;
    volatile int has_ref_path;
    volatile int has_ref_ever;     /* 曾提交过 ref 帧（含诚实空帧，⑫ R5） */
    volatile int ref_partial_invalid; /* 当前 latch 帧含坏点/截断（⑫ R5） */
    uint64_t last_ref_wall_us;

    pthread_mutex_t mutex;
} g;

/* ── Callbacks ──────────────────────────────────────────────── */
/* 条目内容有效：x/y/vx/vy 必填数值、有限且在量程内（缺字段默认 0 会
 * 在自车位置造一个静止假目标；1e308 坐标同样是坏帧，⑫ R3）。 */
static int pred_object_fields_valid(cJSON* obj) {
    static const char* keys[4] = {"x", "y", "vx", "vy"};
    static const double lim[4] = {PRED_OBJ_POS_MAX_M, PRED_OBJ_POS_MAX_M,
                                  PRED_OBJ_VEL_MAX_MPS, PRED_OBJ_VEL_MAX_MPS};
    if (!cJSON_IsObject(obj)) return 0;
    for (int i = 0; i < 4; i++) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, keys[i]);
        if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
            fabs(j->valuedouble) > lim[i]) return 0;
    }
    /* 可选字段出现则必须有限且在量程内（⑫ R4，与 tracker obstacle
     * 全字段门同口径同单源）：width=1e308/confidence=5 曾照常入
     * 预测面，注释宣称同口径却只查有限（两席 R3 G1/G3 亲跑实锤）。 */
    static const struct { const char* key; double lo, hi; } opt[6] = {
        {"width",      0.0, GATE_OBJ_DIM_MAX_M},
        {"length",     0.0, GATE_OBJ_DIM_MAX_M},
        {"height",     0.0, GATE_OBJ_DIM_MAX_M},
        {"z",         -GATE_OBJ_Z_MAX_M, GATE_OBJ_Z_MAX_M},
        {"heading",   -PRED_HEADING_ABS_MAX, PRED_HEADING_ABS_MAX},
        {"confidence", GATE_CONFIDENCE_MIN, GATE_CONFIDENCE_MAX},
    };
    for (int i = 0; i < 6; i++) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, opt[i].key);
        if (j && (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
                  j->valuedouble < opt[i].lo || j->valuedouble > opt[i].hi))
            return 0;
    }
    return 1;
}

static void on_tracked_objects(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    /* 内容有效性新鲜度（⑫ R2）：任意非空消息不再 latch+刷龄期。
     * 须是含 objects 数组的 JSON；objects 非空但无一有效条目（且非
     * 上游 degraded 诚实帧）= 坏帧，不刷活。空 objects = 确证无目标，
     * 照常刷新。 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    cJSON* j_objects = root
        ? cJSON_GetObjectItemCaseSensitive(root, "objects") : NULL;
    if (!cJSON_IsArray(j_objects)) {
        atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
        if (root) cJSON_Delete(root);
        return;
    }
    const int n_obj = cJSON_GetArraySize(j_objects);
    if (n_obj > 0) {
        cJSON* j_deg = cJSON_GetObjectItemCaseSensitive(root, "degraded");
        const int upstream_degraded = cJSON_IsBool(j_deg) && cJSON_IsTrue(j_deg);
        int n_valid = 0;
        for (int i = 0; i < n_obj; i++)
            if (pred_object_fields_valid(cJSON_GetArrayItem(j_objects, i)))
                n_valid++;
        if (n_valid == 0 && !upstream_degraded) {
            atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
            cJSON_Delete(root);
            return;
        }
    }
    cJSON_Delete(root);

    char* copy = strdup((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!copy) return;

    pthread_mutex_lock(&g.mutex);
    if (g.tracks_json) free(g.tracks_json);
    g.tracks_json = copy;
    g.has_tracks  = 1;
    g.last_tracks_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.mutex);
}

static void on_localization(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed); return; }

    /* x/y/v/heading 必填且有限才刷新 ego 龄期：旧实现缺字段默认 0，
     * {} 即可把 ego 刷成 (0,0) 且新鲜（⑫ R2）。 */
    cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "heading");
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
        !cJSON_IsNumber(jv) || !cJSON_IsNumber(jh) ||
        !isfinite(jx->valuedouble) || !isfinite(jy->valuedouble) ||
        !isfinite(jv->valuedouble) || !isfinite(jh->valuedouble) ||
        fabs(jx->valuedouble) > PRED_EGO_POS_MAX_M ||
        fabs(jy->valuedouble) > PRED_EGO_POS_MAX_M ||
        fabs(jh->valuedouble) > PRED_HEADING_ABS_MAX ||
        jv->valuedouble < PRED_EGO_SPEED_MIN ||
        jv->valuedouble > PRED_EGO_SPEED_MAX) {
        atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
        cJSON_Delete(root);
        return;
    }
    const double x = jx->valuedouble, y = jy->valuedouble;
    const double v = jv->valuedouble, heading = jh->valuedouble;
    cJSON_Delete(root);
    pthread_mutex_lock(&g.mutex);
    g.last_ego_wall_us = clock_now_monotonic_wall_us();
    g.ego_x       = x;
    g.ego_y       = y;
    g.ego_v       = v;
    g.ego_heading = heading;
    g.has_ego     = 1;
    pthread_mutex_unlock(&g.mutex);
}

static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed); return; }

    /* 内容门（⑫ R3）：四字段生产者恒发，必填有限+量程；坏帧不 latch
     * has_geom、不覆盖旧几何（旧实现缺字段默认 0 照样置 has_geom，
     * 1e308 弯道参数直入参考线推演）。lane_width 合法域 (1,10]，
     * curve_length_m >= 0（0 = 无弯道段，合法）。 */
    cJSON* jcsx = cJSON_GetObjectItemCaseSensitive(root, "curve_start_x");
    cJSON* jclen = cJSON_GetObjectItemCaseSensitive(root, "curve_length_m");
    cJSON* jcoff = cJSON_GetObjectItemCaseSensitive(root, "curve_offset_m");
    cJSON* jlw = cJSON_GetObjectItemCaseSensitive(root, "lane_width");
    if (!cJSON_IsNumber(jcsx) || !cJSON_IsNumber(jclen) ||
        !cJSON_IsNumber(jcoff) || !cJSON_IsNumber(jlw) ||
        !isfinite(jcsx->valuedouble) || !isfinite(jclen->valuedouble) ||
        !isfinite(jcoff->valuedouble) || !isfinite(jlw->valuedouble) ||
        fabs(jcsx->valuedouble) > PRED_EGO_POS_MAX_M ||
        jclen->valuedouble < 0.0 || jclen->valuedouble > PRED_EGO_POS_MAX_M ||
        fabs(jcoff->valuedouble) > PRED_OBJ_POS_MAX_M ||
        jlw->valuedouble <= 1.0 || jlw->valuedouble > 10.0) {
        atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
        cJSON_Delete(root);
        return;
    }
    const double csx = jcsx->valuedouble, clen = jclen->valuedouble;
    const double coff = jcoff->valuedouble, lw = jlw->valuedouble;
    cJSON_Delete(root);

    pthread_mutex_lock(&g.mutex);
    g.curve_start_x  = csx;
    g.curve_length_m = clen;
    g.curve_offset_m = coff;
    g.lane_width     = lw;
    g.has_geom       = 1;
    g.last_geom_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.mutex);
}

static void on_ref_path(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) { atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed); return; }

    cJSON* pts_arr = cJSON_GetObjectItemCaseSensitive(root, "points");
    if (!cJSON_IsArray(pts_arr)) {
        atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
        cJSON_Delete(root);
        return;
    }
    {
        const int n_total = cJSON_GetArraySize(pts_arr);
        int n = n_total;
        if (n > (int)PRED_MAX_REF_PTS) n = (int)PRED_MAX_REF_PTS;
        /* 截断/坏点不再静默干净提交（⑫ R5）：本帧 partial 标记随
         * latch 发布 degraded，直到下一干净帧覆盖。 */
        int n_bad = (n_total > n) ? (n_total - n) : 0;

        /* 先解析到临时表再提交（⑫ R4）：非空但有效点 <2 = 坏帧，
         * 不覆盖旧参考线、不刷新龄期（与 geometry 坏帧同口径，旧
         * 实现直接清 latch）；空数组 = 生产者诚实声明无 route，
         * 照常清 latch 并刷新龄期，不与停发混淆。 */
        RefPoint tmp[PRED_MAX_REF_PTS];
        int n_tmp = 0;
        double accum_s = 0.0;
        double prev_x = 0.0, prev_y = 0.0;

        for (int i = 0; i < n; i++) {
            cJSON* pt = cJSON_GetArrayItem(pts_arr, i);
            if (!pt) continue;
            cJSON* jx = cJSON_GetObjectItemCaseSensitive(pt, "x");
            cJSON* jy = cJSON_GetObjectItemCaseSensitive(pt, "y");
            cJSON* jh = cJSON_GetObjectItemCaseSensitive(pt, "h");
            cJSON* jk = cJSON_GetObjectItemCaseSensitive(pt, "kappa");
            cJSON* js = cJSON_GetObjectItemCaseSensitive(pt, "rs");
            /* 内容门（⑫ R3）：x/y 必填有限+量程，h/kappa/rs 出现须有限
             * （旧实现 1e308 样点直入折线，Frenet 投影全毒化）。
             * 坏点跳过计数；全坏时下方 has_ref_path 按实数点判定，
             * 不冒充有参考线。 */
            if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
                !isfinite(jx->valuedouble) || !isfinite(jy->valuedouble) ||
                fabs(jx->valuedouble) > PRED_EGO_POS_MAX_M ||
                fabs(jy->valuedouble) > PRED_EGO_POS_MAX_M ||
                (jh && (!cJSON_IsNumber(jh) || !isfinite(jh->valuedouble) ||
                        fabs(jh->valuedouble) > PRED_HEADING_ABS_MAX)) ||
                (jk && (!cJSON_IsNumber(jk) || !isfinite(jk->valuedouble) ||
                        fabs(jk->valuedouble) > 10.0)) ||
                (js && (!cJSON_IsNumber(js) || !isfinite(js->valuedouble) ||
                        fabs(js->valuedouble) > PRED_EGO_POS_MAX_M))) {
                atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
                n_bad++;
                continue;
            }

            double px = jx->valuedouble;
            double py = jy->valuedouble;
            double ph = cJSON_IsNumber(jh) ? jh->valuedouble : 0.0;
            double pk = cJSON_IsNumber(jk) ? jk->valuedouble : 0.0;

            if (n_tmp == 0) {
                /* 首个有效点锚定 s（坏点跳过后 i!=0 也不从原点算距） */
                accum_s = cJSON_IsNumber(js) ? js->valuedouble : 0.0;
            } else {
                double ds = hypot(px - prev_x, py - prev_y);
                accum_s += ds;
            }
            prev_x = px;
            prev_y = py;

            tmp[n_tmp].x = px;
            tmp[n_tmp].y = py;
            tmp[n_tmp].h = ph;
            tmp[n_tmp].kappa = pk;
            tmp[n_tmp].s = accum_s;
            n_tmp++;
        }
        if (n == 0 || n_tmp >= 2) {
            pthread_mutex_lock(&g.mutex);
            memcpy(g.ref_pts, tmp, sizeof(RefPoint) * (size_t)n_tmp);
            g.n_ref_pts = n_tmp;
            g.has_ref_path = (n_tmp >= 2);
            g.has_ref_ever = 1;
            g.ref_partial_invalid = (n_bad > 0);
            g.last_ref_wall_us = clock_now_monotonic_wall_us();
            pthread_mutex_unlock(&g.mutex);
        } else {
            atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
        }
    }
    cJSON_Delete(root);
}

/* execute 每拍 latch 快照（仅 execute 线程读写，⑫ R5）：新鲜度判定
 * 与被判定数据必须是同一份快照——旧实现只快照标志/时间戳，query
 * 无锁直读 g.ref_pts/curve/ego 字段，与回调 memcpy 竞态可读到撕裂
 * 折线（判定 fresh 的是旧帧、推演读的是新帧一半）。128 点全量
 * 拷贝进快照，query/corridor 只读快照。 */
typedef struct {
    RefPoint ref_pts[PRED_MAX_REF_PTS];
    int      n_ref_pts;
    int      has_ref_path;
    int      ref_fresh;
    int      has_geom;
    int      geom_fresh;
    double   curve_start_x, curve_length_m, curve_offset_m;
    double   ego_x, ego_y, ego_heading;
} PredLatchSnap;
static PredLatchSnap s_snap;

/* ── 参考线几何与 Frenet 投影查询 (三级回退) ─────────────────── */
static void query_ref_line(double s, double* out_rx, double* out_ry, double* out_rh) {
    /* Level 1: road/ref_path 折线样点（两端按切线自然外推，禁止钳位堆积在端点） */
    if (s_snap.ref_fresh && s_snap.has_ref_path && s_snap.n_ref_pts >= 2) {
        if (s <= s_snap.ref_pts[0].s) {
            double h = s_snap.ref_pts[0].h;
            double ds = s - s_snap.ref_pts[0].s;
            *out_rx = s_snap.ref_pts[0].x + ds * cos(h);
            *out_ry = s_snap.ref_pts[0].y + ds * sin(h);
            *out_rh = h;
            return;
        }
        if (s >= s_snap.ref_pts[s_snap.n_ref_pts - 1].s) {
            int last = s_snap.n_ref_pts - 1;
            double h = s_snap.ref_pts[last].h;
            double ds = s - s_snap.ref_pts[last].s;
            *out_rx = s_snap.ref_pts[last].x + ds * cos(h);
            *out_ry = s_snap.ref_pts[last].y + ds * sin(h);
            *out_rh = h;
            return;
        }
        for (int i = 0; i < s_snap.n_ref_pts - 1; i++) {
            if (s >= s_snap.ref_pts[i].s && s <= s_snap.ref_pts[i + 1].s) {
                double ds = s_snap.ref_pts[i + 1].s - s_snap.ref_pts[i].s;
                double u = (ds > 1e-6) ? (s - s_snap.ref_pts[i].s) / ds : 0.0;
                *out_rx = s_snap.ref_pts[i].x + u * (s_snap.ref_pts[i + 1].x - s_snap.ref_pts[i].x);
                *out_ry = s_snap.ref_pts[i].y + u * (s_snap.ref_pts[i + 1].y - s_snap.ref_pts[i].y);
                *out_rh = s_snap.ref_pts[i].h;
                return;
            }
        }
    }

    /* Level 2: road/geometry 平滑弯道曲线 */
    if (s_snap.geom_fresh && s_snap.has_geom && s_snap.curve_length_m > 1.0) {
        double csx = s_snap.curve_start_x;
        double clen = s_snap.curve_length_m;
        double coff = s_snap.curve_offset_m;
        if (s <= csx) {
            *out_rx = s;
            *out_ry = 0.0;
            *out_rh = 0.0;
        } else if (s >= csx + clen) {
            *out_rx = s;
            *out_ry = coff;
            *out_rh = 0.0;
        } else {
            double u = (s - csx) / clen;
            *out_rx = s;
            *out_ry = coff * (3.0 * u * u - 2.0 * u * u * u);
            double dy_ds = (coff * (6.0 * u - 6.0 * u * u)) / clen;
            *out_rh = atan2(dy_ds, 1.0);
        }
        return;
    }

    /* Level 3: 自车车体切线基线 */
    *out_rx = s_snap.ego_x + s * cos(s_snap.ego_heading);
    *out_ry = s_snap.ego_y + s * sin(s_snap.ego_heading);
    *out_rh = s_snap.ego_heading;
}

static int cartesian_to_frenet_corridor(double wx, double wy, double* out_s, double* out_d, double* out_rh) {
    if (s_snap.ref_fresh && s_snap.has_ref_path && s_snap.n_ref_pts >= 2) {
        double min_dist_sq = 1e12;
        double best_s = 0.0;
        double best_rx = 0.0, best_ry = 0.0, best_rh = 0.0;

        for (int i = 0; i < s_snap.n_ref_pts - 1; i++) {
            double x1 = s_snap.ref_pts[i].x, y1 = s_snap.ref_pts[i].y;
            double x2 = s_snap.ref_pts[i + 1].x, y2 = s_snap.ref_pts[i + 1].y;
            double seg_dx = x2 - x1, seg_dy = y2 - y1;
            double seg_len2 = seg_dx * seg_dx + seg_dy * seg_dy;
            double u = (seg_len2 > 1e-6) ? ((wx - x1) * seg_dx + (wy - y1) * seg_dy) / seg_len2 : 0.0;
            if (u < 0.0) u = 0.0;
            if (u > 1.0) u = 1.0;
            double px = x1 + u * seg_dx;
            double py = y1 + u * seg_dy;
            double d2 = (wx - px) * (wx - px) + (wy - py) * (wy - py);
            if (d2 < min_dist_sq) {
                min_dist_sq = d2;
                best_rx = px;
                best_ry = py;
                best_rh = s_snap.ref_pts[i].h;
                best_s = s_snap.ref_pts[i].s + u * hypot(seg_dx, seg_dy);
            }
        }
        *out_s = best_s;
        *out_rh = best_rh;
        double dx = wx - best_rx;
        double dy = wy - best_ry;
        *out_d = -dx * sin(best_rh) + dy * cos(best_rh);
        return (min_dist_sq <= 12.0 * 12.0 && fabs(*out_d) <= 12.0) ? 1 : 0;
    }

    if (s_snap.geom_fresh && s_snap.has_geom && s_snap.curve_length_m > 1.0) {
        double s = wx;
        double rx, ry, rh;
        query_ref_line(s, &rx, &ry, &rh);
        *out_s = s;
        *out_rh = rh;
        double dx = wx - rx;
        double dy = wy - ry;
        *out_d = -dx * sin(rh) + dy * cos(rh);
        return (fabs(*out_d) <= 12.0) ? 1 : 0;
    }

    /* Level 3: 切线投影 */
    double dx = wx - s_snap.ego_x;
    double dy = wy - s_snap.ego_y;
    *out_s = dx * cos(s_snap.ego_heading) + dy * sin(s_snap.ego_heading);
    *out_d = -dx * sin(s_snap.ego_heading) + dy * cos(s_snap.ego_heading);
    *out_rh = s_snap.ego_heading;
    return (fabs(*out_d) <= 12.0) ? 1 : 0;
}

static void frenet_to_cartesian(double s, double d, double* out_wx, double* out_wy) {
    double rx, ry, rh;
    query_ref_line(s, &rx, &ry, &rh);
    *out_wx = rx - d * sin(rh);
    *out_wy = ry + d * cos(rh);
}

/* ── 动态关键目标排序结构 ─────────────────────────────────────── */
typedef struct {
    int    object_id;
    int    is_vehicle;
    double bx, by, bvx, bvy;
    double wx, wy, wvx, wvy;
    double track_age;
    double confidence;
    double dist;
} KeyObject;

static int cmp_key_object(const void* a, const void* b) {
    const KeyObject* ka = (const KeyObject*)a;
    const KeyObject* kb = (const KeyObject*)b;
    if (ka->dist < kb->dist) return -1;
    if (ka->dist > kb->dist) return 1;
    return 0;
}

/* ── 协程执行主循环 ─────────────────────────────────────────── */
static int prediction_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "prediction");

    const long period_us = (long)(1000000.0 / g.rate_hz);

    while (!task->should_stop) {
        usleep((unsigned long)period_us);
        if (task->should_stop) break;

        /* ── 快照输入数据 ── */
        pthread_mutex_lock(&g.mutex);
        const int has_data = g.has_tracks;
        char* tracks_copy = (has_data && g.tracks_json) ? strdup(g.tracks_json) : NULL;
        const double ego_x_snap = g.ego_x;
        const double ego_y_snap = g.ego_y;
        const double ego_v_snap = g.ego_v;
        const double ego_h_snap = g.ego_heading;
        const int has_ego_snap = g.has_ego;
        const uint64_t last_tracks_us = g.last_tracks_wall_us;
        const uint64_t last_ego_us = g.last_ego_wall_us;
        const int has_geom_snap = g.has_geom;
        const int has_ref_snap = g.has_ref_path;
        const int has_ref_ever_snap = g.has_ref_ever;
        const int ref_partial_snap = g.ref_partial_invalid;
        const uint64_t last_geom_us = g.last_geom_wall_us;
        const uint64_t last_ref_us = g.last_ref_wall_us;
        /* latch 数据与标志/龄期同锁快照（⑫ R5），query 只读快照 */
        memcpy(s_snap.ref_pts, g.ref_pts, sizeof(s_snap.ref_pts));
        s_snap.n_ref_pts = g.n_ref_pts;
        s_snap.has_ref_path = g.has_ref_path;
        s_snap.has_geom = g.has_geom;
        s_snap.curve_start_x = g.curve_start_x;
        s_snap.curve_length_m = g.curve_length_m;
        s_snap.curve_offset_m = g.curve_offset_m;
        s_snap.ego_x = g.ego_x;
        s_snap.ego_y = g.ego_y;
        s_snap.ego_heading = g.ego_heading;
        pthread_mutex_unlock(&g.mutex);

        const uint64_t now_wall_us = clock_now_monotonic_wall_us();
        const double input_age_ms = last_tracks_us
            ? (double)(now_wall_us - last_tracks_us) / 1000.0 : -1.0;
        const double ego_age_ms = last_ego_us
            ? (double)(now_wall_us - last_ego_us) / 1000.0 : -1.0;
        const int input_stale = !has_data || input_age_ms < 0.0 ||
            input_age_ms > PRED_INPUT_STALE_MS;
        const int ego_stale = !has_ego_snap || ego_age_ms < 0.0 ||
            ego_age_ms > PRED_INPUT_STALE_MS;
        const double geom_age_ms = last_geom_us
            ? (double)(now_wall_us - last_geom_us) / 1000.0 : -1.0;
        const double ref_age_ms = last_ref_us
            ? (double)(now_wall_us - last_ref_us) / 1000.0 : -1.0;
        s_snap.geom_fresh = has_geom_snap && geom_age_ms >= 0.0 &&
            geom_age_ms <= PRED_GEOM_STALE_MS;
        s_snap.ref_fresh = has_ref_snap && ref_age_ms >= 0.0 &&
            ref_age_ms <= PRED_REF_PATH_STALE_MS;
        /* degraded 只算实际参与推演的那级 latch（⑫ R5，架构席 G2）：
         * ref 新鲜走 Level 1 时 geometry 陈旧不参与，不扩大 degraded
         * （planning 把 degraded 当输入超龄整表清缓存，无关 latch
         * 陈旧会误杀有效预测）。诚实空 ref 帧本身也是 latch：曾到达
         * 后停发与持续声明无 route 须可区分，超龄同样降级（可靠
         * 性席 G1）；从未到达不算（切线回退是设计内形态）。 */
        const int ref_frame_fresh = has_ref_ever_snap && ref_age_ms >= 0.0 &&
            ref_age_ms <= PRED_REF_PATH_STALE_MS;
        const int ref_usable = s_snap.ref_fresh && has_ref_snap;
        const int geom_usable = s_snap.geom_fresh && has_geom_snap &&
            s_snap.curve_length_m > 1.0;
        const int ref_level = ref_usable ? 1 : (geom_usable ? 2 : 3);
        int latch_degraded;
        if (ref_usable) {
            latch_degraded = ref_partial_snap;
        } else if (geom_usable) {
            /* 回退到 geometry：ref 曾有现停发 = 降级；ref 新鲜空帧
             * （诚实无 route）或从未到达走 geometry 是设计内形态 */
            latch_degraded = has_ref_ever_snap && !ref_frame_fresh;
        } else {
            /* geometry 曾到达现停发即降级，不看 curve_length：
             * 直道几何（curve_length<=1）停发后前方是否弯道已
             * 不可知，切线回退冒充确证直道是假健康（⑫ R6）。 */
            latch_degraded =
                (has_ref_ever_snap && !ref_frame_fresh) ||
                (has_geom_snap && !s_snap.geom_fresh);
        }

        /* 过期契约（钉死）：输入/ego 超龄或从未到达 → 发空 tracks +
         * degraded，下游据此清缓存；与「确证无目标」（新鲜空帧、
         * degraded=false）可区分。旧实现 latch 永不过期无限重发，
         * 从未收到则静默不发，两者都让 planning 旧目标永存。 */
        if (input_stale || ego_stale || !tracks_copy) {
            if (tracks_copy) free(tracks_copy);
            cJSON* empty = cJSON_CreateObject();
            cJSON_AddArrayToObject(empty, "tracks");
            cJSON_AddNumberToObject(empty, "frame_id", (double)g.frame_id);
            cJSON_AddNumberToObject(empty, "timestamp_us", (double)clock_now_us());
            cJSON_AddBoolToObject(empty, "degraded", 1);
            cJSON_AddNumberToObject(empty, "input_age_ms", input_age_ms);
            cJSON_AddNumberToObject(empty, "ego_age_ms", ego_age_ms);
            cJSON_AddNumberToObject(empty, "geom_age_ms", geom_age_ms);
            cJSON_AddNumberToObject(empty, "ref_path_age_ms", ref_age_ms);
            cJSON_AddNumberToObject(empty, "ref_level", (double)ref_level);
            cJSON_AddBoolToObject(empty, "ref_partial_invalid", ref_partial_snap);
            cJSON_AddNumberToObject(empty, "invalid_input_count",
                                    (double)atomic_load_explicit(&g.invalid_input_count, memory_order_relaxed));
            char* ejson = cJSON_PrintUnformatted(empty);
            if (ejson) {
                transport_publish(g.transport, PRED_TOPIC_OUT,
                                  ejson, (uint32_t)strlen(ejson) + 1);
                free(ejson);
            }
            cJSON_Delete(empty);
            g.frame_id++;
            continue;
        }

        cJSON* root = cJSON_Parse(tracks_copy);
        free(tracks_copy);
        if (!root) { atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed); continue; }

        /* tracker 自报 degraded 时不拿它的旧目标做预测 */
        cJSON* j_deg = cJSON_GetObjectItemCaseSensitive(root, "degraded");
        const int upstream_degraded = cJSON_IsBool(j_deg) && cJSON_IsTrue(j_deg);

        cJSON* j_objects = cJSON_GetObjectItemCaseSensitive(root, "objects");
        if (!cJSON_IsArray(j_objects)) {
            atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
            cJSON_Delete(root);
            continue;
        }

        const int n_objects = upstream_degraded ? 0 : cJSON_GetArraySize(j_objects);
        KeyObject key_objs[128];
        int n_key = 0;
        int partial_invalid = 0;

        const double ch = cos(ego_h_snap);
        const double sh = sin(ego_h_snap);

        /* 过滤静态目标/非移动障碍物/交通标志，并按距离挑选关键目标 */
        for (int i = 0; i < n_objects && n_key < 128; i++) {
            cJSON* obj = cJSON_GetArrayItem(j_objects, i);
            if (!obj) continue;

            cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, "is_static");
            if (cJSON_IsBool(j) && cJSON_IsTrue(j)) continue;

            cJSON* jtype = cJSON_GetObjectItemCaseSensitive(obj, "type");
            const char* otype = (jtype && cJSON_IsString(jtype) && jtype->valuestring)
                              ? jtype->valuestring : "";
            if (strcmp(otype, "SIGN") == 0 || strcmp(otype, "UNKNOWN") == 0 ||
                strcmp(otype, "CONSTRUCTION") == 0) {
                continue;
            }

            KeyObject ko;
            memset(&ko, 0, sizeof(ko));
            ko.is_vehicle = (strcmp(otype, "PEDESTRIAN") != 0) ? 1 : 0;

            j = cJSON_GetObjectItemCaseSensitive(obj, "id");
            ko.object_id = (j && cJSON_IsNumber(j)) ? (int)j->valuedouble : (i + 1);

            /* x/y/vx/vy 必填有限，缺字段不再默认 0 造假目标；
             * 部分条目坏 → 本帧 degraded（⑫ R2） */
            if (!pred_object_fields_valid(obj)) {
                atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
                partial_invalid = 1;
                continue;
            }
            ko.bx  = cJSON_GetObjectItemCaseSensitive(obj, "x")->valuedouble;
            ko.by  = cJSON_GetObjectItemCaseSensitive(obj, "y")->valuedouble;
            ko.bvx = cJSON_GetObjectItemCaseSensitive(obj, "vx")->valuedouble;
            ko.bvy = cJSON_GetObjectItemCaseSensitive(obj, "vy")->valuedouble;

            j = cJSON_GetObjectItemCaseSensitive(obj, "track_age");
            ko.track_age = (j && cJSON_IsNumber(j)) ? j->valuedouble : 1.0;

            j = cJSON_GetObjectItemCaseSensitive(obj, "confidence");
            /* 缺失置信度不再默认 0.8 冒充可信；随输入龄期衰减并钳 [0,1] */
            ko.confidence = (j && cJSON_IsNumber(j) && isfinite(j->valuedouble))
                ? j->valuedouble : 0.0;
            if (ko.confidence < 0.0) ko.confidence = 0.0;
            if (ko.confidence > 1.0) ko.confidence = 1.0;
            ko.confidence *= (input_age_ms > 0.0)
                ? (1.0 - input_age_ms / PRED_INPUT_STALE_MS) : 1.0;

            /* 车体系 (bx, by) -> 世界系 (wx, wy) */
            if (has_ego_snap) {
                ko.wx  = ego_x_snap + ko.bx * ch - ko.by * sh;
                ko.wy  = ego_y_snap + ko.bx * sh + ko.by * ch;
                ko.wvx = ko.bvx * ch - ko.bvy * sh;
                ko.wvy = ko.bvx * sh + ko.bvy * ch;
            } else {
                ko.wx  = ko.bx;
                ko.wy  = ko.by;
                ko.wvx = ko.bvx;
                ko.wvy = ko.bvy;
            }

            if (!isfinite(ko.bx) || !isfinite(ko.by) ||
                !isfinite(ko.bvx) || !isfinite(ko.bvy)) {
                atomic_fetch_add_explicit(&g.invalid_input_count, 1u, memory_order_relaxed);
                continue;
            }
            ko.dist = hypot(ko.bx, ko.by);
            if (ko.dist > 95.0 || hypot(ko.wvx, ko.wvy) < 0.8) continue;
            key_objs[n_key++] = ko;
        }

        /* 按与自车距离排序，截取前 PRED_MAX_KEY_OBJECTS 个目标控制 JSON 大小 */
        if (n_key > 1) {
            qsort(key_objs, (size_t)n_key, sizeof(KeyObject), cmp_key_object);
        }
        if (n_key > (int)PRED_MAX_KEY_OBJECTS) {
            n_key = (int)PRED_MAX_KEY_OBJECTS;
        }

        /* ── 构建输出 cJSON ── */
        cJSON* out_root = cJSON_CreateObject();
        cJSON* j_tracks = cJSON_AddArrayToObject(out_root, "tracks");

        cJSON_AddNumberToObject(out_root, "frame_id",     (double)g.frame_id);
        cJSON_AddNumberToObject(out_root, "timestamp_us", (double)clock_now_us());
        cJSON_AddBoolToObject(out_root, "degraded",
            upstream_degraded || partial_invalid || latch_degraded);
        cJSON_AddNumberToObject(out_root, "ref_level", (double)ref_level);
        cJSON_AddBoolToObject(out_root, "ref_partial_invalid", ref_partial_snap);
        cJSON_AddNumberToObject(out_root, "input_age_ms", input_age_ms);
        cJSON_AddNumberToObject(out_root, "ego_age_ms", ego_age_ms);
        cJSON_AddNumberToObject(out_root, "geom_age_ms", geom_age_ms);
        cJSON_AddNumberToObject(out_root, "ref_path_age_ms", ref_age_ms);
        cJSON_AddNumberToObject(out_root, "invalid_input_count",
                                (double)atomic_load_explicit(&g.invalid_input_count, memory_order_relaxed));

        double ego_s = 0.0, ego_d = 0.0, ego_rh = 0.0;
        cartesian_to_frenet_corridor(ego_x_snap, ego_y_snap, &ego_s, &ego_d, &ego_rh);

        for (int i = 0; i < n_key; i++) {
            const KeyObject* ko = &key_objs[i];

            double s = 0.0, d = 0.0, ref_h = 0.0;
            const int on_corridor = cartesian_to_frenet_corridor(ko->wx, ko->wy, &s, &d, &ref_h);

            cJSON* track_entry = cJSON_CreateObject();
            cJSON_AddNumberToObject(track_entry, "object_id",  (double)ko->object_id);
            cJSON_AddNumberToObject(track_entry, "confidence", ko->confidence);
            cJSON_AddNumberToObject(track_entry, "horizon_s",  (double)PRED_HORIZON_S);
            cJSON_AddNumberToObject(track_entry, "wx",         ko->wx);
            cJSON_AddNumberToObject(track_entry, "wy",         ko->wy);

            cJSON* j_trajs = cJSON_AddArrayToObject(track_entry, "trajectories");

            if (!on_corridor) {
                /* 走廊外/横向交叉路口来车：沿自身速度矢量常量外推，禁止钳位贴回自车参考线 */
                const double spd_w = hypot(ko->wvx, ko->wvy);
                cJSON* traj = cJSON_CreateObject();
                cJSON_AddNumberToObject(traj, "prob", 1.0);
                cJSON_AddStringToObject(traj, "intent", "lane_keep");
                cJSON_AddNumberToObject(traj, "t_enter", 0.0);

                cJSON* wps = cJSON_CreateArray();
                cJSON* world_wps = cJSON_CreateArray();
                for (unsigned int step = 1; step <= PRED_N_WAYPOINTS; step++) {
                    double t = (double)step * (double)PRED_WAYPOINT_DT_S;
                    double wxt = ko->wx + ko->wvx * t;
                    double wyt = ko->wy + ko->wvy * t;
                    double dx = wxt - ego_x_snap;
                    double dy = wyt - ego_y_snap;
                    double bxt = dx * ch + dy * sh;
                    double byt = -dx * sh + dy * ch;

                    cJSON* wp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(bxt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(byt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(spd_w));
                    cJSON_AddItemToArray(wps, wp);

                    cJSON* wwp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wxt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wyt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(spd_w));
                    cJSON_AddItemToArray(world_wps, wwp);
                }
                cJSON_AddItemToObject(traj, "waypoints", wps);
                cJSON_AddItemToObject(traj, "world_waypoints", world_wps);
                cJSON_AddItemToArray(j_trajs, traj);
                cJSON_AddItemToArray(j_tracks, track_entry);
                continue;
            }

            /* Frenet 纵向与横向速度 */
            double vs = ko->wvx * cos(ref_h) + ko->wvy * sin(ref_h);
            double vd = -ko->wvx * sin(ref_h) + ko->wvy * cos(ref_h);

            double delta_s = s - ego_s;
            double delta_v = vs - ego_v_snap;
            double lat_to_ego = d - ego_d;

            /* 动态贝叶斯多模态概率评估（仅同向邻车道机动车辆触发 Cut-in 预测） */
            const int is_left = (lat_to_ego > 0.0);
            const double vd_towards_ego = is_left ? -vd : vd;
            const int can_cutin = ko->is_vehicle &&
                                  (vs > 1.0) &&
                                  (fabs(lat_to_ego) >= 1.2) && (fabs(lat_to_ego) <= 6.5) &&
                                  (delta_s > -6.0) && (delta_s < 85.0);

            double p_cutin = 0.0;
            if (can_cutin) {
                double z = 4.0 * (vd_towards_ego - 0.25);
                p_cutin = 1.0 / (1.0 + exp(-fmax(-8.0, fmin(8.0, z))));
                if (p_cutin < 0.03) p_cutin = 0.03;
                if (p_cutin > 0.85) p_cutin = 0.85;
            }

            double p_yield = 0.05;
            if (delta_s > 0.0 && delta_s < 35.0 && delta_v < -0.5 && vs > 0.5) {
                p_yield = 0.25 * (1.0 - delta_s / 35.0);
            }
            if (p_yield < 0.05) p_yield = 0.05;
            if (p_yield > 0.30) p_yield = 0.30;

            double p_lk = 1.0 - p_cutin - p_yield;
            if (p_lk < 0.05) p_lk = 0.05;
            double p_sum = p_lk + p_cutin + p_yield;
            p_lk /= p_sum;
            p_cutin /= p_sum;
            p_yield /= p_sum;

            /* 模态 1: Lane Keeping (沿道路曲率与当前偏移保持) */
            {
                cJSON* traj = cJSON_CreateObject();
                cJSON_AddNumberToObject(traj, "prob", p_lk);
                cJSON_AddStringToObject(traj, "intent", "lane_keep");
                cJSON_AddNumberToObject(traj, "t_enter", 0.0);

                cJSON* wps = cJSON_CreateArray();
                cJSON* world_wps = cJSON_CreateArray();
                for (unsigned int step = 1; step <= PRED_N_WAYPOINTS; step++) {
                    double t = (double)step * (double)PRED_WAYPOINT_DT_S;
                    double st = s + vs * t;
                    double dt_lat = d;
                    double wxt, wyt;
                    frenet_to_cartesian(st, dt_lat, &wxt, &wyt);

                    /* 转回车体系 (bx, by) 保持兼容 */
                    double dx = wxt - ego_x_snap;
                    double dy = wyt - ego_y_snap;
                    double bxt = dx * ch + dy * sh;
                    double byt = -dx * sh + dy * ch;

                    cJSON* wp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(bxt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(byt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(vs));
                    cJSON_AddItemToArray(wps, wp);

                    cJSON* wwp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wxt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wyt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(vs));
                    cJSON_AddItemToArray(world_wps, wwp);
                }
                cJSON_AddItemToObject(traj, "waypoints", wps);
                cJSON_AddItemToObject(traj, "world_waypoints", world_wps);
                cJSON_AddItemToArray(j_trajs, traj);
            }

            /* 模态 2: Cut-in (切入自车当前横向车道中心线 d -> ego_d) */
            if (can_cutin && p_cutin > 0.0) {
                cJSON* traj = cJSON_CreateObject();
                cJSON_AddNumberToObject(traj, "prob", p_cutin);
                cJSON_AddStringToObject(traj, "intent", is_left ? "cut_in_left" : "cut_in_right");

                double t_enter = 2.0; /* 默认 2.0s */
                cJSON* wps = cJSON_CreateArray();
                cJSON* world_wps = cJSON_CreateArray();
                for (unsigned int step = 1; step <= PRED_N_WAYPOINTS; step++) {
                    double t = (double)step * (double)PRED_WAYPOINT_DT_S;
                    double st = s + vs * t;
                    /* 平滑五次多项式从当前偏移切入 ego_d */
                    double tau = fmin(1.0, t / 2.5);
                    double s5 = 10.0 * tau * tau * tau - 15.0 * tau * tau * tau * tau + 6.0 * tau * tau * tau * tau * tau;
                    double dt_lat = ego_d + lat_to_ego * (1.0 - s5);
                    if (fabs(dt_lat - ego_d) <= 1.0 && t_enter > 10.0) {
                        t_enter = t;
                    }

                    double wxt, wyt;
                    frenet_to_cartesian(st, dt_lat, &wxt, &wyt);
                    double dx = wxt - ego_x_snap;
                    double dy = wyt - ego_y_snap;
                    double bxt = dx * ch + dy * sh;
                    double byt = -dx * sh + dy * ch;

                    cJSON* wp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(bxt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(byt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(vs));
                    cJSON_AddItemToArray(wps, wp);

                    cJSON* wwp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wxt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wyt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(vs));
                    cJSON_AddItemToArray(world_wps, wwp);
                }
                cJSON_AddNumberToObject(traj, "t_enter", t_enter);
                cJSON_AddItemToObject(traj, "waypoints", wps);
                cJSON_AddItemToObject(traj, "world_waypoints", world_wps);
                cJSON_AddItemToArray(j_trajs, traj);
            }

            /* 模态 3: Yield / Decel (让行减速) */
            {
                cJSON* traj = cJSON_CreateObject();
                cJSON_AddNumberToObject(traj, "prob", p_yield);
                cJSON_AddStringToObject(traj, "intent", "yield_decel");
                cJSON_AddNumberToObject(traj, "t_enter", 0.0);

                cJSON* wps = cJSON_CreateArray();
                cJSON* world_wps = cJSON_CreateArray();
                for (unsigned int step = 1; step <= PRED_N_WAYPOINTS; step++) {
                    double t = (double)step * (double)PRED_WAYPOINT_DT_S;
                    double vt = fmax(0.0, vs - 1.2 * t);
                    double st = s + vs * t - 0.5 * 1.2 * t * t;
                    double dt_lat = d;

                    double wxt, wyt;
                    frenet_to_cartesian(st, dt_lat, &wxt, &wyt);
                    double dx = wxt - ego_x_snap;
                    double dy = wyt - ego_y_snap;
                    double bxt = dx * ch + dy * sh;
                    double byt = -dx * sh + dy * ch;

                    cJSON* wp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(bxt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(byt));
                    cJSON_AddItemToArray(wp, cJSON_CreateNumber(vt));
                    cJSON_AddItemToArray(wps, wp);

                    cJSON* wwp = cJSON_CreateArray();
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wxt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(wyt));
                    cJSON_AddItemToArray(wwp, cJSON_CreateNumber(vt));
                    cJSON_AddItemToArray(world_wps, wwp);
                }
                cJSON_AddItemToObject(traj, "waypoints", wps);
                cJSON_AddItemToObject(traj, "world_waypoints", world_wps);
                cJSON_AddItemToArray(j_trajs, traj);
            }

            cJSON_AddItemToArray(j_tracks, track_entry);
        }

        /* ── 发布预测结果 ── */
        char* json_str = cJSON_PrintUnformatted(out_root);
        if (json_str) {
            transport_publish(g.transport, PRED_TOPIC_OUT,
                              (const uint8_t*)json_str, (uint32_t)strlen(json_str) + 1);
            free(json_str);
        }

        cJSON_Delete(out_root);
        cJSON_Delete(root);
        g.frame_id++;
    }

    LOG_INFO("prediction", "stopped (%u frames)", g.frame_id);
    return 0;
}

static const TaskInterface prediction_vtable = {
    .execute = prediction_execute,
};

/* ── NodePlugin lifecycle ────────────────────────────────────── */
static const char* s_inputs[]  = {
    PRED_TOPIC_IN_TRACKS,
    PRED_TOPIC_IN_LOC,
    PRED_TOPIC_IN_GEOM,
    PRED_TOPIC_IN_REF_PATH,
    NULL
};
static const char* s_outputs[] = { PRED_TOPIC_OUT, NULL };

static NodePlugin s_plugin;

static int prediction_init(MessageBus* bus, Transport* transport,
                           DiscoveryManager* discovery, Scheduler* scheduler,
                           const char* params_json) {
    (void)bus;

    memset(&g, 0, sizeof(g));
    g.init_wall_us = clock_now_monotonic_wall_us();
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;

    g.rate_hz = PRED_DEFAULT_HZ;

    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (!p || !cJSON_IsObject(p)) {
            LOG_WARN("prediction", "params_json parse failed / not an object");
            cJSON_Delete(p);
            return -1;
        }
        /* 参数契约覆盖全部入口（⑫ R7）：本节点只认 rate_hz 一键，
         * 未知键/重复键与 PF 同口径拒绝点名——拼错 rate_hzz 静默
         * 走默认、重复键后一个静默无效，与类型不符同族。pipeline
         * 配置核过只传 rate_hz（config/pipeline*.json）。 */
        int seen_rate_hz = 0;
        for (cJSON* k = p->child; k; k = k->next) {
            if (!k->string || strcmp(k->string, "rate_hz") != 0) {
                LOG_WARN("prediction", "unknown param '%s'",
                         k->string ? k->string : "?");
                cJSON_Delete(p);
                return -1;
            }
            if (seen_rate_hz) {
                LOG_WARN("prediction", "duplicate param 'rate_hz'");
                cJSON_Delete(p);
                return -1;
            }
            seen_rate_hz = 1;
            /* 类型不符静默走默认与拼错键同族（⑫ R6） */
            if (!cJSON_IsNumber(k) || !isfinite(k->valuedouble)) {
                LOG_WARN("prediction", "rate_hz has wrong type/value");
                cJSON_Delete(p);
                return -1;
            }
            g.rate_hz = (float)k->valuedouble;
        }
        cJSON_Delete(p);
    }

    /* 下限 0.1Hz：rate 任意小正数时 period_us=1e6/rate 超 long
     * 范围是 UB（⑫ R6，旧门只查 >0）。 */
    if (!(g.rate_hz >= 0.1f) || g.rate_hz > 200.0f) {
        LOG_WARN("prediction", "invalid rate_hz %.3f", (double)g.rate_hz);
        return -1;
    }
    /* mutex 须在订阅前初始化：回调一到就 lock（⑫ R5，旧序靠静态
     * 零初始化在 glibc 上等价 INITIALIZER 侥幸成立） */
    pthread_mutex_init(&g.mutex, NULL);

    /* ── Subscriptions ── */
    transport_subscribe(transport, PRED_TOPIC_IN_TRACKS,   on_tracked_objects, NULL);
    transport_subscribe(transport, PRED_TOPIC_IN_LOC,      on_localization,    NULL);
    transport_subscribe(transport, PRED_TOPIC_IN_GEOM,     on_road_geometry,   NULL);
    transport_subscribe(transport, PRED_TOPIC_IN_REF_PATH, on_ref_path,        NULL);
    transport_advertise(transport, PRED_TOPIC_OUT, 0x3A7B1C2Du);

    /* ── Discovery ── */
    discovery_advertise(discovery, PRED_TOPIC_IN_TRACKS,   0xDA7A7A11u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, PRED_TOPIC_IN_LOC,      0xF0ED10C0u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, PRED_TOPIC_IN_GEOM,     0u,          CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, PRED_TOPIC_IN_REF_PATH, 0u,          CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, PRED_TOPIC_OUT,         0xB8A3C4D5u, CAP_PUBLISHER,  g.rate_hz);

    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "prediction");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)g.rate_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &prediction_vtable, &cfg) != 0) {
        LOG_WARN("prediction", "task_base_init failed");
        return -1;
    }

    LOG_INFO("prediction", "initialized (%.1f Hz, map-aware multi-modal)", g.rate_hz);
    return 0;
}

static int prediction_start(void) {
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("prediction", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("prediction", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void prediction_stop(void) {
    task_stop(&g.taskbase);
}

static void prediction_cleanup(void) {
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    pthread_mutex_destroy(&g.mutex);
    if (g.tracks_json) {
        free(g.tracks_json);
        g.tracks_json = NULL;
    }
    LOG_INFO("prediction", "cleanup done");
}

static int prediction_health(void) {
    const uint64_t now = clock_now_monotonic_wall_us();
    if (g.init_wall_us && now - g.init_wall_us < 5000000ULL &&
        !g.last_tracks_wall_us) return 0;
    if (!g.last_tracks_wall_us || now - g.last_tracks_wall_us > 2000000ULL) return 1;
    if (!g.last_ego_wall_us || now - g.last_ego_wall_us > 2000000ULL) return 1;
    return 0;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "prediction",
    .version       = "1.0.0",
    .description   = "Map-aware multi-modal motion prediction (LK/Cut-in/Yield)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = prediction_init,
    .start         = prediction_start,
    .stop          = prediction_stop,
    .cleanup       = prediction_cleanup,
    .health        = prediction_health,
    .taskbase      = &g.taskbase,
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
