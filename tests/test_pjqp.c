/**
 * test_pjqp.c — ⑮ QP 求解核心回归（2026-12-18 第一刀）
 *
 * 锁定审计实锤：LDLᵀ 修正项索引错位（LD[1][i-2] 应为 LD[1][i-1]）、
 * 平滑 Hessian 端点构造错（[6,6,…,5,1] 应为 [1,5,6,…,5,1]）、
 * path 假 QP、失败静默/半成品输出。验收口径：
 *   - 随机五对角 SPD 残差 ||Ax−b||∞ < 1e-10；
 *   - smooth 与稠密参考解比对（N=3/5/101，w=0.1/10，含端点）；
 *   - 非法输入返回明确错误码且输出哨兵不变。
 */
#include "piecewise_jerk_qp.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* 确定性伪随机 [-1,1] */
static unsigned long long rng_state = 0x9E3779B97F4A7C15ULL;
static double rnd(void) {
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return ((double)((rng_state >> 11) & 0xFFFFFFFFULL) / 2147483648.0) - 1.0;
}

/* 稠密高斯消元（部分主元），参考解。A 行主序 N×N，b 右端，x 输出。 */
static void dense_solve(const double* A_in, const double* b_in,
                        double* x, int N) {
    static double A[PJQP_MAX_N][PJQP_MAX_N + 1];
    for (int i = 0; i < N; i++) {
        for (int j = 0; j < N; j++) A[i][j] = A_in[i * N + j];
        A[i][N] = b_in[i];
    }
    for (int col = 0; col < N; col++) {
        int piv = col;
        for (int r = col + 1; r < N; r++)
            if (fabs(A[r][col]) > fabs(A[piv][col])) piv = r;
        if (piv != col)
            for (int j = col; j <= N; j++) {
                double t = A[col][j]; A[col][j] = A[piv][j]; A[piv][j] = t;
            }
        for (int r = col + 1; r < N; r++) {
            double f = A[r][col] / A[col][col];
            for (int j = col; j <= N; j++) A[r][j] -= f * A[col][j];
        }
    }
    for (int i = N - 1; i >= 0; i--) {
        double s = A[i][N];
        for (int j = i + 1; j < N; j++) s -= A[i][j] * x[j];
        x[i] = s / A[i][i];
    }
}

/* 随机五对角 SPD：A = L0·diag(d)·L0ᵀ，L0 单位下三角带宽 2，d>0 */
static void test_random_spd_residual(void) {
    const int Ns[] = {1, 2, 3, 5, 17, 64, 200};
    for (size_t t = 0; t < sizeof(Ns) / sizeof(Ns[0]); t++) {
        int N = Ns[t];
        static double L0[PJQP_MAX_N][PJQP_MAX_N];
        static double A[PJQP_MAX_N * PJQP_MAX_N];
        double d[PJQP_MAX_N], b[PJQP_MAX_N], x[PJQP_MAX_N];
        memset(L0, 0, sizeof(L0));
        for (int i = 0; i < N; i++) {
            L0[i][i] = 1.0;
            if (i >= 1) L0[i][i - 1] = 0.5 * rnd();
            if (i >= 2) L0[i][i - 2] = 0.5 * rnd();
            d[i] = 0.5 + fabs(rnd());
            b[i] = rnd();
        }
        memset(A, 0, (size_t)N * N * sizeof(double));
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) {
                double s = 0.0;
                for (int k = 0; k < N; k++)
                    s += L0[i][k] * d[k] * L0[j][k];
                A[i * N + j] = s;
            }
        double LD[5][PJQP_MAX_N];
        memset(LD, 0, sizeof(LD));
        for (int i = 0; i < N; i++) {
            LD[0][i] = A[i * N + i];
            if (i >= 1) LD[1][i] = A[i * N + i - 1];
            if (i >= 2) LD[2][i] = A[i * N + i - 2];
        }
        CHECK(pjqp_banded_ldlt(LD, N) == PJQP_OK, "ldlt N=%d", N);
        CHECK(pjqp_banded_solve(x, b, LD, N) == PJQP_OK, "solve N=%d", N);
        double max_res = 0.0;
        for (int i = 0; i < N; i++) {
            double s = -b[i];
            for (int j = 0; j < N; j++) s += A[i * N + j] * x[j];
            if (fabs(s) > max_res) max_res = fabs(s);
        }
        CHECK(max_res < 1e-10, "residual N=%d: %.3e >= 1e-10", N, max_res);
    }
}

