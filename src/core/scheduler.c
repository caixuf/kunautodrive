/**
 * scheduler.c — 任务调度器实现 (FlowEngine Phase 2)
 *
 * 组件:
 *   - RateControl: 频率限制（CAS 原子）
 *   - LatencyTracker: 环形缓冲 P50/P99 延迟统计
 *   - ResourceQuota: 资源配额追踪
 *   - Scheduler: 多任务注册/参数管理
 *
 * R2 收口（② 第一刀两席必须改）：
 *   - 派发持 task dispatch lease，stop 与 dispatch 二选一；
 *   - 调度器启停生命周期状态机串行化 start/stop/run_loop；
 *   - choreo 触发查 running、stop/unregister 清 pending 并广播，
 *     wait 复查 active/epoch/running/状态，无陈旧触发/丢失唤醒；
 *   - 注册 claim 驱动所有权，重复注册/双驱动显式拒绝；
 *   - 门控消费顺序：peek 不消费，lease claim 后才 rate/shed/quota
 *     消费，拒绝不烧配额。
 * R4 收口（两席 8.8/8.9）：
 *   - destroying claim 覆盖全部入口：destroy 在途 start/register/
 *     run_loop/unregister/set_X/trigger_on 显式 ERR_BUSY，
 *     choreo_wait 返回终局码 -3（区别于 stop 的 -2，detached
 *     OBSERVE 任务据此退出等待循环，永不重试已销毁调度器）；
 *   - 并发双 destroy 输家等待赢家完成（或赢家失败后接管重试，
 *     每调用方至多尝试一次），返回时调度器确已销毁或本方已
 *     尝试且失败泄漏明说，不再静默提前返回；
 *   - destroy seal 后 drive release 失败不 free（终局 sealed，
 *     只许重试 destroy），owner_ref 不悬空。
 * R5 收口（两席 8.9/8.9）：
 *   - 终局码 -3 只绑 destroy_sealed（free 已成定局）：destroy
 *     尝试期（destroying 未 seal）的 choreo waiter 等结局，
 *     尝试失败 claim 释放后返 -2 可重试、调度器复活后等待
 *     循环仍可消费触发，不再假终局摘掉 waiter；
 *   - 全部公开入口 api_inflight 计数纳入 destroy pre-free
 *     握手：在 lifecycle_cv 上等待的 start/stop、长驻
 *     run_loop、check-then-act 的 task_count/set_choreo_bus/
 *     get_choreo_stats 等已进入的调用全部离开后才 free，
 *     门查过了不等于对象还活着的窗口关闭；
 *   - 四入口 destroying 判定移入门内锁域（run_loop claim/
 *     task_count/set_choreo_bus+ensure/get_choreo_stats 拷贝）。
 * R6 收口（两席 9.0/8.9）：
 *   - set_choreo_bus 半发布中间态可重试：bus 已发布但 ensure
 *     全拒（destroy 尝试竞态 / bus 订阅表满）时，同 bus 重试
 *     不再早返回吞掉未建订阅，而是 re-ensure 全部已登记
 *     topic；订阅面串行锁封并发 ensure/set_bus 的 claim
 *     在途假成功与换 bus 重置竞态。
 * R7 收口（两席 8.9/8.9）：
 *   - 换 bus（含置 NULL）先按 callback+user_data 身份逐已订阅
 *     topic 退订旧 bus 再发布新 bus，槽表账与真实订阅同源：
 *     旧 bus 不再触发、往返切换与并发交替切换不累积重复订阅，
 *     同 bus/topic 的其他调度器订阅不受影响；退订在 scheduler
 *     mutex 外等在途回调（回调取该锁，持锁退订即死锁），
 *     全程 choreo_sub_mutex 串行。
 * R3 收口（两席 8.7/8.5）:
 *   - DISPATCH execute 中 unregister 显式 ERR_BUSY 无副作用；
 *     OBSERVE 运行中注销只 detach，转 DISPATCH 被 task 侧
 *     execute lease 记账挡住，永不双 execute；
 *   - destroy 等 choreo waiter 全部退出、monitor 线程真退出
 *     后才释放 entry/同步原语，不在活线程脚下 free；
 *   - choreo OBSERVE rate 改 waiter 消费时记账，无 waiter 的
 *     trigger 不烧 rate 槽。
 *
 * 锁序：lifecycle_mutex > scheduler mutex > task lifecycle_mutex
 * > task mutex；trigger_mutex 在 scheduler mutex 之下或单独持有
 * （持 trigger 可读 task 状态，不得反向取 scheduler mutex）；
 * choreo_sub_mutex > scheduler mutex（订阅面串行，只在未持
 * scheduler/lifecycle 锁时取，ensure 内部短持 scheduler mutex）。
 */

#include "scheduler.h"
#include "task_lifecycle_internal.h"
#include "message_bus.h"
#include "error_codes.h"
#include "clock_service.h"
#include "platform_pal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sched.h>
#include <errno.h>
#include <stdatomic.h>

/* ══════════════════════════════════════════════════════════ */
/* RateControl                                                */
/* ══════════════════════════════════════════════════════════ */

void rate_control_init(RateControl* rc, double max_hz) {
    if (!rc) return;
    rc->max_frequency_hz = max_hz;
    rc->period_us = (max_hz > 0.0) ? (uint64_t)(1000000.0 / max_hz) : 0;
    __atomic_store_n(&rc->last_run_us, 0, __ATOMIC_RELEASE);
}

bool rate_control_ready(const RateControl* rc) {
    if (!rc || rc->period_us == 0) return true;
    uint64_t now = clock_now_monotonic_wall_us();
    uint64_t last = __atomic_load_n(&rc->last_run_us, __ATOMIC_ACQUIRE);
    return last == 0 || (now - last) >= rc->period_us;
}

