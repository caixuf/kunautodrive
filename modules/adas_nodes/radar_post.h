#ifndef RADAR_POST_H
#define RADAR_POST_H

/*
 * 雷达后处理 — RadarFrame → ObstacleList（方向一：多模态感知冗余）。
 *
 * 为什么需要：`radar_model.h` 只负责"生成一帧雷达量测"，但全仓此前**没有消费者** ——
 * `enable_radar=1` 打开后 `sensor/radar` 发进总线，perception/fusion 都不订阅，
 * 雷达等于发进虚空。方向一要求"任一模态失效时剩余模态仍能支撑安全"，
 * 第一步就是让雷达目标能进入与 LiDAR/视觉同构的障碍物契约。
 *
 * 与 `radar_model.h` / `lidar_scan.h` 同一策略：纯函数、header-only 抽取，
 * 节点与单测链接**同一份实现**，无副本漂移。
 *
 * 坐标约定（与 `Obstacle` 契约一致）：
 *   - 输入 RadarTarget：range_m / azimuth_deg（正 = 左）/ range_rate_mps（正 = 远离）
 *   - 输出 Obstacle：x = 纵向（车头前为正），y = 横向（左为正），单位 m
 *   - az→body：x = r·cos(az), y = r·sin(az)
 *   - 相对速度：雷达只有**径向**分量。在"目标沿视线方向无横向相对运动"的
 *     标准假设下，v_rel ≈ range_rate · (cos az, sin az)。这是雷达跟踪的常规
 *     保守假设，不是凭空补全 —— 横向速度未知时置 0 会伪造"横着飘"的假象。
 *     ⚠ range_rate 本身由 `radar_build_frame` 生成时只投影了 ego 速度（仿真输入
 *     没有各障碍物速度，见 radar_model.h 注释），运动目标的速度分量不完整。
 *
 * 不伪造的量：宽/长/类型/车道归属。雷达单帧给不出这些，一律置未知
 * （width=length=0, type=OBJ_TYPE_UNKNOWN, lane_id=-1），由下游融合按需补。
 */

#include "adas_msgs_gen.h"
#include "perception_contract.h"  /* R13 TRUNCATED 位单源 */
#include "radar_model.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 雷达目标在融合后的 ID 命名空间。高位置 1，避免与视觉/点云目标的
 * 小整数 ID 撞号（消费者合并多路时靠它区分来源）。 */
#define RADAR_OBSTACLE_ID_NAMESPACE 0x80000000u

/* ObstacleList 的槽位数（与 msg/adas_msgs.msg 的 obstacles[128] 同源推导，
 * 不在两处各写一个 128 魔数）。 */
#define RADAR_OBSTACLE_CAPACITY \
    (sizeof(((ObstacleList*)0)->obstacles) / sizeof(Obstacle))

/**
 * 确定性置信度：距离越远越低，弱 RCS 再降一档。
 *
 *   t    = clamp(1 − range/range_max, 0, 1)
 *   span = (rcs >= 0 dBsm) ? 0.5 : 0.25
 *   conf = 0.5 + span·t          → [0.5, 1.0]（强目标）/ [0.5, 0.75]（弱目标）
 *
 * 性质（单测锁定）：对 range 单调不增；同一输入恒等；结果恒在 [0,1]。
 */
static inline float radar_obstacle_confidence(float range_m,
                                              float range_max_m,
                                              float rcs_dbsm) {
    if (!(range_max_m > 0.0f) || !(range_m >= 0.0f)) {
        return 0.0f;
    }
    float t = 1.0f - range_m / range_max_m;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const float span = (rcs_dbsm >= 0.0f) ? 0.5f : 0.25f;
    return 0.5f + span * t;
}

/**
 * 一帧雷达量测 → 车体系 ObstacleList。
 *
 * @param frame       雷达帧（targets[0..count-1] 有效）
 * @param range_max_m 量程上限（仅用于置信度；量程门已在建模侧做过）
 * @param out         输出（先清零；最多写 ObstacleList 的 128 槽）
 * @return 写入的障碍物数量
 */