/* smooth 与稠密参考（真 Hessian D₂ᵀD₂+wI）比对，含端点 */
static void test_smooth_vs_dense(void) {
    const int Ns[] = {3, 5, 101};
    const double ws[] = {0.1, 10.0};
    for (size_t a = 0; a < sizeof(Ns) / sizeof(Ns[0]); a++)
    for (size_t c = 0; c < sizeof(ws) / sizeof(ws[0]); c++) {
        int N = Ns[a]; double w = ws[c];
        static double A[PJQP_MAX_N * PJQP_MAX_N];
        double raw[PJQP_MAX_N], b[PJQP_MAX_N];
        double x[PJQP_MAX_N], xref[PJQP_MAX_N];
        memset(A, 0, (size_t)N * N * sizeof(double));
        const double cf[3] = {1.0, -2.0, 1.0};
        for (int j = 0; j + 2 < N; j++)
            for (int p = 0; p < 3; p++)
                for (int q = 0; q < 3; q++)
                    A[(j + p) * N + (j + q)] += cf[p] * cf[q];
        for (int i = 0; i < N; i++) {
            A[i * N + i] += w;
            raw[i] = rnd() + 0.01 * i;
            b[i] = w * raw[i];
        }
        /* 端点对角真值锁定：[1,5,6,…,5,1]+w（N>=5） */
        if (N >= 5) {
            CHECK(fabs(A[0] - (1.0 + w)) < 1e-12, "endpoint diag");
            CHECK(fabs(A[N + 1] - (5.0 + w)) < 1e-12, "second diag");
        }
        dense_solve(A, b, xref, N);
        CHECK(pjqp_smooth_1d(x, raw, w, N) == PJQP_OK,
              "smooth N=%d w=%g", N, w);
        double max_diff = 0.0, max_res = 0.0;
        for (int i = 0; i < N; i++) {
            if (fabs(x[i] - xref[i]) > max_diff)
                max_diff = fabs(x[i] - xref[i]);
            double s = -b[i];
            for (int j = 0; j < N; j++) s += A[i * N + j] * x[j];
            if (fabs(s) > max_res) max_res = fabs(s);
        }
        CHECK(max_diff < 1e-9, "smooth vs dense N=%d w=%g diff=%.3e",
              N, w, max_diff);
        CHECK(max_res < 1e-10, "smooth residual N=%d w=%g res=%.3e",
              N, w, max_res);
    }
    /* 常数序列是 D₂ 零空间：平滑后应原样（端点构造错时不成立） */
    double raw[7], x[7];
    for (int i = 0; i < 7; i++) raw[i] = 3.25;
    CHECK(pjqp_smooth_1d(x, raw, 0.1, 7) == PJQP_OK, "const smooth rc");
    for (int i = 0; i < 7; i++)
        CHECK(fabs(x[i] - 3.25) < 1e-12, "const smooth x[%d]=%g", i, x[i]);
}

static int sentinel_intact(const double* v, int N, double s) {
    for (int i = 0; i < N; i++) if (v[i] != s) return 0;
    return 1;
}