bool rate_control_acquire(RateControl* rc) {
    if (!rc || rc->period_us == 0) return true;  /* no limit */
    /* Monotonic wall clock, never simulation time.  CAS loop so
     * concurrent acquirers cannot both consume the same slot. */
    for (;;) {
        uint64_t now = clock_now_monotonic_wall_us();
        uint64_t last = __atomic_load_n(&rc->last_run_us, __ATOMIC_ACQUIRE);
        if (last != 0 && (now - last) < rc->period_us) return false;
        if (__atomic_compare_exchange_n(&rc->last_run_us, &last, now,
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return true;
    }
}

/* ══════════════════════════════════════════════════════════ */
/* LatencyTracker                                             */
/* ══════════════════════════════════════════════════════════ */

void latency_tracker_record(LatencyTracker* lt, uint64_t latency_us) {
    if (!lt) return;
    lt->recent[lt->head] = latency_us;
    lt->head = (lt->head + 1) % LATENCY_BUFFER_SIZE;
    if (lt->count < LATENCY_BUFFER_SIZE) lt->count++;
    lt->sample_total += latency_us;
    lt->sample_count++;
    if (lt->min_us == 0 || latency_us < lt->min_us) lt->min_us = latency_us;
    if (latency_us > lt->max_us) lt->max_us = latency_us;
}

static int cmp_u64(const void* a, const void* b) {
    uint64_t ua = *(const uint64_t*)a;
    uint64_t ub = *(const uint64_t*)b;
    return (ua > ub) - (ua < ub);
}

LatencyStats latency_tracker_stats(LatencyTracker* lt) {
    LatencyStats s;
    memset(&s, 0, sizeof(s));
    if (!lt || lt->count == 0) return s;

    s.min_us = lt->min_us;
    s.max_us = lt->max_us;
    s.sample_count = lt->sample_count;
    s.avg_us = (lt->sample_count > 0) ? lt->sample_total / lt->sample_count : 0;

    uint64_t sorted[LATENCY_BUFFER_SIZE];
    uint32_t n = lt->count;
    uint32_t start = (lt->head + LATENCY_BUFFER_SIZE - n) % LATENCY_BUFFER_SIZE;
    for (uint32_t i = 0; i < n; i++)
        sorted[i] = lt->recent[(start + i) % LATENCY_BUFFER_SIZE];

    qsort(sorted, n, sizeof(uint64_t), cmp_u64);
    s.p50_us = sorted[(uint32_t)(n * 0.50)];
    s.p99_us = sorted[(uint32_t)(n * 0.99)];
    return s;
}

/* ══════════════════════════════════════════════════════════ */
/* ResourceQuota                                              */
/* ══════════════════════════════════════════════════════════ */

void resource_usage_init(ResourceUsage* ru, const ResourceQuota* quota) {
    if (!ru) return;
    memset(ru, 0, sizeof(*ru));
    if (quota) ru->quota = *quota;
}

bool resource_usage_check(const ResourceUsage* ru) {
    if (!ru) return true;
    if (ru->quota.max_execution_count > 0 &&
        ru->execution_count >= ru->quota.max_execution_count) return false;
    if (ru->quota.max_cpu_time_us > 0 &&
        ru->cpu_time_used_us >= ru->quota.max_cpu_time_us) return false;
    if (ru->quota.max_memory_bytes > 0 &&
        __atomic_load_n(&ru->allocated_bytes, __ATOMIC_ACQUIRE) >=
            ru->quota.max_memory_bytes) return false;
    return true;
}

/* ══════════════════════════════════════════════════════════ */
/* Scheduler Internal                                         */
/* ══════════════════════════════════════════════════════════ */

#define SCHED_MAX_TASKS 128
#define SCHED_MAX_TRIGGER_TOPICS 8
#define SCHED_MAX_SUBSCRIBED_TOPICS 64

typedef struct {
    TaskBase*       task;
    char            name[64];
    int             id;
    SchedulerDriveMode drive_mode;
    LatencyTracker  latency;
    RateControl     rate_control;
    ResourceUsage   resource;
    SchedulerTaskStats runtime_stats;
    atomic_bool     active;
    atomic_bool     executing;           /**< 执行中 claim（防同 task 多 worker） */
    bool            shed_next_low_dispatch;
    bool            quota_denied_latched; /**< quota 拒绝只计一次/ episode */
    uint64_t        last_reported_overruns;

    /* Choreo mode: pending/wake_epoch protected by trigger_mutex;
     * writers also hold scheduler mutex except choreo_wait consume
     * (OBSERVE entries only, never worker-dispatched). */
    char            trigger_topics[SCHED_MAX_TRIGGER_TOPICS][64];
    int             trigger_topic_count;
    bool            choreo_triggered;
    uint64_t        wake_epoch;
    int             waiter_count;        /**< under sched mutex; destroy drains */
    pthread_cond_t  trigger_cv;
    pthread_mutex_t trigger_mutex;
    ChoreoStats     choreo_stats;
} SchedTaskEntry;

typedef enum {
    SCHED_LC_STOPPED = 0,
    SCHED_LC_STARTING,
    SCHED_LC_RUNNING,
    SCHED_LC_STOPPING
} SchedulerLifecycle;

struct Scheduler {
    SchedulerConfig  config;
    SchedTaskEntry   entries[SCHED_MAX_TASKS];
    int              entry_count;
    pthread_mutex_t  mutex;
    atomic_bool      running;
    atomic_bool      destroying;          /**< destroy claim in flight (R4: all entries check) */
    atomic_bool      destroy_sealed;      /**< entries collected; terminal, destroy-retry only */
    int              destroy_inflight;    /**< under lifecycle_mutex; threads inside destroy */
    int              api_inflight;        /**< under lifecycle_mutex; threads inside any public API (R5 pre-free handshake) */
    bool             destroy_done;        /**< under lifecycle_mutex; winner finished, pre-free */
    pthread_t        destroy_owner;       /**< under lifecycle_mutex */
    bool             destroy_owner_valid; /**< under lifecycle_mutex */
    int              total_waiters;       /**< under mutex; choreo_wait in flight */
    pthread_cond_t   destroy_cv;          /**< under mutex; waiter drain */
    SchedulerLifecycle lifecycle_state;   /**< under lifecycle_mutex */
    pthread_mutex_t  lifecycle_mutex;
    pthread_cond_t   lifecycle_cv;
    pthread_t        lifecycle_owner;
    bool             lifecycle_owner_valid;
    bool             stop_workers_joined; /**< under lifecycle_mutex */
    pthread_t*       workers;
    uint32_t         worker_count;
    pthread_mutex_t  worker_mutex;
    pthread_cond_t   worker_cv;
    bool             workers_claimed;     /**< run_loop slot, worker_mutex */
    bool             workers_creating;
    bool             workers_joining;
    pthread_t        monitor_thread;
    bool             monitor_active;      /**< under lifecycle_mutex */
    bool             monitor_joinable;    /**< under lifecycle_mutex; destroy joins it */
    atomic_uint      monitor_epoch;
    pthread_mutex_t  monitor_mutex;
    pthread_cond_t   monitor_cv;
    MessageBus*      choreo_bus;          /**< under mutex; must outlive triggers */
    pthread_mutex_t  choreo_sub_mutex;    /**< serializes set_choreo_bus/ensure whole operation */
    char             subscribed_topics[SCHED_MAX_SUBSCRIBED_TOPICS][64];
    int              subscribed_topic_count; /**< under mutex */
};

static TaskPriority entry_priority(const SchedTaskEntry* entry) {
    if (!entry || !entry->task) return TASK_PRIORITY_NORMAL;
    TaskPriority priority = entry->task->config.priority;
    return priority >= TASK_PRIORITY_LOW && priority <= TASK_PRIORITY_CRITICAL
        ? priority : TASK_PRIORITY_NORMAL;
}

/* Peek only (authoritative claim is task_dispatch_claim under the
 * task lifecycle mutex): terminal/stopping/unknown/no-execute tasks
 * are never dispatched and consume no quota/shed/rate. */
static bool entry_dispatchable_peek(SchedTaskEntry* entry) {
    if (!entry->task || !task_abi_valid(entry->task) ||
        !entry->task->vtable || !entry->task->vtable->execute)
        return false;
    TaskState state = task_get_state(entry->task);
    if (state != TASK_STATE_INITIALIZED && state != TASK_STATE_RUNNING)
        return false;
    return !task_should_stop(entry->task);
}

/* OBSERVE wake gate: own thread must actually be RUNNING, otherwise
 * the trigger would sit pending and fire stale after a later start. */
static bool entry_wakeable_peek(SchedTaskEntry* entry) {
    if (!entry->task || !task_abi_valid(entry->task)) return false;
    return task_get_state(entry->task) == TASK_STATE_RUNNING &&
           !task_should_stop(entry->task);
}

/* sched->mutex must be held.  count_execution=false when the worker
 * already reserved quota execution_count at dispatch time. */
static void record_execution_locked(SchedTaskEntry* entry, uint64_t elapsed_us,
                                    bool count_execution) {
    SchedulerTaskStats* stats = &entry->runtime_stats;
    stats->dispatch_count++;
    stats->total_execution_us += elapsed_us;
    stats->last_execution_us = elapsed_us;
    if (elapsed_us > stats->max_execution_us)
        stats->max_execution_us = elapsed_us;

    if (count_execution) entry->resource.execution_count++;
    entry->resource.cpu_time_used_us += elapsed_us;

    if (stats->execution_budget_us > 0 &&
        elapsed_us > stats->execution_budget_us) {
        stats->budget_overrun_count++;
        if (entry_priority(entry) == TASK_PRIORITY_LOW)
            entry->shed_next_low_dispatch = true;
    }
}

/* sched->mutex must be held. */
static bool consume_low_priority_shed_locked(SchedTaskEntry* entry) {
    if (!entry->shed_next_low_dispatch ||
        entry_priority(entry) != TASK_PRIORITY_LOW)
        return false;
    entry->shed_next_low_dispatch = false;
    entry->runtime_stats.shed_count++;
    return true;
}

static bool entry_has_topic(const SchedTaskEntry* entry, const char* topic) {
    for (int i = 0; i < entry->trigger_topic_count; i++)
        if (strcmp(entry->trigger_topics[i], topic) == 0) return true;
    return false;
}

/* Clear pending + epoch++ + broadcast all waiters.  Caller may hold
 * sched->mutex (lock order sched > trigger). */
static void entry_wake_all(SchedTaskEntry* entry, bool clear_pending) {
    pthread_mutex_lock(&entry->trigger_mutex);
    if (clear_pending) entry->choreo_triggered = false;
    entry->wake_epoch++;
    pthread_cond_broadcast(&entry->trigger_cv);
    pthread_mutex_unlock(&entry->trigger_mutex);
}

/* Exactly one caller owns a worker join/free sequence.  A worker
 * stopping its own scheduler joins everyone except itself and
 * reports incomplete; the run_loop caller completes the join. */
static bool scheduler_join_workers(Scheduler* sched) {
    pthread_mutex_lock(&sched->worker_mutex);
    while (sched->workers_creating || sched->workers_joining) {
        /* R4: a worker stopping/destroying its own scheduler must
         * not wait here: the run_loop caller is joining us, so
         * waiting for its join to finish deadlocks.  Report
         * incomplete; run_loop (or a later external stop/destroy)
         * completes the join. */
        bool self_is_worker = false;
        for (uint32_t i = 0; i < sched->worker_count; i++)
            if (sched->workers &&
                pthread_equal(pthread_self(), sched->workers[i]))
                self_is_worker = true;
        if (self_is_worker) {
            pthread_mutex_unlock(&sched->worker_mutex);
            return false;
        }
        pthread_cond_wait(&sched->worker_cv, &sched->worker_mutex);
    }
    if (!sched->workers) {
        pthread_mutex_unlock(&sched->worker_mutex);
        return true;
    }
    sched->workers_joining = true;
    pthread_t* workers = sched->workers;
    uint32_t worker_count = sched->worker_count;
    pthread_mutex_unlock(&sched->worker_mutex);

    bool self_in_workers = false;
    for (uint32_t i = 0; i < worker_count; i++) {
        if (pthread_equal(pthread_self(), workers[i]))
            self_in_workers = true;
        else
            pthread_join(workers[i], NULL);
    }

    pthread_mutex_lock(&sched->worker_mutex);
    bool complete = !self_in_workers;
    if (complete) {
        if (sched->workers == workers) {
            sched->workers = NULL;
            sched->worker_count = 0;
        }
        free(workers);
    }
    sched->workers_joining = false;
    pthread_cond_broadcast(&sched->worker_cv);
    pthread_mutex_unlock(&sched->worker_mutex);
    return complete;
}

/* Complete a STOPPING transition once workers+monitor are done. */
static void scheduler_finalize_stop(Scheduler* sched) {
    pthread_mutex_lock(&sched->lifecycle_mutex);
    if (sched->lifecycle_state == SCHED_LC_STOPPING &&
        sched->stop_workers_joined && !sched->monitor_active) {
        sched->lifecycle_state = SCHED_LC_STOPPED;
        sched->lifecycle_owner_valid = false;
        pthread_cond_broadcast(&sched->lifecycle_cv);
    }
    pthread_mutex_unlock(&sched->lifecycle_mutex);
}

/* R4: destroying/sealed gate for every public entry.  Atomic so
 * mutex-domain entries (choreo_wait/set_X) check it under
 * sched->mutex, atomic with destroy's seal under the same mutex;
 * register/unregister additionally hold lifecycle_mutex across
 * publish/rollback so destroy claim cannot interleave. */
static bool sched_destroying(Scheduler* sched) {
    return atomic_load(&sched->destroying) ||
           atomic_load(&sched->destroy_sealed);
}

/* R5: -3 terminal is bound to sealed only.  destroying without
 * sealed is an attempt whose outcome is undecided (worker
 * self-destroy / DISPATCH in flight fail and release the claim,
 * scheduler stays usable); issuing -3 then would permanently
 * detach OBSERVE wait loops from a scheduler that revives. */
static bool sched_sealed(Scheduler* sched) {
    return atomic_load(&sched->destroy_sealed);
}

/* R5: every public entry counts itself in api_inflight for its
 * whole call.  Destroy's pre-free handshake waits until only
 * destroy callers remain (api_inflight == destroy_inflight), so
 * a start/stop blocked on lifecycle_cv, a long-lived run_loop,
 * or a check-then-act getter that already entered can never
 * wake up / act on freed memory.  A call that has not yet
 * entered when destruction completes is a dangling-pointer call
 * after destroy, outside any in-object gate's power. */
static void sched_api_enter(Scheduler* sched) {
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->api_inflight++;
    pthread_mutex_unlock(&sched->lifecycle_mutex);
}

static void sched_api_leave(Scheduler* sched) {
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->api_inflight--;
    pthread_cond_broadcast(&sched->lifecycle_cv);
    pthread_mutex_unlock(&sched->lifecycle_mutex);
}

/* Release the destroy claim after a failed attempt (scheduler
 * still alive; sealed stays sealed).  Double-destroy waiters
 * wake and one takes over the retry. */
static void destroy_claim_release(Scheduler* sched) {
    pthread_mutex_lock(&sched->lifecycle_mutex);
    atomic_store(&sched->destroying, false);
    sched->destroy_owner_valid = false;
    sched->destroy_inflight--;
    pthread_cond_broadcast(&sched->lifecycle_cv);
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    /* R5: wake choreo waiters parked on the destroy outcome.
     * Broadcast every entry (active or not: a waiter whose entry
     * was unregistered just before the claim is parked too) while
     * holding each trigger_mutex, so no wakeup is missed between
     * the waiter's destroying check and its cond_wait.  They
     * recheck: sealed -> -3, claim released -> -2 (stop already
     * happened) and the wait loop may retry after a restart. */
    pthread_mutex_lock(&sched->mutex);
    for (int i = 0; i < sched->entry_count; i++) {
        pthread_mutex_lock(&sched->entries[i].trigger_mutex);
        pthread_cond_broadcast(&sched->entries[i].trigger_cv);
        pthread_mutex_unlock(&sched->entries[i].trigger_mutex);
    }
    pthread_mutex_unlock(&sched->mutex);
}

/* Is the caller one of this scheduler's worker threads?  Such a
 * caller must never wait inside destroy: the winner (or
 * run_loop) is joining it. */
static bool sched_self_is_worker(Scheduler* sched) {
    bool self = false;
    pthread_mutex_lock(&sched->worker_mutex);
    for (uint32_t i = 0; i < sched->worker_count; i++)
        if (sched->workers &&
            pthread_equal(pthread_self(), sched->workers[i]))
            self = true;
    pthread_mutex_unlock(&sched->worker_mutex);
    return self;
}

Scheduler* scheduler_create(const SchedulerConfig* config) {
    Scheduler* s = (Scheduler*)calloc(1, sizeof(Scheduler));
    if (!s) return NULL;

    if (config) s->config = *config;
    else s->config = (SchedulerConfig)SCHEDULER_CONFIG_DEFAULT;

    if (s->config.worker_thread_count == 0) {
        long nprocs = sysconf(_SC_NPROCESSORS_ONLN);
        s->config.worker_thread_count = (uint32_t)(nprocs > 0 ? nprocs : 4);
    }

    pthread_mutex_init(&s->mutex, NULL);
    pthread_mutex_init(&s->lifecycle_mutex, NULL);
    pthread_cond_init(&s->lifecycle_cv, NULL);
    pthread_mutex_init(&s->worker_mutex, NULL);
    pthread_cond_init(&s->worker_cv, NULL);
    pthread_mutex_init(&s->monitor_mutex, NULL);
    pthread_cond_init(&s->monitor_cv, NULL);
    pthread_cond_init(&s->destroy_cv, NULL);
    pthread_mutex_init(&s->choreo_sub_mutex, NULL);
    atomic_init(&s->running, false);
    atomic_init(&s->destroying, false);
    atomic_init(&s->destroy_sealed, false);
    atomic_init(&s->monitor_epoch, 0);
    s->lifecycle_state = SCHED_LC_STOPPED;
    return s;
}

static bool scheduler_destroy_impl(Scheduler* sched) {
    if (!sched) return false;
    /* R4: single destroy claim, but a concurrent second destroy
     * no longer returns silently while destruction is still in
     * flight: the loser waits for the winner, and if the
     * winner's attempt fails (e.g. destroy from a worker thread
     * cannot join itself) a waiter takes over the retry.  Each
     * caller attempts at most once; a caller returns only when
     * the scheduler is destroyed or its own attempt failed
     * loudly (leak, retry by a later external destroy). */
    bool attempted = false;
    bool self_is_worker = sched_self_is_worker(sched);
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->destroy_inflight++;
    for (;;) {
        if (sched->destroy_done) {
            sched->destroy_inflight--;
            pthread_cond_broadcast(&sched->lifecycle_cv);
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return false;  /* winner finished; free waited for us */
        }
        if (!atomic_load(&sched->destroying)) {
            if (attempted) {
                sched->destroy_inflight--;
                pthread_cond_broadcast(&sched->lifecycle_cv);
                pthread_mutex_unlock(&sched->lifecycle_mutex);
                return false;  /* own attempt already failed loudly */
            }
            atomic_store(&sched->destroying, true);
            sched->destroy_owner = pthread_self();
            sched->destroy_owner_valid = true;
            attempted = true;
            break;
        }
        if (sched->destroy_owner_valid &&
            pthread_equal(pthread_self(), sched->destroy_owner)) {
            sched->destroy_inflight--;
            pthread_cond_broadcast(&sched->lifecycle_cv);
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            fprintf(stderr, "[scheduler] recursive destroy refused\n");
            return false;
        }
        if (self_is_worker ||
            (sched->monitor_joinable &&
             pthread_equal(pthread_self(), sched->monitor_thread))) {
            /* The winner is joining this thread; waiting here
             * would deadlock the destruction.  Refuse loudly and
             * let execute return so the join can complete. */
            sched->destroy_inflight--;
            pthread_cond_broadcast(&sched->lifecycle_cv);
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            fprintf(stderr, "[scheduler] destroy from own "
                    "worker/monitor during destroy refused\n");
            return false;
        }
        pthread_cond_wait(&sched->lifecycle_cv, &sched->lifecycle_mutex);
    }
    pthread_mutex_unlock(&sched->lifecycle_mutex);

    scheduler_stop(sched);

    pthread_mutex_lock(&sched->lifecycle_mutex);
    bool stopped = sched->lifecycle_state == SCHED_LC_STOPPED;
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    if (!stopped) {
        /* Destroy from a worker/monitor thread cannot join itself;
         * leak loudly instead of freeing under live threads.
         * Claim released so a waiter / later external destroy
         * retries; scheduler stays usable meanwhile. */
        fprintf(stderr, "[scheduler] destroy while shutdown incomplete "
                "(called from own thread?), refusing to free\n");
        destroy_claim_release(sched);
        return false;
    }
    scheduler_join_workers(sched);
    /* Join the monitor thread itself (not just monitor_active):
     * a self-stopped monitor clears active inside finalize and
     * may still be in its return path. */
    pthread_mutex_lock(&sched->lifecycle_mutex);
    bool join_monitor = sched->monitor_joinable &&
        !pthread_equal(pthread_self(), sched->monitor_thread);
    pthread_t monitor_thread = sched->monitor_thread;
    if (join_monitor) sched->monitor_joinable = false;
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    if (join_monitor) pthread_join(monitor_thread, NULL);

    /* DISPATCH execute must be quiescent before ownership release
     * (workers joined above, so this is a belt-and-braces check);
     * OBSERVE tasks may still run their own thread: releasing
     * ownership is a detach, and the task-side execute lease
     * blocks any DISPATCH claim until that thread ends.  The
     * in-flight waiter gets choreo_wait -3 (terminal), so a
     * detached wait loop exits instead of retrying a freed
     * scheduler. */
    pthread_mutex_lock(&sched->mutex);
    if (!atomic_load(&sched->destroy_sealed)) {
        for (int i = 0; i < sched->entry_count; i++) {
            SchedTaskEntry* e = &sched->entries[i];
            if (atomic_load(&e->active) &&
                e->drive_mode == SCHEDULER_DRIVE_DISPATCH &&
                (atomic_load(&e->executing) ||
                 (e->task && task_execute_busy(e->task)))) {
                pthread_mutex_unlock(&sched->mutex);
                fprintf(stderr, "[scheduler] destroy refused: DISPATCH "
                        "task '%s' execute still in flight\n", e->name);
                destroy_claim_release(sched);
                return false;
            }
        }
    }
    /* Seal under sched->mutex: from here choreo_wait registers
     * no new waiter (-3) and every other entry refuses, so the
     * waiter drain below cannot be raced by a late arrival.
     * Collect every entry task (active or not) so a retry after
     * a failed drive release re-attempts the release instead of
     * freeing with owner_ref dangling. */
    atomic_store(&sched->destroy_sealed, true);
    TaskBase* tasks[SCHED_MAX_TASKS];
    int task_count = 0;
    for (int i = 0; i < sched->entry_count; i++) {
        SchedTaskEntry* e = &sched->entries[i];
        if (atomic_load(&e->active))
            atomic_store(&e->active, false);
        /* Wake every entry, active or not: a waiter parked on
         * the destroy outcome whose entry was unregistered just
         * before the claim must still observe sealed -> -3, or
         * the drain below deadlocks against it. */
        entry_wake_all(e, true);
        if (e->task) {
            bool seen = false;
            for (int k = 0; k < task_count; k++)
                if (tasks[k] == e->task) seen = true;
            if (!seen) tasks[task_count++] = e->task;
        }
    }
    int entry_count = sched->entry_count;
    /* Drain in-flight choreo waiters before destroying the
     * trigger cond/mutex they are blocked on / waking through. */
    while (sched->total_waiters > 0)
        pthread_cond_wait(&sched->destroy_cv, &sched->mutex);
    pthread_mutex_unlock(&sched->mutex);
    bool release_failed = false;
    for (int i = 0; i < task_count; i++) {
        int rc = task_drive_release(tasks[i], sched);
        if (rc != 0) {
            release_failed = true;
            fprintf(stderr, "[scheduler] destroy: drive release "
                    "refused rc=%d (ownership retained)\n", rc);
        }
    }
    if (release_failed) {
        /* Sealed and terminal: entries inactive, waiters drained,
         * but freeing would dangle owner_ref.  Leak loudly;
         * only a destroy retry (which re-attempts the release)
         * is allowed from here, start/register stay refused. */
        fprintf(stderr, "[scheduler] destroy sealed but drive "
                "release failed; leaking, retry destroy\n");
        destroy_claim_release(sched);
        return false;
    }
    for (int i = 0; i < entry_count; i++) {
        pthread_cond_destroy(&sched->entries[i].trigger_cv);
        pthread_mutex_destroy(&sched->entries[i].trigger_mutex);
    }

    /* Pre-free handshake (R5): wait until only destroy callers
     * remain inside the object.  Double-destroy losers observe
     * destroy_done and leave; start/stop waiters on lifecycle_cv,
     * a long-lived run_loop, choreo waiters and check-then-act
     * getters are all counted in api_inflight for their whole
     * call, so none of them can wake up / act after free. */
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->destroy_done = true;
    pthread_cond_broadcast(&sched->lifecycle_cv);
    /* Both clauses: a double-destroy loser counts in both
     * tallies, so api==destroy alone would free while the
     * loser still waits on lifecycle_cv (TSAN-caught). */
    while (sched->api_inflight > sched->destroy_inflight ||
           sched->destroy_inflight > 1)
        pthread_cond_wait(&sched->lifecycle_cv, &sched->lifecycle_mutex);
    /* Winner leaves the counts here, before free: the wrapper
     * must not api_leave on freed memory (returns true). */
    sched->api_inflight--;
    sched->destroy_inflight--;
    pthread_mutex_unlock(&sched->lifecycle_mutex);

    pthread_mutex_destroy(&sched->mutex);
    pthread_mutex_destroy(&sched->lifecycle_mutex);
    pthread_cond_destroy(&sched->lifecycle_cv);
    pthread_mutex_destroy(&sched->worker_mutex);
    pthread_cond_destroy(&sched->worker_cv);
    pthread_mutex_destroy(&sched->monitor_mutex);
    pthread_cond_destroy(&sched->monitor_cv);
    pthread_cond_destroy(&sched->destroy_cv);
    pthread_mutex_destroy(&sched->choreo_sub_mutex);
    free(sched);
    return true;
}

/* ── 调度器监控线程 ────────────────────────────────────────── */

typedef struct {
    Scheduler* sched;
    uint64_t   period_us;
    unsigned   epoch;
} SchedMonitorArgs;

static void* scheduler_monitor_fn(void* arg) {
    SchedMonitorArgs* ma = (SchedMonitorArgs*)arg;
    Scheduler* sched = ma->sched;
    uint64_t period_us = ma->period_us;
    unsigned epoch = ma->epoch;
    free(ma);

    flow_pal_thread_set_current_name("sched-mon");

    while (atomic_load(&sched->running) &&
           atomic_load(&sched->monitor_epoch) == epoch) {
        struct timespec ts;
        flow_pal_clock_gettime_realtime(&ts);
        uint64_t ns = (uint64_t)ts.tv_nsec + period_us * 1000ULL;
        ts.tv_sec  += (time_t)(ns / 1000000000ULL);
        ts.tv_nsec  = (long)(ns % 1000000000ULL);

        pthread_mutex_lock(&sched->monitor_mutex);
        int rc = 0;
        while (atomic_load(&sched->running) &&
               atomic_load(&sched->monitor_epoch) == epoch && rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&sched->monitor_cv, &sched->monitor_mutex, &ts);
        pthread_mutex_unlock(&sched->monitor_mutex);
        if (!atomic_load(&sched->running) ||
            atomic_load(&sched->monitor_epoch) != epoch) break;

        pthread_mutex_lock(&sched->mutex);
        for (int i = 0; i < sched->entry_count; i++) {
            SchedTaskEntry* e = &sched->entries[i];
            if (!atomic_load(&e->active)) continue;
            LatencyStats ls = latency_tracker_stats(&e->latency);
            if (ls.avg_us > 50000ULL) {
                printf("[scheduler] WARN: %s avg_latency=%luus p99=%luus samples=%lu\n",
                       e->name, (unsigned long)ls.avg_us,
                       (unsigned long)ls.p99_us, (unsigned long)ls.sample_count);
            }
            if (e->runtime_stats.budget_overrun_count != e->last_reported_overruns) {
                printf("[scheduler] OVERLOAD: %s budget=%luus overruns=%lu "
                       "last=%luus max=%luus shed=%lu\n",
                       e->name,
                       (unsigned long)e->runtime_stats.execution_budget_us,
                       (unsigned long)e->runtime_stats.budget_overrun_count,
                       (unsigned long)e->runtime_stats.last_execution_us,
                       (unsigned long)e->runtime_stats.max_execution_us,
                       (unsigned long)e->runtime_stats.shed_count);
                e->last_reported_overruns = e->runtime_stats.budget_overrun_count;
            }
        }
        pthread_mutex_unlock(&sched->mutex);
    }
    /* R3/R4: monitor_active is cleared only here, by the monitor
     * thread itself on exit; destroy additionally joins the
     * monitor thread (monitor_joinable) before freeing, so the
     * return path below never races free. */
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->monitor_active = false;
    pthread_cond_broadcast(&sched->lifecycle_cv);
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    scheduler_finalize_stop(sched);
    return NULL;
}

static int scheduler_start_impl(Scheduler* sched) {
    if (!sched) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&sched->lifecycle_mutex);
    for (;;) {
        if (sched_destroying(sched)) {
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return ERR_BUSY;  /* R4: never revive a destroying sched */
        }
        if (sched->lifecycle_state == SCHED_LC_RUNNING) {
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return 0;  /* idempotent: shared by managed nodes */
        }
        if (sched->lifecycle_state == SCHED_LC_STOPPED) break;
        if (sched->lifecycle_owner_valid &&
            pthread_equal(pthread_self(), sched->lifecycle_owner)) {
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return ERR_BUSY;  /* re-entrant start during own transition */
        }
        pthread_cond_wait(&sched->lifecycle_cv, &sched->lifecycle_mutex);
    }
    sched->lifecycle_state = SCHED_LC_STARTING;
    sched->lifecycle_owner = pthread_self();
    sched->lifecycle_owner_valid = true;
    sched->stop_workers_joined = false;
    atomic_store(&sched->running, true);
    unsigned epoch = atomic_fetch_add(&sched->monitor_epoch, 1) + 1;
    pthread_mutex_unlock(&sched->lifecycle_mutex);

    SchedMonitorArgs* ma = (SchedMonitorArgs*)malloc(sizeof(SchedMonitorArgs));
    pthread_t monitor_thread;
    bool created = false;
    if (ma) {
        ma->sched = sched;
        ma->period_us = 5000000ULL;
        ma->epoch = epoch;
        created = pthread_create(&monitor_thread, NULL,
                                 scheduler_monitor_fn, ma) == 0;
        if (!created) free(ma);
    }
    if (!created) {
        pthread_mutex_lock(&sched->lifecycle_mutex);
        atomic_store(&sched->running, false);
        sched->lifecycle_state = SCHED_LC_STOPPED;
        sched->lifecycle_owner_valid = false;
        pthread_cond_broadcast(&sched->lifecycle_cv);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return ERR_INTERNAL;
    }

    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->monitor_thread = monitor_thread;
    sched->monitor_active = true;
    sched->monitor_joinable = true;
    sched->lifecycle_state = SCHED_LC_RUNNING;
    sched->lifecycle_owner_valid = false;
    pthread_cond_broadcast(&sched->lifecycle_cv);
    pthread_mutex_unlock(&sched->lifecycle_mutex);

    pthread_mutex_lock(&sched->mutex);
    int entry_count = sched->entry_count;
    pthread_mutex_unlock(&sched->mutex);
    printf("[scheduler] Started with %d tasks, %u worker threads (mode=%s)\n",
           entry_count, sched->config.worker_thread_count,
           sched->config.mode == SCHEDULER_MODE_CHOREO ? "CHOREO" : "CLASSIC");
    return 0;
}

static void scheduler_stop_impl(Scheduler* sched) {
    if (!sched) return;

    pthread_mutex_lock(&sched->lifecycle_mutex);
    for (;;) {
        if (sched->lifecycle_state == SCHED_LC_STOPPED) {
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return;
        }
        if (sched->lifecycle_state == SCHED_LC_RUNNING) break;
        if (sched->lifecycle_state == SCHED_LC_STOPPING &&
            sched->lifecycle_owner_valid &&
            pthread_equal(pthread_self(), sched->lifecycle_owner)) {
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            return;  /* own stop already in progress */
        }
        /* STARTING or another thread's STOPPING: wait it out. */
        pthread_cond_wait(&sched->lifecycle_cv, &sched->lifecycle_mutex);
    }
    sched->lifecycle_state = SCHED_LC_STOPPING;
    sched->lifecycle_owner = pthread_self();
    sched->lifecycle_owner_valid = true;
    sched->stop_workers_joined = false;
    atomic_store(&sched->running, false);
    pthread_t monitor_thread = sched->monitor_thread;
    bool monitor_active = sched->monitor_active;
    pthread_mutex_unlock(&sched->lifecycle_mutex);

    pthread_mutex_lock(&sched->monitor_mutex);
    pthread_cond_broadcast(&sched->monitor_cv);
    pthread_mutex_unlock(&sched->monitor_mutex);

    /* Wake all choreo waiters and clear pending triggers: no stale
     * wakeup may survive into the next start.  Entries stay
     * registered so a later start/run_loop resumes them. */
    pthread_mutex_lock(&sched->mutex);
    for (int i = 0; i < sched->entry_count; i++) {
        SchedTaskEntry* e = &sched->entries[i];
        if (atomic_load(&e->active)) entry_wake_all(e, true);
    }
    pthread_mutex_unlock(&sched->mutex);

    if (monitor_active && !pthread_equal(pthread_self(), monitor_thread)) {
        pthread_join(monitor_thread, NULL);
        /* Join guarantees exit; monitor_active was cleared by the
         * monitor thread itself before returning. */
        pthread_mutex_lock(&sched->lifecycle_mutex);
        sched->monitor_joinable = false;
        pthread_mutex_unlock(&sched->lifecycle_mutex);
    }
    /* Self-stop from the monitor thread: monitor_active stays
     * true until the monitor loop exits and clears it, so
     * finalize (and any destroy) waits for real thread exit. */

    bool workers_joined = scheduler_join_workers(sched);
    pthread_mutex_lock(&sched->lifecycle_mutex);
    sched->stop_workers_joined = workers_joined;
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    scheduler_finalize_stop(sched);
    printf("[scheduler] Stopped\n");
}

/* ── Worker thread: CLASSIC/CHOREO dispatch ───────────────── */

typedef struct {
    Scheduler* sched;
    uint32_t   worker_id;
} WorkerArgs;

static void* scheduler_worker_fn(void* arg) {
    WorkerArgs* wa = (WorkerArgs*)arg;
    Scheduler* sched = wa->sched;
    uint32_t wid = wa->worker_id;
    free(wa);

    char tname[16];
    snprintf(tname, sizeof(tname), "sched-w%d", wid);
    flow_pal_thread_set_current_name(tname);

    pthread_mutex_lock(&sched->mutex);
    int start_idx = sched->entry_count > 0
        ? (int)(wid % (uint32_t)sched->entry_count) : 0;
    pthread_mutex_unlock(&sched->mutex);

    while (atomic_load(&sched->running)) {
        bool any_ran = false;

        pthread_mutex_lock(&sched->mutex);
        int n = sched->entry_count;
        for (int priority = TASK_PRIORITY_CRITICAL;
             priority >= TASK_PRIORITY_LOW && atomic_load(&sched->running);
             priority--) {
            for (int j = 0; j < n && atomic_load(&sched->running); j++) {
                int idx = (start_idx + j) % n;
                SchedTaskEntry* e = &sched->entries[idx];

                if (!atomic_load(&e->active) ||
                    e->drive_mode != SCHEDULER_DRIVE_DISPATCH ||
                    entry_priority(e) != (TaskPriority)priority)
                    continue;
                if (sched->config.mode == SCHEDULER_MODE_CHOREO) {
                    pthread_mutex_lock(&e->trigger_mutex);
                    bool pending = e->choreo_triggered;
                    pthread_mutex_unlock(&e->trigger_mutex);
                    if (!pending) continue;
                }
                /* Peek gates consume nothing. */
                if (!entry_dispatchable_peek(e)) continue;
                if (!resource_usage_check(&e->resource)) {
                    if (!e->quota_denied_latched) {
                        e->runtime_stats.quota_denied_count++;
                        e->quota_denied_latched = true;
                    }
                    continue;
                }
                e->quota_denied_latched = false;
                if (!rate_control_ready(&e->rate_control)) continue;

                bool expected = false;
                if (!atomic_compare_exchange_strong(&e->executing,
                                                    &expected, true))
                    continue;
                TaskBase* task = e->task;
                pthread_mutex_unlock(&sched->mutex);

                /* Authoritative claim: lease + state, atomic vs stop.
                 * Nothing has been consumed yet if this fails. */
                if (task_dispatch_claim(task, sched) != 0) {
                    pthread_mutex_lock(&sched->mutex);
                    atomic_store(&e->executing, false);
                    continue;
                }

                /* Consume gates only now, in order rate -> shed ->
                 * quota reserve.  A denial releases the lease and
                 * burns nothing beyond the gate that denied. */
                pthread_mutex_lock(&sched->mutex);
                bool gate_denied = false;
                if (!atomic_load(&e->active) ||
                    !atomic_load(&sched->running)) {
                    gate_denied = true;
                } else if (!rate_control_acquire(&e->rate_control)) {
                    gate_denied = true;  /* choreo pending retained */
                } else if (consume_low_priority_shed_locked(e)) {
                    if (sched->config.mode == SCHEDULER_MODE_CHOREO) {
                        pthread_mutex_lock(&e->trigger_mutex);
                        e->choreo_triggered = false;
                        e->choreo_stats.triggers_missed++;
                        pthread_mutex_unlock(&e->trigger_mutex);
                    }
                    gate_denied = true;
                } else if (!resource_usage_check(&e->resource)) {
                    e->runtime_stats.quota_denied_count++;
                    if (sched->config.mode == SCHEDULER_MODE_CHOREO) {
                        pthread_mutex_lock(&e->trigger_mutex);
                        e->choreo_triggered = false;
                        e->choreo_stats.triggers_missed++;
                        pthread_mutex_unlock(&e->trigger_mutex);
                    }
                    gate_denied = true;
                }
                if (gate_denied) {
                    pthread_mutex_unlock(&sched->mutex);
                    task_dispatch_release(task, 0, false);
                    pthread_mutex_lock(&sched->mutex);
                    atomic_store(&e->executing, false);
                    continue;
                }
                e->resource.execution_count++;  /* quota reserve */
                if (sched->config.mode == SCHEDULER_MODE_CHOREO) {
                    pthread_mutex_lock(&e->trigger_mutex);
                    e->choreo_triggered = false;
                    pthread_mutex_unlock(&e->trigger_mutex);
                }
                LatencyTracker* lt = &e->latency;
                pthread_mutex_unlock(&sched->mutex);

                if (task_ensure_initialized(task) != 0) {
                    /* Refund quota reserve; initialize failure already
                     * landed ERROR inside ensure. */
                    pthread_mutex_lock(&sched->mutex);
                    if (e->resource.execution_count > 0)
                        e->resource.execution_count--;
                    pthread_mutex_unlock(&sched->mutex);
                    task_dispatch_release(task, 0, false);
                    pthread_mutex_lock(&sched->mutex);
                    atomic_store(&e->executing, false);
                    continue;
                }
                if (task_get_state(task) == TASK_STATE_STOPPING ||
                    task_should_stop(task)) {
                    /* Stop raced in after claim: do not execute,
                     * release lands STOPPED (+cleanup). */
                    pthread_mutex_lock(&sched->mutex);
                    if (e->resource.execution_count > 0)
                        e->resource.execution_count--;
                    pthread_mutex_unlock(&sched->mutex);
                    task_dispatch_release(task, 0, false);
                    pthread_mutex_lock(&sched->mutex);
                    atomic_store(&e->executing, false);
                    continue;
                }

                uint64_t t0 = clock_now_monotonic_wall_us();
                int exec_ret = task->vtable->execute(task);
                uint64_t dt = clock_now_monotonic_wall_us() - t0;
                any_ran = true;

                task_dispatch_release(task, exec_ret, true);

                pthread_mutex_lock(&sched->mutex);
                latency_tracker_record(lt, dt);
                record_execution_locked(e, dt, false);
                atomic_store(&e->executing, false);
            }
        }
        pthread_mutex_unlock(&sched->mutex);
        if (n > 0) start_idx = (start_idx + 1) % n;
        if (!any_ran) flow_pal_sleep_us(1000);
    }
    return NULL;
}

static int scheduler_run_loop_impl(Scheduler* sched) {
    if (!sched) return ERR_INVALID_PARAM;

    /* R5: destroying check and workers claim under the same
     * worker_mutex hold (no check-then-act window); the whole
     * call is api_inflight-counted, so a destroy that claims
     * after us stops/joins and its pre-free handshake waits for
     * this run_loop to leave before freeing. */
    pthread_mutex_lock(&sched->worker_mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->worker_mutex);
        return ERR_BUSY;
    }
    if (sched->workers_claimed || sched->workers_creating ||
        sched->workers_joining || sched->workers) {
        pthread_mutex_unlock(&sched->worker_mutex);
        return ERR_BUSY;
    }
    sched->workers_claimed = true;
    pthread_mutex_unlock(&sched->worker_mutex);

    pthread_mutex_lock(&sched->mutex);
    int entry_count = sched->entry_count;
    pthread_mutex_unlock(&sched->mutex);
    if (entry_count == 0) {
        pthread_mutex_lock(&sched->worker_mutex);
        sched->workers_claimed = false;
        pthread_cond_broadcast(&sched->worker_cv);
        pthread_mutex_unlock(&sched->worker_mutex);
        fprintf(stderr, "[scheduler] run_loop with no tasks registered\n");
        return ERR_NOT_FOUND;
    }

    int rc = scheduler_start(sched);
    if (rc != 0) {
        pthread_mutex_lock(&sched->worker_mutex);
        sched->workers_claimed = false;
        pthread_cond_broadcast(&sched->worker_cv);
        pthread_mutex_unlock(&sched->worker_mutex);
        return rc;
    }

    uint32_t nw = sched->config.worker_thread_count;
    if (nw == 0) nw = 1;
    if (nw > (uint32_t)entry_count) nw = (uint32_t)entry_count;

    pthread_t* workers = (pthread_t*)calloc(nw, sizeof(pthread_t));
    if (!workers) {
        scheduler_stop(sched);
        pthread_mutex_lock(&sched->worker_mutex);
        sched->workers_claimed = false;
        pthread_cond_broadcast(&sched->worker_cv);
        pthread_mutex_unlock(&sched->worker_mutex);
        return ERR_INTERNAL;
    }

    pthread_mutex_lock(&sched->worker_mutex);
    sched->workers = workers;
    sched->worker_count = 0;
    sched->workers_creating = true;
    pthread_mutex_unlock(&sched->worker_mutex);

    printf("[scheduler] run_loop: %u worker(s) for %d tasks (mode=%s)\n",
           nw, entry_count,
           sched->config.mode == SCHEDULER_MODE_CHOREO ? "CHOREO" : "CLASSIC");

    bool worker_create_failed = false;
    for (uint32_t i = 0; i < nw; i++) {
        if (!atomic_load(&sched->running)) break;
        WorkerArgs* wa = (WorkerArgs*)malloc(sizeof(WorkerArgs));
        if (!wa) { worker_create_failed = true; break; }
        wa->sched = sched;
        wa->worker_id = i;
        if (pthread_create(&workers[i], NULL, scheduler_worker_fn, wa) != 0) {
            free(wa);
            worker_create_failed = true;
            break;
        }
        pthread_mutex_lock(&sched->worker_mutex);
        sched->worker_count++;
        pthread_mutex_unlock(&sched->worker_mutex);
    }

    pthread_mutex_lock(&sched->worker_mutex);
    sched->workers_creating = false;
    pthread_cond_broadcast(&sched->worker_cv);
    pthread_mutex_unlock(&sched->worker_mutex);

    if (worker_create_failed) {
        scheduler_stop(sched);
        scheduler_join_workers(sched);
        pthread_mutex_lock(&sched->lifecycle_mutex);
        sched->stop_workers_joined = true;
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        scheduler_finalize_stop(sched);
        pthread_mutex_lock(&sched->worker_mutex);
        sched->workers_claimed = false;
        pthread_cond_broadcast(&sched->worker_cv);
        pthread_mutex_unlock(&sched->worker_mutex);
        return ERR_INTERNAL;
    }

    /* Block until scheduler_stop().  It may perform the join; the
     * helper serializes both callers.  Finalize here too: a worker
     * self-stop leaves completion to this caller. */
    bool joined = scheduler_join_workers(sched);
    if (joined) {
        pthread_mutex_lock(&sched->lifecycle_mutex);
        if (sched->lifecycle_state == SCHED_LC_STOPPING)
            sched->stop_workers_joined = true;
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        scheduler_finalize_stop(sched);
    }
    pthread_mutex_lock(&sched->worker_mutex);
    sched->workers_claimed = false;
    pthread_cond_broadcast(&sched->worker_cv);
    pthread_mutex_unlock(&sched->worker_mutex);
    return 0;
}

