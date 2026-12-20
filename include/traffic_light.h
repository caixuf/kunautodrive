#ifndef TRAFFIC_LIGHT_H
#define TRAFFIC_LIGHT_H

/**
 * @file traffic_light.h
 * @brief 共享红绿灯相位状态机（纯函数，无状态无副作用）
 *
 * 仿照 road_geometry.h 的"单一数据源共享"模式：sim_world / planning /
 * monitor 三方 include 同一份计算，保证仿真发布、规划决策、可视化对
 * "当前是什么灯"的理解完全一致。
 *
 * 相位循环：GREEN → FLASHING_GREEN → YELLOW → RED → GREEN → ...
 *   green_s    绿灯时长（s）
 *   yellow_s   黄灯时长（s）
 *   red_s      红灯时长（s）
 *   phase_offset_s  初始相位偏移（s），用于让多个灯错峰（默认 0）
 *
 * 总周期 T = green_s + yellow_s + red_s。给定仿真时刻 t（秒）：
 *   t' = (t + phase_offset_s) mod T
 *   t' ∈ [0, green_s)            → GREEN,  remain = green_s - t'
 *   t' ∈ [green_s, green_s+yellow_s) → YELLOW, remain = green_s+yellow_s - t'
 *   t' ∈ [green_s+yellow_s, T)       → RED,    remain = T - t'
 *
 * 任一时长 <= 0 时视为"无红绿灯"（恒返回 GREEN），与不含 traffic_lights
 * 字段的既有场景完全兼容（向后兼容，默认零风险）。
 */

#include <math.h>
#include <string.h>
#include <cjson/cJSON.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 灯状态枚举 ─────────────────────────────────────────── */

typedef enum {
    TL_GREEN          = 0,
    TL_FLASHING_GREEN = 1,
    TL_YELLOW         = 2,
    TL_RED            = 3
} TrafficLightState;

#define TL_FLASHING_GREEN_SECONDS 3.0

/* ── 相位计算结果 ───────────────────────────────────────── */

typedef struct {
    TrafficLightState state;   /**< 当前灯色 */
    double            remain_s;/**< 距下次切换的剩余时间（s） */
} TrafficLightPhase;

/**
 * 计算给定时刻 t 的红绿灯相位。
 *
 * @param t              仿真时刻（秒，从场景启动起算）
 * @param green_s        绿灯时长（s，<=0 视为无灯，恒返回 GREEN）
 * @param yellow_s       黄灯时长（s）
 * @param red_s          红灯时长（s）
 * @param phase_offset_s 初始相位偏移（s，默认 0）
 * @return TrafficLightPhase {state, remain_s}
 */
static inline TrafficLightPhase traffic_light_phase_at(double t,
                                                        double green_s,
                                                        double yellow_s,
                                                        double red_s,
                                                        double phase_offset_s) {
    TrafficLightPhase ph = { TL_GREEN, green_s };
    /* 无效时长 → 恒绿灯（等价于无红绿灯，向后兼容） */
    if (green_s <= 0.0 || yellow_s <= 0.0 || red_s <= 0.0) {
        ph.remain_s = 1e9;  /* "永远绿灯" */
        return ph;
    }

    double T = green_s + yellow_s + red_s;
    double tp = t + phase_offset_s;
    /* fmod 可能返回负数（t 为负时），修正到 [0, T) */
    double tp_mod = fmod(tp, T);
    if (tp_mod < 0.0) tp_mod += T;

    const double flashing_s = green_s > TL_FLASHING_GREEN_SECONDS
                                ? TL_FLASHING_GREEN_SECONDS : 0.0;
    const double steady_green_s = green_s - flashing_s;
    if (tp_mod < steady_green_s) {
        ph.state    = TL_GREEN;
        ph.remain_s = steady_green_s - tp_mod;
    } else if (tp_mod < green_s) {
        ph.state    = TL_FLASHING_GREEN;
        ph.remain_s = green_s - tp_mod;
    } else if (tp_mod < green_s + yellow_s) {
        ph.state    = TL_YELLOW;
        ph.remain_s = green_s + yellow_s - tp_mod;
    } else {
        ph.state    = TL_RED;
        ph.remain_s = T - tp_mod;
    }
    return ph;
}

/**
 * 灯状态 → 字符串（用于 JSON 序列化 / 日志）。
 */
static inline const char* traffic_light_state_str(TrafficLightState s) {
    switch (s) {
        case TL_GREEN:  return "green";
        case TL_FLASHING_GREEN: return "flashing_green";
        case TL_YELLOW: return "yellow";
        case TL_RED:    return "red";
        default:        return "green";
    }
}

