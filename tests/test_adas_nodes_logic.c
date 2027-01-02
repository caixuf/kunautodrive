/**
 * test_adas_nodes_logic.c — 真车部署 driver/节点 纯逻辑单测
 *
 * 覆盖 modules/adas_nodes/ 下的 driver 节点（imu / slam / actuator_pwm）
 * 的纯逻辑函数，dry-run 路径不依赖硬件、不依赖 transport/discovery/scheduler
 * 等运行时基础设施。这是真车部署 roadmap 的第一步：先把"两头"的占位实现
 * 的逻辑正确性钉死，再换真实算法/驱动时不会因为回归把已经被验证过的行为
 * 跑丢。
 *
 * ── 测试策略：副本 + 标注来源 ──
 * 节点 .c 文件的纯逻辑函数都是 `static`（不导出符号），且依赖全局 `g` 状态，
 * 无法直接 #include 进测试。本文件采取"副本 + 行号标注"方式：
 *   1. 把源文件里要测的纯逻辑函数原样复制到这里（保留可读性，不改逻辑）
 *   2. 在每个副本顶部用 `// adapted from <file>:<lines>` 标注来源
 *   3. 测试副本本身就能验证逻辑正确性
 *   4. 漂移风险：源码改了纯逻辑但没同步改副本时，CI 不报错——
 *      这是初始可接受的代价；后续若要把这套测试升级为"防漂移"，
 *      可把节点纯逻辑抽离到独立 .c/.h（imu_protocol / slam_dead_reckon / pwm_map）
 *      让节点和测试都链接同一份实现。
 *
 * 已抽离（测试与节点共用同一份实现，无副本漂移）：
 *   imu_protocol.{h,c}      — IMU 行解析 / 静态合成
 *   perception_points.{h,c} — 点云→DBSCAN 输入、聚类→ObstacleList
 *   lidar_scan.{h,c}        — LiDAR 3D 观测模型（射线/AABB、容量守卫、可达距离）
 *
 * 编译: cmake --build build --target test_adas_nodes_logic
 * 运行: ./build/bin/test_adas_nodes_logic
 */

#include "adas_msgs_gen.h"
#include "imu_protocol.h"
#include "dbscan_cluster.h"
#include "perception_points.h"
#include "perception_contract.h"
#include "cluster_obstacle.h"  /* R19 三簇出口共用转换 */
#include "pwm_map.h"
#include "sensor_model_weather.h"
#include "slam_math.h"
#include "safety_arbiter.h"
#include "transport.h"  /* ⑭ R7 init 回滚退订负例 */
#include <pthread.h>    /* ⑭ R9 并发发布负例 */
#include "traj_safety.h"
#include "lidar_scan.h"
#include "radar_model.h"
#include "radar_post.h"
#include "flowsim/sim_rng.h"
#include "lidar_contract.h"

/* D2-04 / D2-05 M3: lane_match 10 字段契约 -> 抽出 helper 到 flowsim/lane_match_helpers.h。
 * compute_lane_match() 是 static 不能直接调；这些 extern "C" 包装是它的纯算法
 * 部分（曲率 / 合成 llt_id / 邻 lane 查找 / 失败归零），详见对应 .cpp。 */
#include "flowsim/lane_match_helpers.h"

/* D2-07 phase 2: perception_fusion 订阅 lane_match → 给 obs 打 obs_lane_match_hint。
 * 抽出 compute_hint / LaneMatchCache / apply_hint 纯算法到 fusion_lane_hint.h，
 * 节点 + 测试共用同一份实现（与 imu_protocol.h / perception_points.h / lidar_scan.h
 * 一致的 header-only 抽取模式，无副本漂移）。 */
#include "fusion_lane_hint.h"
#include "planning_model_assist.h"
#include "planning_ttc_candidate.h"   /* D2-06: TTC follow lead 候选选择 helper */
#include "traffic_density_spawn.h"   /* D3-2: traffic_density spawn 算式 helper */
#include "hungarian_tracker.h"       /* M2: 64 槽匈牙利匹配与卡尔曼滤波纯算法 */
#include "st_graph.h"                /* M2: ST 图切入预减速 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>  /* usleep: R7 回滚负例等异步分发 */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_passed = 0;
static int g_failed = 0;

#define TEST(name)  printf("  %-50s ", name)
#define PASS()      do { printf("✅ PASS\n"); g_passed++; } while(0)
#define FAIL(...) do { printf("❌ FAIL: "); printf(__VA_ARGS__); printf("\n"); g_failed++; } while(0)
#define ASSERT(cond, ...) if (!(cond)) { FAIL(__VA_ARGS__); return; }
#define ASSERT_EQ(a, b, ...) if ((a) != (b)) { \
        printf("❌ FAIL: "); \
        printf(__VA_ARGS__); \
        printf(" (got %d, expected %d)\n", (int)(a), (int)(b)); \
        g_failed++; \
        return; \
    }
#define ASSERT_NEAR(a, b, eps, ...) \
    if (fabs((double)(a) - (double)(b)) > (eps)) { \
        printf("❌ FAIL: "); \
        printf(__VA_ARGS__); \
        printf(" (got %.6f, expected %.6f, eps=%.6f)\n", (double)(a), (double)(b), (double)(eps)); \
        g_failed++; \
        return; \
    }

/* ══════════════════════════════════════════════════════════ */
/* IMU 纯逻辑（2026-09 handoff §4.2 反漂移：节点 + 测试共享同一份实现） */
/* ══════════════════════════════════════════════════════════ */

/* 真代码（imu_protocol.h/.c），测试通过该 wrapper 调用，源/真同步实现一致
 * ——任何修改仅需改 imu_protocol.c，CI 自动覆盖两侧。 */
static int parse_imu_line_for_test(const char* line, ImuData* out) {
    return imu_protocol_parse_line(line, out);
}

/* 固定 idx 计数器保证测试可重现（imu_protocol.c 内部 4-idx 表）。 */
static int test_synthetic_idx = 0;
static void make_synthetic_imu_for_test(ImuData* out, double gravity) {
    imu_protocol_make_static(out, gravity, test_synthetic_idx++ & 3);
}

/* ══════════════════════════════════════════════════════════ */
/* SLAM：改用抽出的 slam_math.{h,c}（与节点共用同一份实现）      */
/* ══════════════════════════════════════════════════════════ */
/* 旧副本有两个问题：heading 归一化那份抄的是 slam_node.c 里**已被 EKF 重构删掉**
 * 的死代码（真实实现现在在 ekf_slam.c，逐处内联了 4 遍，已收口到 slam_wrap_pi）；
 * 圆轨迹那份抄的是 publish 循环里的内联代码。现在两边共用 slam_math.c。 */

/* ══════════════════════════════════════════════════════════ */
/* Actuator PWM：改用抽出的 pwm_map.{h,c}（与节点共用同一份实现） */
/* ══════════════════════════════════════════════════════════ */
/* 以前这里是"副本 + 行号标注"（源改了副本不改，CI 不报）。现在直接调用
 * pwm_map_control_cmd()，常量 PWM_CENTER_US / PWM_MAX_STEER_RAD 也来自头文件。 */

/* ══════════════════════════════════════════════════════════ */
/* IMU Driver Tests                                           */
/* ══════════════════════════════════════════════════════════ */

static void test_imu_parse_basic(void) {
    TEST("imu parse 'ax,ay,az,gx,gy,gz,temp'");
    ImuData imu;
    int rc = parse_imu_line_for_test("0.1,0.2,9.8,0.01,0.02,0.03,25.5", &imu);
    ASSERT(rc == 0, "should succeed on valid line");
    ASSERT_NEAR(imu.accel_x, 0.1, 1e-6, "ax mismatch");
    ASSERT_NEAR(imu.accel_y, 0.2, 1e-6, "ay mismatch");
    ASSERT_NEAR(imu.accel_z, 9.8, 1e-6, "az mismatch");
    ASSERT_NEAR(imu.gyro_x, 0.01, 1e-6, "gx mismatch");
    ASSERT_NEAR(imu.gyro_y, 0.02, 1e-6, "gy mismatch");
    ASSERT_NEAR(imu.gyro_z, 0.03, 1e-6, "gz mismatch");
    ASSERT_NEAR(imu.temperature, 25.5, 1e-6, "temp mismatch");
    PASS();
}

static void test_imu_parse_negative_values(void) {
    TEST("imu parse negative floats (heavy braking / reverse rotation)");
    ImuData imu;
    int rc = parse_imu_line_for_test("-3.5,-1.2,-9.8,-0.5,-0.3,-2.1,-10.0", &imu);
    ASSERT(rc == 0, "should succeed");
    ASSERT_NEAR(imu.accel_x, -3.5, 1e-6, "ax should be negative");
    ASSERT_NEAR(imu.accel_z, -9.8, 1e-6, "az should be -9.8 (inverted)");
    ASSERT_NEAR(imu.gyro_z, -2.1, 1e-6, "gz should be -2.1 (CCW rotation)");
    ASSERT_NEAR(imu.temperature, -10.0, 1e-6, "temp should be -10");
    PASS();
}

static void test_imu_parse_whitespace_and_crlf(void) {
    TEST("imu parse tolerates spaces / CR / LF");
    ImuData imu;
    int rc = parse_imu_line_for_test("  1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0\r\n", &imu);
    ASSERT(rc == 0, "should tolerate leading space + CR/LF");
    ASSERT_NEAR(imu.accel_x, 1.0, 1e-6, "ax mismatch");
    ASSERT_NEAR(imu.temperature, 7.0, 1e-6, "temp mismatch");
    PASS();
}

static void test_imu_parse_too_few_fields(void) {
    TEST("imu parse rejects too few fields");
    ImuData imu;
    int rc = parse_imu_line_for_test("1.0,2.0,3.0", &imu);
    ASSERT(rc == -1, "should reject 3-field line (need 7)");
    PASS();
}

static void test_imu_parse_empty_line(void) {
    TEST("imu parse rejects empty / whitespace-only line");
    ImuData imu;
    ASSERT(parse_imu_line_for_test("", &imu) == -1, "empty line should fail");
    ASSERT(parse_imu_line_for_test("   \t  ", &imu) == -1, "whitespace-only should fail");
    ASSERT(parse_imu_line_for_test(NULL, &imu) == -1, "NULL line should fail");
    ASSERT(parse_imu_line_for_test("1,2,3,4,5,6,7", NULL) == -1, "NULL out should fail");
    PASS();
}

static void test_imu_parse_non_numeric(void) {
    TEST("imu parse rejects non-numeric field");
    ImuData imu;
    int rc = parse_imu_line_for_test("abc,2.0,3.0,4.0,5.0,6.0,7.0", &imu);
    ASSERT(rc == -1, "non-numeric first field should fail");
    PASS();
}

static void test_imu_synthetic_static_gravity(void) {
    TEST("imu synthetic: accel_z ≈ gravity at rest");
    ImuData imu;
    make_synthetic_imu_for_test(&imu, 9.80665);
    /* accel_z 必须接近重力（±0.02 噪声范围） */
    ASSERT(fabs(imu.accel_z - 9.80665) < 0.02, "accel_z should be ≈ gravity (got %.4f)", imu.accel_z);
    /* 水平轴加速度远小于重力 */
    ASSERT(fabs(imu.accel_x) < 0.02, "accel_x should be near 0 (got %.4f)", imu.accel_x);
    ASSERT(fabs(imu.accel_y) < 0.02, "accel_y should be near 0 (got %.4f)", imu.accel_y);
    /* 角速度应接近 0（±0.001 范围） */
    ASSERT(fabs(imu.gyro_x) < 0.002, "gyro_x should be near 0 (got %.5f)", imu.gyro_x);
    ASSERT(fabs(imu.gyro_z) < 0.002, "gyro_z should be near 0 (got %.5f)", imu.gyro_z);
    /* 温度应在 25°C 附近（±0.2） */
    ASSERT(fabs(imu.temperature - 25.0) < 0.3, "temp should be ≈ 25°C (got %.2f)", imu.temperature);
    PASS();
}

static void test_imu_synthetic_custom_gravity(void) {
    TEST("imu synthetic: respects custom gravity (moon = 1.62)");
    ImuData imu;
    make_synthetic_imu_for_test(&imu, 1.62);
    ASSERT(fabs(imu.accel_z - 1.62) < 0.02, "accel_z should track custom gravity (got %.4f)", imu.accel_z);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* SLAM (dead reckoning dry-run circle) Tests                  */
/* ══════════════════════════════════════════════════════════ */

static void test_slam_circle_pose_t0(void) {
    TEST("slam dry-run circle at t=0: (R, 0), heading=π/2");
    Pose2D pose;
    slam_dry_run_pose(0, 20, 10.0f, &pose);
    ASSERT_NEAR(pose.x, 10.0, 1e-4, "x should be R at t=0");
    ASSERT_NEAR(pose.y, 0.0, 1e-4, "y should be 0 at t=0");
    ASSERT_NEAR(pose.heading, M_PI / 2.0, 1e-4, "heading should be π/2 at t=0");
    /* 合成 dry-run 轨迹不是收敛定位（⑫ 失效语义：converged 真实语义） */
    ASSERT(!pose.converged, "dry-run synthetic pose must NOT claim converged");
    ASSERT(pose.source == 2u, "source should be POSE_SOURCE_SLAM=2");
    PASS();
}

static void test_slam_circle_pose_quarter(void) {
    TEST("slam dry-run circle at t≈π/2s: near top of circle, on-circle");
    /* 20Hz 离散采样无法精确命中 t=π/2≈1.5708s（需 poses_published=31.4），
     * 取最近的整数样本 poses_published=31 → t=1.55s。
     * 此时 x=10*cos(1.55)≈0.208, y=10*sin(1.55)≈9.998 —— 量化误差是
     * 采样的固有性质，不是 bug。改用「在圆上」不变量 + 位置方向断言更稳健。 */
    Pose2D pose;
    slam_dry_run_pose(31, 20, 10.0f, &pose);
    /* 不变量：x² + y² = R²，对任意 t 恒成立（验证圆参数化正确） */
    float r2 = pose.x * pose.x + pose.y * pose.y;
    ASSERT_NEAR(r2, 100.0f, 0.1f, "should be on circle of radius 10 (|pos|²=%.4f)", r2);
    /* 方向断言：四分之一圈处 y 接近峰值 R，x 接近 0 */
    ASSERT(pose.y > 9.9f, "y should be near R=10 at quarter circle (got %.4f)", pose.y);
    ASSERT(fabs(pose.x) < 0.3f, "x should be near 0 at quarter circle (got %.4f)", pose.x);
    PASS();
}

static void test_slam_circle_pose_full_loop(void) {
    TEST("slam dry-run circle at t≈2πs: returns near start");
    /* 2π≈6.2832s，20Hz 下最近整数样本 poses_published=126 → t=6.3s。
     * sin(6.3)=0.0168 → y=0.168（量化误差，非 bug）。用 on-circle 不变量
     * +「回到起点附近」断言。 */
    Pose2D pose_start, pose_end;
    slam_dry_run_pose(0, 20, 10.0f, &pose_start);
    slam_dry_run_pose(126, 20, 10.0f, &pose_end);
    /* 不变量：绕一圈后仍在圆上 */
    float r2 = pose_end.x * pose_end.x + pose_end.y * pose_end.y;
    ASSERT_NEAR(r2, 100.0f, 0.1f, "should still be on circle after full loop (|pos|²=%.4f)", r2);
    /* 回到起点附近（x≈R, y≈0），容差容纳 20Hz 量化误差（≤0.25m） */
    ASSERT_NEAR(pose_end.x, 10.0f, 0.3f, "x should return near R after full loop");
    ASSERT(fabs(pose_end.y) < 0.3f, "y should return near 0 after full loop (got %.4f)", pose_end.y);
    PASS();
}

static void test_slam_circle_pose_convergence_flag(void) {
    TEST("slam dry-run: cov_xx/yy/hh are constant 0.1/0.1/0.05");
    Pose2D pose;
    for (int i = 0; i < 5; i++) {
        slam_dry_run_pose((uint64_t)i * 20, 20, 10.0f, &pose);
        ASSERT_NEAR(pose.cov_xx, 0.1, 1e-6, "cov_xx should be constant 0.1");
        ASSERT_NEAR(pose.cov_yy, 0.1, 1e-6, "cov_yy should be constant 0.1");
        ASSERT_NEAR(pose.cov_hh, 0.05, 1e-6, "cov_hh should be constant 0.05");
    }
    PASS();
}

static void test_slam_heading_normalize_basic(void) {
    TEST("slam heading normalize wraps to [-π, π]");
    /* 4π → 0 */
    ASSERT_NEAR(slam_wrap_pi(4.0f * (float)M_PI), 0.0f, 1e-5, "4π → 0");
    /* 3π/2 → -π/2 */
    ASSERT_NEAR(slam_wrap_pi(1.5f * (float)M_PI), -0.5f * (float)M_PI, 1e-5, "3π/2 → -π/2");
    /* -3π/2 → π/2 */
    ASSERT_NEAR(slam_wrap_pi(-1.5f * (float)M_PI), 0.5f * (float)M_PI, 1e-5, "-3π/2 → π/2");
    PASS();
}

static void test_slam_heading_normalize_in_range(void) {
    TEST("slam heading normalize: in-range values unchanged");
    float test_vals[] = { 0.0f, 0.5f, -0.5f, (float)M_PI, -(float)M_PI, 1.0f, -1.0f };
    for (size_t i = 0; i < sizeof(test_vals)/sizeof(test_vals[0]); i++) {
        float v = test_vals[i];
        /* M_PI 本身和 -M_PI 本身按定义是合法范围（≤π / ≥-π），不变 */
        ASSERT_NEAR(slam_wrap_pi(v), v, 1e-6, "in-range value should be unchanged");
    }
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Actuator PWM (ControlCmd → PWM mapping) Tests               */
/* ══════════════════════════════════════════════════════════ */

static void test_pwm_throttle_full_forward(void) {
    TEST("pwm: throttle=+1.0 → esc=2000μs (full forward)");
    int esc, steer;
    pwm_map_control_cmd(1.0, 0.0, 0.0, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 2000, "throttle +1 should map to 2000μs");
    ASSERT_EQ(steer, 1500, "steering 0 should map to 1500μs");
    PASS();
}

static void test_pwm_throttle_full_reverse(void) {
    TEST("pwm: throttle=-1.0 → esc=1000μs (full reverse / brake)");
    int esc, steer;
    pwm_map_control_cmd(-1.0, 0.0, 0.0, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1000, "throttle -1 should map to 1000μs");
    PASS();
}

static void test_pwm_brake_full(void) {
    TEST("pwm: brake=1.0 → esc=1000μs (full brake)");
    int esc, steer;
    pwm_map_control_cmd(0.0, 1.0, 0.0, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1000, "brake=1 should map to 1000μs (reverse of throttle)");
    PASS();
}

static void test_pwm_brake_overrides_throttle(void) {
    TEST("pwm: brake>0.01 overrides throttle (priority safety)");
    /* 源文件 actuator_pwm_node.c:280 用 `else if (brake > 0.01)` 走刹车路径，
     * 即 throttle 路径被忽略。这是安全设计：刹车时油门信号被丢弃。 */
    int esc, steer;
    pwm_map_control_cmd(1.0, 0.5, 0.0, 0, 500.0, 500.0, &esc, &steer);
    /* brake=0.5 → esc = 1500 - 0.5*500 = 1250, 不是 2000 */
    ASSERT_EQ(esc, 1250, "brake should override throttle (esc=1250, not 2000)");
    PASS();
}

static void test_pwm_e_stop_overrides_all(void) {
    TEST("pwm: emergency_stop forces esc=1500μs (neutral)");
    int esc, steer;
    /* e_stop 即使有 throttle / brake 也应该强制中位 */
    pwm_map_control_cmd(1.0, 1.0, 0.5, 1, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1500, "e_stop should force esc=1500 (neutral)");
    PASS();
}

static void test_pwm_steering_max_left(void) {
    TEST("pwm: steering=+0.22rad → steer=2000μs (full right)");
    /* 注意：源文件 actuator_pwm_node.c:286-291 的实现是
     *   steer_norm = steering_rad / PWM_MAX_STEER_RAD
     *   steer_us = 1500 + steer_norm * steering_scale
     * steering_rad=+0.22 → steer_norm=+1.0 → steer_us=2000
     * 按舵机约定 2000μs 是"全右"。这里只验证映射不验证物理方向。 */
    int esc, steer;
    pwm_map_control_cmd(0.0, 0.0, 0.22, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(steer, 2000, "steering=+0.22rad should map to 2000μs");
    PASS();
}

static void test_pwm_steering_max_right(void) {
    TEST("pwm: steering=-0.22rad → steer=1000μs (full left)");
    int esc, steer;
    pwm_map_control_cmd(0.0, 0.0, -0.22, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(steer, 1000, "steering=-0.22rad should map to 1000μs");
    PASS();
}

static void test_pwm_steering_clamp(void) {
    TEST("pwm: steering beyond max is clamped to ±0.22rad equivalent");
    int esc, steer_over, steer_under;
    pwm_map_control_cmd(0.0, 0.0, 0.5, 0, 500.0, 500.0, &esc, &steer_over);
    pwm_map_control_cmd(0.0, 0.0, -0.5, 0, 500.0, 500.0, &esc, &steer_under);
    ASSERT_EQ(steer_over, 2000, "steering=+0.5rad should clamp to 2000μs");
    ASSERT_EQ(steer_under, 1000, "steering=-0.5rad should clamp to 1000μs");
    PASS();
}

static void test_pwm_zero_cmd_is_neutral(void) {
    TEST("pwm: zero throttle/brake/steer → both 1500μs (neutral)");
    int esc, steer;
    pwm_map_control_cmd(0.0, 0.0, 0.0, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1500, "zero cmd should produce esc=1500");
    ASSERT_EQ(steer, 1500, "zero cmd should produce steer=1500");
    PASS();
}

static void test_pwm_custom_scale(void) {
    TEST("pwm: custom throttle_scale=300 changes range to 1500±300");
    /* 真车场景：throttle_scale 可能不是默认的 500，验证参数确实生效 */
    int esc, steer;
    pwm_map_control_cmd(1.0, 0.0, 0.0, 0, 300.0, 300.0, &esc, &steer);
    ASSERT_EQ(esc, 1800, "throttle=1 with scale=300 should map to 1800μs");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Sensor Model: Weather Attenuation                          */
/* ══════════════════════════════════════════════════════════ */

/* 天气衰减改用抽出的 sensor_model_weather.{h,c}（与节点共用同一份实现）。
 * 以前这里是"副本 + 行号标注"，源改了副本不改时 CI 不报。 */

static void test_weather_attenuation_clear(void) {
    TEST("sensor_model: clear weather 200m vis -> 0.0 att");
    double att = sensor_model_weather_attenuation(200.0, "clear");
    ASSERT_NEAR(att, 0.0, 1e-6, "clear weather with 200m visibility should have 0 attenuation");
    PASS();
}

static void test_weather_attenuation_fog(void) {
    TEST("sensor_model: fog 50m vis -> 0.75 att");
    double att = sensor_model_weather_attenuation(50.0, "fog");
    ASSERT_NEAR(att, 0.75, 1e-6, "50m visibility in fog should have 0.75 attenuation");
    PASS();
}

static void test_weather_attenuation_rain_floor(void) {
    TEST("sensor_model: rain with high vis -> min 0.30 att");
    double att = sensor_model_weather_attenuation(200.0, "rain");
    ASSERT_NEAR(att, 0.30, 1e-6, "rain should enforce minimum 0.30 attenuation");
    PASS();
}

static void test_weather_attenuation_dense_fog(void) {
    TEST("sensor_model: dense fog clamp -> 0.90 att");
    double att = sensor_model_weather_attenuation(5.0, "dense_fog");
    ASSERT_NEAR(att, 0.90, 1e-6, "extreme low vis should clamp factor to 0.1, att to 0.90");
    PASS();
}

/* ── 方向一：相机退化（visibility × weather contrast × lighting − glare）── */
static void test_camera_degradation_clear_day(void) {
    TEST("camera degradation: clear/day/200m → effective 1.0");
    SensorCameraDegradation d = sensor_model_camera_degradation(200.0, "clear", "day");
    ASSERT_NEAR(d.visibility, 1.0, 1e-6, "200m visibility = full");
    ASSERT_NEAR(d.contrast, 1.0, 1e-6, "clear weather = full contrast");
    ASSERT_NEAR(d.lighting, 1.0, 1e-6, "day = full lighting");
    ASSERT_NEAR(d.glare, 0.0, 1e-6, "day has no glare");
    ASSERT_NEAR(d.effective, 1.0, 1e-6, "clear day must be un-degraded");
    PASS();
}

static void test_camera_degradation_night_fog(void) {
    TEST("camera degradation: fog/night 200m → 0.45*0.30 = 0.135");
    SensorCameraDegradation d = sensor_model_camera_degradation(200.0, "dense_fog", "night");
    ASSERT_NEAR(d.contrast, 0.45, 1e-6, "fog contrast must be 0.45");
    ASSERT_NEAR(d.lighting, 0.30, 1e-6, "night lighting must be 0.30");
    ASSERT_NEAR(d.effective, 0.135, 1e-6, "fog×night must multiply");
    PASS();
}

static void test_camera_degradation_dusk_glare(void) {
    TEST("camera degradation: dusk 逆光 → 0.65 − 0.15 = 0.50；大小写不敏感");
    SensorCameraDegradation d = sensor_model_camera_degradation(200.0, "Clear", "DUSK");
    ASSERT_NEAR(d.glare, 0.15, 1e-6, "dusk must carry glare loss");
    ASSERT_NEAR(d.effective, 0.50, 1e-6, "dusk effective = lighting − glare");
    PASS();
}

static void test_camera_degradation_monotonic_and_floor(void) {
    TEST("camera degradation: 能见度↑ → effective 不降；极端输入有地板");
    SensorCameraDegradation far_d = sensor_model_camera_degradation(200.0, "clear", "day");
    SensorCameraDegradation mid_d = sensor_model_camera_degradation(50.0, "clear", "day");
    SensorCameraDegradation low_d = sensor_model_camera_degradation(1.0, "clear", "day");
    ASSERT(far_d.effective >= mid_d.effective && mid_d.effective >= low_d.effective,
           "effective must be monotonic in visibility");
    SensorCameraDegradation bad = sensor_model_camera_degradation(-5.0, "fog", "night");
    ASSERT(bad.effective >= 0.05, "extreme degradation must clamp to floor 0.05");
    ASSERT(bad.visibility >= 0.1, "visibility factor floor 0.1");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Safety Control: Dynamic Arbiter                             */
/* ══════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════ */
/* 安全仲裁：改用抽出的 safety_arbiter.{h,c}（与节点共用同一份实现） */
/* ══════════════════════════════════════════════════════════ */
/* 以前这里维护 TestCmd + 仲裁函数两个副本（源改了不报）。现在直接调
 * safety_arbiter_apply()，输入用接口里的 SafetyArbiterCmd。节点私有的 ControlCmd
 * （含 speed/target/error/mode）不进这个模块 —— 节点侧只做一次字段映射。 */

static SafetyArbiterCmd make_cmd(double thr, double brk, double steer, int gear) {
    SafetyArbiterCmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.throttle = thr;
    cmd.brake = brk;
    cmd.steer = steer;
    cmd.gear = gear;
    return cmd;
}

static void test_arbiter_no_model(void) {
    TEST("arbiter: no model -> return rule command");
    SafetyArbiterCmd rule = make_cmd(0.4, 0.0, 0.05, 1);
    SafetyArbiterCmd model = make_cmd(0.8, 0.0, 0.15, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply(&rule, &model, 0, 0, &intervened);
    ASSERT_NEAR(out.steer, 0.05, 1e-6, "should keep rule steer");
    ASSERT_NEAR(out.throttle, 0.4, 1e-6, "should keep rule throttle");
    ASSERT_EQ(intervened, 0, "should not be intervened");
    PASS();
}

static void test_arbiter_degraded_fallback(void) {
    TEST("arbiter: degraded state -> fallback to rule command");
    SafetyArbiterCmd rule = make_cmd(0.3, 0.0, -0.02, 1);
    SafetyArbiterCmd model = make_cmd(0.7, 0.0, 0.08, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply(&rule, &model, 1, 1, &intervened);
    ASSERT_NEAR(out.steer, -0.02, 1e-6, "should fallback to rule steer");
    ASSERT_NEAR(out.throttle, 0.3, 1e-6, "should fallback to rule throttle");
    ASSERT_EQ(intervened, 0, "fallback mode not intervened");
    PASS();
}

static void test_arbiter_model_within_envelope(void) {
    TEST("arbiter: model in envelope (|d_steer| <= 0.12) -> accept");
    SafetyArbiterCmd rule = make_cmd(0.5, 0.0, 0.05, 1);
    SafetyArbiterCmd model = make_cmd(0.6, 0.0, 0.10, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.steer, 0.10, 1e-6, "should accept model steer");
    ASSERT_NEAR(out.throttle, 0.6, 1e-6, "should accept model throttle");
    ASSERT_EQ(intervened, 0, "should not intervene when within envelope");
    PASS();
}

static void test_arbiter_steer_reject(void) {
    TEST("arbiter: model steer deviates > 0.12 rad -> reject to rule");
    SafetyArbiterCmd rule = make_cmd(0.5, 0.0, 0.0, 1);
    SafetyArbiterCmd model = make_cmd(0.5, 0.0, 0.18, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.steer, 0.0, 1e-6, "excessive steer should be rejected to rule");
    ASSERT_EQ(intervened, 1, "should flag intervention");
    PASS();
}

static void test_arbiter_brake_priority(void) {
    TEST("arbiter: rule brake active -> enforce brake, throttle=0");
    SafetyArbiterCmd rule = make_cmd(0.0, 0.7, 0.02, 1);
    SafetyArbiterCmd model = make_cmd(0.5, 0.0, 0.03, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.brake, 0.7, 1e-6, "should enforce rule brake");
    ASSERT_NEAR(out.throttle, 0.0, 1e-6, "should clamp throttle to 0");
    ASSERT_EQ(intervened, 1, "should flag intervention");
    PASS();
}

static void test_arbiter_conf_gate(void) {
    TEST("arbiter: 模型置信度 < 0.5 → 回退规则并标记干预");
    SafetyArbiterCmd rule = make_cmd(0.5, 0.0, 0.00, 1);
    SafetyArbiterCmd model = make_cmd(0.8, 0.0, 0.02, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply_ex(
        &rule, &model, 1, 0, 0.20, SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "low confidence must fall back to rule throttle");
    ASSERT_NEAR(out.steer, 0.0, 1e-6, "low confidence must fall back to rule steer");
    ASSERT_EQ(intervened, 1, "confidence rejection counts as intervention");

    /* 高置信度 + 包络内 → 采纳模型 */
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.90,
                                  SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.throttle, 0.8, 1e-6, "high confidence within envelope accepts model");
    ASSERT_EQ(intervened, 0, "no intervention when accepted");

    /* conf_min==0 关闭置信度门（旧入口兼容；负值是配置不可信，见 R3） */
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.0, 0.0, &intervened);
    ASSERT_NEAR(out.throttle, 0.8, 1e-6, "conf gate off must accept model throttle");

    /* NaN 置信度 = 不可判定 → 拒绝 */
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, NAN,
                                  SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "NaN confidence must be rejected");
    ASSERT_EQ(intervened, 1, "NaN confidence counts as intervention");
    PASS();
}

/* ⑭ 第一刀故障注入负例：原绕过路径必须被拒（fail-closed）。
 * kill control（rule 陈旧）/ NaN 注入 / L1 限速的纯逻辑面在此；
 * 节点级注入（伪机动帧 TTC、TOR 停驶）靠 safety 出口同口径代码路径，
 * 场景级验收见 fix-safety-arbiter 报告未验证项。 */
static void test_arbiter_nonfinite_fail_closed(void) {
    TEST("arbiter: NaN/Inf 整帧拒绝，throttle NaN 不得变 0.85、steer NaN 不得采纳");
    SafetyArbiterCmd rule = make_cmd(0.4, 0.0, 0.05, 1);
    int intervened = 0;
    /* 模型 throttle NaN：旧 fmin(NaN,cap)=cap → 油门 0.85 */
    SafetyArbiterCmd model = make_cmd(NAN, 0.0, 0.05, 1);
    SafetyArbiterCmd out = safety_arbiter_apply_ex(
        &rule, &model, 1, 0, 0.95, SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.throttle, 0.4, 1e-6, "model throttle NaN must fall back to rule, not 0.85");
    ASSERT_EQ(intervened, 1, "non-finite model counts as intervention");
    /* 模型 steer NaN：旧 delta 比较恒假 → 采纳 NaN */
    model = make_cmd(0.8, 0.0, NAN, 1);
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.95,
                                  SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.steer, 0.05, 1e-6, "model steer NaN must fall back to rule steer");
    ASSERT_NEAR(out.throttle, 0.4, 1e-6, "whole model frame rejected on steer NaN");
    /* 模型 brake Inf */
    model = make_cmd(0.8, INFINITY, 0.05, 1);
    out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.throttle, 0.4, 1e-6, "model brake Inf must fall back to rule");
    /* 规则主干 NaN：无可回退基线 → 紧急刹，不得滑行/满左打 */
    SafetyArbiterCmd bad_rule = make_cmd(NAN, NAN, NAN, 1);
    model = make_cmd(0.8, 0.0, 0.0, 1);
    out = safety_arbiter_apply(&bad_rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.brake, 1.0, 1e-6, "non-finite rule must emergency brake");
    ASSERT_NEAR(out.throttle, 0.0, 1e-6, "non-finite rule throttle must be 0");
    ASSERT_NEAR(out.steer, 0.0, 1e-6, "non-finite rule steer must be 0, not full lock");
    ASSERT_EQ(intervened, 1, "non-finite rule counts as intervention");
    /* rule NULL 同样紧急刹（旧行为全零滑行） */
    out = safety_arbiter_apply(NULL, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.brake, 1.0, 1e-6, "NULL rule must emergency brake");
    PASS();
}

static void test_rule_stale_and_degrade_limit(void) {
    TEST("arbiter: rule 陈旧 >=100ms 判陈旧；L1 限速 0 哨兵兜底");
    /* kill control：rule 停发后模型帧到达时距上次 rule >=100ms → 紧急刹路径 */
    ASSERT_EQ(safety_rule_is_stale(1000000ULL, 900001ULL), 0,
              "rule age 99999us still fresh");
    ASSERT_EQ(safety_rule_is_stale(1000000ULL, 900000ULL), 1,
              "rule age exactly 100ms is stale");
    ASSERT_EQ(safety_rule_is_stale(1000000ULL, 0ULL), 1,
              "rule never arrived (cortex without control) is stale");
    ASSERT_EQ(safety_rule_is_stale(500ULL, 1000ULL), 1,
              "clock rollback is stale (fail-closed)");
    /* L1 限速落地：action 给 0/NaN/Inf 不得不限速 */
    ASSERT_NEAR(safety_degrade_speed_limit(1, 0.0), SAFETY_L1_SPEED_LIMIT_MPS, 1e-6,
                "L1 with 0 sentinel must use default limit");
    ASSERT_NEAR(safety_degrade_speed_limit(1, NAN), SAFETY_L1_SPEED_LIMIT_MPS, 1e-6,
                "L1 with NaN limit must use default limit");
    ASSERT_NEAR(safety_degrade_speed_limit(1, 5.0), 5.0, 1e-6,
                "L1 explicit limit respected");
    ASSERT_NEAR(safety_degrade_speed_limit(2, 0.0), SAFETY_L2_SPEED_LIMIT_MPS, 1e-6,
                "L2 crawl default");
    ASSERT_NEAR(safety_degrade_speed_limit(3, 8.0), 0.0, 1e-6, "L3 stop");
    ASSERT_NEAR(safety_degrade_speed_limit(0, 0.0), -1.0, 1e-6, "L0 unlimited");
    ASSERT_NEAR(safety_degrade_speed_limit(9, 8.0), 0.0, 1e-6,
                "unknown level fail-closed stop");
    PASS();
}

/* ⑭ R2 负例：两席亲跑绕过路径必须被拒。 */
static void test_arbiter_r2_range_and_light_brake(void) {
    TEST("arbiter R2: 越界整帧拒绝 + 轻刹不被模型全油门覆盖 + brake 取 max");
    SafetyArbiterCmd rule = make_cmd(0.0, 0.04, 0.0, 1);
    SafetyArbiterCmd model = make_cmd(0.85, 0.0, 0.0, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply_ex(
        &rule, &model, 1, 0, 0.95, SAFETY_ARBITER_MODEL_CONF_MIN, &intervened);
    ASSERT_NEAR(out.brake, 0.04, 1e-6, "light rule brake must survive (brake=max)");
    ASSERT_NEAR(out.throttle, 0.0, 1e-6, "model throttle must not cancel light braking");
    /* 模型 brake 更大时取模型 brake */
    rule = make_cmd(0.5, 0.0, 0.0, 1);
    model = make_cmd(0.5, 0.6, 0.0, 1);
    out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.brake, 0.6, 1e-6, "brake=max(rule,model)");
    /* 越界模型整帧回退：brake=-1 / throttle=2 / steer=2 */
    model = make_cmd(0.8, -1.0, 0.0, 1);
    out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "negative brake model must fall back");
    ASSERT_NEAR(out.brake, 0.0, 1e-6, "negative brake must not pass through");
    model = make_cmd(2.0, 0.0, 0.0, 1);
    out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "throttle>1 model must fall back");
    model = make_cmd(0.8, 0.0, 2.0, 1);
    out = safety_arbiter_apply(&rule, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.steer, 0.0, 1e-6, "steer out of range must fall back");
    /* 越界 rule 无基线 → 紧急刹 */
    SafetyArbiterCmd bad = make_cmd(0.0, -1.0, 0.0, 1);
    out = safety_arbiter_apply(&bad, &model, 1, 0, &intervened);
    ASSERT_NEAR(out.brake, 1.0, 1e-6, "out-of-range rule must emergency brake");
    /* conf_min 非有限/>1 不得静默关门 */
    model = make_cmd(0.8, 0.0, 0.0, 1);
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.95, NAN, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "NaN conf_min must fall back, not disable gate");
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.95, 2.0, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "conf_min>1 must fall back");
    /* 参数范围校验 */
    ASSERT_EQ(safety_param_in_range(INFINITY, 0.0, 1.0), 0, "Inf param rejected");
    ASSERT_EQ(safety_param_in_range(0.0, 0.0, 1.0), 0, "zero conf_min rejected at config");
    ASSERT_EQ(safety_param_in_range(0.5, 0.0, 1.0), 1, "valid param accepted");
    PASS();
}

