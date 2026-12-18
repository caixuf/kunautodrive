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
 *   2. 两个时间域，禁止混用（R2 两席 H3）：
 *      - 出口 timestamp_us = 输入帧采样时刻，属 clock_now_us() 域
 *        （SOFT_RT 时即单调墙钟，仿真模式为 sim_time）；自带时间戳
 *        须经 perception_resolve_input_timestamp() 校验（R3）：采样
 *        陈旧超 max_age = 旧帧重放/排队，整帧拒绝停发，禁止回退
 *        到达时刻把旧采样洗成新鲜帧；未来时间戳钳到到达时刻并
 *        计数（不透传，下游不算负龄期）；缺失（0）才回退到达。
 *      - 新鲜度门与 health 的「距今」一律锚 monotonic 墙钟
 *        clock_now_monotonic_wall_us()：sim 暂停/慢放时 age 照常增长，
 *        断流照常判陈旧、health 照常 -1，不被仿真时钟冻结续命。
 *      节点须为每个输入同时保存 sim 域到达时刻（出口打戳用）与
 *      monotonic 到达时刻（新鲜度用），两域数值不可互减。
 *      degrade 心跳（record_heartbeat）属 supervisor tick 域：③ 分支
 *      已把 tick 与 control/fusion/planning/behavior/tracker/
 *      sensor_model/safety 心跳切 monotonic，perception 心跳同切
 *      monotonic 与之对齐——**⑪ 与 ③ 必须同批合并**，任一单独合并
 *      都会让 perception 心跳与 tick 异域（age 钳 0 永不超时）。
 *      合并时 perception 循环心跳删除（只在成功发帧时打）与 ③ 对
 *      该行的时基修改冲突，保留删除。health 是节点本地判定，恒
 *      monotonic，不依赖 tick 域。
 *   3. 输入新鲜度门：主输入 monotonic 到达龄期超过
 *      PERCEPTION_INPUT_MAX_AGE_US 即停发。且新鲜度只认**内容有效**
 *      的帧：关键字段缺失/非有限的 JSON（如 {}）不刷新新鲜度、
 *      不置 has_*，按坏帧计数（R2 架构席 H1，传输新鲜 != 内容有效）。
 *      health = 最近成功发帧（monotonic）距今，超
 *      PERCEPTION_HEALTH_MAX_AGE_US 返回 -1（启动宽限
 *      PERCEPTION_HEALTH_STARTUP_GRACE_US，从 init 时刻起算，禁止在
 *      输入回调里重置）；不再恒 0 / 「从未收帧」式假健康。
 *   4. 假数据出口打标（ObstacleList 无 source 字段前的过渡）：
 *      dry_run / 真值直通 / ground_truth 的障碍物 id 带命名空间高位
 *      （perception_id_is_tagged_fake() 识别）；生产者 health 在
 *      dry_run / BEV 直通时返回 -1（降级可见）。消费链现状（R2）：
 *      traversability 统计打标输入并输出 input_degraded/
 *      input_tagged_count 且走廊不标 verified；behavior/waypoint
 *      走廊消费与 ⑫ 融合识别仍未落地——打标 != 端到端隔离，
 *      合并本刀不宣称闭环。契约加 source/valid 字段与 ⑫ 对账单独立项。
 *   5. 部分坏帧（R2 可靠性席 H1，R3 补 BEV 出口与丢失显形）：有效点
 *      为零但存在非有限输入（障碍点全 NaN、其余量程外）= 坏帧停发，
 *      禁止发确证空帧假清；非有限占比过半同判坏帧。判定走
 *      perception_cloud_frame_valid / perception_depth_frame_valid
 *      纯函数，perception/bev/stereo/traversability 四出口共用，
 *      不许某出口写死 frame_valid=1 绕过。
 *      阈值口径（策略，非传感器实测证据）：过半非有限 = 数据面整体
 *      不可信，剩余点不足以确证场景；少数非有限 = 孤立坏回波，
 *      有效点仍是场景证据，整帧停发反而把可用感知打成断流。但被
 *      丢的点可能正是障碍物点，阈值内发布必须计数+节流 WARN
 *      （dropped_nonfinite_total），不许与完好帧无声同形；
 *      ObstacleList 加 degraded 字段前，计数/WARN 是唯一显形面，
 *      阈值须靠该计数在真实数据上校准后再收紧。
 *      valid 口径（R4，R5 补 intensity）：有限 **且在消费方实际量程内**
 *      （perception = 球面 [min,max] range；BEV = 光栅化网格矩形，见
 *      bev_pre_sensor_cloud_stats；intensity 消费域 [0,1] 归一化，
 *      仓内生产者均在此域，超域 = 量程/标度不匹配，按非有限同账
 *      dropped_nonfinite 丢弃计数，不得直入 BEV 特征面毒化模型输入；
 *      光栅化另钳 [0,1] 作直调防御）。量程外有限点既不算 valid 也不算
 *      非有限——51 个量程外有限点 + 49 个 NaN 必须判坏帧，不得靠
 *      量程外点凑 valid 发空帧刷 health。
 *   6. 模态降级帧（雷达单独出帧）：id 带雷达命名空间、到达新鲜度门
 *      同主输入、计数+节流 WARN，且**不刷新 health/心跳**——主模态
 *      失效必须在 health 面可见，不许被降级帧掩盖（R2 两席共抓）。
 * 7. 降级计数导出（R4，R5 改周期独立发布）：dropped_nonfinite_total /
 *      dropped_events / ts_clamp_count / ts_missing_count（ts=0 缺失
 *      单独记账）/ bad_frame_count / stale_drop_count 必须机器可读：
 *      四出口主循环每 PERCEPTION_DEBUG_INTERVAL_US 独立发
 *      perception/debug JSON（node 字段区分，格式
 *      perception_format_debug_json 单源，带 monotonic timestamp_us
 *      与 publishing 标志），**与成功发帧解耦**——坏帧/陈旧持续停发
 *      时计数恰恰最该可见，绑成功发布会冻结在旧值冒充新鲜零值；
 *      traversability 另进自身 JSON 全集。消费者以 timestamp_us
 *      判 debug 新鲜度、publishing=0 判停发，不得把旧 debug 当活证据。
 *      WARN 按事件计数节流（首发必报，perception_warn_due），不得按
 *      frame_id 取模——偶发单帧丢失会无声。dropped 计数时点统一为
 *      「帧已过新鲜度/采样校验、确将发布」之后（R5），文案
 *      publishing degraded frame 与计数语义一致。ObstacleList
 *      degraded 字段落地前（⑫+msg 门禁协同），debug 面是下游区分
 *      阈值内降级帧与完好帧的唯一机器可读来源。
 *
 * 本头只放纯函数/常量，节点与单测共用同一份实现。
 */