/* ── Registration ─────────────────────────────────────────── */

static int scheduler_register_task_ex_impl(Scheduler* sched, TaskBase* task,
                               const char* name, SchedulerDriveMode mode) {
    if (!sched || !task) return ERR_INVALID_PARAM;
    if (mode != SCHEDULER_DRIVE_DISPATCH && mode != SCHEDULER_DRIVE_OBSERVE)
        return ERR_INVALID_PARAM;
    if (!task_abi_valid(task)) {
        fprintf(stderr, "[scheduler] register: task not task_base_init'ed "
                "(magic/ABI), refusing\n");
        return ERR_INVALID_PARAM;
    }

    /* R4: hold lifecycle_mutex across check+publish so a destroy
     * claim cannot interleave and collect/free under a register
     * that already returned success.  Lock order lifecycle >
     * sched mutex > task lifecycle (declared at file head). */
    pthread_mutex_lock(&sched->lifecycle_mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return ERR_BUSY;
    }
    pthread_mutex_lock(&sched->mutex);
    for (int i = 0; i < sched->entry_count; i++) {
        if (atomic_load(&sched->entries[i].active) &&
            sched->entries[i].task == task) {
            pthread_mutex_unlock(&sched->mutex);
            pthread_mutex_unlock(&sched->lifecycle_mutex);
            fprintf(stderr, "[scheduler] register: task '%s' already "
                    "registered (id=%d), duplicate refused\n",
                    task->config.name, i);
            return ERR_BUSY;
        }
    }
    if (sched->entry_count >= SCHED_MAX_TASKS) {
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return ERR_OVERFLOW;
    }

    int id = sched->entry_count;
    SchedTaskEntry* e = &sched->entries[id];
    memset(e, 0, sizeof(*e));
    e->task = task;
    e->id = id;
    e->drive_mode = mode;
    atomic_init(&e->active, false);
    atomic_init(&e->executing, false);
    snprintf(e->name, sizeof(e->name), "%s",
             name ? name : task->config.name);
    rate_control_init(&e->rate_control, task->config.max_frequency_hz);
    pthread_mutex_init(&e->trigger_mutex, NULL);
    pthread_cond_init(&e->trigger_cv, NULL);

    /* Claim drive ownership before publishing the entry: a task
     * with an existing driver is refused, never dual-driven. */
    int rc = task_drive_claim(task,
        mode == SCHEDULER_DRIVE_DISPATCH ? TASK_DRIVE_SCHEDULER_DISPATCH
                                         : TASK_DRIVE_SCHEDULER_OBSERVE,
        sched, id);
    if (rc != 0) {
        pthread_cond_destroy(&e->trigger_cv);
        pthread_mutex_destroy(&e->trigger_mutex);
        memset(e, 0, sizeof(*e));
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return rc;
    }
    atomic_store(&e->active, true);
    sched->entry_count++;
    pthread_mutex_unlock(&sched->mutex);
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    return id;
}