static void test_timeout_watchdog_latch_r2(void) {
    TEST("watchdog R2: latch 复位后第二次超时照样触发；双死 fail-closed；新鲜停稳豁免");
    SafetyTimeoutWatchdog wd = {0};
    /* 运动中超时触发一次，latch 内不重复 */
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd, 3000001ULL, 1000000ULL, 1, 5.0, 2000000ULL), 1,
              "first timeout fires");
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd, 4000000ULL, 1000000ULL, 1, 5.0, 2000000ULL), 0,
              "latched, no repeat");
    /* 合法帧恢复复位 → 第二次超时再触发（旧 latch 一生一次） */
    safety_timeout_watchdog_on_message(&wd);
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd, 8000001ULL, 5000000ULL, 1, 5.0, 2000000ULL), 1,
              "second timeout after recovery fires again");
    /* 降级恢复复位同理 */
    safety_timeout_watchdog_on_recovered(&wd);
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd, 9000001ULL, 5000000ULL, 1, 5.0, 2000000ULL), 1,
              "timeout after degrade recovery fires again");
    /* 双死：状态不新鲜无法证明停稳 → 超时（旧 has_state=false 永不超时） */
    SafetyTimeoutWatchdog wd2 = {0};
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd2, 3000001ULL, 1000000ULL, 0, 0.0, 2000000ULL), 1,
              "unknown state must fail-closed timeout");
    /* 陈旧低速同样不可信 */
    SafetyTimeoutWatchdog wd3 = {0};
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd3, 3000001ULL, 1000000ULL, 0, 0.1, 2000000ULL), 1,
              "stale low speed must not prove stalled");
    /* 新鲜停稳豁免（红灯停发不判 L3） */
    SafetyTimeoutWatchdog wd4 = {0};
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd4, 9000000ULL, 1000000ULL, 1, 0.1, 2000000ULL), 0,
              "fresh stalled state exempt");
    /* 未超时不触发 */
    SafetyTimeoutWatchdog wd5 = {0};
    ASSERT_EQ(safety_timeout_watchdog_poll(&wd5, 2000000ULL, 1000000ULL, 1, 5.0, 2000000ULL), 0,
              "within timeout no fire");
    PASS();
}

static void test_automation_stop_latch_r2(void) {
    TEST("automation_stop R2: 空消息/缺字段不得清锁存；解除只认 false+ACTIVE；tor 陈旧升级");
    /* OFF 锁存 3：空 {} 不解锁 */
    ASSERT_EQ(safety_automation_stop_next(3, 0,0, 0,0,0, 0,0), 3, "empty msg keeps OFF latch");
    /* 旧版 active=false 不解锁 */
    ASSERT_EQ(safety_automation_stop_next(3, 0,0, 0,0,0, 1,0), 3, "legacy active=false keeps OFF");
    ASSERT_EQ(safety_automation_stop_next(1, 0,0, 0,0,0, 1,0), 1, "legacy active=false keeps takeover");
    /* automation_stop=false 缺 state 不解锁 */
    ASSERT_EQ(safety_automation_stop_next(3, 1,0, 0,0,0, 1,0), 3, "false without ACTIVE keeps latch");
    /* false + ACTIVE 解除 */
    ASSERT_EQ(safety_automation_stop_next(3, 1,0, 0,0,1, 1,0), 0, "false+ACTIVE clears");
    ASSERT_EQ(safety_automation_stop_next(1, 1,0, 0,0,1, 1,0), 0, "takeover reset clears");
    /* 进入各态 */
    ASSERT_EQ(safety_automation_stop_next(0, 1,1, 1,0,0, 1,0), 1, "takeover enters 1");
    ASSERT_EQ(safety_automation_stop_next(0, 1,1, 0,1,0, 1,0), 3, "OFF enters 3");
    ASSERT_EQ(safety_automation_stop_next(0, 1,1, 0,0,0, 1,1), 2, "MRM enters 2");
    /* 旧版 active=true 进 MRM、false 清 MRM */
    ASSERT_EQ(safety_automation_stop_next(0, 0,0, 0,0,0, 1,1), 2, "legacy active enters MRM");
    ASSERT_EQ(safety_automation_stop_next(2, 0,0, 0,0,0, 1,0), 0, "legacy inactive clears MRM");
    /* tor 心跳陈旧：0 升级 2，锁存保持，从未收到不升级 */
    ASSERT_EQ(safety_automation_stop_effective(0, 1, 0), 2, "stale tor escalates to MRM floor");
    ASSERT_EQ(safety_automation_stop_effective(3, 1, 0), 3, "stale tor keeps OFF latch");
    ASSERT_EQ(safety_automation_stop_effective(1, 1, 0), 1, "stale tor keeps takeover");
    ASSERT_EQ(safety_automation_stop_effective(0, 0, 0), 0, "no tor in pipeline: no escalation");
    ASSERT_EQ(safety_automation_stop_effective(0, 1, 1), 0, "fresh tor normal");
    /* 到达新鲜度 + 证据打包 */
    ASSERT_EQ(safety_arrival_is_fresh(1000000ULL, 500000ULL, 500000ULL), 1, "age==window fresh");
    ASSERT_EQ(safety_arrival_is_fresh(1000001ULL, 500000ULL, 500000ULL), 0, "age>window stale");
    ASSERT_EQ(safety_arrival_is_fresh(1000000ULL, 0ULL, 500000ULL), 0, "never arrived stale");
    unsigned long long packed = safety_evidence_pack(1, 123456789ULL);
    ASSERT_EQ(safety_evidence_maneuver(packed), 1, "evidence pack maneuver");
    ASSERT(safety_evidence_wall_us(packed) == 123456789ULL, "evidence pack timestamp");
    PASS();
}

/* ⑭ R3 负例：两席 R2 亲跑/代码亲核绕过路径必须被拒。 */
static void test_safety_r3_tor_shape_grace_conf(void) {
    TEST("safety R3: tor 形态门 + OFF 锁存单调 + 启动宽限 + conf_min 负值 + 日志限频");
    /* tor 形态：空/垃圾/类型错误不算心跳，合法字段才算 */
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "empty/garbage mrm must not refresh tor heartbeat");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(1,0), 1,
              "legacy active-only tor is shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,1), 1,
              "automation_stop bool is shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "R4: state-only (publish_tor shape) must not feed heartbeat");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "R4: takeover-only must not feed heartbeat");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "R4: takeover+state without stop/active bool not shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(1,1), 1,
              "real publish_mrm four-field shape accepted");

    /* OFF 锁存单调：矛盾 takeover 不得把 3 降回 1 释放全刹 */
    ASSERT_EQ(safety_automation_stop_next(3, 1,1, 1,0,0, 1,0), 3,
              "takeover msg must not clear OFF latch");
    ASSERT_EQ(safety_automation_stop_next(3, 1,1, 1,1,0, 1,0), 3,
              "takeover+OFF keeps OFF latch");
    ASSERT_EQ(safety_automation_stop_next(3, 1,1, 0,0,0, 1,1), 3,
              "MRM msg must not downgrade OFF latch");
    ASSERT_EQ(safety_automation_stop_next(3, 1,0, 0,0,1, 1,0), 0,
              "false+ACTIVE is the only OFF exit");
    /* 进入侧矛盾信号取最严：takeover+state=OFF -> 3 不是 1 */
    ASSERT_EQ(safety_automation_stop_next(0, 1,1, 1,1,0, 1,0), 3,
              "takeover+OFF entry resolves to OFF (most restrictive)");
    ASSERT_EQ(safety_automation_stop_next(1, 1,1, 1,1,0, 1,0), 3,
              "takeover state + OFF entry escalates to OFF");

    /* 启动宽限：首帧前窗内抑制、到期不抑制、首帧后不抑制、
     * 新鲜状态证明运动中不享宽限 */
    const unsigned long long t0 = 10000000ULL;
    ASSERT_EQ(safety_startup_grace_active(t0 + 3000000ULL, t0, 0, 0, 0.0), 1,
              "startup grace suppresses L3 before first frame");
    ASSERT_EQ(safety_startup_grace_active(t0 + SAFETY_STARTUP_GRACE_US, t0, 0, 0, 0.0), 0,
              "grace expiry: absent control still escalates");
    ASSERT_EQ(safety_startup_grace_active(t0 + 3000000ULL, t0, 1, 0, 0.0), 0,
              "after first frame no grace");
    ASSERT_EQ(safety_startup_grace_active(t0 + 3000000ULL, t0, 0, 1, 5.0), 0,
              "proven moving gets no grace");
    ASSERT_EQ(safety_startup_grace_active(t0 + 3000000ULL, t0, 0, 1, 0.1), 1,
              "fresh stalled within grace");
    ASSERT_EQ(safety_startup_grace_active(t0 - 1, t0, 0, 0, 0.0), 0,
              "clock rollback no grace");

    /* conf_min 负值不得静默关门（评审探针 conf_min=-1,conf=0 采纳油门） */
    SafetyArbiterCmd rule = make_cmd(0.5, 0.0, 0.0, 1);
    SafetyArbiterCmd model = make_cmd(0.8, 0.0, 0.0, 1);
    int intervened = 0;
    SafetyArbiterCmd out = safety_arbiter_apply_ex(
        &rule, &model, 1, 0, 0.0, -1.0, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6,
                "negative conf_min must fall back, not disable gate");
    ASSERT_EQ(intervened, 1, "negative conf_min counts as intervention");
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.0, -0.001, &intervened);
    ASSERT_NEAR(out.throttle, 0.5, 1e-6, "any negative conf_min falls back");
    /* conf_min==0 旧入口关门语义保留 */
    out = safety_arbiter_apply_ex(&rule, &model, 1, 0, 0.0, 0.0, &intervened);
    ASSERT_NEAR(out.throttle, 0.8, 1e-6, "conf_min==0 legacy gate-off kept");

    /* 日志限频：首打、窗内抑制、到期再打、回拨到期 */
    ASSERT_EQ(safety_log_rate_limit_due(1000000ULL, 0, SAFETY_LOG_RATE_LIMIT_US), 1,
              "first blocked log due");
    ASSERT_EQ(safety_log_rate_limit_due(2000000ULL, 1000000ULL,
                                        SAFETY_LOG_RATE_LIMIT_US), 0,
              "within rate-limit window suppressed");
    ASSERT_EQ(safety_log_rate_limit_due(1000000ULL + SAFETY_LOG_RATE_LIMIT_US,
                                        1000000ULL, SAFETY_LOG_RATE_LIMIT_US), 1,
              "after window due again");
    ASSERT_EQ(safety_log_rate_limit_due(500ULL, 1000000ULL,
                                        SAFETY_LOG_RATE_LIMIT_US), 1,
              "clock rollback due");
    PASS();
}

/* ⑭ R4 负例：两席 R3 一般级绕过/静默面必须被拒。 */
static void test_safety_r4_shape_grace_brake_range(void) {
    TEST("safety R4: 形态门 bool + 宽限周期制动 + fusion 量程");
    /* 形态门：真实 publish_mrm/旧版合格，publish_tor 误路由形态拒绝 */
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(1,1), 1,
              "publish_mrm four fields shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(1,0), 1,
              "legacy active-only shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,1), 1,
              "automation_stop-only shaped");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "state-only (publish_tor) must not refresh heartbeat");
    ASSERT_EQ(safety_mrm_message_is_tor_shaped(0,0), 0,
              "takeover+state without bool stop/active rejected");

    /* 宽限周期制动：陈旧阈值后首发、100ms 节拍、首帧/到期/运动中停 */
    const unsigned long long t0 = 20000000ULL;
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 50000ULL, t0, 0, 0, 0.0, 0), 0,
              "within rule-stale window no grace brake yet");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 100001ULL, t0, 0, 0, 0.0, 0), 1,
              "first grace brake after stale threshold");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 150000ULL, t0, 0, 0, 0.0,
                                              t0 + 100001ULL), 0,
              "grace brake rate-limited to 100ms");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 200001ULL, t0, 0, 0, 0.0,
                                              t0 + 100001ULL), 1,
              "grace brake repeats every 100ms");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 3000000ULL, t0, 1, 0, 0.0, 0), 0,
              "after first frame no grace brake");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + SAFETY_STARTUP_GRACE_US,
                                              t0, 0, 0, 0.0, 0), 0,
              "grace expiry hands over to watchdog, no grace brake");
    ASSERT_EQ(safety_startup_grace_brake_due(t0 + 3000000ULL, t0, 0, 1, 5.0, 0), 0,
              "proven moving: watchdog path, not grace brake");

    /* fusion 量程：合法位姿/UTM/多圈航向过，1e308 与越界拒 */
    ASSERT_EQ(safety_fusion_state_in_range(100.0, -50.0, 10.0, 1.57, 1, 5.0), 1,
              "normal fusion state in range");
    ASSERT_EQ(safety_fusion_state_in_range(500000.0, 9300000.0, 0.0, 0.0, 0, 0.0), 1,
              "UTM-scale coordinates in range");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, 5.0, 100.0, 0, 0.0), 1,
              "unwrapped multi-turn heading in range");
    ASSERT_EQ(safety_fusion_state_in_range(1e308, 0.0, 0.0, 0.0, 0, 0.0), 0,
              "x=1e308 rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, -1e308, 0.0, 0.0, 0, 0.0), 0,
              "y=-1e308 rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, 0.0, 1e308, 0, 0.0), 0,
              "heading=1e308 rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, 101.0, 0.0, 0, 0.0), 0,
              "v above range rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, -51.0, 0.0, 0, 0.0), 0,
              "v below range rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, 0.0, 0.0, 1, 1e308), 0,
              "z=1e308 rejected when present");
    ASSERT_EQ(safety_fusion_state_in_range(NAN, 0.0, 0.0, 0.0, 0, 0.0), 0,
              "NaN x rejected");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, INFINITY, 0.0, 0, 0.0), 0,
              "Inf v rejected");
    PASS();
}

/* ⑭ R5 负例：两席 R4 一般级（vehicle/state 同族入口、字段新鲜度、
 * 死参数）+ manual 第二写者共存第一刀。 */
static void test_safety_r5_vstate_fields_writer(void) {
    TEST("safety R5: vehicle/state 同口径 + 字段新鲜度 + 单写者锁存");
    /* vehicle/state 入口复用 fusion 量程单源：空帧在节点层因必填
     * 字段缺失被拒（x/y/spd/hdg 必填），此处锁量程/可选字段口径。 */
    ASSERT_EQ(safety_fusion_state_in_range(10.0, 20.0, 8.0, 0.5, 1, 0.0), 1,
              "legal vehicle/state truth frame in range");
    ASSERT_EQ(safety_fusion_state_in_range(0.0, 0.0, 1e308, 0.0, 0, 0.0), 0,
              "vehicle/state spd=1e308 rejected");
    ASSERT_EQ(safety_fusion_state_in_range(1e308, 0.0, 0.0, 0.0, 0, 0.0), 0,
              "vehicle/state x=1e308 rejected");
    ASSERT_EQ(safety_optional_field_in_range(0, 1e308, -1.0, 1.0), 1,
              "absent optional field is legal");
    ASSERT_EQ(safety_optional_field_in_range(1, 0.05, -SAFETY_ROAD_GRADE_ABS_MAX,
                                             SAFETY_ROAD_GRADE_ABS_MAX), 1,
              "legal road_grade in range");
    ASSERT_EQ(safety_optional_field_in_range(1, 1e308, -1.0, 1.0), 0,
              "road_grade=1e308 rejected when present");
    ASSERT_EQ(safety_optional_field_in_range(1, NAN, -10.0, 10.0), 0,
              "yaw_rate NaN rejected when present");
    ASSERT_EQ(safety_optional_field_in_range(1, 11.0, -SAFETY_YAW_RATE_ABS_MAX,
                                             SAFETY_YAW_RATE_ABS_MAX), 0,
              "yaw_rate above physical range rejected");
    ASSERT_EQ(safety_wheelbase_in_range(0.25), 1, "RC wheelbase in range");
    ASSERT_EQ(safety_wheelbase_in_range(2.7), 1, "real car wheelbase in range");
    ASSERT_EQ(safety_wheelbase_in_range(1e308), 0, "wheelbase=1e308 rejected");
    ASSERT_EQ(safety_wheelbase_in_range(0.0), 0, "wheelbase=0 rejected");
    ASSERT_EQ(safety_wheelbase_in_range(-2.7), 0, "negative wheelbase rejected");
    ASSERT_EQ(safety_wheelbase_in_range(INFINITY), 0, "Inf wheelbase rejected");

    /* 字段新鲜度：通道活着但速度字段冻结（尖峰持续丢弃）→ 不新鲜 */
    const unsigned long long now = 100000000ULL;
    ASSERT_EQ(safety_ego_fields_fresh(now, now - 100000ULL, now - 100000ULL), 1,
              "both ego fields fresh");
    ASSERT_EQ(safety_ego_fields_fresh(now, now - 100000ULL,
                                      now - SAFETY_EGO_FIELD_FRESH_US - 1ULL), 0,
              "frozen speed field (spike dropped) is stale despite live channel");
    ASSERT_EQ(safety_ego_fields_fresh(now, now - SAFETY_EGO_FIELD_FRESH_US - 1ULL,
                                      now - 100000ULL), 0,
              "stale pose field rejected");
    ASSERT_EQ(safety_ego_fields_fresh(now, 0, now - 100000ULL), 0,
              "never-adopted pose is not fresh");
    ASSERT_EQ(safety_ego_fields_fresh(now, now - 100000ULL, 0), 0,
              "never-adopted speed is not fresh");
    ASSERT_EQ(safety_arrival_is_fresh(now, now - 1000000ULL,
                                      SAFETY_GRADE_FRESH_US), 1,
              "grade within 2s fresh");
    ASSERT_EQ(safety_arrival_is_fresh(now, now - 3000000ULL,
                                      SAFETY_GRADE_FRESH_US), 0,
              "grade older than 2s stale -> zeroed");
    ASSERT_EQ(safety_arrival_is_fresh(now, now - 600000ULL,
                                      SAFETY_YAW_RATE_FRESH_US), 0,
              "yaw_rate older than 500ms stale -> zeroed");

    /* 单写者冲突锁存：见 foreign writer 镜像即锁存，单调不回退
     * （R6 起 foreign = control 的 control/raw_cmd/text） */
    ASSERT_EQ(safety_cmd_writer_conflict_next(0, 0), 0,
              "no foreign writer, manual may publish");
    ASSERT_EQ(safety_cmd_writer_conflict_next(0, 1), 1,
              "foreign raw_cmd/text seen -> conflict latched");
    ASSERT_EQ(safety_cmd_writer_conflict_next(1, 0), 1,
              "conflict latch monotonic after foreign writer stops");
    ASSERT_EQ(safety_cmd_writer_conflict_next(1, 1), 1,
              "conflict stays latched");
    PASS();
}

/* ⑭ R7：init 部分失败回滚的真实模式负例——先成功订阅 A 路，
 * 第二路订阅失败（NULL 回调，bus 拒绝），transport 必须传播
 * 失败 rc（旧实现吞 rc 恒报 0）；随后按回滚路径
 * transport_unsubscribe_ex 退订 A，再发布 A 不得再进回调
 * （残留回调 + dlclose = 跳入解除映射内存）。退订后系统仍
 * 可用：重新订阅 A 发布能收到。 */
static int g_r7_cb_count = 0;
static void r7_count_cb(const Message* msg, void* user_data) {
    (void)msg; (void)user_data;
    g_r7_cb_count++;
}
static void test_safety_r7_init_rollback_unsubscribe(void) {
    TEST("safety R7: subscribe rc propagation + rollback unsubscribe");
    MessageBus* bus = message_bus_create("r7_rollback");
    ASSERT(bus != NULL, "bus create");
    Transport* tr = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(tr != NULL, "transport create");
    g_r7_cb_count = 0;
    ASSERT_EQ(transport_subscribe(tr, "r7/topic_a", r7_count_cb, NULL), 0,
              "first subscribe ok");
    ASSERT(transport_subscribe(tr, "r7/topic_b", NULL, NULL) != 0,
                "second subscribe failure must propagate rc");
    ASSERT_EQ(transport_unsubscribe_ex(tr, "r7/topic_a", r7_count_cb, NULL),
              0, "rollback unsubscribe found");
    const char payload[] = "x";
    message_bus_publish(bus, "r7/topic_a", "r7_test", payload,
                        (uint32_t)sizeof(payload));
    usleep(100000);  /* bus 异步分发：等足窗口再断言无回调 */
    ASSERT_EQ(g_r7_cb_count, 0, "no callback after rollback unsubscribe");
    ASSERT_EQ(transport_subscribe(tr, "r7/topic_a", r7_count_cb, NULL), 0,
              "resubscribe after rollback ok");
    message_bus_publish(bus, "r7/topic_a", "r7_test", payload,
                        (uint32_t)sizeof(payload));
    for (int i = 0; i < 100 && g_r7_cb_count == 0; i++) usleep(10000);
    ASSERT_EQ(g_r7_cb_count, 1, "callback fires after resubscribe");
    ASSERT_EQ(transport_unsubscribe_ex(tr, "r7/topic_a", r7_count_cb, NULL),
              0, "cleanup unsubscribe");
    transport_destroy(tr);
    message_bus_destroy(bus);
    PASS();
}


/* ⑭ R8：失败订阅不得覆写既有 route 登记 + bridge 健康绿窗。
 * 真实形态：共享 transport 上同 topic 已有订阅者，bus 订阅表
 * 填满（256）后第二订阅者订阅失败——旧实现先覆写 route 单槽、
 * 失败回滚清 NULL，既有订阅者的登记被销毁，legacy 退订退化为
 * callback-only（同 cb 多 user_data 退错一个）。本负例同 cb 双
 * user_data 区分精确退订：route 登记的是 count1，legacy 退订
 * 必须只退 count1、count2 照常收；callback-only 回退会退掉先
 * 注册的 count2。拒绝后仍可用：释放一槽后失败者重订阅成功。 */
static void r8_count_cb(const Message* msg, void* user_data) {
    (void)msg;
    (*(int*)user_data)++;
}
static void r8_dummy_cb(const Message* msg, void* user_data) {
    (void)msg; (void)user_data;
}
static void test_safety_r8_failed_subscribe_route_bridge(void) {
    TEST("safety R8: failed subscribe keeps route + bridge health");
    /* bridge 健康口径四向：任务/桥缺一不健康 */
    ASSERT_EQ(safety_bridge_health_ok(0, 0), 0, "no task no bridge");
    ASSERT_EQ(safety_bridge_health_ok(0, 1), 0, "bridge flag alone not healthy");
    ASSERT_EQ(safety_bridge_health_ok(1, 0), 0, "init done bridge not built");
    ASSERT_EQ(safety_bridge_health_ok(1, 1), 1, "task + bridge healthy");

    MessageBus* bus = message_bus_create("r8_route");
    ASSERT(bus != NULL, "bus create");
    Transport* tr = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(tr != NULL, "transport create");
    int count1 = 0, count2 = 0, count_b = 0;
    /* count2 先注册（callback-only 回退会先退它），count1 经
     * transport 注册并登记 route。 */
    ASSERT_EQ(message_bus_subscribe(bus, "r8/shared", r8_count_cb, &count2),
              0, "pre-existing same-cb subscriber");
    ASSERT_EQ(transport_subscribe(tr, "r8/shared", r8_count_cb, &count1),
              0, "route-registered subscriber");
    static int fill_ids[254];
    for (int i = 0; i < 254; i++)
        ASSERT_EQ(message_bus_subscribe(bus, "r8/fill", r8_dummy_cb,
                                        &fill_ids[i]),
                  0, "fill bus subscriber table");
    /* 表满（2+254=256）：第二订阅者失败且不得动 route 登记 */
    ASSERT(transport_subscribe(tr, "r8/shared", r8_count_cb, &count_b) != 0,
           "full-table subscribe must fail with rc");
    const char payload[] = "x";
    message_bus_publish(bus, "r8/shared", "r8_test", payload,
                        (uint32_t)sizeof(payload));
    for (int i = 0; i < 100 && (count1 == 0 || count2 == 0); i++)
        usleep(10000);
    ASSERT_EQ(count1, 1, "existing subscriber still receives after failure");
    ASSERT_EQ(count2, 1, "same-cb subscriber still receives");
    ASSERT_EQ(count_b, 0, "failed subscriber receives nothing");
    /* legacy 退订靠 route 登记精确退 count1，不误退 count2 */
    ASSERT_EQ(transport_unsubscribe(tr, "r8/shared", r8_count_cb), 0,
              "legacy unsubscribe via intact route");
    message_bus_publish(bus, "r8/shared", "r8_test", payload,
                        (uint32_t)sizeof(payload));
    for (int i = 0; i < 100 && count2 < 2; i++) usleep(10000);
    usleep(50000);
    ASSERT_EQ(count1, 1, "route-registered subscriber exactly removed");
    ASSERT_EQ(count2, 2, "same-cb other user_data not wrongly removed");
    /* 拒绝后仍可用：释放一槽，失败者重订阅成功并收到 */
    ASSERT_EQ(message_bus_unsubscribe_ex(bus, "r8/fill", r8_dummy_cb,
                                         &fill_ids[0]),
              0, "free one subscriber slot");
    ASSERT_EQ(transport_subscribe(tr, "r8/shared", r8_count_cb, &count_b),
              0, "resubscribe after failure ok");
    message_bus_publish(bus, "r8/shared", "r8_test", payload,
                        (uint32_t)sizeof(payload));
    for (int i = 0; i < 100 && count_b == 0; i++) usleep(10000);
    ASSERT_EQ(count_b, 1, "resubscribed callback fires");
    ASSERT_EQ(transport_unsubscribe_ex(tr, "r8/shared", r8_count_cb, &count_b),
              0, "cleanup unsubscribe b");
    ASSERT_EQ(message_bus_unsubscribe_ex(bus, "r8/shared", r8_count_cb,
                                         &count2),
              0, "cleanup unsubscribe count2");
    transport_destroy(tr);
    message_bus_destroy(bus);
    PASS();
}

/* ⑭ R9：route 预留封回滚窗投递。R8 的 bus 先订阅、route 后
 * 登记在 route 表满时靠退订回滚，回滚窗内失败订阅仍收到投递
 * （评审并发发布亲跑实锤）。本负例真实模式：route 表填满后
 * 发布线程持续发新 topic、200 次订阅全部失败且零投递；另验
 * bus 失败释放预留后槽位可被另一新 topic 复用（预留不漏容量），
 * 拒绝后系统仍可用。 */
static volatile int g_r9_pub_stop;
typedef struct { MessageBus* bus; const char* topic; } R9PubArg;
static void* r9_publisher(void* arg) {
    R9PubArg* a = (R9PubArg*)arg;
    const char payload[] = "x";
    while (!g_r9_pub_stop) {
        message_bus_publish(a->bus, a->topic, "r9_test", payload,
                            (uint32_t)sizeof(payload));
        usleep(100);
    }
    return NULL;
}
static void test_safety_r9_route_reservation(void) {
    TEST("safety R9: route reservation, failed subscribe zero delivery");
    MessageBus* bus = message_bus_create("r9_route");
    ASSERT(bus != NULL, "bus create");
    Transport* tr = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(tr != NULL, "transport create");
    static int route_ids[127];
    char topic[64];
    for (int i = 0; i < 127; i++) {
        snprintf(topic, sizeof(topic), "r9/route_%d", i);
        ASSERT_EQ(transport_subscribe(tr, topic, r8_dummy_cb, &route_ids[i]),
                  0, "fill route table to 127");
    }
    /* bus 订阅表填满（127+129=256）：新 topic 预留 route 后 bus
     * 失败，预留必须释放。 */
    static int fill_ids[129];
    for (int i = 0; i < 129; i++)
        ASSERT_EQ(message_bus_subscribe(bus, "r9/fill", r8_dummy_cb,
                                        &fill_ids[i]),
                  0, "fill bus subscriber table");
    int count_res = 0, count_other = 0, count_third = 0;
    ASSERT(transport_subscribe(tr, "r9/reserved", r8_count_cb,
                               &count_res) != 0,
           "bus-full subscribe must fail with rc");
    /* 释放 bus 槽后另一新 topic 须能用上释放的 route 槽（第 128） */
    ASSERT_EQ(message_bus_unsubscribe_ex(bus, "r9/fill", r8_dummy_cb,
                                         &fill_ids[0]),
              0, "free one bus slot");
    ASSERT_EQ(transport_subscribe(tr, "r9/other", r8_count_cb, &count_other),
              0, "released reservation slot reusable");
    const char payload[] = "x";
    message_bus_publish(bus, "r9/other", "r9_test", payload,
                        (uint32_t)sizeof(payload));
    for (int i = 0; i < 100 && count_other == 0; i++) usleep(10000);
    ASSERT_EQ(count_other, 1, "reused-slot subscriber receives");
    ASSERT_EQ(count_res, 0, "bus-failed subscriber receives nothing");
    /* route 表已满（128）：腾出 bus 余量后并发发布锤击新 topic，
     * 订阅须在 bus 前失败、零投递（旧回滚窗会漏投）。 */
    for (int i = 1; i <= 10; i++)
        ASSERT_EQ(message_bus_unsubscribe_ex(bus, "r9/fill", r8_dummy_cb,
                                             &fill_ids[i]),
                  0, "free bus headroom");
    R9PubArg pub_arg = { bus, "r9/third" };
    g_r9_pub_stop = 0;
    pthread_t pub_th;
    ASSERT_EQ(pthread_create(&pub_th, NULL, r9_publisher, &pub_arg), 0,
              "publisher thread");
    for (int i = 0; i < 200; i++)
        ASSERT(transport_subscribe(tr, "r9/third", r8_count_cb,
                                   &count_third) != 0,
               "route-full subscribe must fail with rc");
    g_r9_pub_stop = 1;
    pthread_join(pub_th, NULL);
    usleep(50000);
    ASSERT_EQ(count_third, 0, "route-full failed subscriber zero delivery");
    transport_destroy(tr);
    message_bus_destroy(bus);
    PASS();
}


/* ⑭ R10：空/超长 topic 身份域。route 表以 topic[0]=='\0' 标记
 * 预留释放的空槽，空 topic 条目与空槽不可区分、会被下一 topic
 * 复用覆盖；超长 topic 截断存储却按全名 strcmp 查找，重复订阅
 * 建多条 route 吃满表、publish/unsubscribe 永远匹配不上，且仅
 * 尾部不同的两个 topic 在 bus 层碰撞。transport 全部公开入口
 * 须在副作用前拒绝空/≥64 字节 topic（publish 侧 "*" 同拒），
 * 63 字节边界照常可用，拒绝后系统仍可用、route 容量不被吃。 */
