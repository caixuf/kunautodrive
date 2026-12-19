/**
 * traversability_node.c — 可通行区域检测节点 (StereoFrame 深度图 → 地面分割 → 可通行栅格)
 *
 * 订阅 stereo_camera_node 发布的 sensor/stereo (StereoFrame)，把 80×60 深度图反投影成
 * 3D 点云（带 Z 高度，与 stereo_vision_node 的 2D 简化版不同），用"相机高度+高度阈值"
 * 做简易地面分割，构建本车前方局部占用栅格 (Occupancy Grid)，输出可通行性摘要到
 * perception/traversability：
 *
 *   [OAK-D] → stereo_camera → sensor/stereo → [本节点] → perception/traversability
 *
 * ── 为什么需要这个节点 ──
 *   perception/obstacles 只告诉下游"哪里有障碍物"，不告诉"哪里是路"。RC 小车在
 *   非结构化环境（校园/公园/草地边缘）跑 waypoint_follower 时，航点附近可能有
 *   低矮植被、路沿、台阶——这些既不在 LiDAR 检测范围（太近/太矮），也不算障碍物
 *   （DBSCAN 聚不出簇），但实际不可通行。本节点用立体视觉直接回答"前方 X 米内
 *   哪些区域地面是平的、能走"，是 L2 → L3 的桥梁。
 *
 * ── 算法（沙箱简化版，无 PCL 依赖） ──
 *   1. 3D 反投影（针孔模型）:
 *      对每个深度像素 (i, j)（i=0..dw-1, j=0..dh-1）:
 *        depth = depth_data[j*dw + i]
 *        theta = ((i+0.5)/dw - 0.5) * h_fov_rad      (水平角，左 +)
 *        phi   = -((j+0.5)/dh - 0.5) * v_fov_rad      (俯仰角，上 +；图顶 j=0 → +，图底 j=dh-1 → -)
 *        X_body = depth * cos(theta) * cos(phi)       (前向)
 *        Y_body = depth * sin(theta) * cos(phi)       (左向)
 *        Z_body = depth * sin(phi)                    (向上，+Z 朝天)
 *   2. 地面分割（高度阈值法，比 RANSAC 轻、对 RC 场景足够）:
 *      相机离地高 h_cam，世界 Z = h_cam + Z_body (相对地面，地面 = 0)。
 *      但相机一般有下倾角 tilt，需先旋转补偿：
 *        Z_body' = Z_body * cos(tilt) + X_body * sin(tilt)
 *        X_body' = X_body * cos(tilt) - Z_body * sin(tilt)
 *      ground world_z = h_cam + Z_body'
 *      |ground world_z| < ground_tol  →  地面点 (FREE)
 *      ground world_z > obstacle_height →  障碍点 (OCCUPIED)
 *   3. 占用栅格:
 *      x ∈ [0, x_range_m], y ∈ [-y_range_m, +y_range_m], cell_size_m 网格化
 *      地面点 → FREE；障碍点 → OCCUPIED（OCCUPIED 优先级高于 FREE）；无点 → UNKNOWN
 *   4. 走廊提取:
 *      在每个 y 列上扫描，若整列无 OCCUPIED 则记为可通行列，找最宽的连续可通行带
 *      → corridor_left_y / corridor_right_y / corridor_width_m
 *
 *   完整 RANSAC 地面拟合、3D 占用栅格 (Octomap)、可通行性代价图等更复杂的算法
 *   可作为后续替换点，把 segment_ground() / build_grid() 替换即可。
 *
 * 话题契约:
 *   输入: sensor/stereo (StereoFrame 二进制, type_id=0x669200d2)
 *   输出: perception/traversability (text JSON)
 *
 * 典型 pipeline_car.json 配置:
 *   {
 *     "name": "traversability",
 *     "library_path": "build/lib/libtraversability_node.so",
 *     "subscribe": ["sensor/stereo"],
 *     "publish": [{"topic": "perception/traversability", "type": "text"}],
 *     "params": "{\"enable\":1,\"camera_height_m\":0.30,\"camera_tilt_deg\":0.0,
 *                 \"cell_size_m\":0.20,\"x_range_m\":6.0,\"y_range_m\":3.0,
 *                 \"publish_hz\":10}"
 *   }
 *
 * 编译依赖: adas_msgs_gen.h (StereoFrame 反序列化)，随构建生成。
 */

#include "node_plugin.h"
#include "adas_msgs_gen.h"
#include "dbscan_cluster.h"   /* Point3D 类型 {x,y,z,intensity} */
#include "transport.h"
#include "discovery.h"
#include "logger.h"
#include "clock_service.h"
#include "perception_contract.h"  /* ⑪ 出口失败语义契约 */
#include "perception_params.h"  /* R14 频率/params 入口单源 */
#include <cjson/cJSON.h>

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TV_DEPTH_W       80     /* StereoFrame.depth_data 降采样宽度 */
#define TV_DEPTH_H       60     /* StereoFrame.depth_data 降采样高度 */
#define TV_MAX_POINTS    4000   /* 反投影点云上限（stride 降采样后通常 <1000） */
#define TV_GRID_MAX_CELLS 4096  /* 占用栅格最大 cell 数 (64*64=4096) */

/* cell 状态 */
#define TV_CELL_UNKNOWN  0
#define TV_CELL_FREE     1
#define TV_CELL_OCCUPIED 2

/* 地面平面模型: a·x + b·y + c·z + d = 0（RANSAC 拟合，替代纯高度阈值） */
typedef struct { float a, b, c, d; } Plane;

