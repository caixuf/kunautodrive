#ifndef FLOWENGINE_CLUSTER_OBSTACLE_H
#define FLOWENGINE_CLUSTER_OBSTACLE_H

/*
 * cluster_obstacle.h — DBSCAN ClusterBounds → ObstacleList 的唯一转换。
 *
 * 三个簇出口（perception_points / lidar_driver_node /
 * stereo_vision_node）此前各自手写一份字段直抄转换：R18 给
 * perception 出口加了簇值域门 + 产出全字段域纵深，另两出口
 * 仍直抄——DBSCAN 实产半未知簇（width=0,length=3）在
 * perception 被拒、在 stereo/lidar 直入完好帧（degraded=0），
 * lidar z=100/大跨度簇同理。判定单源了、生产出口没铺满，
 * 与 cluster_class_map.h 当年三份 switch 漂移同病，转换本体
 * 收敛到本头文件，只此一份；出口差异（截断上限、噪声阈值、
 * 帧点容量、z 偏移、默认高、type/lane 回调、盖章）参数化，
 * 值域判定不许参数化绕过。
 *
 * 语义（与 R17/R18 perception 出口同口径）：
 *   - point_count < min_point_count（下限 3）的簇是噪声，
 *     静默跳过不计数（头文件明说的噪声口径）；
 *   - 其余簇全扫（含超截断上限的簇）：簇字段过
 *     perception_cluster_domain_ok_ex（point_count 上限按
 *     本出口帧点容量）+ cls 枚举域，产出 Obstacle 过
 *     perception_obstacle_fields_domain_ok 全字段域纵深；
 *     超域逐簇丢弃计数（stats.dropped），调用方并入帧账
 *     PARTIAL_DROP + dropped_nonfinite，不毒化整帧、
 *     不被截断吞掉；
 *   - 域内簇超 max_obstacles 计数 stats.truncated，调用方
 *     置 TRUNCATED 位，部分帧不得冒充完整场景；
 *   - 本函数不 memset out、不写 frame_id/timestamp/source/
 *     degraded（整帧盖章归调用方），只写 obstacles[] 前 cnt
 *     槽与 out->count；拒绝槽位不留残值（临时 Obstacle
 *     组装、过门才落槽）。
 */

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "adas_msgs_gen.h"      /* Obstacle, ObstacleList */
#include "cluster_class_map.h"  /* ClusterBounds, cluster_class_to_obs_type */
#include "perception_contract.h"

/* type 回调：返回 >=0 的 ObstacleType 覆盖类映射（如 stereo
 * MLP 分类），返回 <0 回退 cluster_class_to_obs_type；
 * 返回值仍过全字段域纵深，超域逐簇丢弃计数。 */
typedef int (*ClusterObstacleTypeFn)(const ClusterBounds* cb,
                                     int cluster_index, void* ctx);
/* lane 回调：返回 lane_id，并可回填 world_y（全字段域判定
 * 用，缺省 0）与 aux_stale（lane 不可用须整帧 AUX 显形，
 * 如 perception pose/wy 不可用时 lane_id=-1）。无回调时
 * lane_id=0（lidar/stereo 既有口径，语义面登记后续刀）。 */
typedef int (*ClusterObstacleLaneFn)(const ClusterBounds* cb,
                                     int cluster_index, void* ctx,
                                     float* world_y_out,
                                     int* aux_stale_out);

typedef struct {
    uint32_t frame_id;       /* id = frame_id*100 + 簇序 | id_namespace */
    uint32_t id_namespace;   /* 假源打标高位（dry_run），真实帧 0 */
    int      max_obstacles;  /* 截断上限 1..128（超 128 钳到容量） */
    int      min_point_count;/* 噪声阈值（<3 按 3，stereo 传 min_cluster_size） */
    int      point_count_max;/* 本出口一帧点云容量（簇 point_count 上限） */
    double   z_offset_m;     /* 产出 z = min_z + z_offset（lidar 1.8/stereo 0/perception mount） */
    float    default_height_m;/* z 跨度 <=0.08 时默认高；<=0 按 type 默认（perception） */
    ClusterObstacleTypeFn type_fn;
    void*    type_ctx;
    ClusterObstacleLaneFn lane_fn;
    void*    lane_ctx;
} ClusterObstacleOptions;

/* cls 枚举域判定须先 memcpy 成 int 再比：直接读
 * cb->cls 时，域外值（如 99）的枚举 load 本身即
 * UBSan runtime error，判定还没开始就已 UB。 */
static inline int cluster_class_value(const ClusterBounds* cb) {
    int v;
    memcpy(&v, &cb->cls, sizeof(v));
    return v;
}

typedef struct {
    uint32_t dropped;    /* 值域/cls/产出纵深拒绝的簇数 */
    uint32_t truncated;  /* 域内但超截断上限的簇数 */
    int      aux_stale;  /* lane 回调报告 lane 不可用（整帧 AUX） */
} ClusterObstacleStats;

