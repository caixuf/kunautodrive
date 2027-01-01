/**
 * frenet_bridge.cpp — C wrapper around the open-source Frenet planner.
 * Compiles as C++ but exports a pure C API via extern "C".
 *
 * Failure semantics (2026-12-18 ⑮ frenet evaluation + first cut):
 *   - Evaluation findings on the old bridge: create accepted
 *     NaN/negative limits; set_reference_path(NULL/NaN/n<3)
 *     crashed or silently kept the stale path; set_obstacles
 *     crashed on NULL/negative n and plan silently truncated
 *     obstacles past 32 (planning injects up to 128, virtual
 *     TL walls last — a wall could be dropped without a trace);
 *     negative/NaN width/length produced inverted bboxes the
 *     collision check can miss; obstacle bbox arrays were
 *     function-static, shared across handles/threads; plan
 *     trusted rv.success and only NaN-checked x_path, s/d/speed
 *     NaN passed through; C++ exceptions could cross the C ABI.
 *   - First cut: full input validation, invalid set invalidates
 *     the handle (plan returns 0, caller falls back) instead of
 *     planning on stale state, obstacle cap raised to the
 *     documented FRENET_MAX_OBSTACLES with explicit rejection
 *     beyond it, per-call obstacle arrays, output validation,
 *     exceptions contained. Registered for later cuts: 2s
 *     single-snapshot velocity extrapolation (not time-
 *     parameterised occupancy), axis-aligned bbox (no heading),
 *     hardcoded hyperparameters, upstream planner internals.
 *   - Follow-up (two-seat 8.9/8.8 general items): ego_d was
 *     accepted up to 1000m and a trajectory converging from
 *     d=999 was reported as success (projection error ~1km
 *     planned as if valid); ego_d is now bound to the sampled
 *     road corridor. Output points are validated (d within
 *     corridor, speed within max_speed, s non-decreasing)
 *     BEFORE any out_* write, so a rejected plan never leaves
 *     a partial trajectory in the caller's buffers.
 */

#include "frenet_bridge.h"

#include <vector>
#include <cstring>
#include <cmath>

/* Open-source Frenet planner (Apache-2.0) */
#include "FrenetOptimalTrajectory.h"
#include "FrenetPath.h"
#include "py_cpp_struct.h"
#include "CubicSpline2D.h"

/* Declare run_fot from fot_wrapper.cpp (no header provided upstream) */
extern "C" void run_fot(FrenetInitialConditions*, FrenetHyperparameters*, FrenetReturnValues*);

using namespace std;

struct FrenetHandle {
    FrenetHyperparameters          hp;
    vector<double>                 wx, wy;
    vector<double>                 ox, oy, ow, ol;
    vector<double>                 ovx, ovy;      /* Phase 3: obstacle velocities */
    bool                           path_set;
    bool                           obstacles_valid;
    bool                           has_velocity;  /* Phase 3: true if vx/vy were provided */
};

namespace {
bool finite_in(double v, double lo, double hi) {
    return std::isfinite(v) && v >= lo && v <= hi;
}
bool obstacles_input_valid(const double* ox, const double* oy,
                           const double* ow, const double* ol,
                           const double* vx, const double* vy, int n) {
    if (n < 0 || n > FRENET_MAX_OBSTACLES) return false;
    if (n == 0) return true;
    if (!ox || !oy || !ow || !ol) return false;
    if ((vx == nullptr) != (vy == nullptr)) return false;
    for (int i = 0; i < n; i++) {
        if (!finite_in(ox[i], -1e6, 1e6) || !finite_in(oy[i], -1e6, 1e6))
            return false;
        if (!finite_in(ow[i], 1e-6, 100.0) || !finite_in(ol[i], 1e-6, 100.0))
            return false;
        if (vx && (!finite_in(vx[i], -100.0, 100.0) ||
                   !finite_in(vy[i], -100.0, 100.0)))
            return false;
    }
    return true;
}
}  // namespace