/* ── 节点状态 ─────────────────────────────────────────────── */

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 配置 */
    int    enabled;
    double min_range;          /* 最小有效距离 (m)，默认 0.5 */
    double max_range;          /* 最大有效距离 (m)，默认 6.0 (RC 场景近距够用) */
    int    stride;             /* 深度图降采样步长，默认 2 */
    double camera_height_m;    /* 相机离地高度 (m)，默认 0.30 */
    double camera_tilt_deg;    /* 相机下倾角 (度，+ = 向下看)，默认 0 */
    double ground_tol_m;       /* 地面高度容差 (m)，默认 0.08 */
    double obstacle_height_m;  /* 障碍物高度阈值 (m)，默认 0.10 (高于地面此值视为障碍) */
    double cell_size_m;        /* 栅格 cell 边长 (m)，默认 0.20 */
    double x_range_m;          /* 栅格前向范围 (m)，默认 6.0 */
    double y_range_m;          /* 栅格横向半范围 (m)，默认 3.0 (即 [-3, +3]) */
    double v_fov_deg;          /* 垂直视场角 (度)，默认 50.0 */
    double min_corridor_width_m;/* 最小可通行走廊宽度 (m)，默认 0.6 */
    int    publish_hz;         /* 发布频率，默认 10 */
    char   output_topic[64];   /* 输出 topic，默认 perception/traversability */

    /* RANSAC 地面拟合参数 */
    int    ransac_iters;        /* 迭代次数，默认 50 */
    float  ransac_inlier_m;     /* inlier 距离阈值(m)，默认 0.05 */
    /* 时域融合参数（log-odds 占用栅格） */
    double grid_decay;          /* 帧间衰减系数(0~1)，默认 0.9 */
    double grid_decay_speed_k;  /* 速度自适应衰减斜率(1/(m/s))，默认 0.02；0=关闭 */
    int    occ_log_step;        /* 障碍 log-odds 步长，默认 8 */
    int    free_log_step;       /* 地面 log-odds 步长，默认 4 */
    int    occ_log_thr;         /* 占用判定阈值，默认 6 */
    int    free_log_thr;        /* 地面判定阈值，默认 -6 */
    /* 持久栅格 log-odds（时域融合底表，由它派生 grid[]） */
    int16_t grid_log[TV_GRID_MAX_CELLS];

    /* 缓冲（init 分配，cleanup 释放） */
    Point3D* point_buf;        /* 复用 stereo_vision 的 Point3D 类型 {x,y,z,intensity} */
    int      point_buf_cap;
    uint8_t  grid[TV_GRID_MAX_CELLS];  /* 占用栅格 */

    /* 最新 StereoFrame（订阅回调写，工作线程读，mutex 保护） */
    StereoFrame last_frame;
    volatile int has_frame;
    ObstacleList last_obs;
    volatile int has_obs;
    double ego_speed_mps;      /* vehicle/state JSON 的 spd（勿用二进制 EgoState 解 JSON） */
    volatile int has_ego;
    /* ⑪ 出口契约：各输入到达时刻 / 最近成功发帧 / 停发计数 */
    uint64_t last_stereo_arrival_us;      /* sim 域到达（出口打戳） */
    uint64_t last_obs_arrival_us;
    uint64_t last_ego_arrival_us;
    uint64_t last_stereo_arrival_wall_us; /* monotonic 到达（新鲜度） */
    uint64_t last_obs_arrival_wall_us;
    uint64_t last_ego_arrival_wall_us;
    uint64_t last_publish_wall_us;        /* monotonic（health） */
    uint64_t started_wall_us;             /* monotonic init 时刻（health 宽限） */
    uint32_t ts_clamp_count;
    uint32_t ts_missing_count;        /* ts=0 缺失单账（R4） */
    uint32_t dropped_nonfinite_total; /* 阈值内非有限深度丢失累计（R3） */
    uint32_t dropped_events;          /* 有丢失的帧数（R4 首发必报） */
    uint32_t bad_frame_count;
    uint32_t stale_drop_count;
    uint64_t last_debug_wall_us;      /* R5 debug 周期发布 */
    pthread_mutex_t lock;

    /* 统计 */
    uint64_t frames_received;
    uint64_t grids_published;
    uint32_t frame_id;
    time_t   last_frame_time;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 traversability_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;
} g;

/* ── 订阅回调：收到 sensor/stereo ─────────────────────────── */
static void on_stereo(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled) return;

    StereoFrame frame;
    if (StereoFrame_deserialize(&frame,
                                (const uint8_t*)message_bus_message_data(msg),
                                msg->data_size) != 0) {
        LOG_WARN("traversability", "StereoFrame deserialize failed (size=%u)", msg->data_size);
        return;
    }
    if (frame.depth_count == 0 ||
        frame.depth_count > sizeof(frame.depth_data) / sizeof(frame.depth_data[0]) ||
        !isfinite(frame.fov_deg) || frame.fov_deg < 1.0f || frame.fov_deg > 180.0f) {
        if (++g.bad_frame_count % 50 == 1)
            LOG_WARN("traversability",
                     "bad StereoFrame depth_count=%u fov=%.1f (bad=%u) — dropping",
                     frame.depth_count, (double)frame.fov_deg, g.bad_frame_count);
        return;
    }

    pthread_mutex_lock(&g.lock);
    g.last_frame = frame;
    g.has_frame = 1;
    g.frames_received++;
    g.last_frame_time = time(NULL);
    /* ⑪ R2：started 只在 init 赋值，禁止回调重置 health 宽限 */
    g.last_stereo_arrival_us = clock_now_us();
    g.last_stereo_arrival_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.lock);
}

static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled) return;
    ObstacleList list;
    if (ObstacleList_deserialize(&list,
                                 (const uint8_t*)message_bus_message_data(msg),
                                 msg->data_size) != 0) {
        return;
    }
    if (list.count > sizeof(list.obstacles) / sizeof(list.obstacles[0])) {
        if (++g.bad_frame_count % 50 == 1)
            LOG_WARN("traversability", "ObstacleList count=%u over capacity (bad=%u)",
                     list.count, g.bad_frame_count);
        return;
    }
    pthread_mutex_lock(&g.lock);
    g.last_obs = list;
    g.has_obs = 1;
    g.last_obs_arrival_us = clock_now_us();
    g.last_obs_arrival_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.lock);
}

/* vehicle/state 是 JSON 文本（flowsim 发布），必须按 JSON 解析 spd。
 * 旧实现用二进制 EgoState_deserialize 解 JSON 字节，has_ego 靠垃圾字节
 * 置位、speed 是乱码——格式错配「意外能跑」，⑪ 第一刀修复。
 * 返回 0 且 *speed_out 有限才算有效 ego 输入。 */
static int tv_parse_vehicle_state_json(const char* text, double* speed_out) {
    if (!text || !speed_out) return -1;
    cJSON* root = cJSON_Parse(text);
    if (!root) return -1;
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "spd");
    int ok = (j && cJSON_IsNumber(j) && isfinite(j->valuedouble));
    if (ok) *speed_out = j->valuedouble;
    cJSON_Delete(root);
    return ok ? 0 : -1;
}

static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled) return;
    double speed = 0.0;
    if (tv_parse_vehicle_state_json(
            (const char*)message_bus_message_data(msg), &speed) != 0) {
        return;  /* 无有效 spd：不置 has_ego，不刷新新鲜度 */
    }
    pthread_mutex_lock(&g.lock);
    g.ego_speed_mps = speed;
    g.has_ego = 1;
    g.last_ego_arrival_us = clock_now_us();
    g.last_ego_arrival_wall_us = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&g.lock);
}

/* ── 3D 反投影：StereoFrame → Point3D[] (带 Z 高度) ─────────
 * 与 stereo_vision_node.depth_to_points 不同：本函数保留 Z 高度信息，
 * 用于后续地面分割。
 */
