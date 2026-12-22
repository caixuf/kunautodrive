/* Diffusion 小规划器单测：兜底契约 + 净空改善 + 端点不变 + 确定性 */
#include "planning_diffusion.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

static int g_fail = 0;
#define CHECK(cond, name) do { \
    if (cond) printf("PASS %s\n", name); \
    else { printf("FAIL %s\n", name); g_fail++; } } while (0)

static int make_rule(PlanningDiffusionPoint* p, int n, double v) {
    for (int i = 0; i < n; i++) {
        p[i].x = i * 2.0; p[i].y = 0.0; p[i].v = v;
        p[i].t = i * 0.2; p[i].heading = 0.0;
    }
    return n;
}

int main(void) {
    PlanningDiffusionPoint rule[64], out[64];
    PlanningDiffusionResult r;
    PlanningDiffusionConfig cfg = planning_diffusion_default_config();
    int n = make_rule(rule, 31, 10.0);

    /* 1. 默认关闭：原样返回 */
    cfg.gain = 0.0;
    int used = planning_diffusion_refine(rule, n, 0, 0, 0, NULL, 0, &cfg, out, &r);
    CHECK(!used && r.fallback_reason == PLANNING_DIFFUSION_OFF &&
          memcmp(rule, out, sizeof(PlanningDiffusionPoint) * n) == 0,
          "off_by_default_identity");

    /* 2. 无障碍直道：不优于规则则兜底（不无故探移） */
    cfg.gain = 1.0;
    used = planning_diffusion_refine(rule, n, 0, 0, 0, NULL, 0, &cfg, out, &r);
    CHECK(!used || r.max_lat_dev_used < 0.05, "clear_road_no_wander");

    /* 3. 前方偏置障碍：净空改善、偏离钳内、端点不变 */
    PlanningDiffusionObstacle obs[1] = {{30.0, 0.9, 1.8, 4.5, 0, 0}};
    used = planning_diffusion_refine(rule, n, 0, 0, 0, obs, 1, &cfg, out, &r);
    printf("  obstacle: used=%d anchor=%d clr %.3f->%.3f cost %.3f->%.3f dev=%.3f\n",
           used, r.anchor_idx, r.min_clearance_rule, r.min_clearance_best,
           r.cost_rule, r.cost_best, r.max_lat_dev_used);
    CHECK(used && r.min_clearance_best > r.min_clearance_rule,
          "obstacle_clearance_improves");
    CHECK(r.max_lat_dev_used <= cfg.max_lat_dev + 1e-9, "lat_dev_capped");
    CHECK(out[0].x == rule[0].x && out[0].y == rule[0].y &&
          out[n-1].x == rule[n-1].x && out[n-1].y == rule[n-1].y,
          "endpoints_unchanged_parking_contract");

    /* 4. 确定性：同输入同输出逐位一致 */
    PlanningDiffusionPoint out2[64];
    PlanningDiffusionResult r2;
    planning_diffusion_refine(rule, n, 0, 0, 0, obs, 1, &cfg, out2, &r2);
    CHECK(memcmp(out, out2, sizeof(PlanningDiffusionPoint) * n) == 0,
          "deterministic_same_seed");

    /* 5. gain 混合：半增益偏离约半 */
    cfg.gain = 0.5;
    PlanningDiffusionResult rhalf;
    planning_diffusion_refine(rule, n, 0, 0, 0, obs, 1, &cfg, out2, &rhalf);
    CHECK(!rhalf.used || rhalf.max_lat_dev_used <= r.max_lat_dev_used + 1e-9,
          "gain_blend_bounded");
    cfg.gain = 1.0;

    /* 6. 双侧夹击不可行：不恶化（兜底或净空不降） */
    PlanningDiffusionObstacle both[2] = {
        {30.0, 1.6, 1.8, 4.5, 0, 0}, {30.0, -1.6, 1.8, 4.5, 0, 0}};
    used = planning_diffusion_refine(rule, n, 0, 0, 0, both, 2, &cfg, out, &r);
    printf("  squeeze: used=%d clr %.3f->%.3f reason=%d\n",
           used, r.min_clearance_rule, r.min_clearance_best, r.fallback_reason);
    CHECK(!used || r.min_clearance_best >= r.min_clearance_rule - 1e-9,
          "squeeze_never_worse");

    /* 7. 非有限输入兜底 */
    rule[5].x = NAN;
    used = planning_diffusion_refine(rule, n, 0, 0, 0, obs, 1, &cfg, out, &r);
    CHECK(!used && r.fallback_reason == PLANNING_DIFFUSION_BAD_INPUT,
          "nan_input_fallback");
    make_rule(rule, n, 10.0);

    /* 8. 运动障碍外推：切入车辆净空改善或兜底不恶化 */
    PlanningDiffusionObstacle cutin[1] = {{36.0, 3.5, 1.8, 4.5, -2.0, -1.2}};
    used = planning_diffusion_refine(rule, n, 0, 0, 0, cutin, 1, &cfg, out, &r);
    printf("  cutin: used=%d clr %.3f->%.3f scale=%.3f\n",
           used, r.min_clearance_rule, r.min_clearance_best, r.speed_scale_used);
    CHECK(!used || r.min_clearance_best >= r.min_clearance_rule - 1e-9,
          "cutin_never_worse");
    CHECK(r.speed_scale_used >= 0.6 && r.speed_scale_used <= 1.2,
          "speed_scale_capped");

    /* 9. 泊车末段：低速短轨迹端点（入位点）不变 */
    PlanningDiffusionPoint park[64], pout[64];
    for (int i = 0; i < 21; i++) {
        park[i].x = i * 0.5; park[i].y = 0.02 * i; park[i].v = 1.0;
        park[i].t = i * 0.5; park[i].heading = 0.04;
    }
    PlanningDiffusionObstacle cone[1] = {{5.0, 1.2, 0.4, 0.4, 0, 0}};
    used = planning_diffusion_refine(park, 21, 0, 0, 0, cone, 1, &cfg, pout, &r);
    CHECK(pout[20].x == park[20].x && pout[20].y == park[20].y,
          "parking_endpoint_exact");

    printf(g_fail ? "RESULT FAIL %d\n" : "RESULT ALL PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
