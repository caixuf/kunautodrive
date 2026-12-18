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
 *   4. 假数据出口打标：dry_run / 真值直通 / ground_truth 的障碍物
 *      id 带命名空间高位（perception_id_is_tagged_fake() 识别），
 *      且整帧 ObstacleList.source/degraded 同步盖章（R6 §8，两面
 *      必须一致：source 为假源或 degraded 含 FAKE_SOURCE 时 id
 *      打标不得缺席，反之亦然）；生产者 health 在 dry_run / BEV
 *      直通时返回 -1（降级可见）。消费链现状（R6）：
 *      traversability 统计打标输入并输出 input_degraded/
 *      input_tagged_count/input_source/input_degraded_bits 且走廊
 *      不标 verified；behavior/waypoint 走廊消费与 ⑫ 融合识别
 *      仍未落地——打标 != 端到端隔离，合并本刀不宣称闭环。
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
 *      （dropped_nonfinite_total）并在整帧 degraded 位 +
 *      dropped_nonfinite 字段显形（R6 §8），不许与完好帧无声
 *      同形；阈值须靠该计数在真实数据上校准后再收紧。
 *      valid 口径（R4，R5 补 intensity，R6 补 z 域+单源）：有限
 *      **且在消费方实际量程内**（perception = 球面 [min,max] range；
 *      BEV = 光栅化网格矩形，见 bev_pre_sensor_cloud_stats；
 *      intensity 消费域 [0,1] 归一化、z 消费域
 *      [PERCEPTION_Z_MIN_M, PERCEPTION_Z_MAX_M]（传感器系，安装高
 *      1.8m 地面约 -1.8m，域界留坡度/俯仰与高架余量），仓内
 *      生产者均在此域，超域 = 量程/标度不匹配，按非有限同账
 *      dropped_nonfinite 丢弃计数，不得直入 BEV 特征面毒化模型
 *      输入；判定单源 perception_point_domain_ok()，stats /
 *      perception_points / 光栅化直调三处共用，不许手抄字面量
 *      分叉）。量程外有限点既不算 valid 也不算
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
 *      与 publishing/degraded_publishing 标志），**与成功发帧
 *      解耦**——坏帧/陈旧持续停发时计数恰恰最该可见，绑成功发布
 *      会冻结在旧值冒充新鲜零值；traversability 另进自身 JSON
 *      全集。publishing 语义（R6 收口）：主模态成功发帧仍在
 *      health 窗内（雷达单独出帧 / BEV 直通帧不算，另记
 *      degraded_publishing=降级帧仍在 health 窗内）——消费者以
 *      timestamp_us 判 debug 新鲜度、publishing=0 判主模态停发，
 *      degraded_publishing=1 只证明降级出口活着，不得当主模态
 *      健康证据，也不得把旧 debug 当活证据。
 *      WARN 按事件计数节流（首发必报，perception_warn_due），不得按
 *      frame_id 取模——偶发单帧丢失会无声。dropped 计数时点统一为
 *      「帧已过新鲜度/采样校验、确将发布」之后（R5），文案
 *      publishing degraded frame 与计数语义一致。整帧降级另由
 *      ObstacleList.degraded/dropped_nonfinite 随帧下发（R6 §8），
 *      debug 面是停发期累计账，两面互补不互替。
 *   8. ObstacleList 整帧来源/降级盖章（R6 第一刀，msg/perception.msg
 *      尾部追加 source/degraded/dropped_nonfinite，wire 布局与
 *      schema_hash 随之变化，旧 bag/旧二进制按 schema 门禁拒绝，
 *      合并须与 ④ 传输、⑧ 记录、⑫ 融合同批对账）：
 *      - source（uint8，PERCEPTION_SOURCE_*）：整帧主来源。
 *        UNKNOWN=0 是 legacy/未盖章生产者（fusion/tracker 等
 *        尚未接入），**不等于可信真实检测**，消费者不得把 0
 *        当完好帧背书；⑪ 出口（perception/bev/stereo/
 *        lidar_driver）必须盖章，雷达单独帧 source=RADAR、
 *        雷达并入主帧时 source 仍为主模态（雷达目标靠 id
 *        命名空间区分）。
 *      - degraded（uint8 位掩码，PERCEPTION_DEGRADED_*）：
 *        PARTIAL_DROP=本帧丢弃坏点（dropped_nonfinite>0 必置）、
 *        FAKE_SOURCE=dry_run/真值/直通、DEGRADED_MODALITY=
 *        主模态失效的降级模态帧（雷达单独出帧）、
 *        TS_UNVERIFIED=本帧采样时刻缺失/未来被钳（陈旧门
 *        部分失效）、AUX_STALE=本帧辅助输入曾到达但已陈旧
 *        （或 sensor 位姿从未到达）而回退默认/真值 ego
 *        （R8，见 §9）。完好真实帧 degraded 必须为 0。
 *        AUX_STALE 是 R8 新增位：R8 前的消费方按未知位判
 *        盖章不一致→降级，方向 fail-closed，不会把回退帧
 *        当完好帧。
 *      - dropped_nonfinite（uint32）：本帧丢弃的坏点数（非累计），
 *        与 debug 累计账对账。
 *      盖章走 perception_degraded_bits() 纯函数组装位掩码，
 *      不许各出口手写位运算分叉。消费第一刀：traversability
 *      读 source/degraded 进 input_degraded 与 JSON；⑫ 融合/
 *      跟踪按 source/degraded 降权或拒绝、fusion 出口再盖章，
 *      登记同批合并对账，未落地前不宣称端到端隔离。
 *      消费侧不得只信 degraded 位（R7）：source/dropped 与位
 *      不一致（假源 source 无 FAKE 位、dropped>0 无 PARTIAL 位、
 *      source 超枚举域、未知 degraded 位）本身就是降级证据，
 *      判定单源 perception_input_degraded()。FAKE 位是假源
 *      权威：BEV_MODEL 真值输入帧 / lidar_driver dry_run 的
 *      source 与真实帧同值，靠 FAKE 位区分，perception_
 *      source_is_fake() 只判 source 自带假源（GT/直通），
 *      判不了这两类，消费方不得只调它判假。
 *   9. 辅助输入新鲜度（R7，R8 收盖章/值域/计数口径）：主输入
 *      之外的缓存输入（sensor/lidar 位姿、sensor/camera
 *      能见度、road/geometry 车道参数）同样不得永不过期。
 *      动态辅助输入龄期上限 PERCEPTION_INPUT_MAX_AGE_US，
 *      静态辅助 road/geometry 上限
 *      PERCEPTION_AUX_STATIC_MAX_AGE_US（flowsim 按 sim
 *      cycle 重发，墙钟间隔可远超名义 2.5s，见常量注释；
 *      与 lane_detection 把 road/geometry 当**主输入**的
 *      PERCEPTION_STATIC_INPUT_MAX_AGE_US 是两个窗，R8
 *      拆分——R7 共用常量把主输入停发门静默放宽 5s→15s）。
 *      内容无效不刷新：关键字段非有限**或超值域**（位姿
 *      perception_aux_pose_ok、camera intensity
 *      perception_camera_intensity_ok、road/geometry
 *      perception_road_geometry_ok 且 oneway 缺失回默认 0
 *      不保留旧值、lane_count 须整数）均不置 has、不刷戳。
 *      判定单源 perception_aux_state()（NEVER/FRESH/STALE，
 *      两节点不许手抄复制）：曾到达但陈旧而回退默认的帧
 *      必须置 AUX_STALE 位随帧下发（R8——只进 debug 计数
 *      时消费方按帧无从区分回退帧与完好帧）；sensor 位姿
 *      从未到达回退真值 ego 同样置位（真值参与的帧不得
 *      以完好真实帧下发），但不进 aux_stale_count（该计数
 *      只数曾到达陈旧）。aux_stale_count 按**确将发布的
 *      帧**计数、一帧多路陈旧只计一次（R8，旧口径按评估
 *      次数计，停发周期也计数、跨节点不可比）。从未到达
 *      的标量/车道辅助回退默认是合法编排形态（无 camera
 *      节点等），不置位不计数。不拿旧辅助值冒充当前量测。
 *
 * 本头只放纯函数/常量，节点与单测共用同一份实现。
 */