static int depth_to_points_3d(const StereoFrame* frame, Point3D* points, int max_n,
                              uint32_t* sampled_out, uint32_t* nonfinite_out) {
    if (sampled_out) *sampled_out = 0;
    if (nonfinite_out) *nonfinite_out = 0;
    if (!frame || !points || max_n <= 0) return 0;
    if (frame->depth_count == 0) return 0;

    int dw = TV_DEPTH_W;
    int dh = frame->depth_count / dw;
    if (dh <= 0) dh = TV_DEPTH_H;
    if (frame->depth_count < (uint32_t)(dw * dh)) dh = frame->depth_count / dw;

    double h_fov_rad = (frame->fov_deg > 0.1 ? (double)frame->fov_deg : 65.0) * M_PI / 180.0;
    double v_fov_rad = (g.v_fov_deg > 0.1 ? g.v_fov_deg : 50.0) * M_PI / 180.0;

    /* 相机下倾角 (弧度) */
    double tilt_rad = g.camera_tilt_deg * M_PI / 180.0;
    double cos_t = cos(tilt_rad);
    double sin_t = sin(tilt_rad);

    int n = 0;
    int stride = g.stride > 0 ? g.stride : 1;
    if (stride < 1) stride = 1;

    for (int j = 0; j < dh && n < max_n; j += stride) {
        for (int i = 0; i < dw && n < max_n; i += stride) {
            int idx = j * dw + i;
            if (idx >= (int)frame->depth_count) break;

            float depth = frame->depth_data[idx];
            if (sampled_out) (*sampled_out)++;
            if (!isfinite(depth)) {
                if (nonfinite_out) (*nonfinite_out)++;
                continue;
            }
            if (depth < (float)g.min_range) continue;
            if (depth > (float)g.max_range) continue;

            /* 像素 → 光线方向 (相机坐标系) */
            double theta = ((double)(i + 0.5) / (double)dw - 0.5) * h_fov_rad;  /* 水平角，左 + */
            double phi   = -((double)(j + 0.5) / (double)dh - 0.5) * v_fov_rad;  /* 俯仰角，上 +；j=0 上，j=dh-1 下 */

            double cp = cos(phi);
            double Xc = (double)depth * cos(theta) * cp;  /* 前 */
            double Yc = (double)depth * sin(theta) * cp;  /* 左 */
            double Zc = (double)depth * sin(phi);         /* 上 (+Z 朝天) */

            /* 相机下倾角补偿：把相机坐标系旋转回水平车体坐标系
             * (相机下倾 tilt 时，相机 +X 方向实际指向车体前下方，
             *  绕 Y 轴反向旋转 tilt 即可还原) */
            double Xb =  Xc * cos_t - Zc * sin_t;
            double Zb =  Xc * sin_t + Zc * cos_t;
            /* Yb = Yc (绕 Y 轴旋转不影响 Y) */

            points[n].x = (float)Xb;
            points[n].y = (float)Yc;
            points[n].z = (float)Zb;
            points[n].intensity = 1.0f;
            n++;
        }
    }
    return n;
}

/* ── 占用栅格构建 ───────────────────────────────────────────
 * 把 3D 点云投影到 (X, Y) 平面栅格。
 *   地面点 (|world_z| < ground_tol) → 标 FREE
 *   障碍点 (world_z > obstacle_height) → 标 OCCUPIED（覆盖 FREE）
 * 其中 world_z = camera_height_m + Z_body (相机离地高 + 车体 Z)
 */
/* ── RANSAC 地面平面拟合 ─────────────────────────────────────
 * 从点云随机采样 3 点拟合平面 (a·x+b·y+c·z+d=0)，统计 inlier（有符号
 * 距离 < inlier_tol 的点数），保留最佳模型。取代纯高度阈值法，能处理
 * 坡度/路面起伏。点数 <3 或拟合失败返回 -1，调用方回退高度阈值法。
 */
static int fit_ground_ransac(const Point3D* pts, int n, Plane* out,
                             int iters, float inlier_tol) {
    if (!pts || n < 3 || !out) return -1;
    int best_inliers = 0;
    Plane best; memset(&best, 0, sizeof best); best.c = 1.0f;  /* 退化默认近水平 */

    for (int it = 0; it < iters; it++) {
        int i0 = rand() % n, i1 = rand() % n, i2 = rand() % n;
        if (i0 == i1 || i1 == i2 || i0 == i2) continue;
        const Point3D* p0 = &pts[i0];
        const Point3D* p1 = &pts[i1];
        const Point3D* p2 = &pts[i2];
        float ax = p1->x - p0->x, ay = p1->y - p0->y, az = p1->z - p0->z;
        float bx = p2->x - p0->x, by = p2->y - p0->y, bz = p2->z - p0->z;
        float a = ay*bz - az*by;
        float b = az*bx - ax*bz;
        float c = ax*by - ay*bx;
        float norm = sqrtf(a*a + b*b + c*c);
        if (norm < 1e-6f) continue;
        a /= norm; b /= norm; c /= norm;
        float d = -(a*p0->x + b*p0->y + c*p0->z);
        int cnt = 0;
        for (int k = 0; k < n; k++) {
            float dist = fabsf(a*pts[k].x + b*pts[k].y + c*pts[k].z + d);
            if (dist < inlier_tol) cnt++;
        }
        if (cnt > best_inliers) {
            best_inliers = cnt;
            best.a = a; best.b = b; best.c = c; best.d = d;
        }
    }
    if (best_inliers < 3) return -1;  /* 拟合失败，退化 */
    *out = best;
    return 0;
}

