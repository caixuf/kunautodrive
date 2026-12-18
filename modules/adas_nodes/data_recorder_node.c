/**
 * data_recorder_node.c — 训练样本采集节点 (车端学习闭环 · Stage 0)
 *
 * 订阅 fusion/localization + planning/trajectory，按固定频率把"最新对齐"的
 * (特征, 标签) 样本以 JSONL (每行一个 JSON) 落盘，供 tools/train/ 离线训练。
 *
 * 设计要点:
 *   - 时间对齐: 采用"最新值锁存"(latest-value latch) 的简单对齐策略，采样时刻
 *     取各 topic 最近一次的值。对 10~50Hz 的同源仿真链路足够；真实车端可换成
 *     基于时间戳的插值对齐。
 *   - 数据契约 (与 inference_node / tools/train 一致):
 *       特征 features = [ego_v, ego_y, ego_heading, ego_yaw_rate]
 *       标签 label    = planning_target_speed (模仿学习: 学 planning 的目标速度)
 *     v2 样本额外写入 obstacles/planning/control/features_v2，供 PyTorch
 *     场景特征训练使用；v3 样本额外写入 features_v3(23维) + scene_context，
 *     含红绿灯/道路几何场景上下文。features 保持 v1 兼容。
 *   - 轻量: 只写文本 JSONL，不引入 Bag v2 二进制依赖，便于 Python 直接解析。
 *   - 落盘契约 (R6): 样本计数只计真写成功（fwrite+fputc+fflush 全查）；
 *     写失败锁存 write_error、health 降级、后续样本计 reject_write
 *     不再冒充已存（恢复靠重启节点）；cleanup 做 fflush+fsync+fclose
 *     全查。必填源 fusion/planning 锁存带 monotonic 时间戳，超过
 *     max_input_age_ms（默认 500ms）不采样计 reject_stale——源死了
 *     不拿陈旧特征配新标签刷训练样本；可选源（obstacles/control/
 *     红绿灯/道路几何）陈旧回占位/默认值，不用旧值冒充当前帧。
 *     红绿灯与道路几何是两个源、两个时间戳：任一源死了不被另一源
 *     的帧续命；畸形帧/空对象/字段非法不刷新时间戳（计 reject_parse）。
 *     红绿灯元素级校验：每元素须对象、x 有限、state 在已知集合，
 *     元素畸形整帧拒绝，不洗成确证绿灯。几何逐字段记时间戳：
 *     部分字段帧只续命在场字段，未在场字段各自过期回默认值。
 *     params 未知键/类型错/重复键/JSON 尾随垃圾 init 失败，
 *     filter 只认 bool 或整数 0/1，频率/年龄下界与生产周期
 *     对账，不静默套默认值。subscribe 失败 init 非零（advertise
 *     只是拓扑公告、失败 WARN 不杀节点），不报健康却零采样；
 *     init 任一步失败不截断既有样本文件（开文件在全部可失败
 *     步骤之后），params 内嵌 NUL 拒绝（cJSON 截断不静默接受）。
 *     scene_context 带 defaulted_fields 显形哪些几何/tl 字段是
 *     默认值而非观测值，训练侧 feature_schema 按位过滤/降权
 *     （缺失该键的旧样本按未知处理，见该文件口径）。
 *     道路几何生产者 flowsim 每 2.5s 重发（150 cycle @60Hz），其
 *     新鲜度预算单独 geometry_max_age_ms（默认 3000ms）与生产周期
 *     对账，不套必填源的 500ms。全特征+标签+派生量（ego_lane_offset）
 *     有限性全查，非有限计 reject_nan 不写 null 样本。
 *
 * NodePlugin 接口，编译为 libdata_recorder_node.so。
 */

#include "node_plugin.h"
#include "state_machine.h"
#include "adas_msgs_gen.h"
#include "logger.h"
#include "clock_service.h"
#include "traffic_light.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#if defined(_WIN32)
#include <io.h>
#endif
#include <time.h>
#include <math.h>

#define RECORDER_MAX_OBSTACLES 128

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 recorder_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;

    ReflectiveStateMachine sm;

    FILE* out;
    char  out_path[256];
    int   write_error;       /* 写失败锁存 errno（非 0 后不再写，health -1） */
    int   subscribed_count;  /* init 已订阅数（失败回滚退订用） */
    pthread_mutex_t lock;    /* 锁存状态：回调写 / execute 快照读 */
    int   lock_ready;

    /* 最新锁存值 */
    double ego_x, ego_y, ego_v, ego_heading, ego_yaw_rate;
    double planning_target_speed;
    ObstacleList obstacles;
    ControlCmd   control;
    volatile int has_fusion;
    volatile int has_planning;
    volatile int has_obstacles;
    volatile int has_control;

    /* v3 特征: 场景上下文（来自 road/traffic_lights + road/geometry） */
    double tl_state;        /* -1=无, 0=绿, 1=黄, 2=红 */
    double tl_distance;     /* 距最近灯距离 (m), -1=无 */
    double road_curvature;  /* 当前曲率 (1/R) */
    double road_speed_limit;
    double lane_count;
    double lane_width;
    double ego_lane_offset;
    double plan_ref_x;
    double plan_ref_y;
    volatile int has_plan_ref;
    volatile int has_tl;        /* 红绿灯源收到过合法帧 */
    /* 几何逐字段 has/时间戳：部分字段帧只续命在场字段，
     * 未在场字段不被整表时间戳洗白（各自过期回默认值） */
    volatile int has_geo_width, has_geo_count, has_geo_speed, has_geo_curve;
    /* 各源最近一次有效帧的 monotonic 接收时刻（新鲜度门）。
     * 红绿灯与道路几何分开记：一源死另一源活时陈旧值照常过期。 */
    uint64_t fusion_rx_us, planning_rx_us, obstacles_rx_us;
    uint64_t control_rx_us, tl_rx_us;
    uint64_t geo_width_rx_us, geo_count_rx_us, geo_speed_rx_us, geo_curve_rx_us;

    double cfg_frequency_hz;
    double cfg_max_input_age_ms;  /* 必填源新鲜度上限，默认 500 */
    double cfg_geometry_max_age_ms; /* 几何源上限，默认 3000（生产者 2.5s 重发） */
    /* 数据质量过滤（pause 时通过参数热调，见 recorder_init 解析） */
    int    filter_reverse;       /* 剔除倒车样本（v < -0.5） */
    int    filter_inconsistent;  /* 剔除油门刹车同时踩（throttle>0.1 && brake>0.1） */
    int    filter_stalled;       /* 剔除长时间停滞（连续 |v|<0.5 超过 STALL_KEEP 帧） */
    int    sample_count;     /* 只计真写成功的样本 */
    /* 过滤统计（在任务退出时汇总打印） */
    long   keep_count;
    long   reject_nan;
    long   reject_reverse;
    long   reject_inconsistent;
    long   reject_stalled;
    long   reject_stale;     /* 必填源超龄未采样 */
    long   reject_write;     /* 写失败/锁存后丢弃（未落盘） */
    long   reject_parse;     /* 必填源帧畸形/非有限，未刷新锁存 */
    int    stall_count;          /* 连续停滞帧计数 */
} g;

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* fusion/localization now publishes cJSON。五字段必须齐全且有限
     * 才刷新锁存：畸形帧不把陈旧值续命成"刚收到"。 */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    double vals[5];
    const char* keys[5] = {"x", "y", "v", "heading", "yaw_rate"};
    int ok = root != NULL;
    for (int i = 0; ok && i < 5; i++) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(root, keys[i]);
        if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble)) ok = 0;
        else vals[i] = j->valuedouble;
    }
    if (root) cJSON_Delete(root);
    pthread_mutex_lock(&g.lock);
    if (ok) {
        g.ego_x = vals[0]; g.ego_y = vals[1]; g.ego_v = vals[2];
        g.ego_heading = vals[3]; g.ego_yaw_rate = vals[4];
        g.has_fusion = 1;
        g.fusion_rx_us = clock_now_monotonic_wall_us();
    } else {
        g.reject_parse++;
    }
    pthread_mutex_unlock(&g.lock);
}