static inline uint32_t radar_frame_to_obstacles(const RadarFrame* frame,
                                                double range_max_m,
                                                ObstacleList* out) {
    if (!frame || !out) return 0;

    memset(out, 0, sizeof(*out));
    out->timestamp_us = frame->timestamp_us;
    out->frame_id = frame->frame_id;

    uint32_t cap = frame->count;
    if (cap > RADAR_MAX_TARGETS) {
        cap = RADAR_MAX_TARGETS;
        /* R13 截断显形：超容量量测不静默丢弃。 */
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_TRUNCATED);
    }

    uint32_t n = 0;
    for (uint32_t i = 0; i < cap; i++) {
        const RadarTarget* t = &frame->targets[i];
        /* R15 量测入口值域门（契约单源）：range 量程域
         * （det xy 帽封顶）/ azimuth ±180° / range_rate
         * 80m/s / rcs 有限。旧口径只验三字段有限，
         * range=1e30 产出 x=-3e29 直入 ObstacleList、
         * range_rate=500 产出 vx=500、rcs=NaN 靠比较
         * 回退弱目标档。超域量测逐个丢弃并计数显形
         * （PARTIAL_DROP + dropped_nonfinite），不与
         * 确证无目标同形；range<=0 的槽位同账（生产者
         * count 内只填有效量测，空槽/负 range 是损坏）。 */
        if (!perception_radar_target_ok(t->range_m, t->azimuth_deg,
                                        t->range_rate_mps,
                                        t->rcs_dbsm, range_max_m)) {
            if (out->dropped_nonfinite < UINT32_MAX)
                out->dropped_nonfinite++;
            out->degraded = (uint8_t)(out->degraded |
                                      PERCEPTION_DEGRADED_PARTIAL_DROP);
            continue;
        }

        const double az = (double)t->azimuth_deg * M_PI / 180.0;
        const float c = (float)cos(az);
        const float s = (float)sin(az);

        Obstacle* o = &out->obstacles[n];
        o->id = RADAR_OBSTACLE_ID_NAMESPACE |
                ((frame->frame_id * RADAR_MAX_TARGETS + i) & 0x7FFFFFFFu);
        o->x = t->range_m * c;
        o->y = t->range_m * s;
        o->vx = t->range_rate_mps * c;
        o->vy = t->range_rate_mps * s;
        o->width = 0.0f;
        o->length = 0.0f;
        o->lane_id = -1;
        o->type = OBJ_TYPE_UNKNOWN;
        o->confidence = radar_obstacle_confidence(t->range_m,
                                                  (float)range_max_m,
                                                  t->rcs_dbsm);
        o->obs_lane_match_hint = 0;   /* 雷达目标不打判定性 hint */
        o->z = 0.0f;                  /* 2D 雷达无高程测量：默认同层 */
        o->height = 1.5f;
        o->heading = 0.0f;
        /* R15 产出纵深：转换后全字段过 obstacle 域门
         * （宽/长 0=未知合法），与 bev_post/postprocess
         * 出口同口径，量测门与产出门双保险。R16 全字段
         * 含 type/lane_id/hint 枚举 lane 域（本产出恒
         * UNKNOWN/-1/0，纵深防改码分叉）。 */
        if (!perception_obstacle_fields_domain_ok(
                o->x, o->y, o->vx, o->vy, o->width, o->length,
                o->confidence, o->y, o->z, o->height, o->heading,
                (int)o->type, (int)o->lane_id,
                (int)o->obs_lane_match_hint)) {
            memset(o, 0, sizeof(*o));
            if (out->dropped_nonfinite < UINT32_MAX)
                out->dropped_nonfinite++;
            out->degraded = (uint8_t)(out->degraded |
                                      PERCEPTION_DEGRADED_PARTIAL_DROP);
            continue;
        }
        n++;
    }
    out->count = n;
    return n;
}

/**
 * 把雷达障碍物并入感知输出（方向一：冗余模态不重复计数）。
 *
 * 规则：雷达目标若与**已有**障碍物（LiDAR/视觉，或先并入的雷达目标）在车体系
 * 平面距离 < dedupe_radius_m，视为同一物理目标 → 跳过；否则追加。
 * 这是"冗余不重复"的最小实现：不做置信度加权/航迹融合（那需要跨模态关联与
 * 时间同步，属后续融合层；本函数只保证数量语义 —— 同一目标不会因为多一个
 * 模态而变成两个）。
 *
 * 不修改 radar 输入；out 的 frame_id/timestamp 保持感知侧原值。
 * @return 实际追加的障碍物数
 */
