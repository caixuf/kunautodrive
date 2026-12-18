/*
 * 定位完整性交叉校验单测（L3-P2 冗余）。
 *
 * 覆盖三件事，与 tools/localization_integrity_sim.py 的 --run-all 逐条对应：
 *   1. 单源陈旧 = 冗余生效（trustworthy）但原因码如实上报；
 *   2. 两源全丢 / 两源不一致 / 滤波器被拒 → critical（应触发本地化降级）；
 *   3. 无法判定 ≠ 通过（缺源 / 低速时交叉校验一律 abstain）。
 */

#include "localization_integrity.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fail;

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); g_fail++; } \
} while (0)

static int has_reason(const LocalizationIntegrity* li, const char* r) {
    for (int i = 0; i < li->reason_count; i++)
        if (strcmp(li->reasons[i], r) == 0) return 1;
    return 0;
}

static LocalizationIntegrity fresh(void) {
    LocalizationIntegrity li;
    memset(&li, 0, sizeof(li));
    li.gps_age_ms = 20.0;
    li.lidar_age_ms = 20.0;
    return li;
}

static void test_healthy(void) {
    LocalizationIntegrity li = fresh();
    li.has_speed_check = true;   li.speed_ok = true;
    li.has_heading_check = true; li.heading_ok = true;
    li.has_gated_ratio = true;   li.gated_ratio = 0.0;
    li.has_cov_trace = true;     li.cov_trace = 1.0;
    localization_assess(&li);
    CHECK(li.trustworthy, "healthy state must stay trustworthy");
    CHECK(!li.critical, "healthy state must not be critical");
    CHECK(has_reason(&li, LOC_REASON_OK), "healthy state reports ok");
}

static void test_single_source_loss_is_redundancy_not_failure(void) {
    /* GPS 丢、LiDAR 在：冗余正在生效 → 仍可信，但必须报 gps_stale */
    LocalizationIntegrity li = fresh();
    li.gps_age_ms = 5000.0;
    localization_assess(&li);
    CHECK(li.trustworthy, "GPS loss with LiDAR alive must stay trustworthy");
    CHECK(!li.critical, "single-source loss must not be critical");
    CHECK(has_reason(&li, LOC_REASON_GPS_STALE), "must report gps_stale");
    CHECK(!has_reason(&li, LOC_REASON_ALL_SOURCES_LOST),
          "GPS loss alone is NOT all_sources_lost");
    CHECK(!has_reason(&li, LOC_REASON_SPEED_MISMATCH),
          "single source must not be cross-checked");
}

static void test_all_sources_lost_is_critical(void) {
    LocalizationIntegrity li = fresh();
    li.gps_age_ms = 5000.0;
    li.lidar_age_ms = 5000.0;
    localization_assess(&li);
    CHECK(!li.trustworthy, "both sources lost must be untrustworthy");
    CHECK(li.critical, "both sources lost must be critical");
    CHECK(has_reason(&li, LOC_REASON_ALL_SOURCES_LOST), "must report all_sources_lost");
}

static void test_never_arrived_source_counts_as_lost(void) {
    /* age < 0 = 该源从未到达，必须与"陈旧"同样按失效处理 */
    LocalizationIntegrity li = fresh();
    li.gps_age_ms = -1.0;
    li.lidar_age_ms = -1.0;
    localization_assess(&li);
    CHECK(has_reason(&li, LOC_REASON_ALL_SOURCES_LOST),
          "never-arrived sources must count as lost");
}

static void test_speed_mismatch_is_critical(void) {
    /* LiDAR 说 15 m/s、GPS 说 3 m/s → 独立源互不相符 */
    bool ok = false;
    double ls = 0.0;
    const bool judged = localization_check_speed(15.0, 0.0, 0.0, 0.0, 1.0,
                                                3.0, &ok, &ls);
    CHECK(judged, "speed check must judge at driving speed");
    CHECK(!ok, "15 vs 3 m/s must be judged inconsistent");
    CHECK(fabs(ls - 15.0) < 1e-6, "derived lidar speed must be 15 m/s");

    LocalizationIntegrity li = fresh();
    li.has_speed_check = true; li.speed_ok = ok;
    localization_assess(&li);
    CHECK(!li.trustworthy, "speed mismatch must be untrustworthy");
    CHECK(has_reason(&li, LOC_REASON_SPEED_MISMATCH), "must report speed_mismatch");
}

