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
#define LOC_HEADING_MIN_DISPLACEMENT_M 1.5  /* 航向互校最小位移：两端位置噪声
 * 各 ±0.15m，差分噪声 σ≈0.21m，位移 d 时航向噪声 σ≈atan(0.21/d)。
 * d=1.5m 时 σ≈8°，25° 容差约 3σ；d=0.32m（低速 0.8m/s×0.4s 基线）
 * 时 σ≈33°>容差，健康也会判 mismatch。旧门 0.2m 是相邻帧差分时代
 * 的速度代理（0.2m/50ms=4m/s 才判）；基线窗拉到 0.25~0.6s 后
 * 0.2m 只对应 0.3~0.8m/s，低速转弯段航向互校被噪声主导——
 * 2026-12-21 合并波 A/B 实锤 straight_road u-turn 段每趟 L2
 * localization_lost（base deg0/merge deg2）。位移不足显式弃权
 * （heading_check_abstain），不冒充通过；真不一致在位移够大时
 * 仍逐帧可检。 */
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
#define LOC_RECOVERY_DWELL_S           LOC_DISAGREE_DWELL_S  /* 恢复迟滞与升级去抖同源，改一处两边对称 */
#define LOC_DISAGREE_CLEAR_HEALTHY_S   0.2  /* 健康持续此久才清不一致计时：单帧健康闪烁不清（95% 占空比 critical + 50ms 健康闪烁不许永不升级） */
#define LOC_HEALTHY_MIN_OBSERVATIONS   4    /* 健康侧计数观测下限（清计时与恢复共用）：端点两观测跨度再长也不算持续健康（R6，与 degrade 健康窗同口径） */
#define LOC_HEALTHY_MIN_OBS_INTERVAL_US 33333 /* 相邻计数健康观测最小间隔 = CLEAR/(MIN-1)/2：50ms 稠密评估每次计数，毫秒簇集不计数 */
/* 交叉校验差分基线：速度/航向互校必须用约 0.25~0.6s 前的位置样本差分，
 * 不许用相邻帧。相邻帧差分有两重噪声放大（2026-12-20 l3_odd_exit_
 * timeout_mrm 偶发 L2 localization_lost 实锤）：
 *  1. 位置噪声 ±0.15m（能见度 80m 天气放大后）/ 帧间隔 50ms →
 *     差分速度噪声 σ≈2.4m/s，与 3m/s 容差同量级，巡航/减速段
 *     speed_mismatch 占空比高达一至二成，去抖 dwell 偶被攒满；
 *  2. dt 若取融合线程处理时刻间隔而非传感器发布时间戳间隔，
 *     负载下帧合并/突发处理让 dt 与位移不对应同一时段，驻停时
 *     也能算出几十 m/s 的幻影速度。
 * 基线拉到 >=0.25s 后差分速度噪声 σ≈0.5m/s、航向角噪声在
 * 3m/s 时 σ≈8°（容差 25°），真不一致（>3m/s 或 >35%、
 * 航向 >25°）仍逐帧可检，检测延迟只多一个基线窗。
 * 基线样本龄期 > MAX 说明中间有长停顿（样本不连续），此时
 * 弃权等新样本攒满基线，不许拿停顿前的旧位置硬差分。 */
#define LOC_CHECK_BASELINE_MIN_US    250000ULL  /* 0.25s */
#define LOC_CHECK_BASELINE_MAX_US    600000ULL  /* 0.6s */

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
 * 位移过小（<LOC_HEADING_MIN_DISPLACEMENT_M）时方向被位置噪声
 * 主导 → 返回 false（无法判定，显式弃权）。
 */
bool localization_check_heading(double lidar_x, double lidar_y,
                                double prev_x, double prev_y,
                                double other_heading_rad, bool* ok,
                                double* out_diff_rad);

/*
 * 交叉校验基线历史（调用方持有状态，本模块纯计算无全局状态）。
 * 只收传感器发布时间戳单调递增的有限位置样本；时间戳回退
 * （传感器重启/时钟源切换）整窗作废重攒，不许跨重启差分。
 * anchor = 最新一个龄期 >= LOC_CHECK_BASELINE_MIN_US 的样本；
 * 其龄期 > LOC_CHECK_BASELINE_MAX_US 或无此样本 → 返回 false
 * （弃权，无法判定 != 通过）。now_ts_us 与样本 ts_us 必须同源
 * （同为消息发布时间戳），混用处理时刻即重蹈幻影速度覆辙。
 */
