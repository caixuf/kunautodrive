#include "scheduler.h"
#include "task_lifecycle_internal.h"
#include "task_manager.h"
#include "node_plugin.h"
#include "error_codes.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;

#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL: %s\n", message); \
            failures++; \
        } \
    } while (0)

static atomic_uint critical_runs;
static atomic_uint low_runs;

static int run_critical(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&critical_runs, 1);
    return 0;
}

static int run_slow_low(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&low_runs, 1);
    usleep(3000);
    return 0;
}

static const TaskInterface critical_vtable = {
    .execute = run_critical,
};

static const TaskInterface slow_low_vtable = {
    .execute = run_slow_low,
};

static void init_task(TaskBase* task, const TaskInterface* vtable,
                      TaskPriority priority, const char* name) {
    /* Fresh object: clear stack-slot residue from a previous
     * test's dead TaskBase at this address (live magic would
     * otherwise refuse init; exposed under TSAN stack layout). */
    memset(task, 0, sizeof(*task));
    TaskConfig config;
    memset(&config, 0, sizeof(config));
    config.priority = priority;
    snprintf(config.name, sizeof(config.name), "%s", name);
    /* Proper lifecycle init: scheduler dispatch requires INITIALIZED/
     * RUNNING; a bare memset task is UNKNOWN and must not be dispatched. */
    if (task_base_init(task, vtable, &config) != 0) {
        fprintf(stderr, "FAIL: task_base_init %s\n", name);
        failures++;
    }
}

typedef struct {
    Scheduler* scheduler;
    int result;
} RunLoopArgs;

static void* run_loop(void* arg) {
    RunLoopArgs* args = (RunLoopArgs*)arg;
    args->result = scheduler_run_loop(args->scheduler);
    return NULL;
}

static void test_classic_priority_and_shedding(void) {
    SchedulerConfig config = SCHEDULER_CONFIG_DEFAULT;
    config.worker_thread_count = 1;

    Scheduler* scheduler = scheduler_create(&config);
    CHECK(scheduler != NULL, "create classic scheduler");
    if (!scheduler) return;

    TaskBase critical;
    TaskBase low;
    init_task(&critical, &critical_vtable, TASK_PRIORITY_CRITICAL, "critical");
    init_task(&low, &slow_low_vtable, TASK_PRIORITY_LOW, "slow-low");

    int critical_id = scheduler_register_task(scheduler, &critical, "critical");
    int low_id = scheduler_register_task(scheduler, &low, "slow-low");
    CHECK(critical_id >= 0 && low_id >= 0, "register classic tasks");
    CHECK(scheduler_set_execution_budget(scheduler, low_id, 1000) == 0,
          "set low dispatch budget");

    atomic_store(&critical_runs, 0);
    atomic_store(&low_runs, 0);
    RunLoopArgs args = { .scheduler = scheduler, .result = -1 };
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, run_loop, &args) == 0,
          "start classic run loop");

    usleep(60000);
    scheduler_stop(scheduler);
    pthread_join(thread, NULL);

    SchedulerTaskStats critical_stats;
    SchedulerTaskStats low_stats;
    scheduler_get_task_stats(scheduler, critical_id, &critical_stats);
    scheduler_get_task_stats(scheduler, low_id, &low_stats);

    CHECK(args.result == 0, "classic run loop exits cleanly after stop");
    CHECK(low_stats.dispatch_count > 0, "low task was dispatched");
    CHECK(low_stats.budget_overrun_count > 0, "low overruns are counted");
    CHECK(low_stats.shed_count > 0, "one low dispatch is shed after an overrun");
    CHECK(critical_stats.dispatch_count > low_stats.dispatch_count,
          "critical task receives slots while low work is shed");
    CHECK(critical_stats.shed_count == 0,
          "critical task is never shed by budget policy");

    scheduler_destroy(scheduler);
}

static void test_choreo_accounting_and_shedding(void) {
    SchedulerConfig config = SCHEDULER_CONFIG_DEFAULT;
    config.mode = SCHEDULER_MODE_CHOREO;

    Scheduler* scheduler = scheduler_create(&config);
    MessageBus* bus = message_bus_create("scheduler-overload-test");
    CHECK(scheduler != NULL && bus != NULL, "create choreo scheduler and bus");
    if (!scheduler || !bus) {
        if (bus) message_bus_destroy(bus);
        if (scheduler) scheduler_destroy(scheduler);
        return;
    }

    TaskBase low;
    TaskBase critical;
    TaskBase quota_limited;
    init_task(&low, &slow_low_vtable, TASK_PRIORITY_LOW, "choreo-low");
    init_task(&critical, &critical_vtable, TASK_PRIORITY_CRITICAL, "choreo-critical");
    init_task(&quota_limited, &slow_low_vtable, TASK_PRIORITY_LOW, "choreo-quota");
    int low_id = scheduler_register_task(scheduler, &low, "choreo-low");
    int critical_id = scheduler_register_task(scheduler, &critical, "choreo-critical");
    int quota_id = scheduler_register_task(scheduler, &quota_limited, "choreo-quota");
    CHECK(low_id >= 0 && critical_id >= 0 && quota_id >= 0,
          "register choreo tasks");

    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_set_execution_budget(scheduler, low_id, 100) == 0,
          "set choreo low budget");
    CHECK(scheduler_set_execution_budget(scheduler, critical_id, 100) == 0,
          "set choreo critical budget");
    CHECK(scheduler_choreo_trigger_on(scheduler, low_id, "overload/low") == 0,
          "register low choreo trigger");
    CHECK(scheduler_choreo_trigger_on(scheduler, critical_id, "overload/critical") == 0,
          "register critical choreo trigger");
    CHECK(scheduler_choreo_trigger_on(scheduler, quota_id, "overload/quota") == 0,
          "register quota-limited choreo trigger");

    ResourceQuota quota = { .max_execution_count = 1 };
    CHECK(scheduler_set_quota(scheduler, quota_id, &quota) == 0,
          "set hard execution quota");

    CHECK(scheduler_record_execution(scheduler, low_id, 200) == 0,
          "record low choreo overrun");
    CHECK(scheduler_record_execution(scheduler, critical_id, 200) == 0,
          "record critical choreo overrun");
    CHECK(scheduler_record_execution(scheduler, quota_id, 1) == 0,
          "record quota-limited dispatch");

    CHECK(scheduler_start(scheduler) == 0, "start choreo scheduler");
    int payload = 1;
    message_bus_publish(bus, "overload/low", "test", &payload, sizeof(payload));
    message_bus_publish(bus, "overload/critical", "test", &payload, sizeof(payload));
    message_bus_publish(bus, "overload/quota", "test", &payload, sizeof(payload));
    /* Poll for dispatch accounting instead of a fixed 10ms sleep:
     * under TSAN/load the dispatch threads may not have run yet,
     * and destroying the scheduler with callbacks still pending is
     * the registered S8 bus-lifetime contract, not what this
     * accounting test means to exercise. */
    for (int i = 0; i < 500; i++) {
        ChoreoStats probe;
        scheduler_get_choreo_stats(scheduler, critical_id, &probe);
        if (probe.triggers_fired >= 1) break;
        usleep(10000);
    }
    usleep(10000);

    SchedulerTaskStats low_stats;
    SchedulerTaskStats critical_stats;
    SchedulerTaskStats quota_stats;
    ChoreoStats low_choreo;
    ChoreoStats critical_choreo;
    ChoreoStats quota_choreo;
    scheduler_get_task_stats(scheduler, low_id, &low_stats);
    scheduler_get_task_stats(scheduler, critical_id, &critical_stats);
    scheduler_get_task_stats(scheduler, quota_id, &quota_stats);
    scheduler_get_choreo_stats(scheduler, low_id, &low_choreo);
    scheduler_get_choreo_stats(scheduler, critical_id, &critical_choreo);
    scheduler_get_choreo_stats(scheduler, quota_id, &quota_choreo);

    CHECK(low_stats.budget_overrun_count == 1, "low choreo overrun is visible");
    CHECK(low_stats.shed_count == 1, "low choreo trigger is shed once");
    CHECK(low_choreo.triggers_missed == 1, "shed trigger is reported as missed");
    CHECK(critical_stats.budget_overrun_count == 1,
          "critical choreo overrun is visible");
    CHECK(critical_stats.shed_count == 0, "critical choreo trigger is not shed");
    CHECK(critical_choreo.triggers_fired == 1,
          "critical choreo trigger remains deliverable");
    CHECK(quota_stats.quota_denied_count == 1,
          "hard ResourceQuota denial is observable");
    CHECK(quota_choreo.triggers_missed == 1,
          "quota-denied choreo trigger is reported as missed");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
}


/* ── ② 第一刀：任务生命周期单一状态源 ─────────────────────── */

static atomic_uint lifecycle_runs;
static atomic_int lifecycle_ret;

static int run_lifecycle(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&lifecycle_runs, 1);
    return atomic_load(&lifecycle_ret);
}

static const TaskInterface lifecycle_vtable = { .execute = run_lifecycle };

static int run_loop_for(Scheduler* scheduler, int usec) {
    RunLoopArgs args = { .scheduler = scheduler, .result = -1 };
    pthread_t thread;
    if (pthread_create(&thread, NULL, run_loop, &args) != 0) return -1;
    usleep(usec);
    scheduler_stop(scheduler);
    pthread_join(thread, NULL);
    return args.result;
}

static Scheduler* make_scheduler(void) {
    SchedulerConfig config = SCHEDULER_CONFIG_DEFAULT;
    config.worker_thread_count = 1;
    return scheduler_create(&config);
}

/* execute 失败落 ERROR 终态，且只执行一次（终态吸收）。 */
static void test_execute_failure_lands_error_once(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create failure scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "fail-once");
    int id = scheduler_register_task(scheduler, &task, "fail-once");
    CHECK(id >= 0, "register fail-once");

    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 7);
    CHECK(run_loop_for(scheduler, 60000) == 0, "failure run loop exits");
    CHECK(atomic_load(&lifecycle_runs) == 1,
          "failing execute dispatched exactly once");
    CHECK(task_get_state(&task) == TASK_STATE_ERROR,
          "execute failure lands in ERROR");
    CHECK(task.stats.error_count == 1, "execute failure counted");
    SchedulerTaskStats stats;
    scheduler_get_task_stats(scheduler, id, &stats);
    CHECK(stats.dispatch_count == 1, "failed dispatch accounted once");

    /* Restarting the scheduler must not resurrect a terminal task. */
    CHECK(run_loop_for(scheduler, 40000) == 0, "second run loop exits");
    CHECK(atomic_load(&lifecycle_runs) == 1,
          "ERROR task not dispatched after scheduler restart");
    scheduler_destroy(scheduler);
    task_base_destroy(&task);
}

/* STOPPED 终态不调度；非法转移显式拒绝且状态不变；restart 复活。 */
static void test_terminal_not_dispatched_and_illegal_rejected(void) {
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "terminal");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);

    CHECK(task_start(&task) == 0, "start one-shot task");
    /* Wait for execute to actually run: a stop racing ahead of it
     * legitimately skips execute (STOPPING seen after initialize). */
    for (int i = 0; i < 200 && atomic_load(&lifecycle_runs) == 0; i++)
        usleep(1000);
    CHECK(task_stop(&task) == 0, "stop joins one-shot task");
    CHECK(task_get_state(&task) == TASK_STATE_STOPPED, "one-shot lands STOPPED");
    unsigned runs_after_thread = atomic_load(&lifecycle_runs);
    CHECK(runs_after_thread == 1, "one-shot executed once");

    uint32_t rejects_before = task.transition_reject_count;
    CHECK(task_transition_state(&task, TASK_STATE_RUNNING) ==
              ERR_ILLEGAL_TRANSITION,
          "STOPPED -> RUNNING rejected explicitly");
    CHECK(task_get_state(&task) == TASK_STATE_STOPPED,
          "state unchanged after illegal transition");
    CHECK(task.transition_reject_count == rejects_before + 1,
          "illegal transition counted, not swallowed");
    CHECK(task_start(&task) == ERR_ILLEGAL_TRANSITION,
          "task_start from terminal rejected");
    CHECK(task_get_state(&task) == TASK_STATE_STOPPED,
          "terminal state absorbs task_start");

    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create terminal scheduler");
    if (!scheduler) { task_base_destroy(&task); return; }
    CHECK(scheduler_register_task(scheduler, &task, "terminal") >= 0,
          "register terminal task");
    CHECK(run_loop_for(scheduler, 50000) == 0, "terminal run loop exits");
    CHECK(atomic_load(&lifecycle_runs) == runs_after_thread,
          "STOPPED task never dispatched");
    scheduler_destroy(scheduler);

    CHECK(task_restart(&task) == 0, "restart revives terminal task");
    for (int i = 0; i < 200 &&
         atomic_load(&lifecycle_runs) == runs_after_thread; i++)
        usleep(1000);
    CHECK(task_stop(&task) == 0, "stop after restart");
    CHECK(atomic_load(&lifecycle_runs) == runs_after_thread + 1,
          "restarted task executed again");
    task_base_destroy(&task);
}

/* scheduler stop 后 start/run_loop 必须真恢复调度（不报 Started 空转）。 */
static void test_scheduler_stop_start_resumes(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create resume scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "resume");
    CHECK(scheduler_register_task(scheduler, &task, "resume") >= 0,
          "register resume task");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);

    CHECK(run_loop_for(scheduler, 50000) == 0, "first run loop exits");
    unsigned first = atomic_load(&lifecycle_runs);
    CHECK(first > 0, "first run dispatched");
    CHECK(task_get_state(&task) == TASK_STATE_RUNNING,
          "scheduler-driven task claimed RUNNING");

    CHECK(run_loop_for(scheduler, 50000) == 0, "second run loop exits");
    CHECK(atomic_load(&lifecycle_runs) > first,
          "dispatch resumes after scheduler stop/start");

    CHECK(task_stop(&task) == 0, "stop scheduler-driven task");
    CHECK(task_get_state(&task) == TASK_STATE_STOPPED,
          "scheduler-driven task lands STOPPED");
    unsigned stopped_runs = atomic_load(&lifecycle_runs);
    CHECK(run_loop_for(scheduler, 40000) == 0, "third run loop exits");
    CHECK(atomic_load(&lifecycle_runs) == stopped_runs,
          "stopped task not dispatched on later scheduler runs");
    scheduler_destroy(scheduler);
    task_base_destroy(&task);
}

static atomic_uint blocking_entries;

static int run_until_stop(TaskBase* task) {
    atomic_fetch_add(&blocking_entries, 1);
    while (!task_should_stop(task)) usleep(1000);
    return atomic_load(&lifecycle_ret);
}

