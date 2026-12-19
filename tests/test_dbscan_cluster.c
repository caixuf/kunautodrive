/**
 * test_dbscan_cluster.c — DBSCAN 第一刀负例（⑮第三块）
 * 覆盖：参数非法 -1 不留陈旧簇、坏点剔除计数、噪声边界点
 * 回收、>96 簇截断保留最大者并计数、大范围网格不退化丢簇、
 * 密集大簇扩张不截断。
 */
#define _POSIX_C_SOURCE 199309L
#include "dbscan_cluster.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

static int g_passed = 0, g_failed = 0;
#define TEST(name) printf("[TEST] %s\n", name)
#define ASSERT(cond, ...) do { \
    if (!(cond)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); g_failed++; return; } \
} while (0)
#define PASS() do { g_passed++; printf("  PASS\n"); } while (0)

/* 在 (cx,cy) 周围生成 n 个间距 0.3m 的点（eps=1 内互连） */
static int make_blob(Point3D* pts, int off, float cx, float cy, int n) {
    for (int i = 0; i < n; i++) {
        pts[off + i].x = cx + (float)(i % 5) * 0.3f;
        pts[off + i].y = cy + (float)(i / 5) * 0.3f;
        pts[off + i].z = 1.0f;
        pts[off + i].intensity = 0.5f;
    }
    return off + n;
}

static void test_invalid_and_stale(void) {
    TEST("invalid params -1, no stale clusters");
    static DbscanCluster db;
    Point3D pts[64];
    int n = make_blob(pts, 0, 0, 0, 20);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    ASSERT(dbscan_run(&db, pts, n) == 1, "baseline one cluster");
    ASSERT(dbscan_cluster_count(&db) == 1, "count 1");

    /* 非法 eps：-1 且陈旧簇清零（旧实现 return 0 留旧簇） */
    db.eps = 0.0f;
    ASSERT(dbscan_run(&db, pts, n) == -1, "eps=0 must -1");
    ASSERT(dbscan_cluster_count(&db) == 0, "stale cleared on failure");
    ASSERT(dbscan_get_cluster(&db, 0) == NULL, "no stale cluster readable");
    db.eps = NAN;
    ASSERT(dbscan_run(&db, pts, n) == -1, "eps NaN must -1");
    db.eps = 1.0f;
    db.min_pts = 0;
    ASSERT(dbscan_run(&db, pts, n) == -1, "min_pts=0 must -1");
    db.min_pts = 4;
    ASSERT(dbscan_run(&db, pts, DBSCAN_MAX_POINTS + 1) == -1,
           "n over max must -1");
    ASSERT(dbscan_run(&db, NULL, 10) == -1, "NULL points must -1");
    ASSERT(dbscan_run(NULL, pts, n) == -1, "NULL db must -1");
    ASSERT(dbscan_run(&db, pts, 0) == 0, "empty frame is 0 not -1");
    /* 点数不足：合法 0 且不清出假簇 */
    ASSERT(dbscan_run(&db, pts, 2) == 0 && dbscan_cluster_count(&db) == 0,
           "too few points 0 clusters");
    PASS();
}

static void test_nonfinite_dropped(void) {
    TEST("nonfinite/out-of-range points dropped and counted");
    static DbscanCluster db;
    Point3D pts[64];
    int n = make_blob(pts, 0, 0, 0, 20);
    pts[n++] = (Point3D){NAN, 0, 1, 0};
    pts[n++] = (Point3D){0, INFINITY, 1, 0};
    pts[n++] = (Point3D){1e30f, 0, 1, 0};
    pts[n++] = (Point3D){0, 0, NAN, 0};
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    ASSERT(dbscan_run(&db, pts, n) == 1, "cluster survives bad points");
    ASSERT(db.dropped_nonfinite == 4, "dropped counted, got %d",
           db.dropped_nonfinite);
    const ClusterBounds* cb = dbscan_get_cluster(&db, 0);
    ASSERT(cb && cb->point_count == 20, "bad points not in cluster");
    ASSERT(isfinite(cb->cx) && isfinite(cb->cy), "center finite");
    PASS();
}

static void test_border_noise_reclaimed(void) {
    TEST("noise border point reclaimed by expansion");
    static DbscanCluster db;
    /* 边界点 p0 在 (0,0)：eps=1 内只有自己+1 个核心点邻居
     * （min_pts=4 时先被标噪声）；核心簇在 x>=0.9 处密集，
     * 扩张须把 p0 回收进簇（旧实现 -1/-2 标记不一致永不回收） */
    Point3D pts[64];
    int n = 0;
    pts[n++] = (Point3D){0.0f, 0.0f, 1.0f, 0};
    n = make_blob(pts, n, 0.9f, 0.0f, 20);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    ASSERT(dbscan_run(&db, pts, n) == 1, "one cluster");
    const ClusterBounds* cb = dbscan_get_cluster(&db, 0);
    ASSERT(cb && cb->point_count == 21,
           "border point included, count=%d", cb ? cb->point_count : -1);
    PASS();
}

