#ifndef PLANNING_DIFFUSION_H
#define PLANNING_DIFFUSION_H

/*
 * DiffusionDrive 式小规划器原型（大升级③，纯逻辑 header-only）。
 *
 * 思路（对标 DiffusionDrive, arXiv:2411.15139 的锚定截断扩散）：
 *   - 锚（anchor）：一组机动模式先验轨迹 —— 保持 / 左探 / 右探 /
 *     大幅左探 / 大幅右探 / 让行减速 / 积极推进。锚不是从纯噪声
 *     采样，而是以规则规划（Frenet/ST）轨迹为基线叠加横向探移
 *     与速度缩放，探移用 sin(pi*u) 包络，起终点钳零 —— 入位点
 *     与起步点不被模型改动。
 *   - 截断去噪（truncated denoising）：每条锚叠加确定性伪噪声后
 *     只做 steps 步（默认 5）代价梯度精修，噪声尺度逐步衰减
 *     （Langevin 式），而不是完整扩散链 —— 这正是 DiffusionDrive
 *     能实时跑的关键，PC 上单帧微秒~毫秒级。
 *   - 代价选优：净空（障碍盒距离 hinge）+ 偏离规则先验 + 平滑
 *     （二阶差分）+ 速度缩放先验，选代价最低且可行的候选。
 *   - 规则兜底（硬边界，与 planning_model_assist 同口径）：
 *       gain<=0 / 输入非有限 / 候选不可行 / 代价不优于规则
 *       → 原样返回规则轨迹，used=0 并给出 fallback_reason；
 *       横向偏离钳在 max_lat_dev 内，速度比钳在 [0.6, 1.2]，
 *       最终按 gain 混合。模型永远不能把轨迹推出安全带，
 *       也不能改终点（入位偏差由规则层保证）。
 *
 * 本原型是"学习式规划的接口与安全壳"：锚权重/代价权重目前是
 * 手工先验，接口预留把去噪步换成小网络（ONNX/ROCm）的位置；
 * 换模型不换兜底契约。默认 gain=0 关闭，零行为变化，
 * 由 planning 参数 `diffusion_gain` 显式打开。
 */

#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLANNING_DIFFUSION_MAX_POINTS 64
#define PLANNING_DIFFUSION_MAX_OBS    128
#define PLANNING_DIFFUSION_ANCHORS    7

enum PlanningDiffusionFallback {
    PLANNING_DIFFUSION_OK = 0,          /* 采用扩散候选 */
    PLANNING_DIFFUSION_OFF = 1,         /* gain<=0，未启用 */
    PLANNING_DIFFUSION_BAD_INPUT = 2,   /* 非有限/点数不足 */
    PLANNING_DIFFUSION_INFEASIBLE = 3,  /* 候选净空不足 */
    PLANNING_DIFFUSION_NOT_BETTER = 4   /* 代价不优于规则轨迹 */
};

typedef struct {
    double x, y;        /* 世界坐标 (m) */
    double v;           /* 速度 (m/s) */
    double t;           /* 相对时间 (s) */
    double heading;     /* 航向 (rad)，横向法向由此导出 */
} PlanningDiffusionPoint;

typedef struct {
    double x, y;        /* 世界坐标 (m) */
    double w, l;        /* 宽/长 (m) */
    double vx, vy;      /* 速度 (m/s)，按点时刻外推 */
} PlanningDiffusionObstacle;

typedef struct {
    double gain;            /* [0,1]，0=关闭 */
    double max_lat_dev;     /* 横向偏离规则轨迹上限 (m)，默认 0.8 */
    double min_clearance;   /* 候选最小净空门 (m)，默认 0.35 */
    double clearance_target;/* 净空代价 hinge 目标 (m)，默认 1.2 */
    int    steps;           /* 截断去噪步数，默认 5 */
    uint32_t seed;          /* 确定性噪声种子（同输入同输出） */
} PlanningDiffusionConfig;

typedef struct {
    int    used;                /* 1=采用候选，0=规则兜底 */
    int    fallback_reason;     /* PlanningDiffusionFallback */
    int    anchor_idx;          /* 胜出锚（-1=无） */
    double cost_rule;
    double cost_best;
    double min_clearance_rule;  /* 无障碍时为 1e9 */
    double min_clearance_best;
    double max_lat_dev_used;    /* 实际最大横向偏离 (m) */
    double speed_scale_used;    /* 实际速度缩放 */
    double confidence;          /* [0,1]，代价改善率映射 */
} PlanningDiffusionResult;