static inline uint32_t cluster_obstacles_convert(
        const ClusterBounds* clusters, int n_clusters,
        const ClusterObstacleOptions* opt,
        ObstacleList* out, ClusterObstacleStats* stats) {
    ClusterObstacleStats local_stats;
    if (!stats) stats = &local_stats;
    memset(stats, 0, sizeof(*stats));
    if (!opt || !out) return 0;
    out->count = 0;
    if (!clusters) {
        /* 声称有簇却无数组：损坏输入逐簇计数显形，
         * 不冒充确证空帧（perception 调用方另有前置
         * 返回口径，不经此路）。 */
        if (n_clusters > 0) stats->dropped = (uint32_t)n_clusters;
        return 0;
    }
    if (n_clusters <= 0) return 0;
    int max_obstacles = opt->max_obstacles;
    if (max_obstacles <= 0) return 0;
    if (max_obstacles > 128) max_obstacles = 128;
    const int min_point_count =
        opt->min_point_count > 3 ? opt->min_point_count : 3;
    /* z_offset 域与 mount 同口径 [-10,10]：超域/非有限
     * 按 0 计并整帧 AUX 显形，不产非有限/巨值 z
     * （perception mount 超域已在 pose 门 AUX，此为
     * 直调纵深）。 */
    const int z_offset_ok = isfinite(opt->z_offset_m) &&
        opt->z_offset_m >= -(double)PERCEPTION_LIDAR_MOUNT_MAX_M &&
        opt->z_offset_m <= (double)PERCEPTION_LIDAR_MOUNT_MAX_M;
    const double z_offset = z_offset_ok ? opt->z_offset_m : 0.0;
    if (!z_offset_ok) stats->aux_stale = 1;

    uint32_t cnt = 0;
    for (int i = 0; i < n_clusters; i++) {
        const ClusterBounds* cb = &clusters[i];
        if (cb->point_count < min_point_count) continue;  /* 噪声 */
        if (cluster_class_value(cb) < (int)CLS_UNKNOWN ||
            cluster_class_value(cb) > (int)CLS_CYCLIST ||
            !perception_cluster_domain_ok_ex(
                cb->cx, cb->cy, cb->width, cb->length,
                cb->confidence, cb->min_z, cb->max_z,
                cb->point_count, opt->point_count_max)) {
            stats->dropped++;
            continue;
        }
        Obstacle ob;
        memset(&ob, 0, sizeof(ob));
        ob.id = (uint32_t)(opt->frame_id * 100u + (uint32_t)i) |
                opt->id_namespace;
        ob.x = cb->cx;   /* 车体系：x 前 */
        ob.y = cb->cy;   /* 车体系：y 左 */
        ob.z = cb->min_z + (float)z_offset;
        ob.width = cb->width;
        ob.length = cb->length;
        ob.confidence = cb->confidence;
        int type = -1;
        if (opt->type_fn) type = opt->type_fn(cb, i, opt->type_ctx);
        if (type < 0) type = (int)cluster_class_to_obs_type(cb->cls);
        {
            const float dz_span = cb->max_z - cb->min_z;
            if (dz_span > 0.08f) {
                ob.height = dz_span;
            } else if (opt->default_height_m > 0.0f) {
                ob.height = opt->default_height_m;
            } else {
                ob.height = (type == OBJ_TYPE_PEDESTRIAN) ? 1.7f :
                            (type == OBJ_TYPE_VEHICLE)    ? 1.5f : 1.0f;
            }
        }
        ob.heading = 0.0f;
        /* 速度由 tracker/fusion 跨帧关联提供，这里恒 0 */
        float world_y = 0.0f;
        int lane_aux = 0;
        const int lane_id = opt->lane_fn
            ? opt->lane_fn(cb, i, opt->lane_ctx,
                           &world_y, &lane_aux)
            : 0;
        if (lane_aux) stats->aux_stale = 1;
        /* type/lane 先以 int 过全字段域再窄化落槽：
         * 先 (int8_t) 强转时 257/999 类回调返回值
         * 回绕成域内值，判定看不见原值。 */
        if (!perception_obstacle_fields_domain_ok(
                ob.x, ob.y, ob.vx, ob.vy,
                ob.width, ob.length, ob.confidence,
                world_y, ob.z, ob.height, ob.heading,
                type, lane_id, ob.obs_lane_match_hint)) {
            stats->dropped++;
            continue;
        }
        ob.type = (int8_t)type;
        ob.lane_id = (int8_t)lane_id;
        if (cnt < (uint32_t)max_obstacles) {
            out->obstacles[cnt++] = ob;
        } else {
            stats->truncated++;
        }
    }
    out->count = cnt;
    return cnt;
}

#endif /* FLOWENGINE_CLUSTER_OBSTACLE_H */
