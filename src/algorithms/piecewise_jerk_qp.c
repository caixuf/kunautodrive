/**
 * piecewise_jerk_qp.c — 带状平滑求解器实现（Path/Speed 为未完契约）
 *
 * 参考线平滑的低维可复用求解器。数值方法：banded LDLᵀ。
 *
 * 失败语义（2026-12-18 ⑮第一刀收口）：
 *   - 入口校验 NULL / N / 权重 / 输入有限性，非法返回 PJQP_ERR_INVALID；
 *   - LDLᵀ 遇到 D ≤ 0 或非有限返回 PJQP_ERR_SINGULAR（矩阵非正定）；
 *   - 所有入口失败时不写输出（调用方哨兵/旧值保持不变），成功才整段写出；
 *   - pjqp_path_solve 未实现，显式返回 PJQP_ERR_NOT_IMPLEMENTED，不产假解
 *     （原实现只做缩放+投影、dl/ddl 恒 0，且接口无 ds 参数，
 *      l'/l'' 的量纲无从定义，真求解需先补契约，见头文件）。
 *
 * 设计约束：
 *   - 零动态分配
 *   - 固定规模上限 N ≤ PJQP_MAX_N
 */

#include "piecewise_jerk_qp.h"
#include <math.h>
#include <string.h>

static int all_finite(const double* v, int N) {
    for (int i = 0; i < N; i++)
        if (!isfinite(v[i])) return 0;
    return 1;
}

/* 输出区间 [p,p+N) 与 [q,q+N) 是否重叠（含错位重叠，不只同址）。
 * 用 uintptr_t 比较避免跨对象指针关系运算的 UB；调用方须先校验
 * N 在合法范围，区间字节数才不会溢出。相邻（q=p+N）不算重叠。 */
static int ranges_overlap(const double* p, const double* q, int N) {
    uintptr_t ps = (uintptr_t)p, qs = (uintptr_t)q;
    uintptr_t bytes = (uintptr_t)N * sizeof(double);
    return ps < qs + bytes && qs < ps + bytes;
}

/* PjqpConfig 全字段校验（path/speed 共用，语义见头文件）：
 * 全部有限、权重非负、max_iter/tol 非负。预留字段同样校验，
 * 不许 NaN cfg 混进 NOT_IMPLEMENTED / 求解路径。 */
static int cfg_valid(const PjqpConfig* cfg) {
    const double w[] = {cfg->w_l, cfg->w_dl, cfg->w_ddl, cfg->w_dddl,
                        cfg->w_ref, cfg->w_a, cfg->w_j, cfg->w_s_ref};
    for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++)
        if (!isfinite(w[i]) || w[i] < 0.0) return 0;
    if (!isfinite(cfg->max_iter) || cfg->max_iter < 0.0) return 0;
    if (!isfinite(cfg->tol) || cfg->tol < 0.0) return 0;
    return 1;
}

/* ================================================================== */
/*  五对角 LDLᵀ 分解                                                   */
/* ================================================================== */

/**
 * 对称五对角矩阵 LDLᵀ 分解（要求正定）。
 *
 * 输入 LD[5][N]:
 *   LD[0][i] = A[i][i]       (main diag)
 *   LD[1][i] = A[i][i-1]     (first sub-diag, i>=1)
 *   LD[2][i] = A[i][i-2]     (second sub-diag, i>=2)
 *   LD[3][*], LD[4][*] 输入忽略，输出清零（对称带无需另存上三角）。
 *
 * 输出 LD[5][N]:
 *   LD[0][i] = D[i]
 *   LD[1][i] = L[i][i-1]
 *   LD[2][i] = L[i][i-2]
 *
 * 递推公式（i 从 0..N-1）：
 *   L[i][i-2] = A[i][i-2] / D[i-2]                              (i>=2)
 *   L[i][i-1] = (A[i][i-1] - L[i][i-2]*L[i-1][i-2]*D[i-2])
 *               / D[i-1]                                        (i>=1)
 *   D[i] = A[i][i] - L[i][i-1]²*D[i-1] - L[i][i-2]²*D[i-2]
 *
 * 注意存储约定：L[i-1][i-2] 存在 LD[1][i-1]（LD[1][k] = L[k][k-1]），
 * 不是 LD[1][i-2]。原实现此处索引错位，残差可达 1e1 量级
 * （test_pjqp 残差用例锁定）。
 *
 * 失败（NULL / N 越界 / 输入非有限 / D 非正定）时 LD 保持原样不写。
 */
