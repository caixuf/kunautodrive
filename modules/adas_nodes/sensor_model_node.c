/**
 * sensor_model_node.c — 传感器模型节点插件
 *
 * 从 vehicle/state 真值生成带噪声/视场/简化遮挡约束的传感器输出。
 *
 * 输入 topics: vehicle/state, environment/state
 * 输出 topics: sensor/lidar, sensor/lidar_points, sensor/gps, sensor/camera
 */

#include "node_plugin.h"
#include "task_interface.h"
#include "adas_msgs_gen.h"
#include "nmea_parser.h"
#include "sensor_model_weather.h"   /* 可见度/天气 → 衰减（与单测共用） */
#include "lidar_scan.h"
#include "radar_model.h"             /* L3-P2 冗余：雷达观测模型（header-only） */             /* mode=1 3D 观测模型（与单测共用） */
#include "transport.h"
#include "discovery.h"
#include "topic_registry.h"
#include "clock_service.h"
#include "degrade_ladder.h"   /* L3-P2 看门狗 */
#include "logger.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <cjson/cJSON.h>

static struct {
    Transport* transport;
    DiscoveryManager* discovery;
    Scheduler* scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 sensor_model_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase taskbase;

    double ego_x;
    double ego_y;
    double ego_heading;
    double ego_speed;
    double ego_z;
    double ego_pitch;
    double ego_roll;

    int n_obs;
    double obs_x[128];
    double obs_y[128];
    double obs_z[128];
    double obs_heading[128];
    /* 障碍物物理尺寸（vehicle/state 的 ol%d/ow%d，米）。真点云的 AABB 半宽
     * 直接取自这里 —— 旧实现对所有障碍物硬编码 4.6×2.0 的车盒，行人
     * （0.5×0.5）会被当成车聚出来，下游类型判定必然错。 */
    double obs_length[128];
    double obs_width[128];
    double obs_height[128];

    uint32_t frame_id;

    int lidar_rate_hz;
    double lidar_fov_deg;
    double lidar_max_range_m;
    double obs_noise_std_m;
    int enable_simple_occlusion;
    int lidar_mode;  /* 0=旧 LidarFrame 编点云（默认）；1=射线投射真点云 + 距离噪声 + 丢失率 */
    /* mode=1 的 3D 扫描规格（mode=0 时全部 inert）。量程/噪声/FOV 复用上面的
     * lidar_max_range_m / obs_noise_std_m / lidar_fov_deg，避免第二份事实源。 */
    int    lidar_azimuth_rays;
    int    lidar_channels;
    double lidar_vfov_min_deg;
    double lidar_vfov_max_deg;
    double lidar_height_m;
    double lidar_noise_rel;  /* 相对测距噪声（1σ 增量/米） */
    uint64_t scan_rng;   /* lidar_scan 自持 RNG 状态（不碰全局 rand） */
    double camera_visibility_factor;

    /* ── L3-P2 冗余：毫米波雷达 ──
     * 与 LiDAR/相机互补：测距远、不受光照/恶劣天气影响，但角分辨率低。
     * enable_radar 默认 0（默认管线**零行为变化**），由 pipeline params 打开。 */
    int    enable_radar;
    double radar_max_range_m;
    double radar_fov_deg;
    double radar_rate_hz;
    double radar_range_noise_m;
    double radar_azimuth_noise_deg;
    uint64_t radar_rng;
    uint64_t last_radar_us;
    char   weather[32];
    char   lighting[16];         /* day / dusk / night（environment/state） */
    double weather_attenuation;  /* 0.0=clear, 0.5=moderate rain/fog, 1.0=dense fog */

    /* 真实 GPS 传感器格式接入：可选 NMEA 0183 日志回放 */
    char     gps_nmea_file[256];
    GpsData* nmea_frames;   /* 从 NMEA 日志解析出的 GPS 帧序列 */
    int      nmea_count;    /* 帧数量 */
    int      nmea_idx;      /* 回放游标 */

    /* Phase C: 确定性传感器退化/偏移注入（默认全 0，零行为变化） */
    int64_t  camera_phase_offset_us;
    double   extrinsic_x_bias_m;
    double   extrinsic_y_bias_m;
    double   extrinsic_yaw_bias_rad;
    double   drop_frame_prob;
} g;

#define SENSOR_NMEA_MAX_FRAMES 8192