static void build_grid(const Point3D* pts, int n,
                       int grid_w, int grid_h,
                       double cell_size, double x_range, double y_range,
                       const Plane* plane,
                       int* free_cnt, int* occ_cnt, int* unknown_cnt) {
    int total = grid_w * grid_h;
    if (total > TV_GRID_MAX_CELLS) total = TV_GRID_MAX_CELLS;

    /* 时域融合：帧间衰减持久 log-odds 栅格。
     * 运动鲁棒性用「速度自适应遗忘率」而非栅格重采样（旋转补偿在粗栅格上会糊）：
     *   decay = base * exp(-k * v)，v = ego 速度；k=0 退化为恒定 base。
     * 车越快旧观测衰减越快，减少前向拖影；clamp 到 [0.3, 0.995] 防过度/不衰减。
     * 注意：只作用于 stereo log-odds 路径（obstacle-only 路径每帧重建、不走这里）。 */
    double base_decay = (g.grid_decay > 0.0 && g.grid_decay < 1.0) ? g.grid_decay : 0.9;
    double speed = 0.0;
    if (g.has_ego) {
        double v = fabs(g.ego_speed_mps);
        if (v >= 0.0 && v < 60.0) speed = v;   /* NaN/异常兜底 */
    }
    double decay = base_decay * exp(-g.grid_decay_speed_k * speed);
    if (!(decay > 0.0)) decay = base_decay;    /* exp 异常兜底 */
    if (decay < 0.3) decay = 0.3;
    else if (decay > 0.995) decay = 0.995;
    for (int i = 0; i < total; i++) {
        int v = (int)(g.grid_log[i] * decay);
        if (v > 100) v = 100; else if (v < -100) v = -100;
        g.grid_log[i] = (int16_t)v;
    }

    int fcnt = 0, ocnt = 0;
    double plane_norm = 0.0;
    if (plane) {
        plane_norm = sqrt(plane->a*plane->a + plane->b*plane->b + plane->c*plane->c);
        if (plane_norm < 1e-6) plane = NULL;  /* 退化，回退高度法 */
    }

    for (int k = 0; k < n; k++) {
        double Xb = pts[k].x;
        double Yb = pts[k].y;
        double Zb = pts[k].z;

        /* 范围裁剪 */
        if (Xb < 0.0 || Xb > x_range) continue;
        if (Yb < -y_range || Yb > y_range) continue;

        int gx = (int)(Xb / cell_size);
        int gy = (int)((Yb + y_range) / cell_size);
        if (gx < 0 || gx >= grid_w) continue;
        if (gy < 0 || gy >= grid_h) continue;
        int idx = gx * grid_h + gy;
        if (idx < 0 || idx >= total) continue;

        /* 地面/障碍判定：优先 RANSAC 平面有符号距离，否则高度阈值法 */
        double dist;
        if (plane) {
            dist = (plane->a*Xb + plane->b*Yb + plane->c*Zb + plane->d) / plane_norm;
        } else {
            dist = g.camera_height_m + Zb;  /* 原高度法 world_z */
        }

        if (dist > g.obstacle_height_m) {
            int v = g.grid_log[idx] + g.occ_log_step;   /* 障碍：log 上升 */
            if (v > 100) v = 100;
            g.grid_log[idx] = (int16_t)v;
        } else if (fabs(dist) < g.ground_tol_m) {
            int v = g.grid_log[idx] - g.free_log_step;  /* 地面：log 下探 */
            if (v < -100) v = -100;
            g.grid_log[idx] = (int16_t)v;
        }
        /* 中间带：不改 log，保持上一帧状态 */
    }

    /* 由 log-odds 派生当前 grid[] 状态 */
    for (int i = 0; i < total; i++) {
        int v = g.grid_log[i];
        if (v > g.occ_log_thr)        { g.grid[i] = TV_CELL_OCCUPIED; ocnt++; }
        else if (v < g.free_log_thr)  { g.grid[i] = TV_CELL_FREE;      fcnt++; }
        else                          { g.grid[i] = TV_CELL_UNKNOWN; }
    }
    *free_cnt = fcnt;
    *occ_cnt = ocnt;
    *unknown_cnt = total - fcnt - ocnt;
}

/* ⑪ obstacle-only 栅格：障碍物只证明 OCCUPIED，未观测区域是 UNKNOWN，
 * 绝不标 FREE（旧实现整栅格先全标 FREE，感知空帧 ⇒ 前方全通）。
 * 返回占用的障碍物数；NaN/Inf 障碍物跳过并计入 *bad_out。 */
static int tv_build_obstacle_grid(const ObstacleList* obs_list,
                                  int grid_w, int grid_h,
                                  int* free_cnt, int* occ_cnt,
                                  int* unknown_cnt, int* bad_out) {
    int total = grid_w * grid_h;
    if (total > TV_GRID_MAX_CELLS) total = TV_GRID_MAX_CELLS;
    for (int i = 0; i < total; i++) g.grid[i] = TV_CELL_UNKNOWN;
    int n = 0, bad = 0;
    uint32_t count = obs_list->count;
    if (count > 128) count = 128;
    for (uint32_t oi = 0; oi < count; oi++) {
        const Obstacle* o = &obs_list->obstacles[oi];
        if (!isfinite(o->x) || !isfinite(o->y)) { bad++; continue; }
        double hl = (o->length > 0.2 ? (double)o->length : 1.0) * 0.5;
        double hw = (o->width  > 0.2 ? (double)o->width  : 1.0) * 0.5;
        int gx0 = (int)floor(((double)o->x - hl) / g.cell_size_m);
        int gx1 = (int)floor(((double)o->x + hl) / g.cell_size_m);
        int gy0 = (int)floor(((double)o->y - hw + g.y_range_m) / g.cell_size_m);
        int gy1 = (int)floor(((double)o->y + hw + g.y_range_m) / g.cell_size_m);
        if (gx1 < 0 || gx0 >= grid_w || gy1 < 0 || gy0 >= grid_h) continue;
        if (gx0 < 0) gx0 = 0;
        if (gx1 >= grid_w) gx1 = grid_w - 1;
        if (gy0 < 0) gy0 = 0;
        if (gy1 >= grid_h) gy1 = grid_h - 1;
        for (int gx = gx0; gx <= gx1; gx++)
            for (int gy = gy0; gy <= gy1; gy++) {
                int idx = gx * grid_h + gy;
                if (idx >= 0 && idx < TV_GRID_MAX_CELLS)
                    g.grid[idx] = TV_CELL_OCCUPIED;
            }
        n++;
    }
    int occ = 0;
    for (int i = 0; i < total; i++)
        if (g.grid[i] == TV_CELL_OCCUPIED) occ++;
    *free_cnt = 0;                 /* obstacle-only 证明不了任何 FREE */
    *occ_cnt = occ;
    *unknown_cnt = total - occ;
    if (bad_out) *bad_out = bad;
    return n;
}

/* ── 走廊提取：从车前方出发的 FREE 连通域 ───────────────────
 * 取代原"整列无障碍"的过度保守判定。从车正前方近距 cell 出发做 4 邻接
 * BFS，收集连通到车前的 FREE 区域，输出其 y 边界与宽度，支持绕行语义。
 * 起点非 FREE 时回退到最近的 FREE cell。
 */
