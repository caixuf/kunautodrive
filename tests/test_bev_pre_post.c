/* test_bev_pre_post.c — BEV 前/后处理单元测试（纯算法，无 transport/param 依赖）
 *
 * 覆盖（镜像 bev_pre.c / bev_post.c 的不变量）：
 *   1. 前处理：车体正前方 20m 的障碍物 → BEV ch0=1、ch1(速度)>0、ch2 类型先验
 *   2. 前处理：坐标旋转——世界系正前方障碍物，在 ego 朝 +y（北）时应落在网格前向行
 *   3. 前处理：图外障碍物被丢弃（缓冲区外）
 *   4. 前处理：NCHW 布局、输出尺寸 = channels*H*W
 *   5. 后处理：det → ObstacleList 字段映射、type+1、lane_id 推导
 *   6. 后处理：越界 det（>128）被截断
 */
/* ⑪: assert 在 Release(-DNDEBUG) 下空转，验收断言必须用自研 CHECK。 */
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bev_pre.h"
#include "perception_contract.h"
#include "bev_post.h"
#include "bev_cnn_native.h"
#include "bev_onnx_backend.h"
#include "adas_msgs_gen.h"

static void test_pre_basic(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.h = cfg.w = 8;
    cfg.range_x = 16.0;        /* 前后各 16m */
    cfg.range_y_half = 8.0;    /* 左右各 8m */

    float feat[8 * 8 * 8]; /* 4ch * 8 * 8 充裕 */
    /* ego 朝 +x（东），正前方 (20,0) 世界 → 车体 x=20 超出 range_x=16 → 图外 */
    BevPreObs obs[] = { {20.0, 0.0, 5.0, 0.0, BEV_OBJ_VEHICLE} };
    size_t n = bev_pre_rasterize(&cfg, 0, 0, 0.0, obs, 1, feat);
    CHECK(n == (size_t)(cfg.channels * cfg.h * cfg.w));

    (void)n;
    /* 前向 10m → x_body=10 ∈ [0,16) → 对应 ix=floor((10+16)/4)=6，iy=floor((8-0)/2)=4 */
    BevPreObs obs2[] = { {10.0, 0.0, 5.0, 0.0, BEV_OBJ_VEHICLE} };
    bev_pre_rasterize(&cfg, 0, 0, 0.0, obs2, 1, feat);
    size_t i_occ = ((0 * 8 + 4) * 8 + 6);    /* ch0,row=4,col=6 */
    CHECK(fabsf(feat[i_occ] - 1.0f) < 1e-4);
    /* 速度 5/30 ≈ 0.167 */
    size_t i_v = ((1 * 8 + 4) * 8 + 6);
    CHECK(fabsf(feat[i_v] - 5.0f / 30.0f) < 0.02);
    /* 类型先验 0.9 */
    size_t i_t = ((2 * 8 + 4) * 8 + 6);
    CHECK(fabsf(feat[i_t] - 0.9f) < 1e-4);

    printf("PASS test_pre_basic (occ=%f v=%f type=%f)\n", feat[i_occ], feat[i_v], feat[i_t]);
}

static void test_pre_rotation(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.h = cfg.w = 8;
    cfg.range_x = 16.0;
    cfg.range_y_half = 8.0;

    float feat[8 * 8 * 8];
    /* ego 朝 +y（北, heading=+π/2）。世界系正前方 (0,+10) → 车体前向 = 北向。
     * 数学上 xb=10、yb=0，应与 test_pre_basic 的朝东前方 10m 落在同一格 (row=4,col=6)。
     * 回归：libm 的 cos(π/2)≠0 曾把 yb 推到格线开侧，floor 后 iy=3，本断言失败。 */
    BevPreObs obs[] = { {0.0, 10.0, 0.0, 5.0, BEV_OBJ_VEHICLE} };
    bev_pre_rasterize(&cfg, 0, 0, M_PI / 2.0, obs, 1, feat);
    size_t i_occ = ((0 * 8 + 4) * 8 + 6);
    (void)i_occ;
    CHECK(fabsf(feat[i_occ] - 1.0f) < 1e-4);
    printf("PASS test_pre_rotation\n");
}

static void test_pre_outside(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.h = cfg.w = 8;
    cfg.range_x = 16.0;
    cfg.range_y_half = 8.0;

    float feat[8 * 8 * 8];
    memset(feat, 0, sizeof(feat));
    BevPreObs obs[] = { {50.0, 50.0, 0.0, 0.0, BEV_OBJ_VEHICLE} }; /* 图外 */
    bev_pre_rasterize(&cfg, 0, 0, 0.0, obs, 1, feat);
    for (size_t i = 0; i < sizeof(feat) / sizeof(feat[0]); ++i)
        CHECK(fabsf(feat[i]) < 1e-6);
    printf("PASS test_pre_outside\n");
}

static void test_post_mapping(void) {
    ObstacleList ol;
    memset(&ol, 0, sizeof(ol));
    BevPostDet dets[] = {
        { 10.0f, 0.0f, 5.0f, 0.0f, 2.0f, 4.6f, 0, 0.9f,  0.0f, 0.2f, 1.6f, 0.35f },  /* 车, 世界y=0 → lane index */
        { 5.0f, 2.0f, 1.0f, 0.0f, 0.5f, 0.4f, 1, 0.8f, -3.5f, -9.0f, 1.7f, -0.5f }, /* 行人, 下层z=-9, 世界y=-3.5 */
    };
    int n = bev_post_to_obstacle_list(&ol, dets, 2, 42, 2, 3.5, 0);
    CHECK(n == 2);
    CHECK(ol.count == 2);
    CHECK(ol.frame_id == 42);
    CHECK(fabsf(ol.obstacles[0].x - 10.0f) < 1e-4);
    CHECK(fabsf(ol.obstacles[0].y - 0.0f) < 1e-4);
    CHECK(fabsf(ol.obstacles[0].z - 0.2f) < 1e-4);
    CHECK(fabsf(ol.obstacles[0].height - 1.6f) < 1e-4);
    CHECK(fabsf(ol.obstacles[0].heading - 0.35f) < 1e-4);
    CHECK(ol.obstacles[0].type == OBJ_TYPE_VEHICLE);
    CHECK(ol.obstacles[0].confidence == 0.9f);
    CHECK(fabsf(ol.obstacles[0].length - 4.6f) < 1e-4);
    CHECK(ol.obstacles[1].type == OBJ_TYPE_PEDESTRIAN);
    CHECK(fabsf(ol.obstacles[1].z - (-9.0f)) < 1e-4);
    CHECK(fabsf(ol.obstacles[1].height - 1.7f) < 1e-4);
    CHECK(fabsf(ol.obstacles[1].heading - (-0.5f)) < 1e-4);
    /* lane_id: world_y=0, 2 车道宽3.5 → offset=0+(1)*0.5=0.5 → idx=1 */
    CHECK(ol.obstacles[0].lane_id == 1);
    /* world_y=-3.5 → offset=(3.5)/3.5+0.5=1.5 → idx=1 */
    CHECK(ol.obstacles[1].lane_id == 1);
    printf("PASS test_post_mapping (objs=%d lane0=%d lane1=%d)\n", n, ol.obstacles[0].lane_id, ol.obstacles[1].lane_id);
}