static void test_truncation_keeps_largest(void) {
    TEST(">96 clusters: keep largest, truncation counted");
    static DbscanCluster db;
    static Point3D pts[8192];
    int n = 0;
    /* 120 个小簇各 6 点 + 1 个大簇 60 点（最后出现，
     * 旧实现按扫描序取前 96 会把大簇截掉且不计数） */
    for (int c = 0; c < 120; c++)
        n = make_blob(pts, n, (float)c * 10.0f, 0.0f, 6);
    n = make_blob(pts, n, 2000.0f, 0.0f, 60);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    int nc = dbscan_run(&db, pts, n);
    ASSERT(nc == DBSCAN_MAX_CLUSTERS, "capped at 96, got %d", nc);
    ASSERT(db.clusters_truncated == 121 - DBSCAN_MAX_CLUSTERS,
           "truncation counted, got %d", db.clusters_truncated);
    const ClusterBounds* first = dbscan_get_cluster(&db, 0);
    ASSERT(first && first->point_count == 60,
           "largest cluster kept first, count=%d",
           first ? first->point_count : -1);
    PASS();
}

static void test_wide_range_and_dense(void) {
    TEST("wide range grid + dense cluster expansion");
    static DbscanCluster db;
    static Point3D pts[20000];
    int n = 0;
    /* 两簇相距 500m：旧 16x16 钳制网格下仍须正确分开 */
    n = make_blob(pts, n, -250.0f, -250.0f, 20);
    n = make_blob(pts, n, 250.0f, 250.0f, 20);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    ASSERT(dbscan_run(&db, pts, n) == 2, "wide range two clusters");

    /* 密集大簇 10000 点链式扩张：种子去重队列不截断 */
    n = 0;
    for (int i = 0; i < 10000; i++) {
        pts[n].x = (float)(i % 100) * 0.3f;
        pts[n].y = (float)(i / 100) * 0.3f;
        pts[n].z = 1.0f;
        pts[n].intensity = 0.5f;
        n++;
    }
    ASSERT(dbscan_run(&db, pts, n) == 1, "dense one cluster");
    const ClusterBounds* cb = dbscan_get_cluster(&db, 0);
    ASSERT(cb && cb->point_count == 10000,
           "all dense points in cluster, count=%d",
           cb ? cb->point_count : -1);
    PASS();
}

static void test_refill_and_ground_range(void) {
    TEST("small-cluster refill / ground param range / intensity");
    static DbscanCluster db;
    static Point3D pts[8192];
    int n = 0;
    /* 96 个小包围盒簇（10 点挤在 0.08x0.02 内，<0.2x0.2 被丢）
     * + 1 个有效簇：旧选簇只跑 96 次名额全空置返回 0，
     * 回填后有效簇须交付、截断记账为 0 */
    for (int c = 0; c < 96; c++) {
        for (int i = 0; i < 10; i++) {
            pts[n].x = (float)c * 10.0f + (float)(i % 5) * 0.02f;
            pts[n].y = (float)(i / 5) * 0.02f;
            pts[n].z = 1.0f;
            pts[n].intensity = 0.5f;
            n++;
        }
    }
    n = make_blob(pts, n, 2000.0f, 0.0f, 6);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    int nc = dbscan_run(&db, pts, n);
    ASSERT(nc == 1, "valid cluster refilled, got %d", nc);
    ASSERT(db.clusters_dropped_small == 96,
           "small dropped counted, got %d", db.clusters_dropped_small);
    ASSERT(db.clusters_truncated == 0,
           "nothing truncated after refill, got %d",
           db.clusters_truncated);
    const ClusterBounds* cb = dbscan_get_cluster(&db, 0);
    ASSERT(cb && cb->point_count == 6, "refilled cluster is the valid one");

    /* 地面参数量程：1e30 阈值旧实现整帧删光报 0 簇，现 -1 */
    n = make_blob(pts, 0, 0, 0, 20);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ransac(&db, 100, 1e30f, 0.3f);
    ASSERT(dbscan_run(&db, pts, n) == -1, "ransac dist 1e30 must -1");
    dbscan_set_ransac(&db, 100000, 0.2f, 0.3f);
    ASSERT(dbscan_run(&db, pts, n) == -1, "ransac iter 100000 must -1");
    dbscan_set_ground_thresh(&db, 1e30f);
    ASSERT(dbscan_run(&db, pts, n) == -1, "ground z 1e30 must -1");
    dbscan_set_ground_thresh(&db, NAN);
    ASSERT(dbscan_run(&db, pts, n) == -1, "ground z NaN must -1");

    /* intensity NaN 点剔除计数，不进簇 */
    n = make_blob(pts, 0, 0, 0, 20);
    pts[n++] = (Point3D){0.1f, 0.1f, 1.0f, NAN};
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    ASSERT(dbscan_run(&db, pts, n) == 1, "cluster survives NaN intensity");
    ASSERT(db.dropped_nonfinite == 1,
           "NaN intensity dropped counted, got %d", db.dropped_nonfinite);
    PASS();
}

