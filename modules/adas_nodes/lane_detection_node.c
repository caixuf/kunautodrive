/**
 * lane_detection_node.c — Lane detection node plugin (sandbox)
 *
 * Sandbox: generates virtual lane boundaries from road/geometry scene data.
 * Real version (HAVE_CV): would do Canny edge detection + Hough transform
 * on camera image to detect lane markings.
 *
 * Input topics:  road/geometry      — JSON road curve + lane params (from flowsim_node)
 *                vehicle/state      — ego x-position for curve evaluation
 * Output topics: perception/lanes   — JSON object:
 *                {frame_id, timestamp_us, ego:{x,y,heading}, model_frame,
 *                 boundaries:[{lane_id, type, coeffs, pts, range, confidence,
 *                              is_synthetic}]}
 *
 * 每个 boundary 除 coeffs（"沿世界 +x 的 y(x)"三次多项式模型）外，另带 pts：
 * 世界 ENU 折线（沿自车 heading 前向采样），供 3D 前端直接绘制而不必反解
 * 多项式。coeffs 保留以兼容既有消费者。
 *
 * Sandbox algorithm:
 *   From road_geometry JSON (curve_start_x, curve_length_m, curve_offset_m,
 *   lane_width, lane_count), generate lane_count+1 boundaries spanning
 *   from -(lane_count/2)*lane_width to (lane_count/2)*lane_width, stepped
 *   by lane_width. Each boundary gets cubic polynomial coefficients fit
 *   to the smoothstep road center curve plus its lateral offset.
 *   confidence = 1.0 (ground truth from scenario).
 *
 * NodePlugin interface, compiled to liblane_detection_node.so.
 */

#include "node_plugin.h"
#include "clock_service.h"
#include "perception_contract.h"  /* ⑪ 出口失败语义契约 */
#include "transport.h"
#include "discovery.h"
#include "logger.h"
#include <cjson/cJSON.h>

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* ── Type IDs for discovery/advertising ──────────────────── */
#define PERCEPTION_LANES_TYPE_ID  0x4C414E45u  /* "LANE" */
#define ROAD_GEOMETRY_TYPE_ID     0x80AD5C12u

/* ── Node local state ────────────────────────────────────── */

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 lane_detection_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;

    /* Road geometry cache (from road/geometry callback) */
    double curve_start_x;
    double curve_length_m;
    double curve_offset_m;
    double lane_width;
    int    lane_count;
    volatile int has_road_geometry;

    uint32_t frame_id;
    double   frequency_hz;

    /* Current ego pose — used for evaluating the road curve and for placing
     * the world-frame `pts` polyline. Updated from vehicle/state so the lane
     * boundaries track correctly as the vehicle moves. */
    double ego_x;
    double ego_y;
    double ego_heading;
    volatile int has_ego_x;
    /* ⑪ 出口契约：输入到达 / 最近成功发帧 / 启动时刻 / 停发计数 */
    uint64_t last_road_geometry_wall_us; /* monotonic 到达（新鲜度） */
    uint64_t last_ego_us;                /* sim 域到达（出口打戳） */
    uint64_t last_ego_wall_us;           /* monotonic 到达（新鲜度） */
    uint64_t last_publish_wall_us;       /* monotonic（health） */
    uint64_t started_wall_us;            /* monotonic init 时刻（health 宽限） */
    uint32_t stale_drop_count;
    uint32_t bad_frame_count;
    uint32_t truncated_events; /* R13 边界截断帧数 */
} g;

/* ── Smoothstep road center (matches road_geometry.h) ───── */
static inline double road_center_y_at(double x) {
    if (g.curve_length_m <= 0.0 || g.curve_offset_m == 0.0) return 0.0;
    if (x <= g.curve_start_x) return 0.0;
    double t = (x - g.curve_start_x) / g.curve_length_m;
    if (t >= 1.0) return g.curve_offset_m;
    /* smoothstep: 3t^2 - 2t^3, zero derivative at both ends */
    return g.curve_offset_m * (3.0 * t * t - 2.0 * t * t * t);
}

