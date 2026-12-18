#ifndef TASK_INTERFACE_H
#define TASK_INTERFACE_H

#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include "state_machine.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 任务状态枚举
 *
 * ── 生命周期契约（② 第 0 刀钉死，2026-12-18）──────────────────
 * 单一真相源：TaskBase.state（由 task->mutex 保护、经
 * task_transition_state() 的转移表裁决）是任务生命周期的唯一权威。
 * 内嵌反射状态机 sm 只是投影/反射层：每次合法转移尽力镜像，
 * 镜像被 SM 标准表拒绝时显式计数（sm_mirror_reject_count）并打日志，
 * 绝不静默吞掉；任何调度/启停/判死决策都不得读 sm.current。
 * 之所以不以 SM 为权威：SM 标准表（③ 地盘）缺 INITIALIZED->STOPPED、
 * STOPPING->ERROR 两条真实边，以它裁决会把这两类落点吞掉。
 *
 * 合法转移（其余一律 ERR_ILLEGAL_TRANSITION，状态不变，拒绝计数+1）：
 *   INITIALIZED -> RUNNING | STOPPED | ERROR
 *   RUNNING     -> STOPPING | STOPPED | ERROR
 *   STOPPING    -> STOPPED | ERROR
 *   STOPPED     -> INITIALIZED   （仅经 task_restart / 重新 task_base_init）
 *   ERROR       -> INITIALIZED   （同上）
 *   UNKNOWN     -> 无            （未 task_base_init 的任务不可启停/调度）
 * STOPPED/ERROR 为终态吸收：不得再被调度、不得 task_start 直达 RUNNING。
 *
 * 时基：判死/新鲜度/心跳/运行时长一律 monotonic 墙钟
 * （clock_now_monotonic_wall_us）；仿真时钟只管场景逻辑。
 * 健康/降级判死权威在 ③，本层不另设判死阈值。
 *
 * ── R2 收口（2026-12-18，两席 8.4/8.2 必须改）──────────────
 * - SM 投影镜像被拒后强制对齐 sm.current 到权威状态（拒绝计数
 *   保留），投影永不滞后分叉；强制对齐不跑 SM entry 回调。
 * - magic/abi_version/struct_size 握手：未经 task_base_init 的
 *   TaskBase（UNKNOWN magic）一切启停/转移/注册 fail-closed 拒绝，
 *   不锁未初始化的 mutex、不调度。TaskBase 布局变更须递增
 *   TASK_BASE_ABI_VERSION 并同步插件 ABI（NODE_PLUGIN_API_VERSION）。
 * - 双驱动所有权：execute() 只能由一个驱动方调用——自有线程
 *   （task_start）或调度器 worker（scheduler 注册 DISPATCH）。
 *   托管模式注册为 OBSERVE（只唤醒/统计，不派发），自有线程执行。
 *   所有权冲突显式 ERR_BUSY，重复注册显式拒绝。
 * - dispatch lease：调度器派发前在 lifecycle_mutex 下原子 claim
 *   （状态检查+INITIALIZED->RUNNING+in-flight 租约），task_stop 与
 *   dispatch 二选一；stop 等租约释放后才返回，STOPPING 期间
 *   execute 出错落 ERROR 不被 STOPPED 掩盖。
 * - initialize 语义：每生命周期至多一次，成功后才 execute；
 *   失败落 ERROR 且不调 cleanup（initialize 须自 unwind 部分
 *   初始化）；cleanup 只在 initialize 成功后、落终态前调用。
 *   task_start 同步跑 initialize，失败显式返回错误（不报假成功）；
 *   无 execute 的 vtable task_start 直接拒绝。
 * - lifecycle_mutex 持锁范围契约：只串行化状态转移/启停 claim/
 *   lease 记账；SM 镜像回调在其下运行，禁止在 SM 回调里重入
 *   task_start/stop/restart/转移 API；execute/cleanup/join/等租约
 *   一律在锁外。
 *
 * ── R3 收口（2026-12-18，两席 8.7/8.5 必须改）──────────────
 * - execute 记账统一：自有线程 execute+cleanup 与调度器 dispatch
 *   共用同一 in-flight lease 记账。DISPATCH 任务 execute 中
 *   unregister 显式 ERR_BUSY 且无副作用（entry/所有权不变）；
 *   OBSERVE 任务运行中 unregister 只摘 choreo/统计（detach），
 *   但转 DISPATCH claim 在自有线程 execute/cleanup 结束、线程
 *   回收前一律 ERR_BUSY，同一任务永不两个 execute 并发。
 * - destroy 单 claim：并发双 destroy 一胜一 ERR_BUSY；destroy
 *   与 dispatch/start 竞态时要么先 claim 挡住新驱动，要么
 *   ERR_BUSY 且不注销/不释放所有权（无半成品副作用）。
 * - initialize 移出 lifecycle_mutex（慢 initialize 不再堵住
 *   stop/状态查询），但 initialize 线程重入生命周期 API 显式
 *   ERR_BUSY（不再自死锁）；initialize 期间 execute lease 已
 *   记账，unregister/destroy/转驱动同样被挡。
 */