static void test_many_small_clusters_not_quadratic(void) {
    TEST("32768 small clusters: selection not quadratic + ground count");
    static DbscanCluster db;
    static Point3D pts[70000];
    int n = 0;
    /* 32768 个小包围盒簇（2 点/簇，min_pts=2）：旧 while 回填
     * 每轮全扫找最大 = 32768^2 次扫描秒级停顿；排序选簇后
     * 应在 0.5s 内完成且全部小簇丢弃计数、0 交付 */
    for (int c = 0; c < 32768; c++) {
        float cx = (float)(c % 256) * 2.0f;
        float cy = (float)(c / 256) * 2.0f;
        pts[n++] = (Point3D){cx, cy, 1.0f, 0.5f};
        pts[n++] = (Point3D){cx + 0.05f, cy, 1.0f, 0.5f};
    }
    dbscan_init(&db, 0.5f, 2);
    dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int nc = dbscan_run(&db, pts, n);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) +
                     (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("  32768 small clusters elapsed=%.3fs nc=%d dropped_small=%d\n",
           elapsed, nc, db.clusters_dropped_small);
    ASSERT(nc == 0, "all small clusters dropped, got %d", nc);
    ASSERT(db.clusters_dropped_small == 32768,
           "dropped_small counted, got %d", db.clusters_dropped_small);
    ASSERT(db.clusters_truncated == 0, "truncated 0");
    ASSERT(elapsed < 0.5, "not quadratic, elapsed=%.3fs", elapsed);

    /* 地面整帧删光计数显形：zcut=100（帽内）nc=0 但
     * ground_removed == 输入点数，不与确证无障碍同形 */
    n = make_blob(pts, 0, 0, 0, 20);
    dbscan_init(&db, 1.0f, 4);
    dbscan_set_ground_thresh(&db, 100.0f);
    ASSERT(dbscan_run(&db, pts, n) == 0, "zcut=100 deletes all");
    ASSERT(db.ground_removed == 20,
           "ground_removed counted, got %d", db.ground_removed);
    PASS();
}


typedef struct { int want; int trunc_want; int rounds; int bad; } ConcArg;
static void* conc_worker(void* arg_) {
    ConcArg* arg = (ConcArg*)arg_;
    static _Thread_local DbscanCluster db;
    static _Thread_local Point3D pts[8192];
    for (int r = 0; r < arg->rounds; r++) {
        int n = 0;
        int ncl = (arg->want == 96) ? 800 : 2;
        for (int c = 0; c < ncl; c++)
            n = make_blob(pts, n, (float)c * 10.0f, 0.0f, 6);
        dbscan_init(&db, 1.0f, 4);
        dbscan_set_ground_mode(&db, GROUND_REMOVE_NONE);
        int nc = dbscan_run(&db, pts, n);
        if (nc != arg->want || db.clusters_truncated != arg->trunc_want)
            arg->bad++;
    }
    return NULL;
}
static void test_dual_instance_concurrent(void) {
    TEST("dual instance concurrent dbscan (no global sort ctx)");
    ConcArg a = {96, 800 - 96, 30, 0};
    ConcArg b = {2, 0, 30, 0};
    pthread_t ta, tb;
    ASSERT(pthread_create(&ta, NULL, conc_worker, &a) == 0, "create A");
    ASSERT(pthread_create(&tb, NULL, conc_worker, &b) == 0, "create B");
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    ASSERT(a.bad == 0 && b.bad == 0,
           "concurrent results exact, bad a=%d b=%d", a.bad, b.bad);
    PASS();
}

int main(void) {
    printf("=== dbscan_cluster tests ===\n");
    test_invalid_and_stale();
    test_nonfinite_dropped();
    test_border_noise_reclaimed();
    test_truncation_keeps_largest();
    test_wide_range_and_dense();
    test_refill_and_ground_range();
    test_many_small_clusters_not_quadratic();
    test_dual_instance_concurrent();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