/**
 * Whether a signal controls the current travel direction.
 *
 * y_lane is a forward-reference lateral offset: negative controls the
 * forward carriageway, positive controls the return carriageway. A centered
 * signal controls both directions. Each signal governs every lane on its
 * carriageway, not only the lane whose center equals y_lane.
 */
static inline int traffic_light_controls_direction(double lane_offset,
                                                   int on_return) {
    if (fabs(lane_offset) < 0.25) return 1;
    return on_return ? (lane_offset > 0.0) : (lane_offset < 0.0);
}

/* ── road/traffic_lights topic 共享解析 ──────────────────────────
 * flowsim 把灯序列化为
 * {"lights":[{x,y,lane_offset,state},...]}，
 * planning/behavior/inference/data_recorder 等多个节点消费同一份
 * topic。2026-07 起每个节点手写一份 cJSON 循环解析——schema 一改
 * 就要同步 N 处，漏一处就静默漂移。统一在此解析成 TrafficLightCache，
 * 消费端只读缓存。state 字符串与 traffic_light_state_str() 对应：
 * "red"→TL_RED、"yellow"→TL_YELLOW、"flashing_green"→
 * TL_FLASHING_GREEN、其余→TL_GREEN。 */
#define TL_CACHE_MAX 16

typedef struct {
    double x[TL_CACHE_MAX];           /* 停止线世界 x（m） */
    double y[TL_CACHE_MAX];           /* 停止线世界 y（m） */
    double lane_offset[TL_CACHE_MAX]; /* 前向参考系管辖半幅偏移（m） */
    int    state[TL_CACHE_MAX];       /* 直行/主信号 TrafficLightState */
    int    has_left_arrow[TL_CACHE_MAX]; /* 1=带独立左转箭头信号头 */
    int    left_state[TL_CACHE_MAX];  /* 左转箭头 TrafficLightState（缺省跟随 state） */
    double approach_heading[TL_CACHE_MAX]; /* 来车进入方向朝向 (rad, ENU) */
    int    has_approach_heading[TL_CACHE_MAX]; /* 1=JSON 提供了 approach_heading */
    double remain_s[TL_CACHE_MAX];    /* 距下次相位切换剩余秒（发布端一直有，
                                       * 旧解析丢弃 → 黄灯两难区判定无时间输入） */
    double left_remain_s[TL_CACHE_MAX]; /* 左转箭头相位剩余秒，缺省跟随 remain_s */
    int    count;                     /* 灯数量 */
    int    valid;                     /* 收到过非空 lights 数组 */
} TrafficLightCache;

static inline int traffic_light_parse_state_str(const char* s) {
    if (!s) return TL_GREEN;
    if (strcmp(s, "red") == 0)            return TL_RED;
    if (strcmp(s, "yellow") == 0)         return TL_YELLOW;
    if (strcmp(s, "flashing_green") == 0) return TL_FLASHING_GREEN;
    return TL_GREEN;
}

static inline int traffic_light_matches_route_tangent(
    double tl_approach_h, int tl_has_approach_h,
    double tl_lane_offset, int on_return,
    double path_h, double lat_dist_m, double road_half_width_m) {
    if (tl_has_approach_h) {
        if (cos(tl_approach_h - path_h) <= 0.5) return 0;
        double max_lat = (road_half_width_m > 1.0 ? road_half_width_m : 3.5) + 5.5;
        return lat_dist_m <= max_lat ? 1 : 0;
    }
    return traffic_light_controls_direction(tl_lane_offset, on_return);
}

static inline int traffic_light_detect_turn_ahead(
    const double* rx, const double* ry, const double* rs, int n,
    double ref_s, double look_before_m, double look_after_m) {
    if (!rx || !ry || !rs || n < 3) return 0;
    double h0 = 0.0;
    int have_h0 = 0;
    for (int i = 0; i + 1 < n; i++) {
        double ds = rs[i + 1] - rs[i];
        if (ds < 0.2) continue;
        double mid_s = 0.5 * (rs[i] + rs[i + 1]);
        if (rs[i + 1] >= ref_s - look_before_m && rs[i] <= ref_s + 2.0) {
            h0 = atan2(ry[i + 1] - ry[i], rx[i + 1] - rx[i]);
            have_h0 = 1;
            if (rs[i + 1] >= ref_s && mid_s >= ref_s - 2.0) break;
        }
    }
    if (!have_h0) return 0;
    for (int i = 0; i + 1 < n; i++) {
        double ds = rs[i + 1] - rs[i];
        if (ds < 0.2) continue;
        double mid_s = 0.5 * (rs[i] + rs[i + 1]);
        if (mid_s < ref_s + 5.0 || mid_s > ref_s + look_after_m) continue;
        double hk = atan2(ry[i + 1] - ry[i], rx[i + 1] - rx[i]);
        double dh = atan2(sin(hk - h0), cos(hk - h0));
        if (dh > 0.35 && dh < 2.65) return 1;
        if (dh < -0.35 && dh > -2.65) return -1;
    }
    return 0;
}

