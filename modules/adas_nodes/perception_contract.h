#ifndef PERCEPTION_CONTRACT_H
#define PERCEPTION_CONTRACT_H

/**
 * perception_contract.h — ⑪ 感知出口失败语义契约（2026-12-18 第一刀）
 *
 * 四个感知出口（perception / bev_detection / stereo_vision /
 * traversability，及真车侧 lidar_driver / stereo_camera / lane_detection）
 * 共用同一套约定，消费方（⑫ 融合/跟踪/规划）按此对账：
 *
 *   1. 空帧 = 本帧确证无障碍物（输入新鲜、处理成功、结果为空）。
 *      失败 / 坏帧 / 断流 / 模型缺失 = 不发帧 + 计数 + 节流 WARN。
 *      绝不把失败伪装成空帧（假清），也不拿旧帧配新时间戳复读（假持旧）。
 *   2. timestamp_us = 输入帧采样时刻（cloud/frame 自带时间戳优先，
 *      缺失才用到达时刻），时基统一 clock_now_us()（仿真/单调），
 *      禁止 clock_now_realtime_us() 墙钟混入。
 *   3. 输入新鲜度门：主输入到达龄期超过 PERCEPTION_INPUT_MAX_AGE_US
 *      即停发。health = 最近成功发帧距今，超
 *      PERCEPTION_HEALTH_MAX_AGE_US 返回 -1（启动宽限
 *      PERCEPTION_HEALTH_STARTUP_GRACE_US）；不再恒 0 / 「从未收帧」式假健康。
 *   4. 假数据出口打标（ObstacleList 无 source 字段前的过渡）：
 *      dry_run / 真值直通的障碍物 id 带命名空间高位，下游可识别；
 *      生产者 health 在 dry_run 时返回 -1（降级可见）。
 *      契约加 source/valid 字段与 ⑫ 对账单独立项，不在本刀。
 *
 * 本头只放纯函数/常量，节点与单测共用同一份实现。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 主输入最大龄期：与 ⑫ perception_fusion max_age=500ms 对齐。 */
#define PERCEPTION_INPUT_MAX_AGE_US        500000ull
/* 静态输入（road/geometry，flowsim 2.5s 重发）最大龄期。 */
#define PERCEPTION_STATIC_INPUT_MAX_AGE_US 5000000ull
/* health：最近成功发帧超过此龄期判 -1。 */
#define PERCEPTION_HEALTH_MAX_AGE_US       1000000ull
/* health 启动宽限：从未发帧时，启动后此窗口内不判 -1。 */
#define PERCEPTION_HEALTH_STARTUP_GRACE_US 2000000ull

/* 假数据 id 命名空间（高位；radar 冗余已占 0x80000000）。 */
#define PERCEPTION_ID_NS_LIDAR_DRY_RUN     0xD1000000u
#define PERCEPTION_ID_NS_BEV_PASSTHROUGH   0xB1000000u
#define PERCEPTION_ID_NS_STEREO_DRY_RUN    0xD2000000u

/** 输入是否新鲜：从未到达（0）或时钟倒退（sim 重置）一律判陈旧，fail-closed。 */
static inline int perception_input_fresh(uint64_t last_arrival_us,
                                         uint64_t now_us,
                                         uint64_t max_age_us) {
    if (last_arrival_us == 0 || now_us < last_arrival_us) return 0;
    return (now_us - last_arrival_us) <= max_age_us;
}

/**
 * health 判定：0 健康 / -1 异常。
 * last_publish_us 为最近成功发帧时刻（0=从未发）；started_us 为 init 时刻。
 */
static inline int perception_health_from_last_publish(uint64_t last_publish_us,
                                                      uint64_t started_us,
                                                      uint64_t now_us) {
    if (last_publish_us != 0) {
        return perception_input_fresh(last_publish_us, now_us,
                                      PERCEPTION_HEALTH_MAX_AGE_US) ? 0 : -1;
    }
    if (started_us == 0 || now_us < started_us) return -1;
    return (now_us - started_us) <= PERCEPTION_HEALTH_STARTUP_GRACE_US ? 0 : -1;
}

/** 出口时间戳：输入采样时刻优先，缺失（0）才用到达时刻。 */
static inline uint64_t perception_timestamp_or_arrival(uint64_t input_ts_us,
                                                       uint64_t arrival_us) {
    return input_ts_us != 0 ? input_ts_us : arrival_us;
}

/** 出口决策：发帧还是丢弃（及丢弃原因，节点据此计数/WARN）。 */
typedef enum {
    PERCEPTION_PUBLISH = 0,          /* 输入新鲜、帧合法、生产成功（含确证空帧） */
    PERCEPTION_DROP_STALE_INPUT,     /* 输入断流/陈旧：停发，不复读旧帧 */
    PERCEPTION_DROP_BAD_FRAME,       /* 坏帧/契约违反：停发，不发空帧假清 */
    PERCEPTION_DROP_PRODUCER_FAIL    /* 模型缺失/前向失败等：停发，不直通/不空帧 */
} PerceptionExitDecision;

static inline PerceptionExitDecision perception_decide_exit(int input_fresh,
                                                            int frame_valid,
                                                            int producer_ok) {
    if (!input_fresh)  return PERCEPTION_DROP_STALE_INPUT;
    if (!frame_valid)  return PERCEPTION_DROP_BAD_FRAME;
    if (!producer_ok)  return PERCEPTION_DROP_PRODUCER_FAIL;
    return PERCEPTION_PUBLISH;
}

#ifdef __cplusplus
}
#endif

#endif /* PERCEPTION_CONTRACT_H */