static const TaskInterface blocking_vtable = { .execute = run_until_stop };

/* 双 start 不建第二线程；STOPPING 期间 execute 出错落 ERROR 不被吞。 */
static void test_double_start_and_stopping_error(void) {
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "blocking");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 5);

    CHECK(task_start(&task) == 0, "start blocking task");
    CHECK(task_start(&task) == ERR_BUSY, "second start refused explicitly");
    usleep(20000);
    CHECK(atomic_load(&blocking_entries) == 1, "exactly one worker thread");
    CHECK(task_stop(&task) == 0, "stop blocking task");
    CHECK(task_get_state(&task) == TASK_STATE_ERROR,
          "execute error during STOPPING lands ERROR, not swallowed");
    CHECK(task.stats.error_count == 1, "stopping error counted");
    CHECK(task.sm_mirror_reject_count >= 1,
          "SM mirror gap counted explicitly, not silent");
    CHECK(task.sm.current == SM_STATE_ERROR,
          "SM projection force-aligned to authoritative ERROR");
    CHECK(task_stop(&task) == 0, "stop on ERROR idempotent");
    task_base_destroy(&task);
}

/* 未初始化（UNKNOWN magic）任务 fail-closed：不注册、不启停。 */
static void test_unknown_task_never_dispatched(void) {
    TaskBase task;
    memset(&task, 0, sizeof(task));
    task.vtable = &lifecycle_vtable;
    snprintf(task.config.name, sizeof(task.config.name), "unknown");

    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create unknown scheduler");
    if (!scheduler) return;
    CHECK(scheduler_register_task(scheduler, &task, "unknown") ==
              ERR_INVALID_PARAM,
          "UNKNOWN-magic task registration refused");
    CHECK(task_start(&task) == ERR_INVALID_PARAM, "UNKNOWN task cannot start");
    CHECK(task_stop(&task) == ERR_INVALID_PARAM, "UNKNOWN task cannot stop");
    CHECK(task_get_state(&task) == TASK_STATE_UNKNOWN, "UNKNOWN state reported");
    CHECK(task_base_destroy(&task) == ERR_INVALID_PARAM,
          "UNKNOWN task destroy refused");
    scheduler_destroy(scheduler);
}

/* ── ② 第一刀 R2：lease / 所有权 / choreo / ABI ───────────── */

static pthread_mutex_t gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static int gate_entered;
static int gate_release;
static atomic_int gate_ret;

static atomic_int conc_cur;
static atomic_int conc_max;
static int run_gated(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&lifecycle_runs, 1);
    int cur = atomic_fetch_add(&conc_cur, 1) + 1;
    int prev_max = atomic_load(&conc_max);
    while (cur > prev_max &&
           !atomic_compare_exchange_weak(&conc_max, &prev_max, cur)) {
    }
    pthread_mutex_lock(&gate_mutex);
    gate_entered = 1;
    pthread_cond_broadcast(&gate_cv);
    while (!gate_release)
        pthread_cond_wait(&gate_cv, &gate_mutex);
    pthread_mutex_unlock(&gate_mutex);
    atomic_fetch_sub(&conc_cur, 1);
    return atomic_load(&gate_ret);
}
static const TaskInterface gated_vtable = { .execute = run_gated };

static void gate_reset(int ret) {
    pthread_mutex_lock(&gate_mutex);
    gate_entered = 0;
    gate_release = 0;
    pthread_mutex_unlock(&gate_mutex);
    atomic_store(&conc_cur, 0);
    atomic_store(&conc_max, 0);
    atomic_store(&gate_ret, ret);
    atomic_store(&lifecycle_runs, 0);
}
static void gate_wait_entered(void) {
    pthread_mutex_lock(&gate_mutex);
    while (!gate_entered)
        pthread_cond_wait(&gate_cv, &gate_mutex);
    pthread_mutex_unlock(&gate_mutex);
}
static void gate_open(void) {
    pthread_mutex_lock(&gate_mutex);
    gate_release = 1;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mutex);
}

typedef struct { TaskBase* task; int result; atomic_int done; } StopArgs;
static void* stop_thread(void* arg) {
    StopArgs* a = (StopArgs*)arg;
    a->result = task_stop(a->task);
    atomic_store(&a->done, 1);
    return NULL;
}

/* 硬伤1: dispatch lease 与 stop 二选一；STOPPING 出错落 ERROR。 */
static void test_dispatch_lease_stop_race(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create lease scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &gated_vtable, TASK_PRIORITY_NORMAL, "lease");
    CHECK(scheduler_register_task(scheduler, &task, "lease") >= 0,
          "register lease task");
    gate_reset(7);

    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t rl_thread;
    CHECK(pthread_create(&rl_thread, NULL, run_loop, &rl) == 0,
          "lease run loop");
    gate_wait_entered();  /* execute in flight, lease held */

    StopArgs sa = { .task = &task, .result = -1 };
    atomic_init(&sa.done, 0);
    pthread_t st_thread;
    CHECK(pthread_create(&st_thread, NULL, stop_thread, &sa) == 0,
          "lease stop thread");
    for (int i = 0; i < 500 && task_get_state(&task) != TASK_STATE_STOPPING; i++)
        usleep(1000);
    CHECK(task_get_state(&task) == TASK_STATE_STOPPING,
          "stop transitions to STOPPING while execute in flight");
    usleep(30000);
    CHECK(atomic_load(&sa.done) == 0,
          "task_stop waits for dispatch lease release");
    gate_open();
    pthread_join(st_thread, NULL);
    CHECK(sa.result == 0, "lease stop returns success");
    CHECK(task_get_state(&task) == TASK_STATE_ERROR,
          "execute error during STOPPING lands ERROR, not STOPPED");
    CHECK(atomic_load(&lifecycle_runs) == 1, "gated execute ran once");

    scheduler_stop(scheduler);
    pthread_join(rl_thread, NULL);
    CHECK(run_loop_for(scheduler, 40000) == 0, "lease scheduler restart");
    CHECK(atomic_load(&lifecycle_runs) == 1,
          "ERROR task not redispatched after lease race");
    scheduler_destroy(scheduler);
    CHECK(task_base_destroy(&task) == 0, "destroy lease task");
}

/* 硬伤2: scheduler 启停原子 claim，并发 start/stop/run_loop。 */
static pthread_barrier_t test_barrier;
typedef struct { Scheduler* scheduler; int result; } StartArgs;
static void* start_thread(void* arg) {
    StartArgs* a = (StartArgs*)arg;
    pthread_barrier_wait(&test_barrier);
    a->result = scheduler_start(a->scheduler);
    return NULL;
}
static void* sched_stop_thread(void* arg) {
    pthread_barrier_wait(&test_barrier);
    scheduler_stop((Scheduler*)arg);
    return NULL;
}

static void test_scheduler_concurrent_lifecycle(void) {
    Scheduler* empty = make_scheduler();
    CHECK(empty != NULL, "create empty scheduler");
    if (empty) {
        CHECK(scheduler_run_loop(empty) == ERR_NOT_FOUND,
              "run_loop with no tasks is explicit error, not fake success");
        scheduler_destroy(empty);
    }

    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create lifecycle scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "lc");
    CHECK(scheduler_register_task(scheduler, &task, "lc") >= 0, "register lc");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);

    enum { NSTART = 8 };
    StartArgs starts[NSTART];
    pthread_t threads[NSTART];
    pthread_barrier_init(&test_barrier, NULL, NSTART);
    for (int i = 0; i < NSTART; i++) {
        starts[i].scheduler = scheduler;
        starts[i].result = -99;
        pthread_create(&threads[i], NULL, start_thread, &starts[i]);
    }
    for (int i = 0; i < NSTART; i++) pthread_join(threads[i], NULL);
    pthread_barrier_destroy(&test_barrier);
    for (int i = 0; i < NSTART; i++)
        CHECK(starts[i].result == 0, "concurrent scheduler_start idempotent");

    RunLoopArgs rl1 = { .scheduler = scheduler, .result = -99 };
    RunLoopArgs rl2 = { .scheduler = scheduler, .result = -99 };
    pthread_t t1, t2;
    pthread_create(&t1, NULL, run_loop, &rl1);
    pthread_create(&t2, NULL, run_loop, &rl2);
    usleep(60000);

    enum { NSTOP = 4 };
    pthread_t stop_threads[NSTOP];
    pthread_barrier_init(&test_barrier, NULL, NSTOP);
    for (int i = 0; i < NSTOP; i++)
        pthread_create(&stop_threads[i], NULL, sched_stop_thread, scheduler);
    for (int i = 0; i < NSTOP; i++) pthread_join(stop_threads[i], NULL);
    pthread_barrier_destroy(&test_barrier);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    int busy = (rl1.result == ERR_BUSY) + (rl2.result == ERR_BUSY);
    int ok = (rl1.result == 0) + (rl2.result == 0);
    CHECK(busy == 1 && ok == 1,
          "concurrent run_loop: exactly one wins, other ERR_BUSY");
    CHECK(atomic_load(&lifecycle_runs) > 0, "lifecycle task dispatched");

    unsigned before = atomic_load(&lifecycle_runs);
    CHECK(run_loop_for(scheduler, 50000) == 0, "run_loop after concurrent stop");
    CHECK(atomic_load(&lifecycle_runs) > before,
          "dispatch resumes after concurrent lifecycle churn");
    scheduler_destroy(scheduler);
    task_stop(&task);
    CHECK(task_base_destroy(&task) == 0, "destroy lc task");
}

/* 硬伤4: 双驱动所有权 + 重复注册 + 托管模式 OBSERVE。 */
static void test_dual_driver_ownership(void) {
    Scheduler* scheduler = make_scheduler();
    Scheduler* other = make_scheduler();
    CHECK(scheduler != NULL && other != NULL, "create owner schedulers");
    if (!scheduler || !other) return;
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "owned");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);

    int id = scheduler_register_task(scheduler, &task, "owned");
    CHECK(id >= 0, "register dispatch-owned");
    CHECK(task_start(&task) == ERR_BUSY,
          "scheduler-driven task refuses own-thread start");
    CHECK(scheduler_register_task(scheduler, &task, "owned-again") == ERR_BUSY,
          "duplicate registration refused");
    CHECK(scheduler_register_task(other, &task, "owned-other") == ERR_BUSY,
          "second scheduler registration refused");
    CHECK(scheduler_unregister_task(scheduler, id) == 0, "unregister owned");
    CHECK(scheduler_unregister_task(scheduler, id) == ERR_NOT_FOUND,
          "double unregister explicit");

    int oid = scheduler_register_task_ex(scheduler, &task, "owned",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(oid >= 0, "register observe-owned");
    CHECK(task_start(&task) == 0, "observe task starts own thread");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(run_loop_for(scheduler, 50000) == 0, "observe run loop");
    CHECK(atomic_load(&blocking_entries) == 1,
          "worker never dispatches OBSERVE task (no dual driver)");
    CHECK(task_stop(&task) == 0, "stop observe task");
    scheduler_destroy(scheduler);
    scheduler_destroy(other);
    CHECK(task_base_destroy(&task) == 0, "destroy owned task");

    /* Managed mode: old ABI refused, current ABI observe+own thread. */
    Scheduler* managed_sched = make_scheduler();
    TaskBase managed_task;
    init_task(&managed_task, &blocking_vtable, TASK_PRIORITY_NORMAL, "managed");
    atomic_store(&blocking_entries, 0);
    NodePlugin plugin;
    memset(&plugin, 0, sizeof(plugin));
    plugin.name = "managed";
    plugin.taskbase = &managed_task;
    plugin.api_version = NODE_PLUGIN_API_VERSION - 1;
    CHECK(node_start_managed(&plugin, managed_sched) == ERR_INVALID_PARAM,
          "old-ABI plugin refused managed mode");
    plugin.api_version = NODE_PLUGIN_API_VERSION;
    CHECK(node_start_managed(&plugin, managed_sched) == 0,
          "current-ABI managed start");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(atomic_load(&blocking_entries) == 1, "managed execute on own thread");
    CHECK(task_get_drive_owner(&managed_task) ==
              TASK_DRIVE_SCHEDULER_OBSERVE,
          "managed task drive owner is OBSERVE");
    CHECK(task_stop(&managed_task) == 0, "stop managed task");
    scheduler_stop(managed_sched);
    scheduler_destroy(managed_sched);
    CHECK(task_base_destroy(&managed_task) == 0, "destroy managed task");
}

/* 硬伤3: choreo 陈旧触发、丢失唤醒、多 waiter、unregister 唤醒。 */
typedef struct {
    Scheduler* scheduler;
    int task_id;
    uint64_t timeout_us;
    int result;
} WaitArgs;
static void* wait_thread(void* arg) {
    WaitArgs* a = (WaitArgs*)arg;
    a->result = scheduler_choreo_wait(a->scheduler, a->task_id, a->timeout_us);
    return NULL;
}