#include <stdint.h>
#include <stdio.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 主输入最大龄期：与 ⑫ perception_fusion max_age=500ms 对齐。 */
#define PERCEPTION_INPUT_MAX_AGE_US        500000ull
/* 静态**主输入**（lane_detection 的 road/geometry）最大龄期：
 * flowsim 按 sim cycle 重发（150 cycle，名义 2.5s 墙钟），
 * 容忍 5s，超龄停发。R7 曾与辅助窗共用常量被放宽到 15s，
 * R8 拆分恢复 5s——主输入停发门与辅助回退窗不是一个语义。 */
#define PERCEPTION_STATIC_INPUT_MAX_AGE_US 5000000ull
/* 静态**辅助**输入（perception/bev 的 road/geometry 车道参数）
 * 最大龄期：sim 推进慢于墙钟时重发墙钟间隔随之拉长，辅助
 * 回退默认的代价远小于停发，故取 15s 留慢 sim 余量，发布方
 * 真死仍 15s 内以 AUX_STALE 位+计数显形。（R7 首版 5s 窗
 * 管线误触发陈旧，根因是回调在推理期间刷新到达戳、主循环
 * now 抓在推理前致 arrival>now，已在 aux 判定修；非重发
 * 间隔实测。） */
#define PERCEPTION_AUX_STATIC_MAX_AGE_US   15000000ull
/* health：最近成功发帧超过此龄期判 -1。 */
#define PERCEPTION_HEALTH_MAX_AGE_US       1000000ull
/* health 启动宽限：从未发帧时，启动后此窗口内不判 -1。 */
#define PERCEPTION_HEALTH_STARTUP_GRACE_US 2000000ull
/* R5 debug 周期独立发布间隔（主循环驱动，停发期照发）。 */
#define PERCEPTION_DEBUG_INTERVAL_US       1000000ull
/* intensity 消费域（归一化 [0,1]，仓内生产者同域；超域按坏点丢弃）。
 * R6 单源：bev_pre stats/光栅化、perception_points 一律引用本常量，
 * 不许再手抄 0.0f/1.0f 字面量（改域只改一处分叉是登记过的病）。 */
