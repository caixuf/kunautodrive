/**
 * test_kalman_tracker.c — kalman_tracker 第一刀负例（⑮第五块）
 * 覆盖：非法 dt/参数/检测拒绝计数不建轨迹、COASTING predict
 * 外推、kf_update 失败不计 hit 不确认、毒化轨迹清除、
 * 全非法帧不记 miss、真无检测记 miss 删除、拒绝后仍可用。
 */
#include "kalman_tracker.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_passed = 0, g_failed = 0;
#define TEST(name) printf("[TEST] %s\n", name)
#define ASSERT(cond, ...) do { \
    if (!(cond)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); g_failed++; return; } \
} while (0)
#define PASS() do { g_passed++; printf("  PASS\n"); } while (0)

static KTrackDetection make_det(float x, float y) {
    KTrackDetection d;
    memset(&d, 0, sizeof(d));
    d.x = x; d.y = y;
    d.width = 1.8f; d.length = 4.2f;
    d.cls = 1; d.confidence = 0.9f;
    d.z = 0.0f; d.height = 1.5f; d.heading = 0.0f;
    return d;
}

/* 连喂 3 帧同一检测确认一条轨迹 */
static void confirm_one(KalmanTracker* kt, float x, float y) {
    KTrackDetection d = make_det(x, y);
    for (int i = 0; i < 3; i++) {
        ktracker_predict(kt);
        ktracker_associate_and_update(kt, &d, 1);
    }
}

static void test_invalid_dt_params_dets(void) {
    TEST("invalid dt/params/dets rejected and counted");
    static KalmanTracker kt;
    KTrackDetection d = make_det(10.0f, 0.0f);

    /* 非法 dt：整帧拒绝，不建轨迹 */
    ktracker_init(&kt, NAN);
    ktracker_predict(&kt);
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.n_tracks == 0 && kt.rejected_frames == 2,
           "NaN dt rejected, tracks=%d frames=%d",
           kt.n_tracks, kt.rejected_frames);
    ktracker_init(&kt, -0.05);
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.n_tracks == 0 && kt.rejected_frames == 1,
           "negative dt rejected");

    /* 参数被写坏：整帧拒绝且已有轨迹原样保留 */
    ktracker_init(&kt, 0.05);
    confirm_one(&kt, 10.0f, 0.0f);
    ASSERT(ktracker_confirmed_count(&kt) == 1, "baseline confirmed");
    kt.r_pos = -1.0;
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.rejected_frames == 1 && kt.n_tracks == 1 &&
           kt.tracks[0].misses == 0,
           "bad r_pos frame rejected, track untouched");
    kt.r_pos = 0.25;
    kt.max_assoc_dist = NAN;
    ktracker_predict(&kt);
    ASSERT(kt.rejected_frames == 2, "NaN assoc dist rejected");
    kt.max_assoc_dist = 4.0f;

    /* 负 n_dets / NULL dets */
    ktracker_associate_and_update(&kt, &d, -1);
    ktracker_associate_and_update(&kt, NULL, 3);
    ASSERT(kt.rejected_frames == 4 && kt.n_tracks == 1,
           "negative/NULL dets rejected");

    /* 非法检测逐个拒绝：NaN 位置/量程外/坏置信度/坏尺寸 */
    static KalmanTracker kt2;
    ktracker_init(&kt2, 0.05);
    KTrackDetection bad[5];
    bad[0] = make_det(NAN, 0.0f);
    bad[1] = make_det(1e30f, 0.0f);
    bad[2] = make_det(10.0f, 0.0f); bad[2].confidence = 2.0f;
    bad[3] = make_det(10.0f, 0.0f); bad[3].width = -1.0f;
    bad[4] = make_det(10.0f, 0.0f); bad[4].vx = INFINITY;
    ktracker_associate_and_update(&kt2, bad, 5);
    ASSERT(kt2.n_tracks == 0 && kt2.rejected_dets == 5,
           "bad dets no tracks, rejected=%d", kt2.rejected_dets);

    /* 拒绝后仍可用 */
    KTrackDetection good = make_det(10.0f, 0.0f);
    ktracker_associate_and_update(&kt2, &good, 1);
    ASSERT(kt2.n_tracks == 1, "good det after rejects creates track");
    PASS();
}