static void test_choreo_stale_and_waiters(void) {
    SchedulerConfig config = SCHEDULER_CONFIG_DEFAULT;
    config.worker_thread_count = 1;
    Scheduler* scheduler = scheduler_create(&config);
    MessageBus* bus = message_bus_create("choreo-r2-test");
    CHECK(scheduler != NULL && bus != NULL, "create choreo r2");
    if (!scheduler || !bus) return;
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "choreo-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int id = scheduler_register_task_ex(scheduler, &task, "choreo-obs",
                                        SCHEDULER_DRIVE_OBSERVE);
    CHECK(id >= 0, "register choreo observe");
    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_choreo_trigger_on(scheduler, id, "r2/topic") == 0,
          "trigger on r2/topic");
    CHECK(scheduler_choreo_trigger_on(scheduler, id, "r2/topic2") == 0,
          "second trigger topic on same entry");
    CHECK(task_start(&task) == 0, "start choreo observe task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);

    int payload = 1;
    /* Publish while stopped: dropped+missed, never queued stale. */
    message_bus_publish(bus, "r2/topic", "test", &payload, sizeof(payload));
    usleep(10000);
    CHECK(scheduler_start(scheduler) == 0, "start choreo scheduler");
    CHECK(scheduler_choreo_wait(scheduler, id, 60000) == -1,
          "no stale trigger after start");
    message_bus_publish(bus, "r2/topic2", "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, id, 1000000) == 0,
          "second topic wakes waiter");

    /* Pending then stop/start: cleared, not delivered stale. */
    message_bus_publish(bus, "r2/topic", "test", &payload, sizeof(payload));
    usleep(10000);
    scheduler_stop(scheduler);
    CHECK(scheduler_start(scheduler) == 0, "restart choreo scheduler");
    CHECK(scheduler_choreo_wait(scheduler, id, 60000) == -1,
          "pending trigger cleared by stop, no stale wakeup");

    /* Exactly one of two waiters consumes one trigger. */
    WaitArgs w1 = { scheduler, id, 400000, -99 };
    WaitArgs w2 = { scheduler, id, 400000, -99 };
    pthread_t wt1, wt2;
    pthread_create(&wt1, NULL, wait_thread, &w1);
    pthread_create(&wt2, NULL, wait_thread, &w2);
    usleep(50000);
    message_bus_publish(bus, "r2/topic", "test", &payload, sizeof(payload));
    pthread_join(wt1, NULL);
    pthread_join(wt2, NULL);
    CHECK((w1.result == 0) + (w2.result == 0) == 1 &&
          (w1.result == -1) + (w2.result == -1) == 1,
          "one trigger consumed by exactly one waiter");

    /* Stop broadcasts to all blocked waiters. */
    WaitArgs w3 = { scheduler, id, 0, -99 };
    WaitArgs w4 = { scheduler, id, 0, -99 };
    pthread_create(&wt1, NULL, wait_thread, &w3);
    pthread_create(&wt2, NULL, wait_thread, &w4);
    usleep(50000);
    scheduler_stop(scheduler);
    pthread_join(wt1, NULL);
    pthread_join(wt2, NULL);
    CHECK(w3.result == -2 && w4.result == -2,
          "stop wakes all choreo waiters with -2");

    /* Unregister wakes waiter. */
    CHECK(scheduler_start(scheduler) == 0, "restart for unregister wake");
    WaitArgs w5 = { scheduler, id, 0, -99 };
    pthread_create(&wt1, NULL, wait_thread, &w5);
    usleep(50000);
    CHECK(scheduler_unregister_task(scheduler, id) == 0, "unregister choreo");
    pthread_join(wt1, NULL);
    CHECK(w5.result == -2, "unregister wakes waiter with -2");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    CHECK(task_stop(&task) == 0, "stop choreo task");
    CHECK(task_base_destroy(&task) == 0, "destroy choreo task");
}

/* choreo rate 门 + shed 不烧 rate 槽（消费顺序）。 */
static void test_choreo_rate_and_shed_order(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus = message_bus_create("choreo-rate-test");
    CHECK(scheduler != NULL && bus != NULL, "create choreo rate");
    if (!scheduler || !bus) return;
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_LOW, "choreo-rate");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int id = scheduler_register_task_ex(scheduler, &task, "choreo-rate",
                                        SCHEDULER_DRIVE_OBSERVE);
    CHECK(id >= 0, "register choreo rate");
    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_choreo_trigger_on(scheduler, id, "r2/rate") == 0,
          "trigger r2/rate");
    CHECK(scheduler_set_params(scheduler, id, TASK_PRIORITY_LOW, 0, 5.0) == 0,
          "set 5Hz rate");
    CHECK(scheduler_set_execution_budget(scheduler, id, 100) == 0,
          "set budget");
    CHECK(task_start(&task) == 0, "start choreo rate task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(scheduler_start(scheduler) == 0, "start rate scheduler");
    int payload = 1;

    /* Overrun arms shed; first trigger shed, rate slot untouched. */
    CHECK(scheduler_record_execution(scheduler, id, 200) == 0, "arm shed");
    message_bus_publish(bus, "r2/rate", "test", &payload, sizeof(payload));
    usleep(10000);
    SchedulerTaskStats stats;
    scheduler_get_task_stats(scheduler, id, &stats);
    CHECK(stats.shed_count == 1, "first trigger shed once");
    message_bus_publish(bus, "r2/rate", "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, id, 500000) == 0,
          "shed trigger did not burn rate slot");

    /* Rate gate: immediate second trigger missed, later one fires. */
    message_bus_publish(bus, "r2/rate", "test", &payload, sizeof(payload));
    usleep(10000);
    ChoreoStats cs;
    scheduler_get_choreo_stats(scheduler, id, &cs);
    uint64_t missed_before = cs.triggers_missed;
    CHECK(missed_before >= 2, "rate-denied trigger counted missed");
    usleep(250000);
    message_bus_publish(bus, "r2/rate", "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, id, 500000) == 0,
          "trigger fires after rate period");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    CHECK(task_stop(&task) == 0, "stop rate task");
    CHECK(task_base_destroy(&task) == 0, "destroy rate task");
}

/* CHOREO 派发模式：无触发不派发，触发派发，停机触发不陈旧。 */
static void test_choreo_dispatch_mode(void) {
    SchedulerConfig config = SCHEDULER_CONFIG_DEFAULT;
    config.worker_thread_count = 1;
    config.mode = SCHEDULER_MODE_CHOREO;
    Scheduler* scheduler = scheduler_create(&config);
    MessageBus* bus = message_bus_create("choreo-dispatch-test");
    CHECK(scheduler != NULL && bus != NULL, "create choreo dispatch");
    if (!scheduler || !bus) return;
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "choreo-disp");
    int id = scheduler_register_task(scheduler, &task, "choreo-disp");
    CHECK(id >= 0, "register choreo dispatch");
    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_choreo_trigger_on(scheduler, id, "r2/disp") == 0,
          "trigger r2/disp");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);

    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t thread;
    pthread_create(&thread, NULL, run_loop, &rl);
    usleep(60000);
    CHECK(atomic_load(&lifecycle_runs) == 0,
          "choreo dispatch: no trigger, no dispatch");
    int payload = 1;
    message_bus_publish(bus, "r2/disp", "test", &payload, sizeof(payload));
    for (int i = 0; i < 200 && atomic_load(&lifecycle_runs) == 0; i++)
        usleep(1000);
    CHECK(atomic_load(&lifecycle_runs) >= 1, "choreo trigger dispatches");
    scheduler_stop(scheduler);
    pthread_join(thread, NULL);
    unsigned runs = atomic_load(&lifecycle_runs);
    message_bus_publish(bus, "r2/disp", "test", &payload, sizeof(payload));
    usleep(10000);
    CHECK(run_loop_for(scheduler, 50000) == 0, "choreo dispatch restart");
    CHECK(atomic_load(&lifecycle_runs) == runs,
          "stopped-period trigger not dispatched stale");
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    task_stop(&task);
    CHECK(task_base_destroy(&task) == 0, "destroy choreo dispatch task");
}

/* initialize 语义 + 无 execute 拒绝。 */
static atomic_uint init_calls;
static atomic_uint cleanup_calls;
static atomic_int init_ret;
static int run_init_task(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&lifecycle_runs, 1);
    return 0;
}
static int init_fn(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&init_calls, 1);
    return atomic_load(&init_ret);
}
static void cleanup_fn(TaskBase* task) {
    (void)task;
    atomic_fetch_add(&cleanup_calls, 1);
}
static const TaskInterface init_vtable = {
    .initialize = init_fn, .execute = run_init_task, .cleanup = cleanup_fn
};
static const TaskInterface no_execute_vtable = { .initialize = init_fn };

static void test_initialize_semantics(void) {
    TaskBase task;
    init_task(&task, &init_vtable, TASK_PRIORITY_NORMAL, "initfail");
    atomic_store(&init_calls, 0);
    atomic_store(&cleanup_calls, 0);
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&init_ret, -5);
    CHECK(task_start(&task) == -5,
          "initialize failure returned explicitly by task_start");
    CHECK(task_get_state(&task) == TASK_STATE_ERROR,
          "initialize failure lands ERROR");
    CHECK(atomic_load(&lifecycle_runs) == 0, "execute not run after init fail");
    CHECK(atomic_load(&cleanup_calls) == 0,
          "cleanup not called on initialize failure");

    atomic_store(&init_ret, 0);
    CHECK(task_restart(&task) == 0, "restart after init failure");
    for (int i = 0; i < 200 && atomic_load(&lifecycle_runs) == 0; i++)
        usleep(1000);
    CHECK(task_stop(&task) == 0, "stop init task");
    CHECK(atomic_load(&init_calls) == 2, "initialize once per lifecycle");
    CHECK(atomic_load(&cleanup_calls) == 1,
          "cleanup after successful initialize");
    CHECK(task_base_destroy(&task) == 0, "destroy init task");

    TaskBase noexec;
    init_task(&noexec, &no_execute_vtable, TASK_PRIORITY_NORMAL, "noexec");
    CHECK(task_start(&noexec) == ERR_INVALID_PARAM,
          "no-execute task_start refused");
    CHECK(task_get_state(&noexec) == TASK_STATE_INITIALIZED,
          "no-execute refusal leaves state INITIALIZED");
    CHECK(task_base_destroy(&noexec) == 0, "destroy noexec");

    /* Scheduler dispatch: initialize once, cleanup on stop. */
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create init dispatch scheduler");
    if (!scheduler) return;
    TaskBase dtask;
    init_task(&dtask, &init_vtable, TASK_PRIORITY_NORMAL, "initdisp");
    atomic_store(&init_calls, 0);
    atomic_store(&cleanup_calls, 0);
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&init_ret, 0);
    CHECK(scheduler_register_task(scheduler, &dtask, "initdisp") >= 0,
          "register init dispatch");
    CHECK(run_loop_for(scheduler, 60000) == 0, "init dispatch run");
    CHECK(atomic_load(&lifecycle_runs) > 1, "dispatch executes repeatedly");
    CHECK(atomic_load(&init_calls) == 1,
          "scheduler initialize exactly once across dispatches");
    CHECK(task_stop(&dtask) == 0, "stop init dispatch task");
    CHECK(atomic_load(&cleanup_calls) == 1,
          "scheduler-driven cleanup on stop");
    scheduler_destroy(scheduler);
    CHECK(task_base_destroy(&dtask) == 0, "destroy init dispatch task");

    /* Scheduler dispatch initialize failure: ERROR, no execute. */
    Scheduler* scheduler2 = make_scheduler();
    TaskBase ftask;
    init_task(&ftask, &init_vtable, TASK_PRIORITY_NORMAL, "initdispfail");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&init_ret, -3);
    int fid = scheduler_register_task(scheduler2, &ftask, "initdispfail");
    CHECK(fid >= 0, "register init fail dispatch");
    CHECK(run_loop_for(scheduler2, 60000) == 0, "init fail run");
    CHECK(task_get_state(&ftask) == TASK_STATE_ERROR,
          "dispatch initialize failure lands ERROR");
    CHECK(atomic_load(&lifecycle_runs) == 0,
          "dispatch execute not run after init fail");
    SchedulerTaskStats fstats;
    scheduler_get_task_stats(scheduler2, fid, &fstats);
    CHECK(fstats.dispatch_count == 0,
          "init-failed dispatch not counted as executed dispatch");
    scheduler_destroy(scheduler2);
    CHECK(task_base_destroy(&ftask) == 0, "destroy init fail task");
    atomic_store(&init_ret, 0);
}

/* ABI 握手 + init/destroy 守卫 + SM 强制对齐。 */
static void test_abi_and_destroy_guards(void) {
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "guard");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    task.struct_size += 8;
    CHECK(task_start(&task) == ERR_INVALID_PARAM,
          "struct_size handshake mismatch refused");
    task.struct_size -= 8;
    CHECK(task_start(&task) == 0, "start guard task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(task_base_destroy(&task) == ERR_BUSY,
          "destroy of running task refused");
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "guard");
    CHECK(task_base_init(&task, &blocking_vtable, &cfg) == ERR_BUSY,
          "re-init of running task refused");
    CHECK(task_stop(&task) == 0, "stop guard task");
    CHECK(task_base_destroy(&task) == 0, "destroy stopped task");
    CHECK(task_base_destroy(&task) == ERR_INVALID_PARAM,
          "double destroy explicit");
    CHECK(task_base_init(&task, &blocking_vtable, &cfg) == 0,
          "re-init after destroy");
    CHECK(task_stop(&task) == 0, "stop INITIALIZED task");
    CHECK(task.sm.current == SM_STATE_STOPPED,
          "SM projection force-aligned INITIALIZED->STOPPED");
    CHECK(task.sm_mirror_reject_count >= 1, "mirror reject counted");
    CHECK(task_base_destroy(&task) == 0, "destroy guard task again");
}

/* task_manager 通知按实际落点。 */
static TaskState notify_old;
static TaskState notify_new;
static atomic_uint notify_count;
static void record_notify(const char* name, TaskState old_s, TaskState new_s,
                          void* user_data) {
    (void)name; (void)user_data;
    notify_old = old_s;
    notify_new = new_s;
    atomic_fetch_add(&notify_count, 1);
}

static void test_manager_notify_actual(void) {
    TaskManager* mgr = task_manager_create();
    CHECK(mgr != NULL, "create manager");
    if (!mgr) return;
    task_manager_set_event_callback(mgr, record_notify, NULL);
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "mgrtask");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 5);
    atomic_store(&notify_count, 0);
    CHECK(task_manager_register(mgr, &task, "mgrtask") == 0, "manager register");
    CHECK(task_manager_register(mgr, &task, "mgrtask2") == ERR_BUSY,
          "manager duplicate task refused");
    CHECK(task_manager_start_task(mgr, "mgrtask") == 0, "manager start");
    CHECK(notify_new == TASK_STATE_RUNNING, "notify actual RUNNING");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(task_manager_stop_task(mgr, "mgrtask") == 0, "manager stop");
    CHECK(notify_new == TASK_STATE_ERROR,
          "notify actual ERROR landing, not assumed STOPPED");
    CHECK(task_manager_unregister(mgr, "mgrtask") == 0, "manager unregister");
    CHECK(task_base_destroy(&task) == 0, "destroy manager task");

    TaskBase ftask;
    init_task(&ftask, &init_vtable, TASK_PRIORITY_NORMAL, "mgrinitfail");
    atomic_store(&init_ret, -5);
    CHECK(task_manager_register(mgr, &ftask, "mgrinitfail") == 0,
          "manager register initfail");
    CHECK(task_manager_start_task(mgr, "mgrinitfail") == -5,
          "manager start surfaces initialize failure");
    CHECK(notify_new == TASK_STATE_ERROR,
          "notify actual ERROR on initialize failure");
    atomic_store(&init_ret, 0);
    CHECK(task_manager_unregister(mgr, "mgrinitfail") == 0,
          "manager unregister initfail");
    CHECK(task_base_destroy(&ftask) == 0, "destroy manager initfail");
    task_manager_destroy(mgr);
}