/* ── Vehicle state callback (track ego x for curve evaluation) ─ */
static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* ⑪ R2 内容有效性：本帧 x/y/heading|hdg 须齐全有限才更新+刷新；
     * 旧实现 has_ego_x 一旦置位，任意 {} 都能刷活新鲜度。 */
    cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "heading");
    if (!cJSON_IsNumber(jh)) jh = cJSON_GetObjectItemCaseSensitive(root, "hdg");
    if (!cJSON_IsNumber(jx) || !isfinite(jx->valuedouble) ||
        !cJSON_IsNumber(jy) || !isfinite(jy->valuedouble) ||
        !cJSON_IsNumber(jh) || !perception_heading_ok(jh->valuedouble)) {
        if (++g.bad_frame_count % 50 == 1)
            LOG_WARN("lane_detection",
                     "vehicle/state content invalid (bad=%u) — not refreshing freshness",
                     g.bad_frame_count);
        cJSON_Delete(root);
        return;
    }
    g.ego_x = jx->valuedouble;
    g.ego_y = jy->valuedouble;
    g.ego_heading = jh->valuedouble;
    g.has_ego_x = 1;
    g.last_ego_us = clock_now_us();
    g.last_ego_wall_us = clock_now_monotonic_wall_us();
    cJSON_Delete(root);
}

/* ── Road geometry callback ──────────────────────────────── */
static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* ⑪ R2+R8 内容有效性：lane_count 须整数/lane_width 在域
     * （单源 perception_road_geometry_ok，与 perception/bev
     * 同口径）；curve_* 在场须有限在域、缺失回默认 0——
     * 部分帧不得保留旧曲线参数被新帧整表续命（两席 G4
     * 同族）。任一无效整帧不置 has_、不刷新。 */
    cJSON* jw = cJSON_GetObjectItemCaseSensitive(root, "lane_width");
    cJSON* jc = cJSON_GetObjectItemCaseSensitive(root, "lane_count");
    cJSON* js = cJSON_GetObjectItemCaseSensitive(root, "curve_start_x");
    cJSON* jl = cJSON_GetObjectItemCaseSensitive(root, "curve_length_m");
    cJSON* jo = cJSON_GetObjectItemCaseSensitive(root, "curve_offset_m");
    int curve_ok = 1;
    double curve_start_x = 0.0, curve_length_m = 0.0, curve_offset_m = 0.0;
    if (js) {
        if (cJSON_IsNumber(js) && isfinite(js->valuedouble) &&
            fabs(js->valuedouble) <= 1000000.0)
            curve_start_x = js->valuedouble;
        else curve_ok = 0;
    }
    if (jl) {
        if (cJSON_IsNumber(jl) && isfinite(jl->valuedouble) &&
            jl->valuedouble >= 0.0 && jl->valuedouble <= 1000000.0)
            curve_length_m = jl->valuedouble;
        else curve_ok = 0;
    }
    if (jo) {
        if (cJSON_IsNumber(jo) && isfinite(jo->valuedouble) &&
            fabs(jo->valuedouble) <= 10000.0)
            curve_offset_m = jo->valuedouble;
        else curve_ok = 0;
    }
    if (!cJSON_IsNumber(jw) || !cJSON_IsNumber(jc) || !curve_ok ||
        !perception_road_geometry_ok(jc->valuedouble, jw->valuedouble)) {
        if (++g.bad_frame_count % 50 == 1)
            LOG_WARN("lane_detection",
                     "road/geometry content invalid (bad=%u) — not refreshing",
                     g.bad_frame_count);
        cJSON_Delete(root);
        return;
    }
    g.curve_start_x = curve_start_x;
    g.curve_length_m = curve_length_m;
    g.curve_offset_m = curve_offset_m;
    g.lane_width = jw->valuedouble;
    g.lane_count = (int)jc->valuedouble;
    /* 先写戳后置 has，防主循环读到 wall=0（R7 同族竞态） */
    g.last_road_geometry_wall_us = clock_now_monotonic_wall_us();
    g.has_road_geometry = 1;
    cJSON_Delete(root);
}

/* ── Fit cubic polynomial coefficients for a lane boundary ─
 *
 * For the sandbox we sample the smoothstep road-center curve at 4
 * points (x = 0, 20, 40, 60 m ahead) and fit a cubic:
 *   y(x) = c0 + c1*x + c2*x^2 + c3*x^3
 *
 * The boundary offset (lateral position at x=0) is added to c0.
 * For straight roads all higher terms are zero.
 *
 * Solving the 4x4 Vandermonde system analytically for
 * evenly-spaced x = [0, 20, 40, 60]:
 *
 *   c0 = y0
 *   20 c1 +  400 c2 +   8000 c3 = y1 - y0
 *   40 c1 + 1600 c2 +  64000 c3 = y2 - y0
 *   60 c1 + 3600 c2 + 216000 c3 = y3 - y0
 *
 * Gaussian elimination yields:
 *   c3 = (  (y3-3y2+3y1-y0) ) / 24000
 *   c2 = ( (y2-2y1+y0) - 800*c3 ) / 400
 *   c1 = ( (y1-y0) - 400*c2 - 8000*c3 ) / 20
 */