static void test_coasting_predict_and_miss(void) {
    TEST("coasting predict extrapolates, miss deletes");
    static KalmanTracker kt;
    ktracker_init(&kt, 0.1);
    /* 以 vx=10 建轨并确认 */
    KTrackDetection d = make_det(0.0f, 0.0f);
    d.vx = 10.0f;
    for (int i = 0; i < 3; i++) {
        ktracker_predict(&kt);
        d.x = (float)kt.tracks[0].x[0] + 0.0f;
        if (i == 0) d.x = 0.0f;
        ktracker_associate_and_update(&kt, &d, 1);
    }
    ASSERT(ktracker_confirmed_count(&kt) == 1, "confirmed");
    double x_before = kt.tracks[0].x[0];
    int age_before = kt.tracks[0].age;

    /* 无检测一帧 → COASTING；再 predict 位置须继续外推
     * （旧实现 COASTING 不 predict，位置冻结） */
    ktracker_predict(&kt);
    ktracker_associate_and_update(&kt, NULL, 0);
    ASSERT(kt.tracks[0].state == TRACK_COASTING, "coasting after miss");
    double x_coast = kt.tracks[0].x[0];
    ktracker_predict(&kt);
    ASSERT(kt.tracks[0].x[0] > x_coast + 0.5,
           "coasting extrapolates x %.2f -> %.2f",
           x_coast, kt.tracks[0].x[0]);
    ASSERT(kt.tracks[0].age > age_before, "age advances");
    (void)x_before;

    /* 全非法帧不记 miss（坏数据 != 目标消失） */
    int misses_before = kt.tracks[0].misses;
    KTrackDetection bad = make_det(NAN, NAN);
    ktracker_associate_and_update(&kt, &bad, 1);
    ASSERT(kt.tracks[0].misses == misses_before &&
           kt.rejected_dets == 1,
           "all-invalid frame does not count miss");

    /* 真无检测持续 miss → 删除 */
    for (int i = 0; i < 20 && kt.n_tracks > 0; i++) {
        ktracker_predict(&kt);
        ktracker_associate_and_update(&kt, NULL, 0);
    }
    ASSERT(kt.n_tracks == 0, "track deleted after max misses");
    PASS();
}

static void test_update_failure_and_poison(void) {
    TEST("kf_update failure no hit; poisoned track purged");
    static KalmanTracker kt;
    ktracker_init(&kt, 0.05);
    confirm_one(&kt, 10.0f, 0.0f);
    ASSERT(ktracker_confirmed_count(&kt) == 1, "confirmed");
    int hits_before = kt.tracks[0].hits;

    /* 位置-速度交叉协方差巨大：关联门内 innovation 经 K
     * 把 vx 推到量程外，kf_update 须失败、不计 hit、转 COASTING
     * （旧实现无出域检查照常计 hit 确认） */
    kt.tracks[0].P[2] = 100.0;
    kt.tracks[0].P[8] = 100.0;
    kt.tracks[0].P[10] = 10000.0;
    KTrackDetection d = make_det(12.0f, 0.0f);
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.update_rejected == 1 &&
           kt.tracks[0].hits == hits_before &&
           kt.tracks[0].state == TRACK_COASTING,
           "update failure counted, no hit, coasting");

    /* 毒化轨迹（NaN 状态）predict 时清除，不再确认发布 */
    kt.tracks[0].state = TRACK_CONFIRMED;
    kt.tracks[0].x[0] = NAN;
    ASSERT(ktracker_confirmed_count(&kt) == 0,
           "poisoned not counted confirmed");
    ktracker_predict(&kt);
    ASSERT(kt.n_tracks == 0 && kt.dropped_tracks >= 1,
           "poisoned purged, dropped=%d", kt.dropped_tracks);

    /* NULL 安全 */
    ktracker_init(NULL, 0.05);
    ktracker_predict(NULL);
    ktracker_associate_and_update(NULL, &d, 1);
    ktracker_reset(NULL);
    ASSERT(ktracker_confirmed_count(NULL) == 0 &&
           ktracker_total_count(NULL) == 0, "NULL safe");
    PASS();
}

static void test_long_run_psd(void) {
    TEST("long run P symmetric PSD-diag finite");
    static KalmanTracker kt;
    ktracker_init(&kt, 0.05);
    for (int i = 0; i < 5000; i++) {
        KTrackDetection d = make_det(10.0f + (float)(i % 7) * 0.01f, 0.0f);
        ktracker_predict(&kt);
        ktracker_associate_and_update(&kt, &d, 1);
    }
    ASSERT(kt.n_tracks == 1, "one track long run");
    int sym = 1, diag_ok = 1, fin = 1;
    for (int i = 0; i < 4; i++) {
        if (kt.tracks[0].P[i*4+i] < 0.0) diag_ok = 0;
        for (int j = 0; j < 4; j++) {
            if (!isfinite(kt.tracks[0].P[i*4+j])) fin = 0;
            if (fabs(kt.tracks[0].P[i*4+j] - kt.tracks[0].P[j*4+i]) > 1e-12)
                sym = 0;
        }
    }
    ASSERT(sym && diag_ok && fin, "P symmetric/PSD-diag/finite");
    PASS();
}