/* quota 拒绝 latch + worker shed/rate 消费顺序。 */
static void test_quota_latch_and_gate_order(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create quota scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &lifecycle_vtable, TASK_PRIORITY_NORMAL, "quota1");
    int id = scheduler_register_task(scheduler, &task, "quota1");
    CHECK(id >= 0, "register quota1");
    ResourceQuota quota = { .max_execution_count = 1 };
    CHECK(scheduler_set_quota(scheduler, id, &quota) == 0, "set quota 1");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);
    CHECK(run_loop_for(scheduler, 80000) == 0, "quota run");
    CHECK(atomic_load(&lifecycle_runs) == 1, "quota allows exactly one");
    SchedulerTaskStats stats;
    scheduler_get_task_stats(scheduler, id, &stats);
    CHECK(stats.quota_denied_count == 1,
          "quota denial counted once per episode, not per scan spin");
    scheduler_destroy(scheduler);
    task_stop(&task);
    CHECK(task_base_destroy(&task) == 0, "destroy quota task");

    /* Rate denial must not consume the armed shed. */
    Scheduler* scheduler2 = make_scheduler();
    TaskBase low;
    init_task(&low, &slow_low_vtable, TASK_PRIORITY_LOW, "gateorder");
    int lid = scheduler_register_task(scheduler2, &low, "gateorder");
    CHECK(lid >= 0, "register gateorder");
    CHECK(scheduler_set_execution_budget(scheduler2, lid, 100) == 0,
          "set gateorder budget");
    CHECK(scheduler_set_params(scheduler2, lid, TASK_PRIORITY_LOW, 0, 2.0) == 0,
          "set gateorder 2Hz");
    atomic_store(&low_runs, 0);
    CHECK(run_loop_for(scheduler2, 120000) == 0, "gateorder first run");
    scheduler_get_task_stats(scheduler2, lid, &stats);
    CHECK(stats.dispatch_count == 1, "gateorder dispatched once");
    CHECK(stats.budget_overrun_count == 1, "gateorder overrun armed shed");
    CHECK(stats.shed_count == 0,
          "rate-denied scans did not consume shed");
    CHECK(scheduler_set_params(scheduler2, lid, TASK_PRIORITY_LOW, 0, 0) == 0,
          "clear gateorder rate");
    CHECK(run_loop_for(scheduler2, 80000) == 0, "gateorder second run");
    scheduler_get_task_stats(scheduler2, lid, &stats);
    CHECK(stats.shed_count >= 1, "shed consumed on next eligible dispatch");
    CHECK(stats.dispatch_count > 1, "dispatch resumes after shed");
    scheduler_destroy(scheduler2);
    task_stop(&low);
    CHECK(task_base_destroy(&low) == 0, "destroy gateorder task");
}


/* ── ② R3：unregister/destroy/initialize 寿命收口 ─────────── */

/* H1: DISPATCH execute 中 unregister ERR_BUSY 无副作用；
 * OBSERVE 运行中 detach 后转 DISPATCH 被 lease 记账挡住。 */
static void test_unregister_inflight(void) {
    Scheduler* scheduler = make_scheduler();
    Scheduler* other = make_scheduler();
    CHECK(scheduler != NULL && other != NULL, "create unregister schedulers");
    if (!scheduler || !other) return;
    TaskBase task;
    init_task(&task, &gated_vtable, TASK_PRIORITY_NORMAL, "unreg-disp");
    int id = scheduler_register_task(scheduler, &task, "unreg-disp");
    CHECK(id >= 0, "register unregister-dispatch");
    gate_reset(0);
    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t rl_thread;
    pthread_create(&rl_thread, NULL, run_loop, &rl);
    gate_wait_entered();  /* DISPATCH execute in flight */
    CHECK(scheduler_unregister_task(scheduler, id) == ERR_BUSY,
          "unregister during DISPATCH execute refused ERR_BUSY");
    CHECK(task_get_drive_owner(&task) == TASK_DRIVE_SCHEDULER_DISPATCH,
          "ownership retained after refused unregister");
    CHECK(scheduler_task_count(scheduler) == 1,
          "entry still active after refused unregister");
    CHECK(scheduler_register_task(other, &task, "unreg-other") == ERR_BUSY,
          "second scheduler still refused during execute");
    CHECK(task_base_destroy(&task) == ERR_BUSY,
          "destroy during DISPATCH execute refused");
    CHECK(task_get_drive_owner(&task) == TASK_DRIVE_SCHEDULER_DISPATCH,
          "ownership retained after refused destroy");
    gate_open();
    scheduler_stop(scheduler);
    pthread_join(rl_thread, NULL);
    CHECK(task_stop(&task) == 0, "stop unregister-dispatch task");
    CHECK(scheduler_unregister_task(scheduler, id) == 0,
          "unregister after stop succeeds");
    scheduler_destroy(scheduler);
    scheduler_destroy(other);
    CHECK(task_base_destroy(&task) == 0, "destroy unregister-dispatch");

    /* OBSERVE: detach while own thread executes, DISPATCH claim
     * blocked until thread ends+reaped; never two executes. */
    Scheduler* obs_sched = make_scheduler();
    Scheduler* disp_sched = make_scheduler();
    TaskBase otask;
    init_task(&otask, &gated_vtable, TASK_PRIORITY_NORMAL, "unreg-obs");
    int oid = scheduler_register_task_ex(obs_sched, &otask, "unreg-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(oid >= 0, "register unregister-observe");
    gate_reset(0);
    CHECK(scheduler_start(obs_sched) == 0, "start observe scheduler");
    CHECK(task_start(&otask) == 0, "start observe own thread");
    gate_wait_entered();  /* own-thread execute in flight */
    CHECK(scheduler_unregister_task(obs_sched, oid) == 0,
          "OBSERVE unregister while running detaches");
    CHECK(task_get_drive_owner(&otask) == TASK_DRIVE_NONE,
          "observe ownership released on detach");
    CHECK(scheduler_register_task(disp_sched, &otask, "unreg-obs-disp") ==
              ERR_BUSY,
          "DISPATCH claim refused while own execute in flight");
    CHECK(atomic_load(&conc_max) == 1, "never two concurrent executes");
    gate_open();
    CHECK(task_stop(&otask) == 0, "stop observe task (reaps thread)");
    int did = scheduler_register_task(disp_sched, &otask, "unreg-obs-disp");
    CHECK(did >= 0, "DISPATCH claim after own thread reaped");
    CHECK(task_lifecycle_reset(&otask) == 0, "reset for dispatch");
    gate_reset(0);
    gate_open();
    CHECK(run_loop_for(disp_sched, 50000) == 0, "dispatch after handover");
    CHECK(atomic_load(&lifecycle_runs) >= 1, "handover dispatch executes");
    CHECK(atomic_load(&conc_max) == 1, "handover still single execute");
    scheduler_stop(obs_sched);
    scheduler_destroy(obs_sched);
    scheduler_destroy(disp_sched);
    task_stop(&otask);
    CHECK(task_base_destroy(&otask) == 0, "destroy unregister-observe");
}

/* destroy 单 claim：并发双 destroy 一胜一拒；运行中 destroy
 * 无副作用。 */
typedef struct { TaskBase* task; int result; } DestroyArgs;
static void* destroy_thread(void* arg) {
    DestroyArgs* a = (DestroyArgs*)arg;
    pthread_barrier_wait(&test_barrier);
    a->result = task_base_destroy(a->task);
    return NULL;
}

static void test_destroy_single_claim(void) {
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "dbl-destroy");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    CHECK(task_start(&task) == 0, "start double-destroy task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(task_base_destroy(&task) == ERR_BUSY,
          "destroy running task refused");
    CHECK(task_get_state(&task) == TASK_STATE_RUNNING,
          "refused destroy leaves state untouched");
    CHECK(task_stop(&task) == 0, "stop double-destroy task");

    DestroyArgs d1 = { &task, -99 }, d2 = { &task, -99 };
    pthread_t t1, t2;
    pthread_barrier_init(&test_barrier, NULL, 2);
    pthread_create(&t1, NULL, destroy_thread, &d1);
    pthread_create(&t2, NULL, destroy_thread, &d2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    pthread_barrier_destroy(&test_barrier);
    int wins = (d1.result == 0) + (d2.result == 0);
    int refused = (d1.result == ERR_BUSY || d1.result == ERR_INVALID_PARAM) +
                  (d2.result == ERR_BUSY || d2.result == ERR_INVALID_PARAM);
    CHECK(wins == 1 && refused == 1,
          "concurrent double destroy: exactly one wins");
}

/* initialize 重入显式 ERR_BUSY（不自死锁）；慢 initialize 不堵
 * stop，stop 竞态下 start 不建线程。 */
static atomic_int reentry_results[4];
static int init_reenter(TaskBase* task) {
    atomic_store(&reentry_results[0], task_stop(task));
    atomic_store(&reentry_results[1], task_start(task));
    atomic_store(&reentry_results[2],
                 task_transition_state(task, TASK_STATE_STOPPED));
    atomic_store(&reentry_results[3], task_base_destroy(task));
    return 0;
}
static const TaskInterface reentry_vtable = {
    .initialize = init_reenter, .execute = run_init_task,
    .cleanup = cleanup_fn
};

static atomic_int slow_init_entered;
static atomic_int slow_init_release;
static int init_slow(TaskBase* task) {
    (void)task;
    atomic_store(&slow_init_entered, 1);
    while (!atomic_load(&slow_init_release)) usleep(1000);
    return 0;
}
static const TaskInterface slow_init_vtable = {
    .initialize = init_slow, .execute = run_init_task,
    .cleanup = cleanup_fn
};
typedef struct { TaskBase* task; int result; atomic_int done; } StartTaskArgs;
static void* start_task_thread(void* arg) {
    StartTaskArgs* a = (StartTaskArgs*)arg;
    a->result = task_start(a->task);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_initialize_reentry_and_slow(void) {
    TaskBase task;
    init_task(&task, &reentry_vtable, TASK_PRIORITY_NORMAL, "reentry");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&cleanup_calls, 0);
    CHECK(task_start(&task) == 0, "start reentry task");
    for (int i = 0; i < 4; i++)
        CHECK(atomic_load(&reentry_results[i]) == ERR_BUSY,
              "initialize reentry refused ERR_BUSY, no self-deadlock");
    for (int i = 0; i < 200 && atomic_load(&lifecycle_runs) == 0; i++)
        usleep(1000);
    CHECK(task_stop(&task) == 0, "stop reentry task");
    CHECK(task_base_destroy(&task) == 0, "destroy reentry task");

    TaskBase slow;
    init_task(&slow, &slow_init_vtable, TASK_PRIORITY_NORMAL, "slowinit");
    atomic_store(&slow_init_entered, 0);
    atomic_store(&slow_init_release, 0);
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&cleanup_calls, 0);
    StartTaskArgs sa = { .task = &slow, .result = -99, .done = 0 };
    pthread_t st;
    pthread_create(&st, NULL, start_task_thread, &sa);
    for (int i = 0; i < 500 && !atomic_load(&slow_init_entered); i++)
        usleep(1000);
    CHECK(atomic_load(&slow_init_entered) == 1, "slow initialize entered");
    CHECK(task_get_state(&slow) == TASK_STATE_RUNNING,
          "state query not blocked by slow initialize");
    StopArgs stop_a = { .task = &slow, .result = -1, .done = 0 };
    pthread_t stop_t;
    pthread_create(&stop_t, NULL, stop_thread, &stop_a);
    for (int i = 0; i < 500 && task_get_state(&slow) != TASK_STATE_STOPPING; i++)
        usleep(1000);
    CHECK(task_get_state(&slow) == TASK_STATE_STOPPING,
          "stop transitions while initialize still blocked");
    atomic_store(&slow_init_release, 1);
    pthread_join(st, NULL);
    pthread_join(stop_t, NULL);
    CHECK(sa.result == ERR_BUSY,
          "start racing stop during initialize creates no thread");
    CHECK(stop_a.result == 0, "stop during initialize completes");
    CHECK(task_get_state(&slow) == TASK_STATE_STOPPED,
          "slow-init task lands STOPPED");
    CHECK(atomic_load(&lifecycle_runs) == 0,
          "execute never ran when stop raced initialize");
    CHECK(atomic_load(&cleanup_calls) == 1,
          "cleanup exactly once after raced initialize");
    CHECK(task_base_destroy(&slow) == 0, "destroy slow-init task");
}

/* scheduler_destroy drains in-flight choreo waiters; OBSERVE
 * task keeps running detached, DISPATCH claim stays blocked. */
typedef struct { Scheduler* scheduler; atomic_int done; } DestroySchedArgs;
static void* destroy_sched_thread(void* arg) {
    DestroySchedArgs* a = (DestroySchedArgs*)arg;
    scheduler_destroy(a->scheduler);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_scheduler_destroy_drains_waiter(void) {
    Scheduler* scheduler = make_scheduler();
    Scheduler* other = make_scheduler();
    CHECK(scheduler != NULL && other != NULL, "create drain schedulers");
    if (!scheduler || !other) return;
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "drain-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int id = scheduler_register_task_ex(scheduler, &task, "drain-obs",
                                        SCHEDULER_DRIVE_OBSERVE);
    CHECK(id >= 0, "register drain observe");
    CHECK(scheduler_start(scheduler) == 0, "start drain scheduler");
    CHECK(task_start(&task) == 0, "start drain task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);

    WaitArgs w = { scheduler, id, 0, -99 };
    pthread_t wt;
    pthread_create(&wt, NULL, wait_thread, &w);
    usleep(50000);  /* waiter blocked inside choreo_wait */
    DestroySchedArgs da = { .scheduler = scheduler, .done = 0 };
    pthread_t dt;
    pthread_create(&dt, NULL, destroy_sched_thread, &da);
    pthread_join(dt, NULL);
    pthread_join(wt, NULL);
    CHECK(atomic_load(&da.done) == 1, "scheduler_destroy completes");
    CHECK(w.result == -3,
          "destroy wakes in-flight waiter with terminal -3");
    CHECK(task_get_state(&task) == TASK_STATE_RUNNING,
          "OBSERVE task survives scheduler destroy detached");
    CHECK(scheduler_register_task(other, &task, "drain-disp") == ERR_BUSY,
          "DISPATCH claim blocked while detached thread runs");
    CHECK(task_stop(&task) == 0, "stop drained task");
    scheduler_destroy(other);
    CHECK(task_base_destroy(&task) == 0, "destroy drained task");
}

/* choreo OBSERVE rate: trigger with no waiter burns no slot. */
static void test_choreo_rate_consume_at_wait(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus = message_bus_create("choreo-rate-wait-test");
    CHECK(scheduler != NULL && bus != NULL, "create rate-wait");
    if (!scheduler || !bus) return;
    TaskBase task;
    init_task(&task, &blocking_vtable, TASK_PRIORITY_NORMAL, "rate-wait");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int id = scheduler_register_task_ex(scheduler, &task, "rate-wait",
                                        SCHEDULER_DRIVE_OBSERVE);
    CHECK(id >= 0, "register rate-wait");
    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_choreo_trigger_on(scheduler, id, "r3/rate") == 0,
          "trigger r3/rate");
    CHECK(scheduler_set_params(scheduler, id, TASK_PRIORITY_NORMAL, 0, 5.0) == 0,
          "set rate-wait 5Hz");
    CHECK(task_start(&task) == 0, "start rate-wait task");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    CHECK(scheduler_start(scheduler) == 0, "start rate-wait scheduler");
    int payload = 1;
    message_bus_publish(bus, "r3/rate", "test", &payload, sizeof(payload));
    usleep(250000);  /* pending sits; slot must not be burned yet */
    CHECK(scheduler_choreo_wait(scheduler, id, 500000) == 0,
          "pending trigger consumed after delay");
    message_bus_publish(bus, "r3/rate", "test", &payload, sizeof(payload));
    usleep(10000);
    CHECK(scheduler_choreo_wait(scheduler, id, 60000) == -1,
          "immediate retrigger rate-denied (slot taken at wait)");
    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    CHECK(task_stop(&task) == 0, "stop rate-wait task");
    CHECK(task_base_destroy(&task) == 0, "destroy rate-wait task");
}

