#ifndef SCHEDULER_H
#define SCHEDULER_H

/**
 * @file scheduler.h
 * @brief 任务调度器 (FlowEngine Phase 2)
 *
 * 提供：
 *   - RateControl — 频率限制，防止任务过频执行
 *   - LatencyTracker — 环形缓冲延迟统计（P50/P99）
 *   - ResourceQuota — CPU 时间/内存/执行次数上限
 *   - Scheduler — M:N 协程调度器（N worker × M coroutine）
 *
 * 典型用法：
 *   Scheduler* sched = scheduler_create(NULL);  // default config
 *   scheduler_register_task(sched, task, "sensor_fusion");
 *   scheduler_set_params(sched, tid, TASK_PRIORITY_HIGH, 0x03, 100.0);
 *   scheduler_start(sched);
 *   // ... tasks execute ...
 *   scheduler_stop(sched);
 *   scheduler_destroy(sched);
 */

#include "task_interface.h"
#include "message_bus.h"
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Rate Control ─────────────────────────────────────────── */

typedef struct {
    uint64_t  period_us;        /**< Minimum interval between executions */
    uint64_t  last_run_us;      /**< Last execution timestamp (monotonic) */
    double    max_frequency_hz; /**< Cap on executions per second (0 = no limit) */
} RateControl;

/** Initialize rate control. @param max_hz  Maximum frequency (0 = unlimited) */
void rate_control_init(RateControl* rc, double max_hz);

/**
 * Try to acquire execution permission.
 * Returns true if enough time has elapsed since last run.
 * Atomically (CAS) updates last_run_us if granted; safe to call
 * concurrently on the same RateControl.
 */
bool rate_control_acquire(RateControl* rc);

/** Peek without consuming: would rate_control_acquire() grant now? */
bool rate_control_ready(const RateControl* rc);

/* ── Latency Tracker ──────────────────────────────────────── */

#define LATENCY_BUFFER_SIZE 1024

typedef struct {
    uint64_t  recent[LATENCY_BUFFER_SIZE];  /**< Circular buffer of samples */
    uint32_t  head;                         /**< Write position */
    uint32_t  count;                        /**< Valid samples (0..LATENCY_BUFFER_SIZE) */
    uint64_t  sample_total;                 /**< Running sum */
    uint64_t  sample_count;                 /**< Total samples recorded */
    uint64_t  min_us;                       /**< Minimum observed */
    uint64_t  max_us;                       /**< Maximum observed */
} LatencyTracker;

/** Record a latency sample. Not internally synchronized: scheduler
 *  entries are recorded/read under the scheduler mutex; external
 *  holders of scheduler_get_latency() must not race dispatch. */
void latency_tracker_record(LatencyTracker* lt, uint64_t latency_us);

/** Get latency statistics. */
typedef struct {
    uint64_t  avg_us;
    uint64_t  min_us;
    uint64_t  max_us;
    uint64_t  p50_us;
    uint64_t  p99_us;
    uint64_t  sample_count;
} LatencyStats;

/** Compute latency statistics from the tracker. */
LatencyStats latency_tracker_stats(LatencyTracker* lt);

/* ── Resource Quota ───────────────────────────────────────── */

typedef struct {
    uint64_t  max_cpu_time_us;      /**< Max cumulative scheduled execution time */
    uint64_t  max_execution_count;  /**< Max total executions (0 = unlimited) */
    size_t    max_memory_bytes;     /**< Max heap allocation (0 = unlimited) */
} ResourceQuota;

typedef struct {
    ResourceQuota  quota;
    uint64_t       cpu_time_used_us;
    uint64_t       execution_count;
    volatile size_t allocated_bytes;  /**< Approximate tracked allocation */
} ResourceUsage;

/** Initialize resource usage tracking. */
void resource_usage_init(ResourceUsage* ru, const ResourceQuota* quota);

/** Check if a resource has exceeded its quota. */
bool resource_usage_check(const ResourceUsage* ru);

/* ── Dispatch budget and overload accounting ─────────────── */

/**
 * Per-task scheduler dispatch statistics.
 *
 * Execution duration is monotonic wall time around a scheduler dispatch, not
 * process CPU time.  A budget is observational: a running C callback is never
 * preempted.  After a LOW-priority task exceeds its budget, the scheduler
 * skips one subsequent eligible dispatch/Choreo trigger to contain repeated
 * overload.  NORMAL/HIGH/CRITICAL tasks are never shed by this mechanism.
 */