typedef struct {
    double   x;
    double   y;
    uint64_t ts_us;
} LocPosSample;

#define LOC_CHECK_HISTORY_CAP 32  /* 20Hz 下覆盖 1.6s > 基线窗上限 */

typedef struct {
    LocPosSample buf[LOC_CHECK_HISTORY_CAP];
    int          head;   /* 下一写入槽 */
    int          count;  /* 有效样本数（<= CAP） */
} LocCheckHistory;       /* 须零初始化 */

void loc_check_history_push(LocCheckHistory* h, double x, double y,
                            uint64_t ts_us);
bool loc_check_history_anchor(const LocCheckHistory* h, uint64_t now_ts_us,
                              LocPosSample* out_anchor);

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

/*
 * 定位降级升级/恢复去抖状态机（fusion 主分支与全源丢失分支共用）。
 *
 * critical 持续 LOC_DISAGREE_DWELL_S → ESCALATE；非 critical（含
 * indoor 健康豁免）持续 LOC_RECOVERY_DWELL_S → RECOVER。调用方按
 * 返回动作 set_level / recover_reason，重复返回同动作无副作用放大
 * （记账同源只升不降、恢复不活跃返回 false）。
 *
 * 稀疏评估的非对称口径（R4，评审硬伤）：评估间隔超过
 * LOC_SOURCE_STALE_MS 时只重置健康计时、不重置不一致计时。健康侧
 * 重置是 fail-safe（持续健康须有观测密度）；升级侧同重置是
 * fail-open——融合环过载降到 <2Hz、critical 每 600ms 观测一次时
 * 不一致计时每次归零、永远攒不满 dwell，越卡越不降级。间隔本身
 * 不证明 critical 已消失，故不一致计时跨间隔保留。
 *
 * 语义明说（R5）：不一致计时是"首尾 critical 跨度"，不是"持续
 * critical 的连续证明"——两次瞬时 critical 中间隔着未观测期，
 * 跨度满 dwell 即升级（fail-safe 方向）。健康闪烁同理：单帧非
 * critical 不清不一致计时，健康须持续 LOC_DISAGREE_CLEAR_HEALTHY_S
 * 才清；critical 边缘抖动（900ms critical + 50ms 健康循环）照常
 * 升级。健康侧密度与 degrade 健康窗同口径（R6）：清不一致计时
 * 与恢复都须 LOC_HEALTHY_MIN_OBSERVATIONS 次计数健康观测且
 * 相邻计数间隔至少 LOC_HEALTHY_MIN_OBS_INTERVAL_US——健康端点
 * 两观测（中间未观测期可全是 critical）不清计时，0/500/1000ms
 * 三端点不恢复，窗首簇集攒数不算分布。恢复仍须健康持续
 * LOC_RECOVERY_DWELL_S（稀疏健康观测不累计）。
 *
 * now_us 契约：monotonic 墙钟微秒，须单调不倒退。倒退被守卫
 * 兜住（两计时跨度从倒退点重起、本次不动作），不许无符号下溢
 * 把健康时长算成巨大值瞬间恢复——误接仿真时钟的下限防护。
 */
typedef struct {
    uint64_t disagree_since_us;  /* 0 = 未在不一致计时 */
    uint64_t healthy_since_us;   /* 0 = 未在健康计时 */
    uint64_t last_assess_us;     /* 0 = 从未评估 */
    int      healthy_observations;   /* 本健康段计数观测数（R6 密度） */
    uint64_t healthy_last_obs_us;    /* 上次计数健康观测时刻 */
} LocDegradeDwell;  /* 须零初始化（fusion 静态实例与测试 memset 均满足） */

typedef enum {
    LOC_DWELL_NONE = 0,
    LOC_DWELL_ESCALATE,
    LOC_DWELL_RECOVER,
} LocDwellAction;

LocDwellAction loc_degrade_dwell_assess(LocDegradeDwell* dwell,
                                        bool critical,
                                        bool indoor_slam_healthy,
                                        uint64_t now_us);

#ifdef __cplusplus
}
#endif

#endif /* LOCALIZATION_INTEGRITY_H */
