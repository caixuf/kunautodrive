#ifndef LOCALIZATION_INTEGRITY_H
#define LOCALIZATION_INTEGRITY_H

/*
 * 定位完整性交叉校验 — L3-P2 冗余（方向六）。
 *
 * 为什么存在：融合节点有 GPS + LiDAR/SLAM 双源，但两者之间**没有互校** ——
 * 只有一个 `diverged` 单标志（χ² 连续失败 >10 或协方差 trace>1e9 才置位），
 * 而 `EkfFusion.gated_count` 被算出来却从未发布（源码注释自己写了
 * "fusion_node 应把它发布出去"），`DEGRADE_REASON_LOCALIZATION` 更是定义了
 * 却全仓无人 set 的死原因码。结果"定位还准不准"在遥测里完全不可见，
 * P2 的门禁无从断言。
 *
 * 判定规则与 `tools/localization_integrity_sim.py` 逐条对应（单一事实源，
 * 改一处必须同步另一处；Python 侧先跑通再移植）。
 *
 * 返回值语义（关键）：`LocalizationIntegrity.trustworthy` = **定位结果仍可用于
 * 驾驶**，而不是"零告警"。两源不对称：GPS 只给速度/航向、LiDAR/SLAM pose
 * 才给位置量测。GPS 陈旧而位置源新鲜 = 冗余生效，trustworthy 保持 1；
 * 位置源（lidar 且无可用 pose）陈旧 = 无位置量测、纯惯性漂移，即使 GPS
 * 还活着也 critical（fail-closed，2026-12-18 ⑫ 第一刀拍板口径，r157
 * lidar 单丢必须降级；若产品口径翻为冗余可信，改 assess 一处即可）。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 阈值（与 localization_integrity_sim.py 的 P 字典一致）── */
#define LOC_SOURCE_STALE_MS          500.0
#define LOC_SPEED_AGREE_TOL_MPS        3.0
#define LOC_SPEED_AGREE_REL            0.35
#define LOC_HEADING_AGREE_TOL_RAD      0.4363323129985824  /* 25 deg */
#define LOC_MIN_SPEED_FOR_CHECK_MPS    3.0
#define LOC_GATED_RATIO_MAX            0.50
#define LOC_COV_TRACE_MAX            100.0
/* SLAM pose 可作位置源的 cov_xx+cov_yy 上限。与 LOC_COV_TRACE_MAX 数值
 * 相同但量不同（pose 二维协方差和 vs EKF 五维 trace），分开命名防漂移：
 * 改一个不许顺手改另一个，调用方不许再写魔法数 100.0。 */
#define LOC_POSE_COV_TRACE_MAX       100.0
/* gated_ratio 滑动窗：只看最近 LOC_GATED_WINDOW_US 内的观测。
 * 全生命周期累计会被历史正常观测稀释——跑久了近期全 gated 也算不出
 * critical（⑫ R2 架构席 G2）。窗内观测数 < MIN 时无法判定
 * （has_gated_ratio=false），无法判定 != 通过。 */
#define LOC_GATED_WINDOW_US          10000000ULL  /* 10s */
#define LOC_GATED_WINDOW_BUCKET_US   500000ULL    /* 0.5s x 20 桶 */
#define LOC_GATED_WINDOW_BUCKETS     20
#define LOC_GATED_WINDOW_MIN_OBS     20
#define LOC_DISAGREE_DWELL_S           1.0

/* ── 原因码（稳定字符串，与 Python 侧 REASON_* 同名）── */
#define LOC_REASON_OK                "ok"
#define LOC_REASON_GPS_STALE         "gps_stale"
#define LOC_REASON_LIDAR_STALE       "lidar_stale"
#define LOC_REASON_ALL_SOURCES_LOST  "all_sources_lost"
#define LOC_REASON_SPEED_MISMATCH    "speed_mismatch"
#define LOC_REASON_HEADING_MISMATCH  "heading_mismatch"
#define LOC_REASON_FILTER_GATED      "filter_gated"
#define LOC_REASON_COVARIANCE_GROWN  "covariance_grown"
#define LOC_REASON_INVALID_INPUT     "invalid_input"
/* 弃权原因（非 critical）：两源都在但交叉校验无法判定（低速/位移过小/
 * 缺前帧），或 gated 窗内观测不足。弃权 != 通过——reasons 出现弃权码时
 * 不得再报 "ok"，消费方不得把 gated_ratio 字段缺席读成 0（假健康）。
 * trustworthy 不受弃权影响（定位仍可用，只是互校证据缺席，如实显形）。 */
#define LOC_REASON_SPEED_CHECK_ABSTAIN   "speed_check_abstain"
#define LOC_REASON_HEADING_CHECK_ABSTAIN "heading_check_abstain"
#define LOC_REASON_GATED_RATIO_ABSTAIN   "gated_ratio_abstain"
#define LOC_REASON_COVARIANCE_ABSTAIN    "covariance_abstain"

