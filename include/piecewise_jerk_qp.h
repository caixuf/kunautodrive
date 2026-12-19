#ifndef PIECEWISE_JERK_QP_H
#define PIECEWISE_JERK_QP_H

/**
 * @file piecewise_jerk_qp.h
 * @brief 带状平滑求解器 — 参考线平滑为真实现，Path/Speed 为未完契约
 *
 * 针对 piecewise-jerk 五对角 Hessian 优化的 banded LDLᵀ 求解。
 * 本文件**没有** box 约束 active-set 求解器，不要按 QP 求解器引用。
 *
 * 三个条目的真实状态：
 *   1. 参考线平滑（真实现）：min Σ‖p_{i-1}−2p_i+p_{i+1}‖² + w Σ‖p_i−p_raw_i‖²
 *   2. Path QP (SL)：**未实现**（已 deprecated，见 pjqp_path_solve）
 *   3. Speed（启发式，非 QP 最优解）：无约束正规方程真求解 +
 *      投影/顺序修正，见 pjqp_speed_solve 的降格契约
 *
 * 数值方法：banded LDLᵀ（无约束部分真求解）
 * 确定性：失败有确定返回码，失败时不写输出
 *
 * 现状（2026-12-18 ⑮第一刀 + R2 契约收口）：pjqp_smooth_1d/2d 与
 * 带状求解器为真实现；pjqp_path_solve 未实现，显式返回
 * PJQP_ERR_NOT_IMPLEMENTED（接口无 ds 参数、l'/l'' 量纲未定义，
 * 补契约前不产假解）；pjqp_speed_solve 是启发式可行投影，
 * 不是约束 QP 的最小化解，修正后违反约束显式返回 PJQP_ERR_ITER。
 *
 * 设计约束：
 *   - 零动态分配（求解器在工作空间上操作）
 *   - 固定规模上限（N ≤ 200 点）
 *   - 单次求解亚毫秒级
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 常量 ─────────────────────────────────────────────────── */

#define PJQP_MAX_N 200  /**< 最大点数 */

/* ── 返回码 ────────────────────────────────────────────────── */

#define PJQP_OK            0   /**< 求解成功 */
#define PJQP_ERR_N         1   /**< N 超出上限 */
#define PJQP_ERR_SINGULAR  2   /**< Hessian 奇异（接触边界极多时） */
#define PJQP_ERR_ITER      3   /**< 启发式未找到可行剖面（非不可行证明，见 speed 契约） */
#define PJQP_ERR_INVALID   4   /**< 参数非法：NULL / 权重非正或非有限 / 输入非有限 */
#define PJQP_ERR_NOT_IMPLEMENTED 5 /**< 未实现（path QP），不产假解 */

/** 未实现 API 的 deprecation 标记：调用方忽略返回码就会用未初始化输出，
 *  与本模块要堵的假成功同型，故编译期显式告警。 */
#if defined(__GNUC__) || defined(__clang__)
#define PJQP_DEPRECATED(msg) __attribute__((deprecated(msg)))
#else
#define PJQP_DEPRECATED(msg)
#endif

/* ── 参考线平滑（无约束版本，只用软惩罚） ────────────────── */

/**
 * 参考线平滑 1D 求解。
 *
 * min  Σ_{i=1}^{N-2} (x_{i-1} − 2x_i + x_{i+1})²
 *      + w_raw Σ (x_i − x_raw_i)²
 *
 * Hessian = D₂ᵀD₂ + w_raw·I, 五对角（bandwidth=2）, 正定。
 * 单次 LDLᵀ 分解 + 回代，O(N·bw²)。
 *
 * 别名：x 与 x_raw 可任意重叠（含错位重叠如 x=x_raw+1，不只
 * 同址原地平滑）——x_raw 在写出前已整段读入右端临时量，
 * 成功才整段写 x，机制上安全（R3 评审指出声明窄于机制，补齐）。
 * 适用域：w_raw 极小（→0）时 Hessian 趋奇异、解趋线性拟合，
 * w_raw 极大时解趋原始序列；两者都返回有限解或显式错误码，
 * 不产 NaN/Inf 假解（极端尺度用例见 test_pjqp）。坐标量级
 * 极大（~1e150）时相对精度由 double 消去决定，调用方自行评估。
 *
 * @param x         输出：平滑后序列 [N]
 * @param x_raw     输入：原始序列 [N]
 * @param w_raw     原始点权重（越大越不光滑，必须 > 0 且有限）
 * @param N         点数（3 ≤ N ≤ PJQP_MAX_N）
 * @return          PJQP_OK，或 PJQP_ERR_N / PJQP_ERR_INVALID /
 *                  PJQP_ERR_SINGULAR；失败时 x 不写
 */
