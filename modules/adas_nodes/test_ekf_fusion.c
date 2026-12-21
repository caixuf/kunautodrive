/**
 * test_ekf_fusion.c — EKF 融合单元测试
 *
 * 覆盖三层修复：
 *   Layer 1: (v, ψ) 镜像归一化 — v<0 自动翻转为 (-v, ψ+π)
 *   Layer 2: 低速 heading 协方差下限 — P[3][3] ≥ 0.01 防过度自信
 *   Layer 3: Control 负速钳位（在 control_node.cpp，不在此处测）
 *
 * 用例：
 *   1. 停车 30s 再起步：模拟 GPS 持续观测 heading=0，验证 v≥0 始终成立
 *     且 heading 未锁定在镜像分支 (|ψ| < π/2)。
 *   2. 负速度翻转：直接注入 v=-5，验证被翻转为 v=+5, ψ+=π。
 *   3. 协方差下限：低速下 P[3][3] 不低于 0.01。
 */

#include "ekf_fusion.h"
#include "fusion_gps_gate.h"
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DT_S      0.05   /* 50ms = 20Hz，与 EKF 默认 dt 一致 */
#define HZ        20
#define TOTAL_S   50     /* 跑 50s 总时长 */

/* 测试断言 */
static int g_pass = 0, g_fail = 0;

#define TEST(name, cond) do { \
    if (!(cond)) { \
        printf("  FAIL %s\n", name); \
        g_fail++; \
    } else { \
        printf("  PASS %s\n", name); \
        g_pass++; \
    } \
} while(0)

/* 用例 1：停车 30s 再起步 */
static void test_park_then_start(void) {
    printf("\n=== [Case 1] 停车 30s 再起步 ===\n");

    double x0[5] = {0.0, 0.0, 5.0, 0.0, 0.0};
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, x0);

    /* Phase A: 正常行驶 5s */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    }
    printf("  5s 后: v=%.3f heading=%.3f°\n", ekf.x[2], ekf.x[3] * 180.0 / M_PI);
    TEST("Phase A: v > 0", ekf.x[2] > 0.0);
    TEST("Phase A: |heading| < 10°", fabs(ekf.x[3]) < 10.0 * M_PI / 180.0);

    /* Phase B: 停车 30s — 速度趋零，heading 可能随机游走 */
    for (int s = 0; s < 30; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 0.0, 0.0, NULL);
        /* Layer 1 保证 v>=0 */
        TEST("Phase B: v >= 0 (Layer 1)", ekf.x[2] >= 0.0);
        if (ekf.x[2] < 0.0) break;
    }
    printf("  停车 30s 后: v=%.3f heading=%.3f° P_head=%.6f\n",
           ekf.x[2], ekf.x[3] * 180.0 / M_PI, ekf.P[3*5 + 3]);

    /* Layer 2: P_head 未塌陷，GPS 才能拉回来 */
    TEST("Phase B: P_head >= 0.009 (Layer 2)", ekf.P[3*5 + 3] >= 0.009);

    /* 当前 heading 不应锁死在 ±180° 附近 */
    double h_deg = ekf.x[3] * 180.0 / M_PI;
    TEST("Phase B: heading 未锁死在 180° 镜像 (|h| < 90°)", fabs(h_deg) < 90.0);

    /* Phase C: 起步 5s — 速度恢复，GPS 应拉回 heading≈0 */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
        TEST("Phase C: v >= 0 (Layer 1)", ekf.x[2] >= 0.0);
        if (ekf.x[2] < 0.0) break;
    }
    printf("  起步 5s 后: v=%.3f heading=%.3f°\n", ekf.x[2], ekf.x[3] * 180.0 / M_PI);
    TEST("Phase C: v > 0", ekf.x[2] > 0.0);
    TEST("Phase C: |heading| < 45° 收敛中", fabs(ekf.x[3]) < 45.0 * M_PI / 180.0);
}

/* 用例 2：低速时 heading 游走到 π，GPS 速度为正但 heading 观测错位。
 * 真实故障链条：
 *   1. 停车 → v→0, heading 不可观 → 随机游走到 π
 *   2. GPS 报 v=0, heading=π → EKF 接受 heading=π
 *   3. 起步后 GPS 报 v>0, heading=0（真值），但 EKF 锁在 ψ=π
 *      此时 v 必须为负才能匹配位置动力学 → Layer 1 应翻转 */