#define PERCEPTION_INTENSITY_MIN           0.0f
#define PERCEPTION_INTENSITY_MAX           1.0f
/* z 消费域（传感器系米，R6）：安装高 1.8m 地面约 -1.8m，下界 -10
 * 留坡度/俯仰/路肩余量；上界 60 与 BEV 网格 range_x 同量级
 * （高架/龙门架/建筑立面在域内），z=1e6/1e30 类毒值超域按坏点
 * 丢弃，不再靠光栅化钳制冒充 valid。 */
#define PERCEPTION_Z_MIN_M                 (-10.0f)
#define PERCEPTION_Z_MAX_M                 60.0f

/* 点级消费域判定单源（R6）：z/intensity 有限且在消费域内。
 * stats（bev_pre_sensor_cloud_stats）、perception_points、
 * 光栅化直调（bev_pre_rasterize_sensors）三处共用，valid 口径
 * 与实际消费口径同源。x/y 量程各出口不同（球面/网格），不在此判。 */
static inline int perception_point_domain_ok(float z, float intensity) {
    return isfinite(z) && isfinite(intensity) &&
           z >= PERCEPTION_Z_MIN_M && z <= PERCEPTION_Z_MAX_M &&
           intensity >= PERCEPTION_INTENSITY_MIN &&
           intensity <= PERCEPTION_INTENSITY_MAX;
}

/* ObstacleList.source 整帧主来源（R6 §8，msg 字段 uint8）。
 * UNKNOWN=0：legacy/未盖章，不等于可信真实检测。 */