/* ── ② R4：destroying 覆盖全部入口 + 双 destroy 输家语义 ─── */

/* destroy 在途（DISPATCH execute 阻塞、destroy 卡在 join）时
 * start/register/run_loop/unregister/set_X/trigger_on 全
 * ERR_BUSY、choreo_wait 终局 -3；并发第二 destroy 等待赢家，
 * 不静默提前返回。 */
static void test_destroying_covers_entries(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create destroying-entries scheduler");
    if (!scheduler) return;
    TaskBase gated, observe, newcomer;
    init_task(&gated, &gated_vtable, TASK_PRIORITY_NORMAL, "dstry-gated");
    init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL, "dstry-obs");
    init_task(&newcomer, &blocking_vtable, TASK_PRIORITY_NORMAL, "dstry-new");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int gid = scheduler_register_task(scheduler, &gated, "dstry-gated");
    int oid = scheduler_register_task_ex(scheduler, &observe, "dstry-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(gid >= 0 && oid >= 0, "register destroying-entries tasks");
    gate_reset(0);
    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t rl_thread;
    pthread_create(&rl_thread, NULL, run_loop, &rl);
    gate_wait_entered();  /* DISPATCH execute in flight */

    DestroySchedArgs d1 = { .scheduler = scheduler, .done = 0 };
    pthread_t dt1;
    pthread_create(&dt1, NULL, destroy_sched_thread, &d1);
    /* Poll start until the destroy claim lands: before it, start
     * is idempotent 0; after it, ERR_BUSY (never revival). */
    int start_rc = 0;
    for (int i = 0; i < 500 && start_rc != ERR_BUSY; i++) {
        start_rc = scheduler_start(scheduler);
        if (start_rc != ERR_BUSY) usleep(1000);
    }
    CHECK(start_rc == ERR_BUSY, "start during destroy refused ERR_BUSY");
    CHECK(scheduler_register_task(scheduler, &newcomer, "dstry-new") ==
              ERR_BUSY,
          "register during destroy refused ERR_BUSY");
    CHECK(task_get_drive_owner(&newcomer) == TASK_DRIVE_NONE,
          "refused register claims no ownership");
    CHECK(scheduler_run_loop(scheduler) == ERR_BUSY,
          "run_loop during destroy refused ERR_BUSY");
    CHECK(scheduler_unregister_task(scheduler, gid) == ERR_BUSY,
          "unregister during destroy refused ERR_BUSY");
    /* R5: -3 is bound to sealed.  During an undecided destroy
     * attempt a short-timeout waiter times out plainly (-1),
     * never terminal; a blocked waiter parks on the outcome
     * and takes -3 only once destroy seals. */
    CHECK(scheduler_choreo_wait(scheduler, oid, 1000) == -1,
          "choreo_wait timeout during destroy attempt is -1, not -3");
    WaitArgs late_waiter = { scheduler, oid, 0, -99 };
    pthread_t late_wt;
    pthread_create(&late_wt, NULL, wait_thread, &late_waiter);
    ChoreoStats dstry_stats;
    scheduler_get_choreo_stats(scheduler, oid, &dstry_stats);
    CHECK(dstry_stats.triggers_fired == 0 &&
          dstry_stats.triggers_missed == 0,
          "get_choreo_stats during destroy returns zeroed stats");
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r4/topic") ==
              ERR_BUSY,
          "trigger_on during destroy refused ERR_BUSY");
    CHECK(scheduler_set_params(scheduler, gid, TASK_PRIORITY_NORMAL,
                               0, 0.0) == ERR_BUSY,
          "set_params during destroy refused ERR_BUSY");
    CHECK(scheduler_task_count(scheduler) == 0,
          "task_count during destroy is 0");

    /* Second destroy must wait for the winner, not return early
     * while the scheduler is still alive. */
    DestroySchedArgs d2 = { .scheduler = scheduler, .done = 0 };
    pthread_t dt2;
    pthread_create(&dt2, NULL, destroy_sched_thread, &d2);
    usleep(100000);
    CHECK(atomic_load(&d1.done) == 0 && atomic_load(&d2.done) == 0,
          "both destroys wait while execute gate is blocked");
    gate_open();
    pthread_join(dt1, NULL);
    pthread_join(dt2, NULL);
    pthread_join(rl_thread, NULL);
    pthread_join(late_wt, NULL);
    CHECK(late_waiter.result == -3,
          "waiter parked on destroy outcome takes -3 at seal");
    CHECK(atomic_load(&d1.done) == 1 && atomic_load(&d2.done) == 1,
          "both destroys return after destruction completes");
    CHECK(task_get_drive_owner(&gated) == TASK_DRIVE_NONE,
          "gated ownership released by destroy");
    CHECK(task_get_drive_owner(&observe) == TASK_DRIVE_NONE,
          "observe ownership released by destroy");
    task_stop(&gated);
    CHECK(task_base_destroy(&gated) == 0, "destroy dstry-gated");
    CHECK(task_base_destroy(&observe) == 0, "destroy dstry-obs");
    CHECK(task_base_destroy(&newcomer) == 0, "destroy dstry-new");
}

/* Detached OBSERVE wait loop: -3 is the terminal signal; the
 * loop exits and never retries the freed scheduler. */
static Scheduler* g_obs_sched;
static atomic_int g_obs_id;
static atomic_int g_obs_terminal;
static int run_observe_wait_loop(TaskBase* task) {
    (void)task;
    for (;;) {
        int rc = scheduler_choreo_wait(g_obs_sched,
                                       atomic_load(&g_obs_id), 5000000);
        if (rc == -3) {
            atomic_store(&g_obs_terminal, 1);
            return 0;
        }
        /* -2 (stop) / -1 (timeout) / 0 (trigger): keep waiting. */
    }
}
static const TaskInterface observe_wait_vtable = {
    .execute = run_observe_wait_loop
};

static void test_observe_waiter_terminal_signal(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create terminal-signal scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &observe_wait_vtable, TASK_PRIORITY_NORMAL, "term-obs");
    int id = scheduler_register_task_ex(scheduler, &task, "term-obs",
                                        SCHEDULER_DRIVE_OBSERVE);
    CHECK(id >= 0, "register terminal observe");
    g_obs_sched = scheduler;
    atomic_store(&g_obs_id, id);
    atomic_store(&g_obs_terminal, 0);
    CHECK(scheduler_start(scheduler) == 0, "start terminal scheduler");
    CHECK(task_start(&task) == 0, "start terminal observe task");
    usleep(50000);  /* waiter blocked inside choreo_wait */
    scheduler_destroy(scheduler);
    for (int i = 0; i < 500 && !atomic_load(&g_obs_terminal); i++)
        usleep(1000);
    CHECK(atomic_load(&g_obs_terminal) == 1,
          "detached waiter exits loop on terminal -3");
    CHECK(task_get_drive_owner(&task) == TASK_DRIVE_NONE,
          "ownership released before free (observable terminal)");
    CHECK(task_stop(&task) == 0, "stop terminal task");
    CHECK(task_base_destroy(&task) == 0, "destroy terminal task");
}

/* Destroy from a worker execute fails loudly (cannot join
 * itself), claim is released, external destroy retry succeeds. */
static Scheduler* g_self_sched;
static atomic_int g_self_destroy_called;
static int run_self_destroy(TaskBase* task) {
    (void)task;
    if (!atomic_exchange(&g_self_destroy_called, 1))
        scheduler_destroy(g_self_sched);
    return 0;
}
static const TaskInterface self_destroy_vtable = {
    .execute = run_self_destroy
};

static void test_destroy_from_worker_retry(void) {
    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create self-destroy scheduler");
    if (!scheduler) return;
    TaskBase task;
    init_task(&task, &self_destroy_vtable, TASK_PRIORITY_NORMAL, "self-dstry");
    int id = scheduler_register_task(scheduler, &task, "self-dstry");
    CHECK(id >= 0, "register self-destroy task");
    g_self_sched = scheduler;
    atomic_store(&g_self_destroy_called, 0);
    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t rl_thread;
    pthread_create(&rl_thread, NULL, run_loop, &rl);
    for (int i = 0; i < 500 && !atomic_load(&g_self_destroy_called); i++)
        usleep(1000);
    CHECK(atomic_load(&g_self_destroy_called) == 1,
          "worker attempted destroy from execute");
    pthread_join(rl_thread, NULL);  /* stop initiated by attempt */
    scheduler_destroy(scheduler);   /* external retry succeeds */
    CHECK(task_get_drive_owner(&task) == TASK_DRIVE_NONE,
          "ownership released by external destroy retry");
    task_stop(&task);
    CHECK(task_base_destroy(&task) == 0, "destroy self-dstry task");
}

/* ── ② R5：-3 绑 sealed + lifecycle 等待者握手 ────────────── */

/* Failed destroy (worker self-destroy cannot join itself) must
 * not issue terminal -3: the OBSERVE waiter takes -2, ownership
 * is retained, the scheduler revives, and a later trigger still
 * wakes the wait loop.  External destroy then succeeds. */
static void test_failed_destroy_waiter_revives(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus = message_bus_create("failed-destroy-test");
    CHECK(scheduler != NULL && bus != NULL, "create failed-destroy");
    if (!scheduler || !bus) return;
    TaskBase dispatch, observe;
    init_task(&dispatch, &self_destroy_vtable, TASK_PRIORITY_NORMAL,
              "fail-dstry-disp");
    init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "fail-dstry-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int did = scheduler_register_task(scheduler, &dispatch, "fail-dstry-disp");
    int oid = scheduler_register_task_ex(scheduler, &observe, "fail-dstry-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(did >= 0 && oid >= 0, "register failed-destroy tasks");
    scheduler_set_choreo_bus(scheduler, bus);
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r5/topic") == 0,
          "trigger r5/topic");
    CHECK(task_start(&observe) == 0, "start failed-destroy observe");
    for (int i = 0; i < 200 && atomic_load(&blocking_entries) == 0; i++)
        usleep(1000);
    g_self_sched = scheduler;
    atomic_store(&g_self_destroy_called, 0);

    /* Waiter blocked before the destroy attempt. */
    CHECK(scheduler_start(scheduler) == 0, "start failed-destroy scheduler");
    WaitArgs w = { scheduler, oid, 0, -99 };
    pthread_t wt;
    pthread_create(&wt, NULL, wait_thread, &w);
    usleep(50000);

    RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
    pthread_t rl_thread;
    pthread_create(&rl_thread, NULL, run_loop, &rl);
    for (int i = 0; i < 500 && !atomic_load(&g_self_destroy_called); i++)
        usleep(1000);
    CHECK(atomic_load(&g_self_destroy_called) == 1,
          "worker attempted destroy from execute (will fail)");
    pthread_join(rl_thread, NULL);  /* attempt stops scheduler */
    pthread_join(wt, NULL);
    CHECK(w.result == -2,
          "failed destroy wakes waiter with -2, not terminal -3");
    CHECK(task_get_drive_owner(&observe) == TASK_DRIVE_SCHEDULER_OBSERVE,
          "observe ownership retained after failed destroy");

    /* Scheduler revives; the wait loop can consume a trigger. */
    CHECK(scheduler_start(scheduler) == 0,
          "scheduler revives after failed destroy");
    int payload = 1;
    message_bus_publish(bus, "r5/topic", "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, oid, 1000000) == 0,
          "trigger wakes waiter after revival");
    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);   /* external destroy succeeds */
    CHECK(task_get_drive_owner(&observe) == TASK_DRIVE_NONE,
          "ownership released by external destroy");
    message_bus_destroy(bus);
    CHECK(task_stop(&observe) == 0, "stop failed-destroy observe");
    task_stop(&dispatch);
    CHECK(task_base_destroy(&observe) == 0, "destroy fail-dstry-obs");
    CHECK(task_base_destroy(&dispatch) == 0, "destroy fail-dstry-disp");
}

typedef struct { Scheduler* scheduler; int result; atomic_int done; } StartSchedArgs;
static void* start_sched_thread(void* arg) {
    StartSchedArgs* a = (StartSchedArgs*)arg;
    a->result = scheduler_start(a->scheduler);
    atomic_store(&a->done, 1);
    return NULL;
}
typedef struct { Scheduler* scheduler; atomic_int done; } StopSchedArgs;
static void* stop_sched_thread(void* arg) {
    StopSchedArgs* a = (StopSchedArgs*)arg;
    scheduler_stop(a->scheduler);
    atomic_store(&a->done, 1);
    return NULL;
}

/* Destroy racing lifecycle_cv waiters (reviewer ASAN morphology):
 * stop claims STOPPING and blocks joining the gated worker,
 * start parks on lifecycle_cv, destroy claims and parks in its
 * own stop.  Releasing the gate must give: start ERR_BUSY (never
 * revival), stop returns, destroy frees only after every
 * entered caller (start/stop/run_loop) has left.  Under ASAN
 * this is the heap-use-after-free regression. */