static void find_corridor(int grid_w, int grid_h,
                          double cell_size, double y_range,
                          double* left_y, double* right_y, double* width,
                          int* blocked) {
    int start_gx = (grid_w > 1) ? 1 : 0;   /* 车正前方近距行 */
    int start_gy = grid_h / 2;             /* 中心列 */

    /* 起点非 FREE → 回退到最近 FREE cell */
    if (g.grid[start_gx * grid_h + start_gy] != TV_CELL_FREE) {
        int best_d = 1e9, bf = -1, bg = -1;
        for (int gx = 0; gx < grid_w; gx++)
            for (int gy = 0; gy < grid_h; gy++)
                if (g.grid[gx * grid_h + gy] == TV_CELL_FREE) {
                    int dx = gx - start_gx, dy = gy - start_gy;
                    int d = dx*dx + dy*dy;
                    if (d < best_d) { best_d = d; bf = gx; bg = gy; }
                }
        if (bf < 0) {  /* 无任何 FREE */
            *left_y = *right_y = *width = 0.0; *blocked = 1; return;
        }
        start_gx = bf; start_gy = bg;
    }

    /* 4 邻接 BFS 连通分量 */
    uint8_t visited[TV_GRID_MAX_CELLS];
    memset(visited, 0, (size_t)(grid_w * grid_h));
    int queue[TV_GRID_MAX_CELLS];
    int qh = 0, qt = 0;
    int start_idx = start_gx * grid_h + start_gy;
    queue[qt++] = start_idx; visited[start_idx] = 1;
    int min_gy = start_gy, max_gy = start_gy;

    while (qh < qt) {
        int idx = queue[qh++];
        int gx = idx / grid_h, gy = idx % grid_h;
        if (gy < min_gy) min_gy = gy;
        if (gy > max_gy) max_gy = gy;
        /* 上 */
        if (gx + 1 < grid_w) {
            int ni = (gx + 1) * grid_h + gy;
            if (!visited[ni] && g.grid[ni] == TV_CELL_FREE) { visited[ni] = 1; queue[qt++] = ni; }
        }
        /* 下 */
        if (gx - 1 >= 0) {
            int ni = (gx - 1) * grid_h + gy;
            if (!visited[ni] && g.grid[ni] == TV_CELL_FREE) { visited[ni] = 1; queue[qt++] = ni; }
        }
        /* 左 */
        if (gy + 1 < grid_h) {
            int ni = gx * grid_h + (gy + 1);
            if (!visited[ni] && g.grid[ni] == TV_CELL_FREE) { visited[ni] = 1; queue[qt++] = ni; }
        }
        /* 右 */
        if (gy - 1 >= 0) {
            int ni = gx * grid_h + (gy - 1);
            if (!visited[ni] && g.grid[ni] == TV_CELL_FREE) { visited[ni] = 1; queue[qt++] = ni; }
        }
    }

    int comp_len = max_gy - min_gy + 1;
    double best_w = (double)comp_len * cell_size;
    if (comp_len <= 0 || best_w < g.min_corridor_width_m) {
        *left_y = *right_y = *width = 0.0; *blocked = 1; return;
    }

    /* cell 中心对应的车体 Y 坐标 */
    *left_y  = ((double)min_gy + 0.5) * cell_size - y_range;
    *right_y = ((double)max_gy + 0.5) * cell_size - y_range;
    *width   = best_w;
    *blocked = 0;
}

/* ── 最近障碍距离 ─────────────────────────────────────────── */
static double nearest_obstacle_x(int grid_w, int grid_h, double cell_size) {
    double nearest = 1e9;
    for (int gx = 0; gx < grid_w; gx++) {
        for (int gy = 0; gy < grid_h; gy++) {
            int idx = gx * grid_h + gy;
            if (idx >= 0 && idx < TV_GRID_MAX_CELLS &&
                g.grid[idx] == TV_CELL_OCCUPIED) {
                double cx = ((double)gx + 0.5) * cell_size;
                if (cx < nearest) nearest = cx;
            }
        }
    }
    return (nearest > g.max_range) ? -1.0 : nearest;
}

/* ── 托管模式主循环：收到帧 → 反投影 → 分割 → 栅格 → 发布 ──────────
 *
 * task_thread_fn 调用本函数一次（完整主循环），循环中检查 task->should_stop
 * 退出；task_stop() 置 should_stop=true 并 join 本线程。这与原先自管 pthread
 * 的 traversability_thread 行为等价，只是 should_stop 改由 TaskBase 提供。 */
/* ── 极简 base64：把占用栅格 uint8[] 压成 ASCII 透传给前端 ──
 * 4096 cells → ~5.5 KB，远低于总线 64KB；前端解码画 mini BEV。
 * g.grid 索引 = gx*grid_h + gy（gx 前向 0→x_range，gy 横向 0→2*y_range）。 */
static const char TV_B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void tv_b64_encode(const uint8_t* in, int len, char* out) {
    int i = 0, o = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = TV_B64[(v >> 18) & 0x3F];
        out[o++] = TV_B64[(v >> 12) & 0x3F];
        out[o++] = TV_B64[(v >> 6) & 0x3F];
        out[o++] = TV_B64[v & 0x3F];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = TV_B64[(v >> 18) & 0x3F];
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
            out[o++] = TV_B64[(v >> 12) & 0x3F];
            out[o++] = TV_B64[(v >> 6) & 0x3F];
            out[o++] = '=';
        } else {
            out[o++] = TV_B64[(v >> 12) & 0x3F];
            out[o++] = '=';
            out[o++] = '=';
        }
    }
    out[o] = '\0';
}

/* ⑪ R5 debug 周期独立发布：主循环驱动、与成功发帧解耦，停发期
 * 计数照样可见；publishing=主模态发帧在 health 窗内，
 * degraded_publishing 恒 0（无降级模态出口，R6）。 */
static void publish_debug_if_due(Transport* transport) {
    if (!transport) return;
    uint64_t now_wall_us = clock_now_monotonic_wall_us();
    if (!perception_debug_due(g.last_debug_wall_us, now_wall_us)) return;
    g.last_debug_wall_us = now_wall_us;
    char dbg[384];
    int dn = perception_format_debug_json(
        dbg, sizeof(dbg), "traversability", g.frame_id, now_wall_us,
        perception_input_fresh(g.last_publish_wall_us, now_wall_us,
                               PERCEPTION_HEALTH_MAX_AGE_US),
        0,
        g.dropped_nonfinite_total, g.dropped_events, g.ts_clamp_count,
        g.ts_missing_count, g.bad_frame_count, g.stale_drop_count,
        0, 0, 0 /* 无辅助缓存输入，aux 三账恒 0（R9） */);
    if (dn > 0)
        transport_publish(transport, "perception/debug",
                          (const uint8_t*)dbg, (uint32_t)dn + 1u);
}