static int g_r10_release_count = 0;
static void r10_release_cb(void* data, void* user_data) {
    (void)data; (void)user_data;
    g_r10_release_count++;
}
static void test_safety_r10_topic_identity_domain(void) {
    TEST("safety R10: empty/overlong topic identity domain");
    MessageBus* bus = message_bus_create("r10_topic");
    ASSERT(bus != NULL, "bus create");
    Transport* tr = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(tr != NULL, "transport create");

    char topic63[MSG_BUS_MAX_TOPIC_LEN];
    memset(topic63, 'a', sizeof(topic63) - 1);
    topic63[sizeof(topic63) - 1] = '\0';          /* 恰 63 字节：合法边界 */
    char topic64[MSG_BUS_MAX_TOPIC_LEN + 1];
    memset(topic64, 'b', sizeof(topic64) - 1);
    topic64[sizeof(topic64) - 1] = '\0';          /* 恰 64 字节：超长 */
    char long_a[80], long_b[80];
    memset(long_a, 'c', 63);
    memcpy(long_a + 63, "/a", 3);                 /* 与 long_b 仅尾部不同 */
    memset(long_b, 'c', 63);
    memcpy(long_b + 63, "/b", 3);

    /* 波6集成语义：bus 本身（①b）与 transport（⑭）同拒空/超长
     * topic 身份域——直订也不成立，不再有截断身份订阅可拆。 */
    int count_empty = 0, count_long = 0, count63 = 0;
    ASSERT(message_bus_subscribe(bus, "", r8_count_cb, &count_empty) != 0,
           "direct bus empty-topic subscriber rejected");
    ASSERT(message_bus_subscribe(bus, long_a, r8_count_cb, &count_long) != 0,
           "direct bus overlong-topic subscriber rejected");

    const char payload[] = "x";
    /* 订阅/广播拒绝零副作用：反复拒绝不吃 route 容量、不进 bus */
    for (int i = 0; i < 200; i++) {
        ASSERT(transport_subscribe(tr, "", r8_count_cb, &count_empty) != 0,
               "empty topic subscribe rejected");
        ASSERT(transport_subscribe(tr, topic64, r8_count_cb, &count_long) != 0,
               "64-byte topic subscribe rejected");
        ASSERT(transport_subscribe(tr, long_a, r8_count_cb, &count_long) != 0,
               "overlong topic subscribe rejected");
        ASSERT(transport_advertise(tr, "", 0) != 0,
               "empty topic advertise rejected");
        ASSERT(transport_advertise(tr, long_b, 0) != 0,
               "overlong topic advertise rejected");
        ASSERT(transport_advertise(tr, "*", 0) != 0,
               "wildcard advertise rejected");
    }
    /* 发布拒绝零投递（含仅尾部不同的 long_b 不得碰撞 long_a） */
    ASSERT(transport_publish(tr, "", payload, sizeof(payload)) != 0,
           "empty topic publish rejected");
    ASSERT(transport_publish(tr, topic64, payload, sizeof(payload)) != 0,
           "64-byte topic publish rejected");
    ASSERT(transport_publish(tr, long_a, payload, sizeof(payload)) != 0,
           "overlong topic publish rejected");
    ASSERT(transport_publish(tr, long_b, payload, sizeof(payload)) != 0,
           "tail-differing overlong publish rejected, no collision");
    ASSERT(transport_publish(tr, "*", payload, sizeof(payload)) != 0,
           "wildcard publish rejected");
    /* loaned 身份域拒绝不释放 buffer（所有权仍归调用方） */
    char loan_buf[8] = "loan";
    g_r10_release_count = 0;
    ASSERT(transport_publish_loaned(tr, long_a, loan_buf, sizeof(loan_buf),
                                    r10_release_cb, NULL) != 0,
           "overlong publish_loaned rejected");
    ASSERT_EQ(g_r10_release_count, 0,
              "rejected loaned buffer not released by transport");
    /* 退订拒绝不拆 bus 既有订阅；route_type 无效 topic 回 LOCAL */
    ASSERT(transport_unsubscribe_ex(tr, "", r8_count_cb, &count_empty) != 0,
           "empty topic unsubscribe_ex rejected");
    ASSERT(transport_unsubscribe(tr, long_a, r8_count_cb) != 0,
           "overlong topic unsubscribe rejected");
    ASSERT_EQ(transport_route_type(tr, ""), ROUTE_LOCAL,
              "empty topic route_type LOCAL");
    ASSERT_EQ(transport_route_type(tr, long_a), ROUTE_LOCAL,
              "overlong topic route_type LOCAL");
    usleep(100000);
    ASSERT_EQ(count_empty, 0, "no delivery to empty-topic subscriber");
    ASSERT_EQ(count_long, 0, "no delivery to overlong-topic subscriber");
    ASSERT(message_bus_publish(bus, "", "r10_test", payload,
                               sizeof(payload)) != 0,
           "direct bus empty-topic publish rejected");
    ASSERT(message_bus_publish(bus, long_a, "r10_test", payload,
                               sizeof(payload)) != 0,
           "direct bus overlong-topic publish rejected");
    usleep(50000);
    ASSERT_EQ(count_empty, 0, "no bus empty-topic delivery");
    ASSERT_EQ(count_long, 0, "no bus overlong-topic delivery");

    /* 63 字节边界全链路可用：订阅/发布/loaned/loan_commit/退订 */
    ASSERT_EQ(transport_subscribe(tr, topic63, r8_count_cb, &count63), 0,
              "63-byte topic subscribe ok after rejects");
    ASSERT_EQ(transport_advertise(tr, topic63, 0), 0,
              "63-byte topic advertise ok");
    ASSERT_EQ(transport_publish(tr, topic63, payload, sizeof(payload)), 0,
              "63-byte topic publish ok");
    for (int i = 0; i < 100 && count63 == 0; i++) usleep(10000);
    ASSERT_EQ(count63, 1, "63-byte subscriber receives");
    ASSERT_EQ(transport_publish_loaned(tr, topic63, loan_buf,
                                       sizeof(loan_buf),
                                       r10_release_cb, NULL), 0,
              "63-byte publish_loaned ok");
    for (int i = 0; i < 100 && count63 < 2; i++) usleep(10000);
    ASSERT_EQ(count63, 2, "63-byte loaned delivery");
    for (int i = 0; i < 100 && g_r10_release_count == 0; i++) usleep(10000);
    ASSERT_EQ(g_r10_release_count, 1, "accepted loaned buffer released once");
    TransportLoan loan;
    ASSERT_EQ(transport_loan_begin(tr, 16, &loan), 0, "loan begin");
    memcpy(loan.ptr, payload, sizeof(payload));
    ASSERT(transport_loan_commit(tr, long_a, NULL, &loan,
                                 sizeof(payload)) != 0,
           "overlong loan_commit rejected");
    ASSERT(loan.valid, "rejected loan_commit keeps loan valid");
    ASSERT_EQ(transport_loan_commit(tr, topic63, NULL, &loan,
                                    sizeof(payload)), 0,
              "63-byte loan_commit ok after reject");
    for (int i = 0; i < 100 && count63 < 3; i++) usleep(10000);
    ASSERT_EQ(count63, 3, "63-byte loan_commit delivery");
    ASSERT_EQ(transport_unsubscribe_ex(tr, topic63, r8_count_cb, &count63), 0,
              "63-byte unsubscribe_ex ok");
    ASSERT_EQ(transport_publish(tr, topic63, payload, sizeof(payload)), 0,
              "publish after unsubscribe still ok");
    usleep(50000);
    ASSERT_EQ(count63, 3, "no delivery after unsubscribe");

    ASSERT(message_bus_unsubscribe_ex(bus, "", r8_count_cb, &count_empty) != 0,
           "empty bus unsubscribe rejected (never subscribed)");
    ASSERT(message_bus_unsubscribe_ex(bus, long_a, r8_count_cb, &count_long) != 0,
           "overlong bus unsubscribe rejected (never subscribed)");
    transport_destroy(tr);
    message_bus_destroy(bus);
    PASS();
}

/* ⑭ R6 负例：manual 改发 raw_cmd 经 safety 出口后的下游存活口径。
 * safety 缺席时 raw 无人消费，manual 不得报健康假装驾驶。 */
static void test_safety_r6_manual_downstream(void) {
    TEST("safety R6: manual downstream safety-mirror liveness");
    const unsigned long long started = 100000000ULL;
    /* 启动宽限内无镜像：safety 可能晚就绪，暂报健康 */
    ASSERT_EQ(safety_manual_downstream_healthy(
                  started + 1000000ULL, started, 0), 1,
              "within startup grace, no mirror yet is tolerated");
    /* 宽限后仍无镜像：safety 缺席，不健康 */
    ASSERT_EQ(safety_manual_downstream_healthy(
                  started + SAFETY_MANUAL_DOWNSTREAM_GRACE_US + 1ULL,
                  started, 0), 0,
              "no safety mirror after grace -> unhealthy");
    /* 镜像新鲜：健康（哪怕已过宽限） */
    const unsigned long long now = started + 10000000ULL;
    ASSERT_EQ(safety_manual_downstream_healthy(now, started, now - 100000ULL),
              1, "fresh safety mirror -> healthy");
    /* 镜像陈旧：safety 已死/停发，不健康 */
    ASSERT_EQ(safety_manual_downstream_healthy(
                  now, started,
                  now - SAFETY_MANUAL_DOWNSTREAM_FRESH_US - 1ULL), 0,
              "stale safety mirror -> unhealthy");
    /* 未来镜像戳（时钟异常）不算新鲜，宽限也已过 -> 不健康 */
    ASSERT_EQ(safety_manual_downstream_healthy(now, started, now + 1000000ULL),
              0, "future mirror stamp is not fresh");
    /* 未打启动戳不享宽限 */
    ASSERT_EQ(safety_manual_downstream_healthy(now, 0, 0), 0,
              "no start stamp -> no grace");
    /* 时钟回拨不享宽限 */
    ASSERT_EQ(safety_manual_downstream_healthy(started - 1ULL, started, 0), 0,
              "clock rollback -> no grace");
    /* R7：镜像已见后变陈旧，哪怕还在启动宽限窗内也不健康
     * （宽限只给从未见镜像；旧实现宽限分支不看 last_mirror）。 */
    ASSERT_EQ(safety_manual_downstream_healthy(
                  started + 1500000ULL, started, started + 100000ULL),
              0, "seen-then-stale mirror inside grace -> unhealthy");
    /* R7：未来镜像戳在宽限窗内同样不健康（时钟异常）。 */
    ASSERT_EQ(safety_manual_downstream_healthy(
                  started + 500000ULL, started, started + 1500000ULL),
              0, "future mirror stamp inside grace -> unhealthy");
    PASS();
}

static void test_pwm_nonfinite_fail_closed(void) {
    TEST("pwm: NaN 输入 → 制动脉宽+转向回中，不得 UB 强转");
    int esc = 0, steer = 0;
    pwm_map_control_cmd(NAN, 0.0, NAN, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1000, "NaN throttle must map to full brake pulse");
    ASSERT_EQ(steer, 1500, "NaN steer must center");
    pwm_map_control_cmd(0.5, INFINITY, 0.1, 0, 500.0, 500.0, &esc, &steer);
    ASSERT_EQ(esc, 1000, "Inf brake must map to full brake pulse");
    ASSERT_EQ(steer, 1500, "non-finite frame centers steering");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* 轨迹扫掠碰撞检查（traj_safety.{h,c}）—— W3 的证据         */
/* ══════════════════════════════════════════════════════════ */

static void test_swept_catches_thin_obstacle_between_samples(void) {
    TEST("traj_swept: 0.5m 薄墙落在两个采样点之间 → 点测漏、扫掠抓到");
    /* 轨迹沿 x 轴，采样点间隔 4m（远大于薄墙 0.5m） */
    float xs[3] = {0.0f, 4.0f, 8.0f};
    float ys[3] = {0.0f, 0.0f, 0.0f};
    /* 薄墙：中心 x=2（正好在 0 与 4 之间），ol=0.5（沿 x），ow=2.0（沿 y） */
    double ox[1] = {2.0}, oy[1] = {0.0}, ow[1] = {2.0}, ol[1] = {0.5};

    ASSERT_EQ(traj_point_test_hits(xs, ys, 3, ox, oy, ow, ol, 1), 0,
              "点测必须漏掉（这就是 W3 的定义）");
    TrajSweptResult r = traj_swept_check(xs, ys, 3, ox, oy, ow, ol, 1);
    ASSERT_EQ(r.hits, 1, "扫掠必须抓到");
    ASSERT_EQ(r.seg_idx, 0, "命中的是第 0 段 (0,0)->(4,0)");
    ASSERT_EQ(r.obs_idx, 0, "命中的是第 0 个障碍物");
    PASS();
}

static void test_swept_ignores_side_obstacle(void) {
    TEST("traj_swept: 横向错开的障碍物不算命中（无假阳性）");
    float xs[3] = {0.0f, 4.0f, 8.0f};
    float ys[3] = {0.0f, 0.0f, 0.0f};
    /* 障碍物在 y=3（半宽 1）→ 与 y=0 的轨迹最近距离 2m，不应命中 */
    double ox[1] = {2.0}, oy[1] = {3.0}, ow[1] = {2.0}, ol[1] = {0.5};
    ASSERT_EQ(traj_swept_check(xs, ys, 3, ox, oy, ow, ol, 1).hits, 0, "错开的不该命中");
    /* 挪到 y=1.5（半宽 1 → 下沿 0.5）仍然不碰 y=0 */
    oy[0] = 1.5;
    ASSERT_EQ(traj_swept_check(xs, ys, 3, ox, oy, ow, ol, 1).hits, 0, "擦边也不该命中");
    /* y=1.0（下沿 0.0）刚好压线 → 命中 */
    oy[0] = 1.0;
    ASSERT(traj_swept_check(xs, ys, 3, ox, oy, ow, ol, 1).hits >= 1, "压线应命中");
    PASS();
}

static void test_swept_degenerate_and_empty(void) {
    TEST("traj_swept: 退化输入（点数<2 / 退化盒 / NULL）安全返回 0");
    float xs[1] = {0.0f}, ys[1] = {0.0f};
    /* 两个障碍物都是退化盒（半宽/半长 = 0）→ 全部忽略 */
    double ox[2] = {0.0, 1.0}, oy[2] = {0.0, 0.0}, ow[2] = {0.0, 0.0}, ol[2] = {0.0, 2.0};
    ASSERT_EQ(traj_swept_check(xs, ys, 1, ox, oy, ow, ol, 2).hits, 0, "单点无段");
    float xs2[2] = {0.0f, 2.0f}, ys2[2] = {0.0f, 0.0f};
    ASSERT_EQ(traj_swept_check(xs2, ys2, 2, ox, oy, ow, ol, 2).hits, 0, "退化盒忽略");
    ASSERT_EQ(traj_swept_check(NULL, ys2, 2, ox, oy, ow, ol, 2).hits, 0, "NULL 安全");
    PASS();
}

static void test_swept_counts_all_segments(void) {
    TEST("traj_swept: 多段多障碍物按对计数");
    /* 3 点 2 段；第 0 段(0→10)穿 x=2/x=8，第 1 段(10→20)穿 x=12/x=18 → 4 */
    float xs[3] = {0.0f, 10.0f, 20.0f};
    float ys[3] = {0.0f, 0.0f, 0.0f};
    double ox[4] = {2.0, 8.0, 12.0, 18.0}, oy[4] = {0.0, 0.0, 0.0, 0.0};
    double ow[4] = {2.0, 2.0, 2.0, 2.0},  ol[4] = {1.0, 1.0, 1.0, 1.0};
    TrajSweptResult r = traj_swept_check(xs, ys, 3, ox, oy, ow, ol, 4);
    ASSERT_EQ(r.hits, 4, "两段各穿两个障碍物");
    ASSERT_EQ(r.seg_idx, 0, "首次命中在第 0 段");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Perception: 点云消费纯逻辑（perception_points.{h,c}）       */
/* ══════════════════════════════════════════════════════════ */
/* 与 imu_protocol 相同的反漂移做法：测试直接链接节点用的同一份实现，
 * 不再维护"副本 + 行号标注"。 */

static void cloud_fill(LidarPointCloud* c, uint32_t n,
                       float x, float y, float z) {
    memset(c, 0, sizeof(*c));
    c->frame_id     = 1;
    c->timestamp_us = 1000;
    c->count        = n;
    for (uint32_t i = 0; i < n && i < PERCEPTION_MAX_CLOUD_POINTS; i++) {
        c->points[i].x = x;
        c->points[i].y = y;
        c->points[i].z = z;
        c->points[i].intensity = 1.0f;
    }
}

static void test_perception_points_basic(void) {
    TEST("perception_points: 车体系点云原样拷贝，不做位姿变换");
    LidarPointCloud c;
    cloud_fill(&c, 3, 10.0f, -2.0f, 0.0f);
    Point3D pts[8];
    uint32_t n = perception_points_from_cloud(&c, pts, 8, 60.0, 1.0);
    ASSERT_EQ(n, 3, "should copy all in-range points");
    ASSERT_NEAR(pts[0].x, 10.0, 1e-6, "x must pass through unchanged");
    ASSERT_NEAR(pts[0].y, -2.0, 1e-6, "y must pass through unchanged");
    PASS();
}

static void test_perception_points_rejects_nonfinite(void) {
    TEST("perception_points: NaN/Inf 点被丢弃");
    LidarPointCloud c;
    cloud_fill(&c, 4, 5.0f, 0.0f, 0.0f);
    c.points[0].x = NAN;
    c.points[1].y = INFINITY;
    c.points[2].z = -INFINITY;
    Point3D pts[8];
    uint32_t n = perception_points_from_cloud(&c, pts, 8, 60.0, 1.0);
    ASSERT_EQ(n, 1, "only the finite point survives");
    ASSERT_NEAR(pts[0].x, 5.0, 1e-6, "survivor is points[3]");
    PASS();
}

static void test_perception_points_range_filter(void) {
    TEST("perception_points: 超量程与近场自反射被丢弃");
    LidarPointCloud c;
    cloud_fill(&c, 3, 5.0f, 0.0f, 0.0f);
    c.points[0].x = 100.0f;   /* > max_range 60 */
    c.points[1].x = 0.3f;     /* < min_range 1.0 */
    c.points[2].x = 5.0f;     /* 保留 */
    Point3D pts[8];
    uint32_t n = perception_points_from_cloud(&c, pts, 8, 60.0, 1.0);
    ASSERT_EQ(n, 1, "only the in-range point survives");
    ASSERT_NEAR(pts[0].x, 5.0, 1e-6, "survivor is the in-range one");
    PASS();
}

static void test_perception_points_capacity_contract(void) {
    TEST("perception_points: count 超契约容量 → 整帧拒绝（不静默截断）");
    LidarPointCloud c;
    cloud_fill(&c, 2, 5.0f, 0.0f, 0.0f);
    c.count = PERCEPTION_MAX_CLOUD_POINTS + 1u;
    Point3D pts[8];
    ASSERT_EQ(perception_points_from_cloud(&c, pts, 8, 60.0, 1.0), 0,
              "over-capacity cloud must be rejected wholesale");
    /* 空云（空场景）返回 0 而不是报错 —— 这是合法输入 */
    cloud_fill(&c, 0, 0.0f, 0.0f, 0.0f);
    ASSERT_EQ(perception_points_from_cloud(&c, pts, 8, 60.0, 1.0), 0,
              "empty cloud is valid input, yields 0 points");
    PASS();
}

static void test_perception_points_max_out(void) {
    TEST("perception_points: 受 max_out 限制");
    LidarPointCloud c;
    cloud_fill(&c, 5, 5.0f, 0.0f, 0.0f);
    Point3D pts[2];
    ASSERT_EQ(perception_points_from_cloud(&c, pts, 2, 60.0, 1.0), 2,
              "must not write past max_out");
    PASS();
}


/* ⑪ 第一刀：出口失败语义契约（perception_contract.h + perception_points 统计） */
static void test_perception_contract_exit_decision(void) {
    TEST("perception_contract: 空帧=确证无障碍，失败/坏帧/断流=停发");
    /* 故障注入四项的决策面：停点云/停 vehicle/state（陈旧）、超限坏帧、
     * 删 BEV 模型（producer 失败）都必须停发；只有全好才发（含确证空帧）。 */
    ASSERT_EQ(perception_decide_exit(1, 1, 1), PERCEPTION_PUBLISH,
              "fresh+valid+producer ok publishes (incl. confirmed empty)");
    ASSERT_EQ(perception_decide_exit(0, 1, 1), PERCEPTION_DROP_STALE_INPUT,
              "stalled input must not republish old frame");
    ASSERT_EQ(perception_decide_exit(1, 0, 1), PERCEPTION_DROP_BAD_FRAME,
              "bad frame must not become empty frame");
    ASSERT_EQ(perception_decide_exit(1, 1, 0), PERCEPTION_DROP_PRODUCER_FAIL,
              "no model / forward fail must not publish empty/passthrough");
    PASS();
}

static void test_perception_contract_freshness_health(void) {
    TEST("perception_contract: 新鲜度门与 health 改真");
    ASSERT_EQ(perception_input_fresh(0, 1000000, PERCEPTION_INPUT_MAX_AGE_US), 0,
              "never arrived is stale");
    ASSERT_EQ(perception_input_fresh(1000000, 1400000, PERCEPTION_INPUT_MAX_AGE_US), 1,
              "400ms old is fresh");
    ASSERT_EQ(perception_input_fresh(1000000, 1600000, PERCEPTION_INPUT_MAX_AGE_US), 0,
              "600ms old is stale");
    ASSERT_EQ(perception_input_fresh(2000000, 1000000, PERCEPTION_INPUT_MAX_AGE_US), 0,
              "clock going backwards (sim reset) is stale, fail-closed");
    /* health: 启动宽限内 0，超宽限未发 -1，发过后超 1s -1 */
    ASSERT_EQ(perception_health_from_last_publish(0, 1000000, 2000000), 0,
              "startup grace");
    ASSERT_EQ(perception_health_from_last_publish(0, 1000000, 4000000), -1,
              "never published past grace is unhealthy");
    ASSERT_EQ(perception_health_from_last_publish(3000000, 1000000, 3500000), 0,
              "recent publish healthy");
    ASSERT_EQ(perception_health_from_last_publish(3000000, 1000000, 4500000), -1,
              "publish stalled >1s unhealthy (not forever-healthy after first frame)");
    /* R4：无校验版 perception_timestamp_or_arrival 已删（死函数绕陈旧门），
     * 缺失/未来分账见 R4 测试。 */
    PASS();
}

static void test_perception_cloud_stats_bad_frame(void) {
    TEST("perception_points_ex: 坏帧统计区分确证空场景");
    LidarPointCloud c;
    Point3D pts[8];
    PerceptionCloudStats st;
    /* 超限帧 = 契约违反 */
    cloud_fill(&c, 2, 5.0f, 0.0f, 0.0f);
    c.count = PERCEPTION_MAX_CLOUD_POINTS + 1u;
    ASSERT_EQ(perception_points_from_cloud_ex(&c, pts, 8, 60.0, 1.0, &st), 0,
              "over-capacity yields 0");
    ASSERT_EQ(st.contract_violation, 1, "over-capacity is contract violation");
    /* 全 NaN（含 intensity NaN）= 坏帧信号 */
    cloud_fill(&c, 3, 5.0f, 0.0f, 0.0f);
    c.points[0].x = NAN;
    c.points[1].intensity = NAN;
    c.points[2].y = INFINITY;
    ASSERT_EQ(perception_points_from_cloud_ex(&c, pts, 8, 60.0, 1.0, &st), 0,
              "all-nonfinite yields 0");
    ASSERT_EQ(st.dropped_nonfinite, 3, "intensity NaN also dropped+counted");
    ASSERT_EQ(st.dropped_range, 0, "no range drops here");
    /* 全量程外 = 量程内确证无点（允许空帧），与坏帧可区分 */
    cloud_fill(&c, 2, 100.0f, 0.0f, 0.0f);
    ASSERT_EQ(perception_points_from_cloud_ex(&c, pts, 8, 60.0, 1.0, &st), 0,
              "all out-of-range yields 0");
    ASSERT_EQ(st.dropped_range, 2, "range drops counted");
    ASSERT_EQ(st.contract_violation, 0, "out-of-range is not contract violation");
    PASS();
}

/* ⑪ R2/R3：部分坏帧 / 时间戳校验 / 打标识别（两席必须改负例） */
static void test_perception_contract_r2(void) {
    TEST("perception_contract R2/R3: 部分坏帧/时间戳校验/打标识别");
    /* 部分坏帧：障碍点全 NaN + 其余量程外（valid=0, nonfinite>0）= 坏帧，
     * 旧判定在此发确证空帧假清。 */
    ASSERT_EQ(perception_cloud_frame_valid(10, 0, 3, 0), 0,
              "partial bad cloud (NaN + out-of-range) must not publish empty");
    ASSERT_EQ(perception_cloud_frame_valid(10, 0, 0, 0), 1,
              "all out-of-range is confirmed empty");
    ASSERT_EQ(perception_cloud_frame_valid(0, 0, 0, 0), 1,
              "empty cloud is confirmed empty");
    ASSERT_EQ(perception_cloud_frame_valid(10, 2, 6, 0), 0,
              "nonfinite majority is bad frame");
    ASSERT_EQ(perception_cloud_frame_valid(10, 8, 2, 0), 1,
              "minority nonfinite with valid points publishes");
    ASSERT_EQ(perception_cloud_frame_valid(2049, 0, 0, 1), 0,
              "contract violation is bad frame");
    /* 深度同族：全 NaN 坏帧，全零无回波确证空 */
    ASSERT_EQ(perception_depth_frame_valid(4800, 0, 1200, 1200), 0,
              "all-NaN depth must not publish empty");
    ASSERT_EQ(perception_depth_frame_valid(4800, 0, 1200, 0), 1,
              "all no-return depth is confirmed empty");
    ASSERT_EQ(perception_depth_frame_valid(0, 0, 0, 0), 0,
              "depth_count=0 is bad frame");
    /* R3 BEV 形态：全 NaN 云（valid=0, nonfinite=count）坏帧；
     * 阈值内少数丢失仍发布（策略口径，靠计数/WARN 显形）。 */
    ASSERT_EQ(perception_cloud_frame_valid(2048, 0, 2048, 0), 0,
              "all-NaN cloud (BEV sensor form) must not publish empty");
    ASSERT_EQ(perception_cloud_frame_valid(100, 51, 49, 0), 1,
              "minority nonfinite publishes degraded, counted not silent");
    ASSERT_EQ(perception_cloud_frame_valid(100, 1, 49, 0), 1,
              "valid>0 minority nonfinite still publishes (policy bound)");
    /* 时间戳校验（R3）：陈旧采样整帧拒绝（返回 0），不洗成到达；
     * 未来钳到到达，界内透传，缺失用到达，到达未知拒绝。 */
    int adjusted = -1;
    ASSERT_EQ(perception_resolve_input_timestamp(999999999999ull, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              1000000ull, "future timestamp clamped to arrival");
    ASSERT_EQ(adjusted, 1, "future clamp flagged");
    ASSERT_EQ(perception_resolve_input_timestamp(1000400, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              1000000ull, "small future skew also clamped, not passed through");
    ASSERT_EQ(perception_resolve_input_timestamp(100000, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              0ull, "stale sample (900ms old) rejected, not restamped fresh");
    ASSERT_EQ(perception_resolve_input_timestamp(400000, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              0ull, "sample older than max_age rejected");
    ASSERT_EQ(perception_resolve_input_timestamp(500000, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              500000ull, "sample exactly max_age old passes through");
    ASSERT_EQ(perception_resolve_input_timestamp(900000, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              900000ull, "in-bound sample timestamp passes through");
    ASSERT_EQ(adjusted, 0, "in-bound not flagged");
    ASSERT_EQ(perception_resolve_input_timestamp(0, 1000000,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              1000000ull, "missing timestamp falls back to arrival");
    ASSERT_EQ(adjusted, 1, "missing fallback flagged");
    ASSERT_EQ(perception_resolve_input_timestamp(900000, 0,
                                                 PERCEPTION_INPUT_MAX_AGE_US,
                                                 &adjusted),
              0ull, "unknown arrival rejected fail-closed");
    /* 打标识别：假数据命名空间 vs 雷达降级 vs 真实小 id */
    ASSERT_EQ(perception_id_is_tagged_fake(PERCEPTION_ID_NS_GROUND_TRUTH | 42u), 1,
              "ground-truth tagged id recognized");
    ASSERT_EQ(perception_id_is_tagged_fake(PERCEPTION_ID_NS_BEV_PASSTHROUGH | 7u), 1,
              "bev passthrough tagged id recognized");
    ASSERT_EQ(perception_id_is_tagged_fake(PERCEPTION_ID_NS_LIDAR_DRY_RUN | 1u), 1,
              "lidar dry-run tagged id recognized");
    ASSERT_EQ(perception_id_is_tagged_fake(42u), 0, "plain id not tagged");
    ASSERT_EQ(perception_id_is_tagged_fake(0x80000005u), 0,
              "radar id is degraded-real, not fake");
    ASSERT_EQ(perception_id_is_radar(0x80000005u), 1, "radar id recognized");
    /* health 宽限语义（started=init 时刻）：无帧宽限内 0、超宽限 -1；
     * started=0（未接线）立即 -1 —— stereo/traversability R2 接线回归面。 */
    ASSERT_EQ(perception_health_from_last_publish(0, 0, 1000000), -1,
              "unwired started_us is unhealthy, not grace-forever");
    PASS();
}

/* ⑪ R4：ts 分账 / WARN 首发必报 / debug 导出格式 / BEV 形态坏帧 */
static void test_perception_contract_r4(void) {
    TEST("perception_contract R4: ts分账/WARN节流/debug导出/量程外凑valid");
    int kind = -1;
    ASSERT_EQ(perception_resolve_input_timestamp_ex(
                  0, 1000000, PERCEPTION_INPUT_MAX_AGE_US, &kind),
              1000000ull, "ts=0 falls back to arrival");
    ASSERT_EQ(kind, PERCEPTION_TS_MISSING, "ts=0 counted as missing, not future");
    ASSERT_EQ(perception_resolve_input_timestamp_ex(
                  2000000, 1000000, PERCEPTION_INPUT_MAX_AGE_US, &kind),
              1000000ull, "future clamped to arrival");
    ASSERT_EQ(kind, PERCEPTION_TS_FUTURE, "future counted separately");
    ASSERT_EQ(perception_resolve_input_timestamp_ex(
                  900000, 1000000, PERCEPTION_INPUT_MAX_AGE_US, &kind),
              900000ull, "in-bound passes through");
    ASSERT_EQ(kind, PERCEPTION_TS_OK, "in-bound no adjustment");
    /* WARN 节流：首发必报，其后每 50 次事件 */
    ASSERT_EQ(perception_warn_due(1), 1, "first dropped event always warns");
    ASSERT_EQ(perception_warn_due(2), 0, "second event throttled");
    ASSERT_EQ(perception_warn_due(49), 0, "49th throttled");
    ASSERT_EQ(perception_warn_due(50), 1, "50th warns");
    ASSERT_EQ(perception_warn_due(100), 1, "100th warns");
    /* debug 导出：机器可读字段齐全，缓冲不足拒绝不截断 */
    char dbg[384];
    int dn = perception_format_debug_json(dbg, sizeof(dbg), "perception",
                                          50, 123456789ull, 0, 1,
                                          7, 3, 5, 4, 2, 1, 9, 6, 8);
    ASSERT(dn > 0, "debug json formatted");
    ASSERT(strstr(dbg, "\"node\":\"perception\"") != NULL, "node field");
    ASSERT(strstr(dbg, "\"dropped_nonfinite_total\":7") != NULL,
                "dropped exported");
    ASSERT(strstr(dbg, "\"ts_missing_count\":4") != NULL,
                "ts missing exported separately");
    ASSERT(strstr(dbg, "\"ts_clamp_count\":5") != NULL, "ts clamp exported");
    ASSERT(strstr(dbg, "\"timestamp_us\":123456789") != NULL,
                "debug sample timestamp exported (R5)");
    ASSERT(strstr(dbg, "\"publishing\":0") != NULL,
                "publishing flag exported, stopped visible (R5)");
    ASSERT(strstr(dbg, "\"degraded_publishing\":1") != NULL,
                "degraded publishing separate from primary (R6)");
    ASSERT(strstr(dbg, "\"aux_stale_count\":9") != NULL,
                "aux stale exported (R7)");
    ASSERT(strstr(dbg, "\"aux_reject_count\":6") != NULL,
                "aux reject exported (R9, bad aux not silent)");
    ASSERT(strstr(dbg, "\"aux_never_count\":8") != NULL,
                "aux never exported (R9, expected-absent visible)");
    ASSERT_EQ(perception_format_debug_json(dbg, 16, "perception",
                                           50, 123456789ull, 0, 0,
                                           7, 3, 5, 4, 2, 1, 0, 0, 0),
              -1, "tiny buffer rejected, not truncated");
    /* R5 debug 周期判定：首发/到间隔/倒退必发，间隔内不发——
     * 主循环驱动故停发期同样到期，不绑成功发帧。 */
    ASSERT_EQ(perception_debug_due(0, 1000000), 1, "first debug due");
    ASSERT_EQ(perception_debug_due(1000000, 1500000), 0, "within interval");
    ASSERT_EQ(perception_debug_due(1000000, 2000000), 1, "interval reached");
    ASSERT_EQ(perception_debug_due(2000000, 1000000), 1,
              "clock rollback due, fail-visible");
    /* BEV R4 形态在判定层：valid=0（量程外不算）+ nonfinite=49 坏帧 */
    ASSERT_EQ(perception_cloud_frame_valid(100, 0, 49, 0), 0,
              "out-of-range finite points must not fake valid");
    PASS();
}

/* ⑪ R6：ObstacleList 整帧盖章纯函数 + 序列化往返 + z 域单源 */
static void test_perception_contract_r6(void) {
    TEST("perception_contract R6: source/degraded盖章/z域/往返");
    /* degraded 位组装：完好帧 0，各事实独立置位 */
    ASSERT_EQ(perception_degraded_bits(0, 0, 0, PERCEPTION_TS_OK, 0), 0,
              "clean frame degraded=0");
    ASSERT_EQ(perception_degraded_bits(3, 0, 0, PERCEPTION_TS_OK, 0),
              PERCEPTION_DEGRADED_PARTIAL_DROP, "dropped sets partial bit");
    ASSERT_EQ(perception_degraded_bits(0, 1, 0, PERCEPTION_TS_OK, 0),
              PERCEPTION_DEGRADED_FAKE_SOURCE, "fake sets fake bit");
    ASSERT_EQ(perception_degraded_bits(0, 0, 1, PERCEPTION_TS_MISSING, 0),
              PERCEPTION_DEGRADED_MODALITY |
                  PERCEPTION_DEGRADED_TS_UNVERIFIED,
              "radar-only + missing ts sets both bits");
    ASSERT_EQ(perception_source_is_fake(PERCEPTION_SOURCE_GROUND_TRUTH), 1,
              "GT source fake");
    ASSERT_EQ(perception_source_is_fake(PERCEPTION_SOURCE_BEV_PASSTHROUGH),
              1, "passthrough source fake");
    ASSERT_EQ(perception_source_is_fake(PERCEPTION_SOURCE_LIDAR_DBSCAN), 0,
              "lidar source real");
    ASSERT_EQ(perception_source_is_fake(PERCEPTION_SOURCE_UNKNOWN), 0,
              "unknown not fake but not trusted either");
    /* z/intensity 消费域单源边界 */
    ASSERT_EQ(perception_point_domain_ok(-1.8f, 0.5f), 1, "ground in domain");
    ASSERT_EQ(perception_point_domain_ok(PERCEPTION_Z_MAX_M, 1.0f), 1,
              "z upper bound inclusive");
    ASSERT_EQ(perception_point_domain_ok(1e6f, 0.5f), 0, "z=1e6 out");
    ASSERT_EQ(perception_point_domain_ok(-20.0f, 0.5f), 0, "z=-20 out");
    ASSERT_EQ(perception_point_domain_ok(0.0f, 255.0f), 0,
              "intensity 255 scale out");
    /* ObstacleList 新字段序列化往返（wire 尾部追加不串位） */
    ObstacleList in, out;
    memset(&in, 0, sizeof(in));
    in.frame_id = 42; in.timestamp_us = 987654321ull; in.count = 1;
    in.obstacles[0].id = 7; in.obstacles[0].x = 10.0f;
    in.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    in.degraded = (uint8_t)(PERCEPTION_DEGRADED_MODALITY |
                            PERCEPTION_DEGRADED_TS_UNVERIFIED);
    in.dropped_nonfinite = 12345u;
    uint8_t buf[sizeof(ObstacleList)];
    size_t len = 0;
    ASSERT_EQ(ObstacleList_serialize(&in, buf, &len), 0, "serialize ok");
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(ObstacleList_deserialize(&out, buf, len), 0, "deserialize ok");
    ASSERT_EQ(out.source, PERCEPTION_SOURCE_RADAR, "source roundtrip");
    ASSERT_EQ(out.degraded,
              PERCEPTION_DEGRADED_MODALITY |
                  PERCEPTION_DEGRADED_TS_UNVERIFIED,
              "degraded roundtrip");
    ASSERT_EQ(out.dropped_nonfinite, 12345u, "dropped roundtrip");
    ASSERT_EQ(out.count, 1u, "count intact");
    ASSERT(out.obstacles[0].x == 10.0f, "obstacle intact");
    /* R7 盖章一致性反查：消费侧不只信 degraded 位 */
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        0, 0, 0), 0, "clean real frame");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_UNKNOWN,
                                        0, 0, 0), 0,
              "legacy unstamped not degraded by itself");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_GROUND_TRUTH,
                                        0, 0, 0), 1,
              "fake source without FAKE bit degraded (empty frame)");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_RADAR,
                                        0, 0, 0), 1,
              "radar without MODALITY bit degraded");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        0, 5, 0), 1,
              "dropped>0 without PARTIAL bit degraded");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        PERCEPTION_DEGRADED_PARTIAL_DROP,
                                        0, 0), 1,
              "PARTIAL bit without dropped count inconsistent");
    ASSERT_EQ(perception_input_degraded(200, 0, 0, 0), 1,
              "source out of enum domain degraded");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        0xF0, 0, 0), 1,
              "unknown degraded bits degraded");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_BEV_MODEL,
                                        PERCEPTION_DEGRADED_FAKE_SOURCE,
                                        0, 0), 1,
              "BEV model GT-input fake bit degraded (R7)");
    ASSERT_EQ(perception_stamp_inconsistent(
                  PERCEPTION_SOURCE_BEV_MODEL,
                  PERCEPTION_DEGRADED_FAKE_SOURCE, 0), 0,
              "fake bit with real source is consistent");
    ASSERT_EQ(perception_stamp_inconsistent(
                  PERCEPTION_SOURCE_LIDAR_DRIVER,
                  PERCEPTION_DEGRADED_FAKE_SOURCE, 0), 0,
              "lidar dry_run fake bit consistent");
    ASSERT_EQ(perception_source_is_fake(PERCEPTION_SOURCE_LIDAR_DRIVER),
              0, "helper cannot tell dry_run, bit is authority");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        0, 0, 2), 1,
              "tagged ids degraded even if stamp clean");
    /* R8 AUX_STALE 位：组装/消费判定/一致性（新位在已知掩码内，
     * R8 前消费方按未知位判降级，fail-closed 方向） */
    ASSERT_EQ(perception_degraded_bits(0, 0, 0, PERCEPTION_TS_OK, 1),
              PERCEPTION_DEGRADED_AUX_STALE, "aux stale sets aux bit");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_LIDAR_DBSCAN,
                                        PERCEPTION_DEGRADED_AUX_STALE,
                                        0, 0), 1,
              "aux-stale fallback frame degraded, not clean");
    ASSERT_EQ(perception_stamp_inconsistent(
                  PERCEPTION_SOURCE_LIDAR_DBSCAN,
                  PERCEPTION_DEGRADED_AUX_STALE, 0), 0,
              "aux bit with real source is consistent");
    ASSERT_EQ(perception_input_degraded(PERCEPTION_SOURCE_BEV_MODEL,
                                        PERCEPTION_DEGRADED_AUX_STALE,
                                        0, 0), 1,
              "bev aux fallback degraded");
    /* R8 aux 状态单源：never/fresh/stale/推理期刚刷新/has 无戳 */
    ASSERT_EQ(perception_aux_state(0, 0, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_NEVER, "never arrived");
    ASSERT_EQ(perception_aux_state(1, 900000, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_FRESH, "within window fresh");
    ASSERT_EQ(perception_aux_state(1, 100000, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_STALE, "beyond window stale");
    ASSERT_EQ(perception_aux_state(1, 1100000, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_FRESH,
              "arrival after iteration-now is just-arrived (R7 race)");
    ASSERT_EQ(perception_aux_state(1, 0, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_STALE, "has without timestamp stale");
    /* R9 未来偏斜帽：迭代内刚刷新（<=1s）新鲜，极大未来戳
     * 不得永久新鲜（两席探针 arrival=now+1e12 形态） */
    ASSERT_EQ(perception_aux_state(1, 2000000, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_FRESH, "future skew at cap fresh");
    ASSERT_EQ(perception_aux_state(1, 2000001, 1000000,
                                   PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_STALE, "future skew beyond cap stale");
    ASSERT_EQ(perception_aux_state(1, 1000000ull + 1000000000000ull,
                                   1000000, PERCEPTION_INPUT_MAX_AGE_US),
              PERCEPTION_AUX_STALE, "far-future arrival not immortal");
    /* R9 帧级标记单源 + NEVER 期望声明 */
    {
        PerceptionAuxFrameMark m;
        memset(&m, 0, sizeof(m));
        /* 期望 road、宽限内 NEVER：不置位不计数（启动排序） */
        ASSERT_EQ(perception_aux_mark_eval(
                      &m, 0, 0, 1000000, PERCEPTION_AUX_STATIC_MAX_AGE_US,
                      "road/geometry", 0, 1, 1000000,
                      PERCEPTION_AUX_STATIC_EXPECT_GRACE_US),
                  0, "expected never within grace falls back");
        ASSERT_EQ(m.stamp, 0, "within grace no stamp");
        ASSERT_EQ(m.never_countable, 0, "within grace no never count");
        /* 超宽限仍 NEVER：置位+never 计数（生产者首帧前死
         * 与合法缺席不再同形） */
        ASSERT_EQ(perception_aux_mark_eval(
                      &m, 0, 0, 1000000 + PERCEPTION_AUX_STATIC_EXPECT_GRACE_US + 1,
                      PERCEPTION_AUX_STATIC_MAX_AGE_US, "road/geometry",
                      0, 1, 1000000, PERCEPTION_AUX_STATIC_EXPECT_GRACE_US),
                  0, "expected never beyond grace falls back");
        ASSERT_EQ(m.stamp, 1, "beyond grace stamps AUX");
        ASSERT_EQ(m.never_countable, 1, "beyond grace never countable");
        ASSERT_EQ(m.countable, 0, "never not mixed into stale count");
        /* 显式声明合法缺席 expect=0：永不置位 */
        memset(&m, 0, sizeof(m));
        perception_aux_mark_eval(&m, 0, 0, 100000000ull,
                                 PERCEPTION_AUX_STATIC_MAX_AGE_US,
                                 "road/geometry", 0, 0, 1000000,
                                 PERCEPTION_AUX_STATIC_EXPECT_GRACE_US);
        ASSERT_EQ(m.stamp, 0, "declared absence clean");
        ASSERT_EQ(m.never_countable, 0, "declared absence not counted");
        /* sensor 位姿 stamp_when_never：立即置位、不计数 */
        memset(&m, 0, sizeof(m));
        perception_aux_mark_eval(&m, 0, 0, 1000000,
                                 PERCEPTION_INPUT_MAX_AGE_US,
                                 "sensor/lidar", 1, 0, 0, 0);
        ASSERT_EQ(m.stamp, 1, "truth-ego fallback stamps immediately");
        ASSERT_EQ(m.countable + m.never_countable, 0,
                  "truth-ego never not in stale/never counts");
        /* STALE 一帧多路只计一次、首名保留；未来超帽同 stale */
        memset(&m, 0, sizeof(m));
        perception_aux_mark_eval(&m, 1, 100000, 1000000,
                                 PERCEPTION_INPUT_MAX_AGE_US,
                                 "sensor/camera", 0, 1, 0,
                                 PERCEPTION_AUX_EXPECT_GRACE_US);
        perception_aux_mark_eval(&m, 1, 1000000000000ull, 1000000,
                                 PERCEPTION_INPUT_MAX_AGE_US,
                                 "road/geometry", 0, 1, 0,
                                 PERCEPTION_AUX_EXPECT_GRACE_US);
        ASSERT_EQ(m.stamp, 1, "stale stamps");
        ASSERT_EQ(m.countable, 1, "multi-aux stale counted once/frame");
        ASSERT(strcmp(m.name, "sensor/camera") == 0,
               "first stale name kept for WARN");
        /* FRESH 不动标记 */
        memset(&m, 0, sizeof(m));
        ASSERT_EQ(perception_aux_mark_eval(
                      &m, 1, 900000, 1000000,
                      PERCEPTION_INPUT_MAX_AGE_US, "sensor/camera",
                      0, 1, 0, PERCEPTION_AUX_EXPECT_GRACE_US),
                  1, "fresh usable");
        ASSERT_EQ(m.stamp + m.countable + m.never_countable, 0,
                  "fresh leaves mark clean");
        /* R10 未来戳毒化：超帽判毒化、帽内/正常不毒化；
         * mark 报真实偏斜量（原 age_ms=0）。节点快照清
         * has 后时钟追上不复活——纯函数层锁毒化判定与
         * 清后 NEVER 形态（节点清缓存靠同代际检查）。 */
        ASSERT_EQ(perception_aux_future_poisoned(1, 2000001, 1000000),
                  1, "future beyond cap poisoned");
        ASSERT_EQ(perception_aux_future_poisoned(1, 2000000, 1000000),
                  0, "future at cap not poisoned");
        ASSERT_EQ(perception_aux_future_poisoned(1, 900000, 1000000),
                  0, "past arrival not poisoned");
        ASSERT_EQ(perception_aux_future_poisoned(0, 999999999, 1000000),
                  0, "never not poisoned");
        memset(&m, 0, sizeof(m));
        perception_aux_mark_eval(&m, 1, 101000000ull, 1000000,
                                 PERCEPTION_AUX_STATIC_MAX_AGE_US,
                                 "road/geometry", 0, 1, 1000000,
                                 PERCEPTION_AUX_STATIC_EXPECT_GRACE_US);
        ASSERT_EQ(m.future_poisoned, 1, "mark flags poisoned cache");
        ASSERT_EQ(m.age_ms, 100000ull,
                  "poisoned mark reports real skew ms");
        /* 清 has 后（节点动作）同一时刻按 NEVER+期望处置，
         * 不再以旧几何 FRESH 复活 */
        memset(&m, 0, sizeof(m));
        ASSERT_EQ(perception_aux_mark_eval(
                      &m, 0, 0, 101000000ull,
                      PERCEPTION_AUX_STATIC_MAX_AGE_US,
                      "road/geometry", 0, 1, 1000000,
                      PERCEPTION_AUX_STATIC_EXPECT_GRACE_US),
                  0, "cleared poison falls back, not revived");
        ASSERT_EQ(m.never_countable, 1,
                  "cleared poison counts as expected-never");
        /* R10 锚为 0 fail-closed：漏设 expected_since 不再
         * 静默回 NEVER 不可见 */
        memset(&m, 0, sizeof(m));
        perception_aux_mark_eval(&m, 0, 0, 1000000,
                                 PERCEPTION_INPUT_MAX_AGE_US,
                                 "sensor/camera", 0, 1, 0,
                                 PERCEPTION_AUX_EXPECT_GRACE_US);
        ASSERT_EQ(m.stamp, 1, "zero anchor stamps (fail-closed)");
        ASSERT_EQ(m.never_countable, 1, "zero anchor never countable");
        /* R10 期望声明严格解析 */
        {
            int v = 7;
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_ABSENT, 0.0, 0, &v),
                      1, "absent expect keeps default");
            ASSERT_EQ(v, 7, "absent expect does not write out");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_BOOL, 0.0, 0, &v),
                      1, "bool false expect ok");
            ASSERT_EQ(v, 0, "bool false declares absence");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_NUMBER, 1.0, 0, &v),
                      1, "number 1 expect ok");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_NUMBER, 0.5, 0, &v),
                      0, "number 0.5 expect rejected");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_NUMBER, -1.0, 0, &v),
                      0, "road expect -1 rejected");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_NUMBER, -1.0, 1, &v),
                      1, "camera expect -1 auto ok");
            ASSERT_EQ(v, -1, "camera auto value kept");
            ASSERT_EQ(perception_expect_parse(
                          PERCEPTION_EXPECT_OTHER, 0.0, 1, &v),
                      0, "string/other expect rejected");
        }
        /* R11 输出有限性门 + params 入口判定单源 */
        {
            float good[3] = {0.0f, 1.0f, -2.5f};
            float bad_nan[3] = {0.0f, NAN, 1.0f};
            float bad_inf[2] = {INFINITY, 0.0f};
            ASSERT_EQ(perception_floats_finite(good, 3), 1,
                      "finite output ok");
            ASSERT_EQ(perception_floats_finite(bad_nan, 3), 0,
                      "NaN output rejected");
            ASSERT_EQ(perception_floats_finite(bad_inf, 2), 0,
                      "Inf output rejected");
            ASSERT_EQ(perception_floats_finite(good, 0), 0,
                      "empty output not finite-confirmed");
            ASSERT_EQ(perception_floats_finite(NULL, 3), 0,
                      "null output rejected");
            static const char* const known[] = {
                "mode", "frequency_hz", "lm_max_age_us",
            };
            ASSERT_EQ(perception_param_key_known(
                          "mode", known, 3), 1, "known key");
            ASSERT_EQ(perception_param_key_known(
                          "mod", known, 3), 0, "typo key rejected");
            ASSERT_EQ(perception_param_key_known(
                          "Mode", known, 3), 0,
                          "case-variant key rejected");
            ASSERT_EQ(perception_param_key_known(NULL, known, 3),
                      0, "null key rejected");
            ASSERT_EQ(perception_param_number_ok(
                          10.0, 0.0, 200.0, 1, 1), 1,
                      "freq in range integer");
            ASSERT_EQ(perception_param_number_ok(
                          0.0, 0.0, 200.0, 1, 1), 0,
                      "freq zero rejected (exclusive lo)");
            ASSERT_EQ(perception_param_number_ok(
                          10.5, 0.0, 200.0, 1, 1), 0,
                      "integer key fractional rejected");
            ASSERT_EQ(perception_param_number_ok(
                          INFINITY, 0.0, 200.0, 1, 0), 0,
                          "1e999 Inf rejected");
            ASSERT_EQ(perception_param_number_ok(
                          NAN, 0.0, 200.0, 1, 0), 0,
                          "NaN rejected");
            ASSERT_EQ(perception_param_number_ok(
                          1e30, 0.0, 200.0, 1, 1), 0,
                          "huge integer key rejected no UB");
            ASSERT_EQ(perception_param_number_ok(
                          0.0, 0.0, 10.0, 0, 0), 1,
                          "inclusive lo zero ok");
            /* R12 frequency 下界/range 量级/det 值域单源 */
            ASSERT_EQ(perception_frequency_ok(1.0), 1,
                      "freq lower bound inclusive");
            ASSERT_EQ(perception_frequency_ok(0.5), 0,
                      "freq below health window rejected");
            ASSERT_EQ(perception_frequency_ok(1e-12), 0,
                      "freq tiny rejected no period overflow");
            ASSERT_EQ(perception_frequency_ok(200.0), 1,
                      "freq upper bound inclusive");
            ASSERT_EQ(perception_frequency_ok(200.1), 0,
                      "freq above max rejected");
            /* R14 int 频率面/周期单源/score 域 */
            ASSERT_EQ(perception_frequency_int_ok(1), 1,
                      "int freq lower bound inclusive");
            ASSERT_EQ(perception_frequency_int_ok(200), 1,
                      "int freq upper bound inclusive");
            ASSERT_EQ(perception_frequency_int_ok(0), 0,
                      "int freq zero rejected");
            ASSERT_EQ(perception_frequency_int_ok(100000), 0,
                      "int freq huge rejected no busy loop");
            ASSERT_EQ(perception_period_us(10.0, 20.0), 100000,
                      "period us from hz");
            ASSERT_EQ(perception_period_us(1e-12, 20.0), 50000,
                      "period us tiny hz falls back no overflow");
            ASSERT_EQ(perception_period_us(100000.0, 10.0), 100000,
                      "period us huge hz falls back");
            ASSERT_EQ(perception_period_ms(10, 20), 100,
                      "period ms from hz");
            ASSERT_EQ(perception_period_ms(100000, 10), 100,
                      "period ms huge hz falls back not zero");
            ASSERT_EQ(perception_score_ok(0.0f), 1, "score 0 ok");
            ASSERT_EQ(perception_score_ok(1.0f), 1, "score 1 ok");
            ASSERT_EQ(perception_score_ok(1e30f), 0,
                      "score huge rejected");
            ASSERT_EQ(perception_score_ok(NAN), 0,
                      "score NaN rejected");
            ASSERT_EQ(perception_bev_range_ok(60.0, 20.0), 1,
                      "bev range default ok");
            ASSERT_EQ(perception_bev_range_ok(1e308, 20.0), 0,
                      "bev range huge rejected");
            ASSERT_EQ(perception_bev_range_ok(60.0, 1e-9), 0,
                      "bev range tiny rejected");
            ASSERT_EQ(perception_det_domain_ok(
                          10.0f, 0.0f, 80.0f, -80.0f, 2.0f, 4.6f,
                          1.0f, 0.0f, 0.0f, 1.5f, 0.0f), 1,
                      "det domain bounds inclusive");
            ASSERT_EQ(perception_det_domain_ok(
                          10.0f, 0.0f, 1e30f, 0.0f, 2.0f, 4.6f,
                          0.9f, 0.0f, 0.0f, 1.5f, 0.0f), 0,
                      "det huge velocity rejected");
            ASSERT_EQ(perception_det_domain_ok(
                          NAN, 0.0f, 0.0f, 0.0f, 2.0f, 4.6f,
                          0.9f, 0.0f, 0.0f, 1.5f, 0.0f), 0,
                      "det NaN rejected");
            /* R13 热图毛值/heading 归一化有界/截断位 */
            ASSERT_EQ(perception_heatmap_raw_ok(10.0f), 1,
                      "heatmap raw bound inclusive");
            ASSERT_EQ(perception_heatmap_raw_ok(10.1f), 0,
                      "heatmap raw huge rejected");
            ASSERT_EQ(perception_heatmap_raw_ok(-1e30f), 0,
                      "heatmap raw negative huge rejected");
            ASSERT_EQ(perception_heatmap_raw_ok(NAN), 0,
                      "heatmap raw NaN rejected");
            {
                float hm[4] = {0.9f, 0.0f, 0.0f, 1e30f};
                ASSERT_EQ(perception_heatmap_raw_scan(hm, 4), 0,
                          "non-peak raw poison scanned");
                hm[3] = 0.0f;
                ASSERT_EQ(perception_heatmap_raw_scan(hm, 4), 1,
                          "clean heatmap passes");
                ASSERT_EQ(perception_heatmap_raw_scan(hm, 0), 0,
                          "empty heatmap not valid");
            }
            ASSERT_EQ(perception_heading_ok(1000000.0), 1,
                      "heading bound inclusive");
            ASSERT_EQ(perception_heading_ok(1e30), 0,
                      "heading huge rejected");
            ASSERT_EQ(perception_heading_ok(NAN), 0,
                      "heading NaN rejected");
            {
                double dh = 0.0;
                ASSERT_EQ(perception_heading_normalize(1e12, &dh), 1,
                          "huge dh normalized O(1) bounded");
                ASSERT(dh >= -3.141592653589793 &&
                       dh <= 3.141592653589793,
                       "normalized dh in [-pi,pi]");
                ASSERT_EQ(perception_heading_normalize(
                              3.141592653589793, &dh), 1,
                          "pi normalize ok");
                ASSERT(dh > 3.14, "pi stays pi");
                ASSERT_EQ(perception_heading_normalize(
                              -4.71238898038469, &dh), 1,
                          "-3pi/2 normalize ok");
                ASSERT(dh > 1.57 && dh < 1.58,
                       "-3pi/2 wraps to pi/2");
                ASSERT_EQ(perception_heading_normalize(NAN, &dh), 0,
                          "NaN dh rejected");
                ASSERT_EQ(perception_heading_normalize(INFINITY, &dh),
                          0, "Inf dh rejected");
                ASSERT_EQ(perception_heading_normalize(0.0, NULL), 0,
                          "null out rejected");
            }
            ASSERT_EQ(perception_degraded_bits_ex(
                          0, 0, 0, PERCEPTION_TS_OK, 0, 1),
                      PERCEPTION_DEGRADED_TRUNCATED,
                      "truncated sets truncated bit");
            ASSERT_EQ(perception_input_degraded(
                          PERCEPTION_SOURCE_LIDAR_DBSCAN,
                          PERCEPTION_DEGRADED_TRUNCATED, 0, 0), 1,
                      "truncated frame degraded not clean");
            ASSERT_EQ(perception_stamp_inconsistent(
                          PERCEPTION_SOURCE_LIDAR_DBSCAN,
                          PERCEPTION_DEGRADED_TRUNCATED, 0), 0,
                      "truncated bit known consistent");
            /* R13 聚类截断显形：129 有效簇 -> 128 + 位 */
            {
                static ClusterBounds many[129];
                memset(many, 0, sizeof(many));
                for (int i = 0; i < 129; i++) {
                    many[i].point_count = 3;
                    /* R18 簇中心域 |cx|<=1000（det xy 帽）：
                     * 间距 7m 仍不触发碎片合并、末簇 906 入域 */
                    many[i].cx = (float)(10 + i * 7);
                    many[i].cy = 0.0f;
                    many[i].width = 2.0f;
                    many[i].length = 4.0f;
                    many[i].confidence = 0.9f;
                }
                PerceptionFramePose pose;
                memset(&pose, 0, sizeof(pose));
                pose.frame_id = 1;
                pose.lane_count = 2;
                pose.lane_width = 3.5;
                ObstacleList out;
                ASSERT_EQ(perception_clusters_to_obstacles(
                              many, 129, &pose, &out), 128,
                          "clusters capped at capacity");
                ASSERT_EQ(out.count, 128, "cluster count capped");
                ASSERT((out.degraded &
                        PERCEPTION_DEGRADED_TRUNCATED) != 0,
                       "cluster truncation visible");
                ASSERT_EQ(perception_clusters_to_obstacles(
                              many, 3, &pose, &out), 3,
                          "clusters recover under capacity");
                ASSERT_EQ(out.degraded &
                              PERCEPTION_DEGRADED_TRUNCATED, 0,
                          "no truncation bit under capacity");
            }
        }
    }
    /* R8 静态窗拆分：主输入 5s、辅助 15s，不再共用放宽 */
    ASSERT_EQ(PERCEPTION_STATIC_INPUT_MAX_AGE_US, 5000000ull,
              "static main-input window 5s");
    ASSERT_EQ(PERCEPTION_AUX_STATIC_MAX_AGE_US, 15000000ull,
              "static aux window 15s");
    /* R8 辅助值域：位姿/camera intensity/road geometry */
    ASSERT_EQ(perception_aux_pose_ok(100.0, -50.0, 1.8), 1,
              "pose in domain");
    ASSERT_EQ(perception_aux_pose_ok(1e30, 0.0, 0.0), 0,
              "pose x=1e30 out (finite poison)");
    ASSERT_EQ(perception_aux_pose_ok(0.0, 0.0, 1e30), 0,
              "pose z=1e30 out");
    ASSERT_EQ(perception_camera_intensity_ok(0.5f), 1,
              "camera intensity upper bound inclusive");
    ASSERT_EQ(perception_camera_intensity_ok(0.51f), 0,
              "camera intensity above producer domain out");
    ASSERT_EQ(perception_camera_intensity_ok(1e30f), 0,
              "camera intensity 1e30 out");
    ASSERT_EQ(perception_camera_intensity_ok(-0.1f), 0,
              "camera intensity negative out");
    ASSERT_EQ(perception_road_geometry_ok(4.0, 3.5), 1,
              "road geometry in domain");
    ASSERT_EQ(perception_road_geometry_ok(2.9, 3.5), 0,
              "fractional lane_count out, no silent truncation");
    ASSERT_EQ(perception_road_geometry_ok(0.0, 3.5), 0,
              "lane_count 0 out");
    ASSERT_EQ(perception_road_geometry_ok(4.0, 0.1), 0,
              "lane_width below domain out");
    PASS();
}