static int scheduler_register_task_impl(Scheduler* sched, TaskBase* task, const char* name) {
    return scheduler_register_task_ex_impl(sched, task, name,
                                      SCHEDULER_DRIVE_DISPATCH);
}

static int scheduler_unregister_task_impl(Scheduler* sched, int task_id) {
    if (!sched) return ERR_INVALID_PARAM;
    /* R4: lifecycle held across flip+release+rollback so destroy
     * cannot seal/collect between them. */
    pthread_mutex_lock(&sched->lifecycle_mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return ERR_BUSY;
    }
    pthread_mutex_lock(&sched->mutex);
    if (task_id < 0 || task_id >= sched->entry_count ||
        !atomic_load(&sched->entries[task_id].active)) {
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return ERR_NOT_FOUND;
    }
    SchedTaskEntry* e = &sched->entries[task_id];
    /* R3: DISPATCH execute in flight -> ERR_BUSY with zero side
     * effects (entry stays active, ownership retained, caller
     * stops the task / waits and retries).  The executing flag
     * is set under this same mutex before lease claim, so no
     * dispatch can start between this check and the active flip.
     * OBSERVE unregister while the own thread runs is a detach:
     * ownership release is safe because the task-side execute
     * lease blocks any later DISPATCH claim until it ends. */
    if (e->drive_mode == SCHEDULER_DRIVE_DISPATCH &&
        (atomic_load(&e->executing) ||
         (e->task && task_execute_busy(e->task)))) {
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        fprintf(stderr, "[scheduler] unregister '%s' refused: "
                "DISPATCH execute in flight (ERR_BUSY)\n", e->name);
        return ERR_BUSY;
    }
    atomic_store(&e->active, false);
    entry_wake_all(e, true);  /* clear pending, wake all waiters */
    TaskBase* task = e->task;
    pthread_mutex_unlock(&sched->mutex);
    int rc = task_drive_release(task, sched);
    if (rc != 0) {
        /* Should be unreachable given the precheck; roll the entry
         * back to active so ownership/entry stay consistent and
         * the caller can retry (pending trigger already cleared
         * and counted via the wake epoch bump). */
        pthread_mutex_lock(&sched->mutex);
        atomic_store(&e->active, true);
        entry_wake_all(e, true);
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->lifecycle_mutex);
        return rc;
    }
    pthread_mutex_unlock(&sched->lifecycle_mutex);
    return 0;
}