static void test_destroy_races_lifecycle_waiters(void) {
    for (int iter = 0; iter < 20; iter++) {
        Scheduler* scheduler = make_scheduler();
        CHECK(scheduler != NULL, "create lifecycle-race scheduler");
        if (!scheduler) return;
        TaskBase gated, observe;
        init_task(&gated, &gated_vtable, TASK_PRIORITY_NORMAL, "lc-race");
        init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL,
                  "lc-race-obs");
        atomic_store(&blocking_entries, 0);
        atomic_store(&lifecycle_ret, 0);
        int gid = scheduler_register_task(scheduler, &gated, "lc-race");
        int oid = scheduler_register_task_ex(scheduler, &observe,
                                             "lc-race-obs",
                                             SCHEDULER_DRIVE_OBSERVE);
        CHECK(gid >= 0 && oid >= 0, "register lifecycle-race tasks");
        CHECK(task_start(&observe) == 0, "start lifecycle-race observe");
        gate_reset(0);
        RunLoopArgs rl = { .scheduler = scheduler, .result = -1 };
        pthread_t rl_thread;
        pthread_create(&rl_thread, NULL, run_loop, &rl);
        gate_wait_entered();  /* DISPATCH execute in flight */

        /* Waiter wake (-2) proves stop claimed STOPPING before
         * the start thread is spawned (no idempotent-0 race). */
        WaitArgs stop_witness = { scheduler, oid, 0, -99 };
        pthread_t witness_thread;
        pthread_create(&witness_thread, NULL, wait_thread, &stop_witness);
        usleep(50000);
        StopSchedArgs stop_args = { .scheduler = scheduler, .done = 0 };
        pthread_t stop_thread_id;
        pthread_create(&stop_thread_id, NULL, stop_sched_thread, &stop_args);
        pthread_join(witness_thread, NULL);
        CHECK(stop_witness.result == -2,
              "stop claimed STOPPING (waiter woken -2)");
        StartSchedArgs start_args = { .scheduler = scheduler, .result = -99,
                                 .done = 0 };
        pthread_t start_thread_id;
        pthread_create(&start_thread_id, NULL, start_sched_thread,
                       &start_args);
        usleep(30000);  /* start parks on lifecycle_cv */
        DestroySchedArgs d = { .scheduler = scheduler, .done = 0 };
        pthread_t dt;
        pthread_create(&dt, NULL, destroy_sched_thread, &d);
        /* task_count is 0 only once the destroy claim has landed. */
        for (int i = 0; i < 500 && scheduler_task_count(scheduler) != 0; i++)
            usleep(1000);
        CHECK(scheduler_task_count(scheduler) == 0,
              "destroy claim landed during lifecycle race");
        /* Start may already have woken on a lifecycle broadcast,
         * seen destroying and returned BUSY; stop/destroy must
         * still be parked on the gated worker join. */
        CHECK(atomic_load(&stop_args.done) == 0 &&
              atomic_load(&d.done) == 0,
              "stop/destroy parked while gate blocked");
        /* Check-then-act entries during the attempt refuse/zero. */
        ChoreoStats race_stats;
        scheduler_get_choreo_stats(scheduler, gid, &race_stats);
        CHECK(race_stats.triggers_fired == 0,
              "get_choreo_stats during destroy zeroed");
        scheduler_set_choreo_bus(scheduler, NULL);  /* refused, no crash */

        gate_open();
        pthread_join(dt, NULL);
        pthread_join(start_thread_id, NULL);
        pthread_join(stop_thread_id, NULL);
        pthread_join(rl_thread, NULL);
        CHECK(start_args.result == ERR_BUSY,
              "parked start refuses ERR_BUSY, never revives");
        CHECK(atomic_load(&stop_args.done) == 1 &&
              atomic_load(&d.done) == 1,
              "stop and destroy return after gate opens");
        CHECK(rl.result == 0, "run_loop returns cleanly in race");
        CHECK(task_get_drive_owner(&gated) == TASK_DRIVE_NONE,
              "ownership released in lifecycle race");
        task_stop(&gated);
        CHECK(task_stop(&observe) == 0, "stop lc-race observe");
        CHECK(task_base_destroy(&gated) == 0, "destroy lc-race task");
        CHECK(task_base_destroy(&observe) == 0, "destroy lc-race observe");
        if (failures) return;
    }
}

/* ── ② R6：set_choreo_bus 半发布中间态可重试 ─────────────── */

static void noop_bus_callback(const Message* msg, void* user_data) {
    (void)msg;
    (void)user_data;
}

/* Reviewer morphology: set_choreo_bus publishes the bus, then a
 * destroy attempt claims and every ensure is refused; the attempt
 * fails, the scheduler revives, and a same-bus retry was swallowed
 * by the same-bus early return -- choreo permanently silently
 * dead.  Deterministic injection of the same intermediate state
 * (bus published, ensure refused, slot rolled back): fill the bus
 * subscriber table so ensure fails with overflow, then free the
 * slots and retry with the same bus.  The retry must subscribe. */
static void test_set_choreo_bus_same_bus_retry(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus = message_bus_create("set-bus-retry-test");
    CHECK(scheduler != NULL && bus != NULL, "create set-bus-retry");
    if (!scheduler || !bus) return;
    TaskBase observe;
    init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "bus-retry-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int oid = scheduler_register_task_ex(scheduler, &observe,
                                         "bus-retry-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(oid >= 0, "register bus-retry observe");
    /* Topic registered before any bus: subscribed when a bus is set. */
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r6/topic") == 0,
          "trigger r6/topic before bus");
    CHECK(task_start(&observe) == 0, "start bus-retry observe");
    CHECK(scheduler_start(scheduler) == 0, "start bus-retry scheduler");

    /* Fill every bus subscriber slot: ensure must fail. */
    int filled = 0;
    for (int i = 0; i < MSG_BUS_MAX_SUBSCRIBERS; i++) {
        if (message_bus_subscribe(bus, "r6/filler",
                                  noop_bus_callback, NULL) != 0)
            break;
        filled++;
    }
    CHECK(filled == MSG_BUS_MAX_SUBSCRIBERS,
          "bus subscriber table filled for injection");
    scheduler_set_choreo_bus(scheduler, bus);  /* ensure refused */
    /* No publish before freeing slots: dispatch reading the
     * subscriber table vs unsubscribe is message_bus (1b) race
     * surface, not what this regression is about.  The filled
     * table check above already proves ensure was refused. */
    int payload = 1;

    /* Fix the cause, retry with the SAME bus: must re-ensure. */
    for (int i = 0; i < filled; i++)
        CHECK(message_bus_unsubscribe(bus, "r6/filler",
                                      noop_bus_callback) == 0,
              "free filler subscriber slot");
    scheduler_set_choreo_bus(scheduler, bus);  /* same-bus retry */
    message_bus_publish(bus, "r6/topic", "test", &payload,
                        sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, oid, 1000000) == 0,
          "same-bus retry subscribes and trigger wakes waiter");

    /* Idempotent: another same-bus call must not double-subscribe
     * (a duplicate subscription would count the next trigger as
     * fired+missed instead of fired only). */
    scheduler_set_choreo_bus(scheduler, bus);
    ChoreoStats before, after;
    scheduler_get_choreo_stats(scheduler, oid, &before);
    message_bus_publish(bus, "r6/topic", "test", &payload,
                        sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, oid, 1000000) == 0,
          "trigger after idempotent same-bus call wakes waiter");
    scheduler_get_choreo_stats(scheduler, oid, &after);
    CHECK(after.triggers_fired == before.triggers_fired + 1 &&
          after.triggers_missed == before.triggers_missed,
          "exactly one subscription after same-bus retries");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    CHECK(task_stop(&observe) == 0, "stop bus-retry observe");
    CHECK(task_base_destroy(&observe) == 0, "destroy bus-retry observe");
}


/* ── ② R7：换 bus 退订旧订阅，账面与实际同源 ─────────────── */

/* Publish and require exactly one subscription's worth of
 * accounting: fired+1, missed unchanged (a duplicate subscription
 * would count the second callback as coalesced/missed). */
static void check_one_trigger(Scheduler* scheduler, int task_id,
                              MessageBus* bus, const char* topic,
                              const char* message) {
    ChoreoStats before, after;
    int payload = 1;
    scheduler_get_choreo_stats(scheduler, task_id, &before);
    message_bus_publish(bus, topic, "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, task_id, 1000000) == 0,
          message);
    scheduler_get_choreo_stats(scheduler, task_id, &after);
    CHECK(after.triggers_fired == before.triggers_fired + 1 &&
          after.triggers_missed == before.triggers_missed, message);
}

/* Publish and require no subscription at all on this bus: no
 * wakeup and neither fired nor missed moves (a leftover
 * subscription on a running scheduler would count one of them). */
static void check_no_trigger(Scheduler* scheduler, int task_id,
                             MessageBus* bus, const char* topic,
                             const char* message) {
    ChoreoStats before, after;
    int payload = 1;
    scheduler_get_choreo_stats(scheduler, task_id, &before);
    message_bus_publish(bus, topic, "test", &payload, sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, task_id, 200000) == -1,
          message);
    scheduler_get_choreo_stats(scheduler, task_id, &after);
    CHECK(after.triggers_fired == before.triggers_fired &&
          after.triggers_missed == before.triggers_missed, message);
}

typedef struct {
    Scheduler* scheduler;
    MessageBus* a;
    MessageBus* b;
    int rounds;
} SwitchBusArgs;

static void* switch_bus_thread(void* arg) {
    SwitchBusArgs* args = (SwitchBusArgs*)arg;
    for (int i = 0; i < args->rounds; i++)
        scheduler_set_choreo_bus(args->scheduler,
                                 (i % 2 == 0) ? args->a : args->b);
    return NULL;
}

/* Reviewer morphology: A->B reset the slot table but never
 * unsubscribed A, so the old bus kept triggering, A->B->A and
 * A->NULL->A stacked a second subscription on A (fired+1/
 * missed+1 per publish), and concurrent alternating switches
 * accumulated one subscription per switch.  Switching must
 * unsubscribe every subscribed topic on the old bus (by
 * callback+user_data identity) inside the serialized unit. */
static void test_set_choreo_bus_switch_unsubscribes(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus_a = message_bus_create("set-bus-switch-a");
    MessageBus* bus_b = message_bus_create("set-bus-switch-b");
    CHECK(scheduler != NULL && bus_a != NULL && bus_b != NULL,
          "create set-bus-switch");
    if (!scheduler || !bus_a || !bus_b) return;
    TaskBase observe;
    init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "bus-switch-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int oid = scheduler_register_task_ex(scheduler, &observe,
                                         "bus-switch-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(oid >= 0, "register bus-switch observe");
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r7/topic") == 0,
          "trigger r7/topic");
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r7/topic2") == 0,
          "trigger r7/topic2");
    CHECK(task_start(&observe) == 0, "start bus-switch observe");
    CHECK(scheduler_start(scheduler) == 0, "start bus-switch scheduler");

    scheduler_set_choreo_bus(scheduler, bus_a);
    check_one_trigger(scheduler, oid, bus_a, "r7/topic",
                      "bus A triggers after set A");

    /* A->B: old bus detached on every subscribed topic. */
    scheduler_set_choreo_bus(scheduler, bus_b);
    check_no_trigger(scheduler, oid, bus_a, "r7/topic",
                     "old bus A silent after switch to B");
    check_no_trigger(scheduler, oid, bus_a, "r7/topic2",
                     "old bus A silent on second topic after switch");
    check_one_trigger(scheduler, oid, bus_b, "r7/topic",
                      "bus B triggers after switch to B");
    check_one_trigger(scheduler, oid, bus_b, "r7/topic2",
                      "bus B second topic triggers after switch");

    /* B->A round trip: exactly one subscription on A again. */
    scheduler_set_choreo_bus(scheduler, bus_a);
    check_no_trigger(scheduler, oid, bus_b, "r7/topic",
                     "bus B silent after switch back to A");
    check_one_trigger(scheduler, oid, bus_a, "r7/topic",
                      "exactly one subscription after A-B-A round trip");

    /* A->NULL detaches; NULL->A resubscribes exactly once. */
    scheduler_set_choreo_bus(scheduler, NULL);
    check_no_trigger(scheduler, oid, bus_a, "r7/topic",
                     "bus A silent after set NULL");
    scheduler_set_choreo_bus(scheduler, bus_a);
    check_one_trigger(scheduler, oid, bus_a, "r7/topic",
                      "exactly one subscription after NULL round trip");

    /* Switch onto a full bus: old bus is detached, the new
     * subscriptions are refused and logged (half-published, not
     * silently done), and a same-bus retry after freeing slots
     * completes exactly one subscription on the new bus. */
    int filled = 0;
    for (int i = 0; i < MSG_BUS_MAX_SUBSCRIBERS; i++) {
        if (message_bus_subscribe(bus_b, "r7/filler",
                                  noop_bus_callback, NULL) != 0)
            break;
        filled++;
    }
    CHECK(filled == MSG_BUS_MAX_SUBSCRIBERS,
          "bus B subscriber table filled for switch injection");
    scheduler_set_choreo_bus(scheduler, bus_b);  /* ensure refused */
    check_no_trigger(scheduler, oid, bus_a, "r7/topic",
                     "old bus A detached even when switch ensure fails");
    check_no_trigger(scheduler, oid, bus_b, "r7/topic",
                     "full bus B has no subscription yet");
    for (int i = 0; i < filled; i++)
        CHECK(message_bus_unsubscribe(bus_b, "r7/filler",
                                      noop_bus_callback) == 0,
              "free bus B filler slot");
    scheduler_set_choreo_bus(scheduler, bus_b);  /* same-bus retry */
    check_one_trigger(scheduler, oid, bus_b, "r7/topic",
                      "same-bus retry completes switch subscription");
    scheduler_set_choreo_bus(scheduler, bus_a);
    check_no_trigger(scheduler, oid, bus_b, "r7/topic",
                     "bus B silent after switching back to A");
    check_one_trigger(scheduler, oid, bus_a, "r7/topic",
                      "bus A triggers again after full-bus switch cycle");

    /* Concurrent alternating switches must not accumulate
     * subscriptions: after settling on A, B is silent and A
     * counts exactly one. */
    enum { NSWITCH = 8 };
    pthread_t threads[NSWITCH];
    SwitchBusArgs args = { .scheduler = scheduler, .a = bus_a,
                           .b = bus_b, .rounds = 50 };
    for (int i = 0; i < NSWITCH; i++)
        CHECK(pthread_create(&threads[i], NULL, switch_bus_thread,
                             &args) == 0, "spawn switch thread");
    for (int i = 0; i < NSWITCH; i++) pthread_join(threads[i], NULL);
    scheduler_set_choreo_bus(scheduler, bus_a);
    check_no_trigger(scheduler, oid, bus_b, "r7/topic",
                     "bus B silent after concurrent switches settle on A");
    check_one_trigger(scheduler, oid, bus_a, "r7/topic",
                      "exactly one subscription after concurrent switches");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus_a);
    message_bus_destroy(bus_b);
    CHECK(task_stop(&observe) == 0, "stop bus-switch observe");
    CHECK(task_base_destroy(&observe) == 0, "destroy bus-switch observe");
}