typedef struct {
    uint64_t  execution_budget_us;  /**< Per-dispatch budget (0 = disabled) */
    uint64_t  dispatch_count;       /**< Completed dispatches accounted */
    uint64_t  total_execution_us;   /**< Sum of completed dispatch durations */
    uint64_t  last_execution_us;    /**< Most recent completed dispatch */
    uint64_t  max_execution_us;     /**< Longest completed dispatch */
    uint64_t  budget_overrun_count; /**< Dispatches exceeding the budget */
    uint64_t  shed_count;           /**< LOW-priority dispatches/triggers skipped */
    uint64_t  quota_denied_count;   /**< Dispatches/triggers denied by ResourceQuota */
} SchedulerTaskStats;

/* ── Scheduler Configuration ──────────────────────────────── */

typedef enum {
    SCHEDULER_MODE_CLASSIC = 0,  /**< thread-per-task，轮询执行 */
    SCHEDULER_MODE_CHOREO  = 1,  /**< DAG编排：上游publish → 自动触发下游 */
} SchedulerMode;

typedef struct {
    uint32_t       worker_thread_count;   /**< 0 = use hardware_concurrency() */
    uint32_t       max_coroutine_count;   /**< 0 = unlimited */
    bool           enable_work_stealing;  /**< Work stealing between workers */
    uint64_t       tick_us;               /**< Scheduler tick (default 1000 us) */
    SchedulerMode  mode;                  /**< Scheduling mode */
} SchedulerConfig;

#define SCHEDULER_CONFIG_DEFAULT \
    { .worker_thread_count  = 0,   \
      .max_coroutine_count  = 0,   \
      .enable_work_stealing = false, \
      .tick_us              = 1000, \
      .mode                 = SCHEDULER_MODE_CLASSIC }

/* ── Scheduler Handle ──────────────────────────────────────── */

typedef struct Scheduler Scheduler;

/** Create a new scheduler. @param config  Configuration (NULL = defaults). */
Scheduler* scheduler_create(const SchedulerConfig* config);

/** Destroy scheduler: stops it, joins workers and the monitor
 * thread, drains in-flight choreo waiters, then releases drive
 * ownership and frees.  While destroy is in flight every other
 * entry refuses explicitly: start/register/run_loop/unregister/
 * set_X/trigger_on return ERR_BUSY (a destroying scheduler is
 * never revived and no new registration lands in it).
 * choreo_wait's terminal code -3 is bound to sealing (free is
 * a foregone conclusion): during a destroy attempt that has
 * not sealed, waiters park on the outcome -- sealed returns
 * -3, a failed attempt (claim released) returns -2 and the
 * wait loop may retry after a restart, so a failed destroy
 * never permanently detaches OBSERVE waiters from a scheduler
 * that revives.  Every public entry is counted in flight for
 * its whole call and the pre-free handshake waits for all
 * non-destroy callers (lifecycle waiters, run_loop, getters)
 * to leave before freeing.  OBSERVE tasks may
 * still run their own thread (detached; DISPATCH claim stays
 * blocked until it ends); their wait loop must exit on -3 and
 * never call scheduler APIs again (drive ownership is released
 * before free, observable via task_get_drive_owner()).
 * Concurrent double destroy: losers wait for the winner and
 * return only once the scheduler is destroyed; if the winner's
 * attempt fails, a waiter takes over the retry (each caller
 * attempts at most once).  Destroy from a worker/monitor thread
 * cannot join itself: it leaks loudly and a later external
 * destroy retries.  Destroy while a choreo detach wait is in
 * flight (a bus switch/prune unsubscribing and waiting for an
 * in-flight dispatch) is refused loudly without taking the
 * claim: the scheduler stays fully usable, the switch/prune
 * settles normally, and destroy is retried afterwards.  This
 * includes destroy called from a user callback in the very
 * dispatch the detach is waiting on -- taking the claim there
 * would ring the pre-free handshake (which waits for the
 * detach caller to leave) against the detach wait (which
 * waits for this dispatch to return).  Symmetrically, a
 * detach that would start after a destroy claim is held is
 * deferred instead of waiting (its slot stays on the books,
 * a switch does not publish), so claim and detach wait never
 * overlap.  If drive release fails after sealing, the
 * scheduler is terminal (all entries refuse) and only a destroy
 * retry is allowed. */