static inline uint32_t radar_merge_into_obstacles(const ObstacleList* radar,
                                                  ObstacleList* out,
                                                  float dedupe_radius_m) {
    if (!radar || !out) return 0;
    /* 去重半径纵深：params 域 [0,50]m。直调 inf 时
     * r2=inf 全部判重复静默吞掉雷达帧，封顶 50 与
     * params 同口径；NaN/负回 0（只去重同位置）。 */
    if (!(dedupe_radius_m >= 0.0f)) dedupe_radius_m = 0.0f;
    if (dedupe_radius_m > 50.0f) dedupe_radius_m = 50.0f;
    const float r2 = dedupe_radius_m * dedupe_radius_m;

    /* R16 盖章位合并传播单源：源帧 degraded 全位
     * （含未知位，RADAR 的 MODALITY 源描述位除外）
     * + source 自带证据（假源/超域 source 补位）
     * 无条件并入主帧，不以 added>0
     * 为条件——R14 只传播 TRUNCATED、R15 只传播
     * PARTIAL_DROP 时，FAKE/AUX/TS/MODALITY 源帧
     * 目标并入后整帧可 degraded=0 冒充完好真实帧。
     * 输入/主帧 count 超 ObstacleList 容量同置
     * TRUNCATED，超容量目标不静默丢弃。 */
    out->degraded = (uint8_t)(out->degraded |
        perception_merged_stamp_bits(radar->source,
                                     radar->degraded,
                                     radar->dropped_nonfinite));
    /* R17 id 打标证据合并扫描：候选 id 带假源命名空间
     * （GT/dry_run/直通）是契约 §8 另一路假源证据，
     * 只看 source/degraded/dropped 三面时，打标目标
     * 并入完好真实帧 degraded 可为 0 洗白（消费侧
     * 只有 traversability 计 tagged_count，其余只看
     * degraded 位的消费方看不见）。容量内候选全扫，
     * 不以实际追加为条件（全重复/全拒绝同账，R14
     * 先例）；补 FAKE 位显形，目标本身不因此拒绝
     * ——与假源 source 帧传播同口径。 */
    {
        const uint32_t scan_n =
            radar->count < RADAR_OBSTACLE_CAPACITY
                ? radar->count : (uint32_t)RADAR_OBSTACLE_CAPACITY;
        for (uint32_t i = 0; i < scan_n; i++) {
            if (perception_id_is_tagged_fake(
                    radar->obstacles[i].id)) {
                out->degraded = (uint8_t)(out->degraded |
                    PERCEPTION_DEGRADED_FAKE_SOURCE);
                break;
            }
        }
    }
    if (radar->count > RADAR_OBSTACLE_CAPACITY ||
        out->count > RADAR_OBSTACLE_CAPACITY) {
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_TRUNCATED);
    }
    /* R15 源帧丢弃账合并传播：雷达量测超域丢弃
     * （PARTIAL_DROP + dropped_nonfinite）并入主帧
     * 不得在合并面蒸发——部分证据冒充完整与截断
     * 位丢失同族。候选级坏目标在下方逐个同账。 */
    if ((radar->degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) ||
        radar->dropped_nonfinite > 0) {
        out->degraded = (uint8_t)(out->degraded |
                                  PERCEPTION_DEGRADED_PARTIAL_DROP);
        /* 饱和加：伪造帧 dropped=UINT32_MAX 不回绕成小账。 */
        out->dropped_nonfinite =
            radar->dropped_nonfinite >
                    UINT32_MAX - out->dropped_nonfinite
                ? UINT32_MAX
                : out->dropped_nonfinite + radar->dropped_nonfinite;
        if (out->dropped_nonfinite == 0)
            out->dropped_nonfinite = 1;  /* 位与账一致性 */
    }
    uint32_t added = 0;
    for (uint32_t i = 0; i < radar->count && i < RADAR_OBSTACLE_CAPACITY; i++) {
        const Obstacle* cand = &radar->obstacles[i];
        /* R15 候选值域门：merge 是 ObstacleList 入口，
         * NaN/有限极大候选旧口径去重比较恒假直接追加
         * 进主帧。超域候选逐个拒绝并计数显形（与
         * bev_post 整帧拒绝分工：merge 面主帧是已验
         * 感知帧，坏雷达候选不毒化整帧、也不静默）。
         * R16 全字段含 type/lane_id/hint 枚举 lane 域，
         * 且径向距离须过雷达 range 下界——绕过量测门
         * 直拼候选在 ego 原点塞置信度 1.0 假目标与
         * range=1e-30 量测同形，同门拒绝。 */
        if (!perception_obstacle_fields_domain_ok(
                cand->x, cand->y, cand->vx, cand->vy,
                cand->width, cand->length, cand->confidence,
                cand->y, cand->z, cand->height, cand->heading,
                (int)cand->type, (int)cand->lane_id,
                (int)cand->obs_lane_match_hint) ||
            hypot((double)cand->x, (double)cand->y) <
                (double)PERCEPTION_RADAR_RANGE_MIN_M) {
            if (out->dropped_nonfinite < UINT32_MAX)
                out->dropped_nonfinite++;
            out->degraded = (uint8_t)(out->degraded |
                                      PERCEPTION_DEGRADED_PARTIAL_DROP);
            continue;
        }

        int duplicate = 0;
        /* 去重扫描只读容量内槽位；added 追加后 count
         * 增长，扫描界随当前 count（封顶容量）。 */
        const uint32_t scan_count =
            out->count < RADAR_OBSTACLE_CAPACITY
                ? out->count : (uint32_t)RADAR_OBSTACLE_CAPACITY;
        for (uint32_t k = 0; k < scan_count; k++) {
            const Obstacle* have = &out->obstacles[k];
            const float dx = cand->x - have->x;
            const float dy = cand->y - have->y;
            if (dx * dx + dy * dy <= r2) { duplicate = 1; break; }
        }
        if (duplicate) continue;
        /* R13 截断显形：主帧已满且雷达目标非重复被丢弃
         * 时置 TRUNCATED 位（全重复不算截断，继续扫描
         * 判定不提前 break）。 */
        if (out->count >= RADAR_OBSTACLE_CAPACITY) {
            out->degraded = (uint8_t)(out->degraded |
                                      PERCEPTION_DEGRADED_TRUNCATED);
            continue;
        }
        out->obstacles[out->count++] = *cand;
        added++;
    }
    return added;
}

#ifdef __cplusplus
}
#endif

#endif /* RADAR_POST_H */