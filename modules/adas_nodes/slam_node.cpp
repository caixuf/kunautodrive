/**
 * slam_node.cpp — SLAM 适配层节点插件 (LiDAR + IMU → 2D 位姿 Pose2D)
 *
 * 为 GPS 丢失场景（室内/隧道/地下停车场）提供定位。订阅 sensor/lidar 与
 * sensor/imu，运行 SLAM 算法发布 2D 位姿到 sensor/pose。这是 FlowEngine 在
 * GPS 不可用环境下的定位入口，与 gps_driver_node 互补：
 *
 *   有 GPS: [gps_driver_node] → sensor/gps → fusion_node (主定位)
 *   无 GPS: [slam_node] → sensor/pose → fusion_node (接管定位)
 *
 * 核心设计——SLAM 算法作为可替换钩子：
 *   本节点是**骨架/适配层**，真实 SLAM 算法（FAST-LIO2 / EKF-SLAM）作为外部库
 *   通过 slam_update() 钩子接入。默认实现一个**简易里程计（dead reckoning）**：
 *     - 用 IMU 陀螺仪 gyro_z 积分 heading
 *     - 假设恒速（或用加速度计 accel 积分速度）推算 x/y
 *   dead reckoning 精度有限，只适合短时间/低速，误差随时间累积发散。
 *
 * ── 集成 EKF-SLAM（轻量内置实现） ──
 *   无需外部依赖，直接启用：algo="ekf_slam"
 *   状态向量: [x, y, heading, v, omega]
 *   IMU 预测: 陀螺仪积分 heading，加速度计积分速度
 *   协方差传播: 完整 5×5 状态转移矩阵 + 过程噪声 Q
 *   量测更新: 支持位置/航向观测校正（LiDAR 特征或仿真真值）
 *
 * ── FAST-LIO2（LiDAR+IMU 紧耦合）：后端未实现，输入契约已独立 ──
 *   FAST-LIO2 的配准前端要求**真实点云**（每帧上千点做 scan-to-map）。
 *   `sensor/lidar` 仍是单点兼容 topic；`sensor/lidar_points` 使用
 *   `LidarPointCloud`（最多 2048 点、逐点时间偏移）作为真实点云输入契约。
 *   后端尚未链接，故 algo="fast_lio2" 一律被 fast_lio2_init() 拒绝并降级
 *   dead_reckon（不静默假装在跑 LIO）。
 *
 *   接入真实 FAST-LIO2 的下一步是让 lidar_driver/sensor_model 发布
 *   `sensor/lidar_points`，再 link PCL/Eigen/Sophus，在 HAVE_FAST_LIO2 块里用
 *   esekfom 做点云配准 + IMU 预测，填 Pose2D。只有这两步完成后才可启用后端。
 *
 * ── 也可作为纯里程计节点 ──
 *   source=POSE_SOURCE_ODOMETRY(3) 时，下游 fusion_node 把本节点输出当作
 *   里程计观测与 GPS 融合；source=POSE_SOURCE_SLAM(2) 时视为独立定位源。
 *
 * 话题契约：
 *   输入: sensor/lidar (LidarFrame 二进制, type_id=0xd712aa51)
 *         sensor/lidar_points (LidarPointCloud 二进制, fast_lio2 后端预留)
 *         sensor/imu   (ImuData 二进制, type_id=0x7dc626af)
 *   输出: sensor/pose  (Pose2D   二进制, type_id=0x026c6093)
 */

#include "node_plugin.h"
#include "adas_msgs_gen.h"
#include "lidar_contract.h"
#include "transport.h"
#include "discovery.h"
#include "logger.h"
#include "params_contract.h" /* params 契约单源（⑫ R8） */
#include "content_range_gate.h"
#include "clock_service.h"
#include "ekf_slam.h"
#include "slam_math.h"   /* slam_dry_run_pose: dry-run 圆轨迹，与单测共用 */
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

#define POSE_SOURCE_SLAM      2u
#define POSE_SOURCE_ODOMETRY  3u