static void test_perception_clusters_timestamp_backfill(void) {
    TEST("clusters_to_obstacles: timestamp_us 回填（sensor 恒 0 修复）");
    ObstacleList out;
    PerceptionFramePose pose = {7, 0.0, 0.0, 4, 3.5, 0, 0.0, 1.8, 987654321ull};
    ClusterBounds cb;
    memset(&cb, 0, sizeof(cb));
    cb.cx = 10.0f; cb.cy = 0.0f; cb.width = 0.4f; cb.length = 2.0f;
    cb.point_count = 12; cb.confidence = 0.8f; cb.cls = CLS_VEHICLE;
    ASSERT_EQ(perception_clusters_to_obstacles(&cb, 1, &pose, &out), 1,
              "one obstacle");
    ASSERT_EQ(out.timestamp_us, 987654321ull,
              "output timestamp must be input sample time, not 0");
    /* 确证空帧（无聚类）同样打戳 */
    ASSERT_EQ(perception_clusters_to_obstacles(NULL, 0, &pose, &out), 0,
              "empty confirmed frame");
    ASSERT_EQ(out.count, 0, "empty count");
    ASSERT_EQ(out.timestamp_us, 987654321ull, "empty frame still timestamped");
    PASS();
}

static void test_perception_clusters_null_and_noise(void) {
    TEST("clusters_to_obstacles: NULL 入参安全 + 小簇（噪声）丢弃");
    ObstacleList out;
    PerceptionFramePose pose = {1, 0.0, 0.0, 4, 3.5, 0};
    ASSERT_EQ(perception_clusters_to_obstacles(NULL, 0, &pose, &out), 0,
              "NULL clusters → 0");
    ClusterBounds cb;
    memset(&cb, 0, sizeof(cb));
    cb.point_count = 2;   /* < 3 视为噪声 */
    ASSERT_EQ(perception_clusters_to_obstacles(&cb, 1, &pose, &out), 0,
              "2-point cluster is noise");
    ASSERT_EQ(out.count, 0, "output count must be 0");
    PASS();
}

static void test_perception_clusters_type_and_geometry(void) {
    TEST("clusters_to_obstacles: 尺寸启发式 → 车/行人/骑行者类型");
    ObstacleList out;
    PerceptionFramePose pose = {7, 0.0, 0.0, 4, 3.5, 0};
    ClusterBounds cb[3];
    memset(cb, 0, sizeof(cb));
    /* 车：车头面 → 车体系纵向薄、横向 2m */
    cb[0].cx = 20.0f; cb[0].cy = -1.75f; cb[0].width = 0.4f; cb[0].length = 2.0f;
    cb[0].point_count = 12; cb[0].confidence = 0.8f; cb[0].cls = CLS_VEHICLE;
    /* 行人：0.5×0.5 */
    cb[1].cx = 6.0f;  cb[1].cy = 8.5f;  cb[1].width = 0.5f; cb[1].length = 0.5f;
    cb[1].point_count = 6;  cb[1].confidence = 0.5f; cb[1].cls = CLS_PEDESTRIAN;
    /* 骑行者 */
    cb[2].cx = 9.0f;  cb[2].cy = -4.0f; cb[2].width = 1.0f; cb[2].length = 2.0f;
    cb[2].min_z = 0.5f; cb[2].max_z = 1.8f;
    cb[2].point_count = 8;  cb[2].confidence = 0.5f; cb[2].cls = CLS_CYCLIST;

    uint32_t n = perception_clusters_to_obstacles(cb, 3, &pose, &out);
    ASSERT_EQ(n, 3, "3 clusters → 3 obstacles");
    ASSERT_EQ(out.frame_id, 7, "frame_id propagated");
    ASSERT_EQ(out.obstacles[0].type, OBJ_TYPE_VEHICLE, "cluster 0 → vehicle");
    ASSERT_EQ(out.obstacles[1].type, OBJ_TYPE_PEDESTRIAN, "cluster 1 → pedestrian");
    ASSERT_EQ(out.obstacles[2].type, OBJ_TYPE_CYCLIST, "cluster 2 → cyclist");
    /* 车体坐标原样透传（簇中心即障碍物位置） */
    ASSERT_NEAR(out.obstacles[0].x, 20.0, 1e-6, "x passthrough");
    ASSERT_NEAR(out.obstacles[0].y, -1.75, 1e-6, "y passthrough");
    ASSERT_NEAR(out.obstacles[1].width, 0.5, 1e-6, "pedestrian width kept");
    PASS();
}

static void test_perception_lane_id_oneway_side_offset(void) {
    TEST("clusters_to_obstacles: 单向路 lane_id 使用 side_offset（-N·w/2）");
    ObstacleList out;
    /* 单向 4 车道：车道中心 -1.75 / -5.25 / -8.75 / -12.25（最内侧 idx0）。
     * 旧公式 (-y)/w+(N-1)/2 会把 -1.75 算成 lane 2 / -5.25 算成 lane 3。 */
    PerceptionFramePose pose = {9, 0.0, 0.0, 4, 3.5, 1};
    ClusterBounds cb[2];
    memset(cb, 0, sizeof(cb));
    for (int i = 0; i < 2; ++i) {
        cb[i].point_count = 10; cb[i].confidence = 0.8f; cb[i].cls = CLS_VEHICLE;
        cb[i].cx = 10.0f; cb[i].width = 1.8f; cb[i].length = 4.0f;
    }
    cb[0].cy = -1.75f;  /* 最内侧车道中心 */
    cb[1].cy = -5.25f;  /* 次内侧车道中心 */

    ASSERT_EQ(perception_clusters_to_obstacles(cb, 2, &pose, &out), 2,
              "2 clusters → 2 obstacles");
    ASSERT_EQ(out.obstacles[0].lane_id, 0, "y=-1.75 → lane 0（含 side_offset）");
    ASSERT_EQ(out.obstacles[1].lane_id, 1, "y=-5.25 → lane 1（含 side_offset）");
    PASS();
}

/* ── 碎片合并（一个目标不应报成多个障碍物；E2E 收益未证实，
 *    也不是 straight_road 那条 FAIL 的成因 —— 见 perception_points.c 头注）── */

static void test_cluster_fragments_merged_into_one(void) {
    TEST("clusters_to_obstacles: 同一目标的碎片（正面 + 近侧面）并成一个");
    ObstacleList out;
    PerceptionFramePose pose = {1, 0.0, 0.0, 4, 3.5, 0};
    ClusterBounds cb[2];
    memset(cb, 0, sizeof(cb));
    /* 取自 8m/10° 的离线探针实测：正面主簇 2001 点 + 近侧面细长条（y 向仅 0.02m） */
    cb[0].point_count = 2001; cb[0].cls = CLS_VEHICLE;
    cb[0].cx = 5.61f; cb[0].cy = 1.30f; cb[0].width = 2.31f; cb[0].length = 2.08f;
    cb[1].point_count = 47;   cb[1].cls = CLS_VEHICLE;
    cb[1].cx = 8.61f; cb[1].cy = 0.39f; cb[1].width = 2.35f; cb[1].length = 0.02f;

    ASSERT_EQ(perception_clusters_to_obstacles(cb, 2, &pose, &out), 1,
              "碎片应并成 1 个障碍物");
    /* 并集包围盒 x∈[4.46,9.79] y∈[0.26,2.34] → 中心 (7.12, 1.30) */
    ASSERT_NEAR(out.obstacles[0].x, 7.12, 0.05, "并集中心 x");
    ASSERT_NEAR(out.obstacles[0].y, 1.30, 0.05, "并集中心 y");
    PASS();
}

static void test_cluster_fragments_do_not_cross_lanes(void) {
    TEST("clusters_to_obstacles: 相邻车道两辆车不并（间隙 1.5m > 1.0m 闸）");
    ObstacleList out;
    PerceptionFramePose pose = {1, 0.0, 0.0, 4, 3.5, 0};
    ClusterBounds cb[2];
    memset(cb, 0, sizeof(cb));
    for (int i = 0; i < 2; i++) {
        cb[i].point_count = 300; cb[i].cls = CLS_VEHICLE;
        cb[i].cx = 30.0f; cb[i].width = 4.6f; cb[i].length = 2.0f;
    }
    cb[0].cy = -1.75f;   /* 车道中心距 3.5m、车宽 2.0 → 空隙 1.5m */
    cb[1].cy = -5.25f;
    ASSERT_EQ(perception_clusters_to_obstacles(cb, 2, &pose, &out), 2,
              "相邻车道的两辆车必须保持 2 个");
    PASS();
}

static void test_cluster_fragments_dimensional_guard(void) {
    TEST("clusters_to_obstacles: 并起来不像一辆车 → 拒绝（第二道闸）");
    ObstacleList out;
    PerceptionFramePose pose = {1, 0.0, 0.0, 4, 3.5, 0};
    ClusterBounds cb[2];
    memset(cb, 0, sizeof(cb));
    for (int i = 0; i < 2; i++) {
        cb[i].point_count = 300; cb[i].cls = CLS_VEHICLE;
        cb[i].cx = 30.0f; cb[i].width = 4.6f; cb[i].length = 2.0f;
    }
    /* 间距 2.4m - 两个 y 向 2.0m 的半宽 → 间隙 0.4m ≤ 1.0m（过第一闸），
     * 但并集 y 向跨度 = 2.4 + 2.0 = 4.4m > 3.5m（不像一辆车）→ 必须拒绝 */
    cb[0].cy = -1.75f;
    cb[1].cy = -4.15f;
    ASSERT_EQ(perception_clusters_to_obstacles(cb, 2, &pose, &out), 2,
              "并集超出一辆车占地时必须保持 2 个");
    PASS();
}

static void test_perception_clusters_lane_id(void) {
    TEST("clusters_to_obstacles: lane_id 反算 + 越界夹取");
    ObstacleList out;
    /* ego 在 y=0、朝向 0；车道宽 3.5、4 条 → 最左 lane 0（y>0 侧） */
    PerceptionFramePose pose = {1, 0.0, 0.0, 4, 3.5, 0};
    ClusterBounds cb[3];
    memset(cb, 0, sizeof(cb));
    for (int i = 0; i < 3; i++) {
        cb[i].point_count = 5;
        cb[i].cls = CLS_VEHICLE;
        cb[i].width = 0.4f; cb[i].length = 2.0f;
    }
    cb[0].cy = 0.0f;    /* 车道中间 → 世界 y=0 → lane 2（右二） */
    cb[1].cy = 5.25f;   /* 车体左 5.25 → 世界 y=+5.25 → lane 0 */
    cb[2].cy = -99.0f;  /* 远超出右侧 → 夹到 lane 3 */

    ASSERT_EQ(perception_clusters_to_obstacles(cb, 3, &pose, &out), 3, "3 obstacles");
    ASSERT_EQ(out.obstacles[0].lane_id, 2, "y=0 → middle-right lane");
    ASSERT_EQ(out.obstacles[1].lane_id, 0, "leftmost lane");
    ASSERT_EQ(out.obstacles[2].lane_id, 3, "clamped to last lane");
    PASS();
}