/* 从 NMEA 0183 日志文件加载 GPS 帧序列。返回加载帧数（失败返回 0）。 */
static int load_nmea_gps_log(const char* path, GpsData** out_frames) {
    FILE* f = fopen(path, "r");
    if (!f) {
        LOG_WARN("sensor_model", "cannot open NMEA file: %s", path);
        return 0;
    }
    GpsData* frames = (GpsData*)calloc(SENSOR_NMEA_MAX_FRAMES, sizeof(GpsData));
    if (!frames) { fclose(f); return 0; }

    NmeaParser parser;
    nmea_parser_init(&parser);

    int count = 0;
    char line[256];
    while (count < SENSOR_NMEA_MAX_FRAMES && fgets(line, sizeof(line), f)) {
        GpsData gps;
        if (nmea_parse_line(&parser, line, &gps) == NMEA_OK) {
            frames[count++] = gps;
        }
    }
    if (count >= SENSOR_NMEA_MAX_FRAMES && !feof(f)) {
        LOG_WARN("sensor_model",
                 "NMEA file truncated at %d frames (SENSOR_NMEA_MAX_FRAMES): %s",
                 count, path);
    }
    fclose(f);

    if (count == 0) {
        LOG_WARN("sensor_model", "NMEA file had no valid GPS fixes: %s", path);
        free(frames);
        return 0;
    }
    *out_frames = frames;
    return count;
}

static double rand_uniform_signed(double span) {
    return (((double)rand() / (double)RAND_MAX) * 2.0 - 1.0) * span;
}

static int obstacle_in_fov(double rx, double ry, double max_range_m, double fov_deg) {
    const double range = hypot(rx, ry);
    if (range > max_range_m || range < 0.05) return 0;
    const double half_fov_rad = (fov_deg * 0.5) * M_PI / 180.0;
    const double ang = atan2(ry, rx);
    return fabs(ang) <= half_fov_rad;
}

/* ── mode=1 真点云：射线投射 + 距离相关噪声 + 丢失率 ────────────────
 *
 * 背景（2026-09 handoff §4.3 仿真感知自证闭环）：
 *   原 sensor_model 把 ego 自己的带噪位置当 sensor/lidar 发布
 * （lidar.x = ego_x + noise），下游 perception_node 反而基于 obstacle 列表
 * 写死 24 个地面环 + 8×N 点 → DBSCAN 重新聚回 → fusion_node 把 lidar->x
 * 当真值。整个链路在"模拟传感器"，不是"模拟物理"。
 *
 * 真点云路径（lidar_mode=1）：
 *   - 在传感器系发射"方位射线 × 仰角层"的 3D 射线
 *   - 每根射线与每个 obstacle 的 3D AABB 求最近 hit；AABB 尺寸取该障碍物
 *     自己的 ol/ow（行人 0.5×0.5 与车 4.6×2.0 不再混为一谈），高度由宽度
 *     启发式补齐（vehicle/state 不发高度）
 *   - hit 点沿射线方向叠加高斯测距噪声 σ = obs_noise_std_m + lidar_noise_rel·range
 *   - 固定丢失率（默认 5%）随机丢弃射线，模拟空气/遮挡
 *   - intensity 按 exp(-range/30) 衰减
 *   - 写满点云容量即停并把丢弃数上报（旧实现此处无守卫，会越界写内存）
 *   - 以 LidarPointCloud（二进制，LIDARPOINTCLOUD_TYPE_ID）发 sensor/lidar_points
 *
 * 扫描形态、量程、噪声、容量守卫与"可达距离"推导全部在 `lidar_scan.{h,c}`
 * （与 tests/test_adas_nodes_logic.c 共用同一份实现，反漂移）。本节点只负责
 * g 状态 → plan/targets 的映射 + 序列化发布。
 *
 * 坐标约定：**传感器（车体）系** —— 原点在传感器安装点，x 前、y 左、z 上。
 * 这是 LidarPointCloud 给 LIO/感知用的正确语义，consumer 因此不需要位姿变换。
 * （旧实现发世界系坐标，只有 ego 自己知道自己在哪，等于把定位真值漏给点云。）
 *
 * lidar_mode=0（默认）→ 不发 sensor/lidar_points，旧 LidarFrame 行为完全
 * 不变；lidar_mode=1 → 发真点云，LidarFrame.point_count 反映真实命中数
 * （不再 62000+visible*450 编的）。
 *
 * 已知限制：
 *   - 障碍物朝向 / 高度：vehicle/state 不发布，AABB 近似"与 ego 同向" +
 *     高度按 ow 启发式（横穿/掉头目标会失真）
 *   - 单帧 2048 点是 LidarPointCloud 契约上限，放大扫描密度时会触发容量守卫
 *   - 未对 world/buildings OBB 投射（建筑遮挡由 consumer 侧 LOS 过滤补）
 */
/* mode=1 真点云：射线 + 距离噪声 + 丢失，发布 sensor/lidar_points 二进制点云。
 * 返回本帧命中点数（供 LidarFrame.point_count 用）。空场景（count=0）也发，
 * 否则下游分不清"传感器没跑"和"前方真的没东西"。 */