static SchedTaskEntry* entry_active_locked(Scheduler* sched, int task_id) {
    if (task_id < 0 || task_id >= sched->entry_count) return NULL;
    SchedTaskEntry* e = &sched->entries[task_id];
    return atomic_load(&e->active) ? e : NULL;
}

static int scheduler_set_params_impl(Scheduler* sched, int task_id,
                         TaskPriority prio, uint64_t cpu_mask,
                         double max_freq_hz) {
    if (!sched) return ERR_INVALID_PARAM;
    if (prio < TASK_PRIORITY_LOW || prio > TASK_PRIORITY_CRITICAL ||
        !(max_freq_hz >= 0.0) || max_freq_hz > 1e9)
        return ERR_INVALID_PARAM;
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (!e) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_NOT_FOUND;
    }
    e->task->config.priority = prio;
    e->task->config.cpu_affinity_mask = cpu_mask;
    e->task->config.max_frequency_hz = max_freq_hz;
    rate_control_init(&e->rate_control, max_freq_hz);
    pthread_mutex_unlock(&sched->mutex);
    return 0;
}

static int scheduler_set_quota_impl(Scheduler* sched, int task_id,
                        const ResourceQuota* quota) {
    if (!sched) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (!e) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_NOT_FOUND;
    }
    resource_usage_init(&e->resource, quota);
    e->quota_denied_latched = false;
    pthread_mutex_unlock(&sched->mutex);
    return 0;
}