/* 这条是 perception_node 选 GROUND_REMOVE_NONE 的依据：真点云（z 恒 0）在
 * RANSAC 下会被整帧当"地面"清空 → 0 簇。回归保护：谁把 ground_mode 改回
 * RANSAC，这里立刻红。
 *
 * 注意这个坑是**点数相关**的、因而更隐蔽：ransac_fit_ground() 的候选平面
 * 预筛要求 quick_count >= 20，而 quick_count 只在 min(50, n) 个点上采样，
 * 所以只有 n >= 20 的点云才真的会拟合出 z=0 平面（命中 100% 内点 → 全部移除）；
 * n < 20 时 RANSAC 直接放弃、地面去除静默失效。同一辆车 8m 处（约 30 点）
 * 会消失、30m 处（约 8 点）反而可见 —— 正是"看不见近处、看得见远处"的
 * 反直觉漏检。故用 25 点覆盖 n>=20 这一档。 */
static void test_perception_ground_remove_none_rationale(void) {
    TEST("dbscan: z=0 点云 RANSAC 清空、GROUND_REMOVE_NONE 保留");
    enum { N_PTS = 25 };   /* 5×5，>=20 才会触发 ransac_fit_ground 的预筛 */
    Point3D pts[N_PTS], work[N_PTS];
    int k = 0;
    for (int gx = 0; gx < 5; gx++) {
        for (int gy = 0; gy < 5; gy++) {
            pts[k].x = (float)gx * 1.0f;
            pts[k].y = (float)gy * 1.0f;
            pts[k].z = 0.0f;            /* 真点云只有障碍物命中，z 恒 0 */
            pts[k].intensity = 1.0f;
            k++;
        }
    }
    srand(42u);

    DbscanCluster db;
    dbscan_init(&db, 2.0f, 4);
    dbscan_set_ransac(&db, 100, 0.2f, 0.3f);
    memcpy(work, pts, sizeof(pts));
    ASSERT_EQ(dbscan_run(&db, work, N_PTS), 0,
              "RANSAC ground removal wipes a z=0 cloud (this is why we use NONE)");

    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    memcpy(work, pts, sizeof(pts));
    ASSERT(dbscan_run(&db, work, N_PTS) >= 1,
           "GROUND_REMOVE_NONE must keep the cluster");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* LiDAR 观测模型（lidar_scan.{h,c}）— 3D 扫描 / 容量守卫 / 可达性 */
/* ══════════════════════════════════════════════════════════ */

/* 几何测试用：关掉噪声/丢失，让结果只由几何决定（不 flaky）。 */
static LidarScanPlan make_scan_plan(int az_rays, int channels,
                                    double range_m, double hfov_deg) {
    LidarScanPlan p;
    memset(&p, 0, sizeof(p));
    p.azimuth_rays    = az_rays;
    p.channels        = channels;
    p.hfov_deg        = hfov_deg;
    p.vfov_min_deg    = -20.0;
    p.vfov_max_deg    = 2.0;
    p.range_max_m     = range_m;
    p.mount_height_m  = 1.8;
    p.noise_std_m     = 0.0;
    p.noise_rel       = 0.0;
    p.loss_rate       = 0.0;
    p.intensity_tau_m = 30.0;
    p.sweep_us        = 50000.0;
    return p;
}

static LidarScanTarget make_target(double x, double y, double l, double w, double h) {
    LidarScanTarget t;
    memset(&t, 0, sizeof(t));
    t.x = x; t.y = y; t.length = l; t.width = w; t.height = h;
    return t;
}

static void test_lidar_scan_azimuth_fov_bounds(void) {
    TEST("lidar_scan: FOV 内目标命中 / FOV 外不命中");
    LidarScanPlan plan = make_scan_plan(241, 1, 100.0, 120.0);
    LidarPointCloud cloud;
    const double r = 50.0;

    /* channels=1 → 射线恒在传感器水平面（安装高 1.8m）。目标取 3.0m 高
     * （高过安装面）以便只考验方位角几何，不受"低于安装面看不见"影响。 */
    const double b_in = 30.0 * M_PI / 180.0;   /* ±60° 之内 */
    LidarScanTarget t = make_target(r * cos(b_in), r * sin(b_in), 4.6, 2.0, 3.0);
    uint64_t rng = lidar_scan_rng_seed(1u);
    uint32_t n = lidar_scan_generate(&plan, &t, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL);
    ASSERT(n > 0, "target at +30deg should be hit, got 0 points");

    const double b_out = 70.0 * M_PI / 180.0;  /* ±60° 之外 */
    t = make_target(r * cos(b_out), r * sin(b_out), 4.6, 2.0, 3.0);
    rng = lidar_scan_rng_seed(1u);
    n = lidar_scan_generate(&plan, &t, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL);
    ASSERT_EQ(n, 0, "target at +70deg (outside FOV) should miss");
    PASS();
}

static void test_lidar_scan_range_limit(void) {
    TEST("lidar_scan: 量程外的目标不产生点（量程放开后命中）");
    LidarScanPlan plan = make_scan_plan(241, 1, 60.0, 120.0);
    LidarPointCloud cloud;
    /* 3.0m 高：高过安装面，确保考验的是量程而不是仰角 */
    LidarScanTarget t = make_target(90.0, 0.0, 4.6, 2.0, 3.0);  /* 正前方 90m */

    uint64_t rng = lidar_scan_rng_seed(7u);
    ASSERT_EQ(lidar_scan_generate(&plan, &t, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL), 0,
              "90m target with 60m range must yield no points");

    plan.range_max_m = 120.0;   /* 同目标、只放量程 */
    rng = lidar_scan_rng_seed(7u);
    ASSERT(lidar_scan_generate(&plan, &t, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL) > 0,
           "90m target with 120m range should be hit, got 0");
    PASS();
}

static void test_lidar_scan_capacity_guard(void) {
    TEST("lidar_scan: 命中超容量 → 写点数封顶且上报丢弃（旧实现越界）");
    LidarScanPlan plan = make_scan_plan(2048, 32, 200.0, 120.0);
    /* 罩住整个 FOV 的大盒子：65536 根射线全部命中 */
    LidarScanTarget t = make_target(50.0, 0.0, 100.0, 200.0, 200.0);
    LidarPointCloud cloud;
    uint64_t rng = lidar_scan_rng_seed(3u);
    uint32_t dropped = 0;
    const uint32_t written = lidar_scan_generate(&plan, &t, 1, 0, 0, 0, 1, 1,
                                                 &rng, &cloud, &dropped);
    const uint32_t cap = (uint32_t)(sizeof(cloud.points) / sizeof(cloud.points[0]));
    ASSERT_EQ(written, cap, "written points must stop exactly at capacity");
    ASSERT_EQ(cloud.count, cap, "cloud.count must not exceed capacity");
    ASSERT(dropped > 0, "capacity overflow must be reported as dropped, got 0");
    PASS();
}

static void test_lidar_scan_deterministic(void) {
    TEST("lidar_scan: 同种子+同输入 → 同点云（自持 RNG，不碰全局 rand）");
    LidarScanPlan plan = make_scan_plan(180, 4, 120.0, 120.0);
    plan.noise_std_m = 0.05;
    plan.noise_rel   = 0.002;
    plan.loss_rate   = 0.10;

    LidarScanTarget ts[2];
    ts[0] = make_target(30.0,  1.5, 4.6, 2.0, 1.5);
    ts[1] = make_target(12.0, -2.0, 0.5, 0.5, 1.7);

    LidarPointCloud a, b;
    uint64_t ra = lidar_scan_rng_seed(2026u);
    uint64_t rb = lidar_scan_rng_seed(2026u);
    const uint32_t na = lidar_scan_generate(&plan, ts, 2, 0, 0, 0, 1, 1, &ra, &a, NULL);
    const uint32_t nb = lidar_scan_generate(&plan, ts, 2, 0, 0, 0, 1, 1, &rb, &b, NULL);

    ASSERT_EQ(na, nb, "same seed must give same point count");
    ASSERT(na > 0, "expected some hits in the scene");
    if (memcmp(&a, &b, sizeof(a)) != 0) {
        FAIL("same seed produced different clouds");
        return;
    }
    PASS();
}

static void test_lidar_scan_z_axis(void) {
    TEST("lidar_scan: 多层扫描有非零 z；单层退化为平面（z 恒 0）");
    LidarPointCloud cloud;

    LidarScanPlan multi = make_scan_plan(360, 8, 120.0, 120.0);
    LidarScanTarget near_car = make_target(20.0, 0.0, 4.6, 2.0, 1.5);
    uint64_t rng = lidar_scan_rng_seed(11u);
    ASSERT(lidar_scan_generate(&multi, &near_car, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL) > 0,
           "expected hits on 20m target");
    int nonzero_z = 0;
    for (uint32_t i = 0; i < cloud.count; i++) {
        if (fabs((double)cloud.points[i].z) > 1e-6) { nonzero_z = 1; break; }
    }
    ASSERT(nonzero_z, "channels>1 must produce 3D points with z != 0");

    /* 单层：射线在传感器水平面，用高过安装面的目标才扫得到 */
    LidarScanPlan single = make_scan_plan(360, 1, 120.0, 120.0);
    LidarScanTarget tall = make_target(20.0, 0.0, 4.6, 2.0, 3.0);
    rng = lidar_scan_rng_seed(11u);
    ASSERT(lidar_scan_generate(&single, &tall, 1, 0, 0, 0, 1, 1, &rng, &cloud, NULL) > 0,
           "single layer should still hit a target taller than the mount");
    for (uint32_t i = 0; i < cloud.count; i++) {
        if (fabs((double)cloud.points[i].z) > 1e-6) {
            FAIL("channels==1 must stay planar (z == 0)");
            return;
        }
    }
    PASS();
}

static void test_lidar_scan_detectable_range(void) {
    TEST("lidar_scan: 可达距离单调（量程/分辨率↑ 不减，车 >= 行人）");
    LidarScanPlan plan = make_scan_plan(720, 8, 120.0, 120.0);
    const double car = lidar_scan_detectable_range(&plan, 2.0, 4.6, 1.5, 2.0, 4);
    const double ped = lidar_scan_detectable_range(&plan, 0.5, 0.5, 1.7, 2.0, 4);
    ASSERT(car > 0.0, "car should be detectable within 120m");
    ASSERT(ped > 0.0, "pedestrian should be detectable within 120m");
    ASSERT(car >= ped, "bigger target must not be less detectable");

    LidarScanPlan short_range = plan;
    short_range.range_max_m = 60.0;
    ASSERT(car >= lidar_scan_detectable_range(&short_range, 2.0, 4.6, 1.5, 2.0, 4),
           "larger range_max must not reduce detectable range");

    LidarScanPlan low_res = plan;
    low_res.azimuth_rays = 240;   /* 旧实现的 0.5°/根 */
    ASSERT(car >= lidar_scan_detectable_range(&low_res, 2.0, 4.6, 1.5, 2.0, 4),
           "higher azimuth resolution must not reduce detectable range");
    PASS();
}

static void test_lidar_scan_plan_sanitize(void) {
    TEST("lidar_scan: plan 夹紧（量程<=200 / rays<=2048 / channels>=1）");
    LidarScanPlan bad;
    memset(&bad, 0, sizeof(bad));
    bad.azimuth_rays    = 99999;
    bad.channels        = 0;
    bad.hfov_deg        = 120.0;
    bad.range_max_m     = 5000.0;
    bad.mount_height_m  = 1.8;
    bad.intensity_tau_m = 30.0;
    bad.loss_rate       = 5.0;
    bad.noise_rel       = 5.0;

    ASSERT(lidar_scan_plan_sanitize(&bad) == 1, "out-of-range plan must report clamping");
    ASSERT_EQ(bad.azimuth_rays, 2048, "azimuth_rays clamp");
    ASSERT_EQ(bad.channels, 1, "channels clamp");
    ASSERT(bad.range_max_m <= LIDAR_SCAN_MAX_RANGE_M + 1e-9,
           "range must clamp to the transfer contract limit");
    ASSERT(bad.loss_rate >= 0.0 && bad.loss_rate <= 1.0, "loss_rate clamp");
    ASSERT(bad.noise_rel <= 0.1, "noise_rel clamp");
    ASSERT(bad.vfov_max_deg > bad.vfov_min_deg, "vfov span must stay non-degenerate");

    LidarScanPlan ok = make_scan_plan(720, 8, 120.0, 120.0);
    ASSERT(lidar_scan_plan_sanitize(&ok) == 0, "valid plan must be reported unchanged");
    PASS();
}

static void test_lidar_scan_height_and_range_contract(void) {
    TEST("lidar_scan: 高度启发式 + 量程上限与传输契约一致（防漂移）");
    ASSERT_NEAR(lidar_scan_height_from_width(0.5), 1.7, 1e-9, "pedestrian 0.5m -> 1.7m");
    ASSERT_NEAR(lidar_scan_height_from_width(2.0), 1.5, 1e-9, "car 2.0m -> 1.5m");
    ASSERT_NEAR(lidar_scan_height_from_width(0.0), 1.5, 1e-9, "degenerate -> fallback 1.5m");
    ASSERT(LIDAR_SCAN_MAX_RANGE_M == (double)LIDAR_POINT_CLOUD_MAX_RANGE_M,
           "lidar_scan range cap must equal lidar_contract's LIDAR_POINT_CLOUD_MAX_RANGE_M");
    PASS();
}


/* ══════════════════════════════════════════════════════════ */
/* Lane Match M3 helper（flowsim_node.cpp::compute_lane_match 抽出的纯算法）*/
/* ══════════════════════════════════════════════════════════ */
/* D2-04 M3 起 compute_lane_match 输出 10 字段（M2 5 + M3 5）。其中 4 个核心算法
 * 在 flowsim/lane_match_helpers.{h,cpp} 里抽出成 extern "C" 纯函数，可直接调：
 *   - flowsim_lm_curvature_3pt        三点曲率（Menger 公式，带符号）
 *   - flowsim_lm_synthesize_lanelet_id M2/M3 step1 占位 llt_id 合成公式
 *   - flowsim_lm_pick_adjacent_lane_id closest-on-side 邻 lane 挑选
 *   - flowsim_lm_zero_outputs_on_failure 失败路径 10 字段归零
 *
 * esmini 路网相关部分（world_to_frenet / lane_width / drivable_lane_ids）由
 * compute_lane_match 集成时调 `g.roads.*`，本测试只覆盖纯算法（不依赖 esmini）。
 * 路网集成覆盖在 tests/test_adas_nodes_logic 之外的 test_road_network 里（场景无关
 * invariant 测试）+ demo runtime smoke（scripts/demo.sh --no-browser 10s）。 */

/* ── 1. 三点曲率：直线 → ≈ 0 ── */
static void test_compute_lane_match_curvature_straight_zero(void) {
    TEST("compute_lane_match: 三点共线 -> curvature ≈ 0 (±0.01)");
    /* 水平直线：y 恒为 0，x 等距。三点严格共线 → Menger 分子 cross = 0 → κ = 0 */
    const double k1 = flowsim_lm_curvature_3pt(0.0, 0.0,  1.0, 0.0,  2.0, 0.0);
    ASSERT_NEAR(k1, 0.0, 0.01, "horizontal colinear: kappa should be 0");
    /* 反向点序也得 0（cross 变号但 |kappa| 仍是 0） */
    const double k2 = flowsim_lm_curvature_3pt(2.0, 0.0,  1.0, 0.0,  0.0, 0.0);
    ASSERT_NEAR(k2, 0.0, 0.01, "horizontal colinear reversed: kappa should be 0");
    /* 倾斜直线 */
    const double k3 = flowsim_lm_curvature_3pt(0.0, 0.0,  1.0, 1.0,  2.0, 2.0);
    ASSERT_NEAR(k3, 0.0, 0.01, "45-degree colinear: kappa should be 0");
    PASS();
}

/* ── 2. 三点曲率：左弯 → > 0 ── */
static void test_compute_lane_match_curvature_left_turn_positive(void) {
    TEST("compute_lane_match: 左弯三点（CCW 弧）-> curvature > 0");
    /* 单位圆 R=1：3 点取 0°, 60°, 120° 走 CCW（左转方向），间距近 1m 量级。
     * 这三个点的外接圆就是原单位圆 → κ = 1/R = 1.0。
     * cross 方向：CCW → z 分量 > 0 → signed κ > 0。 */
    const double c60 = 0.5;
    const double s60 = 0.866025403784;
    const double c120 = -0.5;
    const double s120 = 0.866025403784;
    const double kappa = flowsim_lm_curvature_3pt(
        1.0, 0.0,         /* (1, 0) = 0 deg */
        c60, s60,         /* (0.5, sqrt(3)/2) = 60 deg */
        c120, s120);      /* (-0.5, sqrt(3)/2) = 120 deg */
    ASSERT(kappa > 0.5,
           "left arc points should give positive curvature (got %.4f, want > 0.5)", kappa);
    ASSERT_NEAR(kappa, 1.0, 0.05, "unit-circle 3-point approx should be ~1.0");

    /* 反向点序（右弯，CW）→ κ < 0（验证符号语义） */
    const double kappa_cw = flowsim_lm_curvature_3pt(
        1.0, 0.0,
        c120, s120,
        c60, s60);
    ASSERT(kappa_cw < -0.5,
           "reversed (CW) arc should give negative curvature (got %.4f)", kappa_cw);
    PASS();
}

/* ── 3. lane_match 字段语义：合成 llt_id + 失败路径零化（覆盖「已知 width=3.5 → 输出 3.5」测试意图）── */
/* 「已知 width=3.5 → 输出 3.5」测试意图是验证 lane_width 字段的透传语义。
 * 在不依赖 esmini 的前提下，把这条拆成两部分：
 *   - 验证合成 llt_id 公式的正确性（这是 lane_match_id 字段的来源）
 *   - 验证失败路径零化函数对 lane_width 也置 0（关键 invariant）：
 *     一旦 compute_lane_match 进入失败分支，所有字段必须一致归零，
 *     不能保留 stale 的 3.5。 */
static void test_compute_lane_match_synthesize_and_zero_path(void) {
    TEST("compute_lane_match: synthesize_lanelet_id 公式 + 失败路径零化");
    /* 合成公式: road_id*1000 + (lane_id+500)
     * road=0, lane=-1 -> 0*1000 + 499 = 499
     * road=0, lane= 0 -> 0*1000 + 500 = 500  (ref line 不参与，但公式仍算)
     * road=0, lane= 1 -> 0*1000 + 501 = 501
     * road=5, lane=-3 -> 5*1000 + 497 = 5497
     * road=1000, lane=-100 -> 1000*1000 + 400 = 1000400 */
    ASSERT(flowsim_lm_synthesize_lanelet_id(0, -1) == 499ULL,
           "synthesize(0, -1) should be 499");
    ASSERT(flowsim_lm_synthesize_lanelet_id(0, 0) == 500ULL,
           "synthesize(0, 0) should be 500 (ref line but formula still applies)");
    ASSERT(flowsim_lm_synthesize_lanelet_id(5, -3) == 5497ULL,
           "synthesize(5, -3) should be 5497");
    ASSERT(flowsim_lm_synthesize_lanelet_id(1000, -100) == 1000400ULL,
           "synthesize(1000, -100) should be 1000400");

    /* 防御: road_id < 0 (不应该发生，esmini 返 >= 0) -> 0 */
    ASSERT(flowsim_lm_synthesize_lanelet_id(-1, -1) == 0ULL,
           "synthesize(-1, -1) should be 0 (defensive)");
    /* 防御: lane_id < -500 -> 合成负数 -> 0 (不合法 llt_id) */
    ASSERT(flowsim_lm_synthesize_lanelet_id(0, -501) == 0ULL,
           "synthesize(0, -501) should be 0 (lane_offset < 0)");

    /* 关键 invariant: 失败路径零化函数对全部 10 字段生效
     * （lane_width=3.5 这个用例的核心: 在 valid=0 时 lane_width 必须也是 0，
     * 不能保留 stale 的 3.5）。 */
    uint64_t llt_id = 999, left_id = 999, right_id = 999;
    double llt_s = 1.0, llt_off = 0.5, h_err = 0.1;
    double curv = 0.2, lw = 3.5;   /* 故意设非零值模拟"漏清零" */
    int valid = 1;
    uint32_t flags = 0xFF;
    flowsim_lm_zero_outputs_on_failure(
        &llt_id, &llt_s, &llt_off, &h_err, &valid,
        &curv, &lw, &left_id, &right_id, &flags);
    ASSERT_EQ(llt_id, 0ULL, "failure path: llt_id must be 0 (not 999)");
    ASSERT_EQ(llt_s, 0.0, "failure path: llt_s must be 0");
    ASSERT_EQ(llt_off, 0.0, "failure path: llt_offset must be 0");
    ASSERT_EQ(h_err, 0.0, "failure path: llt_heading_err_rad must be 0");
    ASSERT_EQ(valid, 0, "failure path: valid must be 0");
    ASSERT_EQ(curv, 0.0, "failure path: curvature must be 0");
    ASSERT_EQ(lw, 0.0, "failure path: lane_width must be 0 (not stale 3.5)");
    ASSERT_EQ(left_id, 0ULL, "failure path: left_lanelet_id must be 0");
    ASSERT_EQ(right_id, 0ULL, "failure path: right_lanelet_id must be 0");
    ASSERT_EQ(flags, 0U, "failure path: flags must be 0");
    PASS();
}

/* ── 4. 邻 lane 查找: 3 车道中中间车道 left/right 都有；边上车道一侧 0 ── */
static void test_compute_lane_match_left_right_neighbors(void) {
    TEST("compute_lane_match: 3 车道 -> 中间 lane 双侧有邻 / 边上 lane 一侧 0");
    /* 模拟 OpenDRIVE 双向 3 车道（右侧 rht_three）:
     *   lane_id: -1, -2, -3
     *   -1 是离参考线最近的（右侧最内车道）
     *   -3 是最外的车道
     * 「中间」车道 = -2（左右各一个邻） */
    const int ids_rht[] = {-1, -2, -3};

    /* 中间车道 -2: 左邻（id 更大）= -1，右邻（id 更小）= -3 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-2, ids_rht, 3, +1), -1,
               "middle (-2) left neighbor should be -1");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-2, ids_rht, 3, -1), -3,
               "middle (-2) right neighbor should be -3");

    /* 边车道 -1: 左邻 = 0（候选里没有 > -1 的 id，但 ref line id=0 不在候选），
     * 右邻 = -2 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_rht, 3, +1), 0,
               "edge (-1) left neighbor must be 0 (no drivable on that side)");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_rht, 3, -1), -2,
               "edge (-1) right neighbor should be -2");

    /* 边车道 -3: 左邻 = -2，右邻 = 0 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-3, ids_rht, 3, +1), -2,
               "edge (-3) left neighbor should be -2");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-3, ids_rht, 3, -1), 0,
               "edge (-3) right neighbor must be 0 (no drivable on that side)");

    /* 4 车道（双侧各有车道）: 正负 id 都存在
     *   lane_id: -2, -1（右行驶）, +1, +2（左行驶 — ref 是 0 不在 drivable 列表）
     * 中间车道 -1: 左邻（id 更大）= +1（跳过 ref 0）, 右邻（id 更小）= -2
     * 中间车道 +1: 左邻 = +2, 右邻 = -1（同样跳过 ref 0）
     * ⚠ ref lane id=0 虽存在但不可行驶（参考线），本 helper 跳过；
     * closest-on-side 自然会找到 +1 / -1 而不是 0。 */
    const int ids_bidir[] = {-2, -1, 1, 2};
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_bidir, 4, +1), +1,
               "middle (-1) left neighbor should be +1 (skipping non-drivable ref 0)");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_bidir, 4, -1), -2,
               "middle (-1) right neighbor should be -2");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(+1, ids_bidir, 4, +1), +2,
               "middle (+1) left neighbor should be +2");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(+1, ids_bidir, 4, -1), -1,
               "middle (+1) right neighbor should be -1 (skipping non-drivable ref 0)");

    /* 真正的边车道 +2（最外左车道）: 左邻 = 0, 右邻 = +1 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(+2, ids_bidir, 4, +1), 0,
               "edge (+2) left neighbor must be 0 (no drivable on outer side)");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(+2, ids_bidir, 4, -1), +1,
               "edge (+2) right neighbor should be +1");
    /* 边车道 -2（最外右车道）: 左邻 = -1, 右邻 = 0 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-2, ids_bidir, 4, +1), -1,
               "edge (-2) left neighbor should be -1");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-2, ids_bidir, 4, -1), 0,
               "edge (-2) right neighbor must be 0 (no drivable on outer side)");

    /* 退化: 空候选、side=0 -> 0；candidate_ids=nullptr -> 0 */
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_rht, 0, +1), 0,
               "empty candidate list returns 0");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, ids_rht, 3, 0), 0,
               "side=0 returns 0");
    ASSERT_EQ(flowsim_lm_pick_adjacent_lane_id(-1, NULL, 3, +1), 0,
               "NULL candidates returns 0");
    PASS();
}

/* ── 5. 失败路径语义: world_to_frenet 失败 -> 全 10 字段归零 + valid=0 ── */
/* compute_lane_match 是 static 不能直接调；本测试模拟「失败路径」控制流:
 * 通过 flowsim_lm_zero_outputs_on_failure 验证当 flowsim_node.cpp 走 failed
 * 分支（g.roads_loaded=false / world_to_frenet==false / frenet_to_world==false）
 * 时调用方拿到的 10 字段语义。已在用例 3 验证了零化函数本身的正确性，
 * 本用例再补一组对照: 模拟"非零初值 + valid=1 -> 调零化 -> 全 0 + valid=0"
 * 的状态机转移，确保 cJSON 序列化层看到一致状态。
 *
 * 真正的「失败路径 -> valid=0」集成覆盖由 demo runtime smoke 验证
 * （scripts/demo.sh --no-browser 10s，flowsim 启动期 g.roads_loaded=false 时
 * publish_lane_match 走失败路径）。 */
static void test_compute_lane_match_failure_path_zeros(void) {
    TEST("compute_lane_match: 失败路径 -> 全 10 字段 0 + valid=0");
    /* 模拟"成功解算后某帧突然失败"（lane 被画到 junction 里、road_id=-1 等）
     * 的状态机转移: 前一帧 valid=1 的输出被 reset 到全 0。 */
    uint64_t llt_id = 12345;
    double llt_s = 50.0, llt_off = -0.3, h_err = 0.05;
    int valid = 1;
    double curv = 0.01, lw = 3.5;
    uint64_t left_id = 12344, right_id = 12346;
    uint32_t flags = 0;
    /* 模拟失败回调（compute_lane_match 内部任一条件不满足时调零化函数） */
    flowsim_lm_zero_outputs_on_failure(
        &llt_id, &llt_s, &llt_off, &h_err, &valid,
        &curv, &lw, &left_id, &right_id, &flags);
    /* gate lane_match_schema_check 的关键不变量:
     *   1) valid=0
     *   2) llt_id==0（避免"valid=1 requires llt_id>0"语义矛盾）
     *   3) 所有 8 个数值字段都是 0（lane_match_id_mismatch 等下游诊断
     *      不会拿到 stale 数据） */
    ASSERT_EQ(valid, 0, "valid must flip to 0 on failure");
    ASSERT_EQ(llt_id, 0ULL, "llt_id must be 0 on failure (gate invariant)");
    ASSERT_EQ(llt_s, 0.0, "llt_s must be 0 on failure");
    ASSERT_EQ(llt_off, 0.0, "llt_offset must be 0 on failure");
    ASSERT_EQ(h_err, 0.0, "llt_heading_err_rad must be 0 on failure");
    ASSERT_EQ(curv, 0.0, "curvature must be 0 on failure");
    ASSERT_EQ(lw, 0.0, "lane_width must be 0 on failure");
    ASSERT_EQ(left_id, 0ULL, "left_lanelet_id must be 0 on failure");
    ASSERT_EQ(right_id, 0ULL, "right_lanelet_id must be 0 on failure");
    ASSERT_EQ(flags, 0U, "flags must be 0 on failure (ABI reserved)");
    /* 重复调零化: 仍是全 0（幂等性） */
    flowsim_lm_zero_outputs_on_failure(
        &llt_id, &llt_s, &llt_off, &h_err, &valid,
        &curv, &lw, &left_id, &right_id, &flags);
    ASSERT_EQ(valid, 0, "valid stays 0 on repeated zeroing (idempotence)");
    ASSERT_EQ(llt_id, 0ULL, "llt_id stays 0 on repeated zeroing");
    PASS();
}

/* ── 6. 车道归属迟滞: 贴分界线时 lane_id 不得每帧翻转 ── */
/* 2026-10-22 实测根因：world_to_frenet 的 lane_id 是"最近车道中心"硬判据，
 * 自车贴在分界上（实测直道巡航 ego 距分界 0.13m）时每帧翻转，llt_offset
 * 随之在 ±1.6m 之间翻。下游 planning 把 llt_offset 当"相对当前车道中心"
 * 换算横向参考 → 目标每次翻转阶跃一个车道宽（实测 63 次/45s）。
 * flowsim_lm_hold_lane_id 在源头加 0.25·lane_width 迟滞带。
 *
 * 车道宽 3.5m ⇒ 迟滞带 ±0.875m，即必须越过中点 0.875m 以上才改判。 */

/* ── D2-03 Prefer A: real Lanelet2 IDs ≠ synthesize; load-fail ───────── */
static void test_d2_03_lanelet_real_ids(void) {
    TEST("D2-03 Prefer A: load osm_test → real id in Layer and != synthesize");

#if !defined(KUN_HAS_LANELET2) || !KUN_HAS_LANELET2
    printf("  [SKIP] KUN_HAS_LANELET2 not enabled\n");
    return;
#else
    char osm[1024];
    int declared = 0;
    const char* scen = "scenarios/osm_city_map.json";
    if (flowsim_lm_resolve_lanelet_osm(scen, osm, sizeof(osm), &declared) != 0) {
        scen = "../scenarios/osm_city_map.json";
        ASSERT(flowsim_lm_resolve_lanelet_osm(scen, osm, sizeof(osm), &declared) == 0,
               "resolve osm_city_map lanelet.osm");
    }
    ASSERT(declared == 1, "map_file scenario must be declared");
    ASSERT(strstr(osm, "lanelet.osm") != NULL, "path ends with lanelet.osm");

    char err[512];
    FlowsimLaneletMap* map = flowsim_lm_map_load(osm, err, sizeof(err));
    ASSERT(map != NULL, "load osm_test lanelet.osm (err=%s)", err);
    ASSERT(flowsim_lm_map_size(map) > 0, "laneletLayer non-empty");

    /* osm_test node N0: lat=y=146.919678 lon=x=211.507821 */
    const double probe_x = 211.507821;
    const double probe_y = 146.919678;
    const uint64_t real_id = flowsim_lm_map_id_at(map, probe_x, probe_y);
    ASSERT(real_id != 0ULL, "findNearest returned non-zero id");
    ASSERT(flowsim_lm_map_contains(map, real_id) == 1,
           "real id %llu in laneletLayer", (unsigned long long)real_id);

    ASSERT(real_id != flowsim_lm_synthesize_lanelet_id(0, -1),
           "real %llu != synthesize(0,-1)=499", (unsigned long long)real_id);
    ASSERT(real_id != flowsim_lm_synthesize_lanelet_id(1, -1),
           "real %llu != synthesize(1,-1)=1499", (unsigned long long)real_id);
    ASSERT(flowsim_lm_map_contains(map, 0) == 0, "id 0 not in Layer");

    flowsim_lm_map_free(map);
    PASS();

    TEST("D2-03 Prefer A: load missing osm -> FAIL (NULL)");
    char err2[256];
    FlowsimLaneletMap* bad = flowsim_lm_map_load(
        "/tmp/kun_d2_03_definitely_missing_lanelet.osm", err2, sizeof(err2));
    ASSERT(bad == NULL, "missing osm must not load");
    ASSERT(err2[0] != '\0', "error message populated");
    PASS();
#endif
}

static void test_flowsim_lm_hold_lane_id(void) {
    TEST("flowsim_lm_hold_lane_id: 分界附近归属恒定，真越界才改判");

    /* ① 未锁存（held=0）→ 直接采纳候选 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-2, 0, 0.0, 3.5), -2,
              "held=0 must adopt candidate");
    /* ② 车道宽未知（0 或负）→ 直接采纳候选（无从判断分界位置） */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 0.0, 0.0), -1,
              "unknown lane width must adopt candidate");
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 0.0, -1.0), -1,
              "negative lane width must adopt candidate");
    /* ③ 候选与锁存一致 → 恒等 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-2, -2, 1.5, 3.5), -2,
              "same lane is identity even with large offset");

    /* ④ 候选在左（id 增大）：分界带内必须保持锁存 -2。
     *    offset 从 -1.75（锁存车道中心）到 +0.875（分界带边缘）都不改判。 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, -1.75, 3.5), -2,
              "at held lane center must stay");
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 0.0, 3.5), -2,
              "at boundary must stay (no chatter)");
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 0.80, 3.5), -2,
              "just inside hysteresis band must stay");
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 0.875, 3.5), -2,
              "exactly at band edge must stay (strict >)");
    /* 越过带 → 改判到候选 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-1, -2, 1.00, 3.5), -1,
              "past hysteresis band must switch to candidate");

    /* ⑤ 候选在右（id 减小）：镜像语义，符号必须反过来 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-3, -2, -0.80, 3.5), -2,
              "right candidate inside band must stay");
    ASSERT_EQ(flowsim_lm_hold_lane_id(-3, -2, -1.00, 3.5), -3,
              "right candidate past band must switch");
    /* 符号镜像不能写反：候选在右时，正向 offset（往左偏）绝不该改判 */
    ASSERT_EQ(flowsim_lm_hold_lane_id(-3, -2, 2.0, 3.5), -2,
              "right candidate with leftward offset must NOT switch");

    /* ⑥ 抖动用例（本次故障的复现）：自车骑在分界上 ±0.05m 来回抖 40 帧，
     *    硬判据每帧翻，迟滞必须 0 次翻转。 */
    {
        int held = -2;
        int flips_hard = 0, flips_hold = 0;
        int hard_prev = -2;
        int i;
        for (i = 0; i < 40; ++i) {
            /* ±0.05m 抖动相当于 offset 在分界两侧小幅摆动 */
            const double off = (i % 2) ? 0.05 : -0.05;
            const int cand = (off > 0.0) ? -1 : -2;   /* 硬判据：符号一翻就换道 */
            if (cand != hard_prev) flips_hard++;
            hard_prev = cand;
            {
                const int next = flowsim_lm_hold_lane_id(cand, held, off, 3.5);
                if (next != held) flips_hold++;
                held = next;
            }
        }
        ASSERT(flips_hard >= 10, "hard criterion must chatter on boundary");
        ASSERT_EQ(flips_hold, 0, "hysteresis must not chatter on boundary");
        ASSERT_EQ(held, -2, "hysteresis stays on the held lane");
    }

    /* ⑦ 真实超车：从 -5.25 扫到 -1.75（车道宽 3.5），每道只切一次，
     *    且切换点必须落在越过分界之后。 */
    {
        int held = 0;
        int switches = 0;
        double switch_at = 0.0;
        double ego;
        for (ego = -5.25; ego <= -1.75 + 1e-9; ego += 0.05) {
            /* 相对锁存车道中心的偏移：分界在中心 +1.75 */
            const double off = ego - (-5.25);
            const int cand = (off < 1.75) ? -2 : -1;
            const int next = flowsim_lm_hold_lane_id(cand, held, off, 3.5);
            if (held != 0 && next != held) { switches++; switch_at = ego; }
            held = next;
        }
        ASSERT_EQ(switches, 1, "sweep across one boundary switches once");
        ASSERT_EQ(held, -1, "sweep ends on the outer lane");
        ASSERT(switch_at > -3.5,
               "switch happens past the boundary (at -3.5), not before");
    }
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* D2-07 phase 2: obs_lane_match_hint 计算 (fusion_lane_hint.h) */
/* ══════════════════════════════════════════════════════════ */
/*
 * 覆盖 spec §4.2 FR-RT-05 的 v1 简化版算法:
 *   hint = true iff obs 相对 ego 当前车道中心线 lateral 距离 < 3×lane_width
 *
 * 测试要点:
 *   - 同车道（|y - llt_offset| < 0.5·lane_width）→ true
 *   - 邻车道（< 3·lane_width 内）→ true
 *   - 远车道 / 对向车道 → false
 *   - cache.valid=false（lane_match 失效）→ false（向后兼容 + defensive）
 *   - cache fresh=false（陈旧）→ false
 *   - obs.lane_id == -1（感知未分配）→ false
 *   - llt_offset 非零（ego 偏右）时仍按相对偏移计算
 *
 * 全部 6 例对应子任务说明文档的 5+1 例：
 *   same_lane / adjacent_lane / far_lane / invalid_lane_match /
 *   no_lane_assignment / with_llt_offset
 */

