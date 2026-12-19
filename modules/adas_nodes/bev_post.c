/**
 * bev_post.c — BEV 后处理实现：BevPostDet[] → ObstacleList
 *
 * 与 perception_node 的 ground_truth 分支输出契约严格对齐：
 *   Ob->x/y/vx/vy = 车体系；type = 生成的 ObstacleType；lane_id 由世界系 y 推导。
 *
 * 类型映射（内部编码 → 生成的 ObstacleType）：
 *   内部 0→车 1→行人 2→自行车 3→施工；外部 OBJ_TYPE_* 从 1 起，
 *   故 out = int_type + 1（等价于感知里的 BEV_OBJ_* 语义互换表）。
 */
#include "bev_post.h"
#include "perception_contract.h"  /* R12 det 值域单源 */
#include "road_geometry.h"

#include <stddef.h>

/* 依赖生成的 adas_msgs_gen.h，拿到 ObstacleList/Obstacle/ObstacleType 定义。
 * 由于本头文件在编译期强类型，且 perception_node 也是这么用的，故按项目惯例直接引。 */
#include "adas_msgs_gen.h"

int bev_post_to_obstacle_list_ex(void* list,
                                 const BevPostDet* dets, int n_dets,
                                 uint32_t frame_id,
                                 int n_lanes, double lane_width,
                                 int road_oneway,
                                 uint32_t* truncated_out) {
    if (truncated_out) *truncated_out = 0;
    if (!list || !dets) return -1;
    ObstacleList* ol = (ObstacleList*)list;
    /* R12 值域门：负计数/车道几何损坏/det 任一字段超域
     * 整帧拒绝（count 清零、返回 -1），调用方 producer_fail
     * 停发——旧口径 NaN/1e30 det 直入 ObstacleList，且
     * lane_width=NaN 静默走 lane_idx 垃圾值。 */
    /* R17 road_oneway 只认 0/1（与 clusters geo_ok 同
     * 口径）：99/-1 旧口径按单向算 lane_id 静默放行，
     * 两面同输入分叉。 */
    if (n_dets < 0 ||
        (road_oneway != 0 && road_oneway != 1) ||
        !perception_road_geometry_ok((double)n_lanes, lane_width)) {
        ol->count = 0;
        return -1;
    }
    /* R14 超容量值域门：先对全部 n_dets 过值域门再
     * 截断——毒 det 在第 129 位不得被截断吞掉整帧
     * 放行，与原生 decode 超容量峰值域外整帧 -1
     * 同口径。截断计数只在整帧合法时回填。 */
    for (int i = 0; i < n_dets; ++i) {
        const BevPostDet* d = &dets[i];
        /* R16 det 内部 type 枚举域（0..3）与浮点值域
         * 同门全行校验，含超容量行：type=99/-1 旧口径
         * default 映射 UNKNOWN 静默放行。 */
        if (!perception_bev_det_type_ok(d->type) ||
            !perception_det_domain_ok(
                d->x, d->y, d->vx, d->vy, d->width, d->length,
                d->confidence, d->world_y, d->z, d->height,
                d->heading)) {
            ol->count = 0;
            return -1;
        }
    }
    if (n_dets > BEV_POST_MAX_DET) {
        if (truncated_out)
            *truncated_out = (uint32_t)(n_dets - BEV_POST_MAX_DET);
        n_dets = BEV_POST_MAX_DET;
    }
    ol->frame_id = frame_id;

    int cnt = 0;
    for (int i = 0; i < n_dets; ++i) {
        const BevPostDet* d = &dets[i];
        Obstacle* ob = &ol->obstacles[cnt];
        ob->id   = (uint32_t)(frame_id * 100 + (uint32_t)cnt);
        ob->x    = d->x;
        ob->y    = d->y;
        ob->vx   = d->vx;
        ob->vy   = d->vy;
        ob->width  = d->width;
        ob->length = d->length;
        ob->confidence = d->confidence;
        ob->z       = d->z;
        ob->height  = (d->height > 0.05f) ? d->height : ((d->type == 1) ? 1.7f : 1.5f);
        ob->heading = d->heading;

        /* 类型：内部 0..3 → ObstacleType 1..4（入口已
         * 过枚举域门，default 不可达，保留纵深映射） */
        switch (d->type) {
            case 0: ob->type = OBJ_TYPE_VEHICLE;    break;
            case 1: ob->type = OBJ_TYPE_PEDESTRIAN; break;
            case 2: ob->type = OBJ_TYPE_CYCLIST;    break;
            case 3: ob->type = OBJ_TYPE_CONSTRUCTION; break;
            default: ob->type = OBJ_TYPE_UNKNOWN;   break;
        }
        /* R16 hint 显式清零：list 槽位复用时旧帧 hint
         * 残留不得冒充本帧 lane_match 证据。 */
        ob->obs_lane_match_hint = 0;

        /* lane_id：世界系 y → 车道索引（含单向路 side_offset，与 perception/planning 同源） */
        ob->lane_id = (int8_t)lane_idx_from_y(
            d->world_y, n_lanes, lane_width, 0.0,
            lane_group_side_offset(n_lanes, lane_width, road_oneway));

        cnt++;
    }
    ol->count = (uint32_t)cnt;
    return cnt;
}
/* R13 旧入口截断显形：超容量时在 list.degraded 置
 * TRUNCATED 位，部分帧不得冒充完整场景（调用方若
 * 随后整表重写 degraded 须改用 ex 版合并计数）。 */
int bev_post_to_obstacle_list(void* list,
                              const BevPostDet* dets, int n_dets,
                              uint32_t frame_id,
                              int n_lanes, double lane_width,
                              int road_oneway) {
    uint32_t truncated = 0;
    int cnt = bev_post_to_obstacle_list_ex(
        list, dets, n_dets, frame_id, n_lanes, lane_width,
        road_oneway, &truncated);
    if (cnt >= 0 && truncated > 0 && list) {
        ObstacleList* ol = (ObstacleList*)list;
        ol->degraded = (uint8_t)(ol->degraded |
                                 PERCEPTION_DEGRADED_TRUNCATED);
    }
    return cnt;
}