/* lidar 停流陈旧守卫：超过该时长未收到新帧即视为断流，转航位推算。
 * 若无此守卫，have_lidar 恒 1，陈旧 last_lidar 被每帧重复量测，位置被钉在
 * 最后一个观测点而非随 IMU 漂移（2026-07 审查发现，单点伪 lidar 停流的
 * 典型丢失场景）。1s = 20 帧 @20Hz（pipeline.json lidar_rate_hz=20）。 */
#define LIDAR_STALE_US 1000000ULL
/* IMU 陈旧阈值：超龄后旧 accel/gyro 不得每拍重复 predict（假 IMU）。 */
#define IMU_STALE_US   500000ULL
/* converged 的 cov 门：与 fusion pose_usable 同口径 */
#define SLAM_CONVERGED_COV_MAX 100.0f

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    int    enabled;
    int    publish_hz;
    int    dry_run;
    int    use_lidar;
    int    use_imu;
    float  initial_x;
    float  initial_y;
    float  initial_heading;
    float  heading_obs_min_disp;   /* 位移 > 此阈值(m) 才用 course-over-ground 反推航向观测 */
    char   algo[32];

    float  pose_x;
    float  pose_y;
    float  pose_heading;
    float  pose_cov_xx;
    float  pose_cov_yy;
    float  pose_cov_hh;
    float  speed;

    LidarFrame last_lidar;
    uint64_t   last_lidar_us;
    int        have_lidar;
    uint32_t   last_lidar_cloud_frame_id;
    uint64_t   last_lidar_cloud_timestamp_us;
    int        have_lidar_cloud;
    uint64_t   lidar_cloud_frames_received;
    float      last_obs_x;         /* 上一次用于航向反推的 lidar 观测位置 */
    float      last_obs_y;
    int        have_last_obs;
    ImuData    last_imu;
    uint64_t   last_imu_us;
    int        have_imu;
    uint64_t   last_lidar_applied_us;  /* 已量测更新的 lidar 帧到达时刻（去重） */
    uint64_t   init_wall_us;
    uint32_t   invalid_input_count;
    uint64_t   last_slam_update_us;

    pthread_mutex_t lock;

    uint64_t poses_published;
    uint64_t lidar_frames_received;
    uint64_t imu_samples_received;
    time_t   last_imu_time;

    EkfSlam ekf_slam_state;

    TaskBase   taskbase;
} g;

static void on_lidar(const Message* msg, void* user_data);
static void on_lidar_cloud(const Message* msg, void* user_data);
static void on_imu(const Message* msg, void* user_data);
static void slam_update_dead_reckon(Pose2D* pose);
static void slam_update_ekf_slam(Pose2D* pose);
static void slam_update(Pose2D* pose);
static int slam_execute(TaskBase* task);
static int slam_init(MessageBus* bus, Transport* transport,
                     DiscoveryManager* discovery, Scheduler* scheduler,
                     const char* params_json);
static int slam_start(void);
static void slam_stop(void);
static void slam_cleanup(void);
static int slam_health(void);
extern NodePlugin s_plugin;

static void on_lidar(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled) return;
    if (msg->data_size == 0) return;

    LidarFrame frame;
    if (LidarFrame_deserialize(&frame, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0) {
        LOG_WARN("slam", "LidarFrame deserialize failed (size=%u)", msg->data_size);
        return;
    }

    if (!isfinite(frame.x) || !isfinite(frame.y) || !isfinite(frame.z)) {
        g.invalid_input_count++;
        return;
    }
    pthread_mutex_lock(&g.lock);
    g.last_lidar    = frame;
    g.last_lidar_us = clock_now_monotonic_wall_us();
    g.have_lidar    = 1;
    g.lidar_frames_received++;
    pthread_mutex_unlock(&g.lock);
}