typedef enum {
    TASK_STATE_UNKNOWN = 0,
    TASK_STATE_INITIALIZED,
    TASK_STATE_RUNNING,
    TASK_STATE_STOPPING,
    TASK_STATE_STOPPED,
    TASK_STATE_ERROR
} TaskState;

/** TaskBase 布局 ABI 版本：字段增删/语义变更必须递增。 */
#define TASK_BASE_ABI_VERSION 3u
/** task_base_init 写入的魔数；无魔数 = 未初始化，fail-closed。 */
#define TASK_BASE_MAGIC 0x5441534Bu /* "TASK" */

/**
 * execute() 驱动所有权（双驱动防线）。同一时刻至多一个驱动方：
 * - OWN_THREAD：task_start 派生的自有线程；
 * - SCHEDULER_DISPATCH：调度器 worker 派发（classic/choreo 派发）；
 * - SCHEDULER_OBSERVE：已注册到调度器仅作 choreo 唤醒/统计，
 *   execute 仍由自有线程跑（托管模式），调度器永不派发它。
 */
typedef enum {
    TASK_DRIVE_NONE = 0,
    TASK_DRIVE_OWN_THREAD,
    TASK_DRIVE_SCHEDULER_DISPATCH,
    TASK_DRIVE_SCHEDULER_OBSERVE
} TaskDriveOwner;

/**
 * 任务优先级
 */
typedef enum {
    TASK_PRIORITY_LOW = 0,
    TASK_PRIORITY_NORMAL,
    TASK_PRIORITY_HIGH,
    TASK_PRIORITY_CRITICAL
} TaskPriority;

/**
 * 任务统计信息
 */
typedef struct {
    uint64_t start_time;        // 启动时间戳
    uint64_t total_run_time;    // 总运行时间
    uint32_t execution_count;   // 执行次数
    uint32_t error_count;       // 错误次数
    uint32_t cpu_usage;         // CPU使用率(百分比)
    uint64_t memory_usage;      // 内存使用量(字节)
    uint64_t last_heartbeat;    // 最后心跳时间
} TaskStats;

/**
 * 任务配置结构体
 */
typedef struct {
    char name[64];              // 任务名称
    char description[256];      // 任务描述
    TaskPriority priority;      // 任务优先级
    uint32_t max_restart_count; // 最大重启次数
    uint32_t heartbeat_interval; // 心跳间隔(秒)
    bool auto_restart;          // 是否自动重启
    bool enable_stats;          // 是否启用统计
    void* custom_config;        // 自定义配置数据

    /* ── Phase 2: 调度器扩展 ──────────────────────────── */
    uint64_t cpu_affinity_mask;  /**< CPU 亲和性掩码 (bit 0=core 0, 0=不绑定) */
    double   max_frequency_hz;   /**< 最大执行频率 (0=不限制) */
} TaskConfig;

// 前向声明
struct TaskInterface;

/**
 * 任务基类结构体 - 所有具体任务都应该"继承"这个结构
 * 通过将此结构作为第一个成员放在具体任务结构中来实现"继承"
 */