static void on_planning(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* 2026-08-05 修复：planning/trajectory 是二进制 Trajectory 序列化，
     * 旧实现用 cJSON_Parse 解析二进制必然失败 → planning_target_speed 恒 0
     * → data_recorder 全部样本 label=0 → 模型学「→0」→ 影子评估 MAE 5.34
     * （学习闭环真正用起来的第一步）。改为 Trajectory_deserialize，
     * 取轨迹首点速度作模仿学习目标（与 inference_node on_planning 一致）。 */
    Trajectory traj;
    memset(&traj, 0, sizeof(traj));
    if (Trajectory_deserialize(&traj, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0
        && traj.point_count > 0
        && isfinite(traj.points[0].v) && isfinite(traj.points[0].x)
        && isfinite(traj.points[0].y)) {
        pthread_mutex_lock(&g.lock);
        g.planning_target_speed = (double)traj.points[0].v;
        g.plan_ref_x = (double)traj.points[0].x;
        g.plan_ref_y = (double)traj.points[0].y;
        g.has_plan_ref = 1;
        g.has_planning = 1;
        g.planning_rx_us = clock_now_monotonic_wall_us();
        pthread_mutex_unlock(&g.lock);
    } else {
        pthread_mutex_lock(&g.lock);
        g.reject_parse++;
        pthread_mutex_unlock(&g.lock);
    }
}

static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    ObstacleList obs;
    if (ObstacleList_deserialize(&obs, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
        pthread_mutex_lock(&g.lock);
        g.obstacles = obs;
        if (g.obstacles.count > RECORDER_MAX_OBSTACLES) g.obstacles.count = RECORDER_MAX_OBSTACLES;
        g.has_obstacles = 1;
        g.obstacles_rx_us = clock_now_monotonic_wall_us();
        pthread_mutex_unlock(&g.lock);
    }
}

static void on_control(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    ControlCmd cmd;
    if (ControlCmd_deserialize(&cmd, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
        pthread_mutex_lock(&g.lock);
        g.control = cmd;
        g.has_control = 1;
        g.control_rx_us = clock_now_monotonic_wall_us();
        pthread_mutex_unlock(&g.lock);
    }
}

/* ── v3: 红绿灯状态回调 ───────────────────────────────────────
 * 合法帧 = JSON 对象、lights 为数组且每元素合法（对象、x 有限、
 * state 已知；空数组是合法帧：无灯，tl_state=-1）。畸形帧（含
 * 元素级畸形）不刷新 tl_rx_us、不动锁存。状态只由本帧决定
 * （最近红 > 最近黄 > 最近绿 > 无），不沿用上一帧残值。 */
static int tl_state_known(const char* v) {
    return v && (strcmp(v, "green") == 0 ||
                 strcmp(v, "flashing_green") == 0 ||
                 strcmp(v, "yellow") == 0 || strcmp(v, "red") == 0);
}

static void on_traffic_lights(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    const char* json =
        (const char*)((const uint8_t*)message_bus_message_data(msg));
    cJSON* root = cJSON_Parse(json);
    cJSON* lights = root && cJSON_IsObject(root)
        ? cJSON_GetObjectItemCaseSensitive(root, "lights") : NULL;
    int legal = cJSON_IsArray(lights);
    /* 共享 parser 只缓存前 TL_CACHE_MAX 盏：超限时验全集吃子集，
     * 第 17 盏起（含最近红灯）被静默丢弃可洗成绿灯。超限整帧
     * 拒绝不刷新（与元素级校验同口径），不截断消费。 */
    if (legal && cJSON_GetArraySize(lights) > TL_CACHE_MAX) legal = 0;
    /* 元素级校验：共享 parser 对畸形元素默认 x=0/state=绿，
     * {"lights":[{}]} 会洗成确证绿灯样本。任一元素不是对象、
     * x 缺失/非有限、state 缺失/不在已知集合，或可选字段
     * 在场但类型/有限性不对，整帧拒绝不刷新、不动锁存。 */
    if (legal) {
        cJSON* el;
        cJSON_ArrayForEach(el, lights) {
            if (!cJSON_IsObject(el)) { legal = 0; break; }
            cJSON* x = cJSON_GetObjectItemCaseSensitive(el, "x");
            cJSON* st = cJSON_GetObjectItemCaseSensitive(el, "state");
            if (!cJSON_IsNumber(x) || !isfinite(x->valuedouble) ||
                fabs(x->valuedouble) > 1e6 ||
                !cJSON_IsString(st) || !tl_state_known(st->valuestring)) {
                legal = 0; break;
            }
            const char* opt_num[] = {"y", "y_lane", "lane_offset",
                                     "approach_heading"};
            for (size_t k = 0; k < sizeof(opt_num) / sizeof(opt_num[0]); k++) {
                cJSON* j = cJSON_GetObjectItemCaseSensitive(el, opt_num[k]);
                if (j && (!cJSON_IsNumber(j) || !isfinite(j->valuedouble))) {
                    legal = 0; break;
                }
            }
            if (!legal) break;
            cJSON* ha = cJSON_GetObjectItemCaseSensitive(el, "has_left_arrow");
            if (ha && !cJSON_IsBool(ha)) { legal = 0; break; }
            cJSON* ls = cJSON_GetObjectItemCaseSensitive(el, "left_state");
            if (ls && (!cJSON_IsString(ls) ||
                       !tl_state_known(ls->valuestring))) {
                legal = 0; break;
            }
        }
    }
    if (root) cJSON_Delete(root);
    if (!legal) {
        pthread_mutex_lock(&g.lock);
        g.reject_parse++;
        pthread_mutex_unlock(&g.lock);
        return;
    }
    /* JSON 解析统一走 traffic_light.h 的共享 traffic_lights_parse() */
    TrafficLightCache c;
    traffic_lights_parse(json, &c);
    pthread_mutex_lock(&g.lock);
    double nearest[3] = {1e18, 1e18, 1e18};  /* 绿/黄/红 */
    for (int i = 0; i < c.count; i++) {
        if (!isfinite(c.x[i]) || !isfinite(g.ego_x)) continue;
        double dist = c.x[i] - g.ego_x;
        if (!isfinite(dist) || dist < 0.0) continue;
        int slot = c.state[i] == TL_RED ? 2
                 : c.state[i] == TL_YELLOW ? 1 : 0;
        if (dist < nearest[slot]) nearest[slot] = dist;
    }
    if (nearest[2] < 1e17)      { g.tl_state = 2.0; g.tl_distance = nearest[2]; }
    else if (nearest[1] < 1e17) { g.tl_state = 1.0; g.tl_distance = nearest[1]; }
    else if (nearest[0] < 1e17) { g.tl_state = 0.0; g.tl_distance = nearest[0]; }
    else                        { g.tl_state = -1.0; g.tl_distance = -1.0; }
    g.has_tl = 1;
    g.tl_rx_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.lock);
}

/* ── v3: 道路几何回调 ─────────────────────────────────────────
 * 合法帧 = JSON 对象、至少一个认得的字段在场、且在场字段全部
 * 有限且在量程内。空对象 {}、全不认得的字段、任一在场字段非法
 * （NaN/超量程/类型错）整帧拒绝计 reject_parse，不刷新任何
 * 字段时间戳。逐字段记时间戳：只发 lane_width 的部分帧不能
 * 让 lane_count/speed_limit/curvature 旧值无限期不过期。
 * curve_offset_m 与 curve_length_m 成对出现
 * （flowsim 恒成对发）；len<=1 是直路，曲率显式归 0 不沿用旧弯道。 */
static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    double lane_width = 0.0, lane_count = 0.0, speed_limit = 0.0;
    double curvature = 0.0;
    int seen = 0, bad = 0;
    int have_width = 0, have_count = 0, have_speed = 0, have_curve = 0;
    if (!root || !cJSON_IsObject(root)) {
        bad = 1;
    } else {
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "lane_width");
        if (j) {
            seen++;
            if (cJSON_IsNumber(j) && isfinite(j->valuedouble) &&
                j->valuedouble > 0.0 && j->valuedouble <= 10.0) {
                lane_width = j->valuedouble; have_width = 1;
            } else bad = 1;
        }
        j = cJSON_GetObjectItemCaseSensitive(root, "lane_count");
        if (j) {
            seen++;
            if (cJSON_IsNumber(j) && isfinite(j->valuedouble) &&
                j->valuedouble >= 1.0 && j->valuedouble <= 64.0 &&
                j->valuedouble == (double)(int)j->valuedouble) {
                lane_count = j->valuedouble; have_count = 1;
            } else bad = 1;
        }
        j = cJSON_GetObjectItemCaseSensitive(root, "speed_limit");
        if (j) {
            seen++;
            if (cJSON_IsNumber(j) && isfinite(j->valuedouble) &&
                j->valuedouble > 0.0 && j->valuedouble <= 60.0) {
                speed_limit = j->valuedouble; have_speed = 1;
            } else bad = 1;
        }
        cJSON* joff = cJSON_GetObjectItemCaseSensitive(root, "curve_offset_m");
        cJSON* jlen = cJSON_GetObjectItemCaseSensitive(root, "curve_length_m");
        if (joff || jlen) {
            seen++;
            if (joff && jlen && cJSON_IsNumber(joff) && cJSON_IsNumber(jlen) &&
                isfinite(joff->valuedouble) && isfinite(jlen->valuedouble) &&
                fabs(joff->valuedouble) <= 1e6 &&
                jlen->valuedouble >= 0.0 && jlen->valuedouble <= 1e7) {
                curvature = jlen->valuedouble > 1.0
                    ? 2.0 * fabs(joff->valuedouble) /
                          (jlen->valuedouble * jlen->valuedouble)
                    : 0.0;
                if (isfinite(curvature)) have_curve = 1;
                else bad = 1;
            } else bad = 1;
        }
    }
    if (root) cJSON_Delete(root);
    pthread_mutex_lock(&g.lock);
    if (bad || seen == 0) {
        g.reject_parse++;
    } else {
        /* 逐字段续命：部分字段帧只刷新在场字段的时间戳，
         * 未在场字段保留旧值但按自己的时间戳过期 */
        uint64_t now = clock_now_monotonic_wall_us();
        if (have_width) { g.lane_width = lane_width;
                          g.has_geo_width = 1; g.geo_width_rx_us = now; }
        if (have_count) { g.lane_count = lane_count;
                          g.has_geo_count = 1; g.geo_count_rx_us = now; }
        if (have_speed) { g.road_speed_limit = speed_limit;
                          g.has_geo_speed = 1; g.geo_speed_rx_us = now; }
        if (have_curve) { g.road_curvature = curvature;
                          g.has_geo_curve = 1; g.geo_curve_rx_us = now; }
    }
    pthread_mutex_unlock(&g.lock);
}