static void test_post_lane_oneway(void) {
    /* 单向 4 车道：车道中心 -1.75/-5.25/-8.75/-12.25（最内侧 idx0）。
     * 旧公式会把 -1.75 算成 lane 2、-5.25 算成 lane 3。 */
    ObstacleList ol;
    memset(&ol, 0, sizeof(ol));
    BevPostDet dets[] = {
        { 10.0f, 0.0f, 5.0f, 0.0f, 2.0f, 4.6f, 0, 0.9f, -1.75f, 0.0f, 1.5f, 0.0f },
        { 10.0f, 0.0f, 5.0f, 0.0f, 2.0f, 4.6f, 0, 0.9f, -5.25f, 0.0f, 1.5f, 0.0f },
    };
    int n = bev_post_to_obstacle_list(&ol, dets, 2, 43, 4, 3.5, 1);
    CHECK(n == 2);
    CHECK(ol.obstacles[0].lane_id == 0);  /* y=-1.75，含 side_offset */
    CHECK(ol.obstacles[1].lane_id == 1);  /* y=-5.25 */
    printf("PASS test_post_lane_oneway (n=%d lane0=%d lane1=%d)\n", n,
           ol.obstacles[0].lane_id, ol.obstacles[1].lane_id);
}

static void test_post_truncate(void) {
    ObstacleList ol;
    memset(&ol, 0, sizeof(ol));
    BevPostDet dets[200];
    memset(dets, 0, sizeof(dets));
    for (int i = 0; i < 200; ++i) {
        dets[i].x = (float)i; dets[i].y = 0; dets[i].vx = 0; dets[i].vy = 0;
        dets[i].width = 2; dets[i].length = 4.6; dets[i].type = 0;
        dets[i].confidence = 0.5f; dets[i].world_y = 0.0f;
    }
    int n = bev_post_to_obstacle_list(&ol, dets, 200, 1, 2, 3.5, 0);
    CHECK(n == BEV_POST_MAX_DET);   /* 截断到 128 */
    CHECK(ol.count == BEV_POST_MAX_DET);
    /* R13 截断显形：旧入口置 TRUNCATED 位、ex 版回填数 */
    CHECK((ol.degraded & PERCEPTION_DEGRADED_TRUNCATED) != 0);
    uint32_t truncated = 0;
    memset(&ol, 0, sizeof(ol));
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 200, 1, 2, 3.5, 0,
                                       &truncated) == BEV_POST_MAX_DET);
    CHECK(truncated == 72);
    truncated = 99;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 3, 1, 2, 3.5, 0,
                                       &truncated) == 3);
    CHECK(truncated == 0);
    /* R14 超容量毒 det 不被截断吞掉：第 129 位 vx=1e30
     * 整帧 -1 且 count 清零，修复后 129 合法恢复截断。 */
    dets[128].vx = 1.0e30f;
    truncated = 99;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 129, 1, 2, 3.5, 0,
                                       &truncated) == -1);
    CHECK(ol.count == 0);
    CHECK(truncated == 0);
    dets[128].vx = 0.0f;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 129, 1, 2, 3.5, 0,
                                       &truncated) == BEV_POST_MAX_DET);
    CHECK(truncated == 1);
    /* R16 det 内部 type 枚举域：99/-1 与超容量行 type
     * 超域整帧 -1（旧 default 映射 UNKNOWN 静默放行），
     * 修复后恢复；槽位复用 hint 残留显式清零。 */
    dets[0].type = 99;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 3, 1, 2, 3.5, 0,
                                       &truncated) == -1);
    CHECK(ol.count == 0);
    dets[0].type = -1;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 3, 1, 2, 3.5, 0,
                                       &truncated) == -1);
    dets[0].type = 3;
    dets[128].type = 4;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 129, 1, 2, 3.5, 0,
                                       &truncated) == -1);
    dets[128].type = 0;
    ol.obstacles[0].obs_lane_match_hint = 127;
    CHECK(bev_post_to_obstacle_list_ex(&ol, dets, 3, 1, 2, 3.5, 0,
                                       &truncated) == 3);
    CHECK(ol.obstacles[0].type == OBJ_TYPE_CONSTRUCTION);
    CHECK(ol.obstacles[0].obs_lane_match_hint == 0);
    printf("PASS test_post_truncate (%d)\n", n);
}

static void test_pre_asymmetric(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.w = 16;  /* 宽 = 16 (前向网格数) */
    cfg.h = 8;   /* 高 = 8 (横向网格数) */
    cfg.range_x = 32.0;       /* 前后 32m -> res_x = 64/16 = 4m/格 */
    cfg.range_y_half = 8.0;   /* 左右各 8m -> res_y = 16/8 = 2m/格 */

    float feat[4 * 8 * 16];
    /* 前方 10m，左侧 2m: xb=10 -> c = floor((10+32)/4) = 10, yb=2 -> r = floor((8-2)/2) = 3 */
    BevPreObs obs[] = { {10.0, 2.0, 0.0, 0.0, BEV_OBJ_VEHICLE} };
    bev_pre_rasterize(&cfg, 0, 0, 0.0, obs, 1, feat);
    size_t i_occ = ((0 * 8 + 3) * 16 + 10);
    CHECK(fabsf(feat[i_occ] - 1.0f) < 1e-4);
    printf("PASS test_pre_asymmetric (w=16,h=8 idx=%zu)\n", i_occ);
}