#define PERCEPTION_SOURCE_UNKNOWN         0u
#define PERCEPTION_SOURCE_LIDAR_DBSCAN    1u  /* perception sensor 点云聚类 */
#define PERCEPTION_SOURCE_GROUND_TRUTH    2u  /* perception GT 直出（假） */
#define PERCEPTION_SOURCE_RADAR           3u  /* 雷达单独出帧（降级模态） */
#define PERCEPTION_SOURCE_BEV_MODEL       4u  /* BEV 模型检测 */
#define PERCEPTION_SOURCE_BEV_PASSTHROUGH 5u  /* BEV 真值直通（假） */
#define PERCEPTION_SOURCE_STEREO          6u  /* 双目深度聚类 */
#define PERCEPTION_SOURCE_LIDAR_DRIVER    7u  /* 真车 LiDAR 驱动聚类 */
#define PERCEPTION_SOURCE_MAX             PERCEPTION_SOURCE_LIDAR_DRIVER

/* ObstacleList.degraded 位掩码（R6 §8，msg 字段 uint8）。 */
#define PERCEPTION_DEGRADED_PARTIAL_DROP      0x01u /* 本帧丢坏点 */
#define PERCEPTION_DEGRADED_FAKE_SOURCE       0x02u /* dry_run/真值/直通 */
#define PERCEPTION_DEGRADED_MODALITY          0x04u /* 降级模态帧 */
#define PERCEPTION_DEGRADED_TS_UNVERIFIED     0x08u /* 采样时刻缺失/被钳 */
#define PERCEPTION_DEGRADED_AUX_STALE         0x10u /* 辅助输入陈旧回退默认/真值（R8） */
#define PERCEPTION_DEGRADED_KNOWN_MASK        0x1Fu

/** source 自身是否即假数据源（GT/直通，与 id 打标、FAKE 位
 *  必须一致）。注意覆盖不全（R7）：lidar_driver dry_run 与
 *  BEV_MODEL 真值输入帧的 source 与真实帧同值，假只在
 *  FAKE_SOURCE 位里，本函数判不了——判假以 degraded 位为
 *  权威，消费侧统一走 perception_input_degraded()。 */
static inline int perception_source_is_fake(uint32_t source) {
    return source == PERCEPTION_SOURCE_GROUND_TRUTH ||
           source == PERCEPTION_SOURCE_BEV_PASSTHROUGH;
}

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

/* R6 整帧 degraded 位组装单源（§8）：各出口只报事实（本帧丢点数/
 * 是否假源/是否降级模态/本帧 ts_kind/本帧辅助是否陈旧回退），
 * 位掩码在此组装，不许
 * 手写位运算分叉。ts_kind != PERCEPTION_TS_OK 即采样时刻未经
 * 校验（缺失回退到达/未来钳制），陈旧门部分失效必须显形。 */
static inline uint32_t perception_degraded_bits(uint32_t dropped_nonfinite,
                                                int fake_source,
                                                int degraded_modality,
                                                int ts_kind,
                                                int aux_stale) {
    uint32_t bits = 0;
    if (dropped_nonfinite > 0) bits |= PERCEPTION_DEGRADED_PARTIAL_DROP;
    if (fake_source)           bits |= PERCEPTION_DEGRADED_FAKE_SOURCE;
    if (degraded_modality)     bits |= PERCEPTION_DEGRADED_MODALITY;
    if (ts_kind != PERCEPTION_TS_OK)
        bits |= PERCEPTION_DEGRADED_TS_UNVERIFIED;
    if (aux_stale)             bits |= PERCEPTION_DEGRADED_AUX_STALE;
    return bits;
}