extern "C" {

FrenetHandle* frenet_create(double max_speed, double max_accel) {
    if (!finite_in(max_speed, 1e-6, 100.0) ||
        !finite_in(max_accel, 1e-6, 20.0))
        return nullptr;
    FrenetHandle* fh = nullptr;
    try {
        fh = new FrenetHandle();
    } catch (...) {
        return nullptr;
    }
    memset(&fh->hp, 0, sizeof(fh->hp));
    fh->hp.max_speed          = max_speed;
    fh->hp.max_accel          = max_accel;
    fh->hp.max_curvature      = 0.3;
    /* 采样网格 [-6, 6] 步长 1.5 → d=0 落在采样点中（否则 kd>0 时车无法精确居中）。
     * 参考线已由 planning 平移为目标车道中心线（lane_ref），FOT 的 d=0 即车道中心，
     * ±6m 覆盖相邻车道避障；变道由 planning 的 quintic 硬覆盖，不受网格限制。 */
    fh->hp.max_road_width_l   = 6.0;
    fh->hp.max_road_width_r   = 6.0;
    fh->hp.d_road_w           = 1.5;
    fh->hp.dt                 = 0.25;
    fh->hp.maxt               = 10.0;  /* 6→10: 给充裕减速时间 */
    fh->hp.mint               = 2.0;
    fh->hp.d_t_s              = 2.0;
    fh->hp.n_s_sample         = 3.0;
    fh->hp.obstacle_clearance = 1.0;
    fh->hp.kd                 = 1.0;  /* 往参考线中心 (d=0=目标车道中心) 拉：代价函数权衡贴中心 vs 避障 */
    fh->hp.kv                 = 2.0;  /* 0.5→2.0: 提高速度跟踪权重，让 target_speed 更好被追踪 */
    fh->hp.ka                 = 0.3;
    fh->hp.kj                 = 0.1;
    fh->hp.kt                 = 0.3;
    fh->hp.ko                 = 1.5;
    fh->hp.klat               = 0.8;
    fh->hp.klon               = 0.5;
    fh->path_set              = false;
    fh->obstacles_valid       = true;  /* empty obstacle set */
    fh->has_velocity          = false;
    return fh;
}

int frenet_set_reference_path(FrenetHandle* fh, const double* wx, const double* wy, int n) {
    if (!fh) return -1;
    bool ok = wx && wy && n >= 3 && n <= FRENET_MAX_REF_PTS;
    for (int i = 0; ok && i < n; i++) {
        if (!finite_in(wx[i], -1e6, 1e6) || !finite_in(wy[i], -1e6, 1e6))
            ok = false;
        else if (i > 0 && std::hypot(wx[i] - wx[i - 1],
                                     wy[i] - wy[i - 1]) < 1e-6)
            ok = false;  /* duplicate point: spline divides by ds */
    }
    if (!ok) {
        fh->path_set = false;  /* never plan on the stale path */
        return -1;
    }
    try {
        fh->wx.assign(wx, wx + n);
        fh->wy.assign(wy, wy + n);
    } catch (...) {
        fh->path_set = false;
        return -1;
    }
    fh->path_set = true;
    return 0;
}

int frenet_set_obstacles(FrenetHandle* fh,
                         const double* ox, const double* oy,
                         const double* ow, const double* ol, int n) {
    return frenet_set_obstacles_v(fh, ox, oy, ow, ol, nullptr, nullptr, n);
}

int frenet_set_obstacles_v(FrenetHandle* fh,
                           const double* ox, const double* oy,
                           const double* ow, const double* ol,
                           const double* vx, const double* vy, int n) {
    if (!fh) return -1;
    if (!obstacles_input_valid(ox, oy, ow, ol, vx, vy, n)) {
        fh->obstacles_valid = false;  /* plan fails closed, no stale set */
        return -1;
    }
    try {
        if (n > 0) {
            fh->ox.assign(ox, ox + n);
            fh->oy.assign(oy, oy + n);
            fh->ow.assign(ow, ow + n);
            fh->ol.assign(ol, ol + n);
        } else {
            fh->ox.clear(); fh->oy.clear();
            fh->ow.clear(); fh->ol.clear();
        }
        if (vx && vy && n > 0) {
            fh->ovx.assign(vx, vx + n);
            fh->ovy.assign(vy, vy + n);
            fh->has_velocity = true;
        } else {
            fh->ovx.clear(); fh->ovy.clear();
            fh->has_velocity = false;
        }
    } catch (...) {
        fh->obstacles_valid = false;
        return -1;
    }
    fh->obstacles_valid = true;
    return 0;
}

int frenet_plan(FrenetHandle* fh,
                 double ego_s, double ego_d, double ego_speed,
                 double target_speed,
                 double* out_s, double* out_d, double* out_speed,
                 int max_pts) {
    return frenet_plan_lat(fh, ego_s, ego_d, 0.0, ego_speed,
                           target_speed, out_s, out_d, out_speed,
                           max_pts);
}

int frenet_plan_lat(FrenetHandle* fh,
                    double ego_s, double ego_d, double ego_d_dot,
                    double ego_speed, double target_speed,
                    double* out_s, double* out_d, double* out_speed,
                    int max_pts) {
    if (!fh || !fh->path_set || !fh->obstacles_valid || max_pts < 1 ||
        !out_s || !out_d || !out_speed)
        return 0;
    /* ego_d bound to the sampled corridor [-width_r, width_l]:
     * beyond it the projection is wrong (or the vehicle is off
     * the modelled road) and any "trajectory" converging from
     * there is fiction — fail closed for the caller's fallback */
    if (!finite_in(ego_s, -1e6, 1e6) ||
        !finite_in(ego_d, -fh->hp.max_road_width_r,
                   fh->hp.max_road_width_l) ||
        !finite_in(ego_speed, 0.0, 100.0) ||
        !finite_in(ego_d_dot, -10.0, 10.0) ||
        !finite_in(target_speed, 0.0, 100.0))
        return 0;

    /* Build initial conditions */
    FrenetInitialConditions ic;
    memset(&ic, 0, sizeof(ic));
    ic.s0           = ego_s;
    ic.c_speed      = ego_speed;
    ic.c_d          = ego_d;
    ic.c_d_d        = ego_d_dot;
    ic.c_d_dd       = 0.0;
    /* 求解器目标速度钳到采样窗可达域：FOT 纵向候选终速只在
     * [target-span, target+span] 采样（span=d_t_s*n_s_sample=6）。
     * behavior 超车指令 33 m/s 而 ego 被堵在 4 m/s 时，候选终速
     * 全在 27..39——每个候选都在横向 quintic 让开障碍前先纵向
     * 撞上（或加速度不可行），求解器整帧无候选返回 0；上游降级
     * 策略随即横向保持+封顶衰减停车，ego 越慢指令越不可达，
     * 锁存无出口（r157_cut_out 实测：RIGHT_CHANGE 全程 frenet
     * 失败、FOLLOW 时恢复）。把采样中心钳到 ego_speed+span 后
     * 候选集跨过当前速度，慢速横移/跟停候选重新存在。纵向速度
     * 指令本身不在此钳制：planning 用 command_speed 重写速度
     * 剖面，这里只是求解器采样中心。 */
    {
        const double span = fh->hp.d_t_s * fh->hp.n_s_sample;
        const double reachable = ego_speed + span;
        ic.target_speed = target_speed < reachable ? target_speed
                                                   : reachable;
    }
    ic.wx           = const_cast<double*>(fh->wx.data());
    ic.wy           = const_cast<double*>(fh->wy.data());
    ic.nw           = (int)fh->wx.size();
    ic.o_llx        = nullptr;
    ic.o_lly        = nullptr;
    ic.o_urx        = nullptr;
    ic.o_ury        = nullptr;
    ic.no           = 0;

    /* Add obstacles if any (per-call arrays: the old function-static
     * buffers were shared across handles and silently capped the
     * obstacle set at 32) */
    int no = (int)fh->ox.size();
    vector<double> llx, lly, urx, ury;
    if (no > 0) {
        int actual = no;  /* <= FRENET_MAX_OBSTACLES, enforced at set */
        try {
            llx.resize(actual); lly.resize(actual);
            urx.resize(actual); ury.resize(actual);
        } catch (...) {
            return 0;
        }

        /* Phase 3: 速度位置外推. 用 2s 预测时域把障碍物推到未来位置,
         * 这样 Frenet 规划器看到的是"障碍物将在哪里"而非"现在在哪里"。 */
        const double pred_horizon_s = 2.0;  /* 预测时域 (s),与 d_t_s 对齐 */

        for (int i = 0; i < actual; i++) {
            double px = fh->ox[i];
            double py = fh->oy[i];
            if (fh->has_velocity && (int)fh->ovx.size() > i) {
                px += fh->ovx[i] * pred_horizon_s;
                py += fh->ovy[i] * pred_horizon_s;
            }
            llx[i] = px - fh->ol[i] * 0.5;
            lly[i] = py - fh->ow[i] * 0.5;
            urx[i] = px + fh->ol[i] * 0.5;
            ury[i] = py + fh->ow[i] * 0.5;
        }
        ic.o_llx = llx.data();
        ic.o_lly = lly.data();
        ic.o_urx = urx.data();
        ic.o_ury = ury.data();
        ic.no    = actual;
    }

    /* Run the planner */
    FrenetReturnValues rv;
    memset(&rv, 0, sizeof(rv));

    try {
        run_fot(&ic, &fh->hp, &rv);
    } catch (...) {
        return 0;  /* exceptions never cross the C ABI */
    }

    if (!rv.success) return 0;

    /* Validate every point BEFORE writing any output: the old
     * code NaN-checked only x_path, passed s/d/speed through,
     * and wrote points as it validated, so a mid-trajectory
     * rejection left a partial trajectory in the caller's
     * buffers. d must stay in the sampled corridor (small
     * tolerance for quintic overshoot from a boundary ego_d),
     * speed within max_speed, s non-decreasing. */
    int count = 0;
    for (int i = 0; i < MAX_PATH_LENGTH && count < max_pts; i++) {
        if (isnan(rv.x_path[i])) break;
        if (!std::isfinite(rv.s[i]) ||
            !finite_in(rv.d[i], -fh->hp.max_road_width_r - 0.5,
                       fh->hp.max_road_width_l + 0.5) ||
            /* 终速 0 候选的 quartic 末点速度可为 -1e-17 量级
             * 数值 epsilon（ego_v>0 减速到停），零容忍会整帧
             * 拒绝一条合法停车轨迹；容差 1e-9 m/s，输出钳到
             * >=0。真倒车候选速度为 -0.1 量级，不受影响。 */
            !finite_in(rv.speeds[i], -1e-9, fh->hp.max_speed + 0.1) ||
            (i > 0 && rv.s[i] < rv.s[i - 1] - 1e-9))
            return 0;
        count++;
    }
    for (int i = 0; i < count; i++) {
        out_s[i]     = rv.s[i];
        out_d[i]     = rv.d[i];
        out_speed[i] = rv.speeds[i] > 0.0 ? rv.speeds[i] : 0.0;
    }

    return count;
}

void frenet_destroy(FrenetHandle* fh) {
    delete fh;
}

} /* extern "C" */