static void test_failure_semantics(void) {
    const double SENT = 777.0;
    double raw[5] = {0, 1, 2, 1, 0}, x[5];
    for (int i = 0; i < 5; i++) x[i] = SENT;

    CHECK(pjqp_smooth_1d(NULL, raw, 1.0, 5) == PJQP_ERR_INVALID, "null x");
    CHECK(pjqp_smooth_1d(x, NULL, 1.0, 5) == PJQP_ERR_INVALID, "null raw");
    CHECK(pjqp_smooth_1d(x, raw, 0.0, 5) == PJQP_ERR_INVALID, "w=0");
    CHECK(pjqp_smooth_1d(x, raw, -1.0, 5) == PJQP_ERR_INVALID, "w<0");
    CHECK(pjqp_smooth_1d(x, raw, NAN, 5) == PJQP_ERR_INVALID, "w=NaN");
    CHECK(pjqp_smooth_1d(x, raw, INFINITY, 5) == PJQP_ERR_INVALID, "w=Inf");
    CHECK(pjqp_smooth_1d(x, raw, 1.0, 2) == PJQP_ERR_N, "N<3");
    CHECK(pjqp_smooth_1d(x, raw, 1.0, PJQP_MAX_N + 1) == PJQP_ERR_N, "N>max");
    double bad[5] = {0, 1, NAN, 1, 0};
    CHECK(pjqp_smooth_1d(x, bad, 1.0, 5) == PJQP_ERR_INVALID, "NaN input");
    bad[2] = INFINITY;
    CHECK(pjqp_smooth_1d(x, bad, 1.0, 5) == PJQP_ERR_INVALID, "Inf input");
    CHECK(sentinel_intact(x, 5, SENT), "smooth failure wrote output");

    /* smooth_2d：一维坏两维都不写，错误码透传不掩盖 */
    double xo[5], yo[5], yr[5] = {0, 1, NAN, 1, 0};
    for (int i = 0; i < 5; i++) xo[i] = yo[i] = SENT;
    CHECK(pjqp_smooth_2d(xo, yo, raw, yr, 1.0, 5) == PJQP_ERR_INVALID,
          "smooth2d rc passthrough");
    CHECK(sentinel_intact(xo, 5, SENT) && sentinel_intact(yo, 5, SENT),
          "smooth2d half-written output");
    CHECK(pjqp_smooth_2d(xo, yo, raw, raw, 1.0, 2) == PJQP_ERR_N,
          "smooth2d ERR_N not masked");

    /* LDLᵀ：负定 / NaN / 奇异显式拒绝且输入不写 */
    double LD[5][PJQP_MAX_N], LD0[5][PJQP_MAX_N];
    memset(LD, 0, sizeof(LD));
    for (int i = 0; i < 5; i++) LD[0][i] = -1.0;  /* 负定 */
    memcpy(LD0, LD, sizeof(LD));
    CHECK(pjqp_banded_ldlt(LD, 5) == PJQP_ERR_SINGULAR, "negative definite");
    CHECK(memcmp(LD, LD0, sizeof(LD)) == 0, "ldlt failure mutated input");
    for (int i = 0; i < 5; i++) LD[0][i] = 2.0;
    LD[0][2] = NAN;
    CHECK(pjqp_banded_ldlt(LD, 5) == PJQP_ERR_INVALID, "NaN diag");
    memset(LD, 0, sizeof(LD));  /* 零矩阵奇异 */
    CHECK(pjqp_banded_ldlt(LD, 5) == PJQP_ERR_SINGULAR, "zero matrix");
    CHECK(pjqp_banded_ldlt(NULL, 5) == PJQP_ERR_INVALID, "ldlt null");
    CHECK(pjqp_banded_ldlt(LD, 0) == PJQP_ERR_N, "ldlt N=0");
    CHECK(pjqp_banded_ldlt(LD, PJQP_MAX_N + 1) == PJQP_ERR_N, "ldlt N>max");

    /* banded_solve 校验（旧 void 版 N>200 栈溢出、无 NULL 检查） */
    double b[5] = {1, 1, 1, 1, 1};
    for (int i = 0; i < 5; i++) x[i] = SENT;
    CHECK(pjqp_banded_solve(NULL, b, LD, 5) == PJQP_ERR_INVALID, "solve null x");
    CHECK(pjqp_banded_solve(x, NULL, LD, 5) == PJQP_ERR_INVALID, "solve null b");
    CHECK(pjqp_banded_solve(x, b, NULL, 5) == PJQP_ERR_INVALID, "solve null LD");
    CHECK(pjqp_banded_solve(x, b, LD, PJQP_MAX_N + 1) == PJQP_ERR_N,
          "solve N>max");
    CHECK(sentinel_intact(x, 5, SENT), "solve failure wrote output");
}

