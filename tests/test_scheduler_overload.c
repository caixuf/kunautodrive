#include "scheduler.h"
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

    int payload = 1;
    message_bus_publish(bus, "overload/low", "test", &payload, sizeof(payload));
    message_bus_publish(bus, "overload/critical", "test", &payload, sizeof(payload));
    message_bus_publish(bus, "overload/quota", "test", &payload, sizeof(payload));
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

    message_bus_destroy(bus);
    scheduler_destroy(scheduler);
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
    CHECK(task_stop(&task) == 0, "stop on ERROR idempotent");
    task_base_destroy(&task);
}

/* 未初始化（UNKNOWN）任务不调度、不启停。 */
static void test_unknown_task_never_dispatched(void) {
    TaskBase task;
    memset(&task, 0, sizeof(task));
    task.vtable = &lifecycle_vtable;
    snprintf(task.config.name, sizeof(task.config.name), "unknown");
    pthread_mutex_init(&task.mutex, NULL);
    pthread_mutex_init(&task.lifecycle_mutex, NULL);

    Scheduler* scheduler = make_scheduler();
    CHECK(scheduler != NULL, "create unknown scheduler");
    if (!scheduler) return;
    CHECK(scheduler_register_task(scheduler, &task, "unknown") >= 0,
          "register unknown task");
    atomic_store(&lifecycle_runs, 0);
    atomic_store(&lifecycle_ret, 0);
    CHECK(run_loop_for(scheduler, 40000) == 0, "unknown run loop exits");
    CHECK(atomic_load(&lifecycle_runs) == 0, "UNKNOWN task never dispatched");
    CHECK(task_start(&task) == ERR_ILLEGAL_TRANSITION,
          "UNKNOWN task cannot start");
    scheduler_destroy(scheduler);
    pthread_mutex_destroy(&task.lifecycle_mutex);
    pthread_mutex_destroy(&task.mutex);
}

int main(void) {
    test_classic_priority_and_shedding();
    test_choreo_accounting_and_shedding();
    test_execute_failure_lands_error_once();
    test_terminal_not_dispatched_and_illegal_rejected();
    test_scheduler_stop_start_resumes();
    test_double_start_and_stopping_error();
    test_unknown_task_never_dispatched();

    if (failures != 0) {
        fprintf(stderr, "scheduler overload tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("scheduler overload tests: PASS\n");
    return 0;
}