static void select_front_obstacles(const ObstacleList* src, const Obstacle** first, const Obstacle** second) {
    *first = NULL;
    *second = NULL;
    if (!src) return;
    for (uint32_t i = 0; i < src->count && i < RECORDER_MAX_OBSTACLES; i++) {
        const Obstacle* obs = &src->obstacles[i];
        if (obs->x < 0.0f) continue;
        if (!*first || obs->x < (*first)->x) {
            *second = *first;
            *first = obs;
        } else if (!*second || obs->x < (*second)->x) {
            *second = obs;
        }
    }
}

static cJSON* build_obstacle_json(const double v[5]) {
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "id", 0);
    cJSON_AddNumberToObject(obj, "x", v[0]);
    cJSON_AddNumberToObject(obj, "y", v[1]);
    cJSON_AddNumberToObject(obj, "vx", v[2]);
    cJSON_AddNumberToObject(obj, "vy", 0.0);
    cJSON_AddNumberToObject(obj, "type", (int)v[3]);
    cJSON_AddNumberToObject(obj, "confidence", v[4]);
    return obj;
}

/* ── 托管模式主循环：按 cfg_frequency_hz 采样并落盘训练样本 ──
 *
 * task_thread_fn 调用本函数一次（完整主循环），循环中检查 task->should_stop
 * 退出；task_stop() 置 should_stop=true 并 join 本线程。这与原先自管 pthread
 * 的 recorder_thread 行为等价，只是 should_stop 改由 TaskBase 提供。 */

