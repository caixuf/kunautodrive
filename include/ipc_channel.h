#ifndef IPC_CHANNEL_H
#define IPC_CHANNEL_H

/**
 * @file ipc_channel.h
 * @brief 跨进程共享内存通信通道
 *
 * POSIX: shm_open + mmap + 段内 process-shared mutex/cond；
 * Windows: 命名 file mapping + 命名 mutex/event。复用现有
 * Message 结构，接口对齐 message_bus。
 *
 * 典型用法（发布进程）：
 *   IpcChannel* ch = ipc_channel_open("adas_lidar", IPC_ROLE_PUBLISHER, 32);
 *   ipc_channel_publish(ch, "sensor/lidar", "lidar_drv", &frame, sizeof(frame));
 *
 * 典型用法（订阅进程）：
 *   IpcChannel* ch = ipc_channel_open("adas_lidar", IPC_ROLE_SUBSCRIBER, 32);
 *   ipc_channel_subscribe(ch, on_lidar, NULL);
 *   ipc_channel_start(ch);  // 后台接收线程回调投递
 *   ipc_channel_stop(ch);
 */

#include "message_bus.h"   /* 复用 Message, MessageCallback */
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 新鲜度契约 ───────────────────────────────────────── */
/**
 * 订阅端投递消息的最大年龄（秒，按 Message.timestamp_us 的
 * CLOCK_MONOTONIC 墙钟计）。超过这个年龄的消息视为陈旧残留：
 * 订阅端跳过并计入 drop_count，绝不作为「新数据」投递。
 * 一条比新鲜度上限还老的消息，不可能同时是 live 数据。
 * 判死/重连的单一权威是本通道层（owner 存活 + 下面的心跳
 * 阈值 + 代际重连）；flowmond 等调用方只消费
 * ipc_channel_get_health().degraded 展示降级，不再自创
 * 静默判死关通道重开（双判死会让低频 topic 周期 churn）。
 */
#define IPC_CHANNEL_MAX_MESSAGE_AGE_SEC 5

/**
 * 发布者心跳判死阈值（秒，monotonic 墙钟）。heartbeat_us 在每次
 * publish 时刷新；超过本阈值无 publish 判定发布者挂死/停发，
 * 订阅端进入 degraded 并尝试按名重连新代际段（不静默装活）。
 * 与 5s 消息新鲜度门的关系（判死口径单源，勿各处自创阈值）：
 * 新鲜度门管「单条消息能不能当 live 投递」，本阈值管「发布者
 * 还活不活」；取 3× 新鲜度门，容忍低频 topic 的正常间隔，
 * 又能在挂死后有界时间内检出。owner 进程死亡/显式关闭不等
 * 本阈值，订阅端立即检出并重连。
 */
#define IPC_CHANNEL_OWNER_HEARTBEAT_TIMEOUT_SEC 15

/** channel_name 最大长度（字节，不含 NUL）。超长、含 '/'、
 * '\\' 或控制字符的名字在 open 时明确拒绝（NULL/EINVAL），
 * 绝不静默截断——截断会让不同 channel 撞成同一段/锁/映射
 * 名。反斜杠是 Windows 命名对象命名空间分隔符：POSIX 接受
 * 而 Windows 静默打不开的名字双平台一律拒绝（R5）。 */
#define IPC_CHANNEL_MAX_NAME_LEN 96

/** queue_depth 上限。超限在 open 时明确拒绝，避免超大段
 * memset/mmap 把创建者与订阅者拖进 OOM；段总大小另有内部
 * 上限，订阅端采纳外来段时同样校验。存量深度均 <=64。 */
#define IPC_CHANNEL_MAX_QUEUE_DEPTH 1024

/** ipc_channel_get_health 等待本地状态锁的上限（毫秒）。
 * 健康面是报告故障的路，本身绝不能被故障劫持：段锁被挂死
 * 进程持有、接收线程在等待切片里时，health 等状态锁超过
 * 本界即返回 degraded 快照（原子计数 + degraded=true），不
 * 无限期阻塞。总延迟口径（R5 与机制对齐）：状态锁等待
 * <=100ms，其后段锁探针另有 <=20ms 上限，再加 owner 存活
 * 检查（节流后读 /proc），总延迟有界、约 <=120ms 量级，
 * 不是字面 100ms 封顶。段锁的获取在 publish/try_read/
 * wait/close 路径同样有界（内部 100ms），失败显式报错/标
 * degraded，不无界等待。 */
#define IPC_CHANNEL_HEALTH_MAX_WAIT_MS 100