static void on_lidar_cloud(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled || msg->data_size == 0) return;

    LidarPointCloud cloud;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data ||
        LidarPointCloud_deserialize(&cloud, data, msg->data_size) != 0) {
        LOG_WARN("slam", "LidarPointCloud deserialize failed (size=%u)",
                 msg->data_size);
        return;
    }

    pthread_mutex_lock(&g.lock);
    float density = 0.0f;
    const char* error = lidar_point_cloud_validate(
        &cloud, g.have_lidar_cloud, g.last_lidar_cloud_frame_id,
        g.last_lidar_cloud_timestamp_us, &density);
    if (!error) {
        g.last_lidar_cloud_frame_id = cloud.frame_id;
        g.last_lidar_cloud_timestamp_us = cloud.timestamp_us;
        g.have_lidar_cloud = 1;
        g.lidar_cloud_frames_received++;
    }
    pthread_mutex_unlock(&g.lock);

    if (error) {
        LOG_WARN("slam", "invalid LidarPointCloud frame=%u count=%u: %s",
                 cloud.frame_id, cloud.count, error);
    } else if (cloud.frame_id == 1) {
        LOG_INFO("slam", "LidarPointCloud contract active (count=%u density=%.3f)",
                 cloud.count, density);
    }
}

static void on_imu(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || !g.enabled) return;
    if (msg->data_size == 0) return;

    ImuData imu;
    if (ImuData_deserialize(&imu, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0) {
        LOG_WARN("slam", "ImuData deserialize failed (size=%u)", msg->data_size);
        return;
    }

    if (!isfinite(imu.accel_x) || !isfinite(imu.accel_y) ||
        !isfinite(imu.accel_z) || !isfinite(imu.gyro_x) ||
        !isfinite(imu.gyro_y) || !isfinite(imu.gyro_z)) {
        g.invalid_input_count++;
        return;
    }
    uint64_t now = clock_now_monotonic_wall_us();

    pthread_mutex_lock(&g.lock);
    /* on_imu 只缓存 IMU 数据，不写 g.pose_heading。状态真值唯一由 EKF 拥有，
     * slam_update_ekf_slam 内 ekf_slam_predict/ekf_slam_get_pose 负责更新
     * g.pose_heading。（原实现在此直接 dead-reckon heading 绕过 EKF，且把这个
     * dead-reckoned heading 当观测喂回——自证、量测更新失效，已连同 slam_update
     * 的 course-over-ground 航向观测一并修复。） */
    g.last_imu    = imu;
    g.last_imu_us = now;
    g.have_imu    = 1;
    g.imu_samples_received++;
    g.last_imu_time = time(NULL);
    pthread_mutex_unlock(&g.lock);
}

static void slam_update_dead_reckon(Pose2D* pose);

#ifdef HAVE_FAST_LIO2

/* FAST-LIO2 后端：诚实占位——未实现，且当前数据契约无法实现。
 *
 * FAST-LIO2 是 LiDAR-IMU 紧耦合 ESKF，输入必须是**真实点云**（每帧上千点，
 * 用于 scan-to-map 配准）。但本项目 sensor/lidar 的 LidarFrame
 * (msg/adas_msgs.msg) 是**单点带噪伪传感器** {x,y,z,intensity}，不是点云，
 * 喂不进配准前端。
 *
 * 因此 fast_lio2_init() 明确拒绝（返回 -1），slam_init 据此显式降级到
 * dead_reckon 并打醒目 WARN——绝不静默假装在跑 LIO（原实现 slam_update_fast_lio2
 * 偷偷跑 dead reckoning 却标称 fast_lio2，已删除）。真正接入 FAST-LIO2 需先做
 * 一次消息契约重构（把单点 LidarFrame 扩成点云 topic），属独立里程碑，不在本轮。 */
static int fast_lio2_init(void) {
    LOG_WARN("slam", "FAST-LIO2 未实现且当前无法实现：sensor/lidar 的 LidarFrame 是单点"
             "伪传感器（非点云），无法做 scan-matching 配准。需先把 LidarFrame 扩成真实"
             "点云契约（独立里程碑）。拒绝启用，降级 dead_reckon。");
    return -1;
}