/* 停滞过滤：连续停滞超过 STALL_KEEP 帧后才丢弃（保留"减速→停稳"的过渡帧，
 * 只丢掉长时间停着不动的冗余帧，避免刷屏静止样本把模型教成"遇停永不走"）。 */
#define STALL_KEEP 2

/* 样本质量过滤：返回 1=可存，0=丢弃。reason 记录丢弃原因（1=NaN, 2=倒车,
 * 3=油门刹车同时踩, 4=长时间停滞）。 */
static int sample_acceptable(double v, double throttle, double brake, int* reason) {
    if (!isfinite(v) || !isfinite(throttle) || !isfinite(brake)) { *reason = 1; return 0; }
    if (g.filter_reverse && v < -0.5) { *reason = 2; return 0; }
    if (g.filter_inconsistent && throttle > 0.1 && brake > 0.1) { *reason = 3; return 0; }
    if (g.filter_stalled) {
        if (fabs(v) < 0.5) {
            g.stall_count++;
            if (g.stall_count > STALL_KEEP) { *reason = 4; return 0; }
        } else {
            g.stall_count = 0;
        }
    }
    return 1;
}

static int recorder_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "recorder");

    double period = g.cfg_frequency_hz > 0.0 ? 1.0 / g.cfg_frequency_hz : 0.1;
    useconds_t sleep_us = (useconds_t)(period * 1e6);

    while (!task->should_stop) {
        usleep(sleep_us);
        if (task->should_stop) break;
        if (!g.out) continue;
        if (g.write_error) { g.reject_write++; continue; }

        /* 锁存快照（回调并发写，execute 不裸读撕裂值） */
        pthread_mutex_lock(&g.lock);
        int has_fusion = g.has_fusion, has_planning = g.has_planning;
        int has_obstacles = g.has_obstacles, has_control = g.has_control;
        int has_tl = g.has_tl;
        int has_geo_width = g.has_geo_width, has_geo_count = g.has_geo_count;
        int has_geo_speed = g.has_geo_speed, has_geo_curve = g.has_geo_curve;
        int has_plan_ref = g.has_plan_ref;
        double ego_x = g.ego_x, ego_y = g.ego_y, ego_v = g.ego_v;
        double ego_heading = g.ego_heading, ego_yaw_rate = g.ego_yaw_rate;
        double planning_target_speed = g.planning_target_speed;
        double plan_ref_x = g.plan_ref_x, plan_ref_y = g.plan_ref_y;
        double tl_state = g.tl_state, tl_distance = g.tl_distance;
        double road_curvature = g.road_curvature;
        double road_speed_limit = g.road_speed_limit;
        double lane_count = g.lane_count, lane_width = g.lane_width;
        ObstacleList obstacles_snap = g.obstacles;
        ControlCmd control_snap = g.control;
        uint64_t fusion_rx = g.fusion_rx_us, planning_rx = g.planning_rx_us;
        uint64_t obstacles_rx = g.obstacles_rx_us;
        uint64_t control_rx = g.control_rx_us;
        uint64_t tl_rx = g.tl_rx_us;
        uint64_t geo_width_rx = g.geo_width_rx_us;
        uint64_t geo_count_rx = g.geo_count_rx_us;
        uint64_t geo_speed_rx = g.geo_speed_rx_us;
        uint64_t geo_curve_rx = g.geo_curve_rx_us;
        pthread_mutex_unlock(&g.lock);

        /* 必填源新鲜度门：fusion/planning 任一超龄不采样。源死了
         * 锁存值永不过期地刷样本 = 拿陈旧特征配新标签污染训练集。 */
        uint64_t now_us = clock_now_monotonic_wall_us();
        uint64_t max_age_us = (uint64_t)(g.cfg_max_input_age_ms * 1000.0);
        if (!has_fusion || !has_planning ||
            now_us - fusion_rx > max_age_us ||
            now_us - planning_rx > max_age_us) {
            if (has_fusion && has_planning) g.reject_stale++;
            continue;
        }
        /* 可选源陈旧回占位/默认值，不用旧帧冒充当前帧。红绿灯与
         * 道路几何分开过期：几何预算与生产者 2.5s 重发对账
         * （geometry_max_age_ms），不被红绿灯的 60Hz 帧续命，
         * 也不因套 500ms 而大半时间回默认值。 */
        int obstacles_eff = has_obstacles && now_us - obstacles_rx <= max_age_us;
        int control_eff = has_control && now_us - control_rx <= max_age_us;
        uint64_t geometry_max_age_us =
            (uint64_t)(g.cfg_geometry_max_age_ms * 1000.0);
        /* 合成场景显形：逐字段过期产出的是从未被观测过的组合，
         * defaulted_fields 位掩码标记哪些字段是默认值而非观测值，
         * 训练侧可据此过滤/降权，不把合成值当观测值。
         * bit0 tl, bit1 lane_width, bit2 lane_count,
         * bit3 speed_limit, bit4 curvature。 */
        int defaulted_fields = 0;
        if (!has_tl || now_us - tl_rx > max_age_us) {
            tl_state = -1.0; tl_distance = -1.0;
            defaulted_fields |= 1;
        }
        /* 几何逐字段过期：各自超龄各自回默认值 */
        if (!has_geo_width || now_us - geo_width_rx > geometry_max_age_us) {
            lane_width = 3.5; defaulted_fields |= 2;
        }
        if (!has_geo_count || now_us - geo_count_rx > geometry_max_age_us) {
            lane_count = 2.0; defaulted_fields |= 4;
        }
        if (!has_geo_speed || now_us - geo_speed_rx > geometry_max_age_us) {
            road_speed_limit = 30.0; defaulted_fields |= 8;
        }
        if (!has_geo_curve || now_us - geo_curve_rx > geometry_max_age_us) {
            road_curvature = 0.0; defaulted_fields |= 16;
        }

        const Obstacle* front0 = NULL;
        const Obstacle* front1 = NULL;
        select_front_obstacles(obstacles_eff ? &obstacles_snap : NULL, &front0, &front1);

        /* 数据质量：缺失障碍物用"远处无车"占位（type=1, conf=1, 车体系 x=500）。
         * 与 inference_node.cpp / feature_schema.py 的占位口径完全一致，保证
         * 训练与推理对"无车"的输入分布相同。旧实现写 type=0/conf=0/x=0，
         * 而 type/confidence 的 norm_scale≈1e-6，训练时 (0-1)/1e-6≈-1e6、
         * 推理时 (1-1)/1e-6=0 → 同一"无车"状态在训练/推理被编码成完全不同的
         * 输入 → 模型横漂/倒车。占位统一 + 前向钳制双保险。 */
        double f0[5], f1[5];  /* x, y, vx, type, confidence */
        if (front0) {
            f0[0] = front0->x; f0[1] = front0->y; f0[2] = front0->vx;
            f0[3] = (double)(int)front0->type; f0[4] = front0->confidence;
        } else {
            f0[0] = 500.0; f0[1] = 0.0; f0[2] = 0.0; f0[3] = 1.0; f0[4] = 1.0;
        }
        if (front1) {
            f1[0] = front1->x; f1[1] = front1->y; f1[2] = front1->vx;
            f1[3] = (double)(int)front1->type; f1[4] = front1->confidence;
        } else {
            f1[0] = 520.0; f1[1] = 0.0; f1[2] = 0.0; f1[3] = 1.0; f1[4] = 1.0;
        }

        double control_brake = control_eff ? control_snap.brake : 0.0;
        int control_emergency_stop = control_eff ? (control_snap.emergency_stop ? 1 : 0) : 0;
        double control_throttle = control_eff ? control_snap.throttle : 0.0;

        /* 数据质量过滤：丢脏样本（倒车/油门刹车同时踩/长时间停滞/NaN）。
         * 过滤后的样本才是干净分布，避免模型学到"倒车""原地停死"等坏行为。 */
        int reject_reason = 0;
        if (!sample_acceptable(ego_v, control_throttle, control_brake, &reject_reason)) {
            switch (reject_reason) {
                case 1: g.reject_nan++; break;
                case 2: g.reject_reverse++; break;
                case 3: g.reject_inconsistent++; break;
                case 4: g.reject_stalled++; break;
                default: break;
            }
            continue;
        }
        /* 派生量先算：plan_ref 与 ego 都是 1e308 量级有限值时
         * dx 可溢出 inf，ego_lane_offset 必须进有限性清单，
         * 不能让 cJSON 把 inf 写成 null 进 features_v3。 */
        double ego_lane_offset;
        if (has_plan_ref) {
            double dx = plan_ref_x - ego_x;
            double dy = plan_ref_y - ego_y;
            ego_lane_offset = sin(ego_heading) * dx - cos(ego_heading) * dy;
        } else {
            ego_lane_offset = ego_y;
        }
        /* 全特征+标签+派生有限性：任一非有限不写（cJSON 会把 NaN
         * 写成 null，训练侧静默吃脏样本）。front 占位值恒有限。 */
        {
            double chk[] = {ego_x, ego_y, ego_v, ego_heading, ego_yaw_rate,
                            planning_target_speed, plan_ref_x, plan_ref_y,
                            f0[0], f0[1], f0[2], f0[3], f0[4],
                            f1[0], f1[1], f1[2], f1[3], f1[4],
                            tl_state, tl_distance, road_curvature,
                            road_speed_limit, lane_count, lane_width,
                            ego_lane_offset,
                            control_brake, control_throttle,
                            control_eff ? control_snap.steering : 0.0};
            int finite = 1;
            for (size_t i = 0; i < sizeof(chk) / sizeof(chk[0]); i++)
                if (!isfinite(chk[i])) finite = 0;
            if (!finite) { g.reject_nan++; continue; }
        }

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "schema_version", "flowengine.e2e_sample.v2");
        cJSON_AddNumberToObject(root, "t", (double)(clock_now_realtime_us() / 1000));

        {   double arr[] = {ego_v, ego_y, ego_heading, ego_yaw_rate};
            cJSON_AddItemToObject(root, "features", cJSON_CreateDoubleArray(arr, 4)); }

        /* C-3 修复：features_v2 必须为 16 维，含 front1_confidence。
         * 维度契约（与 tools/train_e2e/feature_schema.py 一致）：
         *   0 ego_v, 1 ego_y, 2 ego_heading, 3 ego_yaw_rate,
         *   4 front0_x, 5 front0_y, 6 front0_vx, 7 front0_type, 8 front0_confidence,
         *   9 front1_x, 10 front1_y, 11 front1_vx, 12 front1_type, 13 front1_confidence,
         *   14 control_brake, 15 control_emergency_stop
         * 旧 15 维数据缺 front1_confidence，导致索引错位；temporal_train.py 已改为
         * 维度不匹配硬报错，禁止静默补零混训。 */
        {   double arr[] = {
                ego_v, ego_y, ego_heading, ego_yaw_rate,
                f0[0], f0[1], f0[2], f0[3], f0[4],
                f1[0], f1[1], f1[2], f1[3], f1[4],
                control_brake, (double)control_emergency_stop };
            cJSON_AddItemToObject(root, "features_v2", cJSON_CreateDoubleArray(arr, 16)); }

        /* v3: features_v3 = v2 基础 16 维 + 场景上下文 7 维 = 23 维
         * 维度契约（与 tools/train_e2e/feature_schema.py FEATURE_NAMES_V3 一致）：
         *   0-15: 同 features_v2
         *   16 tl_state, 17 tl_distance, 18 road_curvature,
         *   19 road_speed_limit, 20 lane_count, 21 lane_width, 22 ego_lane_offset */
        {   double v3[23] = {
                ego_v, ego_y, ego_heading, ego_yaw_rate,
                f0[0], f0[1], f0[2], f0[3], f0[4],
                f1[0], f1[1], f1[2], f1[3], f1[4],
                control_brake, (double)control_emergency_stop,
                tl_state, tl_distance, road_curvature,
                road_speed_limit, lane_count, lane_width, ego_lane_offset };
            cJSON_AddItemToObject(root, "features_v3", cJSON_CreateDoubleArray(v3, 23)); }

        /* scene_context 供 PyTorch 训练侧 build_v3_features 重建特征 */
        cJSON* scene_ctx = cJSON_CreateObject();
        cJSON_AddNumberToObject(scene_ctx, "tl_state", tl_state);
        cJSON_AddNumberToObject(scene_ctx, "tl_distance", tl_distance);
        cJSON_AddNumberToObject(scene_ctx, "curvature", road_curvature);
        cJSON_AddNumberToObject(scene_ctx, "speed_limit", road_speed_limit);
        cJSON_AddNumberToObject(scene_ctx, "lane_count", lane_count);
        cJSON_AddNumberToObject(scene_ctx, "lane_width", lane_width);
        cJSON_AddNumberToObject(scene_ctx, "ego_lane_offset", ego_lane_offset);
        cJSON_AddNumberToObject(scene_ctx, "defaulted_fields",
                                (double)defaulted_fields);
        /* scene_context 契约版本（feature_schema SCENE_CONTEXT_
         * SCHEMA_V1）：位定义/哨兵变更须升版，训练侧按版解读 */
        cJSON_AddNumberToObject(scene_ctx, "schema_version", 1);
        cJSON_AddItemToObject(root, "scene_context", scene_ctx);

        cJSON_AddNumberToObject(root, "label", planning_target_speed);

        cJSON* ego = cJSON_CreateObject();
        cJSON_AddNumberToObject(ego, "x", ego_x);
        cJSON_AddNumberToObject(ego, "y", ego_y);
        cJSON_AddNumberToObject(ego, "v", ego_v);
        cJSON_AddNumberToObject(ego, "heading", ego_heading);
        cJSON_AddNumberToObject(ego, "yaw_rate", ego_yaw_rate);
        cJSON_AddItemToObject(root, "ego", ego);

        cJSON* planning = cJSON_CreateObject();
        cJSON_AddNumberToObject(planning, "target_speed", planning_target_speed);
        cJSON_AddItemToObject(root, "planning", planning);

        cJSON* control = cJSON_CreateObject();
        cJSON_AddNumberToObject(control, "throttle", control_eff ? control_snap.throttle : 0.0);
        cJSON_AddNumberToObject(control, "brake", control_brake);
        cJSON_AddNumberToObject(control, "steering", control_eff ? control_snap.steering : 0.0);
        cJSON_AddBoolToObject(control, "emergency_stop", control_emergency_stop ? 1 : 0);
        cJSON_AddItemToObject(root, "control", control);

        cJSON* obstacles = cJSON_CreateArray();
        cJSON_AddItemToArray(obstacles, build_obstacle_json(f0));
        cJSON_AddItemToArray(obstacles, build_obstacle_json(f1));
        cJSON_AddItemToObject(root, "obstacles", obstacles);

        /* ── instant_reward（用于 learner reward-weighted 训练）── */
        {
            double speed = ego_v;
            double cte = ego_y;  /* 直路场景 ≈ CTE */
            double steer = control_eff ? control_snap.steering : 0.0;
            double r = 0.5;
            if (speed >= 8.0 && speed <= 15.0) r += 0.2;
            else if (speed < 2.0)              r -= 0.3;
            double acte = fabs(cte);
            if      (acte < 0.3) r += 0.2;
            else if (acte < 0.8) r += 0.1;
            else if (acte > 2.0) r -= 0.3;
            if (fabs(steer) < 0.05) r += 0.1;
            else if (fabs(steer) > 0.15) r -= 0.1;
            if (r < 0.0) r = 0.0;
            if (r > 1.0) r = 1.0;
            cJSON_AddNumberToObject(root, "reward", r);
        }

        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!s) {
            g.write_error = ENOMEM;
            g.reject_write++;
            LOG_ERROR("recorder", "sample serialize failed (ENOMEM), "
                      "recording latched unhealthy after %d samples",
                      g.sample_count);
            continue;
        }
        size_t slen = strlen(s);
        int write_ok = fwrite(s, 1, slen, g.out) == slen &&
                       fputc('\n', g.out) != EOF &&
                       fflush(g.out) == 0;
        int write_errno = errno;
        free(s);
        if (!write_ok) {
            /* 写失败锁存：计数不涨、health 降级、后续样本计
             * reject_write。末行可能撕裂，JSONL 消费者须容忍
             * 尾行不完整（与 bag salvage 同口径）。 */
            g.write_error = write_errno ? write_errno : EIO;
            g.reject_write++;
            LOG_ERROR("recorder", "sample write failed (%s) after %d "
                      "samples -> %s; recording latched unhealthy",
                      strerror(g.write_error), g.sample_count, g.out_path);
            continue;
        }
        g.sample_count++;
        g.keep_count++;

        if (g.sample_count % 50 == 1) {
            LOG_INFO("recorder", "#%d sample: v=%.1f y=%.2f → label(target_speed)=%.1f",
                     g.sample_count, ego_v, ego_y, planning_target_speed);
        }
    }

    LOG_INFO("recorder", "stopped (%d samples written → %s%s)",
             g.sample_count, g.out_path,
             g.write_error ? ", WRITE ERROR latched" : "");
    LOG_INFO("recorder", "quality: kept=%ld NaN=%ld reverse=%ld inconsistent=%ld "
             "stalled=%ld stale=%ld write=%ld parse=%ld",
             g.keep_count, g.reject_nan, g.reject_reverse,
             g.reject_inconsistent, g.reject_stalled,
             g.reject_stale, g.reject_write, g.reject_parse);
    statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
    statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整采样主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface recorder_vtable = {
    .execute = recorder_execute,
};

