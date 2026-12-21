/**
 * fusion_node.cpp — EKF 传感器融合节点插件 (FlowCoro 协程版)
 *
 * 从 fusion_node.c 迁移而来，采用 CoroutineTask 协程框架替代 pthread + condvar：
 *   - co_await select_for({"sensor/lidar","sensor/gps"}, 100ms) 替代 pthread_cond_timedwait
 *   - 保留 MessageBuffer 时间对齐逻辑（message_buffer_find_nearest）
 *   - on_lidar/on_gps 回调仍 push 到 buf，但删除 cond_signal（协程订阅负责唤醒）
 *
 * 输入 topics: sensor/lidar, sensor/gps, sensor/pose
 * 输出 topics: fusion/localization, fusion/latency
 *
 * 算法: EKF 5D 卡尔曼滤波 (ekf_fusion.c)
 *   状态向量: [x, y, v, heading, yaw_rate]
 *   LiDAR 观测: (x, y)         — 仿真模式自车位置真值
 *   GPS 观测:   (speed, heading)
 *   SLAM 观测:  (x, y, heading) — 来自 sensor/pose (Pose2D)，GPS 丢失场景接管定位
 *
 * 双源融合策略:
 *   - 有 GPS 时: GPS 速度/航向 + LiDAR/SLAM 位置 → 主定位
 *   - 无 GPS 时: SLAM Pose2D 全维更新（位置+航向）→ 接管定位
 *   SLAM 的 cov_xx/cov_yy 用于动态调节 R 矩阵，发散的 SLAM 自动降权
 *
 * 采用 CoroutineTask（线程池 resume），而非 CoroutineTask（同步 resume）：
 * EKF 计算 + 序列化 + transport_publish 单次 ~50-100μs，同步 resume 会在
 * 消息总线分发线程上执行完整协程体，阻塞后续消息分发，累积导致 drops。
 * CoroutineTask 将 resume 交给 flowcoro 无锁线程池，总线分发线程只触发不阻塞。
 * 与 safety_control_node 不同——后者纯限幅 <10μs，同步 resume 无阻塞风险。
 */

#include "node_plugin.h"
#include "ekf_fusion.h"
#include "fusion.h"
#include "adas_msgs_gen.h"
#include "scheduler.h"
#include "transport.h"
#include "discovery.h"
#include "coroutine_task.h"
#include "clock_service.h"
#include "degrade_ladder.h"
#include "localization_integrity.h"   /* L3-P2 定位交叉校验 */
#include "fusion_gps_gate.h"
#include "clock_service.h"
#include <cjson/cJSON.h>
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "params_contract.h" /* params 契约单源（⑫ R8） */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <cmath>
#include <time.h>
#include <unistd.h>

#include "clock_service.h"

#include <memory>
#include <string>

namespace {

/* ── 节点状态 (进程本地，无跨节点耦合) ──────────────────────── */

struct FusionContext {
    /* 注入的基础设施 */
    Transport*        transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler*        scheduler{nullptr};

    /* EKF */
    EkfFusion   ekf{};

    /* 消息缓冲区 */
    MessageBuffer* lidar_buf{nullptr};
    MessageBuffer* gps_buf{nullptr};
    MessageBuffer* pose_buf{nullptr};   /* sensor/pose (SLAM Pose2D) */

    /* 统计 */
    uint32_t fused_count{0};
    double   fused_x{0}, fused_y{0}, fused_v{0}, fused_heading{0}, fused_yaw_rate{0};

    /* ── L3-P2 定位完整性交叉校验 ──
     * 互校差分走 loc_history 基线窗（约 0.25~0.6s 前的样本 +
     * 消息发布时间戳差），不许相邻帧差分、更不许用处理时刻
     * 间隔当 dt——负载下帧合并/突发处理会算出幻影速度，偶发
     * 攒满去抖 dwell 误升 L2 localization_lost（2026-12-20
     * l3_odd_exit_timeout_mrm 实锤，见 localization_integrity.h
     * LOC_CHECK_BASELINE_*）。prev_lidar_{x,y} 只剩坡度估计用。
     * 去抖走 loc_dwell 墙钟状态机（见下），不按 tick 累计。 */
    bool     has_prev_lidar{false};
    double   prev_lidar_x{0}, prev_lidar_y{0};
    LocCheckHistory loc_history{};
    /* 最近一次互校结论保持（sample-and-hold）：GPS-only 唤醒帧
     * 没有新 lidar 样本可差分，若此时报弃权，dwell 状态机会把
     * 弃权当健康观测、0.2s 就清掉不一致计时，真不一致在
     * lidar/gps 交替唤醒下永远攒不满 dwell。保持上一结论到
     * 下一帧新 lidar 重新评估；lidar 真停发时陈旧 critical
     * 独立生效，不靠保持值。 */
    bool     held_has_speed_check{false};
    bool     held_speed_ok{false};
    bool     held_has_heading_check{false};
    bool     held_heading_ok{false};
    /* EKF 变步长 predict 的时间锚：上一拍 predict 推到的时刻
     * （lidar 消息发布时间戳 / 降级分支墙钟，同为 monotonic
     * 墙钟域）。nominal_dt_s = 1/frequency_hz，首拍与时间回退
     * 时的回退步长。 */
    double   nominal_dt_s{0.05};
    bool     has_last_predict_ts{false};
    uint64_t last_predict_ts_us{0};
    bool     has_slam_anchor{false};
    double   slam_anchor_x{0}, slam_anchor_y{0}, slam_anchor_t{0};
    bool     has_prev_lidar_z{false};
    double   prev_lidar_z{0};
    double   fused_z{0}, fused_grade{0};
    /* 定位去抖/恢复迟滞墙钟状态机（R3 建、R4 抽到
     * localization_integrity 可测）：稀疏评估只重置健康侧、不重置
     * 不一致侧——旧版两边都重置，融合环过载 <2Hz 时 critical 每
     * 600ms 观测一次永远攒不满 dwell，越卡越不降级（fail-open）。 */
    LocDegradeDwell loc_dwell{};
    uint32_t loc_assess_count{0};
    /* 各源**到达**时刻（不是消息内时间戳）：用于判"该源是否还在送数据"，
     * 即陈旧检测。源停了就是停了，与它最后一次报的时间无关。 */
    bool     has_gps_ts{false};
    bool     has_lidar_ts{false};
    bool     has_pose_ts{false};
    uint64_t gps_ts_us{0};
    uint64_t lidar_ts_us{0};
    uint64_t pose_ts_us{0};
    bool     has_last_pose_applied_ts{false};
    uint64_t last_pose_applied_ts_us{0};
    /* 去抖按真实墙钟 dt 累计（旧实现假设 20Hz 每拍 +1/20，gps 驱动拍
     * 实际 10Hz 时去抖慢一倍）；last_tick_wall_us=0 表示首拍。 */
    uint64_t last_tick_wall_us{0};
    uint64_t last_publish_wall_us{0};
    bool     last_loc_critical{false};
    uint32_t invalid_input_count{0};
    /* gated 滑动窗记账（10s）：全生命周期占比会被历史稀释，见
     * localization_integrity.h LOC_GATED_WINDOW_*。 */
    LocGatedWindow gated_window{};
    uint64_t init_wall_us{0};
    bool     has_last_lidar_ref_ts{false};
    bool     has_last_gps_applied_ts{false};
    uint64_t last_lidar_ref_ts_us{0};
    uint64_t last_gps_applied_ts_us{0};