static void test_speed_agreement_passes(void) {
    bool ok = false;
    const bool judged = localization_check_speed(10.0, 0.0, 0.0, 0.0, 1.0,
                                                 10.5, &ok, NULL);
    CHECK(judged, "speed check must judge when moving");
    CHECK(ok, "10 vs 10.5 m/s must agree");
}

static void test_heading_mismatch(void) {
    /* 沿 +x 位移，但另一源报 90° 航向 → 不一致 */
    bool ok = true;
    double diff = 0.0;
    const bool judged = localization_check_heading(10.0, 0.0, 0.0, 0.0,
                                                   M_PI / 2.0, &ok, &diff);
    CHECK(judged, "heading check must judge with sufficient displacement");
    CHECK(!ok, "displacement along +x vs heading 90deg must mismatch");
    CHECK(fabs(diff - M_PI / 2.0) < 1e-6, "heading diff must be 90 deg");
}

static void test_filter_gating_is_critical(void) {
    /* χ² 拒绝了 90% 的观测 → 滤波器实际没在跟踪 */
    LocalizationIntegrity li = fresh();
    li.has_gated_ratio = true;
    li.gated_ratio = 0.9;
    localization_assess(&li);
    CHECK(!li.trustworthy, "high gating ratio must be untrustworthy");
    CHECK(has_reason(&li, LOC_REASON_FILTER_GATED), "must report filter_gated");
}

static void test_covariance_growth_is_critical(void) {
    LocalizationIntegrity li = fresh();
    li.has_cov_trace = true;
    li.cov_trace = 1e6;
    localization_assess(&li);
    CHECK(!li.trustworthy, "grown covariance must be untrustworthy");
    CHECK(has_reason(&li, LOC_REASON_COVARIANCE_GROWN), "must report covariance_grown");
}

static void test_abstain_is_not_pass(void) {
    bool ok = true;
    /* 缺一源 → abstain */
    CHECK(!localization_check_speed(1.0, 0.0, NAN, NAN, 1.0, 1.0, &ok, NULL),
          "missing source must abstain, not pass");
    /* 低速 → abstain（位置差分被噪声主导）*/
    CHECK(!localization_check_speed(1.0, 0.0, 0.9, 0.0, 1.0, 0.5, &ok, NULL),
          "below min speed must abstain");
    /* 位移过小 → 航向 abstain */
    CHECK(!localization_check_heading(10.0, 0.0, 9.99, 0.0, 0.0, &ok, NULL),
          "tiny displacement must abstain on heading");
    /* dt<=0 防守 */
    CHECK(!localization_check_speed(1.0, 0.0, 0.0, 0.0, 0.0, 10.0, &ok, NULL),
          "non-positive dt must abstain");
}

static void test_escalation_debounce(void) {
    CHECK(!localization_should_escalate(0.05),
          "a single disagreeing frame must not escalate");
    CHECK(!localization_should_escalate(0.95),
          "just under the dwell window must not escalate");
    CHECK(localization_should_escalate(1.0),
          "sustained disagreement must escalate");
    CHECK(localization_should_escalate(3.0),
          "long disagreement must escalate");
}

/* R4：稀疏评估非对称口径。旧版评估间隔 >500ms 两边计时都重置，
 * 融合环过载 <2Hz、critical 每 600ms 观测一次时不一致计时每次
 * 归零、永远攒不满 dwell——越卡越不降级（fail-open）。健康侧
 * 稀疏重置保留（持续健康须有观测密度）。 */