static void test_metadata_poison_and_noise_cap(void) {
    TEST("metadata poison purged; extreme q/r rejected");
    static KalmanTracker kt;
    ktracker_init(&kt, 0.05);
    for (int i = 0; i < 4; i++) {
        KTrackDetection d = make_det(10.0f, 0.0f);
        ktracker_predict(&kt);
        ktracker_associate_and_update(&kt, &d, 1);
    }
    ASSERT(ktracker_confirmed_count(&kt) == 1, "confirmed baseline");
    kt.tracks[0].width = NAN;
    kt.tracks[0].heading = 1e30f;
    kt.tracks[0].confidence = NAN;
    kt.tracks[0].cls = 9999;
    ASSERT(ktracker_confirmed_count(&kt) == 0,
           "poisoned metadata not confirmed-counted");
    ktracker_predict(&kt);
    ASSERT(kt.n_tracks == 0 && kt.dropped_tracks >= 1,
           "poisoned metadata purged and counted");
    ktracker_init(&kt, 0.05);
    kt.q_pos = 1e12; kt.q_vel = 1e12; kt.r_pos = 1e12;
    KTrackDetection d = make_det(10.0f, 0.0f);
    ktracker_predict(&kt);
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.n_tracks == 0 && kt.rejected_frames >= 1,
           "extreme q/r frame rejected, no track");
    kt.q_pos = 0.5; kt.q_vel = 1.0; kt.r_pos = 0.25;
    ktracker_predict(&kt);
    ktracker_associate_and_update(&kt, &d, 1);
    ASSERT(kt.n_tracks == 1, "usable after rejection");
    PASS();
}

/* 长跑完美检测：S 索引错位回归（旧 PHT[4]/PHT[5] 误作 S 下行，
 * 静止完美检测 40 帧仅 6 帧 confirmed、28 次 update_rejected、
 * P[5]=833；旧长跑用例只查对称/有限没抓住） */
static void test_long_run_perfect_detection(void) {
    TEST("long run perfect detection stays confirmed (S index)");
    static KalmanTracker kt;
    /* 静止目标 60 帧 */
    ktracker_init(&kt, 0.05);
    int confirmed_frames = 0;
    for (int i = 0; i < 60; i++) {
        KTrackDetection d = make_det(10.0f, 5.0f);
        ktracker_predict(&kt);
        ktracker_associate_and_update(&kt, &d, 1);
        if (ktracker_confirmed_count(&kt) == 1) confirmed_frames++;
    }
    ASSERT(confirmed_frames >= 58,
           "stationary confirmed %d/60", confirmed_frames);
    ASSERT(kt.update_rejected == 0,
           "stationary update_rejected=%d", kt.update_rejected);
    ASSERT(kt.n_tracks == 1 && kt.tracks[0].P[5] < 10.0 &&
           kt.tracks[0].P[0] < 10.0,
           "stationary P diag bounded P0=%.3f P5=%.3f",
           kt.tracks[0].P[0], kt.tracks[0].P[5]);
    ASSERT(fabs(kt.tracks[0].x[0] - 10.0) < 0.5 &&
           fabs(kt.tracks[0].x[1] - 5.0) < 0.5,
           "stationary position converged");

    /* 匀速目标 60 帧（vx=2 m/s） */
    ktracker_init(&kt, 0.05);
    confirmed_frames = 0;
    for (int i = 0; i < 60; i++) {
        KTrackDetection d = make_det(10.0f + 0.1f * (float)i, 5.0f);
        d.vx = 2.0f;
        ktracker_predict(&kt);
        ktracker_associate_and_update(&kt, &d, 1);
        if (ktracker_confirmed_count(&kt) == 1) confirmed_frames++;
    }
    ASSERT(confirmed_frames >= 58,
           "uniform confirmed %d/60", confirmed_frames);
    ASSERT(kt.update_rejected == 0,
           "uniform update_rejected=%d", kt.update_rejected);
    ASSERT(kt.n_tracks == 1 && kt.tracks[0].P[5] < 10.0 &&
           fabs(kt.tracks[0].x[2] - 2.0) < 0.5,
           "uniform vx converged vx=%.3f P5=%.3f",
           kt.tracks[0].x[2], kt.tracks[0].P[5]);

    /* hits_streak/id 毒化清除（旧健康检查不覆盖） */
    kt.tracks[0].hits_streak = -5;
    ASSERT(ktracker_confirmed_count(&kt) == 0,
           "negative hits_streak not confirmed-counted");
    ktracker_predict(&kt);
    ASSERT(kt.n_tracks == 0, "negative hits_streak purged");
    PASS();
}

int main(void) {
    printf("=== kalman_tracker tests ===\n");
    test_invalid_dt_params_dets();
    test_coasting_predict_and_miss();
    test_update_failure_and_poison();
    test_long_run_psd();
    test_metadata_poison_and_noise_cap();
    test_long_run_perfect_detection();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