static void test_path_not_implemented(void) {
    const double SENT = 777.0;
    double l[5], dl[5], ddl[5], ref[5] = {0, 1, 2, 1, 0};
    double low[5] = {-1, -1, -1, -1, -1}, up[5] = {1, 1, 1, 1, 1};
    for (int i = 0; i < 5; i++) l[i] = dl[i] = ddl[i] = SENT;
    PjqpConfig cfg = PJQP_DEFAULT_PATH;
    CHECK(pjqp_path_solve(l, dl, ddl, ref, low, up, 0.1, &cfg, 5) ==
          PJQP_ERR_NOT_IMPLEMENTED, "path must not fake-solve");
    CHECK(sentinel_intact(l, 5, SENT) && sentinel_intact(dl, 5, SENT) &&
          sentinel_intact(ddl, 5, SENT), "path wrote output");
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, 0.1, &cfg, 5) ==
          PJQP_ERR_NOT_IMPLEMENTED, "path null bounds");
    double bad_low[5] = {2, 2, 2, 2, 2};
    CHECK(pjqp_path_solve(l, dl, ddl, ref, bad_low, up, 0.1, &cfg, 5) ==
          PJQP_ERR_INVALID, "path low>up");
    CHECK(pjqp_path_solve(NULL, dl, ddl, ref, low, up, 0.1, &cfg, 5) ==
          PJQP_ERR_INVALID, "path null out");
    CHECK(pjqp_path_solve(l, dl, ddl, ref, low, up, 0.1, NULL, 5) ==
          PJQP_ERR_INVALID, "path null cfg");
}

static void test_speed(void) {
    const double SENT = 777.0;
    PjqpConfig cfg = PJQP_DEFAULT_PATH;
    cfg.w_a = 1.0; cfg.w_j = 1.0; cfg.w_ref = 1.0;
    double vref[10], vmax[10], s[10], v[10], a[10];
    for (int i = 0; i < 10; i++) { vref[i] = 5.0; vmax[i] = 8.0; }
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &cfg, 0.5, 10) ==
          PJQP_OK, "speed feasible rc");
    for (int i = 0; i < 10; i++) {
        CHECK(v[i] >= 0.0 && v[i] <= 8.0 + 1e-9, "speed v bounds %d", i);
        CHECK(a[i] >= -2.0 - 1e-9 && a[i] <= 2.0 + 1e-9, "speed a bounds %d", i);
        if (i > 0) CHECK(s[i] >= s[i - 1] - 1e-9, "speed s monotone %d", i);
    }

    /* 约束不可由启发式满足：v_max 陡降而减速度受限 → 显式失败不写 */
    double vmax2[10];
    for (int i = 0; i < 10; i++) { vref[i] = 10.0; vmax2[i] = (i == 0) ? 10.0 : 0.0; }
    for (int i = 0; i < 10; i++) s[i] = v[i] = a[i] = SENT;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax2, 1.0, -1.0, &cfg, 1.0, 10) ==
          PJQP_ERR_ITER, "speed infeasible must fail explicitly");
    CHECK(sentinel_intact(s, 10, SENT) && sentinel_intact(v, 10, SENT) &&
          sentinel_intact(a, 10, SENT), "speed failure wrote output");

    /* 权重非法不再静默替换默认 */
    PjqpConfig bad = cfg; bad.w_a = -1.0;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &bad, 0.5, 10) ==
          PJQP_ERR_INVALID, "speed negative weight");
    bad = cfg; bad.w_a = bad.w_j = bad.w_ref = 0.0;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &bad, 0.5, 10) ==
          PJQP_ERR_INVALID, "speed all-zero weights");
    bad = cfg; bad.w_ref = NAN;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &bad, 0.5, 10) ==
          PJQP_ERR_INVALID, "speed NaN weight");
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &cfg, 0.0, 10) ==
          PJQP_ERR_INVALID, "speed dt=0");
    CHECK(pjqp_speed_solve(NULL, v, a, vref, vmax, 2.0, -2.0, &cfg, 0.5, 10) ==
          PJQP_ERR_INVALID, "speed null out");
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, -3.0, -2.0, &cfg, 0.5, 10) ==
          PJQP_ERR_INVALID, "speed a_min>a_max");
}