/* Unsubscribe identity is (topic, callback, user_data): switching
 * one scheduler off a shared bus/topic must not remove another
 * scheduler's subscription on the same topic (the bare
 * callback-only unsubscribe would). */
static void test_set_choreo_bus_switch_isolates_schedulers(void) {
    Scheduler* first = make_scheduler();
    Scheduler* second = make_scheduler();
    MessageBus* bus_a = message_bus_create("set-bus-isolate-a");
    MessageBus* bus_b = message_bus_create("set-bus-isolate-b");
    CHECK(first != NULL && second != NULL && bus_a != NULL &&
          bus_b != NULL, "create set-bus-isolate");
    if (!first || !second || !bus_a || !bus_b) return;
    TaskBase task1, task2;
    init_task(&task1, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "bus-isolate-1");
    init_task(&task2, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "bus-isolate-2");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int id1 = scheduler_register_task_ex(first, &task1, "bus-isolate-1",
                                         SCHEDULER_DRIVE_OBSERVE);
    int id2 = scheduler_register_task_ex(second, &task2, "bus-isolate-2",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(id1 >= 0 && id2 >= 0, "register isolate observes");
    CHECK(scheduler_choreo_trigger_on(first, id1, "r7/shared") == 0,
          "first trigger r7/shared");
    CHECK(scheduler_choreo_trigger_on(second, id2, "r7/shared") == 0,
          "second trigger r7/shared");
    CHECK(task_start(&task1) == 0 && task_start(&task2) == 0,
          "start isolate observes");
    CHECK(scheduler_start(first) == 0 && scheduler_start(second) == 0,
          "start isolate schedulers");
    scheduler_set_choreo_bus(first, bus_a);
    scheduler_set_choreo_bus(second, bus_a);

    scheduler_set_choreo_bus(first, bus_b);
    /* Publish A once: second wakes exactly once, first untouched. */
    ChoreoStats before1, after1;
    scheduler_get_choreo_stats(first, id1, &before1);
    check_one_trigger(second, id2, bus_a, "r7/shared",
                      "second scheduler still on A after first switches");
    scheduler_get_choreo_stats(first, id1, &after1);
    CHECK(after1.triggers_fired == before1.triggers_fired &&
          after1.triggers_missed == before1.triggers_missed,
          "first scheduler detached from A");
    check_one_trigger(first, id1, bus_b, "r7/shared",
                      "first scheduler triggers on B");
    check_no_trigger(second, id2, bus_b, "r7/shared",
                     "second scheduler not subscribed to B");

    scheduler_stop(first);
    scheduler_stop(second);
    scheduler_destroy(first);
    scheduler_destroy(second);
    message_bus_destroy(bus_a);
    message_bus_destroy(bus_b);
    CHECK(task_stop(&task1) == 0 && task_stop(&task2) == 0,
          "stop isolate observes");
    CHECK(task_base_destroy(&task1) == 0 &&
          task_base_destroy(&task2) == 0, "destroy isolate observes");
}


/* ── ② R8：回调世代身份 + 注销死 topic prune ─────────────── */

typedef struct {
    Scheduler* scheduler;
    MessageBus* target;
    atomic_int armed;
} SwitchInCallbackArgs;

static void switch_in_callback(const Message* msg, void* user_data) {
    (void)msg;
    SwitchInCallbackArgs* args = (SwitchInCallbackArgs*)user_data;
    if (atomic_exchange(&args->armed, 0))
        scheduler_set_choreo_bus(args->scheduler, args->target);
}

/* Reviewer morphology: the user callback (subscribed first)
 * switches the choreo bus A->B (then A->NULL) on the dispatch
 * thread; the choreo subscription later in the same dispatch
 * snapshot must not fire after the switch returns -- its
 * generation is stale.  fired/missed both stay put. */
static void test_set_choreo_bus_switch_in_callback(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus_a = message_bus_create("set-bus-cb-a");
    MessageBus* bus_b = message_bus_create("set-bus-cb-b");
    CHECK(scheduler != NULL && bus_a != NULL && bus_b != NULL,
          "create set-bus-callback");
    if (!scheduler || !bus_a || !bus_b) return;
    TaskBase observe;
    init_task(&observe, &blocking_vtable, TASK_PRIORITY_NORMAL,
              "bus-cb-obs");
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    int oid = scheduler_register_task_ex(scheduler, &observe,
                                         "bus-cb-obs",
                                         SCHEDULER_DRIVE_OBSERVE);
    CHECK(oid >= 0, "register bus-callback observe");
    SwitchInCallbackArgs args = { .scheduler = scheduler,
                                  .target = bus_b, .armed = 0 };
    /* User callback first: dispatch reaches it before the choreo
     * subscription created by set_choreo_bus below. */
    CHECK(message_bus_subscribe(bus_a, "r8/topic",
                                switch_in_callback, &args) == 0,
          "subscribe switch-in-callback user callback");
    CHECK(scheduler_choreo_trigger_on(scheduler, oid, "r8/topic") == 0,
          "trigger r8/topic");
    CHECK(task_start(&observe) == 0, "start bus-callback observe");
    CHECK(scheduler_start(scheduler) == 0, "start bus-callback scheduler");
    scheduler_set_choreo_bus(scheduler, bus_a);

    int payload = 1;
    ChoreoStats before, after;
    /* A->B inside the dispatch: snapshot choreo callback drops. */
    scheduler_get_choreo_stats(scheduler, oid, &before);
    atomic_store(&args.armed, 1);
    message_bus_publish(bus_a, "r8/topic", "test", &payload,
                        sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, oid, 200000) == -1,
          "no pending trigger from stale snapshot after A->B");
    scheduler_get_choreo_stats(scheduler, oid, &after);
    CHECK(after.triggers_fired == before.triggers_fired &&
          after.triggers_missed == before.triggers_missed,
          "snapshot callback does not fire after in-callback A->B");
    check_one_trigger(scheduler, oid, bus_b, "r8/topic",
                      "bus B triggers after in-callback switch");
    check_no_trigger(scheduler, oid, bus_a, "r8/topic",
                     "bus A silent after in-callback switch");

    /* A->NULL inside the dispatch: same stale-snapshot drop. */
    scheduler_set_choreo_bus(scheduler, bus_a);
    args.target = NULL;
    scheduler_get_choreo_stats(scheduler, oid, &before);
    atomic_store(&args.armed, 1);
    message_bus_publish(bus_a, "r8/topic", "test", &payload,
                        sizeof(payload));
    CHECK(scheduler_choreo_wait(scheduler, oid, 200000) == -1,
          "no pending trigger from stale snapshot after A->NULL");
    scheduler_get_choreo_stats(scheduler, oid, &after);
    CHECK(after.triggers_fired == before.triggers_fired &&
          after.triggers_missed == before.triggers_missed,
          "snapshot callback does not fire after in-callback A->NULL");
    scheduler_set_choreo_bus(scheduler, bus_a);
    check_one_trigger(scheduler, oid, bus_a, "r8/topic",
                      "bus A triggers after NULL round trip");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus_a);
    message_bus_destroy(bus_b);
    CHECK(task_stop(&observe) == 0, "stop bus-callback observe");
    CHECK(task_base_destroy(&observe) == 0, "destroy bus-callback observe");
}

/* Publish and check one entry's fired/missed delta (DISPATCH
 * entries cannot choreo_wait; stats are the accounting). */
static void check_publish_delta(Scheduler* scheduler, int task_id,
                                MessageBus* bus, const char* topic,
                                uint64_t fired_delta,
                                uint64_t missed_delta,
                                const char* message) {
    ChoreoStats before, after;
    int payload = 1;
    scheduler_get_choreo_stats(scheduler, task_id, &before);
    message_bus_publish(bus, topic, "test", &payload, sizeof(payload));
    usleep(100000);  /* bus dispatch is async; let it land */
    scheduler_get_choreo_stats(scheduler, task_id, &after);
    CHECK(after.triggers_fired == before.triggers_fired + fired_delta &&
          after.triggers_missed == before.triggers_missed + missed_delta,
          message);
}

/* Reviewer morphology: 9 entries x 8 topics = 72 desired topics,
 * ledger capped at 64; unregistering one entry left its 8 dead
 * topics subscribed and occupying the cap, so the 8 overflow
 * topics could never subscribe on the current bus (only a bus
 * switch recovered).  Prune must detach dead topics and free
 * the cap for live ones, without detaching a topic another
 * active entry still uses. */
static void test_unregister_prunes_dead_topics(void) {
    Scheduler* scheduler = make_scheduler();
    MessageBus* bus = message_bus_create("prune-dead-topics");
    CHECK(scheduler != NULL && bus != NULL, "create prune-dead-topics");
    if (!scheduler || !bus) return;
    enum { NTASKS = 9, NTOPICS = 8 };
    TaskBase tasks[NTASKS + 2];
    int ids[NTASKS + 2];
    char name[64], topic[64];
    for (int i = 0; i < NTASKS; i++) {
        snprintf(name, sizeof(name), "prune-%d", i);
        init_task(&tasks[i], &blocking_vtable, TASK_PRIORITY_NORMAL, name);
        ids[i] = scheduler_register_task(scheduler, &tasks[i], name);
        CHECK(ids[i] >= 0, "register prune task");
        for (int t = 0; t < NTOPICS; t++) {
            snprintf(topic, sizeof(topic), "r8/t%02d", i * NTOPICS + t);
            CHECK(scheduler_choreo_trigger_on(scheduler, ids[i],
                                              topic) == 0,
                  "trigger prune topic before bus");
        }
    }
    CHECK(scheduler_start(scheduler) == 0, "start prune scheduler");
    scheduler_set_choreo_bus(scheduler, bus);  /* 64 subscribed, 8 overflow */

    check_publish_delta(scheduler, ids[8], bus, "r8/t71", 0, 0,
                        "overflow topic t71 not subscribed at cap");
    check_publish_delta(scheduler, ids[7], bus, "r8/t63", 1, 0,
                        "topic t63 subscribed at cap");

    /* Unregister frees t00-t07; same-bus retry must now subscribe
     * the overflow topics t64-t71 (live set is exactly 64). */
    CHECK(scheduler_unregister_task(scheduler, ids[0]) == 0,
          "unregister first prune task");
    scheduler_set_choreo_bus(scheduler, bus);  /* same-bus retry */
    check_publish_delta(scheduler, ids[8], bus, "r8/t71", 1, 0,
                        "overflow topic subscribes after unregister prune");
    check_publish_delta(scheduler, ids[0], bus, "r8/t00", 0, 0,
                        "dead topic t00 detached after prune");

    /* Churn: unregister another entry, a brand-new topic must
     * subscribe instead of ERR_OVERFLOW from dead ledger entries. */
    CHECK(scheduler_unregister_task(scheduler, ids[1]) == 0,
          "unregister second prune task");
    init_task(&tasks[9], &blocking_vtable, TASK_PRIORITY_NORMAL, "prune-new");
    ids[9] = scheduler_register_task(scheduler, &tasks[9], "prune-new");
    CHECK(ids[9] >= 0, "register prune-new task");
    CHECK(scheduler_choreo_trigger_on(scheduler, ids[9], "r8/new") == 0,
          "new topic subscribes after unregister churn");
    check_publish_delta(scheduler, ids[9], bus, "r8/new", 1, 0,
                        "new topic triggers after churn");

    /* Shared topic: two entries, unregister one -- the survivor's
     * subscription must not be pruned. */
    init_task(&tasks[10], &blocking_vtable, TASK_PRIORITY_NORMAL,
              "prune-shared");
    ids[10] = scheduler_register_task(scheduler, &tasks[10], "prune-shared");
    CHECK(ids[10] >= 0, "register prune-shared task");
    CHECK(scheduler_choreo_trigger_on(scheduler, ids[10], "r8/new") == 0,
          "shared topic trigger_on");
    scheduler_stop(scheduler);   /* clear pending */
    CHECK(scheduler_start(scheduler) == 0, "restart prune scheduler");
    check_publish_delta(scheduler, ids[10], bus, "r8/new", 1, 0,
                        "shared topic triggers survivor entry");
    CHECK(scheduler_unregister_task(scheduler, ids[9]) == 0,
          "unregister one shared-topic entry");
    scheduler_stop(scheduler);
    CHECK(scheduler_start(scheduler) == 0, "restart prune scheduler 2");
    check_publish_delta(scheduler, ids[10], bus, "r8/new", 1, 0,
                        "shared topic still subscribed after peer unregister");
    check_publish_delta(scheduler, ids[9], bus, "r8/new", 0, 0,
                        "unregistered shared entry untouched");

    scheduler_stop(scheduler);
    scheduler_destroy(scheduler);
    message_bus_destroy(bus);
    for (int i = 0; i < NTASKS + 2; i++)
        CHECK(task_base_destroy(&tasks[i]) == 0, "destroy prune task");
}

/* ── ② R9：detach 等待移出 choreo_sub_mutex ─────────────── */

/* Reviewer morphology (both seats): an external switch/prune
 * detach waits for the in-flight dispatch, while the user
 * callback in that dispatch calls a scheduler API that takes
 * choreo_sub_mutex (unregister prune / trigger_on ensure /
 * set_choreo_bus) -- with the detach wait inside the serial
 * lock the two wait on each other forever.  The detach wait
 * must run outside the lock and reconcile on return. */
typedef enum {
    R9_CB_UNREGISTER = 0,
    R9_CB_TRIGGER_ON,
    R9_CB_SET_BUS,
    R10_CB_DESTROY
} R9CallbackAction;

typedef struct {
    Scheduler* scheduler;
    MessageBus* target_bus;
    int task_id;
    const char* topic;
    R9CallbackAction action;
    atomic_int armed;
    atomic_int entered;
    atomic_int release;
    atomic_int done;
    atomic_int action_rc;
} R9GatedArgs;

static void r9_gated_callback(const Message* msg, void* user_data) {
    (void)msg;
    R9GatedArgs* args = (R9GatedArgs*)user_data;
    if (!atomic_exchange(&args->armed, 0)) return;
    atomic_store(&args->entered, 1);
    while (!atomic_load(&args->release)) usleep(1000);
    int rc = 0;
    switch (args->action) {
    case R9_CB_UNREGISTER:
        rc = scheduler_unregister_task(args->scheduler, args->task_id);
        break;
    case R9_CB_TRIGGER_ON:
        rc = scheduler_choreo_trigger_on(args->scheduler, args->task_id,
                                         args->topic);
        break;
    case R9_CB_SET_BUS:
        scheduler_set_choreo_bus(args->scheduler, args->target_bus);
        break;
    case R10_CB_DESTROY:
        scheduler_destroy(args->scheduler);
        break;
    }
    atomic_store(&args->action_rc, rc);
    atomic_store(&args->done, 1);
}

