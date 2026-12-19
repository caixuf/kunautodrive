#ifndef MESSAGE_BUS_H
#define MESSAGE_BUS_H

/**
 * @file message_bus.h
 * @brief 轻量级进程内消息总线（通信总线第一轮）
 *
 * 支持两种通信模式：
 *  - Pub/Sub（发布/订阅）：异步、一对多、基于主题路由
 *  - Req/Reply（请求/回复）：同步、一对一、RPC风格
 *
 * 典型用法（发布）：
 *   MessageBus* bus = message_bus_create("adas");
 *   message_bus_subscribe(bus, "sensor/lidar", my_callback, ctx);
 *   message_bus_publish(bus, "sensor/lidar", "lidar_driver", &frame, sizeof(frame));
 *
 * 典型用法（请求）：
 *   Message reply;
 *   message_bus_request(bus, "service/path_planning", "ctrl",
 *                       &req, sizeof(req), &reply, 2000);
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "shm_arena.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 常量 ───────────────────────────────────────────────── */

#define MSG_BUS_MAX_TOPIC_LEN       64
#define MSG_BUS_MAX_SENDER_LEN      64
#define MSG_BUS_MAX_DATA_SIZE       65536
/* POSIX uses the ShmArena for payloads above 4 KB to keep Message small.
 * Win32 has no POSIX shm_arena implementation, so keep the legacy 64 KB
 * inline payload there. Without this, ipc_channel_publish()/message_bus_publish()
 * would either overflow Message.data[4 KB] or reject every large dashboard /
 * stereo / point-cloud payload on Windows. */
#if defined(_WIN32)
#define MSG_INLINE_MAX_SIZE         MSG_BUS_MAX_DATA_SIZE
#else
#define MSG_INLINE_MAX_SIZE         4096
#endif
#define MSG_ARENA_MAX_PAYLOAD_SIZE  (16u * 1024u * 1024u)
#define MSG_BUS_MAX_TOPICS          64
#define MSG_BUS_MAX_SUBSCRIBERS     256  /* 全总线扁平表；26 节点 pipeline 实测 >128，见 SUB_OVERFLOW */
#define MSG_BUS_QUEUE_SIZE          1024

/* ── 消息结构 ────────────────────────────────────────────── */

typedef enum {
    MSG_TYPE_PUBLISH = 0,   /**< 发布消息（异步） */
    MSG_TYPE_REQUEST,       /**< 请求消息（同步） */
    MSG_TYPE_REPLY          /**< 回复消息（内部使用） */
} MessageType;

typedef enum {
    MSG_PAYLOAD_INLINE  = 0, /**< 负载内联在 data[MSG_INLINE_MAX_SIZE] */
    MSG_PAYLOAD_SHM_REF = 1, /**< 大负载存储在 ShmArena，shm_ref 指向位置 */
    MSG_PAYLOAD_LOANED  = 2  /**< 异步借用外部 buffer */
} MsgPayloadKind;

typedef struct Message {
    char        topic[MSG_BUS_MAX_TOPIC_LEN];    /**< 主题 */
    char        sender[MSG_BUS_MAX_SENDER_LEN];  /**< 发送者名称 */
    uint32_t    msg_id;                           /**< 消息唯一ID */
    MessageType type;                             /**< 消息类型 */
    uint64_t    timestamp_us;                     /**< 发布时间戳（微秒，CLOCK_MONOTONIC 墙钟，不受仿真模式影响） */
    int32_t     topic_idx;                        /**< 进程内路由元数据：发布时定位到的 topic_entries 索引
                                                    *   （-1=未知/未登记）。仅分发线程内部使用，免去热路径
                                                    *   加锁扫描订阅/统计表。不参与序列化（payload 为 data[]）。*/
    uint32_t    data_size;                        /**< 有效数据字节数 */

    /* ── 类型安全序列化字段 (Phase 1) ─────────────────────── */
    uint32_t    type_id;          /**< FNV-1a hash 类型标识 (0=raw/unknown) */
    uint32_t    schema_hash;      /**< 字段级布局哈希（0 = 未提供/旧消费者），用于 type_id+version+hash 三判别 */
    uint8_t     schema_version;   /**< schema 版本号 (0=unknown, 1=initial) */
    uint8_t     endian_marker;    /**< 字节序标记: 0x12=LE, 0x21=BE, 0=unknown */
    uint8_t     payload_kind;     /**< MsgPayloadKind: 0=INLINE, 1=SHM_REF, 2=LOANED */
    uint8_t     _reserved[1];     /**< 对齐保留，便于后续扩展 */

    ShmPayloadRef shm_ref;                        /**< 大消息 SHM 描述符 (32B) */
    uint8_t     data[MSG_INLINE_MAX_SIZE];        /**< 小消息内联负载 (<= 4KB) */

    const uint8_t* _shm_ptr;                      /**< 进程内缓存的 SHM 映射指针 */

    /* 异步 loaned payload：非 NULL 时 payload 由外部 buffer 提供，data[] 未填充。
     * 订阅者必须通过 message_bus_message_data() 读取。仅总线内部管理生命周期。 */
    const uint8_t* _loaned_data;
    void (*_loaned_release)(void* data, void* user_data);
    void* _loaned_release_ctx;

    /* ── 内部使用：空闲 Message 池链指针 ─────────────────────
     * 仅当消息处于空闲池中时有意义；入队/分发/序列化期间不使用。 */
    struct Message* _pool_next;
} Message;