/* R2：极端权重 / 大坐标 / 别名 / ldlt 写回范围 */
static void test_extreme_and_alias(void) {
    /* w 极小：解趋线性拟合，有限且残差相对尺度成立 */
    double raw[21], x[21];
    for (int i = 0; i < 21; i++) raw[i] = (i % 2) ? 1.0 : -1.0;
    CHECK(pjqp_smooth_1d(x, raw, 1e-12, 21) == PJQP_OK, "w=1e-12 rc");
    for (int i = 0; i < 21; i++)
        CHECK(isfinite(x[i]) && fabs(x[i]) < 0.1,
              "w=1e-12 x[%d]=%g not near linear fit", i, x[i]);
    /* w 极大：解趋原始序列 */
    CHECK(pjqp_smooth_1d(x, raw, 1e12, 21) == PJQP_OK, "w=1e12 rc");
    for (int i = 0; i < 21; i++)
        CHECK(fabs(x[i] - raw[i]) < 1e-6, "w=1e12 x[%d]=%g", i, x[i]);
    /* w 极端到溢出：显式失败或有限解，不产 NaN/Inf */
    int rc = pjqp_smooth_1d(x, raw, 1e308, 21);
    if (rc == PJQP_OK)
        for (int i = 0; i < 21; i++)
            CHECK(isfinite(x[i]), "w=1e308 non-finite x[%d]", i);
    /* 大坐标常数/线性序列是 D2 零空间，平滑原样 */
    double big[9], bx[9];
    for (int i = 0; i < 9; i++) big[i] = 1e150 + 1e148 * i;
    CHECK(pjqp_smooth_1d(bx, big, 10.0, 9) == PJQP_OK, "big coord rc");
    for (int i = 0; i < 9; i++)
        CHECK(fabs(bx[i] - big[i]) <= 1e-12 * fabs(big[i]),
              "big coord x[%d] rel err", i);
    /* 别名：smooth_1d 原地允许；smooth_2d 两输出同址拒绝 */
    double inplace[5] = {0, 1, 2, 1, 0};
    CHECK(pjqp_smooth_1d(inplace, inplace, 1.0, 5) == PJQP_OK,
          "smooth in-place alias");
    double xo[5], yr[5] = {0, 1, 2, 1, 0};
    CHECK(pjqp_smooth_2d(xo, xo, yr, yr, 1.0, 5) == PJQP_ERR_INVALID,
          "smooth2d x_out==y_out must reject");
    /* ldlt 写回只到列 < N，列 >= N 调用方数据保留 */
    double LD[5][PJQP_MAX_N];
    for (int r = 0; r < 5; r++)
        for (int i = 0; i < PJQP_MAX_N; i++) LD[r][i] = 4242.0;
    for (int i = 0; i < 5; i++) { LD[0][i] = 4.0; LD[1][i] = -1.0; LD[2][i] = 0.0; }
    LD[1][0] = 0.0;
    CHECK(pjqp_banded_ldlt(LD, 5) == PJQP_OK, "ldlt preserve rc");
    for (int r = 0; r < 5; r++)
        for (int i = 5; i < PJQP_MAX_N; i++)
            CHECK(LD[r][i] == 4242.0, "ldlt clobbered col>=N r=%d i=%d", r, i);
    CHECK(LD[3][0] == 0.0 && LD[4][4] == 0.0, "ldlt rows3/4 zeroed <N");
}

/* R2：path 全参数校验（NaN cfg / ddl_max 先报 INVALID） */
static void test_path_validation_r2(void) {
    double l[5], dl[5], ddl[5], ref[5] = {0, 1, 2, 1, 0};
    PjqpConfig cfg = PJQP_DEFAULT_PATH;
    PjqpConfig bad = cfg; bad.w_dl = NAN;
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, 0.1, &bad, 5) ==
          PJQP_ERR_INVALID, "path NaN cfg weight");
    bad = cfg; bad.max_iter = NAN;
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, 0.1, &bad, 5) ==
          PJQP_ERR_INVALID, "path NaN reserved field");
    bad = cfg; bad.w_l = -1.0;
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, 0.1, &bad, 5) ==
          PJQP_ERR_INVALID, "path negative weight");
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, NAN, &cfg, 5) ==
          PJQP_ERR_INVALID, "path NaN ddl_max");
    CHECK(pjqp_path_solve(l, dl, ddl, ref, NULL, NULL, -0.1, &cfg, 5) ==
          PJQP_ERR_INVALID, "path negative ddl_max");
    CHECK(pjqp_path_solve(l, l, ddl, ref, NULL, NULL, 0.1, &cfg, 5) ==
          PJQP_ERR_INVALID, "path aliased outputs");
}