static int scheduler_set_execution_budget_impl(Scheduler* sched, int task_id,
                                   uint64_t budget_us) {
    if (!sched) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (!e) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_NOT_FOUND;
    }
    e->runtime_stats.execution_budget_us = budget_us;
    if (budget_us == 0) e->shed_next_low_dispatch = false;
    pthread_mutex_unlock(&sched->mutex);
    return 0;
}

static int scheduler_record_execution_impl(Scheduler* sched, int task_id,
                               uint64_t elapsed_us) {
    if (!sched) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (!e) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_NOT_FOUND;
    }
    latency_tracker_record(&e->latency, elapsed_us);
    record_execution_locked(e, elapsed_us, true);
    pthread_mutex_unlock(&sched->mutex);
    return 0;
}

static void scheduler_get_task_stats_impl(Scheduler* sched, int task_id,
                              SchedulerTaskStats* stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
    if (!sched) return;
    pthread_mutex_lock(&sched->mutex);
    if (!sched_destroying(sched) &&
        task_id >= 0 && task_id < sched->entry_count)
        *stats = sched->entries[task_id].runtime_stats;
    pthread_mutex_unlock(&sched->mutex);
}

static LatencyTracker* scheduler_get_latency_impl(Scheduler* sched, int task_id) {
    if (!sched) return NULL;
    pthread_mutex_lock(&sched->mutex);
    LatencyTracker* lt = (!sched_destroying(sched) &&
                          task_id >= 0 && task_id < sched->entry_count)
        ? &sched->entries[task_id].latency : NULL;
    pthread_mutex_unlock(&sched->mutex);
    return lt;
}

static RateControl* scheduler_get_rate_control_impl(Scheduler* sched, int task_id) {
    if (!sched) return NULL;
    pthread_mutex_lock(&sched->mutex);
    RateControl* rc = (!sched_destroying(sched) &&
                       task_id >= 0 && task_id < sched->entry_count)
        ? &sched->entries[task_id].rate_control : NULL;
    pthread_mutex_unlock(&sched->mutex);
    return rc;
}

static int scheduler_task_count_impl(Scheduler* sched) {
    if (!sched) return 0;
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return 0;
    }
    int count = 0;
    for (int i = 0; i < sched->entry_count; i++)
        if (atomic_load(&sched->entries[i].active)) count++;
    pthread_mutex_unlock(&sched->mutex);
    return count;
}

/* ══════════════════════════════════════════════════════════ */
/* Choreo 模式: 数据流驱动                                    */
/* ══════════════════════════════════════════════════════════ */

static void choreo_trigger_callback(const Message* msg, void* user_data);

static void choreo_trigger_callback_impl(const Message* msg, void* user_data) {
    Scheduler* sched = (Scheduler*)user_data;
    if (!sched || !msg) return;
    pthread_mutex_lock(&sched->mutex);
    /* Recheck running under the mutex: scheduler_stop clears
     * pending under the same mutex after flipping running, so a
     * callback racing stop either queues before the clear (and is
     * cleared) or sees !running and drops.  No stale pending. */
    bool running = atomic_load(&sched->running) && !sched_destroying(sched);
    for (int i = 0; i < sched->entry_count; i++) {
        SchedTaskEntry* e = &sched->entries[i];
        if (!atomic_load(&e->active) || !entry_has_topic(e, msg->topic))
            continue;

        /* Stopped scheduler: triggers are dropped and counted,
         * never queued stale for the next start. */
        if (!running) {
            pthread_mutex_lock(&e->trigger_mutex);
            e->choreo_stats.triggers_missed++;
            pthread_mutex_unlock(&e->trigger_mutex);
            continue;
        }
        bool deliverable = e->drive_mode == SCHEDULER_DRIVE_OBSERVE
            ? entry_wakeable_peek(e) : entry_dispatchable_peek(e);
        if (!deliverable) {
            pthread_mutex_lock(&e->trigger_mutex);
            e->choreo_stats.triggers_missed++;
            pthread_mutex_unlock(&e->trigger_mutex);
            continue;
        }
        if (!resource_usage_check(&e->resource)) {
            e->runtime_stats.quota_denied_count++;
            pthread_mutex_lock(&e->trigger_mutex);
            e->choreo_stats.triggers_missed++;
            pthread_mutex_unlock(&e->trigger_mutex);
            continue;
        }
        /* Rate peek before shed so a shed trigger burns no rate
         * slot.  R3: OBSERVE consumption moved to choreo_wait
         * (a trigger with no waiter must not burn the slot);
         * DISPATCH consumption stays with the worker. */
        if (!rate_control_ready(&e->rate_control)) {
            pthread_mutex_lock(&e->trigger_mutex);
            e->choreo_stats.triggers_missed++;
            pthread_mutex_unlock(&e->trigger_mutex);
            continue;
        }
        if (consume_low_priority_shed_locked(e)) {
            pthread_mutex_lock(&e->trigger_mutex);
            e->choreo_stats.triggers_missed++;
            pthread_mutex_unlock(&e->trigger_mutex);
            continue;
        }
        pthread_mutex_lock(&e->trigger_mutex);
        if (e->choreo_triggered) {
            e->choreo_stats.triggers_missed++;  /* coalesced */
        } else {
            e->choreo_triggered = true;
            e->choreo_stats.triggers_fired++;
            pthread_cond_broadcast(&e->trigger_cv);
        }
        pthread_mutex_unlock(&e->trigger_mutex);
    }
    pthread_mutex_unlock(&sched->mutex);
}

/* Ensure exactly one bus subscription per topic for this scheduler,
 * however many entries trigger on it (duplicate subscriptions would
 * multiply-count every trigger).
 *
 * Caller must hold choreo_sub_mutex for the whole operation:
 * the slot claim, the lock-free subscribe, and the rollback are
 * one serialized unit, so a concurrent ensure cannot observe a
 * claimed-but-not-yet-subscribed slot and report a success that
 * the first caller's rollback then erases, and a concurrent
 * set_choreo_bus cannot reset the slot table mid-subscribe. */