int pjqp_banded_ldlt(double LD[5][PJQP_MAX_N], int N) {
    if (!LD) return PJQP_ERR_INVALID;
    if (N < 1 || N > PJQP_MAX_N) return PJQP_ERR_N;
    for (int i = 0; i < N; i++) {
        if (!isfinite(LD[0][i])) return PJQP_ERR_INVALID;
        if (i >= 1 && !isfinite(LD[1][i])) return PJQP_ERR_INVALID;
        if (i >= 2 && !isfinite(LD[2][i])) return PJQP_ERR_INVALID;
    }

    /* 在副本上分解，成功才写回：失败不留半成品因子。 */
    double F[5][PJQP_MAX_N];
    memset(F, 0, sizeof(F));
    for (int i = 0; i < N; i++) {
        double a_diag = LD[0][i];
        double t1 = (i >= 1) ? LD[1][i] : 0.0;  /* A[i][i-1] */
        double t2 = (i >= 2) ? LD[2][i] : 0.0;  /* A[i][i-2] */

        double l_i_i2 = (i >= 2) ? t2 / F[0][i-2] : 0.0;

        double l_i_i1 = 0.0;
        if (i >= 1) {
            double corr = 0.0;
            if (i >= 2)
                corr = l_i_i2 * F[1][i-1] /* L[i-1][i-2] */
                       * F[0][i-2];       /* D[i-2] */
            l_i_i1 = (t1 - corr) / F[0][i-1];
        }

        double D_i = a_diag;
        if (i >= 1) D_i -= l_i_i1 * l_i_i1 * F[0][i-1];
        if (i >= 2) D_i -= l_i_i2 * l_i_i2 * F[0][i-2];

        /* 正定检查：D 必须为正有限数。负 D / NaN D 一律奇异，
         * 不再像旧实现那样只查 |D|<1e-15 把负定/NaN 放行。 */
        if (!isfinite(D_i) || D_i <= 0.0) return PJQP_ERR_SINGULAR;
        if (!isfinite(l_i_i1) || !isfinite(l_i_i2))
            return PJQP_ERR_SINGULAR;

        F[0][i] = D_i;
        if (i >= 1) F[1][i] = l_i_i1;
        if (i >= 2) F[2][i] = l_i_i2;
    }

    /* 只写回列 < N 的 5 行；列 >= N 是调用方数据，原样保留
     * （整块 memcpy 会清零列 >= N，R2 收窄写回范围）。 */
    for (int r = 0; r < 5; r++)
        memcpy(LD[r], F[r], (size_t)N * sizeof(double));
    return PJQP_OK;
}

/* ================================================================== */
/*  回代                                                                */
/* ================================================================== */

int pjqp_banded_solve(double* x, const double* b,
                      const double LD[5][PJQP_MAX_N], int N) {
    if (!x || !b || !LD) return PJQP_ERR_INVALID;
    if (N < 1 || N > PJQP_MAX_N) return PJQP_ERR_N;
    if (!all_finite(b, N)) return PJQP_ERR_INVALID;
    for (int i = 0; i < N; i++) {
        if (!isfinite(LD[0][i]) || LD[0][i] <= 0.0)
            return PJQP_ERR_SINGULAR;
        if (i >= 1 && !isfinite(LD[1][i])) return PJQP_ERR_SINGULAR;
        if (i >= 2 && !isfinite(LD[2][i])) return PJQP_ERR_SINGULAR;
    }

    /* 前代 L·z = b（L 单位下三角，带宽 2） */
    double z[PJQP_MAX_N];
    for (int i = 0; i < N; i++) {
        double s = b[i];
        if (i >= 1) s -= LD[1][i] * z[i-1];
        if (i >= 2) s -= LD[2][i] * z[i-2];
        z[i] = s;
    }

    /* D⁻¹·y = z */
    double y[PJQP_MAX_N];
    for (int i = 0; i < N; i++)
        y[i] = z[i] / LD[0][i];

    /* 回代 Lᵀ·x = y，先写临时量，全部有限才写出。 */
    double tmp[PJQP_MAX_N];
    for (int i = N - 1; i >= 0; i--) {
        double s = y[i];
        if (i + 1 < N) s -= LD[1][i+1] * tmp[i+1];
        if (i + 2 < N) s -= LD[2][i+2] * tmp[i+2];
        tmp[i] = s;
    }
    if (!all_finite(tmp, N)) return PJQP_ERR_SINGULAR;

    memcpy(x, tmp, (size_t)N * sizeof(double));
    return PJQP_OK;
}

