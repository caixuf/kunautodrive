#ifndef IPC_CHANNEL_H
#define IPC_CHANNEL_H

/**
 * @file ipc_channel.h
 * @brief 跨进程共享内存通信通道
 *
 * 基于 POSIX shm_open + mmap + 命名信号量实现，
 * 复用现有 Message 结构，接口对齐 message_bus。
 *
 * 典型用法（发布进程）：
 *   IpcChannel* ch = ipc_channel_open("adas_lidar", IPC_ROLE_PUBLISHER, 32);
 *   ipc_channel_publish(ch, "sensor/lidar", "lidar_drv", &frame, sizeof(frame));
 *
 * 典型用法（订阅进程）：
 *   IpcChannel* ch = ipc_channel_open("adas_lidar", IPC_ROLE_SUBSCRIBER, 32);
 *   ipc_channel_subscribe(ch, on_lidar, NULL);
 *   ipc_channel_spin(ch);   // 阻塞循环，收到消息后调用回调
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
 * @param queue_depth   发布者的环形缓冲区容量（建议 8~64）。订阅者会映射
 *                      发布者已创建的实际容量，避免两端本地 QoS 配置不一致时
 *                      缓冲区越界。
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

/**
 * 发布消息（仅 Publisher 调用）
 * @return 0 成功，-1 失败（队列满或角色错误）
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

/* ── 通道健康 / 降级可见性 ────────────────────────────── */

/**
 * 订阅端健康快照。degraded=true 表示发布者已死/已关闭/心跳
 * 超时、订阅端正在按名重连新代际段——此时无新数据投递，
 * 调用方/监控面必须把降级显式展示，不得静默装活。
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
} IpcChannelHealth;

/**
 * 读取健康快照（ch 为 NULL 返回 -1）。线程安全：可与接收
 * 线程的代际重连（swap/unmap）并发调用，快照在本地互斥下
 * 一致读取，不会读到已解除映射的段。heartbeat 未来偏斜
 * >1s 与消息新鲜度门同口径判 stale（degraded）。 */
int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out);

/** 订阅端是否处于降级（发布者失效/重连中）。 */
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