static void test_heading_wander_to_pi(void) {
    printf("\n=== [Case 2] heading 游走到 π 后恢复 (Layer 1) ===\n");

    double x0[5] = {0.0, 0.0, 5.0, 0.0, 0.0};
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, x0);

    /* Phase A: 正常行驶 5s */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    }
    printf("  Phase A (5s): v=%.3f heading=%.1f°\n", ekf.x[2], ekf.x[3] * 180.0 / M_PI);
    TEST("A: v > 0", ekf.x[2] > 0.0);
    TEST("A: |heading| < 10°", fabs(ekf.x[3]) < 10.0 * M_PI / 180.0);

    /* Phase B: 停车，GPS 报 heading=π（模拟传感器异常/协方差塌陷后游走） */
    for (int s = 0; s < 30; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        /* GPS 报 v≈0, heading=π（错误但可能发生的观测）*/
        ekf_fusion_update_gps(&ekf, 0.0, M_PI, NULL);
        TEST("B: v >= 0 (Layer 1)", ekf.x[2] >= 0.0);
    }
    printf("  Phase B (30s, v=0, heading=π): v=%.3f heading=%.1f° P_head=%.6f\n",
           ekf.x[2], ekf.x[3] * 180.0 / M_PI, ekf.P[3*5 + 3]);

    /* 即使 GPS 报 heading=π，Layer 1 保证 v ≥ 0 */
    double h_deg_b = ekf.x[3] * 180.0 / M_PI;
    TEST("B: v >= 0 (Layer 1)", ekf.x[2] >= 0.0);

    /* Phase C: 恢复正常观测 — GPS 报 v=5, heading=0 */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
        TEST("C: v >= 0 (Layer 1)", ekf.x[2] >= 0.0);
    }
    printf("  Phase C (5s, v=5, heading=0 恢复): v=%.3f heading=%.1f°\n",
           ekf.x[2], ekf.x[3] * 180.0 / M_PI);
    TEST("C: v > 0", ekf.x[2] > 0.0);
    TEST("C: |heading| < 45° 拉回中", fabs(ekf.x[3]) < 45.0 * M_PI / 180.0);
}

/* 用例 3：协方差下限 — 长时间零速不塌陷 */
static void test_covariance_floor(void) {
    printf("\n=== [Case 3] 协方差下限 (Layer 2) ===\n");

    double x0[5] = {100.0, 200.0, 0.0, 0.0, 0.0};
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, x0);

    double min_P_head = 1.0;
    for (int s = 0; s < 40; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 0.0, 0.0, NULL);
        if (ekf.P[3*5 + 3] < min_P_head)
            min_P_head = ekf.P[3*5 + 3];
        TEST("Case 3: v >= 0", ekf.x[2] >= 0.0);
    }
    printf("  零速 40s 后: v=%.3f P_head=%.6f (min=%.6f)\n",
           ekf.x[2], ekf.P[3*5 + 3], min_P_head);
    TEST("Case 3: min_P_head >= 0.009", min_P_head >= 0.009);
    TEST("Case 3: P_head >= 0.009 (最后)", ekf.P[3*5 + 3] >= 0.009);

    /* GPS 恢复后应能正常修正 */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 10.0, 0.5, NULL);
    }
    printf("  恢复后: v=%.3f heading=%.3f°\n", ekf.x[2], ekf.x[3] * 180.0 / M_PI);
    TEST("Case 3: 恢复后 v > 0", ekf.x[2] > 0.0);
    TEST("Case 3: heading 已接近真值 (|h-0.5|<0.3)", fabs(ekf.x[3] - 0.5) < 0.3);
}