int pjqp_smooth_1d(double* x, const double* x_raw, double w_raw, int N);

/**
 * 参考线平滑 2D（x, y 独立求解）。
 *
 * 别名：输出可与任一输入重叠（两维先解临时量、成功才整段写出）；
 * 但两输出区间 [x_out,x_out+N) 与 [y_out,y_out+N) 不得有任何重叠
 * （含错位重叠如 y_out=x_out+1，不只同址），否则 PJQP_ERR_INVALID
 * 且两输出都不写。相邻不重叠（y_out=x_out+N）允许。
 *
 * @param x_out     输出：平滑后 X [N]
 * @param y_out     输出：平滑后 Y [N]
 * @param x_raw     输入：原始 X [N]
 * @param y_raw     输入：原始 Y [N]
 * @param w_raw     原始点权重
 * @param N         点数
 * @return          PJQP_OK 或具体错误码（透传，不掩盖）；
 *                  任一维失败两维输出都不写
 */
int pjqp_smooth_2d(double* x_out, double* y_out,
                    const double* x_raw, const double* y_raw,
                    double w_raw, int N);

/* ── 带状 LDLᵀ 求解器（低阶 API，可复用） ───────────────── */

/**
 * 对称五对角矩阵的带状 LDLᵀ 分解 + 求解。
 *
 * 矩阵 A ∈ R^{N×N}, 非零对角带 A[i][i], A[i][i±1], A[i][i±2]
 * 存储格式（LAPACK 风格）：L 和 D 压缩在 LD[5][N]
 * 输入：LD[0][i]=A[i][i]，LD[1][i]=A[i][i-1]，LD[2][i]=A[i][i-2]，
 *       LD[3][*]/LD[4][*] 忽略。
 * 输出：LD[0][i]=D[i]，LD[1][i]=L[i][i-1]，LD[2][i]=L[i][i-2]，
 *       LD[3][i]/LD[4][i] 清零（对称带不另存上三角）。
 * 写回范围：只写列 i < N 的 5 行；列 ≥ N 的调用方数据原样保留
 * （R2 前整块 5×PJQP_MAX_N 写回会清零列 ≥ N，已收窄）。
 * 失败时整个 LD 不写。
 *
 * @param LD        [inout] 5×N 带状存储，输入 A，输出 LDLᵀ 因子
 * @param N         矩阵维度（1..PJQP_MAX_N）
 * @return          PJQP_OK；非正定（D≤0/非有限）PJQP_ERR_SINGULAR，
 *                  参数非法 PJQP_ERR_INVALID / PJQP_ERR_N；失败 LD 不写
 */
int pjqp_banded_ldlt(double LD[5][PJQP_MAX_N], int N);

/**
 * LDLᵀ 回代求解 A·x = b。
 * 须在 pjqp_banded_ldlt 之后调用。别名：x 与 b 可任意重叠
 * （含错位，b 在写出前已消费、成功才整段写 x）；但 x、b
 * 均不得与 LD 的存储区间重叠——LD 在整个回代期间持续被读，
 * x 指向 LD 行内会在写出时改坏因子矩阵（结果本身正确但
 * 因子被毁，后续复用 LD 求解将静默出错），b 指向 LD 行内
 * 读到的是因子值而非右端项。调用方自担，此面不做运行时检查。
 *
 * @param x         输出解向量 [N]
 * @param b         右端项 [N]
 * @param LD        LDLᵀ 因子（来自 pjqp_banded_ldlt）
 * @param N         维度
 * @return          PJQP_OK 或错误码；失败时 x 不写
 */
int pjqp_banded_solve(double* x, const double* b,
                        const double LD[5][PJQP_MAX_N], int N);

/* ── 带 box 约束的 path QP（SL 坐标系） ──────────────────── */

/**
 * 配置参数。字段语义逐个钉死（R2）——「设了没用」必须明说，
 * 不许调用方以为生效：
 *
 * 校验口径（path/speed 共用）：全部字段必须有限；权重字段
 * （w- 前缀）必须 >= 0；max_iter/tol 必须 >= 0。任一不满足返回
 * PJQP_ERR_INVALID，先于 NOT_IMPLEMENTED / 求解。
 */