void scheduler_destroy(Scheduler* scheduler);

/**
 * Start scheduler monitoring; scheduler_run_loop() creates worker threads.
 * Lifecycle is serialized by an internal state machine
 * (STOPPED/STARTING/RUNNING/STOPPING): concurrent start calls wait
 * for the in-flight transition and are idempotent while RUNNING.
 * After scheduler_stop(), starting again resumes with the same
 * registered entries (stop does not unregister, but clears pending
 * choreo triggers so no stale wakeup survives a restart).
 * While scheduler_destroy() is in flight: ERR_BUSY.  A start
 * that claimed STARTING before the destroy claim linearizes
 * first (returns 0, destroy then stops it); a start arriving
 * after the claim never revives the scheduler.
 */
int scheduler_start(Scheduler* sched);

/**
 * Run loop: creates worker threads and runs registered tasks in a
 * priority-aware round-robin fashion. Each worker selects CRITICAL through
 * LOW tasks, applies RateControl and ResourceQuota gating, measures latency,
 * and calls task->execute().
 *
 * Blocks until scheduler_stop() is called from another thread.
 * Call this instead of scheduler_start() when you want the scheduler
 * to drive task execution (M:N model) rather than each task having
 * its own dedicated thread.
 *
 * Dispatch lifecycle gate: only INITIALIZED/RUNNING tasks are executed
 * (first dispatch claims INITIALIZED -> RUNNING under a dispatch
 * lease; task_stop and dispatch are mutually exclusive, stop waits
 * for an in-flight execute and its landing).  STOPPED/ERROR are
 * terminal and never dispatched again; execute() returning non-zero
 * lands the task in ERROR (including during STOPPING).  Gate order
 * per dispatch: lifecycle peek -> quota peek -> rate peek -> lease
 * claim -> rate acquire -> shed consume -> quota reserve, so a
 * denied dispatch consumes nothing it did not use.  In CHOREO mode
 * workers dispatch only entries with a pending trigger.
 * Concurrent run_loop calls: one wins, others get ERR_BUSY.
 * No registered tasks: ERR_NOT_FOUND (never a fake success).
 * May be called again after a stop.
 *
 * @param sched  Scheduler with registered tasks
 * @return 0 on success, error code on failure
 */
int scheduler_run_loop(Scheduler* sched);

/** Set the message bus for choreo trigger routing.
 * Subscribes every topic already registered via
 * scheduler_choreo_trigger_on().  This is a void API: a failed
 * subscription (bus subscriber table full, or a destroy attempt
 * claiming mid-subscribe) is logged, the bus stays published,
 * and the topic stays unsubscribed -- it is NOT silently
 * treated as done.  Calling again with the same bus re-ensures
 * every registered topic, so after fixing the cause (freeing
 * bus slots, or a failed destroy attempt releasing its claim
 * and the scheduler reviving) a same-bus retry completes the
 * subscriptions.  Switching to a different bus (including
 * NULL, which detaches) first unsubscribes every subscribed
 * topic from the old bus -- by callback+user_data identity, so
 * another scheduler on the same bus/topic is untouched -- and
 * only then publishes the new bus and subscribes there: after
 * a switch returns, the old bus no longer triggers this
 * scheduler -- including a choreo callback already snapshotted
 * by the dispatch that switched from inside an earlier user
 * callback on the old bus (each subscription carries its bus
 * generation; a stale-generation callback drops without
 * counting as fired or missed) -- round trips (A->B->A,
 * A->NULL->A) and concurrent alternating switches never stack
 * duplicate subscriptions, and the subscription ledger
 * matches the real subscriptions and the live desired topic
 * set (dead topics are pruned, below).
 * The old bus must stay alive for the duration of a switch
 * call (it is unsubscribed from), and a published bus must
 * outlive triggers.  A switch that races a destroy attempt
 * is refused before publishing (logged; the old bus stays
 * published with its subscriptions detached, and retrying
 * the switch or a same-bus set after the scheduler revives
 * completes it).  Concurrent set/trigger_on/unregister calls
 * are serialized at subscription state transitions, but a
 * switch/prune detach waits for in-flight dispatch callbacks
 * outside that serialization: a user callback on the old bus
 * calling set_choreo_bus, scheduler_choreo_trigger_on or
 * scheduler_unregister_task while another thread's switch or
 * prune is detaching proceeds with its own transition (it is
 * the dispatch being waited on; blocking it would deadlock).
 * Transitions reconcile on detach return -- subscriptions
 * made on the old bus during the window are detached before
 * the switch publishes, and a switch superseded by a
 * concurrent publish abandons its own publish (last publish
 * wins).  Once concurrent calls settle, each desired topic
 * has exactly one subscription on the published bus.  A
 * scheduler_destroy() call that arrives while such a detach
 * wait is in flight -- including from a user callback in the
 * dispatch being waited on -- is refused loudly without
 * taking the destroy claim (see scheduler_destroy); the
 * switch/prune settles and destroy is retried afterwards. */