    /* 延迟统计 — 环形缓冲，128 个样本 */
    LatencyTracker  lat_tracker{};

    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct fusion_Wrapper* task_wrapper{nullptr};
};

FusionContext g;

/* 定位降级升级/恢复统一裁决（主分支与全源丢失分支共用，R3；
 * 去抖状态机 R4 抽到 localization_integrity 并单测稀疏评估）：
 * critical 持续 LOC_DISAGREE_DWELL_S 升级；非 critical（含 indoor
 * 健康豁免）持续 LOC_RECOVERY_DWELL_S（与升级同源）才恢复，且只清
 * 自己触发的 localization。 */
static void loc_degrade_assess(bool critical, bool indoor_slam_healthy) {
    const uint64_t now_us = clock_now_monotonic_wall_us();
    const LocDwellAction action = loc_degrade_dwell_assess(
        &g.loc_dwell, critical, indoor_slam_healthy, now_us);
    if (action == LOC_DWELL_ESCALATE) {
        degrade_set_level(DEGRADE_L2, DEGRADE_REASON_LOCALIZATION);
    } else if (action == LOC_DWELL_RECOVER) {
        degrade_recover_reason(DEGRADE_REASON_LOCALIZATION,
                               (int64_t)(now_us / 1000));
    }
}

/* 按实际流逝时间 predict 到 ts_us：相邻量测时间戳差钳到
 * [1ms, 0.5s]。下钳防同刻/回退时间戳把步长压成 0 附近让
 * 状态时间停滞；上钳防长停顿后一步推太远（停顿期间源陈旧
 * critical 已独立生效，恢复后靠量测更新重新锚定）。
 * 固定名义 dt 的旧口径在帧合并时系统性欠推，innovation
 * 偏大连拒置 diverged（与互校幻影速度同源：处理节拍 !=
 * 传感器节拍）。 */
static void predict_to(EkfFusion* ekf, uint64_t ts_us) {
    double dt_s = g.nominal_dt_s;
    if (g.has_last_predict_ts && ts_us > g.last_predict_ts_us) {
        dt_s = (double)(ts_us - g.last_predict_ts_us) / 1e6;
        if (dt_s < 0.001) dt_s = 0.001;
        if (dt_s > 0.5) dt_s = 0.5;
    }
    g.has_last_predict_ts = true;
    g.last_predict_ts_us = ts_us;
    ekf_fusion_predict_dt(ekf, dt_s);
}

/* ── Topic 订阅回调 ──────────────────────────────────────────── */
/* 仅 push 到 MessageBuffer；协程的 select_for 内部订阅负责唤醒，无需 cond_signal。 */

/* 内容有效性新鲜度（⑫ R2 硬伤）：到达 != 有效。类型不符/字段非有限的
 * 帧不刷新源龄期、不入缓冲，只计 invalid_input_count——否则空帧/坏帧
 * 10Hz 到达即可把已死源无限刷活，完整性判定永远看不到陈旧。
 * 坏帧持续到达的后果是源龄期自然超 500ms → lidar_stale/all_sources_lost
 * critical，与停发同口径，不需要第二套判死。 */
static void on_lidar(const Message* msg, void* user_data) {
    (void)user_data;
    const LidarFrame* lidar = msg ? (const LidarFrame*)
        _msg_cast_impl(msg, LIDARFRAME_TYPE_ID, sizeof(LidarFrame), "LidarFrame")
        : nullptr;
    if (!lidar || !std::isfinite(lidar->x) || !std::isfinite(lidar->y) ||
        !std::isfinite(lidar->z)) {
        g.invalid_input_count++;
        return;
    }
    g.lidar_ts_us = clock_now_monotonic_wall_us();
    g.has_lidar_ts = true;
    message_buffer_push(g.lidar_buf, msg);
}

static void on_gps(const Message* msg, void* user_data) {
    (void)user_data;
    const GpsData* gps = msg ? (const GpsData*)
        _msg_cast_impl(msg, GPSDATA_TYPE_ID, sizeof(GpsData), "GpsData")
        : nullptr;
    /* 只验内容本身（有限+物理量程），与融合速度的 plausible 互校在
     * 主路径做（需要 fused_v 上下文）；量程外/NaN 帧不刷活 gps 龄期。 */
    if (!gps ||
        !fusion_gps_observation_plausible((double)gps->speed_mps, 0.0, 0) ||
        !fusion_gps_heading_plausible((double)gps->heading_deg)) {
        g.invalid_input_count++;
        return;
    }
    g.gps_ts_us = clock_now_monotonic_wall_us();
    g.has_gps_ts = true;
    message_buffer_push(g.gps_buf, msg);
}

static void on_pose(const Message* msg, void* user_data) {
    (void)user_data;
    const Pose2D* pose = msg ? (const Pose2D*)
        _msg_cast_impl(msg, POSE2D_TYPE_ID, sizeof(Pose2D), "Pose2D")
        : nullptr;
    /* converged=false 是诚实内容（刷新龄期、pose_usable=false）；
     * 非有限/负协方差是坏帧，不刷活。 */
    if (!pose || !std::isfinite(pose->x) || !std::isfinite(pose->y) ||
        !std::isfinite(pose->heading) ||
        !std::isfinite(pose->cov_xx) || !std::isfinite(pose->cov_yy) ||
        !std::isfinite(pose->cov_hh) ||
        pose->cov_xx < 0.0f || pose->cov_yy < 0.0f || pose->cov_hh < 0.0f) {
        g.invalid_input_count++;
        return;
    }
    g.pose_ts_us = clock_now_monotonic_wall_us();
    g.has_pose_ts = true;
    if (g.pose_buf) message_buffer_push(g.pose_buf, msg);
}

/* 源龄期（ms）：<0 = 从未到达。与 localization_integrity 的陈旧阈值同口径。 */
static double src_age_ms(bool has, uint64_t ts_us, uint64_t now_us) {
    if (!has) return -1.0;
    return (now_us >= ts_us) ? (double)(now_us - ts_us) / 1000.0 : 0.0;
}
static bool src_fresh(bool has, uint64_t ts_us, uint64_t now_us) {
    const double age = src_age_ms(has, ts_us, now_us);
    return age >= 0.0 && age <= LOC_SOURCE_STALE_MS;
}
/* pose 可作位置源：新鲜 + converged + 有限 + cov 达标。四者缺一即不可用，
 * 旧实现只看 converged 且 cov 不合格时静默两边都不走。 */
static bool pose_usable(const Pose2D* pose, bool fresh) {
    if (!pose || !fresh || !pose->converged) return false;
    if (!std::isfinite(pose->x) || !std::isfinite(pose->y) ||
        !std::isfinite(pose->heading)) return false;
    const double cov = (double)pose->cov_xx + (double)pose->cov_yy;
    return std::isfinite(cov) && cov >= 0.0 && cov < LOC_POSE_COV_TRACE_MAX;
}

/* ── 完整性组装单源（⑫ R2 架构席 H3）──────────────────────────
 * 三条发布路径（all-lost / pose-gps 降级 / 主路径）共用这一份组装+
 * 判定+降级驱动+发布字段。此前三份复制已漂移（all-lost 硬编码
 * pose_usable=false、gated/cov 组装三遍）；口径再改只改这里。 */
static LocalizationIntegrity assemble_loc_integrity(
        EkfFusion* ekf, uint64_t now_us, bool pose_usable_flag,
        bool input_invalid,
        bool has_speed_check, bool speed_ok,
        bool has_heading_check, bool heading_ok) {
    LocalizationIntegrity loc;
    memset(&loc, 0, sizeof(loc));
    loc.gps_age_ms   = src_age_ms(g.has_gps_ts, g.gps_ts_us, now_us);
    loc.lidar_age_ms = src_age_ms(g.has_lidar_ts, g.lidar_ts_us, now_us);
    loc.pose_usable  = pose_usable_flag;
    loc.input_invalid = input_invalid;
    loc.has_speed_check = has_speed_check;
    loc.speed_ok = speed_ok;
    loc.has_heading_check = has_heading_check;
    loc.heading_ok = heading_ok;
    /* gated 占比走 10s 滑动窗，不用全生命周期累计（会被历史稀释） */
    double gated_ratio = 0.0;
    if (loc_gated_window_ratio(&g.gated_window, now_us,
                               ekf->update_count, ekf->gated_count,
                               &gated_ratio)) {
        loc.has_gated_ratio = true;
        loc.gated_ratio = gated_ratio;
    }
    double tr = 0.0;
    for (int i = 0; i < 5; i++) tr += ekf->P[i * 5 + i];
    loc.has_cov_trace = true;
    loc.cov_trace = tr;
    localization_assess(&loc);
    return loc;
}

/* 去抖驱动单源（波6语义合并）：组装/判定取 ⑫ assemble_loc_integrity
 * （gated 10s 滑动窗、pose/input/speed/heading 面），升级/恢复裁决取
 * ③ loc_degrade_assess 墙钟 dwell 状态机（稀疏评估非对称、健康闪烁
 * 不清计时、恢复迟滞且只清自己 localization 原因）——⑫ 旧
 * tick_dt 累计 + degrade_clear() 无条件清已删（③ 无此 API，清心跳表
 * 会让死节点永不超时）。indoor 豁免按 ⑫ 收窄到零：GPS 单丢本身不
 * critical，indoor 下仍 critical 必是 mismatch/gated/cov/位置源丢，
 * 不许豁免成假健康，故 indoor_slam_healthy 恒 false。 */
static void drive_loc_degrade(const LocalizationIntegrity& loc,
                              double tick_dt_s) {
    (void)tick_dt_s;  /* 墙钟 dwell 不按 tick 累计，稀疏评估不丢计时 */
    loc_degrade_assess(loc.critical, false);
    g.last_loc_critical = loc.critical;
}

/* loc_* 发布字段单源（loc_mode 因路径而异，由调用方另加） */
static void add_loc_fields(cJSON* root, const LocalizationIntegrity& loc,
                           uint64_t tick_now_us) {
    cJSON_AddBoolToObject(root, "loc_trustworthy", loc.trustworthy);
    cJSON_AddBoolToObject(root, "loc_critical", loc.critical);
    cJSON_AddNumberToObject(root, "gps_age_ms", loc.gps_age_ms);
    cJSON_AddNumberToObject(root, "lidar_age_ms", loc.lidar_age_ms);
    cJSON_AddNumberToObject(root, "pose_age_ms",
        src_age_ms(g.has_pose_ts, g.pose_ts_us, tick_now_us));
    cJSON_AddNumberToObject(root, "invalid_input_count",
        (double)g.invalid_input_count);
    cJSON_AddNumberToObject(root, "gated_count", (double)g.ekf.gated_count);
    /* gated_ratio 缺席 = 窗内观测不足弃权（loc_reasons 含
     * gated_ratio_abstain），消费方不得按 0 读；known 字段显式钉死 */
    cJSON_AddBoolToObject(root, "gated_ratio_known", loc.has_gated_ratio);
    if (loc.has_gated_ratio)
        cJSON_AddNumberToObject(root, "gated_ratio", loc.gated_ratio);
    cJSON* arr = cJSON_AddArrayToObject(root, "loc_reasons");
    for (int i = 0; i < loc.reason_count; i++)
        cJSON_AddItemToArray(arr, cJSON_CreateString(loc.reasons[i]));
}

/* ── 协程任务 ────────────────────────────────────────────────── */

static ClockLockstepSlot g_lockstep = {-1, 0};

class FusionTask : public CoroutineTask {
public:
    FusionTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport,
                    MessageBuffer* lidar_buf, MessageBuffer* gps_buf,
                    MessageBuffer* pose_buf,
                    EkfFusion* ekf, LatencyTracker* lat_tracker) {
        transport_ = transport;
        lidar_buf_ = lidar_buf;
        gps_buf_ = gps_buf;
        pose_buf_ = pose_buf;
        ekf_ = ekf;
        lat_tracker_ = lat_tracker;
    }

protected:
    Task run() override {
        LOG_INFO("fusion", "FlowCoro fusion started (thread-pool resume)");

        /* BusQueueBridge 常驻订阅，替代 select_for 每次循环反复注册/退订 */
        BusQueueBridge fusion_bridge(bus(), {"sensor/lidar", "sensor/gps", "sensor/pose"});

        while (!should_stop()) {
            /* recv_any_for: 100ms 超时作 watchdog，防止 lidar 停发时协程卡死 */
            if (!clock_lockstep_sync(&g_lockstep, 100)) {
                LOG_ERROR("fusion", "lock-step sync failed — explicit stop, not running unsynchronized");
                break;
            }
            (void)co_await fusion_bridge.recv_any_for(100000);
            if (should_stop()) break;

            /* §11.2: heartbeat 上报 — monitor_node 的 degrade_supervisor_tick 据此检测超时 */
            degrade_supervisor_record_heartbeat("fusion_node", (int64_t)(clock_now_monotonic_wall_us() / 1000));

            const uint64_t tick_now_us = clock_now_monotonic_wall_us();
            /* 本拍真实 dt（去抖累计用），钳到 [0, 0.5]s 防停顿后一拍跳满 */
            double tick_dt_s = 0.05;
            if (g.last_tick_wall_us != 0 && tick_now_us > g.last_tick_wall_us) {
                tick_dt_s = (double)(tick_now_us - g.last_tick_wall_us) / 1e6;
                if (tick_dt_s > 0.5) tick_dt_s = 0.5;
            }
            g.last_tick_wall_us = tick_now_us;
            const bool lidar_fresh = src_fresh(g.has_lidar_ts, g.lidar_ts_us, tick_now_us);
            const bool gps_fresh   = src_fresh(g.has_gps_ts, g.gps_ts_us, tick_now_us);
            const bool pose_fresh  = src_fresh(g.has_pose_ts, g.pose_ts_us, tick_now_us);

            /* latest 无过期：lidar 到过一帧就永远非空。运行中停发必须按
             * 陈旧处理进降级分支，否则双源全丢时 !new_lidar && !new_gps
             * 在完整性评估前短路，永不降级、永不发布（⑫ 深挖 #1）。 */
            const Message* lidar_msg = lidar_fresh
                ? message_buffer_latest(lidar_buf_) : nullptr;

            /* 无 LidarFrame 时不能静默跳过。
             * 真车配置（pipeline_car.json）里 lidar_driver 发的是
             * perception/obstacles 上的 ObstacleList，enable 默认 0，
             * 没有任何进程往 sensor/lidar 发 LidarFrame。旧实现在此
             * `continue`，导致 fusion/localization 永不发布 —— 节点不报错、
             * 下游一直等，是最贵的失败形态。
             * 现在降级为纯预测：无位置量测，只靠 GPS 速度/航向维持状态，
             * 并周期性告警，让沉默的失败变成可见的失败。
             * 代价见 docs/book/14_sensor_fusion.md「三个分支」一节。 */
            if (!lidar_msg) {
                const Message* pose_only = (pose_fresh && pose_buf_)
                    ? message_buffer_latest(pose_buf_) : nullptr;
                const Message* gps_only  = gps_fresh
                    ? message_buffer_latest(gps_buf_) : nullptr;
                const Pose2D* pose_only_p = pose_only ? (const Pose2D*)
                    _msg_cast_impl(pose_only, POSE2D_TYPE_ID, sizeof(Pose2D), "Pose2D")
                    : nullptr;
                const bool pose_only_usable = pose_usable(pose_only_p, pose_fresh);
                /* L3-P2：**所有源都停发**时不能静默 continue —— 那会让
                 * fusion/localization 彻底停发，下游只看到"定位没了"却拿不到
                 * "为什么没的"，本节点自己的输入丢失在遥测里完全不可见。
                 * 这正是上面那段注释警告的"最贵的失败形态"，但旧代码只在
                 * "无 lidar 但有 gps/pose"这条路上兑现了，全丢这条路漏了。
                 * 现在：全丢也照常发一帧，用定位完整性字段如实报
                 * all_sources_lost，并驱动 DEGRADE_REASON_LOCALIZATION。
                 * 仍做 predict 推进（纯惯性递推），保持状态连续。 */
                if (!pose_only && !gps_only) {
                    predict_to(ekf_, tick_now_us);
                    const LocalizationIntegrity loc = assemble_loc_integrity(
                        ekf_, clock_now_monotonic_wall_us(),
                        pose_only_usable, false,
                        false, false, false, false);
                    drive_loc_degrade(loc, tick_dt_s);

                    double x0, y0, v0, h0, yr0, d0[5];
                    ekf_fusion_get_state(ekf_, &x0, &y0, &v0, &h0, &yr0);
                    if (!std::isfinite(x0) || !std::isfinite(y0) ||
                        !std::isfinite(v0) || !std::isfinite(h0)) {
                        ekf_fusion_reset(ekf_, g.fused_x, g.fused_y);
                        ekf_fusion_get_state(ekf_, &x0, &y0, &v0, &h0, &yr0);
                    }
                    ekf_fusion_get_covariance_diag(ekf_, d0);
                    g.last_publish_wall_us = tick_now_us;
                    cJSON* nroot = cJSON_CreateObject();
                    cJSON_AddNumberToObject(nroot, "x", x0);
                    cJSON_AddNumberToObject(nroot, "y", y0);
                    cJSON_AddNumberToObject(nroot, "v", v0);
                    cJSON_AddNumberToObject(nroot, "heading", h0);
                    cJSON_AddNumberToObject(nroot, "yaw_rate", yr0);
                    cJSON_AddNumberToObject(nroot, "z", g.fused_z);
                    cJSON_AddNumberToObject(nroot, "grade", g.fused_grade);
                    cJSON_AddNumberToObject(nroot, "cov_xx", d0[0]);
                    cJSON_AddNumberToObject(nroot, "cov_yy", d0[1]);
                    cJSON_AddNumberToObject(nroot, "cov_vv", d0[2]);
                    cJSON_AddNumberToObject(nroot, "cov_hh", d0[3]);
                    cJSON_AddNumberToObject(nroot, "cov_yyaw", d0[4]);
                    cJSON_AddNumberToObject(nroot, "innovation", ekf_->last_innovation);
                    cJSON_AddBoolToObject(nroot, "diverged", ekf_->diverged != 0);
                    cJSON_AddBoolToObject(nroot, "degraded_no_lidar", 1);
                    add_loc_fields(nroot, loc, tick_now_us);
                    cJSON_AddStringToObject(nroot, "loc_mode", "SLAM_INDOOR");
                    cJSON_AddNumberToObject(nroot, "timestamp_us", (double)clock_now_us());
                    char* njson = cJSON_PrintUnformatted(nroot);
                    transport_publish(transport_, "fusion/localization",
                                      (const uint8_t*)njson, (uint32_t)strlen(njson) + 1);
                    free(njson);
                    cJSON_Delete(nroot);

                    if (g.fused_count % 50 == 0) {
                        LOG_WARN("fusion",
                                 "ALL localization sources silent (gps=%d lidar=%d) — "
                                 "publishing all_sources_lost at L2", g.has_gps_ts ? 1 : 0,
                                 g.has_lidar_ts ? 1 : 0);
                    }
                    continue;
                }

                if (g.fused_count % 50 == 0) {
                    LOG_WARN("fusion",
                             "no LidarFrame on sensor/lidar — degraded to "
                             "predict-only (pose=%d gps=%d); check the pipeline "
                             "publishes LidarFrame, or localization will be "
                             "drift-only", pose_only ? 1 : 0, gps_only ? 1 : 0);
                }

                predict_to(ekf_, tick_now_us);

                /* pose 真消费：可用 pose 作位置量测喂 EKF（旧实现只做存在性
                 * 判断，「SLAM 接管」是假的）。按消息时间戳去重，同一帧不重复喂。 */
                if (pose_only_usable && pose_only &&
                    (!g.has_last_pose_applied_ts ||
                     pose_only->timestamp_us != g.last_pose_applied_ts_us)) {
                    g.has_last_pose_applied_ts = true;
                    g.last_pose_applied_ts_us = pose_only->timestamp_us;
                    ekf_fusion_update_lidar(ekf_, (double)pose_only_p->x,
                                            (double)pose_only_p->y, nullptr);
                }
                /* GPS 去重 + plausible 门（含航向有限性）：旧实现同一帧旧 GPS
                 * 每 100ms 重复喂 EKF 且无门控。 */
                if (gps_only &&
                    (!g.has_last_gps_applied_ts ||
                     gps_only->timestamp_us != g.last_gps_applied_ts_us)) {
                    const GpsData* gps = (const GpsData*)
                        _msg_cast_impl(gps_only, GPSDATA_TYPE_ID, sizeof(GpsData), "GpsData");
                    if (gps) {
                        g.has_last_gps_applied_ts = true;
                        g.last_gps_applied_ts_us = gps_only->timestamp_us;
                        if (fusion_gps_observation_plausible(
                                (double)gps->speed_mps, g.fused_v,
                                g.fused_count >= 5 ? 1 : 0) &&
                            fusion_gps_heading_plausible((double)gps->heading_deg)) {
                            ekf_fusion_update_gps(ekf_, (double)gps->speed_mps,
                                                  (double)gps->heading_deg * M_PI / 180.0,
                                                  nullptr);
                        } else {
                            g.invalid_input_count++;
                        }
                    }
                }

                double x, y, v, h, yr, diag[5];
                ekf_fusion_get_state(ekf_, &x, &y, &v, &h, &yr);
                const bool deg_diverged = ekf_->diverged != 0 ||
                    !std::isfinite(x) || !std::isfinite(y) ||
                    !std::isfinite(v) || !std::isfinite(h);
                if (deg_diverged) {
                    ekf_fusion_reset(ekf_, g.fused_x, g.fused_y);
                    ekf_fusion_get_state(ekf_, &x, &y, &v, &h, &yr);
                }
                ekf_fusion_get_covariance_diag(ekf_, diag);
                g.fused_x = x; g.fused_y = y; g.fused_v = v;
                g.fused_heading = h; g.fused_yaw_rate = yr;
                g.fused_count++;

                if (v < 0.0 || v > 50.0) {
                    v = (v < 0.0) ? 0.0 : 50.0;
                    ekf_->x[2] = v;
                }

                cJSON* proot = cJSON_CreateObject();
                cJSON_AddNumberToObject(proot, "x", x);
                cJSON_AddNumberToObject(proot, "y", y);
                cJSON_AddNumberToObject(proot, "v", v);
                cJSON_AddNumberToObject(proot, "heading", h);
                cJSON_AddNumberToObject(proot, "yaw_rate", yr);
                cJSON_AddNumberToObject(proot, "z", g.fused_z);
                cJSON_AddNumberToObject(proot, "grade", g.fused_grade);
                cJSON_AddNumberToObject(proot, "cov_xx", diag[0]);
                cJSON_AddNumberToObject(proot, "cov_yy", diag[1]);
                cJSON_AddNumberToObject(proot, "cov_vv", diag[2]);
                cJSON_AddNumberToObject(proot, "cov_hh", diag[3]);
                cJSON_AddNumberToObject(proot, "cov_yyaw", diag[4]);
                cJSON_AddNumberToObject(proot, "innovation", ekf_->last_innovation);
                cJSON_AddBoolToObject(proot, "diverged", deg_diverged);
                /* 显式标记降级，下游能区分「有位姿的定位」和「漂着的定位」 */
                cJSON_AddBoolToObject(proot, "degraded_no_lidar", 1);
                /* L3-P2：本降级分支也必须带定位完整性字段。
                 * fusion/localization 有**两个**发布点（正常路径 + 本无-lidar
                 * 降级路径）；只给正常路径加 loc_* 会让"真车配 lidar_driver 未
                 * 使能"这类场景的完整性在遥测里缺席 —— 与上一轮 control 的
                 * DATA_TIMEOUT fallback 漏发 debug 是同一类缺陷。 */
                {
                    /* 降级分支同样组装+驱动（旧实现评估了却不驱动，
                     * lidar 单丢永远不降级——r157 假覆盖的根源之一） */
                    const LocalizationIntegrity _loc = assemble_loc_integrity(
                        ekf_, clock_now_monotonic_wall_us(),
                        pose_only_usable, false,
                        false, false, false, false);
                    drive_loc_degrade(_loc, tick_dt_s);
                    g.last_publish_wall_us = tick_now_us;
                    add_loc_fields(proot, _loc, tick_now_us);
                    cJSON_AddStringToObject(proot, "loc_mode",
                        gps_only ? "GNSS_FUSION" : "SLAM_INDOOR");
                }
                if (gps_only) {
                    const GpsData* g2 = (const GpsData*)
                        _msg_cast_impl(gps_only, GPSDATA_TYPE_ID, sizeof(GpsData), "GpsData");
                    if (g2) {
                        cJSON_AddNumberToObject(proot, "raw_speed", (double)g2->speed_mps);
                        cJSON_AddNumberToObject(proot, "world_lat", g2->latitude);
                        cJSON_AddNumberToObject(proot, "world_lon", g2->longitude);
                    }
                }
                cJSON_AddNumberToObject(proot, "timestamp_us", (double)clock_now_us());

                char* pjson = cJSON_PrintUnformatted(proot);
                transport_publish(transport_, "fusion/localization",
                                  (const uint8_t*)pjson, (uint32_t)strlen(pjson) + 1);
                free(pjson);
                cJSON_Delete(proot);
                continue;
            }

            uint64_t ref_ts = lidar_msg->timestamp_us;

            /* 时间对齐: 找最近 GPS (120ms 窗口，覆盖 10Hz GPS) + 最近 Pose2D (100ms 窗口) */
            const Message* gps_msg  = message_buffer_find_nearest(gps_buf_,  ref_ts, 120000);
            const Message* pose_msg = pose_buf_ ? message_buffer_find_nearest(pose_buf_, ref_ts, 100000) : nullptr;

            /* 类型安全访问 (C 宏版 msg_cast，与原 fusion_node.c 一致) */
            const LidarFrame* lidar = (const LidarFrame*)
                _msg_cast_impl(lidar_msg, LIDARFRAME_TYPE_ID, sizeof(LidarFrame), "LidarFrame");
            const GpsData* gps = gps_msg ? (const GpsData*)
                _msg_cast_impl(gps_msg, GPSDATA_TYPE_ID, sizeof(GpsData), "GpsData") : nullptr;
            const Pose2D* pose = pose_msg ? (const Pose2D*)
                _msg_cast_impl(pose_msg, POSE2D_TYPE_ID, sizeof(Pose2D), "Pose2D") : nullptr;
            if (!lidar) continue;

            const bool new_lidar = !g.has_last_lidar_ref_ts || (ref_ts != g.last_lidar_ref_ts_us);
            const bool new_gps   = (gps != nullptr) &&
                (!g.has_last_gps_applied_ts || (gps_msg->timestamp_us != g.last_gps_applied_ts_us));
            /* 同一 lidar 帧已被 gps/pose 唤醒重入且无新 gps 时，跳过重复 predict/update */
            if (!new_lidar && !new_gps) continue;

            if (g.fused_count == 0 && !pose &&
                std::isfinite(lidar->x) && std::isfinite(lidar->y)) {
                /* 首帧用实际 LiDAR 位置锚定 EKF 初值（兼容 B1 车位等任意非零起点，零速起步） */
                ekf_fusion_reset(ekf_, (double)lidar->x, (double)lidar->y);
                ekf_->x[2] = 0.0;
            }

            double pos_used_x = g.fused_x, pos_used_y = g.fused_y;  /* 重置种子默认：最后融合位置 */
            if (new_lidar) {
                g.has_last_lidar_ref_ts = true;
                g.last_lidar_ref_ts_us = ref_ts;

                /* ── EKF 预测：按 lidar 消息时间戳差变步长，
                 * 帧合并时一步推满实际流逝时间 ── */
                predict_to(ekf_, ref_ts);

                /* ── 位置更新 ──
                 * 真车模式: lidar->x/y 是障碍物点云的某个点（非自车），跳过；
                 *   此时优先用 SLAM Pose2D 的位置（cov 收敛时）。
                 * 仿真模式: lidar->x/y 是自车真值，照常用。
                 * 简化判定: 若有 Pose2D 且 converged，用 Pose2D 覆盖 LiDAR 位置。
                 *
                 * A4 修复：不要把状态估计当观测喂回；全维 pose 与 GPS heading
                 * 更新互斥（同周期二选一），避免 heading 被更新两次导致 cov_hh
                 * 塌太快、滤波器过自信。 */
                if (pose_usable(pose, pose_fresh)) {
                    /* 只用 SLAM 位置；速度/航向交给 GPS（如有）或 predict 传播 */
                    pos_used_x = pose->x; pos_used_y = pose->y;
                    ekf_fusion_update_lidar(ekf_, (double)pose->x, (double)pose->y, nullptr);
                } else if (std::isfinite(lidar->x) && std::isfinite(lidar->y)) {
                    /* pose 不可用（未收敛/cov 超限/NaN/陈旧）回退 LiDAR 位置，
                     * 旧实现此时两边都不走、本拍无位置量测且无标记。 */
                    pos_used_x = lidar->x; pos_used_y = lidar->y;
                    ekf_fusion_update_lidar(ekf_, (double)lidar->x, (double)lidar->y, nullptr);
                } else {
                    g.invalid_input_count++;
                }
            }

            const uint64_t fusion_now_us = clock_now_monotonic_wall_us();
            const bool gps_stale = (!g.has_gps_ts) ||
                (fusion_now_us > g.gps_ts_us && (fusion_now_us - g.gps_ts_us) > (uint64_t)(LOC_SOURCE_STALE_MS * 1000.0));
            const bool slam_indoor = (lidar->z < -1.5f) || (!gps && gps_stale);

            /* ── GPS 速度/航向更新（室内 GNSS 拒止时退化为 LiDAR 扫描匹配里程计） ── */
            if (new_gps) {
                g.has_last_gps_applied_ts = true;
                g.last_gps_applied_ts_us = gps_msg->timestamp_us;
                g.has_slam_anchor = false;
                if (fusion_gps_observation_plausible(
                        (double)gps->speed_mps, g.fused_v, g.fused_count >= 5 ? 1 : 0) &&
                    fusion_gps_heading_plausible((double)gps->heading_deg)) {
                    double heading_rad = (double)gps->heading_deg * M_PI / 180.0;
                    ekf_fusion_update_gps(ekf_, (double)gps->speed_mps, heading_rad, nullptr);
                } else if (g.fused_count % 10 == 0) {
                    LOG_WARN("fusion", "GPS outlier rejected: gps_v=%.2f fused_v=%.2f",
                             (double)gps->speed_mps, g.fused_v);
                }
            } else if (new_lidar && !gps && slam_indoor) {
                const double this_t = (double)fusion_now_us / 1e6;
                if (!g.has_slam_anchor || (this_t - g.slam_anchor_t) >= 1.5) {
                    g.slam_anchor_x = (double)lidar->x;
                    g.slam_anchor_y = (double)lidar->y;
                    g.slam_anchor_t = this_t;
                    g.has_slam_anchor = true;
                } else {
                    const double dt = this_t - g.slam_anchor_t;
                    const double dx = (double)lidar->x - g.slam_anchor_x;
                    const double dy = (double)lidar->y - g.slam_anchor_y;
                    const double dist = std::hypot(dx, dy);
                    /* 使用 >=1.5m 长基线差分估算航向与速度，抑制低速 50ms 激光噪声引发 ±30° 航向毛刺 */
                    if (dt >= 0.15 && dist >= 1.5) {
                        double raw_h = std::atan2(dy, dx);
                        double dh = raw_h - g.fused_heading;
                        while (dh >  M_PI) dh -= 2.0 * M_PI;
                        while (dh < -M_PI) dh += 2.0 * M_PI;
                        if (std::fabs(dh) <= 0.35) {
                            double slam_v = std::min(dist / dt, 15.0);
                            ekf_fusion_update_gps(ekf_, slam_v, raw_h, nullptr);
                        }
                        g.slam_anchor_x = (double)lidar->x;
                        g.slam_anchor_y = (double)lidar->y;
                        g.slam_anchor_t = this_t;
                    }
                }
            }

            /* 读取融合结果 */
            double x, y, v, h, yr, diag[5];
            ekf_fusion_get_state(ekf_, &x, &y, &v, &h, &yr);
            ekf_fusion_get_covariance_diag(ekf_, diag);

            g.fused_x = x; g.fused_y = y; g.fused_v = v;
            g.fused_heading = h; g.fused_yaw_rate = yr;
            g.fused_count++;

            /* 速度 sanity check：EKF 在收敛期（updates_since_reset<100）跳过 χ² gating，
             * 异常 GPS 速度观测会直接注入状态向量导致速度尖峰（实测 spd=71.7，
             * 实际速度仅 2-3 m/s）。下游 control 收到尖峰后触发 ROAD_GUARD 刹车。
             * 限幅到合理范围 [0, 50] m/s（180 km/h，远超场景限速 22 m/s）。 */
            if (v < 0.0 || v > 50.0) {
                /* 驻停期间零均值 GPS 速度噪声引起的微小负值静默归零，仅真正异常尖峰告警 */
                if (v < -0.5 || v > 50.0) {
                    LOG_WARN("fusion", "EKF speed outlier: v=%.1f clamped (was %.1f)",
                             v, g.fused_v);
                }
                v = (v < 0.0) ? 0.0 : 50.0;
                ekf_->x[2] = v;  /* 同步修正 EKF 状态 */
            }

            /* EKF 发散恢复：一旦置位立即重锚定。发布面必须用重置后状态 +
             * 如实 diverged=true（旧实现发重置前 NaN 坐标 + diverged=false
             * + 重置后小协方差，假可信）。 */
            const bool was_diverged = ekf_->diverged != 0 ||
                !std::isfinite(x) || !std::isfinite(y) ||
                !std::isfinite(v) || !std::isfinite(h);
            if (was_diverged) {
                /* 重锚是恢复动作必须显式可见：带 gated 总量与分通道
                 * 连拒计数，区分 χ² 门锁死（pos 连拒超上限）与协方差
                 * 发散。旧实现 %10 限频可能把唯一一次重锚日志吞掉。 */
                LOG_WARN("fusion",
                         "EKF diverged (trace=%.0f gated=%d chi2_pos=%d chi2_gps=%d) — resetting to (%.1f,%.1f)",
                         diag[0]+diag[1], ekf_->gated_count,
                         ekf_->chi2_fail_pos_count,
                         ekf_->chi2_fail_gps_count,
                         pos_used_x, pos_used_y);
                ekf_fusion_reset(ekf_, pos_used_x, pos_used_y);
                ekf_fusion_get_state(ekf_, &x, &y, &v, &h, &yr);
                ekf_fusion_get_covariance_diag(ekf_, diag);
                g.fused_x = x; g.fused_y = y; g.fused_v = v;
                g.fused_heading = h; g.fused_yaw_rate = yr;
            }

            /* ── L3-P2 定位完整性交叉校验 ──────────────────────────
             * 两个独立源互校：LiDAR 位置差分 → 速度/航向，与 GPS 的速度/航向比。
             * 任一源缺失时对应 check 返回 false（无法判定 ≠ 通过）。
             * 结果发布到 fusion/localization，并驱动此前**死代码**的
             * DEGRADE_REASON_LOCALIZATION（定义在 degrade_ladder.h 里但全仓
             * 无人 set）。去抖：连续不一致累计过阈值才升级，抗单帧噪声。 */
            const uint64_t now_us = clock_now_monotonic_wall_us();
            /* 互校只在新 lidar 帧评估，结论保持到下一帧新 lidar
             * （GPS-only 唤醒帧复用保持值，理由见 held_* 注释）。
             * 差分基线 = loc_history 里约 0.25~0.6s 前的样本，
             * dt = 两帧消息发布时间戳差——位移与 dt 必须对应
             * 同一时段，处理时刻间隔在负载抖动下与位移无关。 */
            bool has_speed_check = g.held_has_speed_check;
            bool speed_ok = g.held_speed_ok;
            bool has_heading_check = g.held_has_heading_check;
            bool heading_ok = g.held_heading_ok;
            if (new_lidar && lidar && std::isfinite(lidar->x) &&
                std::isfinite(lidar->y) && std::isfinite(lidar->z)) {
                loc_check_history_push(&g.loc_history, (double)lidar->x,
                                       (double)lidar->y, ref_ts);
                LocPosSample anchor;
                if (loc_check_history_anchor(&g.loc_history, ref_ts,
                                             &anchor)) {
                    const double dt =
                        (double)(ref_ts - anchor.ts_us) / 1e6;
                    bool sok = false, hok = false;
                    has_speed_check = localization_check_speed(
                        (double)lidar->x, (double)lidar->y,
                        anchor.x, anchor.y, dt,
                        gps ? (double)gps->speed_mps : NAN,
                        &sok, nullptr);
                    speed_ok = sok;
                    has_heading_check = localization_check_heading(
                        (double)lidar->x, (double)lidar->y,
                        anchor.x, anchor.y,
                        gps ? (double)gps->heading_deg * M_PI / 180.0
                            : NAN,
                        &hok, nullptr);
                    heading_ok = hok;
                } else {
                    /* 基线未攒满（启动/停顿恢复）：弃权显形，
                     * 不许拿相邻帧凑差分冒充互校证据。 */
                    has_speed_check = false;
                    has_heading_check = false;
                }
                g.held_has_speed_check = has_speed_check;
                g.held_speed_ok = speed_ok;
                g.held_has_heading_check = has_heading_check;
                g.held_heading_ok = heading_ok;

                /* M4/P3-1: propagate Z and estimate smoothed road grade */
                g.fused_z = (double)lidar->z;
                if (g.has_prev_lidar && g.has_prev_lidar_z) {
                    const double ds = hypot((double)lidar->x - g.prev_lidar_x,
                                            (double)lidar->y - g.prev_lidar_y);
                    if (ds > 0.25) {
                        const double raw_grade = atan2((double)lidar->z - g.prev_lidar_z, ds);
                        const double clamped = fmax(-0.35, fmin(0.35, raw_grade));
                        g.fused_grade = 0.7 * g.fused_grade + 0.3 * clamped;
                    }
                }
                g.prev_lidar_x = (double)lidar->x;
                g.prev_lidar_y = (double)lidar->y;
                g.prev_lidar_z = (double)lidar->z;
                g.has_prev_lidar = true;
                g.has_prev_lidar_z = true;
            }
            const LocalizationIntegrity loc = assemble_loc_integrity(
                ekf_, now_us,
                pose_usable(pose, pose_fresh),
                lidar && (!std::isfinite(lidar->x) ||
                          !std::isfinite(lidar->y)),
                has_speed_check, speed_ok,
                has_heading_check, heading_ok);
            /* indoor 豁免已收窄到零：GPS 单丢本身不 critical（assess
             * 口径），indoor 下仍 critical 的必是 mismatch/gated/cov/
             * 位置源丢，旧豁免把这些一并清掉是假健康。 */
            drive_loc_degrade(loc, tick_dt_s);

            /* ── 发布融合结果 (cJSON + 世界坐标) ── */
            cJSON* root = cJSON_CreateObject();
            cJSON_AddNumberToObject(root, "x", x);
            cJSON_AddNumberToObject(root, "y", y);
            cJSON_AddNumberToObject(root, "v", v);
            cJSON_AddNumberToObject(root, "heading", h);
            cJSON_AddNumberToObject(root, "yaw_rate", yr);
            cJSON_AddNumberToObject(root, "z", g.fused_z);
            cJSON_AddNumberToObject(root, "grade", g.fused_grade);
            cJSON_AddNumberToObject(root, "cov_xx", diag[0]);
            cJSON_AddNumberToObject(root, "cov_yy", diag[1]);
            cJSON_AddNumberToObject(root, "cov_vv", diag[2]);
            cJSON_AddNumberToObject(root, "cov_hh", diag[3]);
            cJSON_AddNumberToObject(root, "cov_yyaw", diag[4]);
            cJSON_AddNumberToObject(root, "innovation", ekf_->last_innovation);
            cJSON_AddBoolToObject(root, "diverged", was_diverged);
            /* L3-P2 定位完整性：供 monitor 透传 + 评估器/门禁断言。
             * trustworthy=false 表示定位结果不可用于驾驶（已去抖）。 */
            g.last_publish_wall_us = tick_now_us;
            add_loc_fields(root, loc, tick_now_us);
            cJSON_AddStringToObject(root, "loc_mode",
                slam_indoor ? "SLAM_INDOOR" : "GNSS_FUSION");
            /* raw sensor for debugging */
            if (lidar) {
                cJSON_AddNumberToObject(root, "raw_pos_x", lidar->x);
                cJSON_AddNumberToObject(root, "raw_pos_y", lidar->y);
            }
            if (gps) {
                cJSON_AddNumberToObject(root, "raw_speed", (double)gps->speed_mps);
                /* ── 世界坐标 (WGS84) ── */
                cJSON_AddNumberToObject(root, "world_lat", gps->latitude);
                cJSON_AddNumberToObject(root, "world_lon", gps->longitude);
            }
            cJSON_AddNumberToObject(root, "timestamp_us", (double)clock_now_us());

            char* json_str = cJSON_PrintUnformatted(root);
            transport_publish(transport_, "fusion/localization",
                              (const uint8_t*)json_str, (uint32_t)strlen(json_str) + 1);
            free(json_str);
            cJSON_Delete(root);

            if (g.fused_count % 50 == 0) {
                LOG_INFO("fusion", "#%u EKF:(%.1f,%.1f) v=%.1f hdg=%.1f° innov=%.2f gated=%llu gps=%d cov_h=%.4f cov_yh=%.4f",
                         g.fused_count, x, y, v, h * 180.0 / M_PI, ekf_->last_innovation,
                         (unsigned long long)ekf_->gated_count, gps ? 1 : 0, diag[3], ekf_->P[1*5 + 3]);
            }

            /* ── 延迟跟踪 + 上报 (每 20 帧) ── */
            if (gps_msg && gps_msg->timestamp_us > 0) {
                uint64_t wall = clock_now_monotonic_wall_us();
                if (wall > gps_msg->timestamp_us)
                    latency_tracker_record(lat_tracker_, wall - gps_msg->timestamp_us);
            }
            if (g.fused_count % 20 == 0) {
                LatencyStats ls = latency_tracker_stats(lat_tracker_);
                LatencyReport lr;
                lr.avg_us = (uint32_t)ls.avg_us;
                lr.p50_us = (uint32_t)ls.p50_us;
                lr.p99_us = (uint32_t)ls.p99_us;

                uint8_t lr_buf[32];
                size_t  lr_len = sizeof(lr_buf);
                LatencyReport_serialize(&lr, lr_buf, &lr_len);
                transport_publish(transport_, "fusion/latency",
                                  lr_buf, (uint32_t)lr_len);
            }
        }

        LOG_INFO("fusion", "FlowCoro fusion stopped (%u fused frames)", g.fused_count);
    }

private:
    Transport*     transport_;
    MessageBuffer* lidar_buf_;
    MessageBuffer* gps_buf_;
    MessageBuffer* pose_buf_;
    EkfFusion*     ekf_;
    LatencyTracker* lat_tracker_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 fusion_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(FusionTask, fusion)

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = { "sensor/lidar", "sensor/gps", "sensor/pose", nullptr };
static const char* s_outputs[] = { "fusion/localization", "fusion/latency", nullptr };

extern NodePlugin s_plugin;  /* 前向声明：定义在文件末尾，供 init/start 引用 */

static int fusion_init(MessageBus* bus, Transport* transport,
                       DiscoveryManager* discovery, Scheduler* scheduler,
                       const char* params_json) {
    /* params 契约（⑫ R8）：只认 frequency_hz 一键，表驱动校验单源。
     * 旧实现 (void)params_json 整面忽略——pipeline_car/manual/windows
     * 传的 frequency_hz 静默无效、拼错键/垃圾 JSON 同样无声，与
     * PF 静默默认同族。frequency_hz 真接线到 EKF dt（默认 20Hz
     * dt=0.05 与旧写死一致），不是校验完继续忽略。 */
    double frequency_hz = 20.0;
    {
        static const ParamSpec kSpecs[] = {
            {"frequency_hz", PARAM_DOUBLE, 0.1, 200.0, 0, 0, 0, NULL},
        };
        cJSON* root = NULL;
        if (params_contract_parse("fusion", params_json, kSpecs, 1,
                                  &root) != 0)
            return -1;
        if (root) {
            cJSON* j = cJSON_GetObjectItem(root, "frequency_hz");
            if (j) frequency_hz = j->valuedouble;
            cJSON_Delete(root);
        }
    }

    g.transport  = transport;
    g.discovery  = discovery;
    g.scheduler  = scheduler;
    g.fused_count = 0;
    g.init_wall_us = clock_now_monotonic_wall_us();
    g.last_publish_wall_us = 0;
    g.last_loc_critical = false;
    g.invalid_input_count = 0;
    g.has_gps_ts = g.has_lidar_ts = g.has_pose_ts = false;
    memset(&g.gated_window, 0, sizeof(g.gated_window));
    /* 跨 init 残留状态清零：同进程重初始化时旧基线窗/保持结论/
     * 去重时间戳会让首帧拿上一轮的位置差分、或把新帧误判
     * 已消费。loc_dwell 同理（旧不一致计时不许带进新一轮）。 */
    memset(&g.loc_history, 0, sizeof(g.loc_history));
    memset(&g.loc_dwell, 0, sizeof(g.loc_dwell));
    g.held_has_speed_check = g.held_has_heading_check = false;
    g.held_speed_ok = g.held_heading_ok = false;
    g.has_prev_lidar = g.has_prev_lidar_z = false;
    g.has_slam_anchor = false;
    g.has_last_lidar_ref_ts = false;
    g.has_last_gps_applied_ts = false;
    g.has_last_pose_applied_ts = false;
    g.has_last_predict_ts = false;
    g.nominal_dt_s = 1.0 / frequency_hz;

    /* EKF: dt=1/frequency_hz（默认 20Hz → 0.05s）, 初始状态 [0,0,5,0,0] */
    double x0[5] = {0.0, 0.0, 5.0, 0.0, 0.0};
    ekf_fusion_init(&g.ekf, 1.0 / frequency_hz, x0);

    /* 消息缓冲区 */
    g.lidar_buf = message_buffer_create("sensor/lidar", LIDARFRAME_TYPE_ID, 32, 5000000);
    g.gps_buf   = message_buffer_create("sensor/gps",   GPSDATA_TYPE_ID,    16, 5000000);
    g.pose_buf  = message_buffer_create("sensor/pose",  POSE2D_TYPE_ID,     16, 5000000);
    if (!g.lidar_buf || !g.gps_buf || !g.pose_buf) return -1;

    /* 延迟跟踪器 — 环形缓冲128样本 */
    memset(&g.lat_tracker, 0, sizeof(g.lat_tracker));

    /* 订阅输入 topics — 回调仅 push 到 buf，协程订阅负责唤醒 */
    transport_subscribe(transport, "sensor/lidar", on_lidar, nullptr);
    transport_subscribe(transport, "sensor/gps",   on_gps,   nullptr);
    transport_subscribe(transport, "sensor/pose",  on_pose,  nullptr);

    /* Discovery 广告 */
    discovery_advertise(discovery, "sensor/lidar", LIDARFRAME_TYPE_ID, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/gps",   GPSDATA_TYPE_ID,   CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "sensor/pose",  POSE2D_TYPE_ID,    CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "perception/tracked_objects", 0u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "fusion/localization", LOCALIZATION_TYPE_ID, CAP_FUSION | CAP_PUBLISHER, frequency_hz);
    discovery_advertise(discovery, "fusion/latency",      LATENCYREPORT_TYPE_ID, CAP_PUBLISHER, 2.0);

    /* 发布 topic 广告 */
    transport_advertise(transport, "fusion/localization", LOCALIZATION_TYPE_ID);
    transport_advertise(transport, "fusion/latency",      LATENCYREPORT_TYPE_ID);

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "fusion");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = fusion_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("fusion", "fusion_create failed");
        return -1;
    }
    g.task_wrapper->impl->set_params(transport,
                                     g.lidar_buf, g.gps_buf, g.pose_buf,
                                     &g.ekf, &g.lat_tracker);
    s_plugin.taskbase = fusion_get_base(g.task_wrapper);
    if (!clock_lockstep_init(&g_lockstep)) {
        LOG_ERROR("fusion", "lock-step register failed — refusing to run unsynchronized");
        return -1;
    }