static int ensure_topic_subscribed_locked(Scheduler* sched, const char* topic) {
    /* Caller is api_inflight-counted (set_choreo_bus/trigger_on);
     * destroying check and slot claim under sched->mutex, whole
     * operation under choreo_sub_mutex (lock order sub > sched). */
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    MessageBus* bus = sched->choreo_bus;
    if (!bus) {
        pthread_mutex_unlock(&sched->mutex);
        return 0;  /* subscribed when a bus is set */
    }
    for (int i = 0; i < sched->subscribed_topic_count; i++) {
        if (strcmp(sched->subscribed_topics[i], topic) == 0) {
            pthread_mutex_unlock(&sched->mutex);
            return 0;
        }
    }
    if (sched->subscribed_topic_count >= SCHED_MAX_SUBSCRIBED_TOPICS) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_OVERFLOW;
    }
    int slot = sched->subscribed_topic_count++;
    snprintf(sched->subscribed_topics[slot],
             sizeof(sched->subscribed_topics[slot]), "%s", topic);
    pthread_mutex_unlock(&sched->mutex);

    if (message_bus_subscribe(bus, topic, choreo_trigger_callback, sched) != 0) {
        pthread_mutex_lock(&sched->mutex);
        /* Roll back the claim (swap-remove). */
        for (int i = 0; i < sched->subscribed_topic_count; i++) {
            if (strcmp(sched->subscribed_topics[i], topic) == 0) {
                sched->subscribed_topic_count--;
                if (i != sched->subscribed_topic_count)
                    memcpy(sched->subscribed_topics[i],
                           sched->subscribed_topics[sched->subscribed_topic_count],
                           sizeof(sched->subscribed_topics[i]));
                break;
            }
        }
        pthread_mutex_unlock(&sched->mutex);
        return ERR_INTERNAL;
    }
    /* Destroy may have claimed while subscribe was in flight
     * (outside the mutex): the subscription stays (callback
     * drops while destroying, and is correct again if the
     * attempt fails), but this call reports BUSY rather than a
     * success landing in a destroying scheduler. */
    pthread_mutex_lock(&sched->mutex);
    bool destroying = sched_destroying(sched);
    pthread_mutex_unlock(&sched->mutex);
    return destroying ? ERR_BUSY : 0;
}

static int ensure_topic_subscribed(Scheduler* sched, const char* topic) {
    pthread_mutex_lock(&sched->choreo_sub_mutex);
    int rc = ensure_topic_subscribed_locked(sched, topic);
    pthread_mutex_unlock(&sched->choreo_sub_mutex);
    return rc;
}

static void scheduler_set_choreo_bus_impl(Scheduler* sched, MessageBus* bus) {
    if (!sched) return;
    char topics[SCHED_MAX_SUBSCRIBED_TOPICS][64];
    int topic_count = 0;
    int topic_overflow = 0;
    char old_topics[SCHED_MAX_SUBSCRIBED_TOPICS][64];
    int old_topic_count = 0;
    char failed_topics[SCHED_MAX_SUBSCRIBED_TOPICS][64];
    int failed_topic_count = 0;
    /* Serialize the whole detach+publish+subscribe operation
     * against concurrent set_choreo_bus/trigger_on ensures: the
     * old-bus unsubscribes, bus publish, slot-table reset, and
     * per-topic subscribes are one unit, never interleaved with
     * another bus switch or a claim-in-flight ensure. */
    pthread_mutex_lock(&sched->choreo_sub_mutex);
    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        pthread_mutex_unlock(&sched->choreo_sub_mutex);
        fprintf(stderr, "[scheduler] set_choreo_bus refused: destroying\n");
        return;
    }
    MessageBus* old_bus = sched->choreo_bus;
    bool switching = old_bus != bus;
    if (switching && old_bus) {
        /* The slot table is the ledger of topics actually
         * subscribed on old_bus (ensure claims a slot only for a
         * subscription it makes, and rolls the claim back on
         * failure; choreo_sub_mutex excludes an in-flight claim
         * here).  Snapshot it: these, not the entry topic list,
         * are what must be detached -- entry topics that never
         * subscribed (overflow, refused ensure, unregistered
         * entry) have nothing on the old bus, and subscribed
         * topics whose entry went away still do. */
        old_topic_count = sched->subscribed_topic_count;
        memcpy(old_topics, sched->subscribed_topics,
               sizeof(old_topics[0]) * (size_t)old_topic_count);
    }
    pthread_mutex_unlock(&sched->mutex);

    if (switching && old_bus) {
        /* Detach from the old bus before publishing the new one
         * (R7): resetting the slot table alone left the old
         * subscriptions live -- the old bus kept triggering,
         * A->B->A stacked a second subscription on A, set NULL
         * detached nothing, and concurrent alternating switches
         * accumulated one subscription per switch, so the ledger
         * and the real subscriptions diverged.  Unsubscribe by
         * (topic, callback, user_data) identity so another
         * scheduler subscribed to the same topic on the same bus
         * keeps its subscription; the bare callback-only
         * unsubscribe would remove the first match, possibly
         * theirs.
         *
         * Outside sched->mutex: unsubscribe_ex waits for
         * in-flight dispatch callbacks of this subscription, and
         * the choreo callback takes sched->mutex -- holding it
         * here would deadlock against a callback in flight.
         * choreo_sub_mutex stays held, so no ensure or switch
         * can interleave; a trigger_on registering meanwhile
         * blocks in ensure and is collected below or subscribes
         * on the new bus itself.  The old bus must stay alive
         * for the duration of this call (it is dereferenced
         * here); while published it must outlive triggers, as
         * before. */
        for (int i = 0; i < old_topic_count; i++) {
            int removed = 0;
            while (message_bus_unsubscribe_ex(
                       old_bus, old_topics[i],
                       choreo_trigger_callback, sched) == 0) {
                removed++;
                if (removed > MSG_BUS_MAX_SUBSCRIBERS) break;
            }
            if (removed > MSG_BUS_MAX_SUBSCRIBERS) {
                /* Unsubscribe keeps reporting success without
                 * detaching: do not publish the new bus on top of
                 * a live old subscription.  The topic stays in
                 * the ledger below and a retry re-attempts. */
                fprintf(stderr,
                        "[scheduler:choreo] unsubscribe '%s' from old "
                        "bus did not detach; switch refused\n",
                        old_topics[i]);
                memcpy(failed_topics[failed_topic_count++], old_topics[i],
                       sizeof(failed_topics[0]));
            } else if (removed == 0) {
                /* Ledger claimed a subscription the bus does not
                 * have (already detached out of band): the
                 * desired end state -- no subscription on the old
                 * bus -- already holds, but say so rather than
                 * silently papering over the divergence. */
                fprintf(stderr,
                        "[scheduler:choreo] unsubscribe '%s' from old "
                        "bus: no matching subscription (already "
                        "detached)\n", old_topics[i]);
            } else if (removed > 1) {
                fprintf(stderr,
                        "[scheduler:choreo] removed %d duplicate "
                        "subscriptions for '%s' from old bus\n",
                        removed, old_topics[i]);
            }
        }
    }

    pthread_mutex_lock(&sched->mutex);
    if (switching) {
        /* Ledger now matches reality: every old topic is detached
         * except any that refused, which stay on the books. */
        sched->subscribed_topic_count = failed_topic_count;
        if (failed_topic_count > 0)
            memcpy(sched->subscribed_topics, failed_topics,
                   sizeof(failed_topics[0]) *
                       (size_t)failed_topic_count);
        if (failed_topic_count > 0) {
            pthread_mutex_unlock(&sched->mutex);
            pthread_mutex_unlock(&sched->choreo_sub_mutex);
            fprintf(stderr, "[scheduler] set_choreo_bus refused: "
                            "old bus detach incomplete, retry\n");
            return;
        }
        if (sched_destroying(sched)) {
            /* Destroy claimed while detaching: refuse to publish
             * into a destroying scheduler.  The old bus stays
             * published with an empty ledger, so if the attempt
             * fails and the scheduler revives, a same-bus retry
             * re-ensures every topic (R6); if destruction
             * completes, the subscriptions are already detached.
             * Retrying the switch itself after a revive works
             * the same way (empty ledger, nothing to detach). */
            pthread_mutex_unlock(&sched->mutex);
            pthread_mutex_unlock(&sched->choreo_sub_mutex);
            fprintf(stderr, "[scheduler] set_choreo_bus refused: "
                            "destroying (switch not published, "
                            "retry after revive)\n");
            return;
        }
        sched->choreo_bus = bus;
    }
    /* Same bus is a retry, not a no-op (R6): a previous call may
     * have published this bus and then had every ensure refused
     * (destroy attempt claiming mid-subscribe, bus subscriber
     * table full), leaving registered topics unsubscribed.
     * Re-ensure all of them; ensure is idempotent per topic, so
     * already-subscribed topics cost one table lookup.  Without
     * this, a revived scheduler's choreo surface stays silently
     * dead and the void API gives the caller no signal.  A NULL
     * bus is a detach: nothing to ensure until a bus is set. */
    if (bus) {
        for (int i = 0; i < sched->entry_count; i++) {
            SchedTaskEntry* e = &sched->entries[i];
            if (!atomic_load(&e->active)) continue;
            for (int t = 0; t < e->trigger_topic_count; t++) {
                bool seen = false;
                for (int k = 0; k < topic_count; k++)
                    if (strcmp(topics[k], e->trigger_topics[t]) == 0)
                        seen = true;
                if (seen) continue;
                if (topic_count < SCHED_MAX_SUBSCRIBED_TOPICS)
                    snprintf(topics[topic_count++], 64, "%s",
                             e->trigger_topics[t]);
                else
                    topic_overflow++;
            }
        }
    }
    pthread_mutex_unlock(&sched->mutex);
    for (int i = 0; i < topic_count; i++) {
        if (ensure_topic_subscribed_locked(sched, topics[i]) != 0)
            fprintf(stderr, "[scheduler:choreo] subscribe '%s' failed\n",
                    topics[i]);
    }
    if (topic_overflow > 0)
        fprintf(stderr, "[scheduler:choreo] %d trigger topic(s) beyond "
                "subscription cap %d not subscribed\n",
                topic_overflow, SCHED_MAX_SUBSCRIBED_TOPICS);
    pthread_mutex_unlock(&sched->choreo_sub_mutex);
}

static int scheduler_choreo_trigger_on_impl(Scheduler* sched, int task_id, const char* topic) {
    if (!sched || !topic || topic[0] == '\0' || strlen(topic) >= 64)
        return ERR_INVALID_PARAM;

    pthread_mutex_lock(&sched->mutex);
    if (sched_destroying(sched)) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_BUSY;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (!e) {
        pthread_mutex_unlock(&sched->mutex);
        return ERR_NOT_FOUND;
    }
    if (!entry_has_topic(e, topic)) {
        if (e->trigger_topic_count >= SCHED_MAX_TRIGGER_TOPICS) {
            pthread_mutex_unlock(&sched->mutex);
            return ERR_OVERFLOW;
        }
        snprintf(e->trigger_topics[e->trigger_topic_count++],
                 sizeof(e->trigger_topics[0]), "%s", topic);
    }
    char name[64];
    snprintf(name, sizeof(name), "%s", e->name);
    pthread_mutex_unlock(&sched->mutex);

    int rc = ensure_topic_subscribed(sched, topic);
    if (rc != 0) return rc;
    printf("[scheduler:choreo] task '%s' triggered by topic '%s'\n", name, topic);
    return 0;
}