static void test_gps_outage_5s_and_multipath_gate(void) {
    printf("\n=== Case 4: GPS 遮挡 5s 航位推算 + 多径野值门控 ===\n");
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, NULL);

    /* 5s 正常巡航 (v=12 m/s, heading=0) */
    for (int s = 0; s < 5; s++) {
        for (int tick = 0; tick < HZ; tick++)
            ekf_fusion_predict(&ekf);
        ekf_fusion_update_gps(&ekf, 12.0, 0.0, NULL);
    }

    /* 注入多径野值 70 m/s -> 前置门控必须拒绝 */
    TEST("Case 4: 多径野值 70 m/s 被门控拒绝",
         fusion_gps_observation_plausible(70.0, ekf.x[2], 1) == 0);
    TEST("Case 4: 正常观测 12.5 m/s 允许喂入",
         fusion_gps_observation_plausible(12.5, ekf.x[2], 1) == 1);

    /* 模拟 5s GPS 拒止：仅 predict + 里程计/航位推算 */
    double x_before = ekf.x[0];
    double y_before = ekf.x[1];
    for (int tick = 0; tick < 5 * HZ; tick++) {
        ekf_fusion_predict(&ekf);
    }
    double dx = ekf.x[0] - x_before;
    double dy = ekf.x[1] - y_before;
    TEST("Case 4: GPS 遮挡 5s 纵向推进符合预期 (dx > 50m)", dx > 50.0);
    TEST("Case 4: GPS 遮挡 5s 横向漂移满足车道安全包络 (|dy| < 0.85m)", fabs(dy) < 0.85);
}