/* ================================================================== */
/*  Hessian 构造（差分算子外积累加，端点自然正确）                      */
/* ================================================================== */

/**
 * 把 scale · D₂ᵀD₂ 累加进五对角带存储 LD[0..2]。
 * D₂ 第 j 行（j=0..N-3）：x_j − 2x_{j+1} + x_{j+2}。
 * 逐行外积累加，端点对角自然得到 [1,5,6,…,5,1]、
 * 首个次对角 −2、内部 −4、末个 −2，不再手写端点公式。
 * 调用方须先把 LD 清零（或已含其它项，本函数只累加）。
 */
static void add_d2t_d2(double LD[5][PJQP_MAX_N], int N, double scale) {
    static const double c[3] = {1.0, -2.0, 1.0};
    for (int j = 0; j + 2 < N; j++) {
        for (int a = 0; a < 3; a++) {
            for (int b = 0; b <= a; b++) {
                /* A[j+a][j+b]，带内偏移 a-b ∈ {0,1,2} */
                LD[a - b][j + a] += scale * c[a] * c[b];
            }
        }
    }
}

/** 把 scale · D₁ᵀD₁ 累加进带存储。D₁ 第 j 行：x_{j+1} − x_j。 */
static void add_d1t_d1(double LD[5][PJQP_MAX_N], int N, double scale) {
    for (int j = 0; j + 1 < N; j++) {
        LD[0][j]     += scale;
        LD[0][j + 1] += scale;
        LD[1][j + 1] -= scale;  /* A[j+1][j] */
    }
}

/* ================================================================== */
/*  参考线平滑（无约束版）                                               */
/* ================================================================== */

int pjqp_smooth_1d(double* x, const double* x_raw, double w_raw, int N) {
    if (!x || !x_raw) return PJQP_ERR_INVALID;
    if (N < 3 || N > PJQP_MAX_N) return PJQP_ERR_N;
    /* w_raw 必须为正：w=0 时 Hessian=D₂ᵀD₂ 半正定奇异（线性零空间），
     * 负权重更无意义。一律显式拒绝，不静默替换默认。 */
    if (!isfinite(w_raw) || w_raw <= 0.0) return PJQP_ERR_INVALID;
    if (!all_finite(x_raw, N)) return PJQP_ERR_INVALID;

    /* Hessian A = D₂ᵀD₂ + w_raw·I（正定五对角） */
    double LD[5][PJQP_MAX_N];
    memset(LD, 0, sizeof(LD));
    add_d2t_d2(LD, N, 1.0);
    for (int i = 0; i < N; i++)
        LD[0][i] += w_raw;

    int rc = pjqp_banded_ldlt(LD, N);
    if (rc != PJQP_OK) return rc;

    double b[PJQP_MAX_N];
    for (int i = 0; i < N; i++)
        b[i] = w_raw * x_raw[i];

    /* banded_solve 成功才写 x，失败 x 不变。 */
    return pjqp_banded_solve(x, b, LD, N);
}

int pjqp_smooth_2d(double* x_out, double* y_out,
                   const double* x_raw, const double* y_raw,
                   double w_raw, int N) {
    if (!x_out || !y_out || !x_raw || !y_raw) return PJQP_ERR_INVALID;
    if (N < 3 || N > PJQP_MAX_N) return PJQP_ERR_N;
    if (ranges_overlap(x_out, y_out, N))
        return PJQP_ERR_INVALID;  /* 两维输出区间重叠互相覆盖 */

    /* 两维都先解到临时量：任一维失败，两维输出都不写，
     * 不再出现一维新值一维旧值的半成品；错误码透传真实原因，
     * 不再把 ERR_N/ERR_INVALID 掩盖成 ERR_SINGULAR。 */
    double tx[PJQP_MAX_N], ty[PJQP_MAX_N];
    int rc = pjqp_smooth_1d(tx, x_raw, w_raw, N);
    if (rc != PJQP_OK) return rc;
    rc = pjqp_smooth_1d(ty, y_raw, w_raw, N);
    if (rc != PJQP_OK) return rc;

    memcpy(x_out, tx, (size_t)N * sizeof(double));
    memcpy(y_out, ty, (size_t)N * sizeof(double));
    return PJQP_OK;
}

/* ================================================================== */
/*  Path QP（SL）—— 未实现，显式报错                                   */
/* ================================================================== */