static void test_pre_sensors(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6;

    float feat[6 * 88 * 88];
    BevSensorPoint pts[] = {
        { 10.0f,  0.0f, 0.0f, 0.8f },
        { 10.0f,  0.0f, 0.2f, 0.9f },
        { 10.0f,  0.0f, -0.1f, 0.7f },
        { 10.0f,  0.0f, 0.0f, 0.85f }, /* 4 points -> occ = 1.0 */
        { -20.0f, 5.0f, 0.0f, 0.5f }   /* 后方点 -> no cam_vis */
    };

    BevSensorInput sin;
    sin.points = pts;
    sin.n_points = 5;
    sin.camera_visibility = 0.9f;
    sin.ego_speed = 15.0f;

    size_t total = bev_pre_rasterize_sensors(&cfg, &sin, feat);
    (void)total;
    CHECK(total == 6 * 88 * 88);

    /* 前方 10m, 0m: c = floor((10 + 60) / (120/88)) = 51, r = floor((20 - 0) / (40/88)) = 44 */
    const double res_x = 120.0 / 88.0;
    const double res_y = 40.0 / 88.0;
    int c1 = (int)floor((10.0 + 60.0) / res_x);
    int r1 = (int)floor((20.0 - 0.0) / res_y);

    size_t idx0 = ((0 * 88 + r1) * 88 + c1);
    CHECK(fabsf(feat[idx0] - 1.0f) < 1e-4);

    size_t idx1 = ((1 * 88 + r1) * 88 + c1);
    (void)idx1;
    CHECK(feat[idx1] > 0.5f);

    size_t idx2 = ((2 * 88 + r1) * 88 + c1);
    CHECK(feat[idx2] > 0.0f);

    size_t idx3 = ((3 * 88 + r1) * 88 + c1);
    CHECK(fabsf(feat[idx3] - 0.5f) < 1e-4); /* 15 / 30 = 0.5 */

    size_t idx5 = ((5 * 88 + r1) * 88 + c1);
    CHECK(feat[idx5] > 0.0f);

    /* 后方点验证：x=-20 < 0，无相机视野 */
    int c2 = (int)floor((-20.0 + 60.0) / res_x);
    int r2 = (int)floor((20.0 - 5.0) / res_y);
    size_t idx2_rear = ((2 * 88 + r2) * 88 + c2);
    (void)idx2_rear;
    CHECK(fabsf(feat[idx2_rear]) < 1e-6);

    printf("PASS test_pre_sensors (occ=%f, cam=%f, spd=%f, smooth=%f)\n",
           feat[idx0], feat[idx2], feat[idx3], feat[idx5]);
}

static void test_cnn_native_inference(void) {
    const char* paths[] = {
        "models/bev_centernet_v1.bin",
        "../models/bev_centernet_v1.bin",
        "../../models/bev_centernet_v1.bin",
        NULL
    };
    const char* found_path = NULL;
    for (int i = 0; paths[i]; ++i) {
        FILE* fp = fopen(paths[i], "rb");
        if (fp) {
            fclose(fp);
            found_path = paths[i];
            break;
        }
    }
    if (!found_path) {
        printf("SKIP test_cnn_native_inference: models/bev_centernet_v1.bin not found\n");
        return;
    }

    BevCnnModel model;
    memset(&model, 0, sizeof(model));
    int rc = bev_cnn_load(&model, found_path);
    (void)rc;
    CHECK(rc == 0);
    CHECK(model.loaded == 1);
    CHECK(model.n_layers == 4);

    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6;

    /* 构造包含 3 个目标的合成传感器点云：
     * 目标 1: 车，x=20m, y=0m
     * 目标 2: 车，x=35m, y=-3.5m
     * 目标 3: 行人，x=12m, y=2.0m */
    BevSensorPoint pts[128];
    int pt_idx = 0;

    /* 目标 1 (x=20, y=0) 表面点簇 */
    for (int i = 0; i < 20; ++i) {
        pts[pt_idx++] = (BevSensorPoint){ 20.0f + (float)(i % 5) * 0.4f - 0.8f,
                                          0.0f + (float)(i / 5) * 0.4f - 0.6f,
                                          0.0f, 0.85f };
    }
    /* 目标 2 (x=35, y=-3.5) 表面点簇 */
    for (int i = 0; i < 20; ++i) {
        pts[pt_idx++] = (BevSensorPoint){ 35.0f + (float)(i % 5) * 0.4f - 0.8f,
                                          -3.5f + (float)(i / 5) * 0.4f - 0.6f,
                                          0.0f, 0.85f };
    }
    /* 目标 3 (x=12, y=2.0) 表面点簇 */
    for (int i = 0; i < 15; ++i) {
        pts[pt_idx++] = (BevSensorPoint){ 12.0f + (float)(i % 3) * 0.2f - 0.2f,
                                          2.0f + (float)(i / 3) * 0.2f - 0.2f,
                                          0.5f, 0.9f };
    }

    BevSensorInput sin;
    sin.points = pts;
    sin.n_points = pt_idx;
    sin.camera_visibility = 1.0f;
    sin.ego_speed = 10.0f;

    float feat[6 * 88 * 88];
    float out_feat[10 * 88 * 88];
    bev_pre_rasterize_sensors(&cfg, &sin, feat);

    /* 预热 1 次以消除 OpenMP 线程池初始化与页面故障耗时 */
    bev_cnn_forward(&model, feat, 6 * 88 * 88, out_feat, 10 * 88 * 88);

    struct timespec ts_start, ts_end;
    clock_gettime(CLOCK_MONOTONIC, &ts_start);

    const int n_runs = 5;
    for (int run = 0; run < n_runs; ++run) {
        rc = bev_cnn_forward(&model, feat, 6 * 88 * 88, out_feat, 10 * 88 * 88);
        CHECK(rc == 0);
    }

    clock_gettime(CLOCK_MONOTONIC, &ts_end);
    double elapsed_ms = ((double)(ts_end.tv_sec - ts_start.tv_sec) * 1000.0 +
                        (double)(ts_end.tv_nsec - ts_start.tv_nsec) / 1000000.0) / n_runs;

    /* ⑪: 功能断言已改 CHECK 在 Release 真生效；延迟是墙钟性能门，
     * 多线并行构建时负载可达 20+，硬门禁只会假红。故默认只报告，
     * BEV_LATENCY_GATE=1 时才硬判（专用性能机/CI perf job 用）。
     * gcov coverage 下同样只报告。 */
#if defined(FLOWENGINE_COVERAGE)
    printf("INFO bev_cnn_forward latency (avg of %d): %.3f ms "
           "(coverage build, wall-clock gate disabled)\n", n_runs, elapsed_ms);
    fflush(stdout);
#else
    double max_latency_ms = 100.0;
#if defined(__SANITIZE_ADDRESS__) || defined(FLOWENGINE_ASAN) || \
    defined(FLOWENGINE_UBSAN) || defined(FLOWENGINE_TSAN) || !defined(NDEBUG)
    max_latency_ms = 1000.0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer) || \
    __has_feature(thread_sanitizer)
    max_latency_ms = 1000.0;