static const char* s_inputs[]  = { "fusion/localization", "planning/trajectory", "perception/obstacles", "control/cmd", "road/traffic_lights", "road/geometry", NULL };

/* 订阅表单一真相源（R10）：init 订阅、init 失败回滚、cleanup
 * 退订共用同一份，增删订阅只改此处——两份复制漂移即回滚漏
 * 退订、dlclose 后回调悬空（R9 同族）。 */
static const struct { const char* topic;
                      void (*cb)(const Message*, void*); }
k_subs[] = {
    {"fusion/localization", on_fusion},
    {"planning/trajectory", on_planning},
    {"perception/obstacles", on_obstacles},
    {"control/cmd", on_control},
    {"road/traffic_lights", on_traffic_lights},
    {"road/geometry", on_road_geometry},
};
#define RECORDER_SUB_COUNT (sizeof(k_subs) / sizeof(k_subs[0]))

static void recorder_unsubscribe_all(Transport* transport, int count) {
    for (int i = 0; i < count && i < (int)RECORDER_SUB_COUNT; i++)
        transport_unsubscribe(transport, k_subs[i].topic, k_subs[i].cb);
}
static const char* s_outputs[] = { NULL };

static NodePlugin s_plugin;  /* forward decl */

static int recorder_init(MessageBus* bus, Transport* transport,
                         DiscoveryManager* discovery, Scheduler* scheduler,
                         const char* params_json) {
    (void)bus;

    memset(&g, 0, sizeof(g));
    g.subscribed_count = 0;  /* 重 init 不带上一世计数 */
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;

    g.cfg_frequency_hz = 10.0;
    g.cfg_max_input_age_ms = 500.0;
    g.cfg_geometry_max_age_ms = 3000.0;
    strncpy(g.out_path, "/tmp/flow_train_samples.jsonl", sizeof(g.out_path) - 1);

    /* 数据质量过滤默认开启：正向前向驾驶模型，倒车/油门刹车同踩/长停滞都是脏样本 */
    g.filter_reverse = 1;
    g.filter_inconsistent = 1;
    g.filter_stalled = 1;

    /* v3 场景上下文默认值（与 inference_node.cpp 一致） */
    g.tl_state = -1.0;
    g.tl_distance = -1.0;
    g.road_curvature = 0.0;
    g.road_speed_limit = 30.0;
    g.lane_count = 2.0;
    g.lane_width = 3.5;
    g.ego_lane_offset = 0.0;

    if (params_json && params_json[0]) {
        /* 内嵌 NUL 拒绝：cJSON 把 \u0000 解进 valuestring 后按
         * C 字符串截断，output_path "...\u0000evil" 会静默变成
         * 前缀路径并截断该文件。原始文本扫 \u0000 转义（大小写
         * 不敏感），在场即 init 失败，不猜意图。 */
        for (const char* q = params_json; *q; q++) {
            if (q[0] == '\\' && (q[1] == 'u' || q[1] == 'U') &&
                q[2] == '0' && q[3] == '0' && q[4] == '0' &&
                q[5] == '0') {
                LOG_ERROR("recorder", "params_json contains embedded "
                          "NUL escape, refusing truncated strings");
                return -1;
            }
        }
        /* 严格 JSON：尾随垃圾/第二个对象不静默吞（与 ⑤ 同口径） */
        const char* params_end = NULL;
        cJSON* p = cJSON_ParseWithOpts(params_json, &params_end, 1);
        if (!p || !cJSON_IsObject(p)) {
            LOG_ERROR("recorder", "params_json must be a JSON object, "
                      "refusing defaults");
            if (p) cJSON_Delete(p);
            return -1;
        }
        /* 拼写/类型/重复全拒：未知键或类型错静默套默认值会让
         * 配置写错了还以为生效（与 ⑤ 参数契约同口径）。
         * 已知键表（合并时同步 ⑤ 已知键表）：frequency_hz /
         * max_input_age_ms / geometry_max_age_ms（number）、
         * output_path（string）、filter_reverse /
         * filter_inconsistent / filter_stalled（number|bool）。 */
        int params_bad = 0;
        unsigned seen_mask = 0;
        cJSON* j;
        cJSON_ArrayForEach(j, p) {
            const char* key = j->string ? j->string : "";
            int bit = -1, type_ok = 0;
            if (strcmp(key, "frequency_hz") == 0) {
                bit = 0; type_ok = cJSON_IsNumber(j);
                if (type_ok) g.cfg_frequency_hz = j->valuedouble;
            } else if (strcmp(key, "max_input_age_ms") == 0) {
                bit = 1; type_ok = cJSON_IsNumber(j);
                if (type_ok) g.cfg_max_input_age_ms = j->valuedouble;
            } else if (strcmp(key, "geometry_max_age_ms") == 0) {
                bit = 2; type_ok = cJSON_IsNumber(j);
                if (type_ok) g.cfg_geometry_max_age_ms = j->valuedouble;
            } else if (strcmp(key, "output_path") == 0) {
                bit = 3; type_ok = cJSON_IsString(j) &&
                                   j->valuestring[0] != '\0' &&
                                   strlen(j->valuestring) < sizeof(g.out_path);
                if (type_ok)
                    strncpy(g.out_path, j->valuestring,
                            sizeof(g.out_path) - 1);
            } else if (strcmp(key, "filter_reverse") == 0 ||
                       strcmp(key, "filter_inconsistent") == 0 ||
                       strcmp(key, "filter_stalled") == 0) {
                bit = strcmp(key, "filter_reverse") == 0 ? 4
                    : strcmp(key, "filter_inconsistent") == 0 ? 5 : 6;
                /* 只认 bool 或整数 0/1：0.5 经 valueint 截断成 0
                 * 会静默关掉过滤，2/-1/1e308 同理不照单全收 */
                type_ok = cJSON_IsBool(j) ||
                          (cJSON_IsNumber(j) &&
                           (j->valuedouble == 0.0 || j->valuedouble == 1.0));
                if (type_ok) {
                    int v = cJSON_IsBool(j) ? (cJSON_IsTrue(j) ? 1 : 0)
                                            : (int)j->valuedouble;
                    if (bit == 4) g.filter_reverse = v;
                    else if (bit == 5) g.filter_inconsistent = v;
                    else g.filter_stalled = v;
                }
            }
            if (bit < 0) {
                LOG_ERROR("recorder", "unknown params key '%s', "
                          "refusing defaults", key);
                params_bad = 1;
            } else if (!type_ok) {
                LOG_ERROR("recorder", "params key '%s' has wrong "
                          "type/value, refusing defaults", key);
                params_bad = 1;
            } else if (seen_mask & (1u << bit)) {
                LOG_ERROR("recorder", "duplicate params key '%s', "
                          "refusing defaults", key);
                params_bad = 1;
            } else {
                seen_mask |= 1u << bit;
            }
        }
        cJSON_Delete(p);
        if (params_bad) return -1;
    }
    /* 下界与生产周期对账：frequency 过小 sleep_us 强转溢出/
     * 节点事实死亡却 health=0；age 过小换算成 0us 必填源永远
     * 超龄零采样。frequency [0.1,1000]Hz、age [1,60000]ms。 */
    if (!isfinite(g.cfg_frequency_hz) || g.cfg_frequency_hz < 0.1 ||
        g.cfg_frequency_hz > 1000.0 ||
        !isfinite(g.cfg_max_input_age_ms) ||
        g.cfg_max_input_age_ms < 1.0 || g.cfg_max_input_age_ms > 60000.0 ||
        !isfinite(g.cfg_geometry_max_age_ms) ||
        g.cfg_geometry_max_age_ms < 1.0 ||
        g.cfg_geometry_max_age_ms > 60000.0) {
        LOG_ERROR("recorder", "invalid config frequency_hz=%.3f "
                  "max_input_age_ms=%.3f geometry_max_age_ms=%.3f",
                  g.cfg_frequency_hz, g.cfg_max_input_age_ms,
                  g.cfg_geometry_max_age_ms);
        return -1;
    }
    if (pthread_mutex_init(&g.lock, NULL) != 0) {
        LOG_ERROR("recorder", "mutex init failed");
        return -1;
    }
    g.lock_ready = 1;

    /* subscribe 返回值全查：任一失败 init 非零，不出现节点永远
     * 零采样却 health=0 的假健康（transport 为 NULL、route 表
     * 满同形态）。开样本文件放在全部可失败步骤之后（R10）：
     * init 失败不截断既有 old.jsonl——失败不应毁旧数据。回调
     * 在开文件前到达只锁存输入（execute 未启动、不写文件）。 */
    {
        size_t subscribed = 0;
        for (size_t i = 0; i < RECORDER_SUB_COUNT; i++) {
            if (transport_subscribe(transport, k_subs[i].topic,
                                    k_subs[i].cb, NULL) != 0) {
                LOG_ERROR("recorder", "subscribe %s failed",
                          k_subs[i].topic);
                /* 回滚已订阅：init 失败后 launcher 会 dlclose 本
                 * .so，残留回调指向已卸载代码 = 下一帧 segfault
                 * （R9 真链路实锤） */
                recorder_unsubscribe_all(transport, (int)subscribed);
                pthread_mutex_destroy(&g.lock);
                g.lock_ready = 0;
                return -1;
            }
            subscribed++;
        }
        g.subscribed_count = (int)subscribed;
        struct { const char* topic; uint32_t type_id; } ads[] = {
            {"fusion/localization", 0xF0ED10C0u},
            {"planning/trajectory", 0x3A7B1C2Du},
            {"perception/obstacles", 0x0B5A010Eu},
            {"control/cmd", 0x2D95C6Du},
        };
        /* advertise 只是拓扑公告（共享 discovery 表满时真 pipeline
         * 里会失败），不是数据路径：失败显式 WARN 不杀节点；
         * subscribe 才是数据路径，失败 init 非零（上）。 */
        for (size_t i = 0; i < sizeof(ads) / sizeof(ads[0]); i++) {
            if (discovery_advertise(discovery, ads[i].topic,
                                    ads[i].type_id,
                                    CAP_SUBSCRIBER, 0) != 0)
                LOG_WARN("recorder", "advertise %s failed "
                         "(topology announce only, recording continues)",
                         ads[i].topic);
        }
    }

    statem_init(&g.sm, NULL, SM_STATE_INITIALIZED, "recorder");
    statem_send_event(&g.sm, SM_EVENT_START, NULL);

    LOG_INFO("recorder", "initialized (%.0f Hz → %s)",
             g.cfg_frequency_hz, g.out_path);

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 喂给调度器 RateControl，与 execute() 内 usleep 周期一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "data_recorder");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = g.cfg_frequency_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &recorder_vtable, &cfg) != 0) {
        LOG_WARN("data_recorder", "task_base_init failed");
        /* 同 subscribe 失败：退订回滚，防 dlclose 后回调悬空 */
        recorder_unsubscribe_all(transport, g.subscribed_count);
        g.subscribed_count = 0;
        pthread_mutex_destroy(&g.lock);
        g.lock_ready = 0;
        return -1;
    }
    /* 最后才开样本文件：至此 init 不再有可失败步骤，截断既有
     * 文件只发生在节点确将启动时。开文件失败同样退订回滚。 */
    g.out = fopen(g.out_path, "w");
    if (!g.out) {
        LOG_ERROR("recorder", "cannot open output file %s: %s",
                  g.out_path, strerror(errno));
        recorder_unsubscribe_all(transport, g.subscribed_count);
        g.subscribed_count = 0;
        task_base_destroy(&g.taskbase);
        pthread_mutex_destroy(&g.lock);
        g.lock_ready = 0;
        return -1;
    }
    return 0;
}