/**
 * 未实现。原实现是假 QP：只做 l = w_ref/(w_ref+w_l)·l_ref 缩放+投影，
 * dl/ddl 恒 0，w_dl/w_ddl/w_dddl/max_iter/tol 全未用，box 投影仅双界
 * 同时非空才做、l_low>l_up 产出违反下界的解、NULL 直接解引用，
 * 却返回 PJQP_OK。且接口没有 ds（采样间距）参数，l'/l'' 量纲
 * 无从定义，契约本身不成立，无法在不改接口的前提下真求解。
 *
 * 本刀选择明示未实现：校验参数后返回 PJQP_ERR_NOT_IMPLEMENTED，
 * 输出一律不写。全仓无调用方（2026-12-18 核），无活路径受影响。
 * 真实现前置：接口补 ds 与初值 l0/dl0/ddl0、权重语义钉死，
 * 再用带 box 约束的 active-set / 投影 Newton 求解并补 KKT 残差测试。
 */
int pjqp_path_solve(double* l_out, double* dl_out, double* ddl_out,
                    const double* l_ref,
                    const double* l_low, const double* l_up,
                    double ddl_max,
                    const PjqpConfig* cfg, int N) {
    if (!l_out || !dl_out || !ddl_out || !l_ref || !cfg)
        return PJQP_ERR_INVALID;
    if (N < 3 || N > PJQP_MAX_N) return PJQP_ERR_N;
    if (ranges_overlap(l_out, dl_out, N) ||
        ranges_overlap(l_out, ddl_out, N) ||
        ranges_overlap(dl_out, ddl_out, N))
        return PJQP_ERR_INVALID;
    if (!isfinite(ddl_max) || ddl_max < 0.0) return PJQP_ERR_INVALID;
    if (!cfg_valid(cfg)) return PJQP_ERR_INVALID;
    if (!all_finite(l_ref, N)) return PJQP_ERR_INVALID;
    if (l_low && !all_finite(l_low, N)) return PJQP_ERR_INVALID;
    if (l_up && !all_finite(l_up, N)) return PJQP_ERR_INVALID;
    if (l_low && l_up) {
        for (int i = 0; i < N; i++)
            if (l_low[i] > l_up[i]) return PJQP_ERR_INVALID;
    }
    return PJQP_ERR_NOT_IMPLEMENTED;
}

/* ══════════════════════════════════════════════════════════════ */
/*  Speed 启发式 — 五对角无约束求解 + 投影修正，非 QP 最优解        */
/* ══════════════════════════════════════════════════════════════ */

/**
 * 无约束部分是真求解：min (w_ref/2)Σ(v−v_ref)²
 *   + (w_a/(2dt²))Σ(v_{i+1}−v_i)² + (w_j/(2dt⁴))Σ(v_{i+2}−2v_{i+1}+v_i)²
 * 的正规方程 H·v=b，H 用差分外积累加构造（端点正确、各项同尺度；
 * 旧实现 jerk 对角端点恒 6 且与加速度项差一个 2 倍尺度）。
 *
 * box/加速度约束仍是投影+顺序修正启发式，不是约束 QP 的精确解；
 * 但修正后逐项复核 v∈[0,v_max]、a∈[a_min,a_max]、s 单调，
 * 任一违反返回 PJQP_ERR_ITER 且不写输出——不再产出违反约束的
 * PJQP_OK 假解。注意 ERR_ITER 是启发式假阴性面：只表示没找到
 * 可行剖面，不是不可行证明（无后向修复，例见头文件）。
 * 权重非法显式拒绝，不再静默替换默认值。
 * 全仓无调用方（2026-12-18 核）。
 */