/* ── Test 1: 同车道 ── */
static void test_compute_hint_same_lane(void) {
    TEST("compute_hint: 同车道 obs.y=0.5 + lane_width=3.5 → true");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;          /* ego 在车道中央 */
    lm.stamp_us   = 1000ULL;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.id      = 1;
    obs.x       = 30.0f;          /* 纵向 30m */
    obs.y       = 0.5f;           /* 横向 0.5m（与 ego 同车道） */
    obs.lane_id = 0;              /* 已分配车道 */

    ASSERT(fusion_compute_hint(&obs, &lm) == true,
           "same lane obs (y=0.5 < 0.5×lane_width=1.75) must hint=true");
    PASS();
}

/* ── Test 2: 邻车道 ── */
static void test_compute_hint_adjacent_lane(void) {
    TEST("compute_hint: 邻车道 obs.y=4.0 + lane_width=3.5 → true");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.x       = 25.0f;
    obs.y       = 4.0f;           /* 横向 4m（跨过 0.5×3.5=1.75 边界，进入邻车道） */
    obs.lane_id = 1;              /* 邻车道 */

    /* 4.0 < 3.0 × 3.5 = 10.5 → true（覆盖到 ±1 lane） */
    ASSERT(fusion_compute_hint(&obs, &lm) == true,
           "adjacent lane obs (y=4.0 < 3×lane_width=10.5) must hint=true");
    PASS();
}

/* ── Test 3: 远车道（>3×lane_width）── */
static void test_compute_hint_far_lane(void) {
    TEST("compute_hint: 远车道 obs.y=15.0 + lane_width=3.5 → false");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.x       = 20.0f;
    obs.y       = 15.0f;          /* 横向 15m（远在 ±1 lane 之外） */
    obs.lane_id = 5;              /* 远处多车道外的 lane */

    /* 15.0 >= 3 × 3.5 = 10.5 → false */
    ASSERT(fusion_compute_hint(&obs, &lm) == false,
           "far lane obs (y=15.0 >= 3×lane_width=10.5) must hint=false");
    PASS();
}

/* ── Test 4: lane_match 失效（cache.valid=false）── */
static void test_compute_hint_invalid_lane_match(void) {
    TEST("compute_hint: cache.valid=false → 任意 obs 一律 false");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    /* valid = false（lane_match.valid=0 / payload 缺字段 / lane_width<=0） */
    lm.valid      = false;
    lm.fresh      = false;
    lm.lane_width = 3.5;          /* 即便有宽度，valid=false 时 hint 必须 false */
    lm.llt_offset = 0.0;
    lm.stamp_us   = 1000ULL;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.id      = 42;
    obs.x       = 10.0f;
    obs.y       = 0.0f;           /* 完美同车道，但 cache 失效 */
    obs.lane_id = 0;

    ASSERT(fusion_compute_hint(&obs, &lm) == false,
           "cache.valid=false must short-circuit hint=false regardless of obs");
    PASS();
}

/* ── Test 4b: 陈旧数据（fresh=false）── */
static void test_compute_hint_stale_cache(void) {
    TEST("compute_hint: cache.fresh=false（陈旧）→ false");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = false;         /* 陈旧（60Hz fusion + 10Hz lane_match 时常落 6 周期） */
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;
    lm.stamp_us   = 1000ULL;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.x       = 10.0f;
    obs.y       = 0.5f;
    obs.lane_id = 0;

    ASSERT(fusion_compute_hint(&obs, &lm) == false,
           "stale cache (fresh=false) must return false to avoid stale hint");
    PASS();
}

/* ── Test 5: obs 未分配车道（lane_id == -1）── */
static void test_compute_hint_no_lane_assignment(void) {
    TEST("compute_hint: obs.lane_id=-1（感知未分配）→ false");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;
    lm.stamp_us   = 1000ULL;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.x       = 10.0f;
    obs.y       = 0.0f;
    obs.lane_id = -1;              /* 感知无法判断 obs 车道归属 */

    /* lane_id=-1 一律 false，让 planning 自己决定（CLAUDE.md 职责铁律） */
    ASSERT(fusion_compute_hint(&obs, &lm) == false,
           "obs.lane_id=-1 must short-circuit hint=false");
    PASS();
}

/* ── Test 6: ego 偏右（llt_offset 非零）── */
static void test_compute_hint_with_llt_offset(void) {
    TEST("compute_hint: llt_offset=1.0 + obs.y=2.5 + lane_width=3.5 → true");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 1.0;           /* ego 相对车道中心线偏右 1m */
    lm.stamp_us   = 1000ULL;

    Obstacle obs;
    memset(&obs, 0, sizeof(obs));
    obs.x       = 15.0f;
    obs.y       = 2.5f;
    obs.lane_id = 0;
    /* 相对车道中心线 lateral = 2.5 - 1.0 = 1.5 < 0.5×3.5=1.75（同车道）
     * 或 < 3×3.5=10.5（覆盖 ±1 lane）；算法上同车道 + 邻车道都覆盖 → true */

    ASSERT(fusion_compute_hint(&obs, &lm) == true,
           "ego offset=1.0 + obs.y=2.5 -> lateral=1.5 (still in ego lane or adj) must hint=true");
    PASS();
}

/* ── Test 7 (额外): cache 陈旧度检查（check_freshness） ── */
static void test_lane_hint_cache_freshness(void) {
    TEST("lane_hint cache: check_freshness 边界（陈旧/新鲜/future ts）");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.5;
    lm.stamp_us   = 1000ULL;

    /* 1) now == stamp: future ts 处理 (defensive) → fresh=true */
    fusion_lane_hint_cache_check_freshness(&lm, 1000ULL, 1000000ULL);
    ASSERT_EQ(lm.fresh, true, "now==stamp must be fresh");

    /* 2) now < stamp（理论上 wrap） → fresh=true (defensive) */
    fusion_lane_hint_cache_check_freshness(&lm, 500ULL, 1000000ULL);
    ASSERT_EQ(lm.fresh, true, "now<stamp must be fresh (defensive wrap)");

    /* 3) now > stamp + max_age → fresh=false */
    fusion_lane_hint_cache_check_freshness(&lm, 2000000ULL, 1000000ULL);
    ASSERT_EQ(lm.fresh, false, "now-stamp > max_age must be stale");

    /* 4) now > stamp but within max_age → fresh=true (差 499999us < 1s) */
    fusion_lane_hint_cache_check_freshness(&lm, 500999ULL, 1000000ULL);
    ASSERT_EQ(lm.fresh, true, "now-stamp <= max_age must be fresh");

    /* 5) valid=false → fresh=false（无论时间） */
    lm.valid = false;
    fusion_lane_hint_cache_check_freshness(&lm, 1000ULL, 1000000ULL);
    ASSERT_EQ(lm.fresh, false, "cache.valid=false overrides freshness");
    PASS();
}

/* ── Test 8 (额外): fusion_apply_hint 批量（多 obs） ── */
static void test_lane_hint_apply_hint_batch(void) {
    TEST("apply_hint: ObstacleList 批量设 obs_lane_match_hint（不改 count）");
    LaneMatchCache lm;
    fusion_lane_hint_cache_init(&lm);
    lm.valid      = true;
    lm.fresh      = true;
    lm.lane_width = 3.5;
    lm.llt_offset = 0.0;
    lm.stamp_us   = 1000ULL;

    ObstacleList list;
    memset(&list, 0, sizeof(list));
    list.count = 3;
    /* 显式逐字段赋值，避免 -Wmissing-field-initializers warning
     * （Obstacle 现在有 11 字段 + obs_lane_match_hint，designated initializer
     * 漏字段 GCC 会抱怨） */
    /* obs[0]: 同车道 → hint=true */
    list.obstacles[0].id         = 1;
    list.obstacles[0].x          = 10.0f;
    list.obstacles[0].y          = 0.5f;
    list.obstacles[0].vx         = 0.0f;
    list.obstacles[0].vy         = 0.0f;
    list.obstacles[0].width      = 2.0f;
    list.obstacles[0].length     = 5.0f;
    list.obstacles[0].lane_id    = 0;
    list.obstacles[0].type       = OBJ_TYPE_VEHICLE;
    list.obstacles[0].confidence = 0.9f;
    /* obs[1]: 邻车道 → hint=true */
    list.obstacles[1].id         = 2;
    list.obstacles[1].x          = 20.0f;
    list.obstacles[1].y          = 4.0f;
    list.obstacles[1].vx         = 0.0f;
    list.obstacles[1].vy         = 0.0f;
    list.obstacles[1].width      = 2.0f;
    list.obstacles[1].length     = 5.0f;
    list.obstacles[1].lane_id    = 1;
    list.obstacles[1].type       = OBJ_TYPE_VEHICLE;
    list.obstacles[1].confidence = 0.8f;
    /* obs[2]: 远车道 → hint=false */
    list.obstacles[2].id         = 3;
    list.obstacles[2].x          = 30.0f;
    list.obstacles[2].y          = 15.0f;
    list.obstacles[2].vx         = 0.0f;
    list.obstacles[2].vy         = 0.0f;
    list.obstacles[2].width      = 2.0f;
    list.obstacles[2].length     = 5.0f;
    list.obstacles[2].lane_id    = 5;
    list.obstacles[2].type       = OBJ_TYPE_VEHICLE;
    list.obstacles[2].confidence = 0.5f;

    /* 应用前：所有 hint=false（init by memset） */
    ASSERT_EQ(list.obstacles[0].obs_lane_match_hint, 0, "pre: obs[0] hint=false");
    ASSERT_EQ(list.obstacles[1].obs_lane_match_hint, 0, "pre: obs[1] hint=false");
    ASSERT_EQ(list.obstacles[2].obs_lane_match_hint, 0, "pre: obs[2] hint=false");
    /* 关键不变量：count 不变 */
    ASSERT_EQ(list.count, 3, "count must not change (only hint set, no filter)");

    /* 调用 apply_hint */
    fusion_apply_hint(&list, &lm);

    /* 应用后 */
    ASSERT_EQ(list.obstacles[0].obs_lane_match_hint, 1, "obs[0] same-lane must hint=true");
    ASSERT_EQ(list.obstacles[1].obs_lane_match_hint, 1, "obs[1] adj-lane must hint=true");
    ASSERT_EQ(list.obstacles[2].obs_lane_match_hint, 0, "obs[2] far-lane must hint=false");
    /* count 仍不变 */
    ASSERT_EQ(list.count, 3, "post: count must remain 3 (spec §4.2 invariant)");

    PASS();
}


/* ═══════════════════════════════════════════════════════════
 * D2-06: planning TTC follow lead 候选选择 (planning_ttc_candidate.h)
 * ═══════════════════════════════════════════════════════════
 *
 * 覆盖需求（spec REQ_L3_DIR2_HDMAP.md §4.2 FR-RT-05 + D2-06）：
 *   1. require_hint=true → 只挑 obs.lane_match_hint=true 的 obs（融合验证过同/邻车道）
 *   2. require_hint=false → 所有 obs 都考虑（向后兼容 / fallback）
 *   3. 沿车头距离最近者优先（closest in s）
 *   4. 横向 / 速度 / 距离门限由参数控制；超出 → 不入选
 *
 * 共 4 例（每例 1 个断言），对应 D2-06 handoff §9.1 "planning 真消费 hint" 的
 * 验收用例。
 */

/* ── Test 1: hint=true 必填，hint=false 不入选 ── */
static void test_ttc_select_hint_strict(void) {
    TEST("ttc_select_follow_lead: require_hint=true 跳过最近的未验证 obs");
    TtcObsView obs[3];
    /* obs[0]: 远前车 25m，hint=true */
    obs[0].x = 25.0; obs[0].y = 1.0; obs[0].vx = 0.0; obs[0].vy = 0.0; obs[0].lane_match_hint = true;  obs[0].lat_m = 1.0;
    /* obs[1]: 中前车 20m，hint=true → 应选（hint=true 中最近）*/
    obs[1].x = 20.0; obs[1].y = 1.0; obs[1].vx = 0.0; obs[1].vy = 0.0; obs[1].lane_match_hint = true;  obs[1].lat_m = 1.0;
    /* obs[2]: 最近前车 10m，hint=false → require_hint=true 必须过滤掉 */
    obs[2].x = 10.0; obs[2].y = 1.0; obs[2].vx = 0.0; obs[2].vy = 0.0; obs[2].lane_match_hint = false; obs[2].lat_m = 1.0;

    int idx = ttc_select_follow_lead(
        obs, 3,
        /*ego*/ 0.0, 0.0, 0.0,
        /*lane_w*/ 3.5,
        /*along_min*/ 0.0, /*along_max*/ 80.0,
        /*rel_v_min*/ -2.0,
        /*lat_max*/   3.5 * 0.75,
        /*require_hint*/ true);

    /* obs[2] 10m 最近但 hint=false 被 require_hint 过滤；obs[1] 20m 是 hint=true 中最近 */
    ASSERT(idx == 1,
           "require_hint=true must skip hint=false obs[2] (10m closest but unverified) and pick obs[1] (20m, hint=true)");
    PASS();
}

/* ── Test 2: hint=false fallback，hint=true 不挡路 ── */
static void test_ttc_select_no_hint_fallback(void) {
    TEST("ttc_select_follow_lead: require_hint=false 时所有 obs 都参与，按距离选最近");
    TtcObsView obs[2];
    /* obs[0]: 前车 30m，hint=true（远，但已验证）*/
    obs[0].x = 30.0; obs[0].y = 0.5; obs[0].vx = 0.0; obs[0].vy = 0.0; obs[0].lane_match_hint = true;  obs[0].lat_m = 0.5;
    /* obs[1]: 前车 12m，hint=false（近，未验证）*/
    obs[1].x = 12.0; obs[1].y = 0.5; obs[1].vx = 0.0; obs[1].vy = 0.0; obs[1].lane_match_hint = false; obs[1].lat_m = 0.5;

    int idx = ttc_select_follow_lead(
        obs, 2,
        0.0, 0.0, 0.0,
        3.5, 0.0, 80.0, -2.0,
        /*lat_max*/ 3.5 * 0.5,
        /*require_hint*/ false);

    /* require_hint=false，obs[1] 12m 最近，应选 */
    ASSERT(idx == 1,
           "require_hint=false must pick obs[1] (12m closest) regardless of hint");
    PASS();
}

/* ── Test 3: 横向门限（lat_max）严格生效 ── */
static void test_ttc_select_lat_gate(void) {
    TEST("ttc_select_follow_lead: lat_max 严格生效，超门限 obs 不入选");
    TtcObsView obs[2];
    /* obs[0]: 前车 10m，但横向 2.0m（lane_w=3.5，lat_max=3.5*0.5=1.75 → 超门限）*/
    obs[0].x = 10.0; obs[0].y = 2.0; obs[0].vx = 0.0; obs[0].vy = 0.0; obs[0].lane_match_hint = true; obs[0].lat_m = 2.0;
    /* obs[1]: 前车 25m，横向 0.5m（在门限内）*/
    obs[1].x = 25.0; obs[1].y = 0.5; obs[1].vx = 0.0; obs[1].vy = 0.0; obs[1].lane_match_hint = true; obs[1].lat_m = 0.5;

    int idx = ttc_select_follow_lead(
        obs, 2,
        0.0, 0.0, 0.0,
        3.5, 0.0, 80.0, -2.0,
        /*lat_max*/ 3.5 * 0.5,   /* = 1.75m */
        /*require_hint*/ true);

    /* obs[0] |lat|=2.0 > 1.75 落选；obs[1] 25m 入选 */
    ASSERT(idx == 1,
           "obs[0] lat=2.0 > lat_max=1.75 must be rejected; obs[1] lat=0.5 selected");
    PASS();
}

/* ── Test 4: 沿车头相对速度 rel_v_min 过滤对向车 ── */
static void test_ttc_select_relv_gate(void) {
    TEST("ttc_select_follow_lead: rel_v_min=-2 过滤沿车头相对速度 < -2 的对向来车");
    TtcObsView obs[2];
    /* obs[0]: 前车 15m，沿车头方向相对速度 -10 m/s（对向高速驶来）*/
    obs[0].x = 15.0; obs[0].y = 0.5; obs[0].vx = -10.0; obs[0].vy = 0.0; obs[0].lane_match_hint = true; obs[0].lat_m = 0.5;
    /* obs[1]: 前车 25m，沿车头方向相对速度 0 m/s（同向静止）*/
    obs[1].x = 25.0; obs[1].y = 0.5; obs[1].vx = 0.0;   obs[1].vy = 0.0; obs[1].lane_match_hint = true; obs[1].lat_m = 0.5;

    int idx = ttc_select_follow_lead(
        obs, 2,
        0.0, 0.0, 0.0,
        3.5, 0.0, 80.0,
        /*rel_v_min*/ -2.0,
        /*lat_max*/ 3.5 * 0.75,
        /*require_hint*/ true);

    /* obs[0] rel_v=-10 < -2.0 落选（对向来车）；obs[1] 25m 入选 */
    ASSERT(idx == 1,
           "obs[0] rel_v=-10 (oncoming) must be rejected by rel_v_min=-2; obs[1] selected");
    PASS();
}

/* ── Test 5 (D2-07 回归): 变道途中邻道车（感知质心偏 1m）必须被拒 ──
 *
 * 实测帧（scenarios/r157_cut_out.json + config/pipeline_sensor.json，
 * 探针取自 planning_node）：
 *   ego=(41.68, -4.58, h=-0.109)，正从源车道 y=-1.75 切向目标车道 y=-5.25
 *   邻道静止障碍真值 y=-1.75（源车道，ego 正在**离开**它）
 *   DBSCAN 只聚到可见近面 → 感知质心 y=-2.75（偏向 ego 侧 1.0m）
 * 旧判据（以 ego 为零点）：
 *   真值 lat = |−1.75 − (−4.58)|·cos(h) ≈ 2.80 → > 2.625 拒绝
 *   感知 lat = |−2.75 − (−4.58)|·cos(h) ≈ 1.82 → < 2.625 **收下** → 刹停死锁
 * 新判据（对目标车道中心线 y=-5.25 求距）：
 *   真值 |−1.75+5.25| = 3.50 > 2.35 拒绝 ✓
 *   感知 |−2.75+5.25| = 2.50 > 2.35 拒绝 ✓
 * 本用例断言：即便感知质心偏了 1.0m，邻道车也不会被收成跟车目标。 */
static void test_ttc_select_lane_relative_rejects_adjacent(void) {
    TEST("ttc_select_follow_lead(D2-07): 变道途中邻道车感知质心偏 1m 仍被拒（不刹停死锁）");
    TtcObsView obs[2];
    /* obs[0]: 邻道静止障碍，感知质心 y=-2.75，到目标车道中心线横向 2.50m */
    obs[0].x = 44.98; obs[0].y = -2.75; obs[0].vx = 0.0; obs[0].vy = 0.0;
    obs[0].lane_match_hint = true; obs[0].lat_m = 2.50;
    /* obs[1]: 目标车道前车 3m，横向 0.32m（正前方，应被收）*/
    obs[1].x = 44.60; obs[1].y = -5.25; obs[1].vx = 0.0; obs[1].vy = 0.0;
    obs[1].lane_match_hint = true; obs[1].lat_m = 0.32;

    /* lane_w=3.5 → 门限 = 0.5*3.5+0.2 = 1.95（与 behavior 的 lead_lat_tol 同值）*/
    int idx = ttc_select_follow_lead(
        obs, 2,
        41.68, -4.58, -0.109,
        3.5, 0.0, 80.0, -2.0,
        /*lat_max*/ 3.5 * 0.5 + 0.2,
        /*require_hint*/ true);

    /* 关键：obs[0] 横向 2.50 > 1.95 被拒，不能因为它"最近"就被收；
     * obs[1] 才是真前车（横向 0.32 在门内）。旧实现会返回 0 → 刹停死锁。 */
    ASSERT(idx == 1,
           "adjacent-lane obs (lat_m=2.50 > 1.95) must be rejected; target-lane lead (lat_m=0.32) selected");
    /* 即使邻道车因 DBSCAN 质心偏 1.35m 到 lat_m=2.15，仍必须被拒（不跟邻道车）*/
    obs[0].lat_m = 2.15;
    int idx_strict = ttc_select_follow_lead(
        obs, 1,
        41.68, -4.58, -0.109,
        3.5, 0.0, 80.0, -2.0,
        /*lat_max*/ 3.5 * 0.5 + 0.2,
        /*require_hint*/ true);
    ASSERT(idx_strict == -1,
           "adjacent-lane obs with DBSCAN inward shift (lat_m=2.15 > 1.95) must be rejected");
    PASS();
}

/* ── Test 6 (D2-07 回归): 远处目标车道真前车必须被收 ──
 *
 * 变道途中 ego heading≠0，若参考系误用"ego 站位处的车道点 + 车体系标量"，
 * 远处同车道目标会因 along·sin(h) 伪影被误拒（h=0.109、along=40m 时约 4.3m）。
 * 用逐障碍的车道线横向距离（lat_m 由 Frenet 给出）后，该项相消：远处真前车
 * 横向仍≈0，必须被收 —— 漏掉真前车比误收邻道车更危险（追尾）。 */
static void test_ttc_select_lane_relative_keeps_far_lead(void) {
    TEST("ttc_select_follow_lead(D2-07): 远处(40m)目标车道真前车不被 heading 伪影误拒");
    TtcObsView obs[1];
    /* 目标车道前车 40m，同车道 → 到车道中心线横向≈0 */
    obs[0].x = 81.0; obs[0].y = -5.25; obs[0].vx = 0.0; obs[0].vy = 0.0;
    obs[0].lane_match_hint = true; obs[0].lat_m = 0.05;

    int idx = ttc_select_follow_lead(
        obs, 1,
        41.68, -4.58, -0.109,
        3.5, 0.0, 80.0, -2.0,
        /*lat_max*/ 3.5 * 0.5 + 0.2,
        /*require_hint*/ true);

    ASSERT(idx == 0,
           "far (40m) same-lane lead must be selected despite non-zero ego heading");
    PASS();
}


/* ═══════════════════════════════════════════════════════════
 * D3-2: traffic_density auto-spawn 纯算法 (traffic_density_spawn.h)
 * ═══════════════════════════════════════════════════════════
 *
 * 覆盖需求（spec REQ_L3_DIR2_HDMAP.md D3-2）：
 *   - cars_per_km → spacing_m 反算（1000/density）
 *   - 段长 + spacing → spawn 数（floor，避免同段重叠）
 *   - jitter 抖动边界（cap 到段内 [0, L]）
 *   - lane_spread 模式下返回**车道槽位** 0/1 交替（压力测试模式恒 0，恒 >= 0）
 *     —— 真实 lane_id 由 flowsim_node 查 drivable_lane_ids 映射，本层不碰
 *
 * 共 4 例，对应 D3-2 handoff §3 的算法验收。
 */

/* ── deterministic test RNG（不依赖系统 rand）── */
static double _test_uniform_returns_zero(double lo, double hi) {
    /* 返回区间中点 = (lo+hi)/2 = 0（当 lo=-jitter, hi=+jitter 时） */
    (void)lo; (void)hi;
    return 0.0;
}

/* ── Test 1: cars_per_km → spacing_m 反算 ── */
static void test_traffic_density_spacing_from_density(void) {
    TEST("traffic_density_spacing_from_density: 1000 veh/km → 1m; 0 → 1e9");
    double sp1000 = traffic_density_spacing_from_density(1000);
    ASSERT(sp1000 == 1.0, "1000 cars_per_km must yield 1.0m spacing");
    double sp0 = traffic_density_spacing_from_density(0);
    ASSERT(sp0 > 1e8, "0 cars_per_km must yield > 1e8 spacing (effectively disabled)");
    double sp50 = traffic_density_spacing_from_density(50);
    ASSERT(sp50 == 20.0, "50 cars_per_km must yield 20.0m spacing (typical mid-density)");
    PASS();
}

/* ── Test 2: 段长 + spacing → spawn 数（floor） ── */
static void test_traffic_density_seg_spawn_count(void) {
    TEST("traffic_density_seg_spawn_count: floor(L/spacing)，段短<spacing→0");
    int n100_20 = traffic_density_seg_spawn_count(100.0, 20.0);
    ASSERT(n100_20 == 5, "100m segment with 20m spacing must yield 5 spawns");
    int n95_20 = traffic_density_seg_spawn_count(95.0, 20.0);
    ASSERT(n95_20 == 4, "95m segment with 20m spacing must yield 4 spawns (floor, no overlap)");
    int n5_20 = traffic_density_seg_spawn_count(5.0, 20.0);
    ASSERT(n5_20 == 0, "5m segment with 20m spacing must yield 0 (avoid overlap)");
    int n100_0 = traffic_density_seg_spawn_count(100.0, 0.0);
    ASSERT(n100_0 == 0, "spacing<=0 must yield 0 spawns (disabled)");
    PASS();
}

/* ── Test 3: s_local 计算 + jitter cap ── */
static void test_traffic_density_compute_s_local(void) {
    TEST("traffic_density_compute_s_local: i*spacing + jitter，cap 到 [0, L]");
    /* jitter=0，rand_uniform=NULL：直接 i*spacing */
    double s00 = traffic_density_compute_s_local(100.0, 20.0, 0.0, 0, NULL);
    ASSERT(s00 == 0.0, "i=0, jitter=0 → s=0");
    double s12 = traffic_density_compute_s_local(100.0, 20.0, 0.0, 1, NULL);
    ASSERT(s12 == 20.0, "i=1, jitter=0 → s=20");
    /* jitter>0，rand_uniform 返回 lo（=0）→ s = i*spacing + 0 */
    double s23 = traffic_density_compute_s_local(100.0, 20.0, 5.0, 2, _test_uniform_returns_zero);
    ASSERT(s23 == 40.0, "i=2, jitter=5 (RNG returns 0) → s=40");
    /* i 极大时 cap 到 L=100 */
    double s_clip = traffic_density_compute_s_local(100.0, 20.0, 0.0, 10, NULL);
    ASSERT(s_clip == 100.0, "i=10, jitter=0 → s=200 unclamped; cap to L=100");
    PASS();
}

/* ── Test 4: lane_spread → 车道槽位 ── */
static void test_traffic_density_lane_slot(void) {
    TEST("traffic_density_lane_slot: spread=true 0/1 交替；spread=false 恒 0；恒 >= 0");
    ASSERT(traffic_density_lane_slot(true, 0) == 0,  "spread=true, i=0 → slot 0");
    ASSERT(traffic_density_lane_slot(true, 1) == 1,  "spread=true, i=1 → slot 1");
    ASSERT(traffic_density_lane_slot(true, 2) == 0,  "spread=true, i=2 → slot 0");
    ASSERT(traffic_density_lane_slot(true, 3) == 1,  "spread=true, i=3 → slot 1");
    ASSERT(traffic_density_lane_slot(false, 0) == 0, "spread=false, i=0 → slot 0");
    ASSERT(traffic_density_lane_slot(false, 1) == 0, "spread=false, i=1 → slot 0");
    ASSERT(traffic_density_lane_slot(false, 2) == 0, "spread=false, i=2 → slot 0");
    /* 槽位语义：调用方用它索引 dir_lanes（恒非负）。若本函数再返回 lane_id，
     * 就可能把 spawn 放回 lane 0（参考线，pd.h=π）→ 车头朝后逆行。 */
    for (int i = 0; i < 8; i++) {
        ASSERT(traffic_density_lane_slot(true, i) >= 0, "slot must never be negative");
        ASSERT(traffic_density_lane_slot(false, i) >= 0, "slot must never be negative");
    }
    PASS();
}


/* ── D3-3: 时段 / 区域密度窗 ── */
static void test_traffic_density_window_scale(void) {
    TEST("traffic_density_window_scale: 半开区间命中，窗外=1.0，非法窗跳过");
    const TrafficDensityWindow w[3] = {
        {  0.0, 30.0, 0.5},
        { 30.0, 60.0, 1.5},
        { 60.0, 90.0, 0.0},
    };
    ASSERT(traffic_density_window_scale(-1.0, w, 3) == 1.0,
           "before first window → baseline density");
    ASSERT(traffic_density_window_scale(0.0, w, 3) == 0.5,
           "window start is inclusive");
    ASSERT(traffic_density_window_scale(29.999, w, 3) == 0.5,
           "inside first window keeps its multiplier");
    ASSERT(traffic_density_window_scale(30.0, w, 3) == 1.5,
           "window end is exclusive → next window applies");
    ASSERT(traffic_density_window_scale(59.999, w, 3) == 1.5,
           "inside second window keeps its multiplier");
    ASSERT(traffic_density_window_scale(60.0, w, 3) == 0.0,
           "explicit 0 multiplier disables spawn in that window");
    ASSERT(traffic_density_window_scale(90.0, w, 3) == 1.0,
           "after last window → baseline density");

    const TrafficDensityWindow bad[2] = {
        {80.0, 70.0, 2.0},   /* end < start */
        {10.0, 20.0, -1.0},  /* negative multiplier */
    };
    ASSERT(traffic_density_window_scale(80.0, bad, 2) == 1.0,
           "invalid (end<start) window must be ignored");
    ASSERT(traffic_density_window_scale(15.0, bad, 2) == 1.0,
           "negative multiplier window is invalid → baseline (parser skips it too)");
    ASSERT(traffic_density_window_scale(10.0, NULL, 0) == 1.0,
           "no windows → baseline");

    /* 时段 × 区域组合：启动期与运行期共用同一 helper。 */
    const TrafficDensityWindow tw[1] = {{0.0, 10.0, 0.5}};
    const TrafficDensityWindow zs[1] = {{0.0, 100.0, 2.0}};
    ASSERT(traffic_density_combined_scale(tw, 1, 5.0, zs, 1, 50.0) == 1.0,
           "both windows hit → 0.5 * 2.0 = 1.0");
    ASSERT(traffic_density_combined_scale(tw, 1, 20.0, zs, 1, 50.0) == 2.0,
           "time window missed → baseline * zone = 2.0");
    ASSERT(traffic_density_combined_scale(tw, 1, 5.0, zs, 1, 200.0) == 0.5,
           "zone window missed → time * baseline = 0.5");
    PASS();
}

/* 生产路径 = effective_spacing → seg_spawn_count；这里用同一组合验算。 */
static int density_count_scaled(double L, double spacing_m, double scale) {
    const double eff = traffic_density_effective_spacing(spacing_m, scale);
    if (eff <= 0.0) return 0;
    return traffic_density_seg_spawn_count(L, eff);
}

static void test_traffic_density_scaled_spawn_count(void) {
    TEST("density scale: 倍率经 effective_spacing 精确缩放 spawn 数与落点");
    /* 1000m 段、10 veh/km → spacing 100m → 基线 10 辆 */
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, 1.0), 10,
              "scale 1.0 must match the unscaled count");
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, 2.0), 20,
              "scale 2.0 must double the spawn count");
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, 0.5), 5,
              "scale 0.5 must halve the spawn count");
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, 0.0), 0,
              "scale 0 must disable spawning");
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, -1.0), 0,
              "negative scale must not spawn");
    ASSERT_EQ(density_count_scaled(1000.0, 100.0, NAN), 0,
              "NaN scale must not spawn");

    /* 计数与落点必须共用同一等效间距：scale=2 时第 19 辆应落在 950m，
     * 而不是 19×100m=1900m 被 clamp 到段尾（2026-11-07 实测缺陷）。 */
    ASSERT(traffic_density_effective_spacing(100.0, 2.0) == 50.0,
           "scale 2 must halve effective spacing");
    ASSERT(traffic_density_effective_spacing(100.0, 0.5) == 200.0,
           "scale 0.5 must double effective spacing");
    ASSERT(traffic_density_effective_spacing(100.0, 0.0) == 0.0,
           "zero scale must yield 0 spacing (no placement)");
    const double eff = traffic_density_effective_spacing(100.0, 2.0);
    const int n_scaled = density_count_scaled(1000.0, 100.0, 2.0);
    ASSERT(n_scaled == 20, "scaled count must be 20");
    ASSERT((double)(n_scaled - 1) * eff <= 1000.0,
           "last placement index must stay inside the segment (no end clamp)");
    PASS();
}

/* ── 方向五：自持 RNG 的确定性/隔离性 ── */
static void test_sim_rng_reproducible_and_isolated(void) {
    TEST("sim_rng: 同 seed 同序列，不同 seed 不同，零 seed 不锁死");
    SimRng a, b, c;
    sim_rng_seed(&a, 42);
    sim_rng_seed(&b, 42);
    sim_rng_seed(&c, 43);
    uint32_t seq_a[16], seq_b[16], seq_c[16];
    for (int i = 0; i < 16; i++) {
        seq_a[i] = sim_rng_next_u32(&a);
        seq_b[i] = sim_rng_next_u32(&b);
        seq_c[i] = sim_rng_next_u32(&c);
    }
    ASSERT(memcmp(seq_a, seq_b, sizeof(seq_a)) == 0,
           "same seed must produce the same sequence (deterministic)");
    ASSERT(memcmp(seq_a, seq_c, sizeof(seq_a)) != 0,
           "different seed must produce a different sequence");
    ASSERT(seq_a[0] != 0 && seq_a[1] != 0, "sequence must not collapse to zeros");

    SimRng z;
    sim_rng_seed(&z, 0);
    ASSERT(z.state != 0, "zero seed must be replaced by a non-zero constant");
    ASSERT(sim_rng_next_u32(&z) != 0, "zero-seeded RNG must still produce output");
    PASS();
}