static int recorder_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * recorder_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("recorder", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("recorder", "started (managed) [state=%s]", statem_state_name(&g.sm, g.sm.current));
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void recorder_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（recorder_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void recorder_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源（互斥锁等）。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    /* 退订与 init 同表：cleanup 后 launcher 可能 dlclose，
     * 残留回调同 init 失败形态悬空 */
    recorder_unsubscribe_all(g.transport, g.subscribed_count);
    g.subscribed_count = 0;
    if (g.out) {
        /* 耐久收尾全查：fflush+fsync+fclose 任一失败显式报错，
         * 不把可能未落盘的样本报成已存。 */
        int rc = fflush(g.out);
#if defined(_WIN32)
        if (rc == 0) rc = _commit(_fileno(g.out));
#else
        if (rc == 0) rc = fsync(fileno(g.out));
#endif
        int saved_errno = errno;
        if (fclose(g.out) != 0 && rc == 0) {
            rc = -1;
            saved_errno = errno;
        }
        g.out = NULL;
        if (rc != 0)
            LOG_ERROR("recorder", "final flush/fsync/close failed (%s) "
                      "for %s after %d samples written",
                      strerror(saved_errno), g.out_path, g.sample_count);
    }
    if (g.lock_ready) {
        pthread_mutex_destroy(&g.lock);
        g.lock_ready = 0;
    }
    LOG_INFO("recorder", "cleanup done");
}

static int recorder_health(void) {
    return (g.out && !g.write_error) ? 0 : -1;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "data_recorder",
    .version       = "1.0.0",
    .description   = "Training sample recorder (imitation learning JSONL)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = recorder_init,
    .start         = recorder_start,
    .stop          = recorder_stop,
    .cleanup       = recorder_cleanup,
    .health        = recorder_health,
    .taskbase      = &g.taskbase,
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