/* R7 盖章一致性（消费侧反查）：生产者 bug/伪造帧的盖章
 * 自相矛盾时，degraded 位本身不可信，不一致即降级证据。
 *  - source 超枚举域 / degraded 含未知位：未知语义不得当完好；
 *  - dropped>0 无 PARTIAL 位、或 PARTIAL 位在但 dropped=0：
 *    丢点账与位对不上（lidar_driver 点级未统计时 dropped=0
 *    且不置 PARTIAL，一致，不误伤）；
 *  - source 自带假源（GT/直通）无 FAKE 位；
 *  - source=RADAR 无 MODALITY 位（雷达单独帧必降级模态）。
 * 反向不查：FAKE 位在而 source 为真实值是合法形态
 * （BEV_MODEL 真值输入 / lidar dry_run，见 §8）。 */
static inline int perception_stamp_inconsistent(uint32_t source,
                                                uint32_t degraded,
                                                uint32_t dropped_nonfinite) {
    if (source > PERCEPTION_SOURCE_MAX) return 1;
    if (degraded & ~PERCEPTION_DEGRADED_KNOWN_MASK) return 1;
    if ((dropped_nonfinite > 0) !=
        ((degraded & PERCEPTION_DEGRADED_PARTIAL_DROP) != 0)) return 1;
    if (perception_source_is_fake(source) &&
        !(degraded & PERCEPTION_DEGRADED_FAKE_SOURCE)) return 1;
    if (source == PERCEPTION_SOURCE_RADAR &&
        !(degraded & PERCEPTION_DEGRADED_MODALITY)) return 1;
    return 0;
}

/* R7 消费侧整帧降级判定单源：degraded 位、dropped 账、
 * source 自带假源/雷达、盖章不一致、id 打标计数任一成立
 * 即降级。source=UNKNOWN(0) legacy 未盖章且其余皆净时不
 * 单独判降级（不误伤未接入生产者，但不等于可信，§8）。 */
static inline int perception_input_degraded(uint32_t source,
                                            uint32_t degraded,
                                            uint32_t dropped_nonfinite,
                                            uint32_t tagged_count) {
    if (tagged_count > 0) return 1;
    if (degraded != 0) return 1;
    if (dropped_nonfinite > 0) return 1;
    if (perception_source_is_fake(source)) return 1;
    if (source == PERCEPTION_SOURCE_RADAR) return 1;
    if (perception_stamp_inconsistent(source, degraded,
                                      dropped_nonfinite)) return 1;
    return 0;
}

/* R8 辅助输入状态判定单源（契约 §9）：NEVER=从未到达（标量/
 * 车道辅助回退默认是合法编排形态；sensor 位姿回退真值 ego
 * 则必须置 AUX_STALE 位，见 §9）、FRESH=可用、STALE=曾到达
 * 但超龄（回退默认+置 AUX_STALE 位+按发布帧计数）。
 * arrival>=now 判新鲜：now 是主循环迭代初抓的，回调可能在
 * 推理期间刚刷新到达戳（R7 管线实测 arrival>now 致 age
 * 下溢误判陈旧）；与 perception_input_fresh 对未来戳判陈旧
 * 的口径分叉源于 now 抓取时点不同——主输入门每周期现抓
 * now，未来戳只可能是时钟域错误；aux 判定用迭代初的 now，
 * 到达戳晚于它只可能是本周期内刚到达。两口径适用面不同，
 * 不许互相套用。has=1 但 arrival=0（回调先置 has 后写戳的
 * 竞态残留）判 STALE fail-closed，age 按 now 计。 */
#define PERCEPTION_AUX_NEVER 0
#define PERCEPTION_AUX_FRESH 1
#define PERCEPTION_AUX_STALE 2
static inline int perception_aux_state(int has, uint64_t arrival_wall_us,
                                       uint64_t now_wall_us,
                                       uint64_t max_age_us) {
    if (!has) return PERCEPTION_AUX_NEVER;
    if (arrival_wall_us >= now_wall_us && arrival_wall_us != 0)
        return PERCEPTION_AUX_FRESH;
    if (perception_input_fresh(arrival_wall_us, now_wall_us, max_age_us))
        return PERCEPTION_AUX_FRESH;
    return PERCEPTION_AUX_STALE;
}