void scheduler_set_choreo_bus(Scheduler* sched, MessageBus* bus);

/** Stop the scheduler and join its monitor and worker threads.
 * Registered entries survive: a later start/run_loop resumes them.
 * Pending choreo triggers are cleared and all waiters woken (-2).
 * Concurrent stops wait for the in-flight stop.  Calling stop from
 * a worker/monitor thread initiates shutdown without joining itself;
 * the run_loop caller (or a later stop) completes it.  Stop during
 * a destroy attempt is idempotent shutdown only: it waits for /
 * performs the stop and never revives the scheduler; the destroy
 * pre-free handshake waits for the stop caller to leave. */
void scheduler_stop(Scheduler* sched);

/**
 * How the scheduler may drive a registered task's execute():
 * - DISPATCH: scheduler workers call execute() (classic/choreo
 *   dispatch).  The task must not also run an own thread.
 * - OBSERVE: execute() runs on the task's own thread (managed
 *   mode); the scheduler only routes choreo wakeups and accounts
 *   statistics.  Workers never dispatch OBSERVE entries.
 * Registration claims drive ownership on the task; a task with an
 * existing driver (own thread or another scheduler) or a duplicate
 * registration in the same scheduler is rejected with ERR_BUSY.
 * Unregister/destroy releases the claim.
 */
typedef enum {
    SCHEDULER_DRIVE_DISPATCH = 0,
    SCHEDULER_DRIVE_OBSERVE  = 1
} SchedulerDriveMode;

/** Register a DISPATCH task. Returns internal task ID or error <0.
 *  While scheduler_destroy() is in flight: ERR_BUSY, no entry
 *  lands in a destroying scheduler. */
int scheduler_register_task(Scheduler* sched, TaskBase* task, const char* name);

/** Register with explicit drive mode. Returns task ID or error <0. */
int scheduler_register_task_ex(Scheduler* sched, TaskBase* task,
                               const char* name, SchedulerDriveMode mode);

/** Unregister a task: clears pending triggers, wakes waiters,
 *  releases drive ownership; the entry is never dispatched again.
 *  DISPATCH task with execute in flight: ERR_BUSY, zero side
 *  effects (stop the task / wait, then retry).  OBSERVE task
 *  running its own thread: detach succeeds, but the task cannot
 *  be claimed DISPATCH until that thread ends and is reaped.
 *  Trigger topics no remaining active entry uses are
 *  unsubscribed and their subscription-cap slots freed
 *  (prune; also run before trigger_on ensure and same-bus
 *  set_choreo_bus retry), so unregister churn cannot fill the
 *  64-topic ledger with dead topics and refuse live ones; a
 *  topic another active entry still uses stays subscribed. */
int scheduler_unregister_task(Scheduler* sched, int task_id);

/**
 * Set scheduling parameters for a registered task.
 * @param task_id    Task handle from scheduler_register_task
 * @param prio       Priority
 * @param cpu_mask   CPU affinity mask (0 = inherit)
 * @param max_freq_hz Maximum rate (0 = unlimited)
 */
int scheduler_set_params(Scheduler* sched, int task_id,
                         TaskPriority prio, uint64_t cpu_mask,
                         double max_freq_hz);