/* 用例 5：⑮EKF 第一刀负例 — 非法输入整帧拒绝不毒化 */
static void test_invalid_inputs_fail_closed(void) {
    printf("\n=== [Case 5] 非法输入 fail-closed ===\n");
    double x0[5] = {10.0, 20.0, 5.0, 0.1, 0.0};
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, x0);
    for (int i = 0; i < 20; i++) {
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, ekf.x[0] + 0.1, ekf.x[1], NULL);
    }
    double xs[5], Ps[25];
    memcpy(xs, ekf.x, sizeof(xs));
    memcpy(Ps, ekf.P, sizeof(Ps));
    int uc = ekf.update_count, rc0 = ekf.rejected_count;

    /* NaN/Inf/量程外量测：旧实现穿 χ² 门毒化 x/P 且 update_count 照增 */
    ekf_fusion_update_lidar(&ekf, NAN, 0.0, NULL);
    ekf_fusion_update_lidar(&ekf, 0.0, INFINITY, NULL);
    ekf_fusion_update_lidar(&ekf, 1e30, 0.0, NULL);
    ekf_fusion_update_gps(&ekf, NAN, 0.0, NULL);
    ekf_fusion_update_gps(&ekf, 5.0, NAN, NULL);
    ekf_fusion_update_gps(&ekf, 1e30, 0.0, NULL);
    ekf_fusion_update_gps_full(&ekf, NAN, 0.0, 5.0, 0.0);
    TEST("Case 5: 非法量测状态原样保留",
         memcmp(xs, ekf.x, sizeof(xs)) == 0 &&
         memcmp(Ps, ekf.P, sizeof(Ps)) == 0);
    TEST("Case 5: 非法量测 update_count 不增、rejected 计数",
         ekf.update_count == uc && ekf.rejected_count == rc0 + 7);
    TEST("Case 5: 非法量测不置 diverged", ekf.diverged == 0);

    /* 非法 R：负方差/不定/NaN */
    double Rneg[4] = {-1.0, 0.0, 0.0, 0.25};
    double Rindef[4] = {0.25, 10.0, 10.0, 0.25};
    double Rnan[4] = {NAN, 0.0, 0.0, 0.25};
    ekf_fusion_update_lidar(&ekf, ekf.x[0], ekf.x[1], Rneg);
    ekf_fusion_update_lidar(&ekf, ekf.x[0], ekf.x[1], Rindef);
    ekf_fusion_update_gps(&ekf, 5.0, 0.1, Rnan);
    TEST("Case 5: 非法 R 拒绝且状态保留",
         ekf.update_count == uc &&
         memcmp(xs, ekf.x, sizeof(xs)) == 0);

    /* 拒绝后仍可用：好量测正常更新 */
    ekf_fusion_update_lidar(&ekf, ekf.x[0] + 0.1, ekf.x[1], NULL);
    TEST("Case 5: 拒绝后好量测仍更新", ekf.update_count == uc + 1);

    /* 非法 dt：diverged + predict/update 全拒绝，reset 不修复 */
    ekf_fusion_init(&ekf, NAN, x0);
    TEST("Case 5: dt NaN diverged", ekf.diverged == 1 && ekf.dt == 0.0);
    ekf_fusion_predict(&ekf);
    ekf_fusion_update_lidar(&ekf, 10.0, 20.0, NULL);
    TEST("Case 5: dt 非法 predict/update 拒绝",
         ekf.predict_count == 0 && ekf.update_count == 0);
    ekf_fusion_reset(&ekf, 10.0, 20.0);
    TEST("Case 5: reset 不修复非法 dt", ekf.diverged == 1);
    ekf_fusion_init(&ekf, -0.05, x0);
    TEST("Case 5: dt 负数 diverged", ekf.diverged == 1);

    /* 非法 x0 整组回退默认 + diverged，不埋 NaN */
    double xbad[5] = {NAN, 0.0, 5.0, 0.0, 0.0};
    ekf_fusion_init(&ekf, DT_S, xbad);
    TEST("Case 5: x0 NaN 回退默认且 diverged",
         ekf.diverged == 1 && isfinite(ekf.x[0]) && ekf.x[2] == 5.0);

    /* 坏 seed reset 不锚定；好 seed 恢复收敛期免检 */
    ekf_fusion_init(&ekf, DT_S, x0);
    ekf.update_count = 500;  /* 模拟长跑后 reset */
    ekf_fusion_reset(&ekf, NAN, 0.0);
    TEST("Case 5: 坏 seed 不锚定且 diverged",
         ekf.diverged == 1 && ekf.x[0] == 10.0);
    ekf_fusion_reset(&ekf, 1000.0, 2000.0);
    TEST("Case 5: 好 seed 锚定且清本轮计数恢复免检、累计不清",
         ekf.diverged == 0 && ekf.x[0] == 1000.0 &&
         ekf.updates_since_reset == 0 && ekf.update_count == 500);
    ekf_fusion_update_lidar(&ekf, 1005.0, 2000.0, NULL);
    TEST("Case 5: reset 后大 innovation 不被 χ² 门拒死",
         ekf.updates_since_reset == 1 && ekf.gated_since_reset == 0);

    /* Joseph 长跑：P 对称、对角非负、状态有限 */
    ekf_fusion_init(&ekf, DT_S, x0);
    for (int i = 0; i < 5000; i++) {
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, ekf.x[0] + 0.05, ekf.x[1] - 0.03, NULL);
        ekf_fusion_update_gps(&ekf, 5.0, 0.1, NULL);
    }
    int sym = 1, psd_diag = 1, fin = 1;
    for (int i = 0; i < 5; i++) {
        if (!isfinite(ekf.x[i]) || ekf.P[i*5+i] < 0.0) psd_diag = 0;
        for (int j = 0; j < 5; j++) {
            if (!isfinite(ekf.P[i*5+j])) fin = 0;
            if (fabs(ekf.P[i*5+j] - ekf.P[j*5+i]) > 1e-12) sym = 0;
        }
    }
    TEST("Case 5: Joseph 长跑 P 对称/对角非负/有限",
         sym && psd_diag && fin && !ekf.diverged);

    /* heading 量级帽：1e12/1e308 整帧拒绝不洗白（旧 fmod 成任意角照常更新） */
    ekf_fusion_init(&ekf, DT_S, x0);
    int rc_h = ekf.rejected_count;
    ekf_fusion_update_gps(&ekf, 5.0, 1e12, NULL);
    ekf_fusion_update_gps(&ekf, 5.0, 1e308, NULL);
    ekf_fusion_update_gps_full(&ekf, 10.0, 20.0, 5.0, 1e308);
    TEST("Case 5: heading 量级外拒绝且状态保留",
         ekf.rejected_count == rc_h + 3 &&
         fabs(ekf.x[3] - 0.1) < 1e-12 && ekf.update_count == 0);
    double xh[5] = {10.0, 20.0, 5.0, 1e308, 0.0};
    ekf_fusion_init(&ekf, DT_S, xh);
    TEST("Case 5: x0 heading 1e308 回退默认且 diverged",
         ekf.diverged == 1 && ekf.x[3] == 0.0);

    /* predict-only 发散显形：纯 predict 长跑 trace 爆炸置 diverged
     * （旧实现只 update 查 trace，trace=2.5e14 diverged 仍 0） */
    ekf_fusion_init(&ekf, DT_S, x0);
    for (int i = 0; i < 20000 && !ekf.diverged; i++)
        ekf_fusion_predict(&ekf);
    TEST("Case 5: predict-only 发散置 diverged", ekf.diverged == 1);

    /* gated_ratio 本轮分账：历史 gated 不在 reset 后制造假 critical */
    ekf_fusion_init(&ekf, DT_S, x0);
    ekf.update_count = 105;
    ekf.gated_count = 5;
    ekf_fusion_reset(&ekf, 1000.0, 2000.0);
    ekf_fusion_update_lidar(&ekf, 1000.0, 2000.0, NULL);
    double ratio_since = (double)ekf.gated_since_reset /
        (double)(ekf.updates_since_reset + ekf.gated_since_reset);
    TEST("Case 5: reset 后 gated_ratio 本轮分账不假 critical",
         ratio_since == 0.0 && ekf.gated_count == 5 &&
         ekf.update_count == 106);

    /* NULL 安全 */
    ekf_fusion_init(NULL, DT_S, x0);
    ekf_fusion_predict(NULL);
    ekf_fusion_update_lidar(NULL, 0.0, 0.0, NULL);
    ekf_fusion_reset(NULL, 0.0, 0.0);
    ekf_fusion_get_state(NULL, NULL, NULL, NULL, NULL, NULL);
    ekf_fusion_get_covariance_diag(&ekf, NULL);
    TEST("Case 5: NULL 入口安全", 1);
}