/* R8 辅助输入值域（契约 §9）：内容无效不刷新新鲜度——有限
 * 不等于可信，camera_visibility=1e30 类有限大值曾直入 BEV
 * 特征面毒化模型输入（两席探针实锤）。
 * - 位姿（sensor/lidar LidarFrame x/y/z，世界系米）：|x|,|y|
 *   ≤1e6（与场景坐标量程帽同级）、|z|≤1e3；
 * - camera intensity（sensor/camera LidarFrame.intensity）：
 *   生产者口径 0.5*visibility_factor，域 [0,0.5]，消费侧
 *   camera_visibility=intensity/0.5 ∈[0,1]。超域不刷戳，
 *   光栅化直调另钳 [0,1] 纵深防御（bev_pre.c）；
 * - road/geometry：lane_count 须整数 1..16（2.9 静默截断
 *   2 与声明分叉）、lane_width 有限 [0.5,10]。oneway 由
 *   节点解析：缺失回默认 0（不保留旧值被新帧续命），在场
 *   须 bool 或数值 0/1，否则整帧无效不刷新。 */
#define PERCEPTION_AUX_POSE_MAX_ABS_XY_M 1000000.0
#define PERCEPTION_AUX_POSE_MAX_ABS_Z_M  1000.0
#define PERCEPTION_CAMERA_INTENSITY_MAX  0.5f
static inline int perception_aux_pose_ok(double x, double y, double z) {
    return isfinite(x) && isfinite(y) && isfinite(z) &&
           fabs(x) <= PERCEPTION_AUX_POSE_MAX_ABS_XY_M &&
           fabs(y) <= PERCEPTION_AUX_POSE_MAX_ABS_XY_M &&
           fabs(z) <= PERCEPTION_AUX_POSE_MAX_ABS_Z_M;
}
static inline int perception_camera_intensity_ok(float intensity) {
    return isfinite(intensity) && intensity >= 0.0f &&
           intensity <= PERCEPTION_CAMERA_INTENSITY_MAX;
}
static inline int perception_road_geometry_ok(double lane_count,
                                              double lane_width) {
    return isfinite(lane_count) && isfinite(lane_width) &&
           lane_count >= 1.0 && lane_count <= 16.0 &&
           lane_count == floor(lane_count) &&
           lane_width >= 0.5 && lane_width <= 10.0;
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
 * timestamp_us=monotonic 采样时刻；R6 publishing 语义收口=
 * 主模态成功发帧仍在 health 窗内，degraded_publishing=降级帧
 * （雷达单独/BEV 直通）仍在 health 窗内，两者分开，消费者据此
 * 区分主模态停发、降级出口活着与节点已死旧零值）。
 * 返回写入长度（不含 NUL），缓冲不足返回 -1 不截断发布。 */
static inline int perception_format_debug_json(
        char* buf, size_t cap, const char* node, uint32_t frame_id,
        uint64_t timestamp_us, int publishing, int degraded_publishing,
        uint32_t dropped_nonfinite_total, uint32_t dropped_events,
        uint32_t ts_clamp_count, uint32_t ts_missing_count,
        uint32_t bad_frame_count, uint32_t stale_drop_count,
        uint32_t aux_stale_count) {
    if (!buf || cap == 0 || !node) return -1;
    int n = snprintf(buf, cap,
        "{\"node\":\"%s\",\"frame_id\":%u,\"timestamp_us\":%llu,"
        "\"publishing\":%d,\"degraded_publishing\":%d,"
        "\"dropped_nonfinite_total\":%u,\"dropped_events\":%u,"
        "\"ts_clamp_count\":%u,\"ts_missing_count\":%u,"
        "\"bad_frame_count\":%u,\"stale_drop_count\":%u,"
        "\"aux_stale_count\":%u}",
        node, frame_id, (unsigned long long)timestamp_us,
        publishing ? 1 : 0, degraded_publishing ? 1 : 0,
        dropped_nonfinite_total, dropped_events,
        ts_clamp_count, ts_missing_count, bad_frame_count,
        stale_drop_count, aux_stale_count);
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