/* R2：speed w_ref>0 / 纯制动 / 末点延续 / 别名 / cfg 校验 */
static void test_speed_r2(void) {
    PjqpConfig cfg = PJQP_DEFAULT_PATH;
    cfg.w_a = 1.0; cfg.w_j = 1.0; cfg.w_ref = 1.0;
    double vref[10], vmax[10], s[10], v[10], a[10];
    for (int i = 0; i < 10; i++) { vref[i] = 5.0; vmax[i] = 8.0; }

    /* w_ref=0 退化权重：任何尺度都显式拒绝，不随舍入翻转 */
    const double scales[] = {1e-12, 1e-6, 1.0, 1e6, 1e12};
    for (size_t t = 0; t < sizeof(scales) / sizeof(scales[0]); t++) {
        PjqpConfig deg = cfg;
        deg.w_ref = 0.0; deg.w_a = scales[t]; deg.w_j = scales[t];
        CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &deg,
                               0.5, 10) == PJQP_ERR_INVALID,
              "speed w_ref=0 scale=%g must reject", scales[t]);
    }
    /* 只设 w_s_ref（预留字段）不生效：w_ref=0 仍拒绝 */
    PjqpConfig sref = cfg; sref.w_ref = 0.0; sref.w_s_ref = 10.0;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &sref,
                           0.5, 10) == PJQP_ERR_INVALID,
          "speed w_s_ref alone must not substitute w_ref");
    /* cfg 预留字段 NaN 同样拒绝 */
    PjqpConfig bad = cfg; bad.tol = NAN;
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 2.0, -2.0, &bad,
                           0.5, 10) == PJQP_ERR_INVALID,
          "speed NaN reserved cfg field");
    /* 输出别名拒绝 */
    CHECK(pjqp_speed_solve(s, s, a, vref, vmax, 2.0, -2.0, &cfg,
                           0.5, 10) == PJQP_ERR_INVALID,
          "speed aliased outputs");

    /* 纯制动 a_max<0：可行剖面不再恒 ERR_ITER，末点延续 a[N-2] */
    for (int i = 0; i < 10; i++) { vref[i] = 3.0; vmax[i] = 8.0; }
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, -0.5, -2.0, &cfg,
                           0.5, 10) == PJQP_OK, "speed pure braking rc");
    for (int i = 0; i < 10; i++) {
        CHECK(a[i] >= -2.0 - 1e-9 && a[i] <= -0.5 + 1e-9,
              "pure braking a[%d]=%g", i, a[i]);
        CHECK(v[i] >= 0.0, "pure braking v[%d]=%g", i, v[i]);
        if (i > 0) CHECK(s[i] >= s[i - 1] - 1e-9, "pure braking s mono");
    }
    CHECK(a[9] == a[8], "a[N-1] must continue a[N-2]: %g vs %g", a[9], a[8]);
    CHECK(s[0] == 0.0, "s[0] contract = 0");
}