static uint32_t publish_raycast_points(uint32_t frame_id, uint64_t timestamp_us) {
    /* 传感器规格 → LidarScanPlan。量程/噪声/FOV 复用 mode=0 也读的三个字段，
     * 保证新增参数只有"扫描形态"（射线数/仰角层/FOV/安装高度）。 */
    LidarScanPlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.azimuth_rays    = g.lidar_azimuth_rays;
    plan.channels        = g.lidar_channels;
    plan.hfov_deg        = g.lidar_fov_deg;
    plan.vfov_min_deg    = g.lidar_vfov_min_deg;
    plan.vfov_max_deg    = g.lidar_vfov_max_deg;
    plan.range_max_m     = sensor_model_lidar_effective_range(
        g.lidar_max_range_m, g.weather_attenuation);
    plan.mount_height_m  = g.lidar_height_m;
    /* 测距噪声：绝对项沿用 obs_noise_std_m（weather 放大 1.5×，与 mode=0 口径一致），
     * 相对项单独给 —— 绝不能回到 σ=0.08·range（33m 处 2.6m，会糊掉相邻目标）。 */
    plan.noise_std_m     = g.obs_noise_std_m * (1.0 + 1.5 * g.weather_attenuation);
    plan.noise_rel       = g.lidar_noise_rel;
    plan.loss_rate       = sensor_model_lidar_loss_rate(0.05, g.weather_attenuation);
    /* intensity 衰减系数：30m 半衰期 ≈ exp(-1)≈0.37（接近真实 LiDAR） */
    plan.intensity_tau_m = 30.0;
    /* 扫描周期：time_offset_us 按方位角在 FOV 上的进度分布（旋转式 LiDAR sweep） */
    plan.sweep_us        = 1e6 / (double)(g.lidar_rate_hz > 0 ? g.lidar_rate_hz : 20);
    plan.ego_z           = g.ego_z;
    plan.ego_pitch       = g.ego_pitch;
    plan.ego_roll        = g.ego_roll;
    if (lidar_scan_plan_sanitize(&plan)) {
        static int warned = 0;   /* 只在首次越界时提示，避免每帧刷屏 */
        if (!warned) {
            LOG_WARN("sensor_model",
                     "lidar scan params clamped (range<=%.0fm rays<=2048 channels<=64)",
                     (double)LIDAR_SCAN_MAX_RANGE_M);
            warned = 1;
        }
    }

    /* 障碍物（世界系 + 尺寸）→ 观测目标。高度由宽度启发式补齐：vehicle/state
     * 不发布各障碍物高度，3D AABB 必须自己构造。 */
    LidarScanTarget targets[128];
    const int n_targets = (g.n_obs > 0 && g.n_obs <= 128) ? g.n_obs : 0;
    for (int i = 0; i < n_targets; i++) {
        targets[i].x           = g.obs_x[i];
        targets[i].y           = g.obs_y[i];
        targets[i].z           = g.obs_z[i];
        targets[i].heading     = g.obs_heading[i];
        targets[i].has_heading = 1;
        targets[i].length      = g.obs_length[i];
        targets[i].width       = g.obs_width[i];
        targets[i].height      = (g.obs_height[i] >= 0.08)
            ? g.obs_height[i]
            : lidar_scan_height_from_width(g.obs_width[i]);
    }

    /* 40KB → 静态缓冲，不能放栈上 */
    static LidarPointCloud cloud;
    uint32_t dropped = 0;
    lidar_scan_generate(&plan, targets, n_targets, g.ego_x, g.ego_y, g.ego_heading,
                        frame_id, timestamp_us, &g.scan_rng, &cloud, &dropped);
    if (dropped > 0) {
        /* 容量守卫触发（写满 2048 后丢弃）：旧实现在这里会越界写内存。 */
        static int warn_frames = 0;
        if (warn_frames < 20) {
            LOG_WARN("sensor_model", "lidar cloud full: dropped %u hits (cap %u)",
                     dropped,
                     (unsigned)(sizeof(cloud.points) / sizeof(cloud.points[0])));
            warn_frames++;
        }
    }

    /* 必须走生成的序列化器，不能直接把结构体内存当 payload：msg_codegen 的
     * 线格式假设字段紧密排布（LidarPointCloud 线格式 40980B），但 C 结构体是
     * 自然对齐的（uint64 timestamp_us 在 uint32 frame_id 之后被填充到 offset 8
     * → sizeof = 40984）。裸 memcpy 结构体会让对端 deserialize 读到错位的字段
     * （count 落在 timestamp 的高 32 位 → 恒 0），点云静默变空。
     * 这是 msg_codegen 的既有缺陷（生成器无 pack 指令但按 pack 算 size），
     * 本节点只能按线格式发；详见 docs/HANDOFF_2026-09-21b.md。 */
    static uint8_t wire[sizeof(LidarPointCloud)];
    size_t wire_len = 0;
    if (LidarPointCloud_serialize(&cloud, wire, &wire_len) != 0) return 0;

    Message msg;
    msg_init_typed(&msg, TOPIC_SENSOR_LIDAR_POINTS, "sensor_model",
                   LIDARPOINTCLOUD_TYPE_ID, LIDARPOINTCLOUD_SCHEMA_VERSION,
                   wire, wire_len);
    transport_publish(g.transport, TOPIC_SENSOR_LIDAR_POINTS,
                      message_bus_message_data(&msg), msg.data_size);
    return cloud.count;
}