static inline const void* message_bus_message_data(const Message* msg) {
    if (!msg) return NULL;
    /* LOANED / SHM_REF payloads must never fall back to the 4 KB inline buffer:
     * data_size can be tens of KB, so a fallback makes every consumer read past
     * data[] into the rest of Message / adjacent stack memory. If the backing
     * pointer is unavailable (arena wrap, publisher restart, released loan),
     * report "no payload" so callers can drop the message instead of parsing
     * garbage. */
    if (msg->payload_kind == MSG_PAYLOAD_LOANED) return msg->_loaned_data;
    if (msg->payload_kind == MSG_PAYLOAD_SHM_REF) return msg->_shm_ptr;
    return msg->data;
}

/** Copy a Message for storage beyond the current callback.
 *
 * Inline payloads are copied into dst->data[]. Large LOANED / SHM_REF payloads
 * are not materialized (there is no owning buffer in Message): the payload
 * pointer is kept as a borrow, and the caller must consume it before the
 * producer/arena recycles the backing storage. If the backing pointer is
 * already gone, the copy is marked empty so consumers cannot read stale bytes.
 */
static inline void message_bus_copy_message(Message* dst, const Message* src) {
    if (!dst || !src) return;
    *dst = *src;
    const bool large = src->data_size > MSG_INLINE_MAX_SIZE;
    const bool has_payload = message_bus_message_data(src) != NULL;
    if (!has_payload) {
        dst->data_size = 0;
        dst->payload_kind = MSG_PAYLOAD_INLINE;
    } else if (src->payload_kind == MSG_PAYLOAD_INLINE ||
               src->data_size <= MSG_INLINE_MAX_SIZE) {
        memcpy(dst->data, message_bus_message_data(src), src->data_size);
        dst->payload_kind = MSG_PAYLOAD_INLINE;
        dst->_loaned_data = NULL;
    } else if (large && src->payload_kind == MSG_PAYLOAD_LOANED) {
        /* Borrow: the original release callback still owns the buffer. */
        dst->_loaned_data = src->_loaned_data;
    }
    dst->_loaned_release = NULL;
    dst->_loaned_release_ctx = NULL;
}

/* ── 回调类型 ────────────────────────────────────────────── */

/**
 * 订阅回调：收到匹配主题消息时调用
 */
typedef void (*MessageCallback)(const Message* msg, void* user_data);

/**
 * 服务处理函数（req/reply 服务端）
 * @param request  收到的请求消息
 * @param reply    需要填充的回复消息（topic/msg_id 已预填）
 * @param user_data 注册时传入的用户数据
 */
typedef void (*ServiceHandler)(const Message* request, Message* reply, void* user_data);

/* ── 总线句柄（不透明类型）────────────────────────────────── */

typedef struct MessageBus MessageBus;

/* ── 生命周期 ────────────────────────────────────────────── */