static void test_sim_rng_ranges(void) {
    TEST("sim_rng: uniform01 ∈ [0,1)，below 命中 [0,n)");
    SimRng r;
    sim_rng_seed(&r, 7);
    int below_ok = 1;
    for (int i = 0; i < 10000; i++) {
        double u = sim_rng_uniform01(&r);
        if (!(u >= 0.0 && u < 1.0)) { below_ok = 0; break; }
        int k = sim_rng_below(&r, 10);
        if (k < 0 || k >= 10) { below_ok = 0; break; }
    }
    ASSERT(below_ok, "uniform01 must stay in [0,1), below(n) in [0,n)");
    ASSERT_EQ(sim_rng_below(&r, 0), 0, "below(0) must not advance/crash");
    ASSERT_EQ(sim_rng_below(&r, -5), 0, "negative bound must return 0");
    PASS();
}

/* ── 方向四：模型 → planning 软建议的硬边界 ── */
static void test_planning_model_assist_blend(void) {
    TEST("model_assist: 低置信/关闭/越界/NaN 均回退规则速度");
    /* gain=0（默认关闭）→ 规则值 */
    ASSERT_NEAR(planning_model_assist_blend(10.0, 15.0, 0.9, 0.5, 0.0), 10.0, 1e-6,
                "gain 0 must be a no-op");
    /* 低置信 → 规则值 */
    ASSERT_NEAR(planning_model_assist_blend(10.0, 15.0, 0.2, 0.5, 1.0), 10.0, 1e-6,
                "low confidence must fall back to rule");
    /* 模型越界 → 夹到 1.2× */
    ASSERT_NEAR(planning_model_assist_blend(10.0, 100.0, 0.9, 0.5, 1.0), 12.0, 1e-6,
                "model suggestion must clamp to 1.2x rule");
    ASSERT_NEAR(planning_model_assist_blend(10.0, -5.0, 0.9, 0.5, 1.0), 6.0, 1e-6,
                "model suggestion must clamp to 0.6x rule");
    /* 半增益混合 */
    ASSERT_NEAR(planning_model_assist_blend(10.0, 14.0, 0.9, 0.5, 0.5), 11.0, 1e-6,
                "gain 0.5 must blend halfway");
    /* NaN/Inf → 规则值 */
    ASSERT_NEAR(planning_model_assist_blend(10.0, NAN, 0.9, 0.5, 1.0), 10.0, 1e-6,
                "NaN model speed must be ignored");
    ASSERT_NEAR(planning_model_assist_blend(10.0, 12.0, NAN, 0.5, 1.0), 10.0, 1e-6,
                "NaN confidence must be ignored");
    /* gain > 1 必须夹到 1：否则 0.6x 的下夹会因外推变成负速度 */
    ASSERT_NEAR(planning_model_assist_blend(10.0, 6.0, 0.9, 0.5, 3.0), 6.0, 1e-6,
                "gain>1 must clamp to 1 (no extrapolation past 0.6x)");
    ASSERT_NEAR(planning_model_assist_blend(10.0, 15.0, 0.9, 0.5, 3.0), 12.0, 1e-6,
                "gain>1 must clamp to 1 (no extrapolation past 1.2x)");
    PASS();
}

/* ══════════════════════════════════════════════════════════════
 * L3-P2 冗余：毫米波雷达观测模型（radar_model.h）
 *
 * 与 lidar_scan 同一策略：节点与单测链接同一份实现，无副本漂移。
 * ══════════════════════════════════════════════════════════════ */

static RadarConfig radar_cfg_default(void) {
    RadarConfig c;
    c.range_max_m = 200.0;
    c.hfov_deg = 90.0;
    c.range_noise_std_m = 0.0;        /* 默认去噪：先验纯几何 */
    c.azimuth_noise_std_deg = 0.0;
    return c;
}

static RadarEgo radar_ego_at_origin(void) {
    RadarEgo e;
    e.x = 0.0; e.y = 0.0; e.heading = 0.0; e.speed = 0.0;
    return e;
}

/* 正前方目标：距离/方位必须正确 */
static void test_radar_target_ahead(void) {
    TEST("radar: 正前方 50m 目标 → range=50 az=0");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    RadarObsTarget t = { .x = 50.0, .y = 0.0, .length = 4.0, .width = 2.0 };
    RadarFrame f;
    uint64_t rng = 1;
    const uint32_t n = radar_build_frame(&cfg, &ego, &t, 1, 0.0, &rng, &f);
    ASSERT(n == 1, "ahead target within range must be detected");
    ASSERT_EQ(f.count, 1, "frame count must match returned count");
    ASSERT_NEAR((double)f.targets[0].range_m, 50.0, 0.01,
                "range must equal 50m with zero noise");
    ASSERT_NEAR((double)f.targets[0].azimuth_deg, 0.0, 0.01,
                "ahead target azimuth must be 0 deg");
    PASS();
}

/* 量程外必须不报（雷达量程是硬边界） */
static void test_radar_range_gate(void) {
    TEST("radar: 量程外目标不报（range_max 硬边界）");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    RadarObsTarget t = { .x = 250.0, .y = 0.0, .length = 4.0, .width = 2.0 };
    RadarFrame f;
    uint64_t rng = 1;
    const uint32_t n = radar_build_frame(&cfg, &ego, &t, 1, 0.0, &rng, &f);
    ASSERT_EQ(n, 0, "target beyond range_max must NOT be reported");
    PASS();
}

/* FOV 外必须不报 */
static void test_radar_fov_gate(void) {
    TEST("radar: FOV 边界（60° 不报 / 30° 报，半角 45°）");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    RadarFrame f;
    uint64_t rng = 1;
    RadarObsTarget out = { .x = 10.0, .y = 10.0 * tan(60.0 * M_PI / 180.0),
                           .length = 4.0, .width = 2.0 };
    ASSERT_EQ(radar_build_frame(&cfg, &ego, &out, 1, 0.0, &rng, &f), 0,
              "target outside half-FOV must NOT be reported");
    RadarObsTarget in = { .x = 10.0, .y = 10.0 * tan(30.0 * M_PI / 180.0),
                          .length = 4.0, .width = 2.0 };
    ASSERT_EQ(radar_build_frame(&cfg, &ego, &in, 1, 0.0, &rng, &f), 1,
              "target inside half-FOV must be reported");
    PASS();
}

/* 方位角以**车头**为基准：ego 转 90 度后，正前方目标方位仍为 0 */
static void test_radar_azimuth_relative_to_heading(void) {
    TEST("radar: 方位角以车头为基准（非世界轴）");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    ego.heading = M_PI / 2.0;            /* 车头朝 +y */
    RadarObsTarget t = { .x = 0.0, .y = 40.0, .length = 4.0, .width = 2.0 };
    RadarFrame f;
    uint64_t rng = 1;
    ASSERT_EQ(radar_build_frame(&cfg, &ego, &t, 1, 0.0, &rng, &f), 1,
              "target ahead of a +y-heading ego must be detected");
    ASSERT_NEAR((double)f.targets[0].azimuth_deg, 0.0, 0.01,
                "azimuth must be relative to heading, not world axis");
    PASS();
}

/* 径向速度符号：本车朝静止目标前进 → 目标在逼近 → range_rate 为负 */
static void test_radar_range_rate_sign(void) {
    TEST("radar: 逼近目标 range_rate 为负（≈ -ego speed）");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    ego.speed = 10.0;                    /* 朝 +x 前进 */
    RadarObsTarget t = { .x = 50.0, .y = 0.0, .length = 4.0, .width = 2.0 };
    RadarFrame f;
    uint64_t rng = 1;
    (void)radar_build_frame(&cfg, &ego, &t, 1, 0.0, &rng, &f);
    ASSERT(f.targets[0].range_rate_mps < -9.0,
           "approaching target must have negative range_rate (~-ego speed)");
    PASS();
}

/* ── 雷达后处理：RadarFrame → ObstacleList（方向一：让雷达目标进感知链）── */

static RadarFrame radar_frame_one(float range_m, float az_deg, float rate_mps,
                                  float rcs, uint32_t frame_id) {
    RadarFrame f;
    memset(&f, 0, sizeof(f));
    f.frame_id = frame_id;
    f.timestamp_us = 123456u;
    f.count = 1;
    f.targets[0].range_m = range_m;
    f.targets[0].azimuth_deg = az_deg;
    f.targets[0].range_rate_mps = rate_mps;
    f.targets[0].rcs_dbsm = rcs;
    return f;
}

/* 正前方：车体系 x = range，y = 0；相对速度沿视线=径向速度 */
static void test_radar_post_ahead_maps_to_body_frame(void) {
    TEST("radar_post: 正前方目标 → body (x=r, y=0)，vx=range_rate");
    RadarFrame f = radar_frame_one(50.0f, 0.0f, -10.0f, 6.0f, 7u);
    ObstacleList out;
    const uint32_t n = radar_frame_to_obstacles(&f, 200.0, &out);
    ASSERT_EQ(n, 1, "one valid radar target must yield one obstacle");
    ASSERT_EQ(out.count, 1, "list count must match returned count");
    ASSERT_EQ(out.frame_id, 7u, "frame id must be carried through");
    ASSERT_EQ(out.timestamp_us, 123456u, "timestamp must be carried through");
    ASSERT_NEAR((double)out.obstacles[0].x, 50.0, 0.01, "x must be range ahead");
    ASSERT_NEAR((double)out.obstacles[0].y, 0.0, 0.01, "y must be 0 for az=0");
    ASSERT_NEAR((double)out.obstacles[0].vx, -10.0, 0.01,
                "range_rate along LOS must become body vx");
    ASSERT_NEAR((double)out.obstacles[0].vy, 0.0, 0.01, "vy must be 0 for az=0");
    PASS();
}

/* 方位正 = 左（+y）：az=+30° 时 y > 0，且 x/y 满足极坐标 */
static void test_radar_post_azimuth_sign(void) {
    TEST("radar_post: azimuth 正 = 左（+y），x/y 满足极坐标");
    RadarFrame f = radar_frame_one(10.0f, 30.0f, 0.0f, 6.0f, 1u);
    ObstacleList out;
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 1,
              "target must be converted");
    const double expect_x = 10.0 * cos(30.0 * M_PI / 180.0);
    const double expect_y = 10.0 * sin(30.0 * M_PI / 180.0);
    ASSERT_NEAR((double)out.obstacles[0].x, expect_x, 0.01,
                "x must follow r*cos(az)");
    ASSERT_NEAR((double)out.obstacles[0].y, expect_y, 0.01,
                "positive azimuth (left) must map to +y");
    ASSERT(out.obstacles[0].y > 0.0f, "left target must have y > 0");
    PASS();
}

/* 置信度：随距离单调不增；弱 RCS 更低；恒在 [0,1] */
static void test_radar_post_confidence_monotonic(void) {
    TEST("radar_post: confidence 随距离单调不增 / 弱 RCS 更低");
    const float near_c = radar_obstacle_confidence(10.0f, 200.0f, 6.0f);
    const float mid_c  = radar_obstacle_confidence(100.0f, 200.0f, 6.0f);
    const float far_c  = radar_obstacle_confidence(190.0f, 200.0f, 6.0f);
    ASSERT(near_c > mid_c && mid_c > far_c,
           "confidence must decrease monotonically with range");
    ASSERT(radar_obstacle_confidence(10.0f, 200.0f, -5.0f) <
           radar_obstacle_confidence(10.0f, 200.0f, 6.0f),
           "weak RCS target must have lower confidence");
    ASSERT(near_c >= 0.0f && near_c <= 1.0f, "confidence must stay in [0,1]");
    ASSERT_EQ(radar_obstacle_confidence(10.0f, 0.0, 6.0f), 0.0f,
              "invalid range_max must yield 0 confidence");
    PASS();
}

/* 不伪造宽/长/类型/车道；ID 落在雷达命名空间 */
static void test_radar_post_does_not_fabricate_unknowns(void) {
    TEST("radar_post: 宽度/长度/类型/车道为未知，ID 带雷达命名空间");
    RadarFrame f = radar_frame_one(20.0f, -5.0f, -3.0f, 3.0f, 9u);
    ObstacleList out;
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 1, "must convert");
    const Obstacle* o = &out.obstacles[0];
    ASSERT_EQ(o->width, 0.0f, "width must stay unknown (0), not fabricated");
    ASSERT_EQ(o->length, 0.0f, "length must stay unknown (0), not fabricated");
    ASSERT_EQ(o->type, OBJ_TYPE_UNKNOWN, "radar has no type information");
    ASSERT_EQ(o->lane_id, -1, "lane id must stay unassigned");
    ASSERT_EQ(o->obs_lane_match_hint, 0, "radar must not emit lane hint");
    ASSERT((o->id & RADAR_OBSTACLE_ID_NAMESPACE) != 0u,
           "radar obstacle id must carry the radar namespace bit");
    PASS();
}

/* 容量守卫 / 空帧 / 非法输入：不得越界读 targets[64..]，不得写脏 out */
static void test_radar_post_capacity_and_invalid(void) {
    TEST("radar_post: count>64 截断，空帧/空指针安全");
    RadarFrame f;
    memset(&f, 0, sizeof(f));
    f.count = 200u;                       /* 恶意/损坏帧：超过 targets[64] */
    for (int i = 0; i < RADAR_MAX_TARGETS; i++) {
        f.targets[i].range_m = 10.0f;
    }
    f.targets[0].azimuth_deg = 0.0f;
    ObstacleList out;
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), RADAR_MAX_TARGETS,
              "converter must clamp to RADAR_MAX_TARGETS, never read past array");
    ASSERT_EQ(radar_frame_to_obstacles(NULL, 200.0, &out), 0,
              "null frame must yield 0");
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, NULL), 0,
              "null out must yield 0");
    f.count = 0;
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0, "empty frame → 0");
    ASSERT_EQ(out.count, 0, "empty frame must zero the output list");
    PASS();
}

/* 并入感知输出：同一目标不得因多一个模态而变成两个 */
static void test_radar_post_merge_dedupes_and_appends(void) {
    TEST("radar_post: 并入感知时按距离去重，不同目标追加");
    ObstacleList out;
    memset(&out, 0, sizeof(out));
    out.frame_id = 3u;
    out.count = 1;
    out.obstacles[0].x = 10.0f;
    out.obstacles[0].y = 0.0f;
    out.obstacles[0].confidence = 0.9f;

    ObstacleList radar;
    memset(&radar, 0, sizeof(radar));
    radar.count = 3;
    radar.obstacles[0].x = 11.0f; radar.obstacles[0].y = 0.0f;   /* duplicate */
    radar.obstacles[1].x = 20.0f; radar.obstacles[1].y = 0.0f;   /* new */
    radar.obstacles[2].x = 20.2f; radar.obstacles[2].y = 0.3f;   /* duplicate of [1] */

    ASSERT_EQ(radar_merge_into_obstacles(&radar, &out, 2.5f), 1,
              "only the genuinely new target may be appended");
    ASSERT_EQ(out.count, 2, "merged count must be 2 (1 existing + 1 new)");
    ASSERT_NEAR((double)out.obstacles[1].x, 20.0, 0.01, "new target appended in order");
    ASSERT_EQ(out.obstacles[0].confidence, 0.9f,
              "existing perception obstacle must be untouched");

    /* 容量守卫 + R13 截断显形（非重复目标被丢置位，
     * 全重复不算截断） */
    out.count = 128;
    out.degraded = 0;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &out, 0.0f), 0,
              "full ObstacleList (128) must not be overrun");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_TRUNCATED) != 0,
           "radar merge truncation visible");
    out.degraded = 0;
    radar.count = 1;  /* (11,0) 与已有 (10,0) 在去重半径内 */
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &out, 2.5f), 0,
              "all-duplicate radar adds nothing");
    ASSERT_EQ(out.degraded & PERCEPTION_DEGRADED_TRUNCATED, 0,
              "all-duplicate is not truncation");
    ASSERT_EQ(radar_merge_into_obstacles(NULL, &out, 2.5f), 0, "null radar → 0");
    /* R14 雷达截断位合并传播：源已截断全重复也置位，
     * 输入 count 超容量置位，恢复干净帧不置位。 */
    {
        ObstacleList main_list;
        memset(&main_list, 0, sizeof(main_list));
        main_list.count = 1;
        main_list.obstacles[0].x = 10.0f;
        ObstacleList trunc_radar;
        memset(&trunc_radar, 0, sizeof(trunc_radar));
        trunc_radar.count = 1;
        trunc_radar.obstacles[0].x = 10.0f;  /* 全重复 */
        trunc_radar.degraded = PERCEPTION_DEGRADED_TRUNCATED;
        ASSERT_EQ(radar_merge_into_obstacles(
                      &trunc_radar, &main_list, 2.5f), 0,
                  "truncated radar all duplicate adds nothing");
        ASSERT((main_list.degraded &
                PERCEPTION_DEGRADED_TRUNCATED) != 0,
               "source truncated bit propagates on merge");
        memset(&main_list, 0, sizeof(main_list));
        trunc_radar.degraded = 0;
        trunc_radar.count = 200;  /* 超 ObstacleList 容量 */
        for (int i = 0; i < 128; i++)
            trunc_radar.obstacles[i].x = 30.0f;
        ASSERT_EQ(radar_merge_into_obstacles(
                      &trunc_radar, &main_list, 0.0f), 1,
                  "over-capacity radar count clamped merge");
        ASSERT((main_list.degraded &
                PERCEPTION_DEGRADED_TRUNCATED) != 0,
               "over-capacity radar input truncation visible");
        memset(&main_list, 0, sizeof(main_list));
        trunc_radar.count = 1;
        ASSERT_EQ(radar_merge_into_obstacles(
                      &trunc_radar, &main_list, 0.0f), 1,
                  "clean radar merge recovers");
        ASSERT_EQ(main_list.degraded &
                      PERCEPTION_DEGRADED_TRUNCATED, 0,
                  "clean merge no truncated bit");
        /* count=65 雷达帧经转换并入空主帧（评审原形态） */
        RadarFrame rf;
        memset(&rf, 0, sizeof(rf));
        rf.count = 65;
        for (int i = 0; i < RADAR_MAX_TARGETS; i++)
            rf.targets[i].range_m = 10.0f + (float)i;
        ObstacleList radar_obs;
        radar_frame_to_obstacles(&rf, 120.0, &radar_obs);
        memset(&main_list, 0, sizeof(main_list));
        radar_merge_into_obstacles(&radar_obs, &main_list, 0.0f);
        ASSERT((main_list.degraded &
                PERCEPTION_DEGRADED_TRUNCATED) != 0,
               "65-target radar truncation survives merge");
    }
    PASS();
}

/* R15 雷达值域门：量测超域逐个丢弃显形、merge 候选
 * 超域拒绝计数、源帧丢弃账合并传播，干净帧恢复。 */
static void test_radar_domain_r15(void) {
    TEST("radar R15: 量测/候选值域门 + 丢弃账传播");
    ObstacleList out;
    RadarFrame f = radar_frame_one(1.0e30f, 1.0e30f, 1.0e30f,
                                  NAN, 1u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "huge radar target must not enter ObstacleList");
    ASSERT_EQ(out.count, 0, "huge radar frame yields no obstacle");
    ASSERT_EQ(out.dropped_nonfinite, 1,
              "dropped radar target counted");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "dropped radar target visible via PARTIAL_DROP");
    f = radar_frame_one(50.0f, 0.0f, 500.0f, 6.0f, 2u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "range_rate 500 must be rejected");
    f = radar_frame_one(201.0f, 0.0f, 0.0f, 6.0f, 3u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "range beyond range_max rejected");
    f = radar_frame_one(50.0f, 181.0f, 0.0f, 6.0f, 4u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "azimuth beyond +-180 rejected");
    f = radar_frame_one(50.0f, 0.0f, 0.0f, 1.0e30f, 5u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "rcs huge rejected");
    f = radar_frame_one(1500.0f, 0.0f, 0.0f, 6.0f, 6u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 2000.0, &out), 0,
              "range beyond det xy cap rejected");
    f = radar_frame_one(1000.0f, 0.0f, 80.0f, 6.0f, 7u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 2000.0, &out), 1,
              "range/rate domain boundary passes");
    ASSERT_EQ(out.dropped_nonfinite, 0, "clean frame no drops");
    ASSERT_EQ(out.degraded, 0, "clean frame no degraded bits");
    memset(&f, 0, sizeof(f));
    f.count = 2;
    f.targets[0].range_m = 30.0f;
    f.targets[0].rcs_dbsm = 6.0f;
    f.targets[1].range_m = 1.0e30f;
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 1,
              "good target survives bad sibling");
    ASSERT_EQ(out.dropped_nonfinite, 1, "bad sibling counted");
    ObstacleList main_list;
    memset(&main_list, 0, sizeof(main_list));
    ObstacleList radar;
    memset(&radar, 0, sizeof(radar));
    radar.count = 3;
    radar.obstacles[0].x = NAN;
    radar.obstacles[0].vx = 1.0e30f;
    radar.obstacles[0].confidence = 1.0e30f;
    radar.obstacles[1].x = 20.0f;
    radar.obstacles[1].confidence = 0.9f;
    radar.obstacles[1].height = 1.5f;
    radar.obstacles[2].x = 30.0f;
    radar.obstacles[2].width = -1.0f;
    radar.obstacles[2].confidence = 0.9f;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "only domain-clean radar candidate appended");
    ASSERT_EQ(main_list.count, 1, "bad candidates not in main frame");
    ASSERT_EQ(main_list.dropped_nonfinite, 2,
              "bad candidates counted on merge");
    ASSERT((main_list.degraded &
            PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "bad candidates visible via PARTIAL_DROP");
    memset(&main_list, 0, sizeof(main_list));
    memset(&radar, 0, sizeof(radar));
    radar.count = 1;
    radar.obstacles[0].x = 20.0f;
    radar.obstacles[0].confidence = 0.9f;
    radar.obstacles[0].height = 1.5f;
    radar.degraded = PERCEPTION_DEGRADED_PARTIAL_DROP;
    radar.dropped_nonfinite = 3;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "clean candidate appended");
    ASSERT_EQ(main_list.dropped_nonfinite, 3,
              "source dropped account propagates on merge");
    ASSERT((main_list.degraded &
            PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "source PARTIAL_DROP propagates on merge");
    ASSERT(perception_radar_target_ok(200.0f, 180.0f, -80.0f,
                                      100.0f, 200.0),
           "radar target domain boundary ok");
    ASSERT(!perception_radar_target_ok(50.0f, 0.0f, 0.0f, 6.0f,
                                       NAN),
           "radar range_max NaN rejected");
    ASSERT(perception_obstacle_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f),
           "obstacle unknown size (0) legal");
    ASSERT(!perception_det_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f),
           "det unknown size still rejected");
    ASSERT(perception_lane_coeff_ok(10000.0f) &&
           !perception_lane_coeff_ok(1.0e30f) &&
           !perception_lane_coeff_ok(NAN),
           "lane coeff domain boundary");
    PASS();
}

/* R16 枚举/lane 字段域 + 雷达 range 下界 + 盖章位
 * 合并传播：整型字段超域候选拒绝计数、近场量测
 * 丢弃显形、源帧全位（含未知位/source 自带证据）
 * 无条件并入主帧，干净帧恢复。 */
static void test_radar_stamp_enum_r16(void) {
    TEST("radar R16: enum/lane + range min + stamp merge");
    ObstacleList out;
    RadarFrame f = radar_frame_one(0.49f, 0.0f, 0.0f, 6.0f, 1u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "range below near-field min rejected");
    ASSERT_EQ(out.dropped_nonfinite, 1,
              "near-field drop counted");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "near-field drop visible");
    f = radar_frame_one(1.0e-30f, 0.0f, 0.0f, 6.0f, 2u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 0,
              "tiny positive range not ego-origin obstacle");
    f = radar_frame_one(0.5f, 0.0f, 0.0f, 6.0f, 3u);
    ASSERT_EQ(radar_frame_to_obstacles(&f, 200.0, &out), 1,
              "range min boundary passes");
    ASSERT_EQ(out.degraded, 0, "boundary frame clean");
    ASSERT(perception_obstacle_enum_lane_ok(5, 15, 1),
           "enum/lane/hint upper boundary ok");
    ASSERT(perception_obstacle_enum_lane_ok(0, -1, 0),
           "unknown/unassigned/no-hint ok");
    ASSERT(!perception_obstacle_enum_lane_ok(6, 0, 0) &&
           !perception_obstacle_enum_lane_ok(-1, 0, 0) &&
           !perception_obstacle_enum_lane_ok(1, 16, 0) &&
           !perception_obstacle_enum_lane_ok(1, -2, 0) &&
           !perception_obstacle_enum_lane_ok(1, 0, 2) &&
           !perception_obstacle_enum_lane_ok(1, 0, -1),
           "enum/lane/hint out of domain rejected");
    /* merge 候选整型字段超域逐个拒绝，域界候选追加 */
    ObstacleList main_list;
    memset(&main_list, 0, sizeof(main_list));
    ObstacleList radar;
    memset(&radar, 0, sizeof(radar));
    radar.count = 5;
    for (int i = 0; i < 5; i++) {
        radar.obstacles[i].x = 20.0f + 10.0f * (float)i;
        radar.obstacles[i].confidence = 0.9f;
        radar.obstacles[i].height = 1.5f;
        radar.obstacles[i].lane_id = -1;
    }
    radar.obstacles[0].type = (ObstacleType)99;
    radar.obstacles[1].lane_id = 127;
    radar.obstacles[2].obs_lane_match_hint = 127;
    radar.obstacles[3].x = 0.0f;  /* ego 原点候选 */
    radar.obstacles[4].type = OBJ_TYPE_SIGN;
    radar.obstacles[4].lane_id = 15;
    radar.obstacles[4].obs_lane_match_hint = 1;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "only enum/lane-clean candidate appended");
    ASSERT_EQ(main_list.count, 1, "bad enum/lane candidates out");
    ASSERT_EQ(main_list.dropped_nonfinite, 4,
              "bad enum/lane/origin candidates counted");
    ASSERT_EQ(main_list.obstacles[0].type, OBJ_TYPE_SIGN,
              "domain-boundary candidate kept");
    /* 盖章全位传播：全重复 added=0 也不洗白 */
    memset(&main_list, 0, sizeof(main_list));
    main_list.count = 1;
    main_list.obstacles[0].x = 10.0f;
    memset(&radar, 0, sizeof(radar));
    radar.count = 1;
    radar.obstacles[0].x = 10.0f;
    radar.obstacles[0].confidence = 0.9f;
    radar.obstacles[0].height = 1.5f;
    radar.obstacles[0].lane_id = -1;
    radar.source = (uint8_t)PERCEPTION_SOURCE_GROUND_TRUTH;
    radar.degraded = (uint8_t)(PERCEPTION_DEGRADED_AUX_STALE |
                               PERCEPTION_DEGRADED_TS_UNVERIFIED |
                               0x40u /* 未知位 */);
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 2.5f),
              0, "all-duplicate stamp frame adds nothing");
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_FAKE_SOURCE) != 0,
           "fake source bit补位 on merge");
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0 &&
           (main_list.degraded &
            PERCEPTION_DEGRADED_TS_UNVERIFIED) != 0 &&
           (main_list.degraded & 0x40u) != 0,
           "aux/ts/unknown stamp bits propagate on merge");
    /* RADAR 的 MODALITY 是源描述位：正常并入主帧不
     * 传播（恒降级防线）；非 RADAR 携带则传播。 */
    memset(&main_list, 0, sizeof(main_list));
    memset(&radar, 0, sizeof(radar));
    radar.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    radar.degraded = PERCEPTION_DEGRADED_MODALITY;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT_EQ(main_list.degraded, 0,
              "radar modality descriptor not main-frame degrade");
    memset(&main_list, 0, sizeof(main_list));
    radar.source = 0;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_MODALITY) != 0,
           "unexplained modality bit propagates on merge");
    radar.degraded = 0;
    memset(&main_list, 0, sizeof(main_list));
    radar.source = 99;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_FAKE_SOURCE) != 0 &&
           (main_list.degraded & PERCEPTION_DEGRADED_MODALITY) != 0,
           "unknown source merged as untrusted degraded");
    memset(&main_list, 0, sizeof(main_list));
    radar.source = 0;
    radar.dropped_nonfinite = 2;  /* 无 PARTIAL 位 */
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0 &&
           main_list.dropped_nonfinite == 2,
           "dropped account without bit补位 propagates");
    memset(&main_list, 0, sizeof(main_list));
    radar.dropped_nonfinite = 0;
    radar.degraded = PERCEPTION_DEGRADED_PARTIAL_DROP;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT(main_list.dropped_nonfinite >= 1,
           "partial bit without account keeps account>=1");
    memset(&main_list, 0, sizeof(main_list));
    memset(&radar, 0, sizeof(radar));
    radar.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    radar.degraded = PERCEPTION_DEGRADED_MODALITY;
    radar.count = 1;
    radar.obstacles[0].x = 0.5f;  /* range 下界域界候选 */
    radar.obstacles[0].confidence = 0.9f;
    radar.obstacles[0].height = 1.5f;
    radar.obstacles[0].lane_id = -1;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "clean boundary candidate recovers");
    ASSERT_EQ(main_list.degraded, 0, "clean merge no stamp bits");
    /* clusters 车道几何超域回默认 + AUX 位，lane 域内 */
    {
        PerceptionFramePose pose = {7, 0.0, 0.0, 1000, 3.5, 0,
                                    0.0, 1.8, 123ull};
        ClusterBounds cb;
        memset(&cb, 0, sizeof(cb));
        cb.cx = 10.0f; cb.width = 0.4f; cb.length = 2.0f;
        cb.point_count = 12; cb.confidence = 0.8f;
        cb.cls = CLS_VEHICLE;
        ASSERT_EQ(perception_clusters_to_obstacles(
                      &cb, 1, &pose, &out), 1,
                  "cluster with bad lane geometry still mapped");
        ASSERT(out.obstacles[0].lane_id >= -1 &&
               out.obstacles[0].lane_id <= 15,
               "lane_id stays in enum lane domain");
        ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
               "bad lane geometry fallback visible");
    }
    PASS();
}

/* R17 盖章证据面 + 半未知编码 + clusters pose 有限门：
 * id 打标/source=0/RADAR 缺 MODALITY 合并不得洗白，
 * 宽/长半未知拒绝，pose NaN lane_id=-1+AUX 不 UB。 */
static void test_radar_stamp_evidence_r17(void) {
    TEST("radar R17: stamp evidence + half-unknown + pose gate");
    ObstacleList main_list, radar;
    /* 半未知宽/长：双 0 合法、双正合法、单边 0 拒绝 */
    ASSERT(perception_obstacle_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f),
           "double-zero unknown size legal");
    ASSERT(perception_obstacle_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 1.8f, 4.6f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f),
           "known size legal");
    ASSERT(!perception_obstacle_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 25.0f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f) &&
           !perception_obstacle_domain_ok(
               10.0f, 0.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.9f,
               0.0f, 0.0f, 1.5f, 0.0f),
           "half-unknown size rejected");
    /* merge 半未知候选拒绝计数，双 0 候选追加 */
    memset(&main_list, 0, sizeof(main_list));
    memset(&radar, 0, sizeof(radar));
    radar.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    radar.degraded = PERCEPTION_DEGRADED_MODALITY;
    radar.count = 3;
    for (int i = 0; i < 3; i++) {
        radar.obstacles[i].x = 20.0f + 10.0f * (float)i;
        radar.obstacles[i].confidence = 0.9f;
        radar.obstacles[i].height = 1.5f;
        radar.obstacles[i].lane_id = -1;
    }
    radar.obstacles[0].length = 25.0f;  /* w=0,l=25 */
    radar.obstacles[1].width = 10.0f;   /* w=10,l=0 */
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "only double-zero candidate appended");
    ASSERT_EQ(main_list.dropped_nonfinite, 2,
              "half-unknown candidates counted");
    /* id 打标证据：GT/dry_run 命名空间并入补 FAKE 位 */
    const uint32_t fake_ids[2] = {
        PERCEPTION_ID_NS_GROUND_TRUTH | 1u,
        PERCEPTION_ID_NS_LIDAR_DRY_RUN | 1u };
    for (int i = 0; i < 2; i++) {
        memset(&main_list, 0, sizeof(main_list));
        memset(&radar, 0, sizeof(radar));
        radar.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
        radar.degraded = PERCEPTION_DEGRADED_MODALITY;
        radar.count = 1;
        radar.obstacles[0].id = fake_ids[i];
        radar.obstacles[0].x = 20.0f;
        radar.obstacles[0].confidence = 0.9f;
        radar.obstacles[0].height = 1.5f;
        radar.obstacles[0].lane_id = -1;
        ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
                  1, "tagged candidate appended with evidence");
        ASSERT((main_list.degraded &
                PERCEPTION_DEGRADED_FAKE_SOURCE) != 0,
               "tagged id fake evidence propagates on merge");
    }
    /* source=0 未盖章干净候选并入补 MODALITY 不洗白 */
    memset(&main_list, 0, sizeof(main_list));
    memset(&radar, 0, sizeof(radar));
    radar.count = 1;
    radar.obstacles[0].x = 20.0f;
    radar.obstacles[0].confidence = 0.9f;
    radar.obstacles[0].height = 1.5f;
    radar.obstacles[0].lane_id = -1;
    ASSERT_EQ(radar_merge_into_obstacles(&radar, &main_list, 0.0f),
              1, "unknown-source candidate appended");
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_MODALITY) != 0,
           "unknown source merged as degraded modality");
    /* source=RADAR 缺 MODALITY 盖章不一致并入显形；
     * 盖章一致雷达帧恢复 degraded=0 对照 */
    memset(&main_list, 0, sizeof(main_list));
    radar.source = (uint8_t)PERCEPTION_SOURCE_RADAR;
    radar.degraded = 0;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT((main_list.degraded & PERCEPTION_DEGRADED_MODALITY) != 0,
           "radar missing modality inconsistent on merge");
    memset(&main_list, 0, sizeof(main_list));
    radar.degraded = PERCEPTION_DEGRADED_MODALITY;
    radar_merge_into_obstacles(&radar, &main_list, 0.0f);
    ASSERT_EQ(main_list.degraded, 0,
              "consistent radar merge recovers clean");
    /* clusters pose 有限门：ego_y/heading NaN 与巨值
     * lane_id=-1 + AUX 位，不强转 UB、不伪造归属 */
    ObstacleList out;
    ClusterBounds cb;
    memset(&cb, 0, sizeof(cb));
    cb.cx = 10.0f; cb.width = 0.4f; cb.length = 2.0f;
    cb.point_count = 12; cb.confidence = 0.8f;
    cb.cls = CLS_VEHICLE;
    PerceptionFramePose pose = {7, NAN, 0.0, 4, 3.5, 0,
                                0.0, 1.8, 123ull};
    ASSERT_EQ(perception_clusters_to_obstacles(&cb, 1, &pose, &out),
              1, "cluster mapped with bad pose");
    ASSERT_EQ(out.obstacles[0].lane_id, -1,
              "NaN ego_y lane unassigned");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
           "NaN ego_y aux visible");
    pose.ego_y = 0.0; pose.ego_heading = NAN;
    ASSERT_EQ(perception_clusters_to_obstacles(&cb, 1, &pose, &out),
              1, "cluster mapped with NaN heading");
    ASSERT_EQ(out.obstacles[0].lane_id, -1,
              "NaN heading lane unassigned");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
           "NaN heading aux visible");
    pose.ego_heading = 0.0; pose.ego_y = 1.0e308;
    perception_clusters_to_obstacles(&cb, 1, &pose, &out);
    ASSERT_EQ(out.obstacles[0].lane_id, -1,
              "huge ego_y lane unassigned");
    /* 簇字段非有限逐簇丢弃计数，好簇保留 */
    pose.ego_y = 0.0;
    ClusterBounds pair[2];
    memset(pair, 0, sizeof(pair));
    pair[0] = cb; pair[0].cx = NAN;
    pair[1] = cb;
    ASSERT_EQ(perception_clusters_to_obstacles(pair, 2, &pose, &out),
              1, "NaN cluster dropped, good kept");
    ASSERT_EQ(out.dropped_nonfinite, 1,
              "NaN cluster counted");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "NaN cluster partial visible");
    /* 干净 pose 恢复 lane 归属、degraded=0 */
    ASSERT_EQ(perception_clusters_to_obstacles(&cb, 1, &pose, &out),
              1, "clean pose recovers");
    ASSERT(out.obstacles[0].lane_id >= 0 &&
           out.obstacles[0].lane_id <= 15,
           "clean pose lane assigned in domain");
    ASSERT_EQ(out.degraded, 0, "clean pose no stamp bits");
    PASS();
}