/**
 * 混合版本部署契约：同机经 SHM 互通的进程必须同版本（段头布局/
 * version 随版本演进，旧格式段被 fail-closed 拒绝）。magic 只
 * 区分协议段与外来段，不是认证：同 uid 进程可伪造段头，
 * 不在威胁模型内（SHM 段权限 0600 是边界）。
 * 单发布者不变式：同一 channel_name 同时只允许一个活发布者；
 * 第二个发布者打开同名活段会被明确拒绝（返回 NULL），
 * 不静默 split-brain。发布者死亡/关闭后新发布者可接管建段，
 * 已打开的订阅者自动重连到新代际（见 ipc_channel_get_health）。
 */

/**
 * 句柄生命周期契约（状态机，R4）：
 *
 *   open ──► OPEN ──start──► RUNNING ──stop──► OPEN
 *              │                  │
 *              └──────close───────┴──► CLOSING ──► (引用归零后释放)
 *
 * - publish/subscribe/recv_once/health/start/stop 可多线程并发
 *   调用；与 close 并发时，已进入的操作要么完成要么显式失败
 *   （ERR_IO；health 返回 degraded 快照），不会 use-after-unmap
 *   或 use-after-free：close 先转 CLOSING、停接收线程、等在途
 *   操作排空，再解除映射。前提（R5 明说）：与 close 并发的
 *   调用方必须先 retain 持有引用；借用指针（未 retain）与
 *   close 并发不在保证内——close 释放 open 引用后句柄可能
 *   已被释放，借用方连查 closing 都可能触碰已释放内存。
 * - 引用计数：open 返回 1 个引用。需要跨线程长期持有句柄的
 *   调用方先 ipc_channel_retain()、用完 ipc_channel_release()；
 *   close 只释放 open 的那个引用并关闭通道，句柄内存等引用
 *   归零才释放，CLOSING 后所有操作显式失败/降级。retain 只能
 *   在已持有引用时调用。未 retain 时，close 返回后任何使用
 *   都是 use-after-free（与 free 后用指针同级，契约禁止）。
 * - close 恰好调用一次；CLOSING 期间的第二次 close 是 no-op
 *   （仍持有引用时）。回调内不得 close/stop 本通道（stop 要
 *   join 接收线程并等回调返回，自调用会自死锁，内部检测到
 *   后拒绝执行并打日志，句柄保持原状态）。检测认整条投递
 *   栈（R12）：回调嵌套 recv_once 别的通道、再在内层回调
 *   里 close/stop 外层通道同样被拒——外层投递就在本线程
 *   栈下层，排空等它等于等自己。
 * - close 排空在途操作、并发 stopper 等待、主 stopper join
 *   接收线程均无界（强拆即 use-after-unmap，不做超时强拆），
 *   但不静默：按 monotonic 墙钟每约 5s 打 WARN 点名 channel
 *   名（排空另带 in_flight 数），在途操作/回调挂死时可定位
 *   （R5/R6；非 glibc POSIX 无 timed join，该平台 join 阶段
 *   无周期 WARN，但 join 结果仍校验）。join 等待失败且线程
 *   状态未知时双平台同口径：打 WARN 并继续等待，绝不在未知
 *   线程上继续 close/unmap（R7 Windows / R8 POSIX；本实现
 *   从不 detach 接收线程，ESRCH/EINVAL 只剩已 join 一种
 *   解释时才放行，R9 收窄宣称）。转移表拒绝的 fail-safe
 *   重试走 5s WARN 节拍不刷屏；STOPPED 发布被拒且轴已不
 *   在 STOPPING 时点名放弃重试（重试永不可能成功，线程已
 *   join、close/unmap 仍安全），不永久挂死 stop（R9）；
 *   放弃后轴进终态 FAILED（R10）：后续 start 显式 ERR_IO、
 *   health 永久 degraded，绝不留「RUNNING 但无接收线程」
 *   的假运行；stop/close 对 FAILED 按已停处理。并发
 *   stopper 与 close 排空等待走状态 condvar 通知（100ms
 *   切片只复核 WARN 节拍），不再 1ms 轮询争状态锁（R10）。
 *   WARN 写 stderr，
 *   stderr 管道满时可反压等待线程（fail-safe 方向，已登记）。
 * - start 已在 RUNNING 时幂等返回 0；stop 正在进行时 start
 *   返回 ERR_IO（busy），调用方稍后重试，不静默双启接收线程。
 *   stop 等在途回调返回，回调挂死则 stop 挂死（回调契约）。
 * - 接收等待不持有本地状态锁（等待者引用 + 旧映射延迟
 *   解除，换代不关等待者脚下的映射），health 不被等待
 *   切片饿死；段锁被挂死进程持有时 health 走有界兜底。
 */