#endif
#endif
    const char* gate_env = getenv("BEV_LATENCY_GATE");
    int gate_on = gate_env && gate_env[0] == '1';
    printf("INFO bev_cnn_forward latency (avg of %d): %.3f ms (gate limit < %.1f ms, gate %s)\n",
           n_runs, elapsed_ms, max_latency_ms, gate_on ? "ON" : "report-only");
    fflush(stdout);
    if (gate_on) CHECK(elapsed_ms < max_latency_ms);
#endif

    BevPostDet dets[BEV_POST_MAX_DET];
    int n_dets = bev_cnn_decode(&model, out_feat, 10 * 88 * 88, &cfg, 0.0, 0.0, dets, BEV_POST_MAX_DET, NULL);
    printf("INFO decoded detections: %d targets\n", n_dets);
    CHECK(n_dets >= 2);

    /* 验证检测坐标精度与 20m/35m/12m 目标的对齐度 */
    int hit_target1 = 0, hit_target2 = 0;
    for (int i = 0; i < n_dets; ++i) {
        printf("  det[%d]: x=%.2f, y=%.2f, type=%d, conf=%.3f, w=%.2f, l=%.2f\n",
               i, dets[i].x, dets[i].y, dets[i].type, dets[i].confidence,
               dets[i].width, dets[i].length);
        if (fabsf(dets[i].x - 20.0f) < 1.5f && fabsf(dets[i].y - 0.0f) < 1.5f) {
            hit_target1 = 1;
        }
        if (fabsf(dets[i].x - 35.0f) < 2.0f && fabsf(dets[i].y - (-3.5f)) < 1.5f) {
            hit_target2 = 1;
        }
    }
    CHECK(hit_target1 && hit_target2);
    (void)hit_target1;
    (void)hit_target2;

    /* OpenMP 并行正确性：按 oc 切分、每 oc 归约顺序不变，
     * 1 线程与多线程输出必须逐位一致（memcmp），不许用容差
     * 掩盖竞态/调度相关漂移。串行构建（Windows/无 OpenMP）
     * setter(4) 生效恒 1，断言按生效值写、两口径都成立；
     * 并行真生效另由 omp_threads 日志 + 延迟实测证明。 */
    {
        static float out_serial[10 * 88 * 88];
        int orig_threads = bev_cnn_omp_max_threads();
        CHECK(orig_threads >= 1);
        CHECK(bev_cnn_set_omp_threads(0) == -1);
        CHECK(bev_cnn_set_omp_threads(1) == 1);
        CHECK(bev_cnn_forward(&model, feat, 6 * 88 * 88,
                              out_feat, 10 * 88 * 88) == 0);
        memcpy(out_serial, out_feat, sizeof(out_serial));
        int eff_threads = bev_cnn_set_omp_threads(4);
        CHECK(eff_threads >= 1 && eff_threads <= 4);
        CHECK(bev_cnn_omp_max_threads() == eff_threads);
        CHECK(bev_cnn_forward(&model, feat, 6 * 88 * 88,
                              out_feat, 10 * 88 * 88) == 0);
        CHECK(memcmp(out_serial, out_feat, sizeof(out_serial)) == 0);
        printf("INFO bev omp threads orig=%d set4_eff=%d "
               "1-vs-multi bitwise identical\n",
               orig_threads, eff_threads);
        bev_cnn_set_omp_threads(orig_threads);
    }

    bev_cnn_free(&model);
    printf("PASS test_cnn_native_inference (latency=%.3fms, hits=%d)\n", elapsed_ms, n_dets);
}

/* ⑪ R10 模型契约负例：截断/错形状/NaN 权重/尾随字节/
 * 坏 version/层链断裂各一，load 期拒绝；好模型与 precfg
 * 对账通过、precfg 不对账拒绝。合成小模型写临时文件，
 * 不依赖仓内真模型（真模型由 test_cnn_native_inference 守）。 */
static int write_test_model(const char* path, uint32_t version,
                            uint32_t in_c, uint32_t out_c,
                            uint32_t layer2_in, float w0,
                            int trailing, int truncate) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return -1;
    uint32_t hdr[9] = { BEV_CNN_MAGIC, version, 2, in_c, 4, 4,
                        out_c, 4, 4 };
    fwrite(hdr, sizeof(uint32_t), 9, fp);
    /* layer0: in_c -> 8, 3x3 pad1 relu */
    uint32_t l0[6] = { in_c, 8, 3, 1, 1, 1 };
    fwrite(l0, sizeof(uint32_t), 6, fp);
    for (uint32_t i = 0; i < 8 * in_c * 9; ++i) {
        float w = (i == 0) ? w0 : 0.01f;
        fwrite(&w, sizeof(float), 1, fp);
    }
    for (int i = 0; i < 8; ++i) { float b = 0.0f; fwrite(&b, 4, 1, fp); }
    /* layer1: layer2_in -> out_c, 1x1 sigmoid head */
    uint32_t l1[6] = { layer2_in, out_c, 1, 0, 1, 2 };
    fwrite(l1, sizeof(uint32_t), 6, fp);
    for (uint32_t i = 0; i < out_c * layer2_in; ++i) {
        float w = 0.01f; fwrite(&w, sizeof(float), 1, fp);
    }
    for (uint32_t i = 0; i < out_c; ++i) {
        float b = 0.0f; fwrite(&b, sizeof(float), 1, fp);
    }
    if (trailing) fputc(0xAB, fp);
    fclose(fp);
    if (truncate) {
        /* 截掉末尾 8 字节（bias 不完整），纯 C 重写不靠外部命令 */
        FILE* in = fopen(path, "rb");
        if (!in) return -1;
        fseek(in, 0, SEEK_END);
        long n = ftell(in);
        fseek(in, 0, SEEK_SET);
        char* buf = (char*)malloc((size_t)n);
        if (!buf || fread(buf, 1, (size_t)n, in) != (size_t)n) {
            free(buf); fclose(in); return -1;
        }
        fclose(in);
        FILE* out = fopen(path, "wb");
        if (!out) { free(buf); return -1; }
        fwrite(buf, 1, (size_t)(n - 8), out);
        fclose(out);
        free(buf);
    }
    return 0;
}