/* R18 clusters 出口值域 + pose 量级门：簇量级域外
 * （conf/中心/尺寸/z 跨度/半未知）逐簇丢弃计数，
 * mount/ego_z 超量级 AUX 显形不产 inf z，碎片
 * 合并后产出全字段域纵深复验。 */
static void test_clusters_domain_r18(void) {
    TEST("clusters R18: output domain + pose magnitude gate");
    ObstacleList out;
    ClusterBounds good;
    memset(&good, 0, sizeof(good));
    good.cx = 20.0f; good.width = 1.8f; good.length = 4.5f;
    good.point_count = 50; good.confidence = 0.9f;
    good.cls = CLS_VEHICLE;
    PerceptionFramePose pose = {7, 0.0, 0.0, 4, 3.5, 0,
                                0.0, 1.8, 123ull};
    /* 干净簇对照 degraded=0 */
    ASSERT_EQ(perception_clusters_to_obstacles(&good, 1, &pose, &out),
              1, "clean cluster mapped");
    ASSERT_EQ(out.degraded, 0, "clean cluster no stamp bits");
    /* 量级域外逐簇丢弃计数，好簇保留 */
    ClusterBounds bad[8];
    for (int i = 0; i < 8; i++) bad[i] = good;
    bad[0].confidence = 99.0f;
    bad[1].confidence = -5.0f;
    bad[2].width = 1.0e30f; bad[2].length = 1.0e30f;
    bad[3].cx = 1.0e30f;
    bad[4].cx = 5000.0f;
    bad[5].max_z = 1.0e30f;
    bad[6].width = 0.0f; bad[6].length = 25.0f;  /* 半未知 */
    bad[7].width = 4.0f; bad[7].length = 0.0f;   /* 半未知 */
    ClusterBounds pair[2];
    for (int i = 0; i < 8; i++) {
        pair[0] = bad[i]; pair[1] = good;
        ASSERT_EQ(perception_clusters_to_obstacles(pair, 2, &pose, &out),
                  1, "domain-bad cluster dropped, good kept");
        ASSERT_EQ(out.dropped_nonfinite, 1,
                  "domain-bad cluster counted");
        ASSERT((out.degraded &
                PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
               "domain-bad cluster partial visible");
        ASSERT(out.obstacles[0].confidence >= 0.0f &&
               out.obstacles[0].confidence <= 1.0f,
               "kept obstacle confidence in domain");
    }
    /* 契约判定域界：conf 1.0/中心 1000/双 0 通过 */
    ASSERT(perception_cluster_domain_ok(
               1000.0f, -1000.0f, 0.0f, 0.0f, 1.0f,
               -1.8f, 1.5f, 2048),
           "cluster domain boundary legal");
    ASSERT(!perception_cluster_domain_ok(
               20.0f, 0.0f, 1.8f, 4.5f, 0.9f,
               0.0f, 1.5f, 2049),
           "cluster point_count over cloud capacity rejected");
    /* mount 超量级：AUX 显形、z 有限不 inf、lane 未分配 */
    pose.lidar_mount_height_m = 1.0e308;
    ASSERT_EQ(perception_clusters_to_obstacles(&good, 1, &pose, &out),
              1, "cluster mapped with huge mount");
    ASSERT(isfinite(out.obstacles[0].z),
           "huge mount does not produce inf z");
    ASSERT_EQ(out.obstacles[0].lane_id, -1,
              "huge mount lane unassigned");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
           "huge mount aux visible");
    pose.lidar_mount_height_m = 1.0e30;
    perception_clusters_to_obstacles(&good, 1, &pose, &out);
    ASSERT(isfinite(out.obstacles[0].z) &&
           out.obstacles[0].z <= 60.0f,
           "mount 1e30 z in domain");
    pose.lidar_mount_height_m = -1.0;
    perception_clusters_to_obstacles(&good, 1, &pose, &out);
    ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
           "negative mount aux visible");
    /* ego_z 超量级同 AUX 口径 */
    pose.lidar_mount_height_m = 1.8; pose.ego_z = 1.0e308;
    perception_clusters_to_obstacles(&good, 1, &pose, &out);
    ASSERT_EQ(out.obstacles[0].lane_id, -1,
              "huge ego_z lane unassigned");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_AUX_STALE) != 0,
           "huge ego_z aux visible");
    pose.ego_z = 0.0;
    /* 碎片合并后 z 并集跨度超 height 帽：产出纵深
     * 丢弃计数，不直入（单簇各自域内、间隙可并） */
    ClusterBounds frag[2];
    memset(frag, 0, sizeof(frag));
    frag[0] = good; frag[0].length = 2.0f;
    frag[0].min_z = -1.8f; frag[0].max_z = 3.0f;
    frag[1] = good; frag[1].length = 2.0f;
    frag[1].min_z = 3.5f;  frag[1].max_z = 8.0f;
    ASSERT_EQ(perception_clusters_to_obstacles(frag, 2, &pose, &out),
              0, "merged height over cap dropped at output gate");
    ASSERT_EQ(out.dropped_nonfinite, 1,
              "merged over-cap counted");
    /* 干净 pose/cluster 恢复 degraded=0 */
    ASSERT_EQ(perception_clusters_to_obstacles(&good, 1, &pose, &out),
              1, "clean cluster recovers");
    ASSERT_EQ(out.degraded, 0, "recovery no stamp bits");
    PASS();
}

/* R19 type 回调探针：ctx 指向要返回的 type 值。 */
static int test_cluster_type_fn(const ClusterBounds* cb,
                                int cluster_index, void* ctx) {
    (void)cb; (void)cluster_index;
    return *(const int*)ctx;
}

static void test_clusters_three_exits_r19(void) {
    TEST("clusters R19: three exits same gate");
    ObstacleList out;
    ClusterObstacleStats st;
    ClusterBounds good;
    memset(&good, 0, sizeof(good));
    good.cx = 20.0f; good.width = 1.8f; good.length = 4.5f;
    good.min_z = 0.0f; good.max_z = 1.5f;
    good.point_count = 50; good.confidence = 0.9f;
    good.cls = CLS_VEHICLE;

    /* stereo 出口口径：上限 8、噪声阈值 8、帧容量 4000 */
    ClusterObstacleOptions stereo;
    memset(&stereo, 0, sizeof(stereo));
    stereo.frame_id = 7;
    stereo.max_obstacles = 8;
    stereo.min_point_count = 8;
    stereo.point_count_max = 4000;
    stereo.z_offset_m = 0.0;
    stereo.default_height_m = 1.5f;
    /* lidar 出口口径：上限 8、噪声阈值 3、帧容量 20000、
     * z 偏移安装高 1.8 */
    ClusterObstacleOptions lidar = stereo;
    lidar.min_point_count = 3;
    lidar.point_count_max = 20000;
    lidar.z_offset_m = 1.8;

    /* 干净簇两出口对照：lidar z=min_z+1.8、stereo z=min_z */
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&good, 1, &lidar, &out, &st),
              1, "lidar clean cluster mapped");
    ASSERT(st.dropped == 0 && st.truncated == 0 && !st.aux_stale,
           "lidar clean stats zero");
    ASSERT_NEAR(out.obstacles[0].z, 1.8, 1e-6, "lidar z offset");
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&good, 1, &stereo, &out, &st),
              1, "stereo clean cluster mapped");
    ASSERT_NEAR(out.obstacles[0].z, 0.0, 1e-6, "stereo z no offset");

    /* DBSCAN 实产半未知簇（架构席形态：16 点 x 恒定
     * 5.0、y -1.5..1.5、eps=0.4 → w=0,l=3）：stereo
     * 与 lidar 两出口同门拒绝计数，好簇保留。 */
    Point3D pts[16];
    for (int i = 0; i < 16; i++) {
        pts[i].x = 5.0f;
        pts[i].y = -1.5f + 0.2f * (float)i;
        pts[i].z = 0.0f;
        pts[i].intensity = 1.0f;
    }
    DbscanCluster db;
    dbscan_init(&db, 0.4f, 3);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    const int ncl = dbscan_run(&db, pts, 16);
    ASSERT_EQ(ncl, 1, "half-unknown source cluster produced");
    const ClusterBounds* half = dbscan_get_cluster(&db, 0);
    ASSERT(half != NULL && half->width == 0.0f &&
           half->length > 2.9f,
           "dbscan half-unknown shape w=0 l~3 (w=%.2f l=%.2f)",
           half ? (double)half->width : -1.0,
           half ? (double)half->length : -1.0);
    ClusterBounds pair[2];
    pair[0] = *half; pair[1] = good;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(pair, 2, &stereo, &out, &st),
              1, "stereo half-unknown dropped, good kept");
    ASSERT_EQ(st.dropped, 1, "stereo half-unknown counted");
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(pair, 2, &lidar, &out, &st),
              1, "lidar half-unknown dropped, good kept");
    ASSERT_EQ(st.dropped, 1, "lidar half-unknown counted");

    /* lidar 量级面：z=100 / z 跨度 100 / conf=99 /
     * cls 超域逐簇拒绝计数，好簇保留 */
    ClusterBounds bad[4];
    for (int i = 0; i < 4; i++) bad[i] = good;
    bad[0].min_z = 100.0f; bad[0].max_z = 101.0f;
    bad[1].min_z = 0.0f;   bad[1].max_z = 100.0f;
    bad[2].confidence = 99.0f;
    bad[3].cls = (ClusterClass)99;
    for (int i = 0; i < 4; i++) {
        pair[0] = bad[i]; pair[1] = good;
        memset(&out, 0, sizeof(out));
        ASSERT_EQ(cluster_obstacles_convert(pair, 2, &lidar, &out, &st),
                  1, "lidar domain-bad cluster dropped, good kept");
        ASSERT_EQ(st.dropped, 1, "lidar domain-bad counted");
        ASSERT(out.obstacles[0].z >= -10.0f &&
               out.obstacles[0].z <= 60.0f &&
               out.obstacles[0].height <= 6.0f,
               "kept obstacle z/height in domain");
    }

    /* point_count 上限按出口帧容量：stereo 3000 点
     * 干净簇合法（perception 2048 口径会误杀）、
     * 4001 超帧容量拒绝；上限参数本身超 ABS 拒绝 */
    ClusterBounds big = good;
    big.point_count = 3000;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&big, 1, &stereo, &out, &st),
              1, "stereo 3000-point cluster within frame capacity");
    big.point_count = 4001;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&big, 1, &stereo, &out, &st),
              0, "stereo over-capacity point_count dropped");
    ASSERT_EQ(st.dropped, 1, "over-capacity counted");
    ASSERT(perception_cluster_domain_ok_ex(
               20.0f, 0.0f, 1.8f, 4.5f, 0.9f, 0.0f, 1.5f,
               3000, 4000),
           "domain ex frame-capacity boundary");
    ASSERT(!perception_cluster_domain_ok_ex(
               20.0f, 0.0f, 1.8f, 4.5f, 0.9f, 0.0f, 1.5f,
               3000, 1000000),
           "domain ex cap parameter itself bounded");

    /* 截断显形 + 超容量毒簇不被截断吞：10 好簇
     * 截断 2；8 好 + 1 半未知 dropped 1 truncated 0 */
    ClusterBounds many[10];
    for (int i = 0; i < 10; i++) {
        many[i] = good;
        many[i].cx = 10.0f + 3.0f * (float)i;
    }
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(many, 10, &stereo, &out, &st),
              8, "stereo cap 8 kept");
    ASSERT_EQ(st.truncated, 2, "over-cap clusters truncated counted");
    ASSERT_EQ(st.dropped, 0, "truncation is not drop");
    many[8].width = 0.0f;  /* 半未知在超容量位 */
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(many, 9, &stereo, &out, &st),
              8, "cap kept with poison beyond cap");
    ASSERT_EQ(st.dropped, 1, "poison beyond cap dropped counted");
    ASSERT_EQ(st.truncated, 0, "poison beyond cap not truncation");

    /* 噪声阈值静默口径不变：pc<阈值半未知不计数 */
    ClusterBounds noise = good;
    noise.width = 0.0f; noise.point_count = 5;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&noise, 1, &stereo, &out, &st),
              0, "stereo sub-threshold cluster noise-skipped");
    ASSERT_EQ(st.dropped, 0, "noise skip not counted");

    /* type 回调纵深：257 强转回绕形态拒绝、域内覆盖生效 */
    int type_val = 257;
    ClusterObstacleOptions with_type = stereo;
    with_type.type_fn = test_cluster_type_fn;
    with_type.type_ctx = &type_val;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&good, 1, &with_type, &out, &st),
              0, "type callback 257 wrap rejected");
    ASSERT_EQ(st.dropped, 1, "type wrap counted");
    type_val = OBJ_TYPE_SIGN;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&good, 1, &with_type, &out, &st),
              1, "type callback in-domain override kept");
    ASSERT_EQ(out.obstacles[0].type, OBJ_TYPE_SIGN,
              "type override applied");

    /* z_offset 巨值纵深：按 0 计 + AUX，不产 inf z */
    ClusterObstacleOptions bad_off = lidar;
    bad_off.z_offset_m = 1.0e30;
    memset(&out, 0, sizeof(out));
    ASSERT_EQ(cluster_obstacles_convert(&good, 1, &bad_off, &out, &st),
              1, "huge z_offset cluster still mapped");
    ASSERT(st.aux_stale, "huge z_offset aux visible");
    ASSERT(isfinite(out.obstacles[0].z), "huge z_offset z finite");

    /* perception 出口 cls 超域同门（旧口径映射 UNKNOWN
     * 直入 degraded=0）+ 干净恢复 */
    PerceptionFramePose pose = {7, 0.0, 0.0, 4, 3.5, 0,
                                0.0, 1.8, 123ull};
    ClusterBounds cls_bad = good;
    cls_bad.cls = (ClusterClass)99;
    ASSERT_EQ(perception_clusters_to_obstacles(&cls_bad, 1, &pose, &out),
              0, "perception cls over-domain dropped");
    ASSERT_EQ(out.dropped_nonfinite, 1, "perception cls counted");
    ASSERT((out.degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0,
           "perception cls partial visible");
    ASSERT_EQ(perception_clusters_to_obstacles(&good, 1, &pose, &out),
              1, "clean cluster recovers all exits");
    ASSERT_EQ(out.degraded, 0, "recovery no stamp bits");
    PASS();
}

/* 冗余核心断言：恶劣天气下雷达仍报同一目标（相机可见度会被乘性衰减，
 * 雷达只降 RCS 幅度）—— 这正是"任一模态退化时剩余模态仍能支撑安全"。 */
static void test_radar_survives_bad_weather(void) {
    TEST("radar: 恶劣天气下仍报目标（冗余核心）");
    RadarConfig cfg = radar_cfg_default();
    RadarEgo ego = radar_ego_at_origin();
    RadarObsTarget t = { .x = 80.0, .y = 0.0, .length = 4.0, .width = 2.0 };
    RadarFrame f_clear, f_storm;
    uint64_t rng1 = 1, rng2 = 1;
    const uint32_t n_clear = radar_build_frame(&cfg, &ego, &t, 1, 0.0, &rng1, &f_clear);
    const uint32_t n_storm = radar_build_frame(&cfg, &ego, &t, 1, 1.0, &rng2, &f_storm);
    ASSERT(n_clear == 1 && n_storm == 1,
           "radar must detect the SAME target in clear weather and in a storm");
    ASSERT(f_storm.targets[0].rcs_dbsm < f_clear.targets[0].rcs_dbsm,
           "weather must attenuate RCS magnitude (but not reachability)");
    PASS();
}

/* 目标数上限：超出 RADAR_MAX_TARGETS 必须截断而非越界写 */
static void test_radar_target_capacity(void) {
    TEST("radar: 目标数截断到 RADAR_MAX_TARGETS（容量守卫）");
    RadarConfig cfg = radar_cfg_default();
    cfg.range_max_m = 1000.0;
    cfg.hfov_deg = 360.0;
    RadarEgo ego = radar_ego_at_origin();
    RadarObsTarget targets[128];
    for (int i = 0; i < 128; i++) {
        targets[i].x = 10.0 + (double)i;
        targets[i].y = 0.0;
        targets[i].length = 4.0;
        targets[i].width = 2.0;
    }
    RadarFrame f;
    uint64_t rng = 1;
    const uint32_t n = radar_build_frame(&cfg, &ego, targets, 128, 0.0, &rng, &f);
    ASSERT_EQ(n, RADAR_MAX_TARGETS, "must clamp to RADAR_MAX_TARGETS");
    ASSERT_EQ(f.count, RADAR_MAX_TARGETS, "frame count must be clamped too");
    PASS();
}

/* 确定性：同一 RNG 种子两次生成必须一致（可复现才能做门禁） */
static void test_radar_deterministic(void) {
    TEST("radar: 同种子可复现（确定性）");
    RadarConfig cfg = radar_cfg_default();
    cfg.range_noise_std_m = 0.5;         /* 打开噪声 */
    cfg.azimuth_noise_std_deg = 1.0;
    RadarEgo ego = radar_ego_at_origin();
    RadarObsTarget t = { .x = 60.0, .y = 5.0, .length = 4.0, .width = 2.0 };
    RadarFrame a, b;
    uint64_t r1 = 12345, r2 = 12345;
    (void)radar_build_frame(&cfg, &ego, &t, 1, 0.0, &r1, &a);
    (void)radar_build_frame(&cfg, &ego, &t, 1, 0.0, &r2, &b);
    ASSERT(a.targets[0].range_m == b.targets[0].range_m &&
           a.targets[0].azimuth_deg == b.targets[0].azimuth_deg,
           "same RNG seed must produce identical measurements");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* M2: 64 槽匈牙利匹配与 ST 图切入预减速纯算法单测           */
/* ══════════════════════════════════════════════════════════ */

static void test_hungarian_competition_matrix(void) {
    TEST("hungarian: 竞争代价矩阵下全局最优严格优于贪心 (零冲突)");
    double cost[HUNGARIAN_TRACKER_MAX][HUNGARIAN_TRACKER_MAX];
    for (int r = 0; r < HUNGARIAN_TRACKER_MAX; r++) {
        for (int c = 0; c < HUNGARIAN_TRACKER_MAX; c++) {
            cost[r][c] = 999.0;
        }
    }
    cost[0][0] = 1.0; cost[0][1] = 1.1;
    cost[1][0] = 1.0; cost[1][1] = 10.0;

    int match[HUNGARIAN_TRACKER_MAX];
    int n_matches = hungarian_solve(2, 2, cost, 15.0, match);

    ASSERT_EQ(n_matches, 2, "both rows must be matched");
    ASSERT_EQ(match[0], 1, "row 0 must match col 1");
    ASSERT_EQ(match[1], 0, "row 1 must match col 0");

    double total_cost = cost[0][match[0]] + cost[1][match[1]];
    ASSERT_NEAR(total_cost, 2.1, 1e-4, "hungarian cost must be 2.1 < greedy 11.0");
    PASS();
}

static void test_hungarian_64_targets_full_capacity(void) {
    TEST("hungarian: 64 目标满载最优二分图匹配与无越界");
    double cost[HUNGARIAN_TRACKER_MAX][HUNGARIAN_TRACKER_MAX];
    for (int r = 0; r < 64; r++) {
        for (int c = 0; c < 64; c++) {
            cost[r][c] = (r == c) ? 0.35 : (3.0 + 0.1 * fabs((double)(r - c)));
        }
    }
    int match[HUNGARIAN_TRACKER_MAX];
    int n_matches = hungarian_solve(64, 64, cost, 4.0, match);
    ASSERT_EQ(n_matches, 64, "all 64 targets must be matched");
    for (int i = 0; i < 64; i++) {
        ASSERT_EQ(match[i], i, "each track i must map to detection i");
    }
    PASS();
}

static void test_st_graph_cutin_t_enter_occupancy(void) {
    TEST("st_graph: 邻车道切入目标 t_enter 占据生效与平顺减速");
    StgInput in;
    memset(&in, 0, sizeof(in));
    in.v0 = 15.0;
    in.v_target = 15.0;
    in.t0 = 5.0;
    in.stop_s = -1.0;
    in.n_obstacles = 1;
    in.obstacles[0].s0 = 35.0;
    in.obstacles[0].v = 6.0;
    in.obstacles[0].half_len = 2.5;
    in.obstacles[0].t_enter = 2.0;

    StgResult res;
    memset(&res, 0, sizeof(res));
    int rc = st_graph_plan(&in, &res);
    ASSERT_EQ(rc, 0, "st_graph_plan must succeed with t_enter cut-in obstacle");
    ASSERT(res.n > 0, "speed profile points must be generated");
    ASSERT(res.v_out[0] > 5.0, "speed profile at ego position must not stall to 0");
    PASS();
}

static void test_st_graph_stop_comfort_braking_profile(void) {
    TEST("st_graph: 停点舒适刹车剖面提前平滑介入且不压巡航");
    /* 14m/s 巡航、停点 60m 外：舒适刹车距离 37.7m，起点不压速；
     * 距停点 30m 处（s=30）剖面须已降到 sqrt(2*2.6*30)=12.49 以下，
     * 旧 4.0 曲线此处仍允许 15.5（等于没介入，近距全刹越线）。 */
    StgInput in;
    memset(&in, 0, sizeof(in));
    in.v0 = 14.0;
    in.v_target = 14.0;
    in.t0 = 0.0;
    in.stop_s = 60.0;
    StgResult res;
    memset(&res, 0, sizeof(res));
    ASSERT_EQ(st_graph_plan(&in, &res), 0, "st_graph_plan stop profile");
    ASSERT(res.n > 61, "profile covers stop point n=%d", res.n);
    /* DP 以 a^2 代价把减速摊到整个视界，起点可温和低于巡航，
     * 但不得压成爬行（旧曲线起点满巡航、近距才全刹）。 */
    ASSERT(res.v_out[0] > 12.0 && res.v_out[0] <= 14.01,
           "gentle early braking, no cruise crush v0=%.2f", res.v_out[0]);
    ASSERT(res.v_out[30] <= 12.7, "comfort cap at 30m to stop v=%.2f", res.v_out[30]);
    ASSERT(res.v_out[50] <= 7.4, "comfort cap at 10m to stop v=%.2f", res.v_out[50]);
    ASSERT(res.v_out[60] <= 0.21, "profile stops at stop point v=%.2f", res.v_out[60]);
    for (int i = 31; i <= 60; i++) {
        ASSERT(res.v_out[i] <= res.v_out[i - 1] + 0.21,
               "monotone braking s=%d v=%.2f prev=%.2f", i, res.v_out[i], res.v_out[i - 1]);
    }
    /* 无停点：剖面全程巡航，不被舒适曲线误压 */
    in.stop_s = -1.0;
    memset(&res, 0, sizeof(res));
    ASSERT_EQ(st_graph_plan(&in, &res), 0, "st_graph_plan no stop");
    ASSERT(res.v_out[0] > 13.5 && res.v_out[40] > 13.5,
           "no-stop cruise preserved v0=%.2f v40=%.2f", res.v_out[0], res.v_out[40]);
    PASS();
}

static void test_sensor_model_lidar_weather_degradation(void) {
    TEST("sensor_model_lidar_weather_degradation");
    /* Clear weather (att=0): full range and base loss rate unchanged */
    ASSERT_NEAR(sensor_model_lidar_effective_range(120.0, 0.0), 120.0, 1e-9, "clear range");
    ASSERT_NEAR(sensor_model_lidar_loss_rate(0.05, 0.0), 0.05, 1e-9, "clear loss");

    /* Dense fog (att=1): range attenuated to 45% (54m) and loss_rate rises to 0.40 */
    double fog_range = sensor_model_lidar_effective_range(120.0, 1.0);
    double fog_loss = sensor_model_lidar_loss_rate(0.05, 1.0);
    ASSERT(fog_range < 60.0 && fog_range >= 15.0, "fog range=%.1f", fog_range);
    ASSERT_NEAR(fog_loss, 0.40, 1e-9, "fog loss");
    PASS();
}

static void test_dbscan_96_clusters_and_sign_enum(void) {
    TEST("dbscan_cluster 支持 96 簇容量 (50 簇不被 32 截断) + OBJ_TYPE_SIGN 枚举契约");
    ASSERT_EQ(DBSCAN_MAX_CLUSTERS, 96, "DBSCAN_MAX_CLUSTERS == 96");
    ASSERT_EQ(PERCEPTION_MAX_OBSTACLES, 128u, "PERCEPTION_MAX_OBSTACLES == 128");
    ASSERT_EQ(OBJ_TYPE_SIGN, 5, "OBJ_TYPE_SIGN == 5");

    enum { kClusters = 50, kPtsPerCluster = 4, kTotal = kClusters * kPtsPerCluster };
    Point3D pts[kTotal];
    for (int c = 0; c < kClusters; ++c) {
        const float cx = 10.0f + (float)c * 4.0f;
        for (int k = 0; k < kPtsPerCluster; ++k) {
            Point3D* p = &pts[c * kPtsPerCluster + k];
            p->x = cx + (k & 1 ? 0.25f : 0.0f);
            p->y = (k & 2 ? 0.25f : 0.0f);
            p->z = 1.0f;
            p->intensity = 0.8f;
        }
    }

    DbscanCluster db;
    dbscan_init(&db, 1.0f, 3);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    int n_clusters = dbscan_run(&db, pts, kTotal);
    ASSERT_EQ(n_clusters, kClusters, "50 isolated clusters preserved (not truncated at 32)");

    const ClusterBounds* first = dbscan_get_cluster(&db, 0);
    ASSERT(first != NULL, "first cluster non-null");
    ObstacleList out;
    PerceptionFramePose pose = {11, 0.0, 0.0, 2, 3.5, 0, 0.0, 1.8};
    uint32_t n_obs = perception_clusters_to_obstacles(first, n_clusters, &pose, &out);
    ASSERT_EQ((int)n_obs, kClusters, "all 50 clusters converted to obstacles without 32 cap");
    PASS();
}

int main(void) {
    printf("\n╔══════════════════════════════════════════╗\n");
    printf("║  FlowEngine ADAS Nodes Logic Tests        ║\n");
    printf("║  (imu / slam / actuator_pwm dry-run)     ║\n");
    printf("╚══════════════════════════════════════════╝\n\n");

    printf("═══ IMU Driver (parse_imu_line / synthetic) ═══\n");
    test_imu_parse_basic();
    test_imu_parse_negative_values();
    test_imu_parse_whitespace_and_crlf();
    test_imu_parse_too_few_fields();
    test_imu_parse_empty_line();
    test_imu_parse_non_numeric();
    test_imu_synthetic_static_gravity();
    test_imu_synthetic_custom_gravity();

    printf("\n═══ SLAM dry-run circle + heading normalize ═══\n");
    test_slam_circle_pose_t0();
    test_slam_circle_pose_quarter();
    test_slam_circle_pose_full_loop();
    test_slam_circle_pose_convergence_flag();
    test_slam_heading_normalize_basic();
    test_slam_heading_normalize_in_range();

    printf("\n═══ Radar model (L3-P2 冗余：量程/FOV/方位/天气/容量) ═══\n");
    test_radar_target_ahead();
    test_radar_range_gate();
    test_radar_fov_gate();
    test_radar_azimuth_relative_to_heading();
    test_radar_range_rate_sign();
    test_radar_survives_bad_weather();
    test_radar_target_capacity();
    test_radar_deterministic();

    printf("\n═══ Model assist (方向四：模型 → planning 软建议) ═══\n");
    test_planning_model_assist_blend();

    printf("\n═══ Sim RNG (方向五：确定性根因) ═══\n");
    test_sim_rng_reproducible_and_isolated();
    test_sim_rng_ranges();

    printf("\n═══ Radar post (RadarFrame → ObstacleList，方向一接线) ═══\n");
    test_radar_post_ahead_maps_to_body_frame();
    test_radar_post_azimuth_sign();
    test_radar_post_confidence_monotonic();
    test_radar_post_does_not_fabricate_unknowns();
    test_radar_post_capacity_and_invalid();
    test_radar_post_merge_dedupes_and_appends();
    test_radar_domain_r15();
    test_radar_stamp_enum_r16();
    test_radar_stamp_evidence_r17();
    test_clusters_domain_r18();
    test_clusters_three_exits_r19();

    printf("\n═══ Actuator PWM (ControlCmd → PWM mapping) ═══\n");
    test_pwm_throttle_full_forward();
    test_pwm_throttle_full_reverse();
    test_pwm_brake_full();
    test_pwm_brake_overrides_throttle();
    test_pwm_e_stop_overrides_all();
    test_pwm_steering_max_left();
    test_pwm_steering_max_right();
    test_pwm_steering_clamp();
    test_pwm_zero_cmd_is_neutral();
    test_pwm_custom_scale();

    printf("\n═══ Sensor Model Weather Attenuation ═══\n");
    test_weather_attenuation_clear();
    test_weather_attenuation_fog();
    test_weather_attenuation_rain_floor();
    test_weather_attenuation_dense_fog();
    test_camera_degradation_clear_day();
    test_camera_degradation_night_fog();
    test_camera_degradation_dusk_glare();
    test_camera_degradation_monotonic_and_floor();

    printf("\n═══ Safety Control Dynamic Arbiter ═══\n");
    test_arbiter_no_model();
    test_arbiter_degraded_fallback();
    test_arbiter_model_within_envelope();
    test_arbiter_steer_reject();
    test_arbiter_brake_priority();
    test_arbiter_conf_gate();
    test_arbiter_nonfinite_fail_closed();
    test_rule_stale_and_degrade_limit();
    test_arbiter_r2_range_and_light_brake();
    test_timeout_watchdog_latch_r2();
    test_automation_stop_latch_r2();
    test_safety_r3_tor_shape_grace_conf();
    test_safety_r4_shape_grace_brake_range();
    test_safety_r5_vstate_fields_writer();
    test_safety_r7_init_rollback_unsubscribe();
    test_safety_r8_failed_subscribe_route_bridge();
    test_safety_r9_route_reservation();
    test_safety_r10_topic_identity_domain();
    test_safety_r6_manual_downstream();
    test_pwm_nonfinite_fail_closed();

    printf("\n═══ Trajectory Swept Collision Check (W3) ═══\n");
    test_swept_catches_thin_obstacle_between_samples();
    test_swept_ignores_side_obstacle();
    test_swept_degenerate_and_empty();
    test_swept_counts_all_segments();

    printf("\n═══ Perception Point Cloud Consumption ═══\n");
    test_perception_points_basic();
    test_perception_points_rejects_nonfinite();
    test_perception_points_range_filter();
    test_perception_points_capacity_contract();
    test_perception_points_max_out();
    test_perception_contract_exit_decision();
    test_perception_contract_freshness_health();
    test_perception_cloud_stats_bad_frame();
    test_perception_contract_r2();
    test_perception_contract_r4();
    test_perception_contract_r6();
    test_perception_clusters_timestamp_backfill();
    test_perception_clusters_null_and_noise();
    test_perception_clusters_type_and_geometry();
    test_perception_lane_id_oneway_side_offset();
    test_perception_clusters_lane_id();
    test_perception_ground_remove_none_rationale();
    test_cluster_fragments_merged_into_one();
    test_cluster_fragments_do_not_cross_lanes();
    test_cluster_fragments_dimensional_guard();

    printf("\n═══ Lane Match M3 helpers (D2-04 10-field contract) ═══\n");
    test_compute_lane_match_curvature_straight_zero();
    test_compute_lane_match_curvature_left_turn_positive();
    test_compute_lane_match_synthesize_and_zero_path();
    test_compute_lane_match_left_right_neighbors();
    test_compute_lane_match_failure_path_zeros();
    test_flowsim_lm_hold_lane_id();
    test_d2_03_lanelet_real_ids();

    printf("\n═══ obs_lane_match_hint (D2-07 phase 2 — fusion lane hint) ═══\n");
    test_compute_hint_same_lane();
    test_compute_hint_adjacent_lane();
    test_compute_hint_far_lane();
    test_compute_hint_invalid_lane_match();
    test_compute_hint_stale_cache();
    test_compute_hint_no_lane_assignment();
    test_compute_hint_with_llt_offset();
    test_lane_hint_cache_freshness();
    test_lane_hint_apply_hint_batch();

    printf("\n═══ planning TTC follow lead 候选 (D2-06) ═══\n");
    test_ttc_select_hint_strict();
    test_ttc_select_no_hint_fallback();
    test_ttc_select_lat_gate();
    test_ttc_select_relv_gate();
    test_ttc_select_lane_relative_rejects_adjacent();
    test_ttc_select_lane_relative_keeps_far_lead();

    printf("\n═══ traffic_density auto-spawn (D3-2) ═══\n");
    test_traffic_density_spacing_from_density();
    test_traffic_density_seg_spawn_count();
    test_traffic_density_compute_s_local();
    test_traffic_density_lane_slot();
    test_traffic_density_window_scale();
    test_traffic_density_scaled_spawn_count();

    printf("\n═══ LiDAR Observation Model (3D scan / capacity guard) ═══\n");
    test_lidar_scan_azimuth_fov_bounds();
    test_lidar_scan_range_limit();
    test_lidar_scan_capacity_guard();
    test_lidar_scan_deterministic();
    test_lidar_scan_z_axis();
    test_lidar_scan_detectable_range();
    test_lidar_scan_plan_sanitize();
    test_lidar_scan_height_and_range_contract();

    printf("\n═══ M2: 64-Slot Hungarian Tracker & ST-Graph Cut-in Occupancy ═══\n");
    test_hungarian_competition_matrix();
    test_hungarian_64_targets_full_capacity();
    test_st_graph_cutin_t_enter_occupancy();
    test_st_graph_stop_comfort_braking_profile();
    test_sensor_model_lidar_weather_degradation();
    test_dbscan_96_clusters_and_sign_enum();

    printf("\n═══════════════════════════════════\n");
    printf("  Total: %d  ✅ Passed: %d  ❌ Failed: %d\n",
           g_passed + g_failed, g_passed, g_failed);
    printf("═══════════════════════════════════\n\n");

    return g_failed > 0 ? 1 : 0;
}