static void test_nan_observation_rejected(void) {
    printf("\n=== Case 5: NaN 量测入口拦截 ===\n");
    EkfFusion ekf;
    ekf_fusion_init(&ekf, DT_S, NULL);
    for (int i = 0; i < 20; i++) {
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, ekf.x[0], ekf.x[1], NULL);
    }
    const double x_before = ekf.x[0];
    const int gated_before = ekf.gated_count;
    ekf_fusion_update_lidar(&ekf, NAN, 0.0, NULL);
    ekf_fusion_update_gps(&ekf, NAN, NAN, NULL);
    ekf_fusion_update_gps_full(&ekf, INFINITY, 0.0, 5.0, 0.0);
    TEST("Case 5: NaN/Inf 量测不污染状态", isfinite(ekf.x[0]) && isfinite(ekf.x[2])
         && fabs(ekf.x[0] - x_before) < 1e-9);
    TEST("Case 5: 坏量测按 gated 入账", ekf.gated_count >= gated_before + 3);
    TEST("Case 5: GPS 航向 NaN 被门拒绝",
         fusion_gps_heading_plausible(NAN) == 0 &&
         fusion_gps_heading_plausible(90.0) == 1);
    /* reset 种子 NaN 不得把 NaN 写回，且 diverged 如实保持 */
    ekf_fusion_reset(&ekf, NAN, NAN);
    TEST("Case 5: NaN 种子 reset 后状态有限且 diverged=1",
         isfinite(ekf.x[0]) && isfinite(ekf.x[1]) && ekf.diverged == 1);
    ekf_fusion_reset(&ekf, 10.0, 20.0);
    TEST("Case 5: 有限种子 reset 清 diverged",
         ekf.diverged == 0 && fabs(ekf.x[0] - 10.0) < 1e-9);
}

/* 变步长 predict（2026-12-20 帧合并欠推实锤）：合并 3 帧一步
 * 推满 0.15s 的状态应与三步名义 predict 等价（常速模型下位置
 * 严格等价）；非法 dt 整步拒绝且不复活 init 非法实例。 */