/* ── 角色 ─────────────────────────────────────────────── */
typedef enum {
    IPC_ROLE_PUBLISHER  = 0,   /**< 创建/写入共享内存 */
    IPC_ROLE_SUBSCRIBER = 1,   /**< 打开/读取共享内存 */
} IpcRole;

/* ── 不透明句柄 ───────────────────────────────────────── */
typedef struct IpcChannel IpcChannel;

/**
 * 打开（或创建）一个 IPC 通道
 * @param channel_name  通道名称（用作 shm 名称前缀，无需 '/' 前缀）
 * @param role          IPC_ROLE_PUBLISHER 或 IPC_ROLE_SUBSCRIBER
 * @param queue_depth   发布者的环形缓冲区容量（建议 8~64，上限
 *                      IPC_CHANNEL_MAX_QUEUE_DEPTH，超限拒绝）。订阅者会映射
 *                      发布者已创建的实际容量，避免两端本地 QoS 配置不一致时
 *                      缓冲区越界。
 * @param channel_name  长度 1..IPC_CHANNEL_MAX_NAME_LEN，不含 '/'、'\\'
 *                      与控制字符，违规拒绝（不截断）。
 * @return 通道指针，失败返回 NULL。订阅者打开时校验段头
 *         magic/version/epoch 与发布者存活：发布进程已退出/已关闭
 *         通道后残留的共享内存段会被拒绝（返回 NULL），残留消息
 *         不会被回放成新数据；调用方应重试等待新发布者建段。
 */
IpcChannel* ipc_channel_open(const char* channel_name, IpcRole role,
                              uint32_t queue_depth);

/**
 * 关闭通道并释放资源
 * Publisher 关闭时把段头标记为已关闭（owner 清零）后解除映射；
 * 段本身保留给仍映射的订阅者收尾，但新订阅者会被拒绝，
 * 不会把残留消息当 live 数据。下一任 Publisher 打开时重建段。
 */
void ipc_channel_close(IpcChannel* ch);

/** 增加句柄引用（见生命周期契约）。只能在已持有引用时调用；
 * 通道已 CLOSING 时返回 NULL。成功返回 ch 本身。 */
IpcChannel* ipc_channel_retain(IpcChannel* ch);

/** 释放一个 retain 的引用；归零且已 close 时释放句柄内存。
 * close 负责停线程/标记段关闭/解除映射，release 只管内存，
 * 不要用 release 代替 close。 */
void ipc_channel_release(IpcChannel* ch);

/**
 * 发布消息（仅 Publisher 调用）。段锁获取有界（100ms）：
 * 段锁被挂死进程持有时显式失败并计入 health 的
 * publish_failure_count、标 publisher degraded，下一次成功
 * 发布清除 degraded，不无限期阻塞发布线程。
 * @return 0 成功，-1 失败（角色错误/关闭中/段锁超时/段失效）
 */
int ipc_channel_publish(IpcChannel* ch, const char* topic, const char* sender,
                        const void* data, uint32_t size);

/**
 * 注册订阅回调（仅 Subscriber 调用，可注册多个）
 * @return 0 成功，-1 失败
 */
int ipc_channel_subscribe(IpcChannel* ch, MessageCallback callback, void* user_data);

/**
 * 启动后台接收线程（Subscriber 调用，非阻塞）
 * @return 0 成功，非0 失败
 */
int ipc_channel_start(IpcChannel* ch);

/**
 * 停止后台接收线程
 */
void ipc_channel_stop(IpcChannel* ch);

/**
 * 阻塞读取一条消息并投递给所有回调（Subscriber 调用）
 * 投递（含已读帧未进回调的 pending 投递）计入 in-flight：
 * 并发 close 会等投递完成再解除映射/返回，回调 user_data
 * 不会被 close 方提前释放（R11）；回调挂死会延迟 close，
 * drain WARN 会点名。回调内 close/stop 本通道被拒绝
 * （防自等待），回调内嵌套 recv_once 本通道允许。
 * @param timeout_ms  超时毫秒；0 = 永不超时
 * @return 0 收到消息，-1 超时或错误
 */
int ipc_channel_recv_once(IpcChannel* ch, uint32_t timeout_ms);

/* ── 丢包统计（仅对 Subscriber 端有意义） ─────────────── */

/**
 * 获取本订阅者累计因落后超过环形缓冲容量而被丢弃的消息数。
 * 广播环形缓冲采用 drop-oldest 策略：当订阅者读取速度落后于发布者
 * 超过 queue_depth 时，会跳到最新窗口，期间被覆盖的消息计入此计数器。
 * 该计数器是 per-IpcChannel（即 per-订阅者进程）的，与同项目进程内
 * message_bus 的 per-topic drop_count 语义对齐，便于 QoS/遥测上报。
 * @param ch  通道句柄
 * @return 累计丢包数（ch 为 NULL 时返回 0）
 */