/**
 * 创建消息总线并启动后台分发线程
 * @param bus_name 总线名称（仅用于调试标识）
 * @return 总线指针，失败返回 NULL
 *
 * 故障注入（仅供测试，生产勿设）：环境变量
 * FLOW_MSG_BUS_CB_OOM_INJECT=<n> 在**每次 create 时重读**，语义是
 * per-bus——每个新建 bus 各自把前 n 次回调帧入栈模拟为 OOM 失败
 * （plain 回调跳过并记 dropped、zero_copy 不计通知数、service
 * handler 不执行且请求方得 ERR_INTERNAL），同进程多 bus 时总跳过
 * 数随 bus 数放大，不是进程级一次性计数。n 只接受纯十进制数字
 * 1..1000000（不认符号/空白/尾随字符，与仓内其它 env 严格口径
 * 一致）；未设或空串为关，非法值打 ERROR 并禁用注入，合法开启时
 * create 打 WARN 点名，不静默改变行为。
 */
MessageBus* message_bus_create(const char* bus_name);

/**
 * 停止总线并释放所有资源。
 *
 * 生命周期契约：destroy 开始后新 API 调用一律 ERR_BUSY（getter 返回
 * NULL/-1）；已在途的 API 调用排空后才释放内存，req/reply 等待者以
 * ERR_BUSY 唤醒。队列中未投递消息被丢弃（loaned release 照常调用）。
 * 在分发回调或零拷贝回调内调用 destroy 只能延期：标记停止后立即
 * 返回，调用方须在回调返回后再次 destroy 完成释放。重复/并发 destroy
 * 与 free 同口径，属调用方错误。destroy 后 bus 指针失效。
 *
 * 并发契约：同一 topic 的消息经多分发线程并发投递，不保证顺序，
 * 订阅回调必须线程安全。
 */
void message_bus_destroy(MessageBus* bus);

/* ── Pub/Sub ─────────────────────────────────────────────── */

/**
 * 发布消息到指定主题（非阻塞；QOS_BLOCK/RELIABLE 满仓时有界阻塞）
 * @param bus    总线
 * @param topic  主题名（如 "sensor/lidar"），长度须 < MSG_BUS_MAX_TOPIC_LEN，
 *               超长拒绝（绝不截断防碰撞误投）；"*" 不是可发布 topic
 * @param sender 发送者名称（可为 NULL，长度须 < MSG_BUS_MAX_SENDER_LEN）
 * @param data   数据指针（size>0 时不得为 NULL）
 * @param size   数据字节数（<= MSG_ARENA_MAX_PAYLOAD_SIZE；超过内联容量
 *               走 ShmArena，arena 不可用时 ERR_OVERFLOW）
 * @return 0 已入队；ERR_OVERFLOW 队列满、QoS 丢弃（DROP_LATEST/
 *         BLOCK 超时）或 topic 条目表满且无可回收条目——条目表
 *         上限 128 是**同时在册** topic 数：表满时回收最久未发布
 *         的空闲条目（无排队/分发中消息、非 set_topic_qos 显式
 *         配置）给新 topic，被回收 topic 的统计清零、QoS 回默认，
 *         此后 get_topic_stats 对其返回 ERR_NOT_FOUND；128 个条目
 *         全为显式 QoS 或全忙时新 topic 在 publish/publish_typed/
 *         publish_loaned/publish_zero_copy/loan_commit 五条路径
 *         一律 ERR_OVERFLOW 拒绝（loaned 不替 release、zero_copy
 *         不先投回调、loan_commit 退回可改投已有 topic），不再
 *         无 QoS/统计照常发布——丢弃如实报错，
 *         绝不冒充发布成功；
 *         ERR_INVALID_PARAM 参数非法；ERR_BUSY 总线正在销毁
 */
int message_bus_publish(MessageBus* bus, const char* topic, const char* sender,
                        const void* data, uint32_t size);

/**
 * 类型化发布：声明 type_name 后总线自动从 TypeRegistry 查 type_id + schema_hash + schema_version
 * 写入 Message 头。订阅端可据此做 type_id+schema_hash 双判（见 serializer_check_compat）。
 *
 * type_name 必须是已注册的 codegen 类型名（如 "ObstacleList"）；
 * 未注册名返回 ERR_NOT_FOUND，不静默退化为无类型发布。
 */
int message_bus_publish_typed(MessageBus* bus, const char* topic, const char* sender,
                            const char* type_name,
                            const void* data, uint32_t size);