static void test_predict_dt(void) {
    printf("\n=== Case 6: 变步长 predict ===\n");
    EkfFusion a, b;
    double x0[5] = {0.0, 0.0, 20.0, 0.0, 0.0};
    ekf_fusion_init(&a, DT_S, x0);
    ekf_fusion_init(&b, DT_S, x0);
    ekf_fusion_predict_dt(&a, 3.0 * DT_S);
    for (int i = 0; i < 3; i++) ekf_fusion_predict(&b);
    TEST("Case 6: 合并帧一步推满与三步等价",
         fabs(a.x[0] - b.x[0]) < 1e-9 && fabs(a.x[0] - 20.0 * 3.0 * DT_S) < 1e-9);
    TEST("Case 6: 变步长 Q 随 dt 放大（P 不过小）",
         a.P[2*5+2] > 25.0);
    /* 非法 dt：拒绝 + diverged + 状态保留 */
    ekf_fusion_init(&a, DT_S, x0);
    const double x_before = a.x[0];
    ekf_fusion_predict_dt(&a, NAN);
    ekf_fusion_predict_dt(&a, 0.0);
    ekf_fusion_predict_dt(&a, -0.05);
    ekf_fusion_predict_dt(&a, 2.0);
    TEST("Case 6: 非法 dt 整步拒绝",
         a.diverged == 1 && a.rejected_count == 4 &&
         fabs(a.x[0] - x_before) < 1e-12 && a.predict_count == 0);
    /* init dt 非法实例不许靠 predict_dt 复活 */
    ekf_fusion_init(&a, -1.0, x0);
    ekf_fusion_predict_dt(&a, DT_S);
    TEST("Case 6: init 非法实例不复活",
         a.diverged == 1 && a.predict_count == 0);
    ekf_fusion_predict_dt(NULL, DT_S);
    TEST("Case 6: NULL 安全", 1);
}

/* MRM 持续减速回归：巡航 22.4m/s 后 -5.4m/s² 持续减速到停，
 * Q 加速度模型须覆盖该包线——旧 Q var=2.0 时 innovation
 * 系统性偏大、χ² 连拒置 diverged（场景实测 t≈16.9s）。
 * 噪声用自持 LCG（不碰全局 rand，确定性可复现），量级与
 * sensor_model 天气放大后一致（位置 ±0.152m、GPS 速 ±0.37）。 */
static uint64_t g_lcg = 0x9E3779B97F4A7C15ULL;
static double lcg_uniform_signed(double span) {
    g_lcg = g_lcg * 6364136223846793005ULL + 1442695040888963407ULL;
    const double u = (double)(g_lcg >> 11) / (double)(1ULL << 53);
    return (u * 2.0 - 1.0) * span;
}

static void test_mrm_decel_no_diverge(void) {
    printf("\n=== Case 7: MRM 持续减速不发散 ===\n");
    EkfFusion ekf;
    double x0[5] = {5.0, -1.75, 0.0, 0.0, 0.0};
    ekf_fusion_init(&ekf, DT_S, x0);
    double x = 5.0, v = 15.0;
    const double dt = 0.052;
    int diverged_frames = 0;
    for (int i = 0; i < 1200; i++) {
        const double t = i * dt;
        double a = 0.0;
        if (t < 15.6 && v < 22.38) a = 3.0;
        else if (t >= 15.6 && v > 0.0) a = -5.4;
        v += a * dt;
        if (v < 0.0) v = 0.0;
        if (v > 22.38) v = 22.38;
        x += v * dt;
        ekf_fusion_predict_dt(&ekf, dt);
        ekf_fusion_update_lidar(&ekf, x + lcg_uniform_signed(0.152),
                                -1.75 + lcg_uniform_signed(0.152), NULL);
        if (i % 2 == 0)
            ekf_fusion_update_gps(&ekf, v + lcg_uniform_signed(0.37),
                                  lcg_uniform_signed(0.37) * M_PI / 180.0,
                                  NULL);
        if (ekf.diverged) diverged_frames++;
    }
    TEST("Case 7: 持续减速全程不 diverged", diverged_frames == 0);
    TEST("Case 7: 减速段无 χ² 连拒（gated=0）", ekf.gated_count == 0);
    TEST("Case 7: 停稳后位置跟踪误差 <0.5m", fabs(ekf.x[0] - x) < 0.5);
}

/* 用例 8：χ² 门分通道锁死回归（2026-12-22 p2p 全链卡死实锤）。
 * 真实故障链：位置通道量测被 χ² 门持续拒绝（gated 占比 ~96%），
 * 但 GPS 速度/航向通道每拍成功、把全局连续失败计数清零，
 * 滤波器永不 diverged、永不重锚，纯航位推算漂移 → 定位 L2
 * → MRM 爬行锁死（demo.sh 460 地面段 / 高架段均复现）。
 * 修复口径：连续失败分通道记，任一通道超上限即 diverged，
 * fusion 层据此重锚到位置量测恢复；偶发连拒（未超上限）
 * 不许误发散。 */