/** Set resource quota for a registered task. */
int scheduler_set_quota(Scheduler* sched, int task_id,
                        const ResourceQuota* quota);

/**
 * Set a wall-time budget for one scheduler dispatch (0 disables it).
 *
 * The budget is accounted after a callback returns, so it cannot preempt a
 * non-cooperative callback.  Its containment action is intentionally limited
 * to the next LOW-priority dispatch/Choreo trigger; critical control work is
 * recorded but never dropped.
 */
int scheduler_set_execution_budget(Scheduler* sched, int task_id,
                                   uint64_t budget_us);

/**
 * Account an execution performed outside scheduler_run_loop().
 *
 * Choreo tasks that call scheduler_choreo_wait() and execute their own work
 * should call this once per completed callback to receive budget accounting
 * and low-priority trigger shedding.
 */
int scheduler_record_execution(Scheduler* sched, int task_id,
                               uint64_t elapsed_us);

/** Copy a task's budget, overrun, shedding, and dispatch statistics. */
void scheduler_get_task_stats(Scheduler* sched, int task_id,
                              SchedulerTaskStats* stats);

/** Get the latency tracker for a registered task.  Borrowed
 *  pointer: valid only until unregister/destroy, and reads must
 *  not race dispatch/record (no internal synchronization). */
LatencyTracker* scheduler_get_latency(Scheduler* sched, int task_id);

/** Get the rate controller for a registered task.  Borrowed
 *  pointer: valid only until unregister/destroy; rate_control_*
 *  acquire/ready are atomic, other fields must not race. */
RateControl* scheduler_get_rate_control(Scheduler* sched, int task_id);

/** Get the number of currently registered (active) tasks. */
int scheduler_task_count(Scheduler* sched);

/* ── Choreo 模式: 数据流驱动 ─────────────────────────────── */

/**
 * 注册 topic 触发关系：当 topic 上有消息发布时，自动唤醒 task。
 * 一个 entry 可注册多个 topic（上限 8，重复注册幂等，超限
 * ERR_OVERFLOW）；总线订阅失败显式返回错误。触发投递过
 * running/状态/quota/rate/shed 门，拒绝计 triggers_missed。
 *
 * Choreo 模式下，task 不需要轮询——它在 condition_variable 上等待，
 * 直到上游 publish 触发它执行。
 *
 * @param sched  调度器
 * @param task_id 目标任务 ID
 * @param topic   触发 topic（上游 publish 此 topic 时唤醒）
 * @return 0 成功
 */
int scheduler_choreo_trigger_on(Scheduler* sched, int task_id, const char* topic);

/**
 * Choreo 等待入口（仅 OBSERVE/自有线程任务）：task 在 execute()
 * 中调用，阻塞等待触发信号。DISPATCH 任务由 worker 在触发时
 * 直接派发，不得调用本函数（显式 -2）。
 * 触发只在调度器 RUNNING 且任务 RUNNING 时投递；stop/unregister
 * 清除 pending 并广播唤醒全部 waiter，重启后无陈旧触发；
 * 等待醒来后复查 active/epoch/running/任务状态，丢失唤醒由
 * pending 标志兜底（先触发后等待同样消费）。
 *
 * @param sched    调度器
 * @param task_id  任务 ID
 * @param timeout_us 超时（微秒, 0=无限等待）
 * @return 0=触发, -1=超时（destroy 尝试期到期同样 -1，非终局）,
 *         -2=停止/注销/状态不可等待/destroy 尝试失败（重启后可重试）,
 *         -3=调度器已封存销毁（终局信号：等待循环必须退出，
 *         永不再调本调度器任何 API）。destroy 尝试期（未封存）
 *         waiter 等结局：封存返 -3，尝试失败返 -2。
 */
int scheduler_choreo_wait(Scheduler* sched, int task_id, uint64_t timeout_us);

/**
 * 获取 choreo 触发统计。
 */
typedef struct {
    uint64_t triggers_fired;     /**< 触发次数 */
    uint64_t triggers_missed;    /**< 错过（任务忙） */
    uint64_t wait_timeouts;      /**< 等待超时 */
} ChoreoStats;

void scheduler_get_choreo_stats(Scheduler* sched, int task_id, ChoreoStats* stats);

#ifdef __cplusplus
}
#endif

#endif /* SCHEDULER_H */