typedef struct {
    /* Path 权重：path 未实现，仅做有限性/非负校验，不参与任何求解 */
    double w_l;        /**< [path 预留] 横向偏移权重，未使用 */
    double w_dl;       /**< [path 预留] 横向速度权重，未使用 */
    double w_ddl;      /**< [path 预留] 横向加速度权重，未使用 */
    double w_dddl;     /**< [path 预留] 横向加加速度权重，未使用 */
    double w_ref;      /**< [speed 使用] 速度参考跟踪权重，必须 > 0；
                            path 语义下为参考线跟踪权重（预留） */
    /* Speed 权重 */
    double w_a;        /**< [speed 使用] 加速度权重，>= 0 */
    double w_j;        /**< [speed 使用] 加加速度权重，>= 0 */
    double w_s_ref;    /**< [预留，未使用] 位置参考权重；speed 实际用
                            w_ref 跟踪 v_ref，只设 w_s_ref 不会生效 */
    /* Common */
    double max_iter;   /**< [预留，未使用] 无迭代求解器，勿依赖 */
    double tol;        /**< [预留，未使用] 复核容差为内部相对尺度 1e-12 */
} PjqpConfig;

/**
 * 默认路径 QP 配置（平滑适中）。
 */
static const PjqpConfig PJQP_DEFAULT_PATH = {
    .w_l    = 0.0,
    .w_dl   = 1.0,
    .w_ddl  = 10.0,
    .w_dddl = 100.0,
    .w_ref  = 5.0,
    .w_a    = 1.0,
    .w_j    = 10.0,
    .w_s_ref = 0.0,
    .max_iter = 50,
    .tol    = 1e-6,
};

/**
 * Path QP 求解。**未实现且已 deprecated**：全参数校验后返回
 * PJQP_ERR_NOT_IMPLEMENTED，输出不写。原实现为缩放+投影假 QP
 * （dl/ddl 恒 0）已移除；接口缺 ds 与初值，补契约后才能真求解。
 * 以下为目标问题陈述，非已实现语义。调用方若忽略返回码将使用
 * 未初始化输出，故编译期 deprecated 告警；新代码不要调用。
 *
 * min  Σ(w_l*l_i² + w_dl*l'_i² + w_ddl*l''_i² + w_dddl*l'''_i²)
 *      + w_ref Σ(l_i − l_ref_i)²
 *
 * s.t. l_low_i ≤ l_i ≤ l_up_i,  |l''_i| ≤ kappa_max
 *
 * 校验口径：cfg 全部字段有限且权重非负（见 PjqpConfig）、
 * ddl_max 有限且 >= 0、l_ref/l_low/l_up 有限、l_low <= l_up、
 * 三个输出区间两两不得重叠（含错位重叠，不只同址）；
 * 任一不满足先报 PJQP_ERR_INVALID。
 *
 * @param l_out     输出：平滑后 l [N]（永不写）
 * @param dl_out    输出：平滑后 l' [N]（永不写）
 * @param ddl_out   输出：平滑后 l'' [N]（永不写）
 * @param l_ref     参考线 l [N]
 * @param l_low     l 下界 [N]（可为 NULL）
 * @param l_up      l 上界 [N]（可为 NULL）
 * @param ddl_max   最大 l''（曲率约束，必须有限且 >= 0）
 * @param cfg       配置参数
 * @param N         点数（3 ≤ N ≤ PJQP_MAX_N）
 * @return          PJQP_ERR_NOT_IMPLEMENTED（参数非法时先报
 *                  PJQP_ERR_INVALID / PJQP_ERR_N）；永不返回假解
 */
PJQP_DEPRECATED("pjqp_path_solve not implemented; returns PJQP_ERR_NOT_IMPLEMENTED")
int pjqp_path_solve(double* l_out, double* dl_out, double* ddl_out,
                     const double* l_ref,
                     const double* l_low, const double* l_up,
                     double ddl_max,
                     const PjqpConfig* cfg, int N);

/* ── Speed 启发式投影（ST 坐标系，非 QP 最优解） ────────── */