static void test_model_contract_r10(void) {
    const char* path = "/tmp/kun11_test_model.bin";
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6; cfg.h = 4; cfg.w = 4;
    BevCnnModel model;
    const char* reason = NULL;

    /* 好模型：load + precfg 对账通过 */
    CHECK(write_test_model(path, 1, 6, 10, 8, 0.01f, 0, 0) == 0);
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    CHECK(model.loaded == 1);
    CHECK(bev_cnn_model_contract_ok(&model, &cfg, &reason) == 1);
    /* precfg 不对账（channels=4 真值栅格喂 6 通道模型）拒绝 */
    cfg.channels = 4;
    CHECK(bev_cnn_model_contract_ok(&model, &cfg, &reason) == 0);
    CHECK(reason != NULL);
    cfg.channels = 6; cfg.h = 88; cfg.w = 88;
    CHECK(bev_cnn_model_contract_ok(&model, &cfg, &reason) == 0);
    cfg.h = 4; cfg.w = 4;
    bev_cnn_free(&model);
    CHECK(model.loaded == 0);

    /* 四形态 load 期拒绝且 model 清零（拒绝后仍可 load 好模型） */
    struct { uint32_t ver, in_c, out_c, l2in; float w0;
             int trailing, truncate; const char* name; } bad[] = {
        { 2, 6, 10, 8, 0.01f, 0, 0, "bad version" },
        { 1, 6, 10, 8, NAN,   0, 0, "NaN weight" },
        { 1, 6, 10, 8, INFINITY, 0, 0, "Inf weight" },
        { 1, 6, 10, 8, 0.01f, 1, 0, "trailing byte" },
        { 1, 6, 10, 8, 0.01f, 0, 1, "truncated" },
        { 1, 6, 10, 7, 0.01f, 0, 0, "layer chain break" },
        { 1, 6, 9,  8, 0.01f, 0, 0, "out_c != decode head (precfg)" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        CHECK(write_test_model(path, bad[i].ver, bad[i].in_c,
                               bad[i].out_c, bad[i].l2in, bad[i].w0,
                               bad[i].trailing, bad[i].truncate) == 0);
        memset(&model, 0, sizeof(model));
        int rc = bev_cnn_load(&model, path);
        if (bad[i].out_c == 9) {
            /* 内在合规可 load，precfg 对账拒绝（decode 读 10 通道） */
            CHECK(rc == 0);
            CHECK(bev_cnn_model_contract_ok(&model, &cfg, &reason) == 0);
        } else {
            CHECK(rc == -1);
            CHECK(model.loaded == 0);
        }
        bev_cnn_free(&model);
        printf("INFO model contract rejects: %s\n", bad[i].name);
    }
    /* 拒绝后好模型仍可 load（系统仍可用） */
    CHECK(write_test_model(path, 1, 6, 10, 8, 0.01f, 0, 0) == 0);
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    bev_cnn_free(&model);
    remove(path);

    /* ONNX desc 契约纯函数：好形态通过，错形状/多输出拒绝 */
    BevOnnxBackend b;
    memset(&b, 0, sizeof(b));
    b.loaded = 1; b.n_in = 1; b.n_out = 1;
    b.in_desc[0].rank = 4;
    b.in_desc[0].shape[0] = -1; b.in_desc[0].shape[1] = 6;
    b.in_desc[0].shape[2] = 4;  b.in_desc[0].shape[3] = 4;
    b.in_desc[0].elems = 6 * 4 * 4;
    b.in_desc[0].elem_type = BEV_ONNX_ELEM_FLOAT;
    b.out_desc[0].rank = 4;
    b.out_desc[0].shape[0] = 1; b.out_desc[0].shape[1] = 1;
    b.out_desc[0].shape[2] = 4; b.out_desc[0].shape[3] = 4;
    b.out_desc[0].elems = 4 * 4;
    b.out_desc[0].elem_type = BEV_ONNX_ELEM_FLOAT;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 1);
    CHECK(bev_onnx_bev_contract_ok(&b, 4, 4, 4, &reason) == 0);
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 88, 88, &reason) == 0);
    b.n_out = 2;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    b.n_out = 1; b.out_desc[0].shape[1] = 10;
    b.out_desc[0].elems = 10 * 4 * 4;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    printf("PASS test_model_contract_r10\n");
}


/* ⑪ R11 负例：forward 缓冲容量/别名/中间缓冲、输出有限性门、
 * decode -1 与确证空区分、ONNX 批维只认 -1。 */
static void test_forward_capacity_finiteness_r11(void) {
    const char* path = "/tmp/kun11_test_model_r11.bin";
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6; cfg.h = 4; cfg.w = 4;
    CHECK(write_test_model(path, 1, 6, 10, 8, 0.01f, 0, 0) == 0);
    BevCnnModel model;
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    float feat[6 * 4 * 4] = {0};
    float out[10 * 4 * 4] = {0};
    for (size_t i = 0; i < sizeof(feat) / sizeof(feat[0]); ++i)
        feat[i] = 0.5f;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == 0);
    /* 容量不足在读缓冲前拒绝 */
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4 - 1,
                          out, 10 * 4 * 4) == -1);
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4 - 1) == -1);
    /* 入/出别名拒绝（边读边写自毁输入） */
    float alias[10 * 4 * 4] = {0};
    CHECK(bev_cnn_forward(&model, alias, 10 * 4 * 4,
                          alias, 10 * 4 * 4) == -1);
    /* 中间缓冲缩水（手工拼/损坏 model）拒绝，恢复后可用 */
    const size_t saved_buf = model.buf_elems;
    model.buf_elems = 8 * 4 * 4 - 1;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == -1);
    model.buf_elems = saved_buf;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == 0);
    /* 输入 NaN/Inf 整段拒绝 */
    feat[0] = NAN;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == -1);
    feat[0] = INFINITY;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == -1);
    feat[0] = 0.5f;
    /* 有限大权重溢出：权重全有限过 load，输出 Inf/NaN
     * 被有限性门拒绝，不发确证空帧。 */
    for (size_t i = 0; i < (size_t)(8 * 6 * 9); ++i)
        model.layers[0].weights[i] = 3.0e38f;
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == -1);
    bev_cnn_free(&model);
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    CHECK(bev_cnn_forward(&model, feat, 6 * 4 * 4,
                          out, 10 * 4 * 4) == 0);

    /* decode：确证空 0 与失败 -1 可区分 */
    BevPostDet dets[BEV_POST_MAX_DET];
    memset(out, 0, sizeof(out));
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == 0);
    out[0] = NAN;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[0] = INFINITY;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[0] = 0.0f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4 - 1, &cfg, 0.0,
                         0.0, dets, BEV_POST_MAX_DET, NULL) == -1);
    /* 峰值置信度 >1 钳 [0,1]；回归头 NaN 整帧 -1 */
    out[(0 * 4 + 1) * 4 + 1] = 2.0f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == 1);
    CHECK(dets[0].confidence == 1.0f);
    out[(8 * 4 + 1) * 4 + 1] = NAN;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    bev_cnn_free(&model);
    remove(path);

    /* ONNX 批维：只认 1/-1，-2/2 损坏 desc 拒绝 */
    BevOnnxBackend b;
    memset(&b, 0, sizeof(b));
    b.loaded = 1; b.n_in = 1; b.n_out = 1;
    b.in_desc[0].rank = 4;
    b.in_desc[0].shape[0] = -1; b.in_desc[0].shape[1] = 6;
    b.in_desc[0].shape[2] = 4;  b.in_desc[0].shape[3] = 4;
    b.in_desc[0].elems = 6 * 4 * 4;
    b.in_desc[0].elem_type = BEV_ONNX_ELEM_FLOAT;
    b.out_desc[0].rank = 4;
    b.out_desc[0].shape[0] = -1; b.out_desc[0].shape[1] = 1;
    b.out_desc[0].shape[2] = 4;  b.out_desc[0].shape[3] = 4;
    b.out_desc[0].elems = 4 * 4;
    b.out_desc[0].elem_type = BEV_ONNX_ELEM_FLOAT;
    const char* reason = NULL;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 1);
    b.in_desc[0].shape[0] = -2;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    b.in_desc[0].shape[0] = 2;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    b.in_desc[0].shape[0] = 1;
    b.out_desc[0].shape[0] = -2;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    b.out_desc[0].shape[0] = 0;
    CHECK(bev_onnx_bev_contract_ok(&b, 6, 4, 4, &reason) == 0);
    printf("PASS test_forward_capacity_finiteness_r11\n");
}