static int traversability_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "traversable");

    long period_us = perception_period_us((double)g.publish_hz, 10.0);

    /* 栅格维度（不变，循环外算） */
    int grid_w = (int)(g.x_range_m / g.cell_size_m);
    int grid_h = (int)((2.0 * g.y_range_m) / g.cell_size_m);
    if (grid_w < 1) grid_w = 1;
    if (grid_h < 1) grid_h = 1;
    if (grid_w * grid_h > TV_GRID_MAX_CELLS) {
        /* 网格太大，按比例缩到上限 */
        double scale = sqrt((double)TV_GRID_MAX_CELLS / (double)(grid_w * grid_h));
        grid_w = (int)(grid_w * scale);
        grid_h = (int)(grid_h * scale);
        if (grid_w < 1) grid_w = 1;
        if (grid_h < 1) grid_h = 1;
    }

    while (!task->should_stop) {
        usleep((useconds_t)period_us);
        if (task->should_stop) break;
        publish_debug_if_due(g.transport);  /* R5 停发期计数可见 */

        StereoFrame frame;
        ObstacleList obs_list;
        int use_stereo = 0;
        int use_obs = 0;
        uint64_t stereo_arrival_us = 0, obs_arrival_us = 0;
        uint64_t stereo_wall_us = 0, obs_wall_us = 0, ego_wall_us = 0;
        pthread_mutex_lock(&g.lock);
        if (g.has_frame) {
            frame = g.last_frame;
            stereo_arrival_us = g.last_stereo_arrival_us;
            stereo_wall_us = g.last_stereo_arrival_wall_us;
            g.has_frame = 0;  /* 消费掉，避免重复处理 */
            use_stereo = 1;
        } else if (g.has_obs && g.has_ego) {
            obs_list = g.last_obs;
            obs_arrival_us = g.last_obs_arrival_us;
            obs_wall_us = g.last_obs_arrival_wall_us;
            ego_wall_us = g.last_ego_arrival_wall_us;
            g.has_obs = 0;
            use_obs = 1;
        } else {
            pthread_mutex_unlock(&g.lock);
            continue;
        }
        pthread_mutex_unlock(&g.lock);

        /* ⑪ 新鲜度门 + 出口时间戳透传输入采样时刻 + source 标记。 */
        const uint64_t now_wall_us = clock_now_monotonic_wall_us();
        const char* source = use_stereo ? "stereo" : "obstacles";
        int corridor_verified = use_stereo ? 1 : 0;
        /* ⑪ R2 打标消费链：统计假数据/雷达降级输入，显式输出降级标记；
         * obstacle 路径走廊本就不 verified，打标输入再叠加 input_degraded。
         * R6 整帧盖章消费 + R7 一致性反查：不只信 degraded 位，
         * source/dropped 与位不一致（假源 source 无 FAKE 位、
         * dropped>0 无 PARTIAL 位、source 超枚举域等）本身即
         * 降级，判定单源 perception_input_degraded；source=0
         * legacy 未盖章且其余皆净只显形不单独判降级（fusion
         * 等未接入生产者不误伤存量管线，但不得当可信背书）。 */
        int input_tagged_count = 0;
        if (use_obs) {
            for (uint32_t i = 0; i < obs_list.count; i++)
                if (perception_id_is_tagged_fake(obs_list.obstacles[i].id) ||
                    perception_id_is_radar(obs_list.obstacles[i].id))
                    input_tagged_count++;
        }
        int input_degraded = use_obs && perception_input_degraded(
            obs_list.source, obs_list.degraded,
            obs_list.dropped_nonfinite, (uint32_t)input_tagged_count);
        int ts_kind = PERCEPTION_TS_OK;
        uint64_t input_ts_us = use_stereo
            ? perception_resolve_input_timestamp_ex(frame.timestamp_us, stereo_arrival_us,
                                                 PERCEPTION_INPUT_MAX_AGE_US, &ts_kind)
            : perception_resolve_input_timestamp_ex(obs_list.timestamp_us, obs_arrival_us,
                                                 PERCEPTION_INPUT_MAX_AGE_US, &ts_kind);
        if (input_ts_us == 0) {
            /* 采样陈旧（旧帧重放）：整帧拒绝，不洗成新鲜栅格（R3） */
            if (++g.stale_drop_count % 50 == 1)
                LOG_WARN("traversability",
                         "%s sample stale (drops=%u) — dropping, not restamping",
                         source, g.stale_drop_count);
            continue;
        }
        if (ts_kind != PERCEPTION_TS_OK) {
            g.ts_clamp_count++;
            if (ts_kind == PERCEPTION_TS_MISSING &&
                perception_warn_due(++g.ts_missing_count))
                LOG_WARN("traversability",
                         "%s timestamp missing (ts=0, count=%u) — staleness "
                         "gate blind, falling back to arrival",
                         source, g.ts_missing_count);
        }
        int input_fresh = use_stereo
            ? perception_input_fresh(stereo_wall_us, now_wall_us,
                                     PERCEPTION_INPUT_MAX_AGE_US)
            : (perception_input_fresh(obs_wall_us, now_wall_us,
                                      PERCEPTION_INPUT_MAX_AGE_US) &&
               perception_input_fresh(ego_wall_us, now_wall_us,
                                      PERCEPTION_INPUT_MAX_AGE_US));
        if (perception_decide_exit(input_fresh, 1, 1) != PERCEPTION_PUBLISH) {
            if (++g.stale_drop_count % 50 == 1)
                LOG_WARN("traversability", "%s input stale (drops=%u) — not publishing",
                         source, g.stale_drop_count);
            continue;
        }

        int n = 0;
        int bad_obs_count = 0;
        int free_cnt = 0, occ_cnt = 0, unknown_cnt = 0;
        if (use_stereo) {
            /* 1. 3D 反投影 */
            uint32_t sampled = 0, nonfinite = 0;
            n = depth_to_points_3d(&frame, g.point_buf, g.point_buf_cap,
                                   &sampled, &nonfinite);
            if (!perception_depth_frame_valid(frame.depth_count, (uint32_t)n,
                                              sampled, nonfinite)) {
                if (++g.bad_frame_count % 50 == 1)
                    LOG_WARN("traversability",
                             "bad depth frame sampled=%u nonfinite=%u valid=%d (bad=%u)",
                             sampled, nonfinite, n, g.bad_frame_count);
                continue;
            }
            if (nonfinite > 0) {
                g.dropped_nonfinite_total += nonfinite;
                if (perception_warn_due(++g.dropped_events))
                    LOG_WARN("traversability",
                             "dropped %u nonfinite depth sample(s) this frame"
                             " (total=%u) — publishing degraded grid",
                             nonfinite, g.dropped_nonfinite_total);
            }
            if (n < 4) {  /* 点太少证明不了 FREE：停发+计数，不发假栅格 */
                if (++g.bad_frame_count % 50 == 1)
                    LOG_WARN("traversability", "stereo points=%d too few (bad=%u) — not publishing",
                             n, g.bad_frame_count);
                continue;
            }

            /* 1b. RANSAC 地面拟合（失败回退高度阈值法 plane=NULL） */
            Plane plane;
            int have_plane = (fit_ground_ransac(g.point_buf, n, &plane,
                                                g.ransac_iters,
                                                (float)g.ransac_inlier_m) == 0);

            /* 2. 构建占用栅格（时域融合 + 平面距离） */
            build_grid(g.point_buf, n, grid_w, grid_h,
                       g.cell_size_m, g.x_range_m, g.y_range_m,
                       have_plane ? &plane : NULL,
                       &free_cnt, &occ_cnt, &unknown_cnt);
        } else if (use_obs) {
            n = tv_build_obstacle_grid(&obs_list, grid_w, grid_h,
                                       &free_cnt, &occ_cnt, &unknown_cnt,
                                       &bad_obs_count);
            if (bad_obs_count > 0) {
                /* NaN 障碍被跳过必须进输出面（R3）：降级原因可见，
                 * 不与确证空场景同形。 */
                g.bad_frame_count += (uint32_t)bad_obs_count;
                input_degraded = 1;
            }
        }

        /* 3. 走廊提取。obstacle-only 路径栅格全是 UNKNOWN/OCCUPIED，
         * 走廊按「非占用」计算仅作未验证参考（corridor_verified=false，
         * 消费方不得把它当确证可通行）；stereo 路径走廊经地面观测验证。 */
        double cor_left_y = 0, cor_right_y = 0, cor_width = 0;
        int blocked = 1;
        if (use_obs) {
            int total = grid_w * grid_h;
            if (total > TV_GRID_MAX_CELLS) total = TV_GRID_MAX_CELLS;
            for (int i = 0; i < total; i++)
                if (g.grid[i] == TV_CELL_UNKNOWN) g.grid[i] = TV_CELL_FREE;
            find_corridor(grid_w, grid_h, g.cell_size_m, g.y_range_m,
                          &cor_left_y, &cor_right_y, &cor_width, &blocked);
            for (int i = 0; i < total; i++)
                if (g.grid[i] == TV_CELL_FREE) g.grid[i] = TV_CELL_UNKNOWN;
        } else {
            find_corridor(grid_w, grid_h, g.cell_size_m, g.y_range_m,
                          &cor_left_y, &cor_right_y, &cor_width, &blocked);
        }

        /* 4. 最近障碍距离 */
        double nearest_obs = nearest_obstacle_x(grid_w, grid_h, g.cell_size_m);

        /* 5. 发布 JSON 摘要到 perception/traversability */
        cJSON* t_root = cJSON_CreateObject();
        cJSON_AddNumberToObject(t_root, "frame_id", g.frame_id);
        cJSON_AddNumberToObject(t_root, "timestamp_us", (double)input_ts_us);
        cJSON_AddStringToObject(t_root, "source", source);
        cJSON_AddBoolToObject(t_root, "corridor_verified", corridor_verified);
        cJSON_AddBoolToObject(t_root, "input_degraded", input_degraded);
        cJSON_AddNumberToObject(t_root, "input_tagged_count", input_tagged_count);
        /* R6 整帧盖章显形（stereo 路径无 ObstacleList 输入记 0） */
        cJSON_AddNumberToObject(t_root, "input_source",
                                use_obs ? obs_list.source : 0);
        cJSON_AddNumberToObject(t_root, "input_degraded_bits",
                                use_obs ? obs_list.degraded : 0);
        cJSON_AddNumberToObject(t_root, "input_dropped_nonfinite",
                                use_obs ? (double)obs_list.dropped_nonfinite
                                        : 0);
        cJSON_AddNumberToObject(t_root, "bad_obs_count", bad_obs_count);
        cJSON_AddNumberToObject(t_root, "dropped_nonfinite_total",
                                (double)g.dropped_nonfinite_total);
        cJSON_AddNumberToObject(t_root, "dropped_events",
                                (double)g.dropped_events);
        cJSON_AddNumberToObject(t_root, "ts_clamp_count",
                                (double)g.ts_clamp_count);
        cJSON_AddNumberToObject(t_root, "ts_missing_count",
                                (double)g.ts_missing_count);
        /* R5 补全集：与 perception/debug 同字段，自身 JSON 不缺账 */
        cJSON_AddNumberToObject(t_root, "bad_frame_count",
                                (double)g.bad_frame_count);
        cJSON_AddNumberToObject(t_root, "stale_drop_count",
                                (double)g.stale_drop_count);
        cJSON_AddNumberToObject(t_root, "grid_w", grid_w);
        cJSON_AddNumberToObject(t_root, "grid_h", grid_h);
        cJSON_AddNumberToObject(t_root, "cell_size_m", g.cell_size_m);
        cJSON_AddNumberToObject(t_root, "x_range_m", g.x_range_m);
        cJSON_AddNumberToObject(t_root, "y_range_m", g.y_range_m);
        cJSON_AddNumberToObject(t_root, "free_cells", free_cnt);
        cJSON_AddNumberToObject(t_root, "occupied_cells", occ_cnt);
        cJSON_AddNumberToObject(t_root, "unknown_cells", unknown_cnt);
        cJSON_AddNumberToObject(t_root, "nearest_obstacle_x", nearest_obs);
        cJSON_AddNumberToObject(t_root, "corridor_left_y", cor_left_y);
        cJSON_AddNumberToObject(t_root, "corridor_right_y", cor_right_y);
        cJSON_AddNumberToObject(t_root, "corridor_width_m", cor_width);
        cJSON_AddBoolToObject(t_root, "blocked", blocked ? 1 : 0);
        /* 真占用栅格透传：index = gx*grid_h + gy；原点 x=0, y=-y_range（车身系）。 */
        cJSON_AddNumberToObject(t_root, "origin_x", 0.0);
        cJSON_AddNumberToObject(t_root, "origin_y", -g.y_range_m);
        cJSON_AddStringToObject(t_root, "frame", "body");
        {
            int n_cells = grid_w * grid_h;
            if (n_cells > TV_GRID_MAX_CELLS) n_cells = TV_GRID_MAX_CELLS;
            size_t b64_cap = ((size_t)n_cells + 2) / 3 * 4 + 1;
            char* b64 = (char*)malloc(b64_cap);
            if (b64) {
                tv_b64_encode(g.grid, n_cells, b64);
                cJSON_AddStringToObject(t_root, "cells_b64", b64);
                free(b64);
            }
        }
        char* text = cJSON_PrintUnformatted(t_root);
        transport_publish(g.transport, g.output_topic,
                          (const uint8_t*)text, (uint32_t)strlen(text) + 1);
        g.last_publish_wall_us = clock_now_monotonic_wall_us();
        free(text);
        cJSON_Delete(t_root);
        g.grids_published++;
        g.frame_id++;

        /* 周期性日志 */
        if (g.grids_published % 30 == 1) {
            LOG_INFO("traversability", "frame #%u: pts=%d grid=%dx%d "
                     "free=%d occ=%d nearest=%.2fm corridor=%.2fm blocked=%d",
                     g.frame_id, n, grid_w, grid_h,
                     free_cnt, occ_cnt, nearest_obs, cor_width, blocked);
        }
    }
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface traversability_vtable = {
    .execute = traversability_execute,
};