#endif

static int ekf_slam_init_impl(float initial_x, float initial_y, float initial_heading) {
    ekf_slam_init(&g.ekf_slam_state, initial_x, initial_y, initial_heading);
    LOG_INFO("slam", "EKF-SLAM backend initialized (5-state: x,y,heading,v,omega)");
    return 0;
}

static void ekf_slam_cleanup_impl(void) {
    memset(&g.ekf_slam_state, 0, sizeof(g.ekf_slam_state));
}

static void slam_update_ekf_slam(Pose2D* pose) {
    uint64_t now = clock_now_monotonic_wall_us();

    pthread_mutex_lock(&g.lock);

    const int imu_fresh = g.have_imu && now >= g.last_imu_us &&
                          (now - g.last_imu_us) <= IMU_STALE_US;
    const int lidar_fresh = g.have_lidar && now >= g.last_lidar_us &&
                            (now - g.last_lidar_us) <= LIDAR_STALE_US;
    if (imu_fresh) {
        ekf_slam_predict(&g.ekf_slam_state, g.last_imu.accel_x, g.last_imu.gyro_z, now);
    } else {
        /* IMU 超龄/缺失：零输入 predict 只传播协方差，不拿旧 accel/gyro 冒充 */
        ekf_slam_predict(&g.ekf_slam_state, 0.0f, 0.0f, now);
    }

    /* 同一 lidar 帧只量测更新一次（旧实现 1s 内每拍重复 update 过自信） */
    if (lidar_fresh && g.last_lidar_us != g.last_lidar_applied_us) {
        g.last_lidar_applied_us = g.last_lidar_us;
        /* 航向观测：course-over-ground（航迹方向反推）。
         *
         * 单点伪 lidar 无法 scan-match，唯一诚实的独立航向观测是从连续两帧
         * lidar 位置反推航迹方向 atan2(Δy,Δx)。位移足够大（> heading_obs_min_disp）
         * 时用带航向的 3 维观测，否则退到仅位置 2 维观测——不再把 EKF 自己的
         * heading 喂回当观测（那等价于无航向校正）。
         *
         * 边界：低速/静止位移不足，无独立航向观测，heading 由 predict 的 IMU
         * 陀螺积分驱动（fall back 到位置-only + IMU 航向），是单点伪 lidar 的
         * 物理上限，见 docs/CALIBRATION_GUIDE.md。 */
        float ox = g.last_lidar.x, oy = g.last_lidar.y;
        if (g.have_last_obs) {
            float dx = ox - g.last_obs_x;
            float dy = oy - g.last_obs_y;
            float disp = sqrtf(dx * dx + dy * dy);
            if (disp > g.heading_obs_min_disp) {
                float obs_heading = atan2f(dy, dx);
                ekf_slam_update(&g.ekf_slam_state, ox, oy, obs_heading);
                g.last_obs_x = ox;
                g.last_obs_y = oy;
            } else {
                ekf_slam_update_pos(&g.ekf_slam_state, ox, oy);
                /* 位移不足不刷新 last_obs：累积到超过阈值再算航向，避免噪声主导 Δ */
            }
        } else {
            ekf_slam_update_pos(&g.ekf_slam_state, ox, oy);
            g.last_obs_x = ox;
            g.last_obs_y = oy;
            g.have_last_obs = 1;
        }
    }

    ekf_slam_get_pose(&g.ekf_slam_state,
                      &g.pose_x, &g.pose_y, &g.pose_heading,
                      &g.pose_cov_xx, &g.pose_cov_yy, &g.pose_cov_hh);

    g.speed = g.ekf_slam_state.x.v;
    g.last_slam_update_us = now;

    pthread_mutex_unlock(&g.lock);

    pose->x         = g.pose_x;
    pose->y         = g.pose_y;
    pose->heading    = g.pose_heading;
    pose->cov_xx    = g.pose_cov_xx;
    pose->cov_yy    = g.pose_cov_yy;
    pose->cov_hh    = g.pose_cov_hh;
    /* converged 真实语义：lidar+IMU 都新鲜、位姿有限、cov 达标才 true。
     * 旧实现无条件 true，无输入纯漂移也被 fusion 当可信位姿。 */
    pose->converged = lidar_fresh && imu_fresh &&
        isfinite(pose->x) && isfinite(pose->y) && isfinite(pose->heading) &&
        isfinite(pose->cov_xx + pose->cov_yy) &&
        (pose->cov_xx + pose->cov_yy) < SLAM_CONVERGED_COV_MAX;
    pose->source    = POSE_SOURCE_SLAM;
}