/* R3：别名区间重叠 / speed 假阴性 / 相对容差（两席 8.8/8.8） */
static void test_r3_overlap_false_negative_relative_tol(void) {
    const double SENT = 777.0;
    /* smooth_2d 错位重叠 y_out=x_out+1：旧版只查同址，rc=OK 互覆 */
    double buf[32], raw[10];
    for (int i = 0; i < 32; i++) buf[i] = SENT;
    for (int i = 0; i < 10; i++) raw[i] = i;
    CHECK(pjqp_smooth_2d(buf, buf + 1, raw, raw, 1.0, 10) ==
          PJQP_ERR_INVALID, "smooth2d shifted overlap must reject");
    CHECK(sentinel_intact(buf, 32, SENT), "smooth2d overlap wrote output");
    CHECK(pjqp_smooth_2d(buf, buf + 9, raw, raw, 1.0, 10) ==
          PJQP_ERR_INVALID, "smooth2d tail overlap must reject");
    CHECK(sentinel_intact(buf, 32, SENT), "smooth2d tail overlap wrote");
    /* 相邻不重叠允许 */
    CHECK(pjqp_smooth_2d(buf, buf + 10, raw, raw, 1.0, 10) == PJQP_OK,
          "smooth2d adjacent outputs must allow");

    PjqpConfig cfg = PJQP_DEFAULT_PATH;
    cfg.w_a = 1.0; cfg.w_j = 1.0; cfg.w_ref = 1.0;
    /* path 三输出错位重叠先报 INVALID（不是 NOT_IMPLEMENTED） */
    for (int i = 0; i < 32; i++) buf[i] = SENT;
    CHECK(pjqp_path_solve(buf, buf + 1, buf + 20, raw, NULL, NULL,
                          0.1, &cfg, 10) == PJQP_ERR_INVALID,
          "path shifted overlap l/dl must reject");
    CHECK(pjqp_path_solve(buf, buf + 10, buf + 11, raw, NULL, NULL,
                          0.1, &cfg, 10) == PJQP_ERR_INVALID,
          "path shifted overlap dl/ddl must reject");
    CHECK(sentinel_intact(buf, 32, SENT), "path overlap wrote output");
    CHECK(pjqp_path_solve(buf, buf + 10, buf + 20, raw, NULL, NULL,
                          0.1, &cfg, 10) == PJQP_ERR_NOT_IMPLEMENTED,
          "path adjacent outputs must allow");

    /* speed 三输出错位重叠：旧版 rc=OK 且 s/v 互覆成假剖面 */
    double vref[10], vmax[10];
    for (int i = 0; i < 10; i++) { vref[i] = 5.0; vmax[i] = 8.0; }
    for (int i = 0; i < 32; i++) buf[i] = SENT;
    CHECK(pjqp_speed_solve(buf, buf + 1, buf + 20, vref, vmax,
                           2.0, -2.0, &cfg, 0.5, 10) == PJQP_ERR_INVALID,
          "speed shifted overlap s/v must reject");
    CHECK(pjqp_speed_solve(buf, buf + 10, buf + 11, vref, vmax,
                           2.0, -2.0, &cfg, 0.5, 10) == PJQP_ERR_INVALID,
          "speed shifted overlap v/a must reject");
    CHECK(sentinel_intact(buf, 32, SENT), "speed overlap wrote output");
    CHECK(pjqp_speed_solve(buf, buf + 10, buf + 20, vref, vmax,
                           2.0, -2.0, &cfg, 0.5, 10) == PJQP_OK,
          "speed adjacent outputs must allow");

    /* 假阴性锁定：可行剖面存在（v0=50、a 恒 -5）仍 ERR_ITER，
     * 契约明说 ERR_ITER 不是不可行证明；失败不写输出。 */
    double s[10], v[10], a[10];
    for (int i = 0; i < 10; i++) {
        vref[i] = 1.0; vmax[i] = 100.0; s[i] = v[i] = a[i] = SENT;
    }
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, -5.0, -10.0,
                           &cfg, 1.0, 10) == PJQP_ERR_ITER,
          "speed documented false negative");
    CHECK(sentinel_intact(s, 10, SENT) && sentinel_intact(v, 10, SENT) &&
          sentinel_intact(a, 10, SENT), "false negative wrote output");

    /* 小尺度：违反 9.9e-11 相对 v_max=1e-10 是 99%，旧绝对容差
     * 1e-9 会吞掉报 OK；相对容差必须显式失败。 */
    for (int i = 0; i < 10; i++) {
        vref[i] = 1e-10; vmax[i] = i ? 0.0 : 1e-10;
        s[i] = v[i] = a[i] = SENT;
    }
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 1e-9, -1e-12,
                           &cfg, 1.0, 10) == PJQP_ERR_ITER,
          "small-scale relative violation must not be swallowed");
    CHECK(sentinel_intact(s, 10, SENT), "small-scale failure wrote output");

    /* 大尺度：v_max 阶梯降 0.5（相对 5e-13）、减速度下限 -0.01，
     * 回推超出上界约 0.49，相对容差 1e-12 内应放行；
     * 旧绝对容差 1e-9 会误拒。 */
    PjqpConfig flat = cfg; flat.w_a = 0.0; flat.w_j = 0.0;
    for (int i = 0; i < 10; i++) {
        vref[i] = 1e12; vmax[i] = i ? 1e12 - 0.5 : 1e12;
    }
    CHECK(pjqp_speed_solve(s, v, a, vref, vmax, 1.0, -0.01,
                           &flat, 1.0, 10) == PJQP_OK,
          "large-scale relative tolerance must allow");
    for (int i = 0; i < 10; i++)
        CHECK(v[i] <= vmax[i] + 1e-12 * vmax[i],
              "large-scale v[%d] excess beyond relative tol", i);
}

int main(void) {
    test_random_spd_residual();
    test_smooth_vs_dense();
    test_failure_semantics();
    test_path_not_implemented();
    test_speed();
    test_extreme_and_alias();
    test_path_validation_r2();
    test_speed_r2();
    test_r3_overlap_false_negative_relative_tol();
    if (failures) {
        printf("test_pjqp: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pjqp: all passed\n");
    return 0;
}