#include <stdint.h>
#include <stdio.h>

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
/* R5 debug 周期独立发布间隔（主循环驱动，停发期照发）。 */
#define PERCEPTION_DEBUG_INTERVAL_US       1000000ull
/* intensity 消费域（归一化 [0,1]，仓内生产者同域；超域按坏点丢弃）。 */
#define PERCEPTION_INTENSITY_MIN           0.0f
#define PERCEPTION_INTENSITY_MAX           1.0f

/* 假数据 id 命名空间（高位字节；radar 冗余已占 0x80000000）。 */
#define PERCEPTION_ID_NS_MASK              0xFF000000u
#define PERCEPTION_ID_NS_LIDAR_DRY_RUN     0xD1000000u
#define PERCEPTION_ID_NS_BEV_PASSTHROUGH   0xB1000000u
#define PERCEPTION_ID_NS_STEREO_DRY_RUN    0xD2000000u
#define PERCEPTION_ID_NS_GROUND_TRUTH      0x60000000u
#define PERCEPTION_ID_NS_RADAR             0x80000000u

/** id 是否带假数据命名空间（dry_run/直通/真值）。雷达是真实模态
 *  降级，不算假数据，单独用 perception_id_is_radar() 识别。 */
static inline int perception_id_is_tagged_fake(uint32_t id) {
    uint32_t ns = id & PERCEPTION_ID_NS_MASK;
    return ns == PERCEPTION_ID_NS_LIDAR_DRY_RUN ||
           ns == PERCEPTION_ID_NS_BEV_PASSTHROUGH ||
           ns == PERCEPTION_ID_NS_STEREO_DRY_RUN ||
           ns == PERCEPTION_ID_NS_GROUND_TRUTH;
}

static inline int perception_id_is_radar(uint32_t id) {
    return (id & PERCEPTION_ID_NS_MASK) == PERCEPTION_ID_NS_RADAR;
}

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

/* R3 采样时刻校验：出口时间戳 = 输入采样时刻，但必须过校验——
 *   input_ts == 0（生产者不打戳）→ 回退到达时刻；
 *   input_ts > arrival（未来，时钟域不一致/伪造）→ 钳到到达；
 *   arrival - input_ts > max_age（陈旧采样，如旧帧重放）→ 返回 0，
 *     调用方整帧拒绝，不得回退到达时刻把旧数据洗成新鲜帧；
 *   界内 → 原样透传。
 * arrival_us == 0（到达时刻未知）→ 返回 0 fail-closed。
 * R4：修正原因分账——MISSING（ts=0，陈旧门整体失效、旧数据重放与
 * 新鲜采样不可区分）与 FUTURE（时钟域不一致）是两种病，混账事后
 * 不可见。调用方：ts_clamp_count 记总数，ts_missing_count 单记
 * MISSING，持续 ts=0 必须 WARN 出声（首发必报）+ debug 导出。
 * （无校验版 perception_timestamp_or_arrival 已删，R4：生产零调用
 * 的死函数留在契约头，下个节点误用即绕过陈旧门。） */
