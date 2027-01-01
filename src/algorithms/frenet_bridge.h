/**
 * frenet_bridge.h — C-callable wrapper for the open-source Frenet planner
 *
 * Usage from C:
 *   FrenetHandle* fh = frenet_create(max_speed_mps, max_accel_mps2);
 *   frenet_set_reference_path(fh, wx, wy, n_pts);
 *   int n = frenet_plan(fh, ego_s, ego_d, ego_speed, target_speed,
 *                       out_s, out_d, out_speed, max_pts);
 *   frenet_destroy(fh);
 *
 * Failure semantics (2026-12-18 ⑮ frenet first cut):
 *   - Every input is validated (finite, in range, non-NULL where
 *     required). Invalid create parameters return NULL.
 *   - frenet_set_* return 0 on success, -1 on invalid input.
 *     An invalid set does NOT keep the previous reference path /
 *     obstacle set alive: the handle is marked invalid and
 *     frenet_plan returns 0 until a valid set replaces it.
 *     (Old void API silently kept the stale path on n<3 and
 *     crashed on NULL arrays; callers ignoring the return value
 *     remain source-compatible but now fail closed at plan time.)
 *   - Obstacles are capped at FRENET_MAX_OBSTACLES; more than
 *     that is an explicit -1, never a silent truncation (old
 *     code silently dropped every obstacle past 32, including
 *     late-injected virtual walls). Obstacle width/length must
 *     be positive; the bbox is axis-aligned in the world frame
 *     (length along x, width along y — heading is not modelled,
 *     callers must inflate w/l to cover rotated footprints).
 *   - frenet_plan validates ego/target inputs (ego_d must lie
 *     within the sampled road corridor, currently ±6m) and
 *     every output point (d in corridor, speed within
 *     max_speed, s non-decreasing) before writing any output;
 *     any violation returns 0 so the caller falls back, with
 *     out_* untouched.
 *   - A handle is NOT thread-safe: one planning thread per
 *     handle (old code also shared static obstacle arrays
 *     across handles; those are gone).
 */

#ifndef FRENET_BRIDGE_H
#define FRENET_BRIDGE_H

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque handle to the Frenet planner */
typedef struct FrenetHandle FrenetHandle;

/** Max obstacles per plan (planning injects at most 128). */
#define FRENET_MAX_OBSTACLES 128
/** Max reference-path waypoints accepted. */
#define FRENET_MAX_REF_PTS 100000

/**
 * Create a Frenet planner instance.
 * @param max_speed   Maximum speed (m/s), finite, in (0, 100]
 * @param max_accel   Maximum acceleration (m/s²), finite, in (0, 20]
 * @return handle, or NULL on invalid parameters / allocation failure
 */
FrenetHandle* frenet_create(double max_speed, double max_accel);

/**
 * Set the reference path (centerline of the road).
 * @param wx, wy  Waypoint arrays (global coordinates, finite,
 *                consecutive points at least 1e-6 m apart)
 * @param n       Number of waypoints, in [3, FRENET_MAX_REF_PTS]
 * @return 0 on success, -1 on invalid input (handle invalidated)
 */
int frenet_set_reference_path(FrenetHandle* fh, const double* wx, const double* wy, int n);

/**
 * Set obstacles in the scene (static version, backward-compatible).
 * @param ox, oy   Obstacle center positions (global, finite)
 * @param ow, ol   Obstacle width (y extent), length (x extent),
 *                 finite, in (0, 100]
 * @param n        Number of obstacles, in [0, FRENET_MAX_OBSTACLES];
 *                 arrays may be NULL only when n == 0
 * @return 0 on success, -1 on invalid input (handle invalidated)
 */
int frenet_set_obstacles(FrenetHandle* fh,
                         const double* ox, const double* oy,
                         const double* ow, const double* ol, int n);

/**
 * Set obstacles with velocities (Phase 3: Frenet 吃速度).
 * The bridge extrapolates obstacle positions to a 2s prediction horizon
 * before passing them to the planner, so the planner sees where obstacles
 * will be rather than where they are now. This is a single
 * extrapolated snapshot, not a time-parameterised occupancy:
 * an obstacle crossing the ego path before/after 2s is only
 * represented at its 2s position (registered limitation).
 *
 * @param ox, oy   Obstacle center positions (global coordinates)
 * @param ow, ol   Obstacle width, length
 * @param vx, vy   Obstacle velocities (m/s, global frame, finite,
 *                 |v| <= 100). Both NULL → treated as 0;
 *                 exactly one NULL is invalid.
 * @param n        Number of obstacles (max FRENET_MAX_OBSTACLES)
 * @return 0 on success, -1 on invalid input (handle invalidated)
 */
int frenet_set_obstacles_v(FrenetHandle* fh,
                           const double* ox, const double* oy,
                           const double* ow, const double* ol,
                           const double* vx, const double* vy, int n);

/**
 * Plan an optimal trajectory.
 * @param ego_s       Current longitudinal position along reference path (m)
 * @param ego_d       Current lateral offset from reference path (m)
 * @param ego_speed   Current speed (m/s), finite, in [0, 100]
 * @param target_speed Desired cruising speed (m/s), finite, in [0, 100]
 * @param out_s       Output: s coordinates along reference path [max_pts]
 * @param out_d       Output: lateral offsets [max_pts]
 * @param out_speed   Output: speeds at each point [max_pts]
 * @param max_pts     Max number of output points (>= 1)
 * @return            Number of waypoints written (0 if planning
 *                    failed or any input/output was invalid)
 */
int frenet_plan(FrenetHandle* fh,
                double ego_s, double ego_d, double ego_speed,
                double target_speed,
                double* out_s, double* out_d, double* out_speed,
                int max_pts);

/** Same as frenet_plan but with the true initial lateral velocity
 *  ego_d_dot (m/s, derivative of lateral offset d). Passing 0 while
 *  the vehicle already moves laterally makes every replan pretend
 *  lateral rest and steepen the quintic profile (r157_cut_out
 *  overshoot, nightly regression 2026-12-20..). */
int frenet_plan_lat(FrenetHandle* fh,
                    double ego_s, double ego_d, double ego_d_dot,
                    double ego_speed, double target_speed,
                    double* out_s, double* out_d, double* out_speed,
                    int max_pts);

/** Destroy the planner and free resources (NULL-safe) */
void frenet_destroy(FrenetHandle* fh);

#ifdef __cplusplus
}
#endif

#endif /* FRENET_BRIDGE_H */