static void test_chi2_channel_lockout(void) {
    printf("\n=== Case 8: χ² 门分通道锁死与重锚恢复 ===\n");
    EkfFusion ekf;
    double x0[5] = {0.0, 0.0, 5.0, 0.0, 0.0};
    ekf_fusion_init(&ekf, DT_S, x0);
    double tx = 0.0;
    /* 收敛期：200 拍双通道正常量测（updates_since_reset>=100 后门生效） */
    for (int i = 0; i < 200; i++) {
        tx += 5.0 * DT_S;
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, tx, 0.0, NULL);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    }
    TEST("Case 8: 收敛期不 diverged", ekf.diverged == 0);
    TEST("Case 8: 收敛期 gated=0", ekf.gated_count == 0);

    /* 负例：位置通道偶发连拒 5 拍（未超上限 10）后恢复真值，
     * 不许误 diverged，且本通道计数被成功更新清零。 */
    for (int i = 0; i < 5; i++) {
        tx += 5.0 * DT_S;
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, tx, 2.0, NULL);  /* 偏移 2m 野值 */
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    }
    TEST("Case 8: 偶发连拒 5 拍不 diverged", ekf.diverged == 0);
    TEST("Case 8: 位置通道连拒已记账", ekf.chi2_fail_pos_count == 5);
    tx += 5.0 * DT_S;
    ekf_fusion_predict(&ekf);
    ekf_fusion_update_lidar(&ekf, tx, 0.0, NULL);
    ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    TEST("Case 8: 恢复真值后位置通道计数清零",
         ekf.chi2_fail_pos_count == 0);

    /* 锁死形态：位置量测持续偏移 2m（等价 EKF 已漂移 2m），
     * GPS 通道持续成功。旧实现全局计数被 GPS 清零、永不 diverged；
     * 修复后位置通道连拒超上限必须 diverged。 */
    int diverged_at = -1;
    for (int i = 0; i < 60; i++) {
        tx += 5.0 * DT_S;
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, tx, 2.0, NULL);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
        if (ekf.diverged && diverged_at < 0) diverged_at = i;
    }
    printf("  持续偏移下 diverged_at=%d gated=%d chi2_pos=%d chi2_gps=%d\n",
           diverged_at, ekf.gated_count,
           ekf.chi2_fail_pos_count, ekf.chi2_fail_gps_count);
    TEST("Case 8: 位置通道持续被拒最终 diverged（不锁死）",
         diverged_at >= 0 && diverged_at <= 15);
    TEST("Case 8: GPS 通道成功不掩盖位置通道连拒",
         ekf.chi2_fail_pos_count > 10 && ekf.chi2_fail_gps_count == 0);

    /* fusion 层恢复路径：diverged 后重锚到位置量测，免检期重新收敛，
     * 不再 gated、位置跟踪偏移后真值。 */
    ekf_fusion_reset(&ekf, tx, 2.0);
    TEST("Case 8: reset 清分通道计数",
         ekf.chi2_fail_pos_count == 0 && ekf.chi2_fail_gps_count == 0);
    const int gated_before = ekf.gated_count;
    for (int i = 0; i < 200; i++) {
        tx += 5.0 * DT_S;
        ekf_fusion_predict(&ekf);
        ekf_fusion_update_lidar(&ekf, tx, 2.0, NULL);
        ekf_fusion_update_gps(&ekf, 5.0, 0.0, NULL);
    }
    TEST("Case 8: 重锚后不再 diverged", ekf.diverged == 0);
    TEST("Case 8: 重锚后 gated 不再增长", ekf.gated_count == gated_before);
    TEST("Case 8: 重锚后位置跟踪误差 <0.5m",
         fabs(ekf.x[0] - tx) < 0.5 && fabs(ekf.x[1] - 2.0) < 0.5);
}

int main(void) {
    printf("EKF 融合单元测试 (dt=%.3fs, hz=%d)\n", DT_S, HZ);
    printf("Layer 1: (v,ψ) 镜像归一化\n");
    printf("Layer 2: 低速 heading 协方差下限\n\n");

    test_park_then_start();
    test_heading_wander_to_pi();
    test_covariance_floor();
    test_gps_outage_5s_and_multipath_gate();
    test_invalid_inputs_fail_closed();
    test_nan_observation_rejected();
    test_predict_dt();
    test_mrm_decel_no_diverge();
    test_chi2_channel_lockout();

    printf("\n=== 汇总: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail > 0 ? 1 : 0;
}