/**
 * 异步借用发布。总线不复制 payload，分发完成后调用 release_fn。
 * 成功（0）返回后 payload 所有权转移给总线；失败（含 QoS 丢弃、
 * topic 条目表满 ERR_OVERFLOW）时总线不调用 release_fn，
 * 所有权仍归调用者负责释放。
 * 订阅回调须使用 message_bus_message_data()，不可直接假定 msg->data 有效。
 */
int message_bus_publish_loaned(MessageBus* bus, const char* topic,
                               const char* sender, void* data, uint32_t size,
                               void (*release_fn)(void*, void*),
                               void* release_user_data);

/** Return the bus's ShmArena (for >4KB zero-copy payloads). */
ShmArena* message_bus_arena(MessageBus* bus);

/** Loan a writable buffer from the bus's ShmArena (for >4KB zero-copy publish).
 * 发出的 ref 在 bus 内登记；待 commit 的 loan 上限 4096，满时
 * ERR_OVERFLOW。loan 必须有终态：commit 成功销账，或放弃时调
 * message_bus_loan_abort() 销账——只丢弃 ref 不销账会永久占用
 * 注册表槽位，累计 4096 次后 loan_begin 永久 ERR_OVERFLOW。 */
int message_bus_loan_begin(MessageBus* bus, uint32_t size,
                           ShmPayloadRef* out_ref, void** out_ptr);

/** Commit a buffer loaned via message_bus_loan_begin() onto the bus.
 * ptr 必须与 loan_begin 返回的指针一致（与 ref 解析地址核对），
 * ref 必须与 loan_begin 登记逐字段一致（size/seq_end 伪造放大、
 * 未登记、已消费的重复 commit 均 ERR_INVALID_PARAM 不投递）。
 * actual_size 不得超过 loan 实际分配大小。topic 条目表满时
 * ERR_OVERFLOW，loan 退回待 commit 可改投已有 topic 或 abort。 */
int message_bus_loan_commit(MessageBus* bus, const char* topic,
                            const char* sender, const char* type_name,
                            const ShmPayloadRef* ref, const void* ptr,
                            uint32_t actual_size);

/** 放弃一条未 commit 的 loan 并销账，槽位立即复用。
 * ref 须与 loan_begin 登记逐字段一致。commit 失败后决定不再重试、
 * 填充失败、故障注入丢弃等放弃路径都必须调本函数。
 * @return 0 已销账；ERR_NOT_FOUND 未登记/已销账；ERR_BUSY 该 loan
 *         正在 commit 中（等 commit 返回后再决定）或总线正在销毁
 *         （destroy 排空后槽位随 bus 一并释放）；ERR_INVALID_PARAM
 *         参数非法 */
int message_bus_loan_abort(MessageBus* bus, const ShmPayloadRef* ref);

/**
 * 订阅主题
 * @param topic    主题名；传 "*" 可订阅所有主题
 * @param callback 消息到达时的回调
 * @param user_data 透传给回调的用户指针
 * @return 0 成功，-1 失败
 */
int message_bus_subscribe(MessageBus* bus, const char* topic,
                          MessageCallback callback, void* user_data);

/**
 * 取消订阅。返回前等待在途回调全部完成，此后可安全释放 user_data。
 * 例外只覆盖本线程分发快照 pin 住的份（防自死锁）：自注销、或在同
 * 一分发的先行回调里反注册尚未轮到的订阅，均不等本线程的 pin——
 * 后者被分发循环在轮到前复查 active 跳过、永不调用；user_data 须
 * 活到当前回调返回。其它线程在途的回调照常等待，不因调用方身处
 * 回调栈而豁免。
 * @param callback 与订阅时相同的回调指针
 * @return 0 成功，ERR_NOT_FOUND 未找到
 */
int message_bus_unsubscribe(MessageBus* bus, const char* topic, MessageCallback callback);

/**
 * 取消订阅（同时匹配 callback 和 user_data）
 * 用于多个订阅者使用相同回调函数但不同 user_data 的场景。
 * @return 0 成功，-1 未找到
 */
int message_bus_unsubscribe_ex(MessageBus* bus, const char* topic,
                               MessageCallback callback, void* user_data);

/* ── Req/Reply ───────────────────────────────────────────── */