/**
 * Speed 速度剖面启发式（**不是约束 QP 求解器**，R2 降格明说）。
 *
 * 无约束部分真求解正规方程：
 *   min  w_a Σ(a_i²) + w_j Σ(j_i²) + w_ref Σ(v_i − v_ref_i)²
 * 随后 box/加速度约束用投影+顺序修正启发式处理，修正后逐项
 * 复核，违反返回 PJQP_ERR_ITER 且不写输出。结果是**可行但
 * 不保证最优**的剖面，不满足 KKT 条件，勿按 QP 解引用。
 *
 * 契约细节（此前未声明，R2 钉死）：
 *   - 无 s0/v0 入参：s_out[0] 恒为 0，v[0] 由求解决定，
 *     调用方需要初值约束时本 API 不适用；
 *   - a_out[N-1] = a_out[N-2]（末点延续前一加速度，非发明 0；
 *     纯制动 a_max < 0 配置因此可行）；
 *   - 速度下界只有 v >= 0，**没有 v_min**；s 只保证单调
 *     不减，不保证 s_{i+1} >= s_i + v_min*dt；
 *   - cfg->w_ref 必须 > 0（w_ref=0 时 Hessian 有常数零空间、
 *     解随权重尺度在奇异/成功间翻转，显式拒绝）；w_a/w_j >= 0；
 *     cfg 其余字段语义见 PjqpConfig（w_s_ref/max_iter/tol 未使用）；
 *   - 别名：三个输出区间 [p,p+N) 两两不得重叠（含错位重叠如
 *     v_out=s_out+1，不只同址），否则 PJQP_ERR_INVALID 且不写；
 *     相邻不重叠允许。输出可与 v_ref/v_max 重叠（输入在写出前
 *     已消费完毕，成功才整段写出）；但 cfg 不得与任一输出
 *     区间重叠——cfg 字段虽在写出前已提取，成功写出仍会
 *     改坏调用方的 cfg 结构体（下次调用静默用坏权重），
 *     此面不做运行时检查，调用方自担；
 *   - **假阴性**：PJQP_ERR_ITER 只表示本启发式没找到可行剖面，
 *     **不是问题不可行的证明**。顺序修正从无约束解的 v[0] 出发、
 *     无后向可行性修复、无 v0 入参，会拒绝可行问题。实测例：
 *     a_max=-5、a_min=-10、v_ref 恒 1、v_max 恒 100、dt=1、N=10，
 *     可行剖面存在（v0=50、a 恒 -5），本 API 仍返回 ERR_ITER。
 *     调用方不得把 ERR_ITER 当不可行结论，须有降级/兜底路径；
 *     接入活路径前须补后向 pass 或精确约束解；
 *   - 复核容差为相对尺度 1e-12（按各约束的量级缩放，如
 *     v 上界容差 ~1e-12*max(v_max_i,|v_i|,|a|*dt)），不是绝对
 *     1e-9：大尺度剖面不因浮点回推误差误拒，小尺度剖面的
 *     相对显著违反也不被绝对容差吞掉；
 *   - 适用域：派生量 w_a/dt²、w_j/dt⁴、w_ref*v_ref 须有限，
 *     溢出/下溢（如 dt 极小）返回 PJQP_ERR_INVALID（cfg 本身
 *     有限合法也一样）；权重比极端时正规方程条件数恶化、
 *     解的精度退化，PJQP_OK 不保证残差/最优性容差。
 *
 * @param s_out     输出：位置 [N]，s_out[0]=0
 * @param v_out     输出：速度 [N]
 * @param a_out     输出：加速度 [N]，a_out[N-1]=a_out[N-2]
 * @param v_ref     参考速度 [N]
 * @param v_max     速度上界 [N]（可为 NULL = 无上界）
 * @param a_max     最大加速度（可为负 = 纯制动）
 * @param a_min     最小加速度（减速，须 <= a_max）
 * @param cfg       配置参数（w_ref > 0，w_a/w_j >= 0）
 * @param dt        时间步长（> 0）
 * @param N         点数（2 ≤ N ≤ PJQP_MAX_N）
 * @return          PJQP_OK 或错误码；失败时输出不写
 */
int pjqp_speed_solve(double* s_out, double* v_out, double* a_out,
                      const double* v_ref, const double* v_max,
                      double a_max, double a_min,
                      const PjqpConfig* cfg, double dt, int N);

#ifdef __cplusplus
}
#endif

#endif /* PIECEWISE_JERK_QP_H */