static void test_dwell_sparse_assessment(void) {
    LocDegradeDwell dwell;
    memset(&dwell, 0, sizeof(dwell));
    const uint64_t t0 = 1000000;  /* 1s，避开 since=0 哨兵 */

    /* critical 每 600ms 观测：1.6s 时累计 0.6s 未满 dwell，
     * 2.2s 时累计 1.2s 必须升级（旧版此处永不升级）。 */
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0) ==
              LOC_DWELL_NONE,
          "first critical observation starts the dwell");
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0 + 600000) ==
              LOC_DWELL_NONE,
          "sparse critical under dwell does not escalate yet");
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0 + 1200000) ==
              LOC_DWELL_ESCALATE,
          "sparse critical assessment still escalates after dwell");

    /* 健康侧稀疏不恢复：每 600ms 健康观测，间隔重置健康计时。 */
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 1800000) ==
              LOC_DWELL_NONE,
          "first healthy observation starts recovery dwell");
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 2400000) ==
              LOC_DWELL_NONE,
          "sparse healthy observation does not recover");
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 3000000) ==
              LOC_DWELL_NONE,
          "sparse healthy observations never accumulate recovery");

    /* 稠密健康满 dwell 恢复。 */
    LocDwellAction action = LOC_DWELL_NONE;
    for (uint64_t t = t0 + 3100000; t <= t0 + 4100000; t += 100000)
        action = loc_degrade_dwell_assess(&dwell, false, false, t);
    CHECK(action == LOC_DWELL_RECOVER,
          "dense healthy observation recovers after dwell");

    /* 健康持续够久清不一致计时：再 critical 重新计时。 */
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, true, false, t0);
    for (uint64_t t = t0 + 100000; t <= t0 + 300000; t += 100000)
        loc_degrade_dwell_assess(&dwell, false, false, t);
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0 + 400000) ==
              LOC_DWELL_NONE,
          "sustained healthy interlude resets the disagree dwell");

    /* 健康闪烁不清计时（可靠性席探针）：900ms critical + 50ms 健康
     * 循环、每 50ms 评估，95% 占空比 critical 必须照常升级，
     * 单帧健康不许把不一致计时清零永不升级。 */
    memset(&dwell, 0, sizeof(dwell));
    LocDwellAction flicker = LOC_DWELL_NONE;
    for (uint64_t t = t0; t <= t0 + 2000000; t += 50000) {
        bool critical = ((t - t0) % 950000) < 900000;
        flicker = loc_degrade_dwell_assess(&dwell, critical, false, t);
        if (flicker == LOC_DWELL_ESCALATE) break;
    }
    CHECK(flicker == LOC_DWELL_ESCALATE,
          "healthy flicker does not starve escalation at 95% critical");

    /* R6 端点密度：健康端点两观测不清不一致计时（中间未观测期
     * 可全是 critical），三端点不恢复，簇集不计数。 */
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, true, false, t0);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 100000);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 300000);
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0 + 1000000) ==
              LOC_DWELL_ESCALATE,
          "two healthy endpoints do not clear the disagree dwell");
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, false, false, t0);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 500000);
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 1000000) ==
              LOC_DWELL_NONE,
          "three healthy endpoints do not recover");
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 1500000) ==
              LOC_DWELL_RECOVER,
          "fourth distributed healthy observation recovers");
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, false, false, t0);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 1000);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 2000);
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 3000);
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 1000000) ==
              LOC_DWELL_NONE,
          "clustered healthy observations do not count as distribution");

    /* 时间倒退守卫：倒退不许无符号下溢瞬间恢复/升级，两计时
     * 跨度从倒退点重起。 */
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, false, false, t0 + 500000);
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0) ==
              LOC_DWELL_NONE,
          "clock rollback does not instantly recover");
    CHECK(loc_degrade_dwell_assess(&dwell, false, false, t0 + 500000) ==
              LOC_DWELL_NONE,
          "healthy dwell restarts from the rollback point");
    memset(&dwell, 0, sizeof(dwell));
    loc_degrade_dwell_assess(&dwell, true, false, t0 + 500000);
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0) ==
              LOC_DWELL_NONE,
          "clock rollback does not instantly escalate");
    CHECK(loc_degrade_dwell_assess(&dwell, true, false, t0 + 500000) ==
              LOC_DWELL_NONE,
          "disagree dwell restarts from the rollback point");
}

int main(void) {
    test_healthy();
    test_single_source_loss_is_redundancy_not_failure();
    test_all_sources_lost_is_critical();
    test_never_arrived_source_counts_as_lost();
    test_speed_mismatch_is_critical();
    test_speed_agreement_passes();
    test_heading_mismatch();
    test_filter_gating_is_critical();
    test_covariance_growth_is_critical();
    test_abstain_is_not_pass();
    test_escalation_debounce();
    test_dwell_sparse_assessment();
    if (g_fail == 0) printf("localization_integrity: all checks passed\n");
    return g_fail;
}