static void fit_boundary_poly(double offset, double c[4]) {
    /* Evaluate road center at four sample points */
    double y[4];
    y[0] = road_center_y_at(0.0);
    y[1] = road_center_y_at(20.0);
    y[2] = road_center_y_at(40.0);
    y[3] = road_center_y_at(60.0);

    /* Diff vector relative to y0 */
    double d1 = y[1] - y[0];
    double d2 = y[2] - y[0];
    double d3 = y[3] - y[0];

    /* Solve cubic coefficients for center line */
    double c3 = (d3 - 3.0 * d2 + 3.0 * d1) / 24000.0;
    double c2 = (d2 - 2.0 * d1 - 800.0 * c3) / 400.0;
    double c1 = (d1 - 400.0 * c2 - 8000.0 * c3) / 20.0;

    c[0] = y[0] + offset;
    c[1] = c1;
    c[2] = c2;
    c[3] = c3;
}

/* ── Determine lane type string ──────────────────────────── */
static const char* boundary_type(int boundary_idx, int total_boundaries) {
    /* Outer boundaries are SOLID, inner ones are DASHED */
    if (boundary_idx == 0 || boundary_idx == total_boundaries - 1)
        return "SOLID";
    return "DASHED";
}

/* ── Managed-mode main loop: publish lane boundaries at 10 Hz ─── */
static int lane_detection_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "lane_detect");

    /* R13 频率纵深：域外（params 入口已拒绝，此处防
     * 直调/内存损坏）回默认 10Hz，极小值不强转溢出
     * 近乎永睡、极大值不忙等。 */
    long period_us = perception_frequency_ok(g.frequency_hz)
        ? (long)(1000000.0 / g.frequency_hz)
        : 100000L;  /* default 10 Hz */

    while (!task->should_stop) {
        usleep((unsigned long)period_us);
        if (task->should_stop) break;

        /* ⑪ 新鲜度门：road/geometry 在本节点是静态**主输入**
         * （2.5s 重发，容忍 PERCEPTION_STATIC_INPUT_MAX_AGE_US
         * =5s；与 perception/bev 的辅助窗 15s 是两个窗，R8
         * 拆分），ego 是动态输入（500ms）。任一陈旧停发，
         * 不拿旧几何+旧 ego 配新时间戳复读。 */
        {
            uint64_t now_wall_us = clock_now_monotonic_wall_us();
            if (!perception_input_fresh(g.last_road_geometry_wall_us, now_wall_us,
                                        PERCEPTION_STATIC_INPUT_MAX_AGE_US) ||
                !perception_input_fresh(g.last_ego_wall_us, now_wall_us,
                                        PERCEPTION_INPUT_MAX_AGE_US)) {
                if (++g.stale_drop_count % 50 == 1)
                    LOG_WARN("lane_detection",
                             "road/geometry or vehicle/state stale (drops=%u) — not publishing",
                             g.stale_drop_count);
                continue;
            }
        }

        /* Number of boundaries = lane_count + 1。
         * R13 截断显形：lane_count 域内可达 16（边界
         * 17 条），出口上限 8 条截断时 JSON 带
         * truncated/boundaries_total + WARN 计数，
         * 部分边界不得冒充完整道路。 */
        int boundaries_total = g.lane_count + 1;
        int num = boundaries_total;
        if (num < 2) num = 2;          /* at least 2 boundaries */
        if (num > 8) num = 8;          /* clamp to MAX boundaries */
        const int truncated = boundaries_total > num;
        if (truncated &&
            perception_warn_due(++g.truncated_events))
            LOG_WARN("lane_detection",
                     "boundaries truncated %d/%d (events=%u) "
                     "— partial lane frame",
                     num, boundaries_total, g.truncated_events);

        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "frame_id", (double)g.frame_id);
        cJSON_AddNumberToObject(root, "timestamp_us", (double)g.last_ego_us);  /* 输入采样时刻 */

        /* 自车位姿：pts 与 coeffs 的共同参照。诊断面板据此把边界描回世界系，
         * 并判断沙箱模型是否在有效域内（该模型假设道路沿世界 x 展开）。 */
        cJSON* ego_obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(ego_obj, "x", g.ego_x);
        cJSON_AddNumberToObject(ego_obj, "y", g.ego_y);
        cJSON_AddNumberToObject(ego_obj, "heading", g.ego_heading);
        cJSON_AddItemToObject(root, "ego", ego_obj);
        cJSON_AddStringToObject(root, "model_frame", "ego_forward_world_x");
        cJSON_AddBoolToObject(root, "truncated", truncated);
        cJSON_AddNumberToObject(root, "boundary_count", num);
        cJSON_AddNumberToObject(root, "boundaries_total",
                                boundaries_total);

        cJSON* boundaries = cJSON_CreateArray();

        for (int i = 0; i < num; i++) {
            /* Lateral offset: boundaries equally spaced across road width.
             * lane_width is per-lane width; total road spans
             * from -(lane_count/2)*lane_width to (lane_count/2)*lane_width. */
            double offset = ((double)i - (double)g.lane_count * 0.5) * g.lane_width;

            double coeffs[4];
            fit_boundary_poly(offset, coeffs);

            /* lane_id: positive on left, negative on right, 0 at center */
            int lane_id = g.lane_count / 2 - i;

            cJSON* b = cJSON_CreateObject();
            cJSON_AddNumberToObject(b, "lane_id", lane_id);
            cJSON_AddStringToObject(b, "type", boundary_type(i, num));

            cJSON* coeff_arr = cJSON_CreateDoubleArray(coeffs, 4);
            cJSON_AddItemToObject(b, "coeffs", coeff_arr);

            double range_m = 80.0;
            // 距离衰减置信度模型: 远距离视野衰减，杜绝静态 1.0 伪装
            double dynamic_conf = 0.95 - (range_m / 80.0) * 0.05;
            if (dynamic_conf < 0.5) dynamic_conf = 0.5;

            cJSON_AddNumberToObject(b, "range", range_m);
            cJSON_AddNumberToObject(b, "confidence", dynamic_conf);
            cJSON_AddBoolToObject(b, "is_synthetic", 1);

            /* 世界 ENU 折线（供 3D 前端直接绘制）：
             *   px(k) = ego_x + s_k·cos(h)      —— 沿自车 heading 前向采样
             *   py(k) = road_center_y_at(px(k)) + offset
             * 直线路段（h=0）与 coeffs 模型完全一致；返程（|h|≈π）沿 -x 采样，
             * 仍落在同一条道路中心曲线上，因此不会像 coeffs 那样反向失真。 */
            {
                const int PT_N = 17;
                const double s_step = range_m / (double)(PT_N - 1);
                const double ch = cos(g.ego_heading);
                cJSON* pts = cJSON_CreateArray();
                for (int k = 0; k < PT_N; k++) {
                    const double px = g.ego_x + s_step * (double)k * ch;
                    const double py = road_center_y_at(px) + offset;
                    cJSON* pt = cJSON_CreateArray();
                    cJSON_AddItemToArray(pt, cJSON_CreateNumber(px));
                    cJSON_AddItemToArray(pt, cJSON_CreateNumber(py));
                    cJSON_AddItemToArray(pts, pt);
                }
                cJSON_AddItemToObject(b, "pts", pts);
            }
            cJSON_AddItemToArray(boundaries, b);
        }

        cJSON_AddItemToObject(root, "boundaries", boundaries);
        char* json_str = cJSON_PrintUnformatted(root);
        if (json_str) {
            transport_publish(g.transport, "perception/lanes",
                              (const uint8_t*)json_str, (uint32_t)strlen(json_str) + 1);
            g.last_publish_wall_us = clock_now_monotonic_wall_us();
            free(json_str);
        }
        cJSON_Delete(root);

        g.frame_id++;
    }

    LOG_INFO("lane_detection", "stopped (%u frames)", g.frame_id);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface lane_detection_vtable = {
    .execute = lane_detection_execute,
};