typedef struct TaskBase {
    // 基类数据成员
    TaskConfig config;              // 任务配置
    TaskState state;                // 当前状态（生命周期单一真相源，见上契约）
    TaskStats stats;                // 统计信息
    pthread_t thread;               // 任务线程
    pthread_mutex_t mutex;          // 状态保护互斥锁
    bool should_stop;               // 停止标志
    uint32_t restart_count;         // 已重启次数

    // 虚函数表指针 (类似C++的vtable)
    const struct TaskInterface* vtable;

    /* ── Phase 2: 反射式状态机 ─────────────────────────── */
    ReflectiveStateMachine sm;      /**< 反射式状态机（仅投影，非权威） */
    bool sm_enabled;                /**< true = 启用状态机反射层 */

    /* ── 生命周期收口（2026-12-18 ② 第一刀，尾部追加）────── */
    pthread_mutex_t lifecycle_mutex; /**< 串行化状态转移+启停 claim */
    bool thread_joinable;            /**< thread 句柄可 join 且尚未被 claim */
    bool thread_join_claimed;        /**< 已有 stop claim 了 join（防双 join） */
    uint32_t transition_reject_count;/**< 非法转移被拒次数（显式入账） */
    uint32_t sm_mirror_reject_count; /**< SM 投影镜像被拒次数（③ 表缺边） */

    /* ── R2 收口（尾部追加，布局变更已递增 ABI 版本）──────── */
    uint32_t magic;                  /**< TASK_BASE_MAGIC，init 写入/destroy 清除 */
    uint32_t abi_version;            /**< TASK_BASE_ABI_VERSION 握手 */
    uint32_t struct_size;            /**< sizeof(TaskBase) 握手 */
    TaskDriveOwner drive_owner;      /**< execute 驱动所有权（见上） */
    void* drive_owner_ref;           /**< SCHEDULER_* 时为 Scheduler* */
    int drive_entry_id;              /**< SCHEDULER_* 时的 entry id，-1=无 */
    uint32_t dispatch_in_flight;     /**< 调度器 dispatch lease 计数（0/1） */
    pthread_t dispatch_thread;       /**< 持 lease 的 worker（自停检测） */
    bool dispatch_thread_valid;
    bool initialize_done;            /**< 本生命周期 initialize 已成功 */
    pthread_cond_t lifecycle_cv;     /**< lease 释放/join 完成广播 */

    /* ── R3 收口（尾部追加，布局变更已递增 ABI 版本）──────── */
    bool destroying;                 /**< destroy 单 claim（mutex 保护） */
    bool initializing;               /**< initialize/cleanup 回调在途守卫 */
    pthread_t initializing_thread;   /**< 回调线程（重入检测） */
} TaskBase;

/**
 * 任务接口 - 虚函数表 (类似C++的虚函数)
 * 所有具体任务必须实现这些"虚函数"
 */
typedef struct TaskInterface {
    /**
     * 任务初始化 - 纯虚函数
     * @param task 任务基类指针
     * @return 0成功，非0失败
     */
    int (*initialize)(TaskBase* task);
    
    /**
     * 任务执行主循环 - 纯虚函数
     * @param task 任务基类指针
     * @return 0成功，非0失败
     */
    int (*execute)(TaskBase* task);
    
    /**
     * 任务清理 - 虚函数(可选重写)
     * @param task 任务基类指针
     */
    void (*cleanup)(TaskBase* task);
    
    /**
     * 任务暂停 - 虚函数(可选重写)
     * @param task 任务基类指针
     * @return 0成功，非0失败
     */
    int (*pause)(TaskBase* task);
    
    /**
     * 任务恢复 - 虚函数(可选重写)
     * @param task 任务基类指针
     * @return 0成功，非0失败
     */
    int (*resume)(TaskBase* task);
    
    /**
     * 处理信号 - 虚函数(可选重写)
     * @param task 任务基类指针
     * @param signal 信号值
     */
    void (*handle_signal)(TaskBase* task, int signal);
    
    /**
     * 健康检查 - 虚函数(可选重写)
     * @param task 任务基类指针
     * @return true健康，false不健康
     */
    bool (*health_check)(TaskBase* task);
    
    /**
     * 获取自定义状态信息 - 虚函数(可选重写)
     * @param task 任务基类指针
     * @param buffer 输出缓冲区
     * @param size 缓冲区大小
     * @return 写入的字节数
     */
    int (*get_status)(TaskBase* task, char* buffer, size_t size);

    /**
     * 消息驱动回调 - 可选（Step 4：数据驱动调度）
     * 当通过 task_subscribe() 注册的 topic 收到消息时被调用。
     * 实现此函数的任务不需要在 execute() 里 sleep 轮询。
     * @param task 任务基类指针
     * @param msg  收到的消息指针（仅回调期间有效）
     */
    void (*on_message)(TaskBase* task, const void* msg);
} TaskInterface;