#define PERCEPTION_TS_OK      0
#define PERCEPTION_TS_MISSING 1
#define PERCEPTION_TS_FUTURE  2
static inline uint64_t perception_resolve_input_timestamp_ex(
        uint64_t input_ts_us, uint64_t arrival_us, uint64_t max_age_us,
        int* adjusted_kind) {
    if (adjusted_kind) *adjusted_kind = PERCEPTION_TS_OK;
    if (arrival_us == 0) return 0;
    if (input_ts_us == 0) {
        if (adjusted_kind) *adjusted_kind = PERCEPTION_TS_MISSING;
        return arrival_us;
    }
    if (input_ts_us > arrival_us) {
        if (adjusted_kind) *adjusted_kind = PERCEPTION_TS_FUTURE;
        return arrival_us;
    }
    if (arrival_us - input_ts_us > max_age_us) return 0;
    return input_ts_us;
}
static inline uint64_t perception_resolve_input_timestamp(
        uint64_t input_ts_us, uint64_t arrival_us, uint64_t max_age_us,
        int* adjusted) {
    int kind = PERCEPTION_TS_OK;
    uint64_t ts = perception_resolve_input_timestamp_ex(
        input_ts_us, arrival_us, max_age_us, &kind);
    if (adjusted) *adjusted = (kind != PERCEPTION_TS_OK);
    return ts;
}

/* R4 WARN 节流：按事件计数，首发必报、其后每 50 次事件报一次。
 * 旧写法 frame_id % 50 == 0 与丢失事件无关，偶发单帧丢失大概率
 * 无声、首次丢失不保证可见。event_count 为自增后的事件序号（≥1）。 */
static inline int perception_warn_due(uint32_t event_count) {
    return event_count == 1u || (event_count % 50u) == 0u;
}

/* R5 debug 周期判定：从未发（0）/时钟倒退/到间隔即发，fail-visible。
 * 主循环每周期调用，停发（continue）路径同样经过，不绑成功发帧。 */
static inline int perception_debug_due(uint64_t last_debug_wall_us,
                                       uint64_t now_wall_us) {
    if (last_debug_wall_us == 0 || now_wall_us < last_debug_wall_us)
        return 1;
    return (now_wall_us - last_debug_wall_us) >=
           PERCEPTION_DEBUG_INTERVAL_US;
}

/* R4 perception/debug 统一格式（单源，四出口共用；R5 加
 * timestamp_us=monotonic 采样时刻、publishing=最近成功发帧是否
 * 仍在 health 窗内，消费者据此区分新鲜零值与节点已死旧零值）。
 * 返回写入长度（不含 NUL），缓冲不足返回 -1 不截断发布。 */
static inline int perception_format_debug_json(
        char* buf, size_t cap, const char* node, uint32_t frame_id,
        uint64_t timestamp_us, int publishing,
        uint32_t dropped_nonfinite_total, uint32_t dropped_events,
        uint32_t ts_clamp_count, uint32_t ts_missing_count,
        uint32_t bad_frame_count, uint32_t stale_drop_count) {
    if (!buf || cap == 0 || !node) return -1;
    int n = snprintf(buf, cap,
        "{\"node\":\"%s\",\"frame_id\":%u,\"timestamp_us\":%llu,"
        "\"publishing\":%d,"
        "\"dropped_nonfinite_total\":%u,\"dropped_events\":%u,"
        "\"ts_clamp_count\":%u,\"ts_missing_count\":%u,"
        "\"bad_frame_count\":%u,\"stale_drop_count\":%u}",
        node, frame_id, (unsigned long long)timestamp_us,
        publishing ? 1 : 0,
        dropped_nonfinite_total, dropped_events,
        ts_clamp_count, ts_missing_count, bad_frame_count,
        stale_drop_count);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

/**
 * 点云帧有效性（R2 可靠性席 H1 部分坏帧；valid 口径 R4 见契约 §5：
 * 有限且消费量程内，量程外有限点不进 valid 也不进 nonfinite）：
 *  - 契约违反（count 超容量）= 坏帧；
 *  - count>0、有效点为零且存在非有限丢弃 = 坏帧（障碍点全 NaN、
 *    其余量程外时旧判定发确证空帧假清，现封死）；
 *  - 非有限占比过半 = 坏帧（数据面不可信）；
 *  - count=0 空云 / 全量程外（无非有限）= 确证空场景，有效。
 */
static inline int perception_cloud_frame_valid(uint32_t count,
                                               uint32_t valid_points,
                                               uint32_t dropped_nonfinite,
                                               int contract_violation) {
    if (contract_violation) return 0;
    if (count > 0 && valid_points == 0 && dropped_nonfinite > 0) return 0;
    if (count > 0 && dropped_nonfinite * 2u > count) return 0;
    return 1;
}

/**
 * 深度帧有效性（stereo 同族）：depth_count>0、有效点为零且存在
 * 非有限深度（全 NaN）= 坏帧；非有限占采样过半 = 坏帧；
 * 全零/量程外（无回波）= 确证空结果，有效。
 * sampled = 实际采样像素数（stride 后），非有限按采样计。
 */
static inline int perception_depth_frame_valid(uint32_t depth_count,
                                               uint32_t valid_points,
                                               uint32_t sampled,
                                               uint32_t dropped_nonfinite) {
    if (depth_count == 0) return 0;
    if (valid_points == 0 && dropped_nonfinite > 0) return 0;
    if (sampled > 0 && dropped_nonfinite * 2u > sampled) return 0;
    return 1;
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