/**
 * 发起同步请求并等待回复
 * @param topic      服务主题（与 register_service 对应；与 publish
 *                   同口径过 remap 路由）
 * @param sender     调用方名称
 * @param data       请求数据
 * @param size       数据大小
 * @param reply      输出参数：接收回复消息
 * @param timeout_ms 超时毫秒（0 = 永不超时，但 destroy 会以 ERR_BUSY 唤醒）
 * @return 0 成功；ERR_NOT_FOUND 无服务注册（立即返回不等超时）；
 *         ERR_TIMEOUT 超时；ERR_BUSY 总线销毁中；ERR_OVERFLOW 槽位/队列满
 */
int message_bus_request(MessageBus* bus, const char* topic, const char* sender,
                        const void* data, uint32_t size,
                        Message* reply, uint32_t timeout_ms);

/**
 * 注册服务（req/reply 服务端）。handler 在锁外执行，可安全调用
 * register/unregister_service 与 publish；只能填 reply 的 payload，
 * data_size 超内联容量视为非法产出，请求方得 ERR_INTERNAL。
 * @return 0 成功，ERR_BUSY 主题已注册，ERR_INVALID_PARAM 参数非法
 */
int message_bus_register_service(MessageBus* bus, const char* topic,
                                  ServiceHandler handler, void* user_data);

/**
 * 注销服务。返回前等待在途 handler 完成（仅豁免本线程正在执行的
 * 该 handler 自注销），此后可安全释放 user_data。
 * @return 0 成功，ERR_NOT_FOUND 未找到
 */
int message_bus_unregister_service(MessageBus* bus, const char* topic);

/* ── 零拷贝（Zero-Copy）────────────────────────────────── */

/**
 * 零拷贝订阅回调：直接接收原始数据指针，无内存拷贝开销
 *
 * @param topic        消息主题
 * @param sender       发送者名称
 * @param msg_id       消息唯一 ID
 * @param timestamp_us 时间戳（微秒，CLOCK_MONOTONIC）
 * @param data         指向发布者原始数据的指针（仅在回调执行期间有效！不可异步保存）
 * @param data_size    数据字节数
 * @param user_data    注册时传入的用户指针
 *
 * @warning data 指针的生命周期仅限于本次回调调用，严禁在回调返回后继续访问！
 */
typedef void (*ZeroCopyCallback)(const char*  topic,
                                  const char*  sender,
                                  uint32_t     msg_id,
                                  uint64_t     timestamp_us,
                                  const void*  data,
                                  uint32_t     data_size,
                                  void*        user_data);

/**
 * 注册零拷贝订阅者
 *
 * 当发布方调用 message_bus_publish_zero_copy() 时，匹配的零拷贝订阅者会在
 * 发布者线程中被同步调用，原始数据指针直接传递，不发生任何内存拷贝。
 *
 * @param topic    主题名；传 "*" 可订阅所有主题
 * @param callback 零拷贝消息到达时的回调
 * @param user_data 透传给回调的用户指针
 * @return 0 成功，-1 失败
 */
int message_bus_subscribe_zero_copy(MessageBus*      bus,
                                     const char*      topic,
                                     ZeroCopyCallback callback,
                                     void*            user_data);

/**
 * 取消零拷贝订阅。返回前等待在途回调完成（仅豁免本线程正在执行
 * 的该回调自注销），此后可安全释放 user_data。
 * @return 0 成功，ERR_NOT_FOUND 未找到
 */
int message_bus_unsubscribe_zero_copy(MessageBus*      bus,
                                       const char*      topic,
                                       ZeroCopyCallback callback);

/**
 * 零拷贝发布（同步）
 *
 * 与 message_bus_publish() 的区别：
 *  - 零拷贝订阅者（通过 subscribe_zero_copy 注册）在调用者线程中被同步调用，
 *    data 指针直接传递，零内存拷贝，零队列延迟。
 *  - 普通 copy-based 订阅者仍然通过异步队列收到通知（需一次拷贝）。
 *
 * 适用场景：大块数据（点云、图像帧等）对延迟敏感的场景。
 *
 * @param data      指向待发布数据的指针（函数返回前始终有效）
 * @param data_size 数据字节数（<= MSG_ARENA_MAX_PAYLOAD_SIZE）
 * @return 成功通知的零拷贝订阅者数量；copy 路径入队失败/QoS 丢弃时
 *         返回负错误码（即使零拷贝订阅者已通知）；topic 条目表满
 *         时在通知零拷贝回调之前 ERR_OVERFLOW（不部分投递）；参数非法
 *         ERR_INVALID_PARAM。remap 对两条路径同口径生效。
 */