/* ── NodePlugin lifecycle ────────────────────────────────── */

static const char* s_inputs[]  = { "road/geometry", "vehicle/state", NULL };
static const char* s_outputs[] = { "perception/lanes", NULL };

static NodePlugin s_plugin;

static int lane_detection_init(MessageBus* bus, Transport* transport,
                                DiscoveryManager* discovery, Scheduler* scheduler,
                                const char* params_json) {
    (void)bus;

    memset(&g, 0, sizeof(g));
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;
    g.frequency_hz = 10.0;
    g.started_wall_us = clock_now_monotonic_wall_us();

    /* Defaults (will be overwritten by road/geometry incoming data) */
    g.lane_width = 3.5;
    g.lane_count = 2;

    /* R13 params 入口（契约 §11，与 perception/bev 同
     * 口径）：非空须合法 JSON 对象、键不重复、只认
     * frequency_hz 且 [1,200]Hz。旧口径任意值静默接受
     * ——0.5Hz 帧间恒判陈旧、1e-12 period 强转溢出
     * 近乎永睡、拼错键静默回默认。写错 init 失败点名，
     * 在订阅/广告之前拒绝。 */
    if (params_json && params_json[0] != '\0') {
        static const char* const kKnown[] = { "frequency_hz" };
        const char* end = NULL;
        cJSON* p = cJSON_ParseWithOpts(params_json, &end, 1);
        if (!p || !cJSON_IsObject(p)) {
            LOG_ERROR("lane_detection",
                      "params_json must be a JSON object: %.64s",
                      params_json);
            cJSON_Delete(p);
            return -1;
        }
        int ok = 1;
        for (cJSON* c = p->child; c && ok; c = c->next) {
            if (!c->string ||
                !perception_param_key_known(
                    c->string, kKnown,
                    sizeof(kKnown) / sizeof(kKnown[0]))) {
                LOG_ERROR("lane_detection", "unknown params key: %s",
                          c->string ? c->string : "(null)");
                ok = 0;
                break;
            }
            for (cJSON* d = c->next; d; d = d->next) {
                if (d->string && strcmp(c->string, d->string) == 0) {
                    LOG_ERROR("lane_detection",
                              "duplicate params key: %s", c->string);
                    ok = 0;
                    break;
                }
            }
        }
        cJSON* j = cJSON_GetObjectItemCaseSensitive(p, "frequency_hz");
        if (ok && j) {
            if (!cJSON_IsNumber(j) ||
                !perception_param_number_ok(
                    j->valuedouble, PERCEPTION_FREQ_MIN_HZ,
                    PERCEPTION_FREQ_MAX_HZ, 0, 0) ||
                !perception_frequency_ok(j->valuedouble)) {
                LOG_ERROR("lane_detection",
                          "params frequency_hz out of range/type");
                ok = 0;
            } else {
                g.frequency_hz = j->valuedouble;
            }
        }
        cJSON_Delete(p);
        if (!ok) return -1;
    }

    /* Subscribe to road geometry and vehicle state.
     * B-3a: 删除了空的 on_camera 回调与 sensor/camera 订阅（沙箱不消费图像，
     * 真实 HAVE_CV 版本会在此订阅并实现 Canny+Hough）。 */
    transport_subscribe(transport, "road/geometry", on_road_geometry, NULL);
    transport_subscribe(transport, "vehicle/state", on_vehicle_state, NULL);

    /* Advertise output */
    transport_advertise(transport, "perception/lanes", PERCEPTION_LANES_TYPE_ID);
    discovery_advertise(discovery, "perception/lanes", PERCEPTION_LANES_TYPE_ID,
                        CAP_PUBLISHER, g.frequency_hz);

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 喂给调度器 RateControl，与 execute() 内 usleep 周期一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "lane_detection");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = g.frequency_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &lane_detection_vtable, &cfg) != 0) {
        LOG_WARN("lane_detection", "task_base_init failed");
        return -1;
    }

    LOG_INFO("lane_detection", "initialized (%.1f Hz)", g.frequency_hz);
    return 0;
}

static int lane_detection_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * lane_detection_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("lane_detection", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("lane_detection", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void lane_detection_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（lane_detection_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void lane_detection_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源（互斥锁等）。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    LOG_INFO("lane_detection", "cleanup done");
}

static int lane_detection_health(void) {
    /* ⑪ health 改真且约定统一 -1：最近成功发帧距今。 */
    return perception_health_from_last_publish(g.last_publish_wall_us,
                                               g.started_wall_us,
                                               clock_now_monotonic_wall_us());
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "lane_detection",
    .version       = "1.0.0",
    .description   = "Lane boundary detection (sandbox: from road/geometry)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = lane_detection_init,
    .start         = lane_detection_start,
    .stop          = lane_detection_stop,
    .cleanup       = lane_detection_cleanup,
    .health        = lane_detection_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