typedef struct {
    Scheduler* scheduler;
    MessageBus* target_bus;  /* NULL + task_id >= 0: unregister */
    int task_id;
    atomic_int done;
    atomic_int rc;
} R9ExternalArgs;

static void* r9_external_thread(void* arg) {
    R9ExternalArgs* args = (R9ExternalArgs*)arg;
    if (args->task_id >= 0)
        atomic_store(&args->rc, scheduler_unregister_task(
                                    args->scheduler, args->task_id));
    else
        scheduler_set_choreo_bus(args->scheduler, args->target_bus);
    atomic_store(&args->done, 1);
    return NULL;
}

/* Publish the gated topic, wait for the user callback to park,
 * start the external switch/prune, give it time to reach the
 * detach wait (it must not complete: the dispatch is parked),
 * then release the callback.  Both calls must return. */
static void r9_run_gated_race(MessageBus* bus, const char* topic,
                              R9GatedArgs* cb, R9ExternalArgs* ext,
                              const char* message) {
    int payload = 1;
    atomic_store(&cb->armed, 1);
    message_bus_publish(bus, topic, "test", &payload, sizeof(payload));
    for (int i = 0; i < 5000 && !atomic_load(&cb->entered); i++)
        usleep(1000);
    CHECK(atomic_load(&cb->entered), message);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, r9_external_thread, ext) == 0,
          message);
    usleep(300000);  /* external call reaches the detach wait */
    CHECK(!atomic_load(&ext->done), message);
    atomic_store(&cb->release, 1);
    pthread_join(thread, NULL);
    for (int i = 0; i < 5000 && !atomic_load(&cb->done); i++)
        usleep(1000);
    CHECK(atomic_load(&ext->done) && atomic_load(&cb->done), message);
}

typedef struct {
    Scheduler* scheduler;
    MessageBus* bus_a;
    MessageBus* bus_b;
    MessageBus* bus_c;
    TaskBase tasks[2];
    int ids[2];
} R9Fixture;

static bool r9_fixture_init(R9Fixture* f, const char* name) {
    memset(f, 0, sizeof(*f));
    f->scheduler = make_scheduler();
    f->bus_a = message_bus_create("r9-a");
    f->bus_b = message_bus_create("r9-b");
    f->bus_c = message_bus_create("r9-c");
    CHECK(f->scheduler != NULL && f->bus_a != NULL &&
          f->bus_b != NULL && f->bus_c != NULL, name);
    if (!f->scheduler || !f->bus_a || !f->bus_b || !f->bus_c)
        return false;
    atomic_store(&blocking_entries, 0);
    atomic_store(&lifecycle_ret, 0);
    for (int i = 0; i < 2; i++) {
        char task_name[64];
        snprintf(task_name, sizeof(task_name), "%s-%d", name, i);
        init_task(&f->tasks[i], &blocking_vtable,
                  TASK_PRIORITY_NORMAL, task_name);
        f->ids[i] = scheduler_register_task_ex(
            f->scheduler, &f->tasks[i], task_name,
            SCHEDULER_DRIVE_OBSERVE);
        CHECK(f->ids[i] >= 0, name);
        CHECK(task_start(&f->tasks[i]) == 0, name);
    }
    CHECK(scheduler_start(f->scheduler) == 0, name);
    return true;
}

static void r9_fixture_destroy(R9Fixture* f) {
    scheduler_stop(f->scheduler);
    scheduler_destroy(f->scheduler);
    message_bus_destroy(f->bus_a);
    message_bus_destroy(f->bus_b);
    message_bus_destroy(f->bus_c);
    for (int i = 0; i < 2; i++) {
        task_stop(&f->tasks[i]);
        CHECK(task_base_destroy(&f->tasks[i]) == 0, "destroy r9 task");
    }
}

static void test_detach_wait_releases_sub_mutex(void) {
    /* Form 1 (reliability seat): external switch A->B detach
     * waits the dispatch; the gated user callback unregisters
     * the second entry (prune).  Both return; settle on B with
     * exactly one subscription for the survivor. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r9-switch-unreg")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .task_id = f.ids[1],
                           .action = R9_CB_UNREGISTER };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r9 gated callback form1");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "form1 trigger topic");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[1],
                                          "r9/topic2") == 0,
              "form1 trigger topic2");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .target_bus = f.bus_b, .task_id = -1 };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external switch + callback unregister "
                          "both return");
        CHECK(atomic_load(&cb.action_rc) == 0,
              "callback unregister succeeds during switch detach");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic",
                          "settle B exactly one after callback "
                          "unregister race");
        check_no_trigger(f.scheduler, f.ids[0], f.bus_a, "r9/topic",
                         "bus A silent after callback unregister race");
        r9_fixture_destroy(&f);
    }

    /* Form 2 (architecture seat): external unregister prune
     * detach waits the dispatch; the gated callback unregisters
     * the other entry.  Both return; both topics detached. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r9-prune-unreg")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .task_id = f.ids[1],
                           .action = R9_CB_UNREGISTER };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r9 gated callback form2");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "form2 trigger topic");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[1],
                                          "r9/topic2") == 0,
              "form2 trigger topic2");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .task_id = f.ids[0] };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external prune + callback unregister "
                          "both return");
        CHECK(atomic_load(&ext.rc) == 0 &&
              atomic_load(&cb.action_rc) == 0,
              "both unregisters succeed in prune race");
        check_publish_delta(f.scheduler, f.ids[0], f.bus_a, "r9/topic",
                            0, 0, "pruned topic detached after race");
        check_publish_delta(f.scheduler, f.ids[1], f.bus_a, "r9/topic2",
                            0, 0, "callback-pruned topic detached");
        r9_fixture_destroy(&f);
    }

    /* Form 3: external switch A->B; the gated callback
     * trigger_on a new topic (ensure lands on A during the
     * detach window).  The switch must detach the window
     * subscription before publishing and re-ensure it on B:
     * settle exactly one per topic on B, A silent. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r9-switch-trigger")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .task_id = f.ids[0], .topic = "r9/topic2",
                           .action = R9_CB_TRIGGER_ON };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r9 gated callback form3");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "form3 trigger topic");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .target_bus = f.bus_b, .task_id = -1 };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external switch + callback trigger_on "
                          "both return");
        CHECK(atomic_load(&cb.action_rc) == 0,
              "callback trigger_on succeeds during switch detach");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic",
                          "settle B topic exactly one after "
                          "trigger_on race");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic2",
                          "window topic re-ensured on B exactly one");
        check_no_trigger(f.scheduler, f.ids[0], f.bus_a, "r9/topic2",
                         "window subscription detached from A");
        r9_fixture_destroy(&f);
    }

    /* Form 4: external switch A->B; the gated callback switches
     * to C.  Last publish wins (C), the external switch abandons
     * its publish on reconcile; settle exactly one on C. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r9-switch-switch")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .target_bus = f.bus_c,
                           .action = R9_CB_SET_BUS };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r9 gated callback form4");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "form4 trigger topic");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .target_bus = f.bus_b, .task_id = -1 };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external switch + callback switch "
                          "both return");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_c, "r9/topic",
                          "settle C exactly one after switch race");
        check_no_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic",
                         "superseded switch does not publish B");
        check_no_trigger(f.scheduler, f.ids[0], f.bus_a, "r9/topic",
                         "bus A silent after switch race");
        r9_fixture_destroy(&f);
    }
}

/* ── ② R10：detach 等待与回调内 destroy 不成环 ───────────── */

/* Reviewer morphology: an external switch/prune detach waits
 * for the in-flight dispatch, and the gated user callback in
 * that dispatch calls scheduler_destroy.  Destroy's pre-free
 * handshake waits for every entered API caller to leave --
 * including the detach caller -- while the detach waits for
 * this dispatch to return: taking the destroy claim there is
 * a deterministic ring (timeout 124 before the fix).  Destroy
 * must refuse loudly without taking the claim, the scheduler
 * stays usable, the switch/prune settles, and a later
 * external destroy succeeds. */
typedef struct {
    Scheduler* scheduler;
    atomic_int done;
} R10DestroyArgs;

static void* r10_destroy_thread(void* arg) {
    R10DestroyArgs* args = (R10DestroyArgs*)arg;
    scheduler_destroy(args->scheduler);
    atomic_store(&args->done, 1);
    return NULL;
}

static void test_detach_wait_vs_callback_destroy(void) {
    /* Form 1: external switch A->B detach waits the dispatch;
     * the gated callback destroys.  Both return, settle on B
     * with exactly one subscription, scheduler still usable,
     * external destroy (fixture) then succeeds. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r10-switch-destroy")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .action = R10_CB_DESTROY };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r10 gated callback form1");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "r10 form1 trigger topic");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .target_bus = f.bus_b, .task_id = -1 };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external switch + callback destroy "
                          "both return");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic",
                          "scheduler usable, settle B exactly one "
                          "after refused callback destroy");
        check_no_trigger(f.scheduler, f.ids[0], f.bus_a, "r9/topic",
                         "bus A silent after refused callback "
                         "destroy");
        r9_fixture_destroy(&f);  /* external destroy retry succeeds */
    }

    /* Form 2: external unregister prune detach waits the
     * dispatch; the gated callback destroys.  Both return,
     * the pruned topic is detached, the survivor still
     * triggers, external destroy then succeeds. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r10-prune-destroy")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .action = R10_CB_DESTROY };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r10 gated callback form2");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "r10 form2 trigger topic");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[1],
                                          "r9/topic2") == 0,
              "r10 form2 trigger topic2");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .task_id = f.ids[0] };
        r9_run_gated_race(f.bus_a, "r9/topic", &cb, &ext,
                          "external prune + callback destroy "
                          "both return");
        CHECK(atomic_load(&ext.rc) == 0,
              "external unregister succeeds in destroy race");
        check_publish_delta(f.scheduler, f.ids[0], f.bus_a, "r9/topic",
                            0, 0, "pruned topic detached after "
                            "refused callback destroy");
        check_one_trigger(f.scheduler, f.ids[1], f.bus_a, "r9/topic2",
                          "survivor triggers after refused "
                          "callback destroy");
        r9_fixture_destroy(&f);
    }

    /* Form 3: external destroy arrives while an external
     * switch detach waits a parked dispatch.  Destroy must
     * return refused promptly (not wait for the gate, not
     * take the claim); after the callback releases, the
     * switch settles and a destroy retry succeeds. */
    {
        R9Fixture f;
        if (!r9_fixture_init(&f, "r10-destroy-switch")) return;
        R9GatedArgs cb = { .scheduler = f.scheduler,
                           .task_id = f.ids[0], .topic = "r9/topic2",
                           .action = R9_CB_TRIGGER_ON };
        CHECK(message_bus_subscribe(f.bus_a, "r9/topic",
                                    r9_gated_callback, &cb) == 0,
              "subscribe r10 gated callback form3");
        CHECK(scheduler_choreo_trigger_on(f.scheduler, f.ids[0],
                                          "r9/topic") == 0,
              "r10 form3 trigger topic");
        scheduler_set_choreo_bus(f.scheduler, f.bus_a);
        int payload = 1;
        atomic_store(&cb.armed, 1);
        message_bus_publish(f.bus_a, "r9/topic", "test", &payload,
                            sizeof(payload));
        for (int i = 0; i < 5000 && !atomic_load(&cb.entered); i++)
            usleep(1000);
        CHECK(atomic_load(&cb.entered), "r10 form3 callback parked");
        R9ExternalArgs ext = { .scheduler = f.scheduler,
                               .target_bus = f.bus_b, .task_id = -1 };
        pthread_t switch_thread;
        CHECK(pthread_create(&switch_thread, NULL,
                             r9_external_thread, &ext) == 0,
              "spawn r10 form3 switch thread");
        usleep(300000);  /* switch reaches the detach wait */
        CHECK(!atomic_load(&ext.done),
              "switch detach waits parked dispatch");
        R10DestroyArgs dargs = { .scheduler = f.scheduler };
        pthread_t destroy_thread;
        CHECK(pthread_create(&destroy_thread, NULL,
                             r10_destroy_thread, &dargs) == 0,
              "spawn r10 form3 destroy thread");
        pthread_join(destroy_thread, NULL);
        CHECK(atomic_load(&dargs.done) && !atomic_load(&ext.done),
              "destroy refused promptly during detach wait");
        atomic_store(&cb.release, 1);
        pthread_join(switch_thread, NULL);
        for (int i = 0; i < 5000 && !atomic_load(&cb.done); i++)
            usleep(1000);
        CHECK(atomic_load(&ext.done) && atomic_load(&cb.done),
              "switch and callback settle after refused destroy");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic",
                          "settle B exactly one after refused "
                          "external destroy");
        check_one_trigger(f.scheduler, f.ids[0], f.bus_b, "r9/topic2",
                          "window topic on B after refused "
                          "external destroy");
        r9_fixture_destroy(&f);  /* destroy retry succeeds */
    }
}

int main(void) {
    test_classic_priority_and_shedding();
    test_choreo_accounting_and_shedding();
    test_execute_failure_lands_error_once();
    test_terminal_not_dispatched_and_illegal_rejected();
    test_scheduler_stop_start_resumes();
    test_double_start_and_stopping_error();
    test_unknown_task_never_dispatched();
    test_dispatch_lease_stop_race();
    test_scheduler_concurrent_lifecycle();
    test_dual_driver_ownership();
    test_choreo_stale_and_waiters();
    test_choreo_rate_and_shed_order();
    test_choreo_dispatch_mode();
    test_initialize_semantics();
    test_abi_and_destroy_guards();
    test_manager_notify_actual();
    test_quota_latch_and_gate_order();
    test_unregister_inflight();
    test_destroy_single_claim();
    test_initialize_reentry_and_slow();
    test_scheduler_destroy_drains_waiter();
    test_choreo_rate_consume_at_wait();
    test_destroying_covers_entries();
    test_observe_waiter_terminal_signal();
    test_destroy_from_worker_retry();
    test_failed_destroy_waiter_revives();
    test_destroy_races_lifecycle_waiters();
    test_set_choreo_bus_same_bus_retry();
    test_set_choreo_bus_switch_unsubscribes();
    test_set_choreo_bus_switch_isolates_schedulers();
    test_set_choreo_bus_switch_in_callback();
    test_unregister_prunes_dead_topics();
    test_detach_wait_releases_sub_mutex();
    test_detach_wait_vs_callback_destroy();

    if (failures != 0) {
        fprintf(stderr, "scheduler overload tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("scheduler overload tests: PASS\n");
    return 0;
}