/* ⑪ R12 负例：decode 值域/range 量级/bev_post 出口门。
 * 有限极大毛值不钳成貌似合理假目标，整帧 -1。 */
static void test_decode_domain_r12(void) {
    const char* path = "/tmp/kun11_test_model_r12.bin";
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6; cfg.h = 4; cfg.w = 4;
    CHECK(write_test_model(path, 1, 6, 10, 8, 0.01f, 0, 0) == 0);
    BevCnnModel model;
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    float out[10 * 4 * 4] = {0};
    BevPostDet dets[BEV_POST_MAX_DET];
    out[(0 * 4 + 1) * 4 + 1] = 0.9f;   /* 峰值 */
    out[(6 * 4 + 1) * 4 + 1] = 2.0f;   /* w */
    out[(7 * 4 + 1) * 4 + 1] = 4.6f;   /* l */
    out[(8 * 4 + 1) * 4 + 1] = 80.0f;  /* vx 域界 */
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == 1);
    CHECK(dets[0].vx == 80.0f);
    out[(8 * 4 + 1) * 4 + 1] = 1.0e30f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[(8 * 4 + 1) * 4 + 1] = 0.0f;
    out[(9 * 4 + 1) * 4 + 1] = -80.1f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[(9 * 4 + 1) * 4 + 1] = 0.0f;
    out[(0 * 4 + 1) * 4 + 1] = 1.0e30f;  /* 置信度毛值 */
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[(0 * 4 + 1) * 4 + 1] = 0.9f;
    out[(4 * 4 + 1) * 4 + 1] = 100.0f;   /* dx 毛值 */
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[(4 * 4 + 1) * 4 + 1] = 0.0f;
    out[(6 * 4 + 1) * 4 + 1] = 1.0e30f;  /* w 毛值 */
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    out[(6 * 4 + 1) * 4 + 1] = 2.0f;
    /* range 量级：极大/极小拒绝，域界 1000 通过（确证空/峰） */
    BevPreConfig bad = cfg; bad.range_x = 1.0e308;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &bad, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    bad = cfg; bad.range_y_half = 1.0e-9;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &bad, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    bad = cfg; bad.range_x = 1000.0; bad.range_y_half = 0.5;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &bad, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, NULL) == 1);
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 1.0e30,
                         dets, BEV_POST_MAX_DET, NULL) == -1);
    bev_cnn_free(&model);
    remove(path);

    /* bev_post 出口门：超域 det 整帧 -1 且 count 清零，
     * 域内 det 恢复可用；负计数/lane 几何损坏拒绝。 */
    ObstacleList ol;
    BevPostDet good = { 10.0f, 0.0f, 5.0f, 0.0f, 2.0f, 4.6f,
                        0, 0.9f, 0.0f, 0.0f, 1.5f, 0.0f };
    memset(&ol, 0, sizeof(ol));
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, 3.5, 0) == 1);
    BevPostDet poison = good; poison.vx = 1.0e30f;
    CHECK(bev_post_to_obstacle_list(&ol, &poison, 1, 7, 2, 3.5, 0) == -1);
    CHECK(ol.count == 0);
    poison = good; poison.x = NAN;
    CHECK(bev_post_to_obstacle_list(&ol, &poison, 1, 7, 2, 3.5, 0) == -1);
    poison = good; poison.confidence = 2.0f;
    CHECK(bev_post_to_obstacle_list(&ol, &poison, 1, 7, 2, 3.5, 0) == -1);
    poison = good; poison.width = -1.0f;
    CHECK(bev_post_to_obstacle_list(&ol, &poison, 1, 7, 2, 3.5, 0) == -1);
    CHECK(bev_post_to_obstacle_list(&ol, &good, -1, 7, 2, 3.5, 0) == -1);
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, NAN, 0) == -1);
    /* R17 road_oneway 只认 0/1，与 clusters geo_ok 同口径 */
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, 3.5, 99) == -1);
    CHECK(ol.count == 0);
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, 3.5, -1) == -1);
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, 3.5, 1) == 1);
    CHECK(bev_post_to_obstacle_list(&ol, &good, 1, 7, 2, 3.5, 0) == 1);
    printf("PASS test_decode_domain_r12\n");
}

/* ⑪ R13 负例：热图毛值整段扫描 + decode 截断显形。
 * 非峰极大/极负整图/超容量峰值计数，域界恢复可用。 */