/* ── NodePlugin 实现 ─────────────────────────────────────── */

static const char* s_inputs[]  = { "sensor/stereo", "perception/obstacles", "vehicle/state", NULL };
static const char* s_outputs[] = { "perception/traversability", NULL };

static NodePlugin s_plugin;

static int traversability_init(MessageBus* bus, Transport* transport,
                                DiscoveryManager* discovery, Scheduler* scheduler,
                                const char* params_json) {
    (void)bus;
    memset(&g, 0, sizeof(g));
    g.started_wall_us = clock_now_monotonic_wall_us();  /* health 宽限起点（init） */
    srand((unsigned)time(NULL));   /* RANSAC 随机采样种子 */
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;

    pthread_mutex_init(&g.lock, NULL);

    /* 默认参数 */
    g.enabled              = 1;
    g.min_range            = 0.5;
    g.max_range            = 6.0;
    g.stride               = 2;
    g.camera_height_m      = 0.30;
    g.camera_tilt_deg      = 0.0;
    g.ground_tol_m         = 0.08;
    g.obstacle_height_m    = 0.10;
    g.cell_size_m          = 0.20;
    g.x_range_m            = 6.0;
    g.y_range_m            = 3.0;
    g.v_fov_deg            = 50.0;
    g.min_corridor_width_m = 0.6;
    g.publish_hz           = 10;
    g.ransac_iters         = 50;
    g.ransac_inlier_m      = 0.05;
    g.grid_decay           = 0.9;
    g.grid_decay_speed_k   = 0.02;
    g.occ_log_step         = 8;
    g.free_log_step        = 4;
    g.occ_log_thr          = 6;
    g.free_log_thr         = -6;
    snprintf(g.output_topic, sizeof(g.output_topic), "perception/traversability");

    /* R14 params 入口（契约 §11 全出口同口径）：
     * publish_hz int [1,200]Hz init 拒绝，旧口径
     * 100000 时 period 10us 忙等、0/负回默认掩盖
     * 写错。已知键表与本节点实际消费键对账。 */
    {
        static const char* const kKnown[] = {
            "enable", "min_range", "max_range", "stride",
            "camera_height_m", "camera_tilt_deg", "ground_tol_m",
            "obstacle_height_m", "cell_size_m", "x_range_m",
            "y_range_m", "v_fov_deg", "min_corridor_width_m",
            "publish_hz", "output_topic", "ransac_iters",
            "ransac_inlier_m", "grid_decay", "grid_decay_speed_k",
            "occ_log_step", "free_log_step", "occ_log_thr",
            "free_log_thr",
        };
        cJSON* p = NULL;
        if (!perception_params_parse_object(
                "traversability", params_json, kKnown,
                sizeof(kKnown) / sizeof(kKnown[0]), &p))
            return -1;
        if (p) {
            if (!perception_params_frequency_int(
                    "traversability", p, "publish_hz",
                    &g.publish_hz)) {
                cJSON_Delete(p);
                return -1;
            }
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(p, "enable");
            if (cJSON_IsNumber(j)) g.enabled = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "min_range");
            if (cJSON_IsNumber(j)) g.min_range = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "max_range");
            if (cJSON_IsNumber(j)) g.max_range = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "stride");
            if (cJSON_IsNumber(j)) g.stride = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "camera_height_m");
            if (cJSON_IsNumber(j)) g.camera_height_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "camera_tilt_deg");
            if (cJSON_IsNumber(j)) g.camera_tilt_deg = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ground_tol_m");
            if (cJSON_IsNumber(j)) g.ground_tol_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "obstacle_height_m");
            if (cJSON_IsNumber(j)) g.obstacle_height_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "cell_size_m");
            if (cJSON_IsNumber(j)) g.cell_size_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "x_range_m");
            if (cJSON_IsNumber(j)) g.x_range_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "y_range_m");
            if (cJSON_IsNumber(j)) g.y_range_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "v_fov_deg");
            if (cJSON_IsNumber(j)) g.v_fov_deg = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "min_corridor_width_m");
            if (cJSON_IsNumber(j)) g.min_corridor_width_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "output_topic");
            if (cJSON_IsString(j) && j->valuestring) {
                strncpy(g.output_topic, j->valuestring, sizeof(g.output_topic) - 1);
                g.output_topic[sizeof(g.output_topic) - 1] = '\0';
            }
            j = cJSON_GetObjectItemCaseSensitive(p, "ransac_iters");
            if (cJSON_IsNumber(j)) g.ransac_iters = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "ransac_inlier_m");
            if (cJSON_IsNumber(j)) g.ransac_inlier_m = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "grid_decay");
            if (cJSON_IsNumber(j)) g.grid_decay = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "grid_decay_speed_k");
            if (cJSON_IsNumber(j)) g.grid_decay_speed_k = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "occ_log_step");
            if (cJSON_IsNumber(j)) g.occ_log_step = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "free_log_step");
            if (cJSON_IsNumber(j)) g.free_log_step = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "occ_log_thr");
            if (cJSON_IsNumber(j)) g.occ_log_thr = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "free_log_thr");
            if (cJSON_IsNumber(j)) g.free_log_thr = j->valueint;
            cJSON_Delete(p);
        }
    }

    if (!g.enabled) {
        LOG_INFO("traversability", "disabled by config (enable=0)");
        return 0;
    }

    /* 分配点云缓冲 */
    g.point_buf_cap = TV_MAX_POINTS;
    g.point_buf = (Point3D*)malloc(sizeof(Point3D) * (size_t)g.point_buf_cap);
    if (!g.point_buf) {
        LOG_ERROR("traversability", "point buffer alloc failed");
        return -1;
    }

    /* 订阅 sensor/stereo 及主链路 perception/obstacles + vehicle/state */
    transport_subscribe(transport, "sensor/stereo", on_stereo, NULL);
    transport_subscribe(transport, "perception/obstacles", on_obstacles, NULL);
    transport_subscribe(transport, "vehicle/state", on_vehicle_state, NULL);
    discovery_advertise(discovery, "sensor/stereo", STEREOFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "perception/obstacles", 0x0B5A010Eu, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "vehicle/state", 0x1C0E5A7Eu, CAP_SUBSCRIBER, 0);

    /* 发布 output_topic（text 类型，无 type_id） */
    discovery_advertise(discovery, g.output_topic, 0, CAP_PUBLISHER, (double)g.publish_hz);
    transport_advertise(transport, "perception/debug", 0u);  /* R5 JSON 计数 */

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 喂给调度器 RateControl，与 execute() 内 usleep 周期一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "traversability");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)g.publish_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &traversability_vtable, &cfg) != 0) {
        LOG_WARN("traversability", "task_base_init failed");
        return -1;
    }

    g.last_frame_time = time(NULL);

    LOG_INFO("traversability", "initialized: range=[%.1f,%.1f]m stride=%d "
             "cam_h=%.2fm tilt=%.1fdeg cell=%.2fm grid=[%.1fx%.1f]m hz=%d",
             g.min_range, g.max_range, g.stride,
             g.camera_height_m, g.camera_tilt_deg, g.cell_size_m,
             g.x_range_m, 2.0 * g.y_range_m, g.publish_hz);
    return 0;
}

static int traversability_start(void) {
    if (!g.enabled) return 0;
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * traversability_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("traversability", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("traversability", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void traversability_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（traversability_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void traversability_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源（互斥锁等）。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    if (g.point_buf) { free(g.point_buf); g.point_buf = NULL; }
    pthread_mutex_destroy(&g.lock);
    LOG_INFO("traversability", "cleanup: frames=%lu grids=%lu",
             (unsigned long)g.frames_received,
             (unsigned long)g.grids_published);
}

static int traversability_health(void) {
    if (!g.enabled) return 0;
    /* ⑪ health 改真：最近成功发帧距今（obstacles 回调不再冒充 stereo 健康）。 */
    return perception_health_from_last_publish(g.last_publish_wall_us,
                                               g.started_wall_us,
                                               clock_now_monotonic_wall_us());
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "traversability",
    .version       = "1.0.0",
    .description   = "Traversability analysis (StereoFrame depth → 3D → ground segmentation → occupancy grid)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = traversability_init,
    .start         = traversability_start,
    .stop          = traversability_stop,
    .cleanup       = traversability_cleanup,
    .health        = traversability_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