static inline int traffic_light_detect_left_turn_ahead(
    const double* rx, const double* ry, const double* rs, int n,
    double ref_s, double look_before_m, double look_after_m) {
    return traffic_light_detect_turn_ahead(rx, ry, rs, n, ref_s, look_before_m, look_after_m) == 1 ? 1 : 0;
}

static inline int traffic_light_has_left_arrow_ahead(
    const TrafficLightCache* tl, double ego_x, double ego_y, double ego_h, double max_dist_m) {
    if (!tl || !tl->valid) return 0;
    const double ch = cos(ego_h), sh = sin(ego_h);
    for (int i = 0; i < tl->count; i++) {
        if (!tl->has_left_arrow[i]) continue;
        double dx = tl->x[i] - ego_x, dy = tl->y[i] - ego_y;
        double along = dx * ch + dy * sh;
        double lat = fabs(-dx * sh + dy * ch);
        if (along > 0.0 && along <= max_dist_m && lat <= 18.0) {
            if (!tl->has_approach_heading[i] || cos(tl->approach_heading[i] - ego_h) > 0.5) {
                return 1;
            }
        }
    }
    return 0;
}

static inline int traffic_light_effective_state(
    int main_state, int has_left_arrow, int left_state, int is_left_turn) {
    if (has_left_arrow && is_left_turn) return left_state;
    return main_state;
}

static inline void traffic_lights_parse(const char* json, TrafficLightCache* c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->valid = 0;
    if (!json) return;
    cJSON* root = cJSON_Parse(json);
    if (!root) return;
    cJSON* lights = cJSON_GetObjectItemCaseSensitive(root, "lights");
    if (lights && cJSON_IsArray(lights)) {
        cJSON* light;
        cJSON_ArrayForEach(light, lights) {
            if (c->count >= TL_CACHE_MAX) break;
            cJSON* item;
            c->x[c->count]                    = 0.0;
            c->y[c->count]                    = 0.0;
            c->lane_offset[c->count]          = -1.75;
            c->state[c->count]                = TL_GREEN;
            c->has_left_arrow[c->count]       = 0;
            c->left_state[c->count]           = TL_GREEN;
            c->approach_heading[c->count]     = 0.0;
            c->has_approach_heading[c->count] = 0;
            c->remain_s[c->count]             = 0.0;
            c->left_remain_s[c->count]        = 0.0;
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "x")) &&
                cJSON_IsNumber(item)) c->x[c->count] = item->valuedouble;
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "y")) &&
                cJSON_IsNumber(item)) c->y[c->count] = item->valuedouble;
            else if ((item = cJSON_GetObjectItemCaseSensitive(light, "y_lane")) &&
                     cJSON_IsNumber(item)) c->y[c->count] = item->valuedouble;
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "lane_offset")) &&
                cJSON_IsNumber(item)) {
                c->lane_offset[c->count] = item->valuedouble;
            }
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "approach_heading")) &&
                cJSON_IsNumber(item)) {
                c->approach_heading[c->count] = item->valuedouble;
                c->has_approach_heading[c->count] = 1;
            }
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "remain_s")) &&
                cJSON_IsNumber(item)) {
                c->remain_s[c->count] = item->valuedouble;
            }
            c->left_remain_s[c->count] = c->remain_s[c->count];
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "left_remain_s")) &&
                cJSON_IsNumber(item)) {
                c->left_remain_s[c->count] = item->valuedouble;
            }
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "state")) && cJSON_IsString(item)) {
                c->state[c->count] = traffic_light_parse_state_str(item->valuestring);
            }
            c->left_state[c->count] = c->state[c->count];
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "has_left_arrow")) &&
                cJSON_IsBool(item)) {
                c->has_left_arrow[c->count] = cJSON_IsTrue(item) ? 1 : 0;
            }
            if ((item = cJSON_GetObjectItemCaseSensitive(light, "left_state")) &&
                cJSON_IsString(item)) {
                c->left_state[c->count] = traffic_light_parse_state_str(item->valuestring);
                c->has_left_arrow[c->count] = 1;
            }
            c->count++;
        }
        c->valid = (c->count > 0) ? 1 : 0;
    }
    cJSON_Delete(root);
}

#ifdef __cplusplus
}
#endif

#endif /* TRAFFIC_LIGHT_H */