/**
 * 任务基类构造函数。写入 magic/ABI 握手并置 INITIALIZED。
 * vtable 可为 NULL（占位任务），但 task_start/调度派发会因
 * 无 execute 显式拒绝。对仍在运行/被调度器注册/持 lease 的
 * 任务重复 init 显式 ERR_BUSY（不 memset 活任务）；终态或
 * 已 destroy 的任务可重新 init。
 * @return 0 成功；ERR_INVALID_PARAM 空指针；ERR_BUSY 任务仍活着
 */
int task_base_init(TaskBase* task, const TaskInterface* vtable, const TaskConfig* config);

/**
 * 任务基类析构函数。仍 RUNNING/STOPPING、execute/initialize
 * 在途、自有线程未 join 时显式 ERR_BUSY 且不销毁任何同步
 * 原语、不注销、不释放所有权（无副作用，可停稳后重试）；
 * 仍注册在调度器时先自动注销（防 entry 悬空）再销毁，注销
 * 被拒（execute 在途）同样 ERR_BUSY 原样返回。并发双 destroy
 * 单 claim：一胜一 ERR_BUSY。成功后 magic 清除，重复 destroy
 * 显式 ERR_INVALID_PARAM。destroy 不得与其它 API 并发调用
 * （并发双 destroy 除外，由单 claim 裁决）。
 * @return 0 成功；ERR_BUSY 任务仍活着/并发 destroy；
 *         ERR_INVALID_PARAM 未初始化
 */
int task_base_destroy(TaskBase* task);

/**
 * 启动任务 - 同步 initialize（每生命周期一次，lifecycle 锁外
 * 运行、重入生命周期 API 显式 ERR_BUSY）后创建线程执行。
 * 仅 INITIALIZED 可启动（原子 claim 到 RUNNING 后再建线程，
 * 并发双 start 不会建两个线程）。无 execute 直接拒绝；
 * initialize 失败落 ERROR 并显式返回错误，不建线程、不调 cleanup。
 * 驱动所有权为 SCHEDULER_DISPATCH 的任务拒绝自有线程启动。
 * @return 0 成功；ERR_BUSY 已 RUNNING/STOPPING/调度器驱动/
 *         initialize 重入/destroy 在途；
 *         ERR_ILLEGAL_TRANSITION 终态/UNKNOWN（终态须 task_restart）；
 *         ERR_INVALID_PARAM 未初始化/无 execute
 */
int task_start(TaskBase* task);

/**
 * 停止任务
 * INITIALIZED -> STOPPED（无线程）；RUNNING -> STOPPING 后 join
 * 自有线程 / 等 dispatch lease 释放，落点 STOPPED（execute 正常）
 * 或 ERROR（execute 出错，含 STOPPING 期间，不被停机掩盖）；
 * STOPPED/ERROR 幂等返回 0 并回收未 join 线程。并发 stop 等
 * 首个 stop 完成同返 0；从 execute 线程内自停显式 ERR_BUSY
 * （不可 join/等自己），调用方须在外部线程 stop。UNKNOWN 状态
 * （已 init 但状态被破坏）返回 ERR_ILLEGAL_TRANSITION；未 init
 * （magic 不符）返回 ERR_INVALID_PARAM。
 * @return 0 成功；ERR_BUSY 自停/initialize 重入；
 *         ERR_ILLEGAL_TRANSITION UNKNOWN 状态
 */