int message_bus_publish_zero_copy(MessageBus*  bus,
                                   const char*  topic,
                                   const char*  sender,
                                   const void*  data,
                                   uint32_t     data_size);

/* ── 统计 ────────────────────────────────────────────────── */

/**
 * 获取总线运行统计
 * @param published_count  已投入队列的消息总数（输出，可为 NULL）
 * @param delivered_count  已成功投递给订阅者的次数（输出，可为 NULL）
 * @param dropped_count    因队列满而丢弃的消息数（输出，可为 NULL）
 */
void message_bus_get_stats(MessageBus* bus,
                           uint64_t* published_count,
                           uint64_t* delivered_count,
                           uint64_t* dropped_count);

/**
 * 获取零拷贝专项统计
 * @param zc_published  零拷贝发布调用次数（输出，可为 NULL）
 * @param zc_delivered  零拷贝成功投递给订阅者的次数（输出，可为 NULL）
 */
void message_bus_get_zc_stats(MessageBus* bus,
                               uint64_t*   zc_published,
                               uint64_t*   zc_delivered);

/* ── QoS & Per-Topic Statistics ─────────────────────────── */

/** 可靠性 */
typedef enum {
    QOS_BEST_EFFORT = 0,  /**< 尽力传输（允许丢帧，遵循 QosPolicy） */
    QOS_RELIABLE    = 1,  /**< 可靠传输（保证送达，自动升级为 QOS_BLOCK，不丢帧） */
} QosReliability;

/** 队列溢出策略 */
typedef enum {
    QOS_DROP_OLDEST = 0,  /**< 丢弃最旧消息（默认） */
    QOS_DROP_LATEST = 1,  /**< 丢弃最新消息（保留旧数据） */
    QOS_BLOCK       = 2,  /**< 阻塞发布者直到队列有空间 */
} QosPolicy;

/** 传输类型 */
typedef enum {
    TRANSPORT_INTRA = 0,  /**< 进程内总线 (零拷贝) */
    TRANSPORT_SHM   = 1,  /**< 共享内存 IPC */
    TRANSPORT_TCP   = 2,  /**< TCP 网络 */
    TRANSPORT_DDS   = 3,  /**< DDS 协议 (预留) */
} TopicTransport;

/** Topic QoS 配置 (DDS 风格) */
typedef struct {
    QosReliability reliability;  /**< 可靠性: best_effort / reliable */
    uint32_t       depth;        /**< 在途硬帽：预留+排队+分发中，三策略同口径。
                                  *   DROP_OLDEST 满时驱逐最旧排队消息腾名额；
                                  *   若名额全在回调中无可驱逐，发布返回
                                  *   ERR_OVERFLOW（不超额入队）。0=默认容量。 */
    QosPolicy      policy;       /**< 溢出策略 */
    uint32_t       deadline_ms;  /**< 截止时间 (ms)，超时告警。0=不设置 */
    uint32_t       lifespan_ms;  /**< 消息生存期 (ms)，过期丢弃。0=永不过期 */
    TopicTransport transport;    /**< 传输方式 */
} TopicQos;

/** Per-topic 统计 */
typedef struct {
    char      topic[MSG_BUS_MAX_TOPIC_LEN];
    uint64_t  publish_count;    /**< 发布次数 */
    uint64_t  deliver_count;    /**< 投递次数 */
    uint64_t  drop_count;       /**< 丢弃次数 */
    uint64_t  deadline_violations; /**< deadline 超时违规次数（端到端分发延迟超过 deadline_ms）*/
    uint64_t  total_latency_us; /**< 累计延迟（用于计算平均值） */
    uint64_t  min_latency_us;   /**< 最小延迟 */
    uint64_t  max_latency_us;   /**< 最大延迟 */
    uint64_t  p50_latency_us;   /**< 中位数延迟（最近 128 次采样） */
    uint64_t  p99_latency_us;   /**< 99 分位延迟（最近 128 次采样） */
    uint64_t  last_publish_us;  /**< 最近发布时间 */
    uint32_t  subscriber_count; /**< 当前订阅者数 */
    double    frequency_hz;     /**< 估算发布频率 */
    TopicQos  qos;              /**< 当前 QoS 配置 */
} TopicStats;

