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
 *        （R8，见 §9）、TRUNCATED=本帧目标数超出口容量被
 *        截断（R13，峰值/聚类/雷达并入/bev_post 任一面，
 *        部分帧不得冒充完整场景；截断计数进 debug/WARN）。
 *        完好真实帧 degraded 必须为 0。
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
 *      两节点不许手抄复制），帧级标记单源
 *      perception_aux_mark_eval()（R9，节点只留落点/日志）：
 *      曾到达但陈旧而回退默认的帧必须置 AUX_STALE 位随帧
 *      下发（R8——只进 debug 计数时消费方按帧无从区分回退
 *      帧与完好帧）；sensor 位姿从未到达回退真值 ego 同样
 *      置位（真值参与的帧不得以完好真实帧下发），但不进
 *      aux_stale_count（该计数只数曾到达陈旧）。
 *      aux_stale_count 按**发布成功**的帧计数、一帧多路
 *      陈旧只计一次（R8 按帧去重，R9 计数时点移到发布
 *      成功后——序列化/发布失败不计数）。
 *      NEVER 语义靠期望声明不靠历史（R9）：road/geometry
 *      在仓内全部 pipeline 都有生产者，默认期望到达
 *      （expect_road_geometry=1），超启动宽限
 *      PERCEPTION_AUX_STATIC_EXPECT_GRACE_US 仍 NEVER 的
 *      帧置 AUX_STALE 位并计 aux_never_count——生产者在
 *      首帧前死亡与合法无此节点不再同形；合法缺席的编排
 *      须显式声明 expect_*=0 才不置位。bev sensor/camera
 *      同理：sensor 模式默认期望（expect_camera 可覆盖），
 *      非 sensor 不消费不期望。宽限内 NEVER 不置位（启动
 *      排序容忍），宽限锚 = 节点 init 时刻。
 *      aux 坏帧拒绝必须显形（R9）：超值域/部分帧/解析失败
 *      不刷新新鲜度的同时计 aux_reject_count + 节流 WARN
 *      点名 topic——否则生产者持续发坏帧与合法无编排在
 *      debug 面完全同形（has 永不置位、计数全零）。
 *      到达戳未来偏斜有帽（R9）：arrival 晚于 now 超
 *      PERCEPTION_AUX_FUTURE_SKEW_MAX_US 判 STALE——迭代
 *      内刚刷新只可能偏斜一个迭代量级，极大未来戳不得
 *      永久新鲜。超帽即毒化（R10）：只判当下 STALE 不够，
 *      时钟追上后旧值会复活成 FRESH（arrival 超前 100s 的
 *      静态几何 t+99s 起被当当前量测，两席探针实锤）；
 *      节点快照检出毒化须清 has（同代际才清，防清掉回调
 *      刚写入的新帧），此后按 NEVER/期望声明处置，直到
 *      下一帧真实到达。WARN 龄期报真实偏斜量，不报 0。
 *      期望声明参数严格解析（R10）：expect_* 在场只认
 *      bool 或整数 0/1（expect_camera 另认 -1=自动），
 *      字符串/0.5/-1（road）等形态 init 失败点名——声明
 *      合法缺席写错形态与没声明不得同形。判定单源
 *      perception_expect_parse()。键名拼错由 §11 已知键表
 *      在 params 入口拒绝（R11，R10 登记后续已收）。
 *  10. 模型契约（R10 第一刀，R11 补运行期三门）：带病模型
 *      不得上岗发 degraded=0 空帧。原生 CNN load 期验
 *      version/形状与 precfg 对账/层链/kernel/stride/
 *      activation/权重有限/尾随字节
 *      （bev_cnn_model_contract_ok），ONNX in/out desc 与
 *      precfg 对账（bev_onnx_bev_contract_ok，单入单出
 *      [1,C,H,W]->[1,1,H,W]，动态只许批维且只认 -1）；
 *      不合规 load 失败走既有 producer_fail/直通打标路径，
 *      OTA 热重载不合规保留旧模型。NaN 权重→热图 NaN→
 *      确证空帧的假清形态在 load 期封死，不靠 decode
 *      阈值兜底。运行期（R11）：
 *      - 输出有限性门：权重有限不等于输出有限（有限大
 *        权重×特征溢出 Inf、Inf-Inf=NaN，decode 阈值全假
 *        仍是确证空帧假清）。forward 出口全扫描输出
 *        （perception_floats_finite 单源），任一非有限整帧
 *        producer_fail 停发/直通打标，不发空帧；decode
 *        纵深同门且返回 -1 与确证空（0）可区分。
 *      - forward 缓冲容量：入/出缓冲元素数随调用传入并
 *        与模型形状对账（中间缓冲 buf_elems 同账），容量
 *        不足/入出别名在读缓冲前拒绝——形状对账只验模型
 *        与 precfg，验不了调用方实际分配。
 *      - decode 值域（R12）：有限不等于可信——选中峰的
 *        回归头速度 |vx|,|vy|≤80m/s、置信度毛值≤10、
 *        亚像素偏移≤2 格、宽/长毛值有界，超域整帧 -1
 *        停发，不钳成貌似合理的假目标（vx=1e30 钳 80
 *        与 Inf 置信度钳 1 同族）；域内小超界仍按旧
 *        口径钳制（dx/dy ±0.5、w/l、置信度 [0,1]）。
 *        bev_post 出口同门（perception_det_domain_ok
 *        单源）：直通/热图挂靠的 det 任一字段超域整帧
 *        拒绝，调用方 producer_fail，不发空帧假清。
 *        precfg range 量级 [0.5,1000]m（上界与
 *        BEV_PRE_MAX_RANGE_M 同级）：range=1e308 时
 *        decode 坐标 float 强转 Inf、range=1e-9 时全
 *        目标塌缩原点，均非确证场景，入口拒绝。
 *      - ONNX 输入有限性（R12）：forward 入口逐路扫
 *        输入有限（与原生 CNN 同口径，不靠模型传播
 *        NaN 语义兜底——sigmoid 饱和路径未必传播），
 *        输出拷贝前同扫；任一非有限整帧返回 0。
 *      - ONNX 批维：desc 动态批维只认 -1；forward 实际
 *        输出形状逐维与 desc 对账（静态维精确、动态维
 *        正值），元素数不得超调用方容量——同元素数异
 *        形状（[2,1,H,W/2] 冒充 [1,1,H,W]）不得按热图读。
 *  11. params JSON 入口（R11）：params_json 非空时必须是
 *      合法 JSON 对象（尾随垃圾/数组/标量拒绝）、键不得
 *      重复、键名必须在节点已知键表内（拼错/写错节点
 *      init 失败点名，不静默回默认——mode 写错回
 *      ground_truth、use_sensor_input 写错回直通都是
 *      假源洗白面）、已知键类型与量程严格（bool 键只认
 *      bool/0/1，数值键有限且在域、整数键须整数，字符串
 *      键枚举/长度/后缀严格）。仓内 pipeline 已传的键
 *      必须真接线（perception 的 frequency_hz/
 *      dbscan_min_pts/lm_max_age_us 曾被静默忽略），
 *      接不上的键不许进已知键表冒充支持。频率下界
 *      （R12，R14 铺满全部出口）：frequency_hz/
 *      lidar_rate_hz/publish_hz/fps/scan_hz ∈[1,200]Hz
 *      ——health 窗 1s，<1Hz 周期必超窗、节点在帧间
 *      恒判 -1，且 double 频率 1e-12 时 period 强转
 *      溢出/近乎永睡、int 频率 100000 时 period 塌缩
 *      忙等，init 失败点名不静默接受。perception/
 *      bev/lane/inference/traffic_light/traversability/
 *      stereo_camera/lidar_driver 八出口同口径，周期
 *      换算单源 perception_period_us/ms（域外纵深回
 *      默认，不产溢出/零周期）。
 *      量程类键同理有量级下界（lidar/radar max_range
 *      ≥1m、dbscan_eps≥0.01m、fov≥1°），极小正数
 *      把全部量测判量程外发确证空帧与写错同形。
 *
 * 本头只放纯函数/常量，节点与单测共用同一份实现。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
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
#define PERCEPTION_DEGRADED_TRUNCATED         0x20u /* 目标超容量截断，部分帧（R13） */
#define PERCEPTION_DEGRADED_KNOWN_MASK        0x3Fu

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
static inline uint32_t perception_degraded_bits_ex(
        uint32_t dropped_nonfinite, int fake_source,
        int degraded_modality, int ts_kind, int aux_stale,
        int truncated) {
    uint32_t bits = 0;
    if (dropped_nonfinite > 0) bits |= PERCEPTION_DEGRADED_PARTIAL_DROP;
    if (fake_source)           bits |= PERCEPTION_DEGRADED_FAKE_SOURCE;
    if (degraded_modality)     bits |= PERCEPTION_DEGRADED_MODALITY;
    if (ts_kind != PERCEPTION_TS_OK)
        bits |= PERCEPTION_DEGRADED_TS_UNVERIFIED;
    if (aux_stale)             bits |= PERCEPTION_DEGRADED_AUX_STALE;
    if (truncated)             bits |= PERCEPTION_DEGRADED_TRUNCATED;
    return bits;
}
static inline uint32_t perception_degraded_bits(uint32_t dropped_nonfinite,
                                                int fake_source,
                                                int degraded_modality,
                                                int ts_kind,
                                                int aux_stale) {
    return perception_degraded_bits_ex(dropped_nonfinite, fake_source,
                                       degraded_modality, ts_kind,
                                       aux_stale, 0);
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

/* R16 盖章位合并传播单源：源帧并入主帧（雷达冗余并入
 * perception 主帧为生产落点）时，源帧 degraded 全位
 * 无条件并入主帧——含未知位（未知语义证据不得在合并
 * 面被洗掉，消费侧 stamp_inconsistent 照常判降级）。
 * 只传播 TRUNCATED/PARTIAL 两位（R14/R15 口径）时，
 * FAKE/AUX/TS/MODALITY 源帧目标并入后整帧 degraded
 * 可为 0，假源/陈旧辅助/未验证采样时刻目标冒充完好
 * 真实帧。source 自带证据同账：假源 source 无 FAKE
 * 位是盖章不一致，合并时补位显形不洗白；source 超
 * 枚举域是未知来源，补 FAKE+MODALITY 按不可信降级
 * 模态处置。source=UNKNOWN(0) 未盖章帧整帧还在时
 * legacy 口径只显形不单独判降级（R7），但并入主帧
 * 后目标来源身份被主帧覆盖，未知来源与完好真实
 * 目标同形——合并面补 MODALITY 入账。MODALITY 例外
 * 只认盖章一致的雷达帧：source=RADAR 且带 MODALITY
 * 位时该位是源描述（雷达单独出帧的降级模态标记），
 * 正常并入主模态帧不构成主帧降级，不传播（否则
 * sensor 模式每帧恒降级）；source=RADAR 缺 MODALITY
 * 位是盖章不一致（stamp_inconsistent 同判），不一致
 * 证据不得与正常雷达帧同形洗白，补 MODALITY 传播；
 * 非 RADAR source 携带 MODALITY 位是未解释证据，
 * 照常传播。dropped>0 无 PARTIAL 位同补
 * （账与位一致性）。不以实际并入目标数为条件：源帧
 * 已截断/已降级即部分证据（R14 先例），全重复/
 * 全拒绝也不得冒充完整完好帧。 */
static inline uint32_t perception_merged_stamp_bits(
        uint32_t source, uint32_t degraded,
        uint32_t dropped_nonfinite) {
    uint32_t bits = degraded;
    if (source == PERCEPTION_SOURCE_RADAR) {
        if (bits & PERCEPTION_DEGRADED_MODALITY)
            bits &= ~PERCEPTION_DEGRADED_MODALITY;
        else
            bits |= PERCEPTION_DEGRADED_MODALITY;
    }
    if (source == PERCEPTION_SOURCE_UNKNOWN)
        bits |= PERCEPTION_DEGRADED_MODALITY;
    if (dropped_nonfinite > 0)
        bits |= PERCEPTION_DEGRADED_PARTIAL_DROP;
    if (perception_source_is_fake(source))
        bits |= PERCEPTION_DEGRADED_FAKE_SOURCE;
    if (source > PERCEPTION_SOURCE_MAX)
        bits |= PERCEPTION_DEGRADED_FAKE_SOURCE |
                PERCEPTION_DEGRADED_MODALITY;
    return bits;
}

/* R8 辅助输入状态判定单源（契约 §9），R9 未来偏斜设帽，
 * R10 超帽毒化清除（防时钟追上后旧值复活）：
 * NEVER=从未到达（是否降级由期望声明决定，见
 * perception_aux_mark_eval）、FRESH=可用、STALE=曾到达但
 * 超龄或未来偏斜超帽（回退默认+置 AUX_STALE 位+按发布
 * 成功帧计数）。
 * arrival 略晚于 now 判新鲜：now 可能抓在迭代初、回调在
 * 推理期间刚刷新到达戳（R7 管线实测 arrival>now 致 age
 * 下溢误判陈旧）。但偏斜必须有帽（R9 两席探针：arrival=
 * now+1e12µs 仍判 FRESH，缓存被写成极大值即永久新鲜）：
 * 本周期内刚到达的偏斜以迭代时长为界，取
 * PERCEPTION_AUX_FUTURE_SKEW_MAX_US=1s（远超感知周期
 * 50-100ms 与正常推理时长，又远小于静态辅助窗）；超帽
 * 只可能是时钟域错误/缓存损坏，判 STALE fail-closed。
 * 与 perception_input_fresh 对未来戳一律判陈旧的口径
 * 分叉源于 now 抓取时点不同，不许互相套用。
 * has=1 但 arrival=0（回调先置 has 后写戳的竞态残留）
 * 判 STALE fail-closed。 */
#define PERCEPTION_AUX_NEVER 0
#define PERCEPTION_AUX_FRESH 1
#define PERCEPTION_AUX_STALE 2
#define PERCEPTION_AUX_FUTURE_SKEW_MAX_US 1000000ull
/* R9 期望声明启动宽限：动态辅助（camera）2s、静态辅助
 * （road/geometry，名义 2.5s 重发）5s；宽限内 NEVER 不
 * 置位，超宽限仍 NEVER 置 AUX_STALE + aux_never_count。 */
#define PERCEPTION_AUX_EXPECT_GRACE_US        2000000ull
#define PERCEPTION_AUX_STATIC_EXPECT_GRACE_US 5000000ull
static inline int perception_aux_state(int has, uint64_t arrival_wall_us,
                                       uint64_t now_wall_us,
                                       uint64_t max_age_us) {
    if (!has) return PERCEPTION_AUX_NEVER;
    if (arrival_wall_us == 0) return PERCEPTION_AUX_STALE;
    if (arrival_wall_us > now_wall_us)
        return (arrival_wall_us - now_wall_us <=
                PERCEPTION_AUX_FUTURE_SKEW_MAX_US)
                   ? PERCEPTION_AUX_FRESH : PERCEPTION_AUX_STALE;
    return perception_input_fresh(arrival_wall_us, now_wall_us, max_age_us)
               ? PERCEPTION_AUX_FRESH : PERCEPTION_AUX_STALE;
}

/* R10 未来戳毒化判定：arrival 超前 now 超帽。节点快照
 * 检出后须在 aux_mtx 内同代际清 has（wall 仍等于快照值
 * 才清，回调已写入新帧则不清），否则时钟追上后这份旧
 * 缓存会从 STALE 复活成 FRESH 被当当前量测消费（R9 只
 * 封永久新鲜、没封复活，两席探针实锤）。清后按 NEVER
 * 处置：期望声明超宽限照常置位计数，下一帧真实到达
 * 恢复。has=0/arrival=0/偏斜在帽内不毒化。 */
static inline int perception_aux_future_poisoned(
        int has, uint64_t arrival_wall_us, uint64_t now_wall_us) {
    return has && arrival_wall_us > now_wall_us &&
           arrival_wall_us - now_wall_us >
               PERCEPTION_AUX_FUTURE_SKEW_MAX_US;
}

/* R10 期望声明参数严格解析（契约 §9）：kind 由节点从
 * cJSON 映射（0=键缺席、1=bool、2=number、3=其它类型），
 * value=bool 时 0/1、number 时数值。缺席返回 1 且不写
 * *out（保留默认）；bool 写 0/1；number 只认整数 0/1，
 * allow_auto 时另认 -1（expect_camera 自动）；字符串
 * "0"、0.5、-1（road）、null/数组等返回 0，节点 init
 * 失败点名——声明写错与没声明不再同形（R9 静默回默认，
 * 合法缺席意图丢失、帧面永久盖 AUX 位无报错）。 */
#define PERCEPTION_EXPECT_ABSENT 0
#define PERCEPTION_EXPECT_BOOL   1
#define PERCEPTION_EXPECT_NUMBER 2
#define PERCEPTION_EXPECT_OTHER  3
static inline int perception_expect_parse(int kind, double value,
                                          int allow_auto, int* out) {
    if (!out) return 0;
    if (kind == PERCEPTION_EXPECT_ABSENT) return 1;
    if (kind == PERCEPTION_EXPECT_BOOL) {
        if (value != 0.0 && value != 1.0) return 0;
        *out = (int)value;
        return 1;
    }
    if (kind == PERCEPTION_EXPECT_NUMBER) {
        if (value == 0.0 || value == 1.0 ||
            (allow_auto && value == -1.0)) {
            *out = (int)value;
            return 1;
        }
        return 0;
    }
    return 0;
}

/* R11 模型输出有限性门（契约 §10）：整段输出全有限才算
 * 成功前向。空段/空指针不算有限（确证空场景是零目标，
 * 不是零元素输出）。原生 CNN forward、ONNX 热图消费、
 * decode 纵深共用单源，不许各出口手抄扫描分叉。 */
static inline int perception_floats_finite(const float* v, size_t n) {
    if (!v || n == 0) return 0;
    for (size_t i = 0; i < n; ++i)
        if (!isfinite(v[i])) return 0;
    return 1;
}

/* R12 频率/range 量级 + decode 值域（契约 §10/§11）。 */
#define PERCEPTION_FREQ_MIN_HZ        1.0
#define PERCEPTION_FREQ_MAX_HZ        200.0
#define PERCEPTION_BEV_RANGE_MIN_M    0.5
#define PERCEPTION_BEV_RANGE_MAX_M    1000.0
#define PERCEPTION_DECODE_VEL_MAX_MPS 80.0f
#define PERCEPTION_DET_XY_MAX_M       1000.0f
#define PERCEPTION_DET_WIDTH_MAX_M    10.0f
#define PERCEPTION_DET_LENGTH_MAX_M   25.0f
#define PERCEPTION_DET_HEIGHT_MAX_M   6.0f
static inline int perception_frequency_ok(double hz) {
    return isfinite(hz) && hz >= PERCEPTION_FREQ_MIN_HZ &&
           hz <= PERCEPTION_FREQ_MAX_HZ;
}
/* R14 int 频率面同口径：publish_hz/fps/scan_hz 等
 * int 键与 double frequency_hz 同域 [1,200]，上界
 * 防 period 塌缩忙等（100000Hz 时 period_us=10、
 * period_ms=0），下界防永睡。 */
static inline int perception_frequency_int_ok(int hz) {
    return perception_frequency_ok((double)hz);
}
/* R14 周期换算单源：域外频率纵深回默认（默认本身
 * 域外回 10Hz），不产溢出/零/负周期。各出口
 * set_params/execute 不许再手抄 1e6/hz 公式分叉。 */
static inline long perception_period_us(double hz,
                                        double fallback_hz) {
    double use = perception_frequency_ok(hz) ? hz
               : perception_frequency_ok(fallback_hz)
                     ? fallback_hz : 10.0;
    return (long)(1000000.0 / use);
}
static inline long perception_period_ms(int hz,
                                        int fallback_hz) {
    int use = perception_frequency_int_ok(hz) ? hz
            : perception_frequency_int_ok(fallback_hz)
                  ? fallback_hz : 10;
    return 1000L / (long)use;
}
/* R14 postprocess score 域：BoundingBox3D.score 是
 * 已归一置信度 [0,1]（非热图毛值），超域/非有限
 * 是模型损坏，整帧拒绝不直入 Obstacle.confidence
 * （score=1e30 钳/直发假目标与热图毛值同族）。 */
static inline int perception_score_ok(float score) {
    return isfinite(score) && score >= 0.0f && score <= 1.0f;
}
static inline int perception_bev_range_ok(double range_x,
                                          double range_y_half) {
    return isfinite(range_x) && isfinite(range_y_half) &&
           range_x >= PERCEPTION_BEV_RANGE_MIN_M &&
           range_x <= PERCEPTION_BEV_RANGE_MAX_M &&
           range_y_half >= PERCEPTION_BEV_RANGE_MIN_M &&
           range_y_half <= PERCEPTION_BEV_RANGE_MAX_M;
}
/* det 出口值域单源：bev_post 映射前整帧校验。height=0
 * 允许（bev_post 按类型补默认高），其余尺寸须正。
 * R15 ObstacleList 入口同源变体：雷达单帧给不出宽/长，
 * width=length=0 是契约内「未知」编码（radar_post 明说
 * 不伪造），故 obstacle 域允许双 0、但负值/超域仍
 * 拒绝。R17 未知编码只在双 0 时成立：单边 0
 * （width=0,length=25）是损坏编码，下游按尺寸算
 * TTC/走廊即垃圾几何，半未知拒绝不与双未知同形；
 * 其余字段与 det 域逐字同口径，不许两处手抄分叉
 * （核心判定只写一份，allow_unknown_size 分型）。 */
static inline int perception_det_domain_core(
        float x, float y, float vx, float vy, float width,
        float length, float confidence, float world_y,
        float z, float height, float heading,
        int allow_unknown_size) {
    const int size_known_ok =
        width > 0.0f && width <= PERCEPTION_DET_WIDTH_MAX_M &&
        length > 0.0f && length <= PERCEPTION_DET_LENGTH_MAX_M;
    const int size_ok = allow_unknown_size
        ? ((width == 0.0f && length == 0.0f) || size_known_ok)
        : size_known_ok;
    return isfinite(x) && isfinite(y) && isfinite(vx) &&
           isfinite(vy) && isfinite(width) && isfinite(length) &&
           isfinite(confidence) && isfinite(world_y) &&
           isfinite(z) && isfinite(height) && isfinite(heading) &&
           fabsf(x) <= PERCEPTION_DET_XY_MAX_M &&
           fabsf(y) <= PERCEPTION_DET_XY_MAX_M &&
           fabsf(vx) <= PERCEPTION_DECODE_VEL_MAX_MPS &&
           fabsf(vy) <= PERCEPTION_DECODE_VEL_MAX_MPS &&
           size_ok &&
           confidence >= 0.0f && confidence <= 1.0f &&
           fabsf(world_y) <= 1000000.0f /* aux 位姿量程帽同级 */ &&
           z >= PERCEPTION_Z_MIN_M && z <= PERCEPTION_Z_MAX_M &&
           height >= 0.0f && height <= PERCEPTION_DET_HEIGHT_MAX_M &&
           fabsf(heading) <= 3.14159265f;
}
static inline int perception_det_domain_ok(
        float x, float y, float vx, float vy, float width,
        float length, float confidence, float world_y,
        float z, float height, float heading) {
    return perception_det_domain_core(
        x, y, vx, vy, width, length, confidence, world_y,
        z, height, heading, 0);
}
static inline int perception_obstacle_domain_ok(
        float x, float y, float vx, float vy, float width,
        float length, float confidence, float world_y,
        float z, float height, float heading) {
    return perception_det_domain_core(
        x, y, vx, vy, width, length, confidence, world_y,
        z, height, heading, 1);
}
/* R16 Obstacle 枚举/lane 字段域单源：det/obstacle 值域
 * 此前只验浮点字段，type/lane_id/obs_lane_match_hint
 * 三个整型字段不在判定内——merge 候选 type=99（枚举
 * 外）、lane_id=127/-128、hint=127 可直入主帧，下游
 * 按枚举/lane 语义消费即垃圾归属。域与 msg 定义对齐：
 * ObstacleType 0..5（UNKNOWN..SIGN，msg/perception.msg），
 * lane_id=-1 未分配或 0..15（road_geometry lane_count
 * 上限 16，lane_idx_from_y 产出 [0,lane_count-1]），
 * obs_lane_match_hint 只认 0/1。 */
#define PERCEPTION_OBSTACLE_TYPE_MAX    5
#define PERCEPTION_OBSTACLE_LANE_ID_MAX 15
static inline int perception_obstacle_enum_lane_ok(
        int type, int lane_id, int obs_lane_match_hint) {
    return type >= 0 && type <= PERCEPTION_OBSTACLE_TYPE_MAX &&
           lane_id >= -1 &&
           lane_id <= PERCEPTION_OBSTACLE_LANE_ID_MAX &&
           (obs_lane_match_hint == 0 || obs_lane_match_hint == 1);
}
/* R16 BEV det 内部 type 域：BevPostDet.type 是内部
 * 编码 0..3（车/行人/自行车/施工，bev_pre BEV_OBJ_*），
 * 与 ObstacleType 枚举差一格不得混判。超域旧口径
 * bev_post default 映射 UNKNOWN 静默放行，模型/直通
 * 类别损坏与确证未知同形；整帧拒绝同 det 值域口径。 */
#define PERCEPTION_BEV_DET_TYPE_MAX 3
static inline int perception_bev_det_type_ok(int type) {
    return type >= 0 && type <= PERCEPTION_BEV_DET_TYPE_MAX;
}
/* R16 Obstacle 全字段域：浮点域（obstacle 变体，宽/长
 * 0=未知合法）+ 枚举/lane 域，ObstacleList 入口
 * （radar merge 候选/产出纵深）共用单源，不许只验
 * 浮点字段漏整型字段分叉。 */
static inline int perception_obstacle_fields_domain_ok(
        float x, float y, float vx, float vy, float width,
        float length, float confidence, float world_y,
        float z, float height, float heading,
        int type, int lane_id, int obs_lane_match_hint) {
    return perception_obstacle_domain_ok(
               x, y, vx, vy, width, length, confidence,
               world_y, z, height, heading) &&
           perception_obstacle_enum_lane_ok(
               type, lane_id, obs_lane_match_hint);
}
/* R18 clusters 出口值域单源：簇是 ObstacleList 的
 * 自家生产者，入口有限性门不等于值域门——
 * confidence=99、中心/尺寸/z 跨度 1e30、宽/长半未知
 * 旧口径整段直入完好帧（degraded=0），与 radar
 * 产出/bev_post 出口全字段域分叉。簇字段域与 det
 * 域同帽分型：中心 |cx|,|cy|<=det xy 帽、宽/长双 0
 * 未知或双正且在 det 尺寸帽内（半未知拒绝同 R17）、
 * confidence [0,1]、z 跨度 <=det height 帽、min_z
 * 须使产出 z=min_z+mount（mount 域 [0,10]，与
 * perception params lidar_height_m 同口径）可能落入
 * z 消费域。point_count 上限为本出口一帧点云容量
 * （簇只能来自一帧点云，超域值碎片并集求和可溢出）：
 * perception 云容量 2048 是默认口径，lidar_driver
 * 缓冲可到 20000、stereo 缓冲 4000，三出口帧容量
 * 不同，point_count 上限按出口帧容量参数化
 * （perception_cluster_domain_ok_ex），判定本体只
 * 写一份；上限本身须在 [3, DBSCAN 输入容量
 * 131072] 内，调用方传巨值不得把上限架空。
 * 产出 Obstacle 另过全字段域纵深（合并后复验）。
 * R19 三簇出口（perception/lidar_driver/stereo）
 * 共用 cluster_obstacle.h 同一转换过本判定。 */
#define PERCEPTION_LIDAR_MOUNT_MAX_M 10.0
#define PERCEPTION_CLUSTER_POINT_COUNT_MAX 2048
#define PERCEPTION_CLUSTER_POINT_COUNT_ABS_MAX 131072
static inline int perception_cluster_domain_ok_ex(
        float cx, float cy, float width, float length,
        float confidence, float min_z, float max_z,
        int point_count, int point_count_max) {
    const int size_ok =
        (width == 0.0f && length == 0.0f) ||
        (width > 0.0f && width <= PERCEPTION_DET_WIDTH_MAX_M &&
         length > 0.0f && length <= PERCEPTION_DET_LENGTH_MAX_M);
    return isfinite(cx) && isfinite(cy) &&
           isfinite(width) && isfinite(length) &&
           isfinite(confidence) &&
           isfinite(min_z) && isfinite(max_z) &&
           fabsf(cx) <= PERCEPTION_DET_XY_MAX_M &&
           fabsf(cy) <= PERCEPTION_DET_XY_MAX_M &&
           size_ok &&
           confidence >= 0.0f && confidence <= 1.0f &&
           min_z <= max_z &&
           (double)max_z - (double)min_z <=
               (double)PERCEPTION_DET_HEIGHT_MAX_M &&
           min_z >= PERCEPTION_Z_MIN_M -
                        (float)PERCEPTION_LIDAR_MOUNT_MAX_M &&
           min_z <= PERCEPTION_Z_MAX_M &&
           point_count >= 3 &&
           point_count_max >= 3 &&
           point_count_max <=
               PERCEPTION_CLUSTER_POINT_COUNT_ABS_MAX &&
           point_count <= point_count_max;
}
static inline int perception_cluster_domain_ok(
        float cx, float cy, float width, float length,
        float confidence, float min_z, float max_z,
        int point_count) {
    return perception_cluster_domain_ok_ex(
        cx, cy, width, length, confidence, min_z, max_z,
        point_count, PERCEPTION_CLUSTER_POINT_COUNT_MAX);
}
/* R15 雷达量测入口值域单源：bus 注入帧与 sensor_model
 * 生产帧同门。range 须在 [0.5, min(range_max, det xy 帽)]
 * ——下界与 lidar min_range 近场自反射口径同级
 * （perception sensor 点云 min_range=0.5m）：range
 * 极小正数（1e-30/0.001）旧口径产出 ego 原点处
 * 置信度约 1.0 的假目标，近场自反射/损坏量测与
 * 真实贴身目标同形，必须丢弃计数显形。
 * ——params 允许 range_max 到 2000m，但产出 x/y 超
 * det 域 1000m 即假目标，量程门以 det 域封顶；
 * azimuth 物理域 ±180°；range_rate 与 det 速度域同帽
 * 80m/s；rcs 有限且 |rcs|<=100dBsm（NaN 旧口径靠
 * 比较回退弱目标档静默放行）。range_max 本身非有限/
 * 非正时整帧量测全拒（调用方计数显形）。 */
#define PERCEPTION_RADAR_RANGE_MIN_M     0.5f
#define PERCEPTION_RADAR_AZIMUTH_MAX_DEG 180.0f
#define PERCEPTION_RADAR_RCS_MAX_DBSM    100.0f
static inline int perception_radar_target_ok(
        float range_m, float azimuth_deg, float range_rate_mps,
        float rcs_dbsm, double range_max_m) {
    if (!isfinite(range_max_m) || range_max_m <= 0.0) return 0;
    const double cap = range_max_m < (double)PERCEPTION_DET_XY_MAX_M
                           ? range_max_m
                           : (double)PERCEPTION_DET_XY_MAX_M;
    return isfinite(range_m) && isfinite(azimuth_deg) &&
           isfinite(range_rate_mps) && isfinite(rcs_dbsm) &&
           range_m >= PERCEPTION_RADAR_RANGE_MIN_M &&
           (double)range_m <= cap &&
           fabsf(azimuth_deg) <= PERCEPTION_RADAR_AZIMUTH_MAX_DEG &&
           fabsf(range_rate_mps) <= PERCEPTION_DECODE_VEL_MAX_MPS &&
           fabsf(rcs_dbsm) <= PERCEPTION_RADAR_RCS_MAX_DBSM;
}
/* R15 lane 张量系数域：多项式系数与 curve_offset 同级
 * |c|<=1e4。旧口径只验有限，1e30 系数整帧放行、
 * lane_width 推导靠 dist 域外不采纳侥幸无毒化。 */
#define PERCEPTION_LANE_COEFF_MAX 10000.0f
static inline int perception_lane_coeff_ok(float coeff) {
    return isfinite(coeff) &&
           fabsf(coeff) <= PERCEPTION_LANE_COEFF_MAX;
}
/* R13 热图置信度毛值域（契约 §10）：线性头小超 [0,1]
 * 钳制，毛值 |v|>10 是模型损坏——选中峰钳成置信度 1
 * 假目标、非峰极大值压制真峰发确证空帧、极负整图
 * 假清，三面同处置整帧拒绝。原生 4 类热图与 ONNX
 * 占据热图整段扫描共用单源，不许只查选中峰。 */
#define PERCEPTION_HEATMAP_RAW_MAX    10.0f
static inline int perception_heatmap_raw_ok(float v) {
    return isfinite(v) && fabsf(v) <= PERCEPTION_HEATMAP_RAW_MAX;
}
static inline int perception_heatmap_raw_scan(const float* v, size_t n) {
    if (!v || n == 0) return 0;
    for (size_t i = 0; i < n; ++i)
        if (!perception_heatmap_raw_ok(v[i])) return 0;
    return 1;
}
/* R13 heading 域 + 归一化有界（契约 §10）：输入 heading
 * 有限且 |h|<=1e6（与 R12 ego_heading 帽同级，超域按
 * 内容无效整帧不刷新）；差值归一化用 remainder O(1)，
 * 禁 while 逐圈减 2π——dh=1e30 时旧写法近乎死循环
 * 挂死发布线程。非有限差值返回 0 由调用方整帧拒绝，
 * 不产出 NaN heading。 */
#define PERCEPTION_HEADING_MAX_RAD    1000000.0
static inline int perception_heading_ok(double h) {
    return isfinite(h) && fabs(h) <= PERCEPTION_HEADING_MAX_RAD;
}
static inline int perception_heading_normalize(double dh, double* out) {
    if (!out || !isfinite(dh)) return 0;
    *out = remainder(dh, 6.28318530717958647692);
    return isfinite(*out) && fabs(*out) <= 3.14159265358979323846;
}

/* R11 params 入口判定（契约 §11）：已知键表成员判定。
 * 节点 init 遍历 params 对象逐键过此门，拼错/写错节点
 * 的键 init 失败点名，不再静默回默认。 */
static inline int perception_param_key_known(
        const char* key, const char* const* known, size_t n_known) {
    if (!key || !known) return 0;
    for (size_t i = 0; i < n_known; ++i)
        if (known[i] && strcmp(key, known[i]) == 0) return 1;
    return 0;
}

/* R11 params 数值键量程判定：有限且在 [lo,hi]（lo 开区间
 * 由调用方传 lo_exclusive），integer=1 时另须整数值。
 * cJSON 数值 1e999 解析为 Inf、0.5 写进整数键等形态
 * 在此拒绝，不靠各键手抄 isfinite/取整分叉。 */
static inline int perception_param_number_ok(double value,
                                             double lo, double hi,
                                             int lo_exclusive,
                                             int integer) {
    if (!isfinite(value)) return 0;
    if (lo_exclusive ? !(value > lo) : !(value >= lo)) return 0;
    if (!(value <= hi)) return 0;
    if (integer && (value > 9007199254740992.0 ||
                    value < -9007199254740992.0 ||
                    value != (double)(int64_t)value)) return 0;
    return 1;
}

/* R9 帧级 aux 标记单源（契约 §9）：判定+盖章+计数标记
 * 收进契约头，perception/bev 两节点只留落点与日志/计数
 * 自增（R8 标记层仍双份复制且已分叉，两席 G3）。
 * - STALE：stamp=1，countable=1（发布成功后计
 *   aux_stale_count，一帧多路只计一次，首个陈旧名/龄期
 *   供 WARN）；
 * - NEVER 且 stamp_when_never（sensor 位姿回退真值 ego）：
 *   stamp=1，不计数（真值参与显形与曾到达陈旧分账）；
 * - NEVER 且 expected 且超启动宽限（expected_since_us=
 *   节点 init 时刻）：stamp=1，never_countable=1（发布
 *   成功后计 aux_never_count）。锚为 0（调用方漏设）
 *   按超宽限处理 fail-closed（R10，原 0=未知不判是
 *   fail-open，新消费方漏设锚即静默回 NEVER 不可见）；
 * - NEVER 未期望/宽限内：不置位不计数（合法缺席须由
 *   expect_*=0 显式声明，默认期望见 §9）。
 * 返回 1=本路辅助可用（FRESH），0=回退默认。 */
typedef struct {
    int stamp;              /* 本帧 degraded 置 AUX_STALE */
    int countable;          /* 本帧有曾到达陈旧（发布成功计数） */
    int never_countable;    /* 本帧有期望但从未到达（同上） */
    int future_poisoned;    /* 首个陈旧是未来戳超帽毒化（R10） */
    const char* name;       /* 首个陈旧辅助名（WARN 用） */
    uint64_t age_ms;        /* 首个陈旧龄期；毒化时为未来偏斜量 */
    const char* never_name; /* 首个期望 NEVER 辅助名 */
    uint64_t never_age_ms;  /* 距 init 时长（WARN 用） */
} PerceptionAuxFrameMark;
static inline int perception_aux_mark_eval(
        PerceptionAuxFrameMark* mark, int has, uint64_t arrival_wall_us,
        uint64_t now_wall_us, uint64_t max_age_us, const char* name,
        int stamp_when_never, int expected, uint64_t expected_since_us,
        uint64_t expect_grace_us) {
    const int state = perception_aux_state(has, arrival_wall_us,
                                           now_wall_us, max_age_us);
    if (state == PERCEPTION_AUX_FRESH) return 1;
    if (!mark) return 0;
    if (state == PERCEPTION_AUX_STALE) {
        mark->stamp = 1;
        if (!mark->countable) {
            mark->countable = 1;
            mark->name = name;
            /* R10：毒化报真实偏斜量（原 age_ms=0 与真实
             * 偏斜不符、日志误导排障）。 */
            mark->future_poisoned = perception_aux_future_poisoned(
                has, arrival_wall_us, now_wall_us);
            mark->age_ms = mark->future_poisoned
                ? (arrival_wall_us - now_wall_us) / 1000ull
                : ((arrival_wall_us && now_wall_us > arrival_wall_us)
                       ? (now_wall_us - arrival_wall_us) / 1000ull
                       : 0);
        }
        return 0;
    }
    /* NEVER */
    if (stamp_when_never) mark->stamp = 1;
    /* R10 锚为 0 按超宽限 fail-closed（见上）；锚在未来
     * （时钟域错误）同样不给宽限。 */
    if (expected &&
        (expected_since_us == 0 || now_wall_us < expected_since_us ||
         now_wall_us - expected_since_us > expect_grace_us)) {
        mark->stamp = 1;
        if (!mark->never_countable) {
            mark->never_countable = 1;
            mark->never_name = name;
            mark->never_age_ms =
                (expected_since_us &&
                 now_wall_us > expected_since_us)
                    ? (now_wall_us - expected_since_us) / 1000ull
                    : 0;
        }
    }
    return 0;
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
static inline int perception_format_debug_json_ex(
        char* buf, size_t cap, const char* node, uint32_t frame_id,
        uint64_t timestamp_us, int publishing, int degraded_publishing,
        uint32_t dropped_nonfinite_total, uint32_t dropped_events,
        uint32_t ts_clamp_count, uint32_t ts_missing_count,
        uint32_t bad_frame_count, uint32_t stale_drop_count,
        uint32_t aux_stale_count, uint32_t aux_reject_count,
        uint32_t aux_never_count, uint32_t truncated_total,
        uint32_t truncated_events) {
    if (!buf || cap == 0 || !node) return -1;
    int n = snprintf(buf, cap,
        "{\"node\":\"%s\",\"frame_id\":%u,\"timestamp_us\":%llu,"
        "\"publishing\":%d,\"degraded_publishing\":%d,"
        "\"dropped_nonfinite_total\":%u,\"dropped_events\":%u,"
        "\"ts_clamp_count\":%u,\"ts_missing_count\":%u,"
        "\"bad_frame_count\":%u,\"stale_drop_count\":%u,"
        "\"aux_stale_count\":%u,\"aux_reject_count\":%u,"
        "\"aux_never_count\":%u,\"truncated_total\":%u,"
        "\"truncated_events\":%u}",
        node, frame_id, (unsigned long long)timestamp_us,
        publishing ? 1 : 0, degraded_publishing ? 1 : 0,
        dropped_nonfinite_total, dropped_events,
        ts_clamp_count, ts_missing_count, bad_frame_count,
        stale_drop_count, aux_stale_count, aux_reject_count,
        aux_never_count, truncated_total, truncated_events);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
static inline int perception_format_debug_json(
        char* buf, size_t cap, const char* node, uint32_t frame_id,
        uint64_t timestamp_us, int publishing, int degraded_publishing,
        uint32_t dropped_nonfinite_total, uint32_t dropped_events,
        uint32_t ts_clamp_count, uint32_t ts_missing_count,
        uint32_t bad_frame_count, uint32_t stale_drop_count,
        uint32_t aux_stale_count, uint32_t aux_reject_count,
        uint32_t aux_never_count) {
    return perception_format_debug_json_ex(
        buf, cap, node, frame_id, timestamp_us, publishing,
        degraded_publishing, dropped_nonfinite_total, dropped_events,
        ts_clamp_count, ts_missing_count, bad_frame_count,
        stale_drop_count, aux_stale_count, aux_reject_count,
        aux_never_count, 0, 0);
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