    LOG_INFO("fusion", "initialized (FlowCoro, EKF 5D, LiDAR+GPS+SLAM tri-source, managed mode)");
    return 0;
}

static int fusion_start(void) {
    if (!g.task_wrapper) return -1;
    /* 托管模式：注册到调度器 + 派生工作线程 + 设置 choreo trigger */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("fusion", "node_start_managed failed: %d", rc);
    }
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("fusion", "started (managed mode)");
    return 0;
}

static void fusion_stop(void) {
    clock_lockstep_deinit(&g_lockstep);
    if (g.task_wrapper) {
        fusion_stop(&g.task_wrapper->base);  /* 宏生成：设 impl->set_stop() */
    }
}

static void fusion_cleanup(void) {
    /* 先销毁包装器（task_start 创建的线程在 execute 返回后自动退出，
     * fusion_destroy 会 delete impl + free 包装器内存） */
    if (g.task_wrapper) {
        fusion_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    s_plugin.taskbase = nullptr;
    if (g.lidar_buf) { message_buffer_destroy(g.lidar_buf); g.lidar_buf = nullptr; }
    if (g.gps_buf)   { message_buffer_destroy(g.gps_buf);   g.gps_buf   = nullptr; }
    if (g.pose_buf)  { message_buffer_destroy(g.pose_buf);  g.pose_buf  = nullptr; }
    LOG_INFO("fusion", "cleanup done");
}

static int fusion_health(void) {
    /* 真健康：最近 2s 内仍在发布且定位非 critical（启动宽限 5s，
     * 与 tracker/prediction/slam 同口径；旧实现无宽限，首帧前恒报病）。
     * 以发布时刻为准不用 fused_count：all-lost 分支照常发布降级帧
     * 但不增 fused_count。 */
    const uint64_t now = clock_now_monotonic_wall_us();
    if (g.last_publish_wall_us == 0) {
        return (g.init_wall_us && now - g.init_wall_us < 5000000ULL)
            ? 0 : 1;
    }
    if (now > g.last_publish_wall_us &&
        now - g.last_publish_wall_us > 2000000ULL) return 1;
    if (g.last_loc_critical) return 1;
    return 0;
}

/* ── 导出入口 ────────────────────────────────────────────────── */

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "fusion",
    "1.0.0",
    "EKF 5D sensor fusion (LiDAR + GPS + SLAM Pose2D) [FlowCoro, managed]",
    s_inputs,
    s_outputs,
    fusion_init,
    fusion_start,
    fusion_stop,
    fusion_cleanup,
    fusion_health,
    nullptr,  /* taskbase: 在 init() 中通过 fusion_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }
