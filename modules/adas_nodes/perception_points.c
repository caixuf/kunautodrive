/**
 * perception_points.c — 感知点云消费的纯逻辑实现（详见 perception_points.h）
 */

#include "perception_points.h"
#include "perception_contract.h"  /* intensity/z 消费域单源（R5/R6） */
#include "cluster_obstacle.h"  /* R19 三簇出口共用转换 */
#include "road_geometry.h"

#include <math.h>
#include <string.h>

/* 容量必须与消息契约一致：LidarPointCloud.points[] 长度就是"一帧最多多少点"的
 * 权威。改了消息定义而忘了改这里（或反之）→ 编译即失败。 */
_Static_assert(PERCEPTION_MAX_CLOUD_POINTS ==
                   (sizeof(((LidarPointCloud*)0)->points) /
                    sizeof(((LidarPointCloud*)0)->points[0])),
               "PERCEPTION_MAX_CLOUD_POINTS 与 LidarPointCloud.points[] 容量不一致");

uint32_t perception_points_from_cloud_ex(const LidarPointCloud* cloud,
                                         Point3D* out, uint32_t max_out,
                                         double max_range_m, double min_range_m,
                                         PerceptionCloudStats* stats) {
    if (stats) {
        stats->contract_violation = 0;
        stats->dropped_nonfinite = 0;
        stats->dropped_range = 0;
    }
    if (!cloud || !out || max_out == 0) {
        if (stats) stats->contract_violation = 1;
        return 0;
    }
    if (cloud->count > PERCEPTION_MAX_CLOUD_POINTS) {
        if (stats) stats->contract_violation = 1;  /* 契约违反：坏帧 */
        return 0;
    }
    if (max_range_m <= 0.0) max_range_m = 200.0;
    if (min_range_m < 0.0)  min_range_m = 0.0;
    const double max_range_sq = max_range_m * max_range_m;
    const double min_range_sq = min_range_m * min_range_m;

    uint32_t n = 0;
    for (uint32_t i = 0; i < cloud->count && n < max_out; i++) {
        const LidarPoint* p = &cloud->points[i];
        /* R5 intensity / R6 z 超消费域按非有限同账（与 BEV
         * stats 同口径单源，perception_contract.h §5）；球面
         * 量程内 z=70/-20 同样超域，标度不匹配显形为 dropped
         * 计数，不许一处 valid 一处 dropped 分叉。 */
        if (!isfinite(p->x) || !isfinite(p->y) ||
            !perception_point_domain_ok(p->z, p->intensity)) {
            if (stats) stats->dropped_nonfinite++;
            continue;
        }
        const double r_sq = (double)p->x * p->x + (double)p->y * p->y +
                            (double)p->z * p->z;
        if (r_sq > max_range_sq || r_sq < min_range_sq) {
            if (stats) stats->dropped_range++;
            continue;
        }
        out[n].x         = p->x;
        out[n].y         = p->y;
        out[n].z         = p->z;
        out[n].intensity = p->intensity;
        n++;
    }
    return n;
}

uint32_t perception_points_from_cloud(const LidarPointCloud* cloud,
                                      Point3D* out, uint32_t max_out,
                                      double max_range_m, double min_range_m) {
    return perception_points_from_cloud_ex(cloud, out, max_out,
                                           max_range_m, min_range_m, NULL);
}

/* ── 碎片合并（2026-09-22）────────────────────────────────────────
 *
 * 一个目标在斜视/近距离下会被 DBSCAN 切成多个簇（典型：车的"正面"主簇 +
 * "近侧面"细长条；8m/10° 实测 2001 点 + 47 点，见 docs/HANDOFF_2026-09-22.md §13）。
 * 一个目标报成多个障碍物本身就不对，而且碎片会直达 planning / behavior / safety
 * （三者都直接订阅 `perception/obstacles`）。这里把"同一目标的碎片"并回一个。
 *
 * ⚠️ **不要**把它和 `straight_road` 那条 FAIL 联系起来：我最初以为是碎片把 ego
 * 挤出路面，已被 docs/HANDOFF_2026-09-23.md §2/§4 的 A/B 推翻（真因是
 * `behavior_planner` 把**空**障碍物列表当成"感知没就绪"→ 整块决策被跳过）。
 * 本合并的 **E2E 收益未证实**，按"正确性 + 单测"收下，不作为任何东西的前置。
 *
 * 判据（两条同时满足）：
 *   1. 两簇包围盒的**间隙** ≤ FRAGMENT_MERGE_GAP_M。相邻车道中心距 3.5m、车宽
 *      2.0m → 空隙 1.5m，故取 1.0m 留 0.5m 余量。
 *   2. 并集包围盒仍像**一辆车**的占地（x ≤ 8.0m、y ≤ 3.5m）—— 第二道闸，防
 *      "把相邻车道的两辆车并成一辆"：两车 2.0m + 1.5m + 2.0m = 5.5m > 3.5m → 拒绝。
 *
 * ⚠️ ClusterBounds 的命名是反的：width = x 向跨度（径向）、length = y 向跨度（横向）。
 */
#define FRAGMENT_MERGE_GAP_M   1.0
#define FRAGMENT_MERGE_MAX_X_M 8.0
#define FRAGMENT_MERGE_MAX_Y_M 3.5

/* 两包围盒之间的最小 3D 间隙（重叠时为 0；z 轴隔离高架上下层碎片不误并）。 */
static double fragment_box_gap(const ClusterBounds* a, const ClusterBounds* b) {
    const double dx = fabs((double)a->cx - (double)b->cx) -
                      0.5 * ((double)a->width + (double)b->width);
    const double dy = fabs((double)a->cy - (double)b->cy) -
                      0.5 * ((double)a->length + (double)b->length);
    const double gx = (dx > 0.0) ? dx : 0.0;
    const double gy = (dy > 0.0) ? dy : 0.0;
    const double az0 = (double)a->min_z, az1 = (double)a->max_z;
    const double bz0 = (double)b->min_z, bz1 = (double)b->max_z;
    const double gz = (az1 < bz0) ? (bz0 - az1) : ((bz1 < az0) ? (az0 - bz1) : 0.0);
    return sqrt(gx * gx + gy * gy + gz * gz);
}

/* 并集：包围盒取并、点数为和、z 取并、类型取点数多的那半（正面主簇才是"车"）。 */
static ClusterBounds fragment_union(const ClusterBounds* a, const ClusterBounds* b) {
    const double ax0 = (double)a->cx - 0.5 * (double)a->width;
    const double ax1 = (double)a->cx + 0.5 * (double)a->width;
    const double ay0 = (double)a->cy - 0.5 * (double)a->length;
    const double ay1 = (double)a->cy + 0.5 * (double)a->length;
    const double bx0 = (double)b->cx - 0.5 * (double)b->width;
    const double bx1 = (double)b->cx + 0.5 * (double)b->width;
    const double by0 = (double)b->cy - 0.5 * (double)b->length;
    const double by1 = (double)b->cy + 0.5 * (double)b->length;
    const double x0 = (ax0 < bx0) ? ax0 : bx0;
    const double x1 = (ax1 > bx1) ? ax1 : bx1;
    const double y0 = (ay0 < by0) ? ay0 : by0;
    const double y1 = (ay1 > by1) ? ay1 : by1;

    ClusterBounds m = *a;
    m.cx     = (float)(0.5 * (x0 + x1));
    m.cy     = (float)(0.5 * (y0 + y1));
    m.width  = (float)(x1 - x0);
    m.length = (float)(y1 - y0);
    m.min_z  = (a->min_z < b->min_z) ? a->min_z : b->min_z;
    m.max_z  = (a->max_z > b->max_z) ? a->max_z : b->max_z;
    m.point_count = a->point_count + b->point_count;
    m.confidence  = (a->confidence > b->confidence) ? a->confidence : b->confidence;
    m.cls = (a->point_count >= b->point_count) ? a->cls : b->cls;
    return m;
}

/* 就地合并（数组被改写、有效元素被挪到前部）；返回合并后的簇数。 */
static int fragment_merge_inplace(ClusterBounds* cs, int n) {
    if (n < 2) return n;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < n; i++) {
            for (int j = i + 1; j < n; j++) {
                if (fragment_box_gap(&cs[i], &cs[j]) > FRAGMENT_MERGE_GAP_M) continue;
                const ClusterBounds m = fragment_union(&cs[i], &cs[j]);
                if ((double)m.width  > FRAGMENT_MERGE_MAX_X_M ||
                    (double)m.length > FRAGMENT_MERGE_MAX_Y_M) {
                    continue;   /* 并起来不像一辆车 → 不并（防跨车道误并） */
                }
                cs[i] = m;
                cs[j] = cs[n - 1];
                n--;
                j--;
                changed = 1;
            }
        }
    }
    return n;
}

/* R19 lane 回调上下文：车体系簇中心 → 世界 y → 车道索引
 * （最左 = 0，最右 = lc-1），反查走 road_geometry.h
 * （含单向路 side_offset）与 planning/behavior 同源。
 * pose/wy 不可用 lane_id=-1 + AUX 显形，不回默认位姿
 * 伪造归属（R17 wy 有限门：簇中心巨值使 wy 非有限/
 * 超量级时强转前封 UB）。 */
typedef struct {
    const PerceptionFramePose* pose;
    int    lane_count;
    double lane_width;
    int    geo_ok;
    int    pose_ok;
    double cos_heading;
    double sin_heading;
} PerceptionLaneCtx;

static int perception_cluster_lane_id(const ClusterBounds* cb,
                                      int cluster_index, void* ctx,
                                      float* world_y_out,
                                      int* aux_stale_out) {
    (void)cluster_index;
    const PerceptionLaneCtx* c = (const PerceptionLaneCtx*)ctx;
    const double wy = c->pose->ego_y + (double)cb->cx * c->sin_heading +
                      (double)cb->cy * c->cos_heading;
    const int wy_ok = c->pose_ok && isfinite(wy) &&
                      fabs(wy) <= 1000000.0;
    if (world_y_out) *world_y_out = wy_ok ? (float)wy : 0.0f;
    if (aux_stale_out) *aux_stale_out = wy_ok ? 0 : 1;
    if (!wy_ok) return -1;
    return lane_idx_from_y(
        wy, c->lane_count, c->lane_width, 0.0,
        lane_group_side_offset(c->lane_count, c->lane_width,
                               c->geo_ok ? c->pose->road_oneway : 0));
}

uint32_t perception_clusters_to_obstacles(const ClusterBounds* clusters,
                                          int n_clusters,
                                          const PerceptionFramePose* pose,
                                          ObstacleList* out) {
    if (!pose || !out) return 0;
    if (!clusters && n_clusters > 0) return 0;  /* 无聚类（确证空帧）仍须 memset+打戳 */
    memset(out, 0, sizeof(*out));
    out->frame_id = pose->frame_id;
    /* 时间戳回填：memset 后必须从 pose 带回输入采样时刻，否则 sensor 模式
     * timestamp_us 恒 0，下游无法算 age（⑪ 第一刀实锤修复）。 */
    out->timestamp_us = pose->timestamp_us;

    /* R16 车道几何域门：lane_count/lane_width 超域
     * （lane_count=1000 时 lane_idx 可达 999、int8
     * 强转回绕成垃圾 lane_id；lane_width=NaN 时索引
     * 判定全假）回默认几何并置 AUX_STALE 位显形，
     * 产出 lane_id 恒在枚举 lane 域 [-1,15] 内。
     * 节点调用方 road 几何已过 validator，存量零触发。 */
    const int geo_ok = perception_road_geometry_ok(
        (double)pose->lane_count, pose->lane_width) &&
        (pose->road_oneway == 0 || pose->road_oneway == 1);
    const int    lc = geo_ok ? pose->lane_count : 2;
    const double lw = geo_ok ? pose->lane_width : 3.5;
    /* R17 pose 有限门：ego_y/ego_heading 非有限或超
     * 量级（ego_y 与 det world_y 帽 1e6 同级、heading
     * 走 perception_heading_ok 单源）时 wy 非有限，
     * lane_idx_from_y 对 NaN/巨值 offset 直接 (int)
     * 强转是 UB 且产出垃圾 lane_id 整帧 degraded=0。
     * pose 不可用整帧置 AUX_STALE、lane_id=-1 未分配
     * 显形，不回默认位姿伪造车道归属。节点调用方
     * pose 来自已验 aux，存量零触发。 */
    /* R18 pose 量级门补齐：mount 只验有限时
     * mount=1e308 过门、产出 z=min_z+(float)mount
     * 强转溢出 inf 且 degraded=0；mount 域与
     * perception params lidar_height_m [0,10] 同口径，
     * ego_z 与 ego_y 同帽 1e6。mount 超域产出 z 按
     * 0 计（整帧 AUX 显形），不产非有限 z。 */
    const int mount_ok = isfinite(pose->lidar_mount_height_m) &&
        pose->lidar_mount_height_m >= 0.0 &&
        pose->lidar_mount_height_m <= PERCEPTION_LIDAR_MOUNT_MAX_M;
    const double mount_eff = mount_ok ? pose->lidar_mount_height_m : 0.0;
    const int pose_ok = isfinite(pose->ego_y) &&
        fabs(pose->ego_y) <= 1000000.0 &&
        perception_heading_ok(pose->ego_heading) &&
        isfinite(pose->ego_z) &&
        fabs(pose->ego_z) <= 1000000.0 &&
        mount_ok;
    if (!geo_ok || !pose_ok)
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_AUX_STALE);
    const double ch = pose_ok ? cos(pose->ego_heading) : 1.0;
    const double sh = pose_ok ? sin(pose->ego_heading) : 0.0;

    /* 先收有效簇，再把同一目标的碎片并回一个（见上面的说明）。
     * R13 截断显形：有效簇超容量不静默丢弃，整帧置
     * TRUNCATED 位（碎片合并只在容量内进行，超容量簇
     * 未参与合并即部分帧，保守显形）。 */
    ClusterBounds merged[PERCEPTION_MAX_OBSTACLES];
    int n_merged = 0;
    uint32_t n_valid = 0;
    for (int ci = 0; ci < n_clusters; ci++) {
        if (clusters[ci].point_count < 3) continue;
        /* R17 簇字段有限门 + R18 簇出口值域门：有限性
         * 不等于值域——confidence=99、中心/尺寸/z
         * 跨度 1e30、宽/长半未知旧口径整段直入完好
         * 帧。簇字段过 perception_cluster_domain_ok
         * 单源（det 域同帽分型），超域逐簇丢弃计数
         * 显形（PARTIAL_DROP + dropped_nonfinite），
         * 不毒化整帧、也不静默；碎片合并后产出另过
         * 全字段域纵深复验。 */
        const ClusterBounds* c = &clusters[ci];
        if (cluster_class_value(c) < (int)CLS_UNKNOWN ||
            cluster_class_value(c) > (int)CLS_CYCLIST ||
            !perception_cluster_domain_ok(
                c->cx, c->cy, c->width, c->length,
                c->confidence, c->min_z, c->max_z,
                c->point_count)) {
            if (out->dropped_nonfinite < UINT32_MAX)
                out->dropped_nonfinite++;
            out->degraded = (uint8_t)(out->degraded |
                                      PERCEPTION_DEGRADED_PARTIAL_DROP);
            continue;
        }
        n_valid++;
        if (n_merged < (int)PERCEPTION_MAX_OBSTACLES)
            merged[n_merged++] = clusters[ci];
    }
    if (n_valid > PERCEPTION_MAX_OBSTACLES)
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_TRUNCATED);
    n_merged = fragment_merge_inplace(merged, n_merged);

    /* R19 转换本体走 cluster_obstacle.h 单源（与
     * lidar_driver/stereo 同一转换同门）：簇值域复验
     * + cls 枚举域 + 产出全字段域纵深，超域逐簇丢弃
     * 计数。point_count 上限在此为碎片并集求和的
     * 溢出守卫（输入簇已过 2048 帧容量预门，合并后
     * 点数为碎片和），故传 ABS_MAX；其余字段域与
     * 输入面逐字同口径。 */
    PerceptionLaneCtx lane_ctx;
    lane_ctx.pose = pose;
    lane_ctx.lane_count = lc;
    lane_ctx.lane_width = lw;
    lane_ctx.geo_ok = geo_ok;
    lane_ctx.pose_ok = pose_ok;
    lane_ctx.cos_heading = ch;
    lane_ctx.sin_heading = sh;
    ClusterObstacleOptions opt;
    memset(&opt, 0, sizeof(opt));
    opt.frame_id = pose->frame_id;
    opt.max_obstacles = (int)PERCEPTION_MAX_OBSTACLES;
    opt.min_point_count = 3;
    opt.point_count_max = PERCEPTION_CLUSTER_POINT_COUNT_ABS_MAX;
    opt.z_offset_m = mount_eff;
    opt.default_height_m = 0.0f;  /* 按 type 默认高 */
    opt.lane_fn = perception_cluster_lane_id;
    opt.lane_ctx = &lane_ctx;
    ClusterObstacleStats cstats;
    const uint32_t n = cluster_obstacles_convert(
        merged, n_merged, &opt, out, &cstats);
    if (cstats.dropped > 0) {
        const uint32_t room = UINT32_MAX - out->dropped_nonfinite;
        out->dropped_nonfinite +=
            cstats.dropped < room ? cstats.dropped : room;
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_PARTIAL_DROP);
    }
    if (cstats.truncated > 0)
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_TRUNCATED);
    if (cstats.aux_stale)
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_AUX_STALE);
    return n;
}