/**
 * 为指定 topic 设置 QoS 策略（建议首次 publish 之前调用）。
 * 枚举值非法或 depth 超全部分片总容量返回 ERR_INVALID_PARAM，
 * 不静默降级为默认策略。
 * @return 0 成功，ERR_INVALID_PARAM 参数非法，ERR_OVERFLOW topic 表满
 *         且无可回收空闲条目（显式 QoS 条目本身不被回收）
 */
int message_bus_set_topic_qos(MessageBus* bus, const char* topic,
                              const TopicQos* qos);

/** 获取 topic 的 QoS 配置。返回内部指针：仅 bus 存活且无人并发
 *  set_topic_qos 时可读，调用方不得写入；不存在返回 NULL。非显式
 *  QoS 条目表满时可被回收复用，指针随即指向新 topic——长期持有
 *  前先 set_topic_qos 标记显式（显式条目不回收）。 */
const TopicQos* message_bus_get_topic_qos(MessageBus* bus, const char* topic);

/**
 * 获取 topic 的运行时统计。
 * @param stats 输出缓冲区
 * @return 0 成功, -1 topic 不存在
 */
int message_bus_get_topic_stats(MessageBus* bus, const char* topic,
                                TopicStats* stats);

/* ── Backpressure ────────────────────────────────────────── */

/**
 * 查询 topic 的队列 pending 消息数（用于发布端反压检测）。
 * @return pending 数量，-1 表示 topic 不存在
 */
int message_bus_topic_pending(MessageBus* bus, const char* topic);

/**
 * 检查 topic 队列是否已满（超过 QoS depth 限制）。
 * 发布方可据此进行反压节流。
 * @return 1=已满, 0=未满, -1=topic不存在
 */
int message_bus_topic_is_full(MessageBus* bus, const char* topic);

/**
 * 主动读取：按 topic 窥视最新一条消息（非阻塞，不消费队列）。
 * 高频关键指令（control/cmd）的消费者可用此接口做不依赖订阅唤醒的
 * 兜底通道——select_for/transport 回调在发布频率远高于消费频率时
 * 可能出现唤醒丢失（2026-07-31 追尾事故实证：15s 断流）。
 * 只读不消费：广播订阅回调仍由 dispatch 线程正常分发；重复解析幂等。
 * @return 0=取到, ERR_NOT_FOUND=队列中无该 topic 消息
 */
int message_bus_peek_latest(MessageBus* bus, const char* topic, Message* out);

/**
 * 列出总线上所有活跃 topic。
 * @param topics 输出缓冲区（每个 64 字节）
 * @param max    最多返回数量
 * @return 实际 topic 数量
 */
int message_bus_list_topics(MessageBus* bus, char topics[][64], int max);

/**
 * 获取所有 topic 的统计摘要（用于 flowctl/监控）。
 * @param stats 输出数组
 * @param max   最多返回数量
 * @return 实际 topic 数量
 */
int message_bus_get_all_topic_stats(MessageBus* bus, TopicStats* stats, int max);

/* ── Topic Remap ─────────────────────────────────────────── */

/**
 * 添加话题重映射规则：发布到 `from` 的消息将被路由到 `to`。
 *
 * 常用于多节点复用同一插件、测试时将 topic 重定向，或兼容命名迁移。
 * 重映射在 publish 路径上透明执行，订阅者按 `to` 名称注册即可。
 *
 * @param from  原始 topic 名（发布者使用的名称）
 * @param to    目标 topic 名（订阅者注册的名称）
 * @return 0 成功，-1 参数非法或表已满
 */
int message_bus_add_remap(MessageBus* bus, const char* from, const char* to);

/**
 * 删除重映射规则。
 * @return 0 成功，-1 未找到
 */
int message_bus_remove_remap(MessageBus* bus, const char* from);

/**
 * 查询 topic 的实际路由目标（若无重映射则返回原名）。
 * @param out_topic 输出缓冲区（至少 MSG_BUS_MAX_TOPIC_LEN 字节）
 */
void message_bus_resolve_topic(MessageBus* bus, const char* topic, char* out_topic);

#ifdef __cplusplus
}
#endif

#endif /* MESSAGE_BUS_H */