static void slam_update_dead_reckon(Pose2D* pose) {
    uint64_t now = clock_now_monotonic_wall_us();
    float dt = 0.0f;
    if (g.last_slam_update_us == 0) {
        g.last_slam_update_us = now;
    } else {
        dt = (float)((double)(now - g.last_slam_update_us) / 1000000.0);
        g.last_slam_update_us = now;
        if (dt <= 0.0f || dt > 1.0f) dt = 0.0f;
    }

    pthread_mutex_lock(&g.lock);

    const int imu_fresh = g.have_imu && now >= g.last_imu_us &&
                          (now - g.last_imu_us) <= IMU_STALE_US;
    if (imu_fresh && dt > 0.0f) {
        g.speed += g.last_imu.accel_x * dt;
        if (g.speed >  50.0f) g.speed =  50.0f;
        if (g.speed < -10.0f) g.speed = -10.0f;
        /* heading 由新鲜 gyro_z 积分（旧实现永不更新） */
        g.pose_heading += g.last_imu.gyro_z * dt;
        while (g.pose_heading >  (float)M_PI) g.pose_heading -= 2.0f * (float)M_PI;
        while (g.pose_heading < -(float)M_PI) g.pose_heading += 2.0f * (float)M_PI;
    }

    if (dt > 0.0f) {
        g.pose_x += cosf(g.pose_heading) * g.speed * dt;
        g.pose_y += sinf(g.pose_heading) * g.speed * dt;

        g.pose_cov_xx += 0.05f * dt;
        g.pose_cov_yy += 0.05f * dt;
        g.pose_cov_hh += 0.01f * dt;
        if (g.pose_cov_xx > 100.0f) g.pose_cov_xx = 100.0f;
        if (g.pose_cov_yy > 100.0f) g.pose_cov_yy = 100.0f;
        if (g.pose_cov_hh >  10.0f) g.pose_cov_hh =  10.0f;
    }

    pose->x         = g.pose_x;
    pose->y         = g.pose_y;
    pose->heading    = g.pose_heading;
    pose->cov_xx    = g.pose_cov_xx;
    pose->cov_yy    = g.pose_cov_yy;
    pose->cov_hh    = g.pose_cov_hh;
    /* dead reckoning 无绝对校正，永不 converged：fusion 不得把它当
     * 可信位置源（旧实现无条件 true，协方差慢涨约 1000s 内假可信）。 */
    pose->converged = false;
    pose->source    = POSE_SOURCE_ODOMETRY;

    pthread_mutex_unlock(&g.lock);
}

static void slam_update(Pose2D* pose) {
    /* 注：algo 永远不会是 "fast_lio2"——fast_lio2_init() 恒拒绝，slam_init 已
     * 把它降级为 dead_reckon（见该函数 + HAVE_FAST_LIO2 块注释）。 */
    if (strcmp(g.algo, "ekf_slam") == 0) {
        slam_update_ekf_slam(pose);
        return;
    }
    (void)g;
    slam_update_dead_reckon(pose);
}