static inline PlanningDiffusionConfig planning_diffusion_default_config(void) {
    PlanningDiffusionConfig c;
    c.gain = 0.0;
    c.max_lat_dev = 0.8;
    c.min_clearance = 0.35;
    c.clearance_target = 1.6;
    c.steps = 5;
    c.seed = 0x9E3779B9u;
    return c;
}

/* 确定性伪噪声：LCG，输出 [-1,1)。同 seed 同序列，可复现可测。 */
static inline double planning_diffusion_noise(uint32_t* state) {
    *state = (*state) * 1664525u + 1013904223u;
    return ((double)((*state) >> 8) / 8388608.0) - 1.0;
}

static inline double planning_diffusion_clamp(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 障碍盒距离净空：ego 盒（半长 2.2 / 半宽 1.0）与障碍盒在 ego
 * 坐标系下的轴对齐近似距离。障碍按点时刻 t 线性外推。
 * 返回 >=0 的净空；重叠时返回负的穿透深度近似。 */
static inline double planning_diffusion_clearance(
        double ego_x, double ego_y, double cos_h, double sin_h,
        double px, double py, double t,
        const PlanningDiffusionObstacle* obs, int n_obs) {
    double best = 1e9;
    for (int i = 0; i < n_obs; i++) {
        double ox = obs[i].x + obs[i].vx * t;
        double oy = obs[i].y + obs[i].vy * t;
        double rx = px - ox, ry = py - oy;
        double along = rx * cos_h + ry * sin_h;
        double lat   = -rx * sin_h + ry * cos_h;
        double ha = obs[i].l * 0.5 + 2.2;
        double hl = obs[i].w * 0.5 + 1.0;
        double da = fabs(along) - ha;
        double dl = fabs(lat) - hl;
        double d;
        if (da <= 0.0 && dl <= 0.0) d = da > dl ? da : dl;      /* 穿透 */
        else {
            double ea = da > 0.0 ? da : 0.0;
            double el = dl > 0.0 ? dl : 0.0;
            d = sqrt(ea * ea + el * el);
        }
        (void)ego_x; (void)ego_y;
        if (d < best) best = d;
    }
    return best;
}

/* 候选代价：净空 hinge + 偏离先验 + 平滑 + 速度先验。
 * delta[i] 为相对规则点的横向偏离（左正），scale 为速度缩放。 */
static inline double planning_diffusion_cost(
        const PlanningDiffusionPoint* rule, int n,
        const double* delta, double scale,
        double ego_x, double ego_y, double cos_h, double sin_h,
        const PlanningDiffusionObstacle* obs, int n_obs,
        double clearance_target, double* min_clearance_out) {
    double cost = 0.0;
    double min_clr = 1e9;
    for (int i = 0; i < n; i++) {
        double nx = -sin(rule[i].heading);
        double ny = cos(rule[i].heading);
        double px = rule[i].x + nx * delta[i];
        double py = rule[i].y + ny * delta[i];
        if (n_obs > 0) {
            double clr = planning_diffusion_clearance(
                ego_x, ego_y, cos_h, sin_h, px, py,
                rule[i].t / (scale > 0.1 ? scale : 0.1), obs, n_obs);
            if (clr < min_clr) min_clr = clr;
            if (clr < clearance_target) {
                double hinge = clearance_target - clr;
                cost += 8.0 * hinge * hinge;
            }
        }
        cost += 0.35 * delta[i] * delta[i];              /* 规则先验 */
        if (i > 0 && i + 1 < n) {
            double d2 = delta[i - 1] - 2.0 * delta[i] + delta[i + 1];
            cost += 1.5 * d2 * d2;                       /* 平滑/舒适 */
        }
    }
    double ds = scale - 1.0;
    cost += 2.0 * ds * ds * (double)n * 0.1;             /* 速度先验 */
    if (min_clearance_out) *min_clearance_out = min_clr;
    return cost;
}

/*
 * 主入口：对规则轨迹做锚定截断扩散精修。
 * rule[n] 输入，out[n] 输出（兜底时 out==rule 逐点原样）。
 * ego 位姿用于障碍坐标系；obs 可为 NULL（n_obs=0）。
 * 返回 result.used。
 */
static inline int planning_diffusion_refine(
        const PlanningDiffusionPoint* rule, int n,
        double ego_x, double ego_y, double ego_heading,
        const PlanningDiffusionObstacle* obs, int n_obs,
        const PlanningDiffusionConfig* cfg_in,
        PlanningDiffusionPoint* out,
        PlanningDiffusionResult* result) {
    PlanningDiffusionConfig cfg = cfg_in ? *cfg_in
                                         : planning_diffusion_default_config();
    PlanningDiffusionResult res;
    res.used = 0; res.fallback_reason = PLANNING_DIFFUSION_OFF;
    res.anchor_idx = -1; res.cost_rule = 0.0; res.cost_best = 0.0;
    res.min_clearance_rule = 1e9; res.min_clearance_best = 1e9;
    res.max_lat_dev_used = 0.0; res.speed_scale_used = 1.0;
    res.confidence = 0.0;

    if (!rule || !out || n < 3 || n > PLANNING_DIFFUSION_MAX_POINTS ||
        n_obs < 0 || n_obs > PLANNING_DIFFUSION_MAX_OBS ||
        (n_obs > 0 && !obs)) {
        res.fallback_reason = PLANNING_DIFFUSION_BAD_INPUT;
        if (result) *result = res;
        return 0;
    }
    for (int i = 0; i < n; i++) out[i] = rule[i];

    if (!(cfg.gain > 0.0) || !isfinite(cfg.gain)) {
        if (result) *result = res;
        return 0;
    }
    if (cfg.gain > 1.0) cfg.gain = 1.0;
    if (!(cfg.max_lat_dev > 0.0) || !isfinite(cfg.max_lat_dev))
        cfg.max_lat_dev = 0.8;
    if (cfg.steps < 1) cfg.steps = 1;
    if (cfg.steps > 20) cfg.steps = 20;

    for (int i = 0; i < n; i++) {
        if (!isfinite(rule[i].x) || !isfinite(rule[i].y) ||
            !isfinite(rule[i].v) || !isfinite(rule[i].t) ||
            !isfinite(rule[i].heading)) {
            res.fallback_reason = PLANNING_DIFFUSION_BAD_INPUT;
            if (result) *result = res;
            return 0;
        }
    }
    if (!isfinite(ego_x) || !isfinite(ego_y) || !isfinite(ego_heading)) {
        res.fallback_reason = PLANNING_DIFFUSION_BAD_INPUT;
        if (result) *result = res;
        return 0;
    }

    const double cos_h = cos(ego_heading), sin_h = sin(ego_heading);
    double zero_delta[PLANNING_DIFFUSION_MAX_POINTS] = {0};
    res.cost_rule = planning_diffusion_cost(
        rule, n, zero_delta, 1.0, ego_x, ego_y, cos_h, sin_h,
        obs, n_obs, cfg.clearance_target, &res.min_clearance_rule);

    /* 锚表：{横向探移峰值 m, 速度缩放}。探移包络 sin(pi*u)，
     * 起终点为零 —— 模型不改起步点与入位点。 */
    static const double kAnchors[PLANNING_DIFFUSION_ANCHORS][2] = {
        { 0.0, 1.00},   /* 保持 */
        { 0.6, 1.00},   /* 左探 */
        {-0.6, 1.00},   /* 右探 */
        { 1.2, 0.90},   /* 大幅左探+略让 */
        {-1.2, 0.90},   /* 大幅右探+略让 */
        { 0.0, 0.70},   /* 让行减速 */
        { 0.0, 1.10}    /* 积极推进 */
    };

    double best_delta[PLANNING_DIFFUSION_MAX_POINTS] = {0};
    double best_scale = 1.0, best_cost = 1e18, best_clr = -1e18;
    int best_anchor = -1;

    for (int a = 0; a < PLANNING_DIFFUSION_ANCHORS; a++) {
        double delta[PLANNING_DIFFUSION_MAX_POINTS];
        double peak = planning_diffusion_clamp(
            kAnchors[a][0], -cfg.max_lat_dev, cfg.max_lat_dev);
        double scale = kAnchors[a][1];
        uint32_t rng = cfg.seed ^ (uint32_t)(a * 2654435761u);
        for (int i = 0; i < n; i++) {
            double u = (double)i / (double)(n - 1);
            double env = sin(3.141592653589793 * u);
            /* 截断扩散起点：锚 + 噪声（sigma 随锚探移量缩放） */
            delta[i] = peak * env +
                       planning_diffusion_noise(&rng) * 0.15 * env;
        }
        delta[0] = 0.0; delta[n - 1] = 0.0;

        /* 截断去噪：steps 步代价梯度精修 + 衰减噪声注入。
         * 净空梯度用横向有限差分（每点一次），先验/平滑解析。 */
        for (int step = 0; step < cfg.steps; step++) {
            double sigma = 0.10 * (1.0 - (double)step / (double)cfg.steps);
            double eta = 0.25 / (1.0 + 0.5 * step);
            double upd[PLANNING_DIFFUSION_MAX_POINTS] = {0};
            for (int i = 1; i + 1 < n; i++) {
                double grad = 0.70 * delta[i];                    /* 先验 */
                double d2 = delta[i - 1] - 2.0 * delta[i] + delta[i + 1];
                grad += -3.0 * d2;                                /* 平滑 */
                if (n_obs > 0) {
                    double nx = -sin(rule[i].heading);
                    double ny = cos(rule[i].heading);
                    const double eps = 0.05;
                    double c0 = planning_diffusion_clearance(
                        ego_x, ego_y, cos_h, sin_h,
                        rule[i].x + nx * delta[i],
                        rule[i].y + ny * delta[i],
                        rule[i].t, obs, n_obs);
                    if (c0 < cfg.clearance_target) {
                        double c1 = planning_diffusion_clearance(
                            ego_x, ego_y, cos_h, sin_h,
                            rule[i].x + nx * (delta[i] + eps),
                            rule[i].y + ny * (delta[i] + eps),
                            rule[i].t, obs, n_obs);
                        double dclr = (c1 - c0) / eps;
                        grad += -16.0 * (cfg.clearance_target - c0) * dclr;
                    }
                }
                upd[i] = -eta * grad +
                         planning_diffusion_noise(&rng) * sigma * 0.2;
            }
            for (int i = 1; i + 1 < n; i++) {
                double u = (double)i / (double)(n - 1);
                double env = sin(3.141592653589793 * u);
                delta[i] = planning_diffusion_clamp(
                    delta[i] + upd[i] * env,
                    -cfg.max_lat_dev, cfg.max_lat_dev);
            }
            delta[0] = 0.0; delta[n - 1] = 0.0;
        }

        double clr = 1e9;
        double cost = planning_diffusion_cost(
            rule, n, delta, scale, ego_x, ego_y, cos_h, sin_h,
            obs, n_obs, cfg.clearance_target, &clr);
        if (cost < best_cost) {
            best_cost = cost; best_clr = clr; best_anchor = a;
            best_scale = scale;
            for (int i = 0; i < n; i++) best_delta[i] = delta[i];
        }
    }

    res.cost_best = best_cost;
    res.min_clearance_best = best_clr;
    res.anchor_idx = best_anchor;

    /* 可行性门：候选净空须过门，或至少不比规则更差（规则本身
     * 已贴障碍时，扩散只能改善不能恶化 —— 改善即采用）。 */
    int feasible = (n_obs == 0) ||
                   (best_clr >= cfg.min_clearance) ||
                   (best_clr > res.min_clearance_rule + 1e-9);
    if (!feasible) {
        res.fallback_reason = PLANNING_DIFFUSION_INFEASIBLE;
        if (result) *result = res;
        return 0;
    }
    if (!(best_cost < res.cost_rule - 1e-9)) {
        res.fallback_reason = PLANNING_DIFFUSION_NOT_BETTER;
        if (result) *result = res;
        return 0;
    }

    /* 混合输出：gain 线性混合，速度比硬钳 [0.6,1.2]。 */
    double scale_used = planning_diffusion_clamp(
        1.0 + cfg.gain * (best_scale - 1.0), 0.6, 1.2);
    double max_dev = 0.0;
    for (int i = 0; i < n; i++) {
        double d = cfg.gain * best_delta[i];
        double nx = -sin(rule[i].heading);
        double ny = cos(rule[i].heading);
        out[i].x = rule[i].x + nx * d;
        out[i].y = rule[i].y + ny * d;
        double u = (double)i / (double)(n - 1);
        double env = sin(3.141592653589793 * u);
        out[i].v = rule[i].v * (1.0 + (scale_used - 1.0) * env);
        if (out[i].v < 0.0) out[i].v = 0.0;
        if (fabs(d) > max_dev) max_dev = fabs(d);
    }
    /* 起终点逐点原样（入位点契约） */
    out[0] = rule[0];
    out[n - 1].x = rule[n - 1].x;
    out[n - 1].y = rule[n - 1].y;

    res.used = 1;
    res.fallback_reason = PLANNING_DIFFUSION_OK;
    res.max_lat_dev_used = max_dev;
    res.speed_scale_used = scale_used;
    double denom = fabs(res.cost_rule) > 1e-9 ? fabs(res.cost_rule) : 1e-9;
    res.confidence = planning_diffusion_clamp(
        (res.cost_rule - best_cost) / denom, 0.0, 1.0);
    if (result) *result = res;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* PLANNING_DIFFUSION_H */