#define LOC_MAX_REASONS 11  /* 含 4 个弃权码，防截断丢 critical */

typedef struct {
    /* 输入：各源龄期（ms），<0 = 该源从未到达 */
    double gps_age_ms;
    double lidar_age_ms;
    /* 输入：SLAM pose 是否可作位置源（调用方判定：新鲜+converged+有限+
     * cov 达标，阈值 LOC_POSE_COV_TRACE_MAX）。默认 false（memset 安全），
     * 不填 = 无 pose 冗余。
     * 信任边界（明说）：converged/cov 是 pose 生产者自报字段，无身份绑定；
     * 任何能写 sensor/pose 的同机进程发 converged=true+小 cov 即可顶替
     * 位置源。本判定只保证「自报字段自洽且新鲜」，不保证生产者身份——
     * 身份绑定归跨机/总线认证面（④），不在本模块宣称内。 */
    bool   pose_usable;
    /* 输入：本拍收到非有限/非法量测（NaN 位置等）→ critical */
    bool   input_invalid;

    /* 输入：交叉校验的原始量（由调用方按需算好或留空） */
    bool   has_speed_check;
    bool   speed_ok;
    double lidar_speed_mps;
    double gps_speed_mps;

    bool   has_heading_check;
    bool   heading_ok;
    double heading_diff_rad;

    /* 输入：滤波器健康度。has_gated_ratio=false = 窗内观测不足弃权，
     * assess 报 gated_ratio_abstain（非 critical）；发布面 gated_ratio
     * 字段此时缺席，缺席 = 弃权，不得按 0 读。has_cov_trace=false 同理
     * 报 covariance_abstain。两弃权码只在至少一源可用时报（⑫ R4）：
     * 全源丢失时 critical 已定案，弃权只是噪声，与交叉弃权同口径。 */
    bool   has_gated_ratio;
    double gated_ratio;      /* 被 χ² 拒绝的观测占比 [0,1] */
    bool   has_cov_trace;
    double cov_trace;

    /* 输出 */
    bool   trustworthy;
    int    reason_count;
    const char* reasons[LOC_MAX_REASONS];
    bool   critical;         /* 是否有 critical 原因（→ 应触发本地化降级）*/
} LocalizationIntegrity;

/*
 * 交叉校验 ①：位置差分速度 vs 另一源速度。
 *
 * @return true = 已判定（*ok 有效）；false = 无法判定（任一侧缺失或速度过低）。
 *         无法判定**不等于通过** —— 与仓库 require 语义一致。
 * 低速时位置差分被噪声主导（|Δpos| 量化误差 /dt 被放大），故低于
 * LOC_MIN_SPEED_FOR_CHECK_MPS 时不判。
 */
bool localization_check_speed(double lidar_x, double lidar_y,
                              double prev_x, double prev_y, double dt,
                              double other_speed_mps, bool* ok,
                              double* out_lidar_speed);

/*
 * 交叉校验 ②：位置差分方向 vs 另一源航向。
 * 位移过小（<0.2m）时方向不可信 → 返回 false（无法判定）。
 */
bool localization_check_heading(double lidar_x, double lidar_y,
                                double prev_x, double prev_y,
                                double other_heading_rad, bool* ok,
                                double* out_diff_rad);

/*
 * 综合判定。fills *out（含 reasons 指针数组，指向上面的字符串常量，
 * 生命周期为静态，调用方无需释放）。
 */
void localization_assess(LocalizationIntegrity* out);

/*
 * gated 滑动窗记账（调用方持有状态，本函数纯计算无全局状态）。
 * 输入 EKF 累计 update_count/gated_count，本函数按增量入桶，
 * 输出窗内 gated 占比。首次调用只建基线（增量 0）。
 * @return true = 窗内观测数 >= LOC_GATED_WINDOW_MIN_OBS，*out_ratio 有效；
 *         false = 无法判定（调用方应置 has_gated_ratio=false）。
 */
typedef struct {
    uint64_t bucket_start_us;
    uint64_t total[LOC_GATED_WINDOW_BUCKETS];
    uint64_t gated[LOC_GATED_WINDOW_BUCKETS];
    int      idx;
    uint64_t last_total;
    uint64_t last_gated;
    bool     init;
} LocGatedWindow;

bool loc_gated_window_ratio(LocGatedWindow* w, uint64_t now_us,
                            uint64_t update_count, uint64_t gated_count,
                            double* out_ratio);

/*
 * 去抖：连续不一致累计 >= LOC_DISAGREE_DWELL_S 才升级为降级。
 * @param disagree_s 已累计的不一致时长（秒）
 */
bool localization_should_escalate(double disagree_s);

#ifdef __cplusplus
}
#endif

#endif /* LOCALIZATION_INTEGRITY_H */