static int slam_execute(TaskBase* task) {
    long period_ms = 1000L / (g.publish_hz > 0 ? g.publish_hz : 20);

    while (!task->should_stop) {
        if (!g.enabled) {
            usleep((unsigned long)period_ms * 1000UL);
            continue;
        }

        long t0 = (long)(clock_now_realtime_us()/1000);

        Pose2D pose;
        memset(&pose, 0, sizeof(pose));

        if (g.dry_run) {
            /* 纯逻辑在 slam_math.c（与单测共用同一份实现） */
            slam_dry_run_pose(g.poses_published, g.publish_hz, 10.0f, &pose);
        } else {
            slam_update(&pose);
        }

        uint8_t buf[64];
        size_t  len = 0;
        if (Pose2D_serialize(&pose, buf, &len) == 0 && len > 0) {
            transport_publish(g.transport, "sensor/pose", buf, (uint32_t)len);
            g.poses_published++;
        }

        if (g.poses_published % 100 == 1) {
            LOG_INFO("slam", "pose #%lu x=%.2f y=%.2f hdg=%.3f spd=%.2f cov=[%.3f,%.3f,%.3f] %s",
                     (unsigned long)g.poses_published,
                     pose.x, pose.y, pose.heading, g.dry_run ? 0.0f : g.speed,
                     pose.cov_xx, pose.cov_yy, pose.cov_hh,
                     g.dry_run ? "[DRY-RUN]" : (g.have_imu ? "[LIVE]" : "[NO-IMU]"));
        }

        long elapsed = (long)(clock_now_realtime_us()/1000) - t0;
        long remain  = period_ms - elapsed;
        if (remain > 0) usleep((unsigned long)remain * 1000UL);
    }
    return 0;
}

static const TaskInterface slam_vtable = {
    .initialize    = nullptr,
    .execute       = slam_execute,
    .cleanup       = nullptr,
    .pause         = nullptr,
    .resume        = nullptr,
    .handle_signal = nullptr,
    .health_check  = nullptr,
    .get_status    = nullptr,
    .on_message    = nullptr,
};

static const char* s_inputs[]  = {
    "sensor/lidar", "sensor/lidar_points", "sensor/imu", NULL
};
static const char* s_outputs[] = { "sensor/pose", NULL };

static int slam_init(MessageBus* bus, Transport* transport,
                     DiscoveryManager* discovery, Scheduler* scheduler,
                     const char* params_json) {
    (void)bus;
    memset(&g, 0, sizeof(g));
    g.init_wall_us = clock_now_monotonic_wall_us();
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;

    pthread_mutex_init(&g.lock, NULL);

    g.enabled         = 1;
    g.publish_hz      = 20;
    g.dry_run         = 0;
    g.use_lidar       = 1;
    g.use_imu         = 1;
    g.initial_x       = 0.0f;
    g.initial_y       = 0.0f;
    g.initial_heading = 0.0f;
    g.heading_obs_min_disp = 0.4f;
    snprintf(g.algo, sizeof(g.algo), "dead_reckon");

    /* params 契约（⑫ R8）：表驱动校验与 PF/prediction/tracker 同口径——
     * 未知/重复键、类型错、bool 域外、量程外、未知 algo、垃圾 JSON、
     * 尾随垃圾一律 init 失败。旧实现逐键静默默认：enable="0" 以为
     * 禁用实际运行、publish_hz=0/-5、initial_x=1e308 转 float inf
     * 入位姿种子、algo 拼错静默降级 dead_reckon（两席 R7 实锤）。 */
    {
        static const char* const kAlgos[] = {
            "dead_reckon", "ekf_slam", "fast_lio2", "lio_sam", NULL};
        static const ParamSpec kSpecs[] = {
            {"enable", PARAM_BOOL, 0, 0, 0, 0, 0, NULL},
            {"publish_hz", PARAM_INT, 1, 200, 0, 0, 0, NULL},
            {"dry_run", PARAM_BOOL, 0, 0, 0, 0, 0, NULL},
            {"use_lidar", PARAM_BOOL, 0, 0, 0, 0, 0, NULL},
            {"use_imu", PARAM_BOOL, 0, 0, 0, 0, 0, NULL},
            {"initial_x", PARAM_DOUBLE, -GATE_EGO_POS_MAX_M, GATE_EGO_POS_MAX_M, 0, 0, 0, NULL},
            {"initial_y", PARAM_DOUBLE, -GATE_EGO_POS_MAX_M, GATE_EGO_POS_MAX_M, 0, 0, 0, NULL},
            {"initial_heading", PARAM_DOUBLE, -GATE_HEADING_ABS_MAX_RAD, GATE_HEADING_ABS_MAX_RAD, 0, 0, 0, NULL},
            {"heading_obs_min_disp", PARAM_DOUBLE, 0, 100.0, 1, 0, 0, NULL},
            {"algo", PARAM_ENUM, 0, 0, 0, 0, sizeof(g.algo), kAlgos},
        };
        cJSON* root = NULL;
        if (params_contract_parse("slam", params_json, kSpecs,
                                  (int)(sizeof(kSpecs) / sizeof(kSpecs[0])),
                                  &root) != 0)
            return -1;
        if (root) {
            cJSON* j;
            if ((j = cJSON_GetObjectItem(root, "enable"))) g.enabled = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "publish_hz"))) g.publish_hz = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "dry_run"))) g.dry_run = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "use_lidar"))) g.use_lidar = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "use_imu"))) g.use_imu = j->valueint;
            if ((j = cJSON_GetObjectItem(root, "initial_x"))) g.initial_x = (float)j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "initial_y"))) g.initial_y = (float)j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "initial_heading"))) g.initial_heading = (float)j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "heading_obs_min_disp"))) g.heading_obs_min_disp = (float)j->valuedouble;
            if ((j = cJSON_GetObjectItem(root, "algo")))
                snprintf(g.algo, sizeof(g.algo), "%s", j->valuestring);
            cJSON_Delete(root);
        }
    }

    if (strcmp(g.algo, "dead_reckon") == 0) {
    } else if (strcmp(g.algo, "ekf_slam") == 0) {
        ekf_slam_init_impl(g.initial_x, g.initial_y, g.initial_heading);
        LOG_INFO("slam", "EKF-SLAM 后端已启用（5维状态估计器：x,y,heading,v,omega）");
    } else if (strcmp(g.algo, "fast_lio2") == 0) {
#ifdef HAVE_FAST_LIO2
        fast_lio2_init();   /* 恒返回 -1：LidarFrame 是单点非点云，无法配准 */
#else
        LOG_WARN("slam", "algo='fast_lio2' 未编译：需 cmake -DENABLE_FAST_LIO2=ON。"
                 "（注：即便编译，当前 LidarFrame 单点契约也无法真正运行 LIO，见文件头）");
#endif
        snprintf(g.algo, sizeof(g.algo), "dead_reckon");
    } else if (strcmp(g.algo, "lio_sam") == 0) {
        LOG_WARN("slam", "algo='lio_sam' 暂未提供编译开关，降级到 dead_reckon。");
        snprintf(g.algo, sizeof(g.algo), "dead_reckon");
    } else {
        LOG_WARN("slam", "未知 algo='%s'，使用 dead_reckon", g.algo);
        snprintf(g.algo, sizeof(g.algo), "dead_reckon");
    }

    g.pose_x       = g.initial_x;
    g.pose_y       = g.initial_y;
    g.pose_heading = g.initial_heading;
    g.pose_cov_xx  = 0.01f;
    g.pose_cov_yy  = 0.01f;
    g.pose_cov_hh  = 0.01f;
    g.speed        = 0.0f;

    g.last_imu_time = time(NULL);

    if (!g.enabled) {
        LOG_INFO("slam", "disabled by config (enable=0), will not subscribe/publish");
        return 0;
    }

    if (g.use_lidar) {
        transport_subscribe(transport, "sensor/lidar", on_lidar, NULL);
        discovery_advertise(discovery, "sensor/lidar",
                            LIDARFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
        transport_subscribe(transport, "sensor/lidar_points", on_lidar_cloud, NULL);
        discovery_advertise(discovery, "sensor/lidar_points",
                            LIDARPOINTCLOUD_TYPE_ID, CAP_SUBSCRIBER, 0);
    }
    if (g.use_imu) {
        transport_subscribe(transport, "sensor/imu", on_imu, NULL);
        discovery_advertise(discovery, "sensor/imu",
                            IMUDATA_TYPE_ID, CAP_SUBSCRIBER, 0);
    }

    discovery_advertise(discovery, "sensor/pose",
                        POSE2D_TYPE_ID, CAP_PUBLISHER, (double)g.publish_hz);

    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "slam");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)g.publish_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &slam_vtable, &cfg) != 0) {
        LOG_WARN("slam", "task_base_init failed");
        return -1;
    }

    LOG_INFO("slam", "initialized: algo=%s hz=%d lidar=%d imu=%d "
             "init=[%.1f,%.1f,%.3f] %s",
             g.algo, g.publish_hz, g.use_lidar, g.use_imu,
             g.initial_x, g.initial_y, g.initial_heading,
             g.dry_run ? "[DRY-RUN]" : "[LIVE]");

    if (g.dry_run) {
        LOG_INFO("slam", "DRY-RUN 模式：生成圆形轨迹模拟位姿(R=10m, ω=1rad/s)发布到 "
                 "sensor/pose，供 fusion/planning 算法链测通。"
                 "真车部署时关闭 dry_run，连接 LiDAR+IMU 并替换 slam_update() "
                 "为 EKF-SLAM/FAST-LIO2/LIO-SAM（集成方式见文件头注释）。");
    } else if (strcmp(g.algo, "ekf_slam") == 0) {
        LOG_INFO("slam", "EKF-SLAM 模式：基于 IMU 的 5 维状态估计器，支持 LiDAR "
                 "观测校正。协方差随状态转移传播，精度优于 dead reckoning。");
    } else {
        LOG_INFO("slam", "默认 dead reckoning 占位实现，精度有限（只适合短时间/低速）。"
                 "建议启用 algo='ekf_slam' 或编译 ENABLE_FAST_LIO2。");
    }

    return 0;
}

static int slam_start(void) {
    if (!g.enabled) return 0;
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("slam", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("slam", "started (managed) (publish %dHz, algo=%s, %s)",
             g.publish_hz, g.algo, g.dry_run ? "dry-run" : "live");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void slam_stop(void) {
    task_stop(&g.taskbase);
}

static void slam_cleanup(void) {
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    pthread_mutex_destroy(&g.lock);
    if (strcmp(g.algo, "ekf_slam") == 0) {
        ekf_slam_cleanup_impl();
    }
    LOG_INFO("slam", "cleanup: poses=%lu lidar_frames=%lu imu_samples=%lu",
             (unsigned long)g.poses_published,
             (unsigned long)g.lidar_frames_received,
             (unsigned long)g.imu_samples_received);
}

static int slam_health(void) {
    if (!g.enabled) return 0;
    /* dry_run 是合成轨迹（converged=false 已如实），健康不许报 0
     * 冒充真实定位可用（⑫ R2 一般项）。 */
    if (g.dry_run) return -1;
    const uint64_t now = clock_now_monotonic_wall_us();
    if (g.init_wall_us && now - g.init_wall_us < 5000000ULL &&
        g.imu_samples_received == 0 && g.lidar_frames_received == 0) return 0;
    if (g.use_imu &&
        (!g.have_imu || now - g.last_imu_us > 2000000ULL)) return -1;
    if (g.use_lidar &&
        (!g.have_lidar || now - g.last_lidar_us > 2000000ULL)) return -1;
    return 0;
}

NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "slam",
    .version       = "1.0.0",
    .description   = "SLAM adapter (LiDAR + IMU → Pose2D on sensor/pose, dead-reckon default, EKF-SLAM/FAST-LIO2 hook)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = slam_init,
    .start         = slam_start,
    .stop          = slam_stop,
    .cleanup       = slam_cleanup,
    .health        = slam_health,
    .taskbase      = &g.taskbase,
};

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