static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;

    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "x")) && cJSON_IsNumber(j))
        g.ego_x = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "y")) && cJSON_IsNumber(j))
        g.ego_y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "hdg")) && cJSON_IsNumber(j))
        g.ego_heading = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "spd")) && cJSON_IsNumber(j))
        g.ego_speed = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
        g.ego_z = j->valuedouble;
    else
        g.ego_z = 0.0;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "pitch")) && cJSON_IsNumber(j))
        g.ego_pitch = j->valuedouble;
    else
        g.ego_pitch = 0.0;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "roll")) && cJSON_IsNumber(j))
        g.ego_roll = j->valuedouble;
    else
        g.ego_roll = 0.0;

    int n = 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "n_obs")) && cJSON_IsNumber(j))
        n = (int)j->valuedouble;
    /* 0 就是 0：旧代码把 n<1 兜底成 3，在 ego 原点伪造 3 个障碍物。旧的点数
     * 估计靠 obstacle_in_fov 的 range<0.05 把它们滤掉所以没暴露；真点云的
     * ray_aabb_t 在射线原点位于盒内时返回 tmax>0 → 幻影会变成真实命中。 */
    if (n < 0) n = 0;
    if (n > 128) n = 128;
    g.n_obs = n;

    for (int i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof(key), "ox%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_x[i] = j->valuedouble;
        snprintf(key, sizeof(key), "oy%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_y[i] = j->valuedouble;
        g.obs_z[i] = 0.0;
        snprintf(key, sizeof(key), "oz%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_z[i] = j->valuedouble;
        g.obs_heading[i] = 0.0;
        snprintf(key, sizeof(key), "ohdg%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_heading[i] = j->valuedouble;

        /* 尺寸：真点云 AABB 用障碍物自己的长宽，缺字段时退回标准乘用车 */
        g.obs_length[i] = 4.6;
        snprintf(key, sizeof(key), "ol%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_length[i] = j->valuedouble;
        g.obs_width[i] = 2.0;
        snprintf(key, sizeof(key), "ow%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_width[i] = j->valuedouble;
        /* Compact street/bay objects (wheel stops ~0.16m, bollards ~0.18m) must keep true OBB sizes */
        if (!(g.obs_length[i] >= 0.08 && g.obs_length[i] <= 40.0)) g.obs_length[i] = 4.6;
        if (!(g.obs_width[i]  >= 0.08 && g.obs_width[i]  <= 40.0)) g.obs_width[i]  = 2.0;
        g.obs_height[i] = lidar_scan_height_from_width(g.obs_width[i]);
        snprintf(key, sizeof(key), "oh%d", i);
        if ((j = cJSON_GetObjectItemCaseSensitive(root, key)) && cJSON_IsNumber(j))
            g.obs_height[i] = j->valuedouble;
        if (!(g.obs_height[i] >= 0.08 && g.obs_height[i] <= 12.0))
            g.obs_height[i] = lidar_scan_height_from_width(g.obs_width[i]);
    }

    cJSON_Delete(root);
}

static void on_environment_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    double visibility_m = 200.0;
    cJSON* visibility = cJSON_GetObjectItemCaseSensitive(root, "visibility_m");
    if (cJSON_IsNumber(visibility)) {
        visibility_m = visibility->valuedouble;
    }
    cJSON* weather_obj = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (cJSON_IsString(weather_obj) && weather_obj->valuestring) {
        strncpy(g.weather, weather_obj->valuestring, sizeof(g.weather) - 1);
        g.weather[sizeof(g.weather) - 1] = '\0';
    }
    cJSON* lighting_obj = cJSON_GetObjectItemCaseSensitive(root, "lighting");
    if (cJSON_IsString(lighting_obj) && lighting_obj->valuestring) {
        strncpy(g.lighting, lighting_obj->valuestring, sizeof(g.lighting) - 1);
        g.lighting[sizeof(g.lighting) - 1] = '\0';
    }
    /* 可见度/天气/光照 → 相机退化 + 传感器衰减：纯逻辑在 sensor_model_weather.c
     * （与单测共用同一份实现，见 tests/test_adas_nodes_logic.c）。
     * 方向一：相机不再是"LiDAR 帧 × 可见度"，而是可见度 × 天气对比度 × 光照，
     * 夜间/逆光/雾霾各有确定性分量，与雷达构成可对比的退化模态。 */
    const SensorCameraDegradation cam_deg =
        sensor_model_camera_degradation(visibility_m, g.weather, g.lighting);
    g.camera_visibility_factor = cam_deg.effective;
    g.weather_attenuation = sensor_model_weather_attenuation(visibility_m, g.weather);

    cJSON_Delete(root);
}

/* ── L3-P2 冗余：毫米波雷达 ────────────────────────────────────────
 * 观测模型已抽离到 modules/adas_nodes/radar_model.h（header-only），
 * 使本节点与单测链接**同一份实现**，无副本漂移（与 lidar_scan /
 * sensor_model_weather 同一策略）。这里只负责组帧 + 发布。 */
static uint32_t publish_radar_targets(uint64_t timestamp_us) {
    RadarConfig cfg = {
        .range_max_m           = g.radar_max_range_m,
        .hfov_deg              = g.radar_fov_deg,
        .range_noise_std_m     = g.radar_range_noise_m,
        .azimuth_noise_std_deg = g.radar_azimuth_noise_deg,
    };
    RadarEgo ego = {
        .x = g.ego_x, .y = g.ego_y,
        .heading = g.ego_heading, .speed = g.ego_speed,
    };
    RadarObsTarget targets[128];
    const int n_obs = (g.n_obs > 0 && g.n_obs <= 128) ? g.n_obs : 0;
    for (int i = 0; i < n_obs; i++) {
        targets[i].x = g.obs_x[i];
        targets[i].y = g.obs_y[i];
        targets[i].length = g.obs_length[i];
        targets[i].width = g.obs_width[i];
    }

    static RadarFrame frame;   /* ~1KB，静态避免栈压力 */
    const uint32_t n = radar_build_frame(&cfg, &ego, targets, n_obs,
                                         g.weather_attenuation, &g.radar_rng,
                                         &frame);
    frame.frame_id     = g.frame_id;
    frame.timestamp_us = timestamp_us;
    frame.sensor_id    = 0;
    frame.reserved     = 0;

    Message msg;
    msg_init_typed(&msg, "sensor/radar", "sensor_model",
                   RADARFRAME_TYPE_ID, RADARFRAME_SCHEMA_VERSION,
                   &frame, sizeof(frame));
    transport_publish(g.transport, "sensor/radar", msg.data, msg.data_size);
    return n;
}

static uint32_t estimate_visible_point_count(void) {
    double vis_r[128], vis_a[128];
    int vis_count = 0;

    const double ch = cos(-g.ego_heading);
    const double sh = sin(-g.ego_heading);

    for (int i = 0; i < g.n_obs && vis_count < 128; i++) {
        const double dx = g.obs_x[i] - g.ego_x;
        const double dy = g.obs_y[i] - g.ego_y;
        const double rx = dx * ch - dy * sh;
        const double ry = dx * sh + dy * ch;
        if (!obstacle_in_fov(rx, ry, g.lidar_max_range_m, g.lidar_fov_deg)) {
            continue;
        }
        vis_r[vis_count] = hypot(rx, ry);
        vis_a[vis_count] = atan2(ry, rx);
        vis_count++;
    }

    int visible_after_occ = vis_count;
    if (g.enable_simple_occlusion) {
        int keep[128];
        const double occ_beam = 5.0 * M_PI / 180.0;
        for (int i = 0; i < vis_count; i++) keep[i] = 1;
        for (int i = 0; i < vis_count; i++) {
            if (!keep[i]) continue;
            for (int j = 0; j < vis_count; j++) {
                if (i == j || !keep[j]) continue;
                if (fabs(vis_a[i] - vis_a[j]) < occ_beam && vis_r[j] + 2.0 < vis_r[i]) {
                    keep[i] = 0;
                    break;
                }
            }
        }
        visible_after_occ = 0;
        for (int i = 0; i < vis_count; i++) visible_after_occ += keep[i];
    }

    return (uint32_t)(62000 + visible_after_occ * 450 + (g.frame_id % 1024));
}

static ClockLockstepSlot g_lockstep = {-1, 0};

static int sensor_model_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "sensor_model");

    long period_us = 1000000L / (g.lidar_rate_hz > 0 ? g.lidar_rate_hz : 20);

    while (!task->should_stop) {
        /* L3-P2 看门狗：感知链源头。掉线时报 sensor_timeout 而不是
         * control_timeout（后者会把人指向错误的层）。 */
        degrade_supervisor_record_heartbeat("sensor_model_node",
                                            (int64_t)(clock_now_monotonic_wall_us() / 1000));
        usleep((unsigned long)period_us);
        if (task->should_stop) break;

        double weather_noise_scale = 1.0 + 1.5 * g.weather_attenuation;
        double noise_x = rand_uniform_signed(g.obs_noise_std_m * weather_noise_scale);
        double noise_y = rand_uniform_signed(g.obs_noise_std_m * weather_noise_scale);

        /* mode=1 真点云：射线投射 + 距离相关噪声 + 丢失率，发 sensor/lidar_points。
         * 与 sensor/lidar 并行发布（不替代 LidarFrame，向后兼容）。空场景
         * count=0 也发：下游靠"本帧有没有新点云"区分"传感器没跑"与"前方没东西"，
         * 后者必须发出空 ObstacleList 去清下游跟踪。 */
        uint32_t hit_points = 0;
        if (g.lidar_mode == 1) {
            hit_points = publish_raycast_points(g.frame_id, clock_now_us());
        }

        float lidar_intensity = (float)(0.85 * (1.0 - 0.4 * g.weather_attenuation));
        if (lidar_intensity < 0.2f) lidar_intensity = 0.2f;

        LidarFrame lidar = {
            .x = (float)(g.ego_x + noise_x),
            .y = (float)(g.ego_y + noise_y),
            .z = (float)g.ego_z,
            .intensity = lidar_intensity,
            /* mode=1：真实命中数；mode=0：保留旧的可见点数估计（含 weather 衰减） */
            .point_count = (g.lidar_mode == 1)
                         ? hit_points
                         : (uint32_t)(estimate_visible_point_count() * (1.0 - 0.3 * g.weather_attenuation)),
            .frame_id = g.frame_id,
        };
        Message lmsg;
        msg_init_typed(&lmsg, "sensor/lidar", "sensor_model",
                       LIDARFRAME_TYPE_ID, LIDARFRAME_SCHEMA_VERSION,
                       &lidar, sizeof(lidar));
        transport_publish(g.transport, "sensor/lidar", lmsg.data, lmsg.data_size);

        /* B1 地下车库及出口斜坡下段（ego_z < -1.5m）屏蔽 GNSS，由室内 LiDAR SLAM 接管定位 */
        if (g.frame_id % 2 == 0 && g.ego_z >= -1.5) {
            GpsData gps;
            if (g.nmea_count > 0) {
                /* 真实 NMEA 0183 日志回放：循环播放解析出的 GPS 帧 */
                gps = g.nmea_frames[g.nmea_idx];
                g.nmea_idx = (g.nmea_idx + 1) % g.nmea_count;
            } else {
                double noise_s = rand_uniform_signed(0.25 * (1.0 + 0.8 * g.weather_attenuation));
                double noise_h = rand_uniform_signed(0.25 * (1.0 + 0.8 * g.weather_attenuation));
                float accuracy = 0.5f + (float)(2.5 * g.weather_attenuation);
                gps = (GpsData){
                    .latitude = 39.904 + g.ego_x * 0.00001,
                    .longitude = 116.407 + g.ego_y * 0.00001,
                    .speed_mps = (float)(g.ego_speed + noise_s),
                    .heading_deg = (float)(g.ego_heading * 180.0 / M_PI + noise_h),
                    .accuracy_m = accuracy,
                };
            }
            Message gmsg;
            msg_init_typed(&gmsg, "sensor/gps", "sensor_model",
                           GPSDATA_TYPE_ID, GPSDATA_SCHEMA_VERSION,
                           &gps, sizeof(gps));
            transport_publish(g.transport, "sensor/gps", gmsg.data, gmsg.data_size);
        }

        /* camera channel is reserved for future richer payloads; keep heartbeat-style frame. */
        if (g.frame_id % 3 == 0) {
            bool drop_cam = false;
            if (g.drop_frame_prob > 0.0) {
                uint64_t r = g.scan_rng * 6364136223846793005ULL + 1442695040888963407ULL;
                g.scan_rng = r;
                double u = (double)(r >> 11) / (double)(1ULL << 53);
                if (u < g.drop_frame_prob) drop_cam = true;
            }
            if (!drop_cam) {
                LidarFrame cam = lidar;
                cam.x += (float)g.extrinsic_x_bias_m;
                cam.y += (float)g.extrinsic_y_bias_m;
                cam.intensity = (float)(0.5 * g.camera_visibility_factor);
                cam.point_count = (uint32_t)(cam.point_count * g.camera_visibility_factor);
                Message cmsg;
                msg_init_typed(&cmsg, "sensor/camera", "sensor_model",
                               LIDARFRAME_TYPE_ID, LIDARFRAME_SCHEMA_VERSION,
                               &cam, sizeof(cam));
                transport_publish(g.transport, "sensor/camera", cmsg.data, cmsg.data_size);
            }
        }

        /* L3-P2：毫米波雷达（默认关闭；开启后按 radar_rate_hz 限频发布） */
        if (g.enable_radar) {
            const double period = 1e6 / (g.radar_rate_hz > 0.0 ? g.radar_rate_hz : 20.0);
            if (g.last_radar_us == 0 ||
                (double)(clock_now_us() - g.last_radar_us) >= period) {
                g.last_radar_us = clock_now_us();
                (void)publish_radar_targets(g.last_radar_us);
            }
        }

        g.frame_id++;
        if (!clock_lockstep_sync(&g_lockstep, 100)) {
            LOG_ERROR("sensor_model",
                      "lock-step sync failed — explicit stop, not "
                      "running unsynchronized");
            break;
        }
    }

    LOG_INFO("sensor_model", "stopped (%u frames)", g.frame_id);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface sensor_model_vtable = {
    .execute = sensor_model_execute,
};

static const char* s_inputs[] = {"vehicle/state", "environment/state", NULL};
static const char* s_outputs[] = {"sensor/lidar", "sensor/lidar_points", "sensor/gps", "sensor/camera",
                                  "sensor/radar", NULL};   /* L3-P2 冗余 */

static NodePlugin s_plugin;

static int sensor_model_init(MessageBus* bus, Transport* transport,
                             DiscoveryManager* discovery, Scheduler* scheduler,
                             const char* params_json) {
    (void)bus;

    memset(&g, 0, sizeof(g));
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;

    g.lidar_rate_hz = 20;
    g.lidar_fov_deg = 120.0;
    g.lidar_max_range_m = 60.0;
    g.obs_noise_std_m = 0.08;
    g.camera_visibility_factor = 1.0;
    snprintf(g.lighting, sizeof(g.lighting), "day");
    g.enable_radar            = 0;      /* 默认关闭：不加雷达的管线行为零变化 */
    g.radar_max_range_m       = 200.0;
    g.radar_fov_deg           = 90.0;
    g.radar_rate_hz           = 20.0;
    g.radar_range_noise_m     = 0.5;
    g.radar_azimuth_noise_deg = 1.0;
    g.radar_rng               = 0x9E3779B97F4A7C15ULL;
    g.enable_simple_occlusion = 1;
    g.lidar_mode = 0;  /* 默认关闭：保持旧 LidarFrame 行为不变 */
    /* mode=1 的 3D 扫描规格。这些默认值只在 lidar_mode=1 且参数缺省时生效，
     * mode=0 完全不读，故默认编排行为零变化。量程仍默认 60m（mode=0 的可见点
     * 估计也读它），要真点云看得远须在 pipeline 里显式给 lidar_max_range_m。 */
    g.lidar_azimuth_rays = 720;
    /* 32 层 / 22° 仰角跨度 = 0.71°/层：这是"看见 120m 外 1.5m 高的车"的最低
     * 要求（车在 120m 处的仰角张角约 0.7°，层间距再粗就会从层缝里漏掉）。 */
    g.lidar_channels     = 32;
    g.lidar_vfov_min_deg = -20.0;
    g.lidar_vfov_max_deg = 2.0;
    g.lidar_height_m     = 1.8;
    g.lidar_noise_rel    = 0.002;   /* 0.2%/m → 120m 处 +0.24m，保持远距定位可用 */
    g.scan_rng           = lidar_scan_rng_seed(42u);

    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (p) {
            cJSON* j;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_rate_hz")) && cJSON_IsNumber(j))
                g.lidar_rate_hz = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_fov_deg")) && cJSON_IsNumber(j))
                g.lidar_fov_deg = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_max_range_m")) && cJSON_IsNumber(j))
                g.lidar_max_range_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "obs_noise_std_m")) && cJSON_IsNumber(j))
                g.obs_noise_std_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "enable_simple_occlusion")) && cJSON_IsNumber(j))
                g.enable_simple_occlusion = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_mode")) && cJSON_IsNumber(j))
                g.lidar_mode = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_azimuth_rays")) && cJSON_IsNumber(j))
                g.lidar_azimuth_rays = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_channels")) && cJSON_IsNumber(j))
                g.lidar_channels = (int)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_vfov_min_deg")) && cJSON_IsNumber(j))
                g.lidar_vfov_min_deg = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_vfov_max_deg")) && cJSON_IsNumber(j))
                g.lidar_vfov_max_deg = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_height_m")) && cJSON_IsNumber(j))
                g.lidar_height_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_noise_rel")) && cJSON_IsNumber(j))
                g.lidar_noise_rel = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "lidar_scan_seed")) && cJSON_IsNumber(j))
                g.scan_rng = lidar_scan_rng_seed((uint32_t)j->valuedouble);
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "gps_nmea_file")) && cJSON_IsString(j))
                strncpy(g.gps_nmea_file, j->valuestring, sizeof(g.gps_nmea_file) - 1);
            /* L3-P2 冗余：毫米波雷达（默认关，见 g.enable_radar 注释） */
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "enable_radar")) && cJSON_IsNumber(j))
                g.enable_radar = j->valueint ? 1 : 0;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "radar_max_range_m")) && cJSON_IsNumber(j))
                g.radar_max_range_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "radar_fov_deg")) && cJSON_IsNumber(j))
                g.radar_fov_deg = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "radar_rate_hz")) && cJSON_IsNumber(j))
                g.radar_rate_hz = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "radar_range_noise_m")) && cJSON_IsNumber(j))
                g.radar_range_noise_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "radar_azimuth_noise_deg")) && cJSON_IsNumber(j))
                g.radar_azimuth_noise_deg = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "camera_phase_offset_us")) && cJSON_IsNumber(j))
                g.camera_phase_offset_us = (int64_t)j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "extrinsic_x_bias_m")) && cJSON_IsNumber(j))
                g.extrinsic_x_bias_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "extrinsic_y_bias_m")) && cJSON_IsNumber(j))
                g.extrinsic_y_bias_m = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "extrinsic_yaw_bias_rad")) && cJSON_IsNumber(j))
                g.extrinsic_yaw_bias_rad = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "drop_frame_prob")) && cJSON_IsNumber(j))
                g.drop_frame_prob = j->valuedouble;
            cJSON_Delete(p);
        }
    }
    if (clock_get_seed() != 0ULL) {
        g.scan_rng = clock_get_seed() ^ 0x9E3779B97F4A7C15ULL;
        g.radar_rng = clock_get_seed() ^ 0xBF58476D1CE4E5B9ULL;
    }

    /* 可选：接入真实 GPS 传感器格式 (NMEA 0183 日志回放) */
    if (g.gps_nmea_file[0]) {
        g.nmea_count = load_nmea_gps_log(g.gps_nmea_file, &g.nmea_frames);
        g.nmea_idx = 0;
        if (g.nmea_count > 0) {
            LOG_INFO("sensor_model", "GPS source: NMEA 0183 replay '%s' (%d fixes)",
                     g.gps_nmea_file, g.nmea_count);
        }
    }

    /* Fixed seed for reproducibility — flowsim_node drives deterministic time */
    srand(42u);

    transport_subscribe(transport, "vehicle/state", on_vehicle_state, NULL);
    transport_subscribe(transport, "environment/state", on_environment_state, NULL);

    discovery_advertise(discovery, "vehicle/state", 0x1C0E5A7Eu, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/lidar", LIDARFRAME_TYPE_ID, CAP_PUBLISHER, 20.0);
    discovery_advertise(discovery, TOPIC_SENSOR_LIDAR_POINTS, LIDARPOINTCLOUD_TYPE_ID,
                        CAP_PUBLISHER, (double)g.lidar_rate_hz);
    discovery_advertise(discovery, "sensor/gps", GPSDATA_TYPE_ID, CAP_PUBLISHER, 10.0);
    discovery_advertise(discovery, "sensor/camera", LIDARFRAME_TYPE_ID, CAP_PUBLISHER, 6.0);
    /* L3-P2 冗余：雷达只在 enable_radar 时真正发布，但**始终 advertise**，
     * 让拓扑/契约检查能看到这条链路存在（否则 topic-contract gate 会因
     * pipeline 里的 publish 声明与 s_outputs 不一致而报错）。 */
    discovery_advertise(discovery, "sensor/radar", RADARFRAME_TYPE_ID, CAP_PUBLISHER,
                        g.radar_rate_hz > 0.0 ? g.radar_rate_hz : 20.0);

    transport_advertise(transport, "sensor/lidar", LIDARFRAME_TYPE_ID);
    /* 类型注册：consumer 端 deserialize 依赖 advertise 里的 type_id（transport_publish
     * 只传裸字节），补上 lidar_points 的 0x7d34ca5c，否则 slam_node/perception 会按
     * 未注册类型解失败。 */
    transport_advertise(transport, TOPIC_SENSOR_LIDAR_POINTS, LIDARPOINTCLOUD_TYPE_ID);
    transport_advertise(transport, "sensor/gps", GPSDATA_TYPE_ID);
    transport_advertise(transport, "sensor/camera", LIDARFRAME_TYPE_ID);
    transport_advertise(transport, "sensor/radar", RADARFRAME_TYPE_ID);

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 喂给调度器 RateControl，与 execute() 内 usleep 周期一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "sensor_model");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)g.lidar_rate_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &sensor_model_vtable, &cfg) != 0) {
        LOG_WARN("sensor_model", "task_base_init failed");
        return -1;
    }

    LOG_INFO("sensor_model", "initialized (LiDAR %dHz FOV=%.0fdeg range=%.0fm noise=%.2f occ=%d mode=%d)",
             g.lidar_rate_hz, g.lidar_fov_deg, g.lidar_max_range_m,
             g.obs_noise_std_m, g.enable_simple_occlusion, g.lidar_mode);
    if (g.lidar_mode == 1) {
        LOG_INFO("sensor_model",
                 "mode=1 3D scan: %d az rays x %d channels, vfov=[%.0f,%.0f]deg, mount=%.2fm",
                 g.lidar_azimuth_rays, g.lidar_channels,
                 g.lidar_vfov_min_deg, g.lidar_vfov_max_deg, g.lidar_height_m);
    }
    if (!clock_lockstep_init(&g_lockstep)) {
        LOG_ERROR("sensor_model",
                  "lock-step register failed — refusing to run "
                  "unsynchronized");
        return -1;
    }
    return 0;
}

static int sensor_model_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * sensor_model_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("sensor_model", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("sensor_model", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void sensor_model_stop(void) {
    clock_lockstep_deinit(&g_lockstep);
    /* task_stop 置 should_stop=true 并 join 工作线程（sensor_model_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void sensor_model_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源（互斥锁等）。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    if (g.nmea_frames) {
        free(g.nmea_frames);
        g.nmea_frames = NULL;
        g.nmea_count = 0;
    }
    LOG_INFO("sensor_model", "cleanup done");
}

static int sensor_model_health(void) { return 0; }

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name = "sensor_model",
    .version = "1.0.0",
    .description = "Noisy/FOV/occlusion sensor model",
    .input_topics = s_inputs,
    .output_topics = s_outputs,
    .init = sensor_model_init,
    .start = sensor_model_start,
    .stop = sensor_model_stop,
    .cleanup = sensor_model_cleanup,
    .health = sensor_model_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