int task_stop(TaskBase* task);

/**
 * 重启任务：stop 后经 INITIALIZED 重新 start（终态唯一复活路径）。
 * @return 0 成功，非0失败（原样透传 stop/start 的错误码）
 */
int task_restart(TaskBase* task);

/**
 * 获取任务状态（单一真相源 TaskBase.state）
 * @param task 任务基类指针
 * @return 任务状态
 */
TaskState task_get_state(TaskBase* task);

/** 状态名（日志用，永不返回 NULL） */
const char* task_state_name(TaskState state);



/**
 * 查询：任务能否从当前状态接收指定事件？
 * 使用内嵌的反射式状态机进行查询。
 *
 * 用法：
 *   if (!task_can_event(task, SM_EVENT_STOP)) {
 *       printf("当前状态不允许 STOP\n");
 *   }
 *   statem_dump_table(&task->sm);  // 打印完整转移表
 */
static inline bool task_can_event(const TaskBase* task, EventId event) {
    return task && task->sm_enabled && statem_can_transition(&task->sm, event);
}

/**
 * 获取当前状态允许的事件列表。
 * @return 事件数量
 */
static inline int task_allowed_events(const TaskBase* task, EventId* events, int max) {
    return (task && task->sm_enabled) ? statem_allowed_events(&task->sm, events, max) : 0;
}

/**
 * 打印任务的完整状态转移表 + 当前状态。
 */
static inline void task_dump_sm(const TaskBase* task) {
    if (task && task->sm_enabled) statem_dump_table(&task->sm);
}

/**
 * 获取任务统计信息指针（兼容旧调用；指向内部可变结构，
 * 并发读无同步保证，新代码用 task_get_stats_snapshot）。
 */
const TaskStats* task_get_stats(TaskBase* task);

/** 统计快照（持锁拷贝）。@return 0 成功，ERR_INVALID_PARAM 未初始化 */
int task_get_stats_snapshot(TaskBase* task, TaskStats* out);

/** 当前 execute 驱动所有权（未初始化返回 TASK_DRIVE_NONE）。 */
TaskDriveOwner task_get_drive_owner(TaskBase* task);

/**
 * 更新心跳时间（monotonic 墙钟，判死口径；不用仿真时钟）
 * @param task 任务基类指针
 */
void task_update_heartbeat(TaskBase* task);

/**
 * 检查任务是否应该停止
 * @param task 任务基类指针
 * @return true应该停止，false继续运行
 */
bool task_should_stop(TaskBase* task);

/**
 * 设置任务自定义配置
 * @param task 任务基类指针
 * @param config 自定义配置指针
 */
void task_set_custom_config(TaskBase* task, void* config);

/**
 * 获取任务自定义配置
 * @param task 任务基类指针
 * @return 自定义配置指针
 */
void* task_get_custom_config(TaskBase* task);

// 便利宏 - 用于"调用虚函数"
#define TASK_CALL(task, method, ...) \
    ((task)->vtable && (task)->vtable->method ? \
     (task)->vtable->method((task), ##__VA_ARGS__) : -1)

#define TASK_CALL_VOID(task, method, ...) \
    do { \
        if ((task)->vtable && (task)->vtable->method) { \
            (task)->vtable->method((task), ##__VA_ARGS__); \
        } \
    } while(0)

// 类型转换宏 - 用于"向下转型"
#define TASK_CAST(type, task) ((type*)(task))

/* ── Step 4: 消息驱动调度辅助 ─────────────────────────── */

/**
 * 在 MessageBus 上订阅 topic，消息到达时调用 task->vtable->on_message。
 * 调用此函数后，任务的 execute() 可以用阻塞等待替代 sleep 轮询。
 *
 * @param task   任务基类指针（其 vtable 须实现 on_message）
 * @param bus    MessageBus 指针
 * @param topic  要订阅的主题
 * @return 0 成功，-1 失败
 */
struct MessageBus;  /* 前向声明，避免循环依赖 */

int task_subscribe(TaskBase* task, struct MessageBus* bus, const char* topic);

#ifdef __cplusplus
}
#endif

#endif // TASK_INTERFACE_H