uint64_t ipc_channel_get_drop_count(IpcChannel* ch);

/**
 * 当前绑定的段代际 epoch（0=未绑定/closing/ch 为 NULL）。
 * 订阅端在投递回调里调用，得到的是正在投递的这一帧所属
 * 代际：epoch 在读帧时于状态锁内盖章、投递期间经线程
 * 本地存储暴露（R10），不依赖投递串行假设——并发
 * recv_once/start 换代也不会把旧代帧标成新代。回调外
 * 调用返回当前绑定代际；close 开始后返回 0（与其它
 * getter 同口径，retained tombstone 不再报旧代际）。
 * 生命周期：调用方必须持有引用（retain）或保证句柄在
 * 调用期间存活；借用指针与 close 并发是 use-after-free，
 * 不在保证内（见生命周期契约）。分块重组等跨帧状态
 * 必须绑 epoch，发布者重启后旧代残块不得与新代同 seq
 * 块拼接（R9 dashboard_bridge）。与 health.epoch 同源。 */
uint64_t ipc_channel_get_epoch(IpcChannel* ch);

/* ── 通道健康 / 降级可见性 ────────────────────────────── */

/**
 * 通道健康快照。订阅端 degraded=true 表示发布者已死/已关闭/
 * 心跳超时、订阅端正在按名重连新代际段——此时无新数据投递；
 * 发布端 degraded=true 表示段已被换代/关闭标记、或最近一次
 * 发布因段锁超时/段失效失败（成功发布后清除）。调用方/监控
 * 面必须把降级显式展示，不得静默装活。
 */
typedef struct {
    bool     degraded;          /**< 发布者失效/重连中 */
    bool     draining;          /**< degraded 但仍在排空本代新鲜帧；
                                     排空不清除 degraded，排空完
                                     才重连新代际 */
    uint64_t drop_count;        /**< 累计丢弃（落后/陈旧/形状非法） */
    uint64_t reconnect_count;   /**< 成功重连到新代际段的次数 */
    uint64_t epoch;             /**< 当前绑定的段代际（0=未绑定） */
    int32_t  owner_pid;         /**< 当前段发布者 pid（0=无） */
    double   heartbeat_age_sec; /**< 距最近 publish 的秒数（无段=大值） */
    uint64_t publish_failure_count; /**< 发布端累计失败发布次数 */
} IpcChannelHealth;

/**
 * 读取健康快照（ch 为 NULL 返回 -1）。线程安全且有界：可与
 * 接收线程的代际重连（swap/unmap）、close 并发调用；等待
 * 本地状态锁超过 IPC_CHANNEL_HEALTH_MAX_WAIT_MS 即返回
 * degraded 快照（不读段）；总延迟 = 状态锁等待（<=100ms）
 * + 段锁探针（<=20ms）+ owner 存活检查，有界但非字面
 * 100ms 封顶（R5），健康面不被它要报告的挂死故障劫持。
 * draining 按当前游标与段 head 动态计算，
 * 不滞后一帧。heartbeat 未来偏斜 >1s 与消息新鲜度门同
 * 口径判 stale（degraded）。 */
int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out);

/** 通道是否处于降级（订阅端发布者失效/重连中，或发布端
 * 段失效/最近发布失败）。 */
bool ipc_channel_is_degraded(IpcChannel* ch);

/**
 * 消息新鲜度判定（投递门的同一口径，导出供调用方/测试复用，
 * 避免各处重写年龄算术）：timestamp_us 为 0、超未来偏斜
 * （>1s）或年龄超过 IPC_CHANNEL_MAX_MESSAGE_AGE_SEC 均不新鲜。
 * 时间戳为同机 monotonic 墙钟微秒。
 */
bool ipc_channel_message_is_fresh(uint64_t timestamp_us, uint64_t now_us);

/**
 * 发布者心跳判死判定（通道层单一权威口径，导出复用）：
 * heartbeat 为 0、未来偏斜 >1s（与消息新鲜度门同口径）或
 * 年龄超过 IPC_CHANNEL_OWNER_HEARTBEAT_TIMEOUT_SEC 均判 stale。
 */
bool ipc_channel_heartbeat_is_stale(uint64_t heartbeat_us, uint64_t now_us);

/**
 * 将丢包计数器清零。常用于统计窗口重置 / 分段上报场景。
 * @param ch  通道句柄
 */
void ipc_channel_reset_drop_count(IpcChannel* ch);

#ifdef __cplusplus
}
#endif

#endif /* IPC_CHANNEL_H */