static void test_heatmap_raw_truncate_r13(void) {
    const char* path = "/tmp/kun11_test_model_r13.bin";
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);
    cfg.channels = 6; cfg.h = 4; cfg.w = 4;
    CHECK(write_test_model(path, 1, 6, 10, 8, 0.01f, 0, 0) == 0);
    BevCnnModel model;
    memset(&model, 0, sizeof(model));
    CHECK(bev_cnn_load(&model, path) == 0);
    float out[10 * 4 * 4] = {0};
    BevPostDet dets[BEV_POST_MAX_DET];
    uint32_t truncated = 99;
    out[(0 * 4 + 1) * 4 + 1] = 0.9f;
    out[(6 * 4 + 1) * 4 + 1] = 2.0f;
    out[(7 * 4 + 1) * 4 + 1] = 4.6f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == 1);
    CHECK(truncated == 0);
    /* 非峰极大值（另一类通道角落）整段扫描拒绝 */
    out[(1 * 4 + 0) * 4 + 0] = 1.0e30f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == -1);
    out[(1 * 4 + 0) * 4 + 0] = -1.0e30f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == -1);
    out[(1 * 4 + 0) * 4 + 0] = 0.0f;
    /* 毛值域界 10 通过钳 1，10.1 拒绝 */
    out[(0 * 4 + 1) * 4 + 1] = 10.0f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == 1);
    CHECK(dets[0].confidence == 1.0f);
    out[(0 * 4 + 1) * 4 + 1] = 10.1f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == -1);
    out[(0 * 4 + 1) * 4 + 1] = 0.9f;
    /* 第二峰 + max_dets=1：截断计数 1，恢复容量后 2 */
    out[(0 * 4 + 3) * 4 + 3] = 0.8f;
    out[(6 * 4 + 3) * 4 + 3] = 2.0f;
    out[(7 * 4 + 3) * 4 + 3] = 4.6f;
    truncated = 0;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, 1, &truncated) == 1);
    CHECK(truncated == 1);
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, BEV_POST_MAX_DET, &truncated) == 2);
    CHECK(truncated == 0);
    /* 超容量峰值域外仍整帧 -1，不被截断吞掉 */
    out[(8 * 4 + 3) * 4 + 3] = 1.0e30f;
    CHECK(bev_cnn_decode(&model, out, 10 * 4 * 4, &cfg, 0.0, 0.0,
                         dets, 1, &truncated) == -1);
    bev_cnn_free(&model);
    remove(path);
    printf("PASS test_heatmap_raw_truncate_r13\n");
}

/* ⑪ R4 负例：51 量程外有限点 + 49 NaN。R3 口径 valid=51 判发布，
 * 光栅化后空 bev 刷 health；R4 valid 只算网格内 → valid=0 坏帧。 */