int pjqp_speed_solve(double* s_out, double* v_out, double* a_out,
                     const double* v_ref, const double* v_max,
                     double a_max, double a_min,
                     const PjqpConfig* cfg, double dt, int N) {
    if (!s_out || !v_out || !a_out || !v_ref || !cfg)
        return PJQP_ERR_INVALID;
    if (N < 2 || N > PJQP_MAX_N) return PJQP_ERR_N;
    if (ranges_overlap(s_out, v_out, N) ||
        ranges_overlap(s_out, a_out, N) ||
        ranges_overlap(v_out, a_out, N))
        return PJQP_ERR_INVALID;
    if (!cfg_valid(cfg)) return PJQP_ERR_INVALID;
    if (!isfinite(dt) || dt <= 0.0) return PJQP_ERR_INVALID;
    if (!isfinite(a_max) || !isfinite(a_min) || a_min > a_max)
        return PJQP_ERR_INVALID;
    if (!all_finite(v_ref, N)) return PJQP_ERR_INVALID;
    if (v_max) {
        if (!all_finite(v_max, N)) return PJQP_ERR_INVALID;
        for (int i = 0; i < N; i++)
            if (v_max[i] < 0.0) return PJQP_ERR_INVALID;
    }
    const double w_a   = cfg->w_a;
    const double w_j   = cfg->w_j;
    const double w_ref = cfg->w_ref;
    /* w_ref 必须 > 0：w_ref=0 时 Hessian 有常数零空间（理论奇异），
     * 实测随权重尺度在 SINGULAR/OK 间翻转、解由舍入决定。
     * 显式拒绝，不靠 LDLᵀ 撞运气。w_a/w_j 非负已由 cfg_valid 保证。 */
    if (w_ref <= 0.0) return PJQP_ERR_INVALID;

    const double dt2 = dt * dt;
    const double dt4 = dt2 * dt2;

    double LD[5][PJQP_MAX_N];
    memset(LD, 0, sizeof(LD));
    double b[PJQP_MAX_N];
    for (int i = 0; i < N; i++) {
        LD[0][i] = w_ref;
        b[i] = w_ref * v_ref[i];
    }
    add_d1t_d1(LD, N, w_a / dt2);
    add_d2t_d2(LD, N, w_j / dt4);

    int rc = pjqp_banded_ldlt(LD, N);
    if (rc != PJQP_OK) return rc;

    double v[PJQP_MAX_N];
    rc = pjqp_banded_solve(v, b, LD, N);
    if (rc != PJQP_OK) return rc;

    /* 投影到 [0, v_max] */
    for (int i = 0; i < N; i++) {
        if (v[i] < 0.0) v[i] = 0.0;
        if (v_max && v[i] > v_max[i]) v[i] = v_max[i];
    }

    /* a_i = (v_{i+1}−v_i)/dt 裁剪到 [a_min, a_max]，再回推 v。 */
    double a[PJQP_MAX_N];
    for (int i = 0; i < N - 1; i++) {
        a[i] = (v[i+1] - v[i]) / dt;
        if (a[i] > a_max) a[i] = a_max;
        if (a[i] < a_min) a[i] = a_min;
    }
    /* 末点加速度延续 a[N-2]（契约明说）：写死 0 是发明值，
     * a_max<0 纯制动配置会因此恒 ERR_ITER 误拒可行剖面。 */
    a[N-1] = a[N-2];
    for (int i = 0; i < N - 1; i++)
        v[i+1] = v[i] + a[i] * dt;

    /* 前向积分 s（临时量，复核通过才写出） */
    double s[PJQP_MAX_N];
    s[0] = 0.0;
    for (int i = 0; i < N - 1; i++)
        s[i+1] = s[i] + v[i] * dt + 0.5 * a[i] * dt2;

    /* 约束复核：顺序修正可能把 v 推出 [0,v_max] 或让 s 不单调，
     * 违反即显式失败，不写输出。容差为相对尺度 1e-12（按各约束
     * 量级缩放），只吸收浮点回推/累积误差：绝对 1e-9 在大尺度
     * 剖面误拒、在小尺度剖面吞掉相对显著的违反（R3 两席）。 */
    if (!all_finite(v, N) || !all_finite(a, N) || !all_finite(s, N))
        return PJQP_ERR_ITER;
    const double step_v = fmax(fabs(a_min), fabs(a_max)) * dt;
    for (int i = 0; i < N; i++) {
        double tol_v = 1e-12 * fmax(fabs(v[i]), step_v);
        if (v[i] < -tol_v) return PJQP_ERR_ITER;
        if (v_max) {
            double tol_up = 1e-12 * fmax(fmax(v_max[i], fabs(v[i])),
                                         step_v);
            if (v[i] > v_max[i] + tol_up) return PJQP_ERR_ITER;
        }
        double tol_a = 1e-12 * fmax(fabs(a[i]),
                                    fmax(fabs(a_min), fabs(a_max)));
        if (a[i] < a_min - tol_a || a[i] > a_max + tol_a)
            return PJQP_ERR_ITER;
        if (i > 0) {
            double tol_s = 1e-12 * fmax(fmax(fabs(s[i]), fabs(s[i-1])),
                                        fabs(v[i-1] * dt));
            if (s[i] < s[i-1] - tol_s) return PJQP_ERR_ITER;
        }
    }

    memcpy(s_out, s, (size_t)N * sizeof(double));
    memcpy(v_out, v, (size_t)N * sizeof(double));
    memcpy(a_out, a, (size_t)N * sizeof(double));
    return PJQP_OK;
}