static int scheduler_choreo_wait_impl(Scheduler* sched, int task_id, uint64_t timeout_us) {
    if (!sched) return -2;
    pthread_mutex_lock(&sched->mutex);
    if (sched_sealed(sched)) {
        /* Terminal: sealed under this same mutex by destroy, so
         * no waiter registers after the drain begins.  -3 means
         * free is a foregone conclusion; never call again. */
        pthread_mutex_unlock(&sched->mutex);
        return -3;
    }
    SchedTaskEntry* e = entry_active_locked(sched, task_id);
    if (e && e->drive_mode == SCHEDULER_DRIVE_OBSERVE) {
        /* Register as an in-flight waiter under sched mutex so
         * scheduler_destroy drains us before freeing the entry.
         * R5: this includes arrival during a destroy attempt
         * (destroying, not yet sealed): we park on the outcome
         * below instead of taking a terminal -3 for an attempt
         * that may fail and let the scheduler revive. */
        e->waiter_count++;
        sched->total_waiters++;
    } else {
        e = NULL;
    }
    pthread_mutex_unlock(&sched->mutex);
    if (!e) return -2;

    struct timespec deadline;
    bool has_deadline = timeout_us > 0;
    if (has_deadline) {
        flow_pal_clock_gettime_realtime(&deadline);
        uint64_t ns = (uint64_t)deadline.tv_nsec + timeout_us * 1000ULL;
        deadline.tv_sec  += (time_t)(ns / 1000000000ULL);
        deadline.tv_nsec  = (long)(ns % 1000000000ULL);
    }

    int result;
    pthread_mutex_lock(&e->trigger_mutex);
    uint64_t epoch0 = e->wake_epoch;
    for (;;) {
        /* R5: terminal -3 is bound to sealed only.  While a
         * destroy attempt is in flight (destroying, unsealed)
         * park on its outcome: seal broadcasts every entry and
         * we return -3; claim release broadcasts every entry
         * and we fall through to the stop checks (-2, retryable
         * after a restart).  The deadline still applies: expiry
         * during an attempt is a plain timeout -1, never a
         * terminal signal for an undecided outcome. */
        if (sched_sealed(sched)) {
            e->choreo_triggered = false;
            result = -3;  /* terminal: never retry this scheduler */
            break;
        }
        if (atomic_load(&sched->destroying)) {
            int rc;
            if (has_deadline) {
                rc = pthread_cond_timedwait(&e->trigger_cv,
                                            &e->trigger_mutex, &deadline);
                if (rc == ETIMEDOUT && !sched_sealed(sched)) {
                    e->choreo_stats.wait_timeouts++;
                    result = -1;
                    break;
                }
            } else {
                pthread_cond_wait(&e->trigger_cv, &e->trigger_mutex);
            }
            continue;
        }
        /* Recheck every wakeup: stop/unregister (epoch/active),
         * scheduler running, and task state.  Pending flag makes
         * trigger-before-wait and broadcast races lossless; exactly
         * one waiter consumes each trigger. */
        if (!atomic_load(&sched->running) || !atomic_load(&e->active) ||
            e->wake_epoch != epoch0) {
            e->choreo_triggered = false;
            result = -2;
            break;
        }
        if (!entry_wakeable_peek(e)) {
            e->choreo_triggered = false;
            result = -2;
            break;
        }
        if (e->choreo_triggered) {
            e->choreo_triggered = false;
            /* Rate slot consumed here, by the consuming waiter,
             * not at trigger time.  A denial (slot taken since
             * the trigger) counts missed and returns -1. */
            if (rate_control_acquire(&e->rate_control)) {
                result = 0;
            } else {
                e->choreo_stats.triggers_missed++;
                result = -1;
            }
            break;
        }
        int rc;
        if (has_deadline) {
            rc = pthread_cond_timedwait(&e->trigger_cv, &e->trigger_mutex,
                                        &deadline);
            if (rc == ETIMEDOUT) {
                if (sched_sealed(sched)) {
                    e->choreo_triggered = false;
                    result = -3;
                    break;
                }
                if (atomic_load(&sched->destroying)) {
                    /* Deadline expired during an undecided
                     * destroy attempt: timeout, not terminal. */
                    e->choreo_stats.wait_timeouts++;
                    result = -1;
                    break;
                }
                /* Final recheck before declaring timeout. */
                if (e->choreo_triggered && atomic_load(&sched->running) &&
                    atomic_load(&e->active) && e->wake_epoch == epoch0 &&
                    entry_wakeable_peek(e)) {
                    e->choreo_triggered = false;
                    if (rate_control_acquire(&e->rate_control)) {
                        result = 0;
                    } else {
                        e->choreo_stats.triggers_missed++;
                        result = -1;
                    }
                } else {
                    e->choreo_stats.wait_timeouts++;
                    result = -1;
                }
                break;
            }
        } else {
            pthread_cond_wait(&e->trigger_cv, &e->trigger_mutex);
        }
    }
    pthread_mutex_unlock(&e->trigger_mutex);

    pthread_mutex_lock(&sched->mutex);
    e->waiter_count--;
    sched->total_waiters--;
    pthread_cond_broadcast(&sched->destroy_cv);
    pthread_mutex_unlock(&sched->mutex);
    return result;
}

static void scheduler_get_choreo_stats_impl(Scheduler* sched, int task_id, ChoreoStats* stats) {
    if (!sched || !stats) return;
    memset(stats, 0, sizeof(*stats));
    /* R5: gate check and copy in one sched->mutex hold (lock
     * order sched > trigger, as entry_wake_all); previously the
     * entry pointer escaped the mutex and the trigger_mutex
     * copy could race destroy destroying that mutex. */
    pthread_mutex_lock(&sched->mutex);
    if (!sched_destroying(sched) &&
        task_id >= 0 && task_id < sched->entry_count) {
        SchedTaskEntry* e = &sched->entries[task_id];
        pthread_mutex_lock(&e->trigger_mutex);
        *stats = e->choreo_stats;
        pthread_mutex_unlock(&e->trigger_mutex);
    }
    pthread_mutex_unlock(&sched->mutex);
}

/* ── R5 public entry gate ─────────────────────────────────── */
/* Every public entry counts itself in api_inflight for its
 * whole call (see sched_api_enter); destroy's pre-free
 * handshake waits until only destroy callers remain.  Internal
 * cross-calls (destroy->stop, run_loop->start/stop) nest the
 * count, which is harmless: they leave before any handshake. */

void scheduler_destroy(Scheduler* sched) {
    if (!sched) return;
    sched_api_enter(sched);
    /* Impl returns true only for the winner that freed the
     * scheduler (it pre-decremented both counts in the
     * handshake); leaving then would touch freed memory. */
    if (!scheduler_destroy_impl(sched))
        sched_api_leave(sched);
}

int scheduler_start(Scheduler* sched) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_start_impl(sched);
    sched_api_leave(sched);
    return rc;
}

void scheduler_stop(Scheduler* sched) {
    if (!sched) return;
    sched_api_enter(sched);
    scheduler_stop_impl(sched);
    sched_api_leave(sched);
}

int scheduler_run_loop(Scheduler* sched) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_run_loop_impl(sched);
    sched_api_leave(sched);
    return rc;
}

int scheduler_register_task_ex(Scheduler* sched, TaskBase* task,
                               const char* name, SchedulerDriveMode mode) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_register_task_ex_impl(sched, task, name, mode);
    sched_api_leave(sched);
    return rc;
}

int scheduler_register_task(Scheduler* sched, TaskBase* task, const char* name) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_register_task_impl(sched, task, name);
    sched_api_leave(sched);
    return rc;
}

int scheduler_unregister_task(Scheduler* sched, int task_id) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_unregister_task_impl(sched, task_id);
    sched_api_leave(sched);
    return rc;
}

int scheduler_set_params(Scheduler* sched, int task_id,
                         TaskPriority prio, uint64_t cpu_mask,
                         double max_freq_hz) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_set_params_impl(sched, task_id, prio, cpu_mask,
                                       max_freq_hz);
    sched_api_leave(sched);
    return rc;
}

int scheduler_set_quota(Scheduler* sched, int task_id,
                        const ResourceQuota* quota) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_set_quota_impl(sched, task_id, quota);
    sched_api_leave(sched);
    return rc;
}

int scheduler_set_execution_budget(Scheduler* sched, int task_id,
                                   uint64_t budget_us) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_set_execution_budget_impl(sched, task_id, budget_us);
    sched_api_leave(sched);
    return rc;
}

int scheduler_record_execution(Scheduler* sched, int task_id,
                               uint64_t elapsed_us) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_record_execution_impl(sched, task_id, elapsed_us);
    sched_api_leave(sched);
    return rc;
}

void scheduler_get_task_stats(Scheduler* sched, int task_id,
                              SchedulerTaskStats* stats) {
    if (!sched) {
        scheduler_get_task_stats_impl(sched, task_id, stats);
        return;
    }
    sched_api_enter(sched);
    scheduler_get_task_stats_impl(sched, task_id, stats);
    sched_api_leave(sched);
}

LatencyTracker* scheduler_get_latency(Scheduler* sched, int task_id) {
    if (!sched) return NULL;
    sched_api_enter(sched);
    LatencyTracker* lt = scheduler_get_latency_impl(sched, task_id);
    sched_api_leave(sched);
    return lt;
}

RateControl* scheduler_get_rate_control(Scheduler* sched, int task_id) {
    if (!sched) return NULL;
    sched_api_enter(sched);
    RateControl* rc = scheduler_get_rate_control_impl(sched, task_id);
    sched_api_leave(sched);
    return rc;
}

int scheduler_task_count(Scheduler* sched) {
    if (!sched) return 0;
    sched_api_enter(sched);
    int count = scheduler_task_count_impl(sched);
    sched_api_leave(sched);
    return count;
}

void scheduler_set_choreo_bus(Scheduler* sched, MessageBus* bus) {
    if (!sched) return;
    sched_api_enter(sched);
    scheduler_set_choreo_bus_impl(sched, bus);
    sched_api_leave(sched);
}

int scheduler_choreo_trigger_on(Scheduler* sched, int task_id,
                                const char* topic) {
    if (!sched) return ERR_INVALID_PARAM;
    sched_api_enter(sched);
    int rc = scheduler_choreo_trigger_on_impl(sched, task_id, topic);
    sched_api_leave(sched);
    return rc;
}

int scheduler_choreo_wait(Scheduler* sched, int task_id, uint64_t timeout_us) {
    if (!sched) return -2;
    sched_api_enter(sched);
    int rc = scheduler_choreo_wait_impl(sched, task_id, timeout_us);
    sched_api_leave(sched);
    return rc;
}

void scheduler_get_choreo_stats(Scheduler* sched, int task_id,
                                ChoreoStats* stats) {
    if (!sched) return;
    sched_api_enter(sched);
    scheduler_get_choreo_stats_impl(sched, task_id, stats);
    sched_api_leave(sched);
}

/* Bus callback entry: counted like any public entry so a
 * publish racing destroy drops on the destroying gate instead
 * of acting on a scheduler being freed.  (Publish after destroy
 * has returned remains the bus-lifetime contract, S8.) */
static void choreo_trigger_callback(const Message* msg, void* user_data) {
    Scheduler* sched = (Scheduler*)user_data;
    if (!sched || !msg) return;
    sched_api_enter(sched);
    choreo_trigger_callback_impl(msg, user_data);
    sched_api_leave(sched);
}