static void test_sensor_cloud_stats_r4(void) {
    BevPreConfig cfg;
    bev_pre_config_default(&cfg);  /* range_x=60, range_y_half=20 */
    BevSensorPoint pts[100];
    for (int i = 0; i < 51; i++) {
        pts[i].x = 500.0f; pts[i].y = 0.0f;
        pts[i].z = 0.0f;   pts[i].intensity = 1.0f;
    }
    for (int i = 51; i < 100; i++) {
        pts[i].x = NAN; pts[i].y = 0.0f;
        pts[i].z = 0.0f; pts[i].intensity = 1.0f;
    }
    uint32_t valid = 99, nonfinite = 99, out = 99;
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 0);
    CHECK(nonfinite == 49);
    CHECK(out == 51);
    CHECK(perception_cloud_frame_valid(100, valid, nonfinite, 0) == 0);
    /* 网格内有限点算 valid；huge 有限点是网格外不是 valid */
    pts[0].x = 10.0f;
    pts[1].x = 1e30f;
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 1);
    CHECK(out == 50);
    /* intensity NaN 算 nonfinite；R6 z=1e6 超消费域同账
     * （原口径 z 任意有限算 valid 靠钳制消费，已收口） */
    pts[0].z = 1e6f;
    pts[2].x = 10.0f; pts[2].intensity = NAN;
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 0);
    CHECK(nonfinite == 51);
    /* 全量程外无 NaN = 确证空，有效 */
    for (int i = 0; i < 100; i++) {
        pts[i].x = 500.0f; pts[i].intensity = 1.0f; pts[i].z = 0.0f;
    }
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 0 && nonfinite == 0 && out == 100);
    CHECK(perception_cloud_frame_valid(100, valid, nonfinite, 0) == 1);
    /* ⑪ R5 负例：巨大有限坐标矩形前置判定（原 floor→int 强转 UB，
     * -fsanitize=float-cast-overflow 下 1e30 即报）；边界语义
     * x∈[-60,60)、y∈(-20,20]。 */
    for (int i = 0; i < 100; i++) {
        pts[i].x = 10.0f; pts[i].y = 0.0f;
        pts[i].z = 0.0f;  pts[i].intensity = 1.0f;
    }
    pts[0].x = 1e30f;   /* 巨大有限：网格外，不进强转 */
    pts[1].x = -1e30f;
    pts[2].y = 1e30f;
    pts[3].x = -60.0f;  /* 左闭：valid */
    pts[4].x = 60.0f;   /* 右开：网格外 */
    pts[5].y = 20.0f;   /* 上闭：valid */
    pts[6].y = -20.0f;  /* 下开：网格外 */
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 95);
    CHECK(nonfinite == 0);
    CHECK(out == 5);
    /* R5 intensity 超消费域 [0,1] 按非有限同账，不凑 valid */
    pts[7].intensity = 3e38f;
    pts[8].intensity = -0.5f;
    pts[9].intensity = 255.0f;  /* 0-255 标度不匹配形态 */
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 92);
    CHECK(nonfinite == 3);
    /* R6 z 域边界：60 在域、60.1/-10.1 超域、-10 在域 */
    for (int i = 0; i < 100; i++) {
        pts[i].x = 10.0f; pts[i].y = 0.0f;
        pts[i].z = 0.0f;  pts[i].intensity = 1.0f;
    }
    pts[0].z = PERCEPTION_Z_MAX_M;
    pts[1].z = PERCEPTION_Z_MAX_M + 0.1f;
    pts[2].z = PERCEPTION_Z_MIN_M;
    pts[3].z = PERCEPTION_Z_MIN_M - 0.1f;
    pts[4].z = 1e30f;
    bev_pre_sensor_cloud_stats(&cfg, pts, 100, &valid, &nonfinite, &out);
    CHECK(valid == 97);
    CHECK(nonfinite == 3);
    /* 光栅化直调防御（R6 与 stats 同口径）：超域 intensity/z
     * 整点不消费，occupancy 不冒充 valid。R7：sensor 光栅化
     * 写死 6 通道，cfg 须 channels==6（原测试拿默认 3 通道
     * cfg 调 6 通道写，正是 H1 同族形态）。 */
    {
        BevPreConfig cfg6 = cfg; cfg6.channels = 6;
        BevSensorPoint hot = {10.0f, 0.0f, 0.0f, 3e38f};
        BevSensorInput sin = {&hot, 1, 1.0f, 0.0f};
        static float feat[6 * 128 * 128];
        size_t nf = bev_pre_rasterize_sensors(&cfg6, &sin, feat);
        CHECK(nf > 0);
        float mx = 0.0f;
        for (size_t i = 0; i < nf; i++)
            if (feat[i] > mx) mx = feat[i];
        CHECK(mx == 0.0f);
        BevSensorPoint high = {10.0f, 0.0f, 1e6f, 0.5f};
        sin.points = &high;
        nf = bev_pre_rasterize_sensors(&cfg6, &sin, feat);
        mx = 0.0f;
        for (size_t i = 0; i < nf; i++)
            if (feat[i] > mx) mx = feat[i];
        CHECK(mx == 0.0f);
    }
    /* cfg 非法（range 非正/非有限）全记 nonfinite 坏帧不崩 */
    {
        BevPreConfig bad = cfg; bad.range_x = NAN;
        bev_pre_sensor_cloud_stats(&bad, pts, 100, &valid, &nonfinite, &out);
        CHECK(valid == 0);
        CHECK(nonfinite == 100);
    }
    /* R6 cfg 量程：极端维度/range/channels 判非法不溢出 */
    {
        BevPreConfig bad = cfg; bad.w = INT_MAX; bad.h = INT_MAX;
        bev_pre_sensor_cloud_stats(&bad, pts, 100, &valid, &nonfinite, &out);
        CHECK(valid == 0 && nonfinite == 100);
        static float feat[64];
        BevSensorPoint one = {10.0f, 0.0f, 0.0f, 0.5f};
        BevSensorInput sin = {&one, 1, 1.0f, 0.0f};
        CHECK(bev_pre_rasterize_sensors(&bad, &sin, feat) == 0);
        CHECK(bev_pre_rasterize(&bad, 0, 0, 0.0, NULL, 0, feat) == 0);
        bad = cfg; bad.range_x = 1e308;
        bev_pre_sensor_cloud_stats(&bad, pts, 100, &valid, &nonfinite, &out);
        CHECK(valid == 0 && nonfinite == 100);
        bad = cfg; bad.channels = INT_MAX;
        CHECK(bev_pre_rasterize(&bad, 0, 0, 0.0, NULL, 0, feat) == 0);
    }
    /* R7 channels 下界分型：rasterize 写 ch0-2 要求 >=3，
     * rasterize_sensors 写死 6 通道要求 ==6；channels=1/2 时
     * 按 C*H*W 分配的缓冲不得被写穿（ASan 实锤形态）。 */
    {
        BevPreConfig small;
        bev_pre_config_default(&small);
        small.w = 4; small.h = 4;
        small.range_x = 10.0; small.range_y_half = 10.0;
        BevPreObs obs = {1.0, 0.0, 0.0, 0.0, BEV_OBJ_VEHICLE};
        float feat3[3 * 4 * 4];
        small.channels = 1;
        CHECK(bev_pre_rasterize(&small, 0, 0, 0.0, &obs, 1, feat3) == 0);
        small.channels = 2;
        CHECK(bev_pre_rasterize(&small, 0, 0, 0.0, &obs, 1, feat3) == 0);
        small.channels = 3;
        CHECK(bev_pre_rasterize(&small, 0, 0, 0.0, &obs, 1, feat3) ==
              (size_t)(3 * 4 * 4));
        BevSensorPoint one = {1.0f, 0.0f, 0.0f, 0.5f};
        BevSensorInput sin = {&one, 1, 1.0f, 0.0f};
        float feat6[6 * 4 * 4];
        small.channels = 1;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) == 0);
        small.channels = 4;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) == 0);
        small.channels = 7;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) == 0);
        small.channels = 6;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) ==
              (size_t)(6 * 4 * 4));
        /* R7 stats 空指针：声明有点无缓冲全记 nonfinite，
         * 不冒充确证空帧；n=0 空云仍确证空。 */
        uint32_t v = 9, nf = 9, og = 9;
        bev_pre_sensor_cloud_stats(&small, NULL, 6, &v, &nf, &og);
        CHECK(v == 0 && nf == 6 && og == 0);
        bev_pre_sensor_cloud_stats(&small, NULL, 0, &v, &nf, &og);
        CHECK(v == 0 && nf == 0 && og == 0);
        /* R8 camera_visibility 直调毒化：有限大值钳 [0,1]，
         * 特征最大值不得超 1（两席探针 1e30→feat 9.86e29）；
         * NaN/负值归 0 不毒化。 */
        small.channels = 6;
        sin.camera_visibility = 1e30f;
        sin.ego_speed = 1e30f;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) ==
              (size_t)(6 * 4 * 4));
        float mx = 0.0f;
        for (size_t i = 0; i < (size_t)(6 * 4 * 4); i++)
            if (feat6[i] > mx) mx = feat6[i];
        CHECK(mx <= 1.0f);
        CHECK(mx > 0.0f);
        sin.camera_visibility = NAN;
        sin.ego_speed = NAN;
        CHECK(bev_pre_rasterize_sensors(&small, &sin, feat6) ==
              (size_t)(6 * 4 * 4));
        mx = 0.0f;
        for (size_t i = 0; i < (size_t)(6 * 4 * 4); i++) {
            CHECK(isfinite(feat6[i]));
            if (feat6[i] > mx) mx = feat6[i];
        }
        CHECK(mx <= 1.0f);
    }
    printf("PASS test_sensor_cloud_stats_r4\n");
}

int main(void) {
    test_pre_basic();
    test_sensor_cloud_stats_r4();
    test_pre_rotation();
    test_pre_outside();
    test_pre_asymmetric();
    test_pre_sensors();
    test_cnn_native_inference();
    test_model_contract_r10();
    test_forward_capacity_finiteness_r11();
    test_decode_domain_r12();
    test_heatmap_raw_truncate_r13();
    test_post_mapping();
    test_post_lane_oneway();
    test_post_truncate();
    if (g_fail) { printf("%d CHECK(s) FAILED test_bev_pre_post\n", g_fail); return 1; }
    printf("ALL PASS test_bev_pre_post\n");
    return 0;
}