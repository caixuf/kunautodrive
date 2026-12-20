#ifdef NDEBUG
#undef NDEBUG
#endif
#include "clock_service.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void test_clock_modes(void) {
    clock_detach_shm();
    clock_set_mode(CLOCK_MODE_SOFT_RT);
    assert(clock_get_mode() == CLOCK_MODE_SOFT_RT);
    assert(!clock_is_sim_mode());
    assert(clock_rt_latency_valid());
    assert(strcmp(clock_mode_name(CLOCK_MODE_SOFT_RT), "soft-rt") == 0);

    uint64_t t_wall = clock_now_us();
    assert(t_wall > 0);

    clock_set_mode(CLOCK_MODE_FAST_TIME);
    clock_set_sim_time(1000000ULL);
    clock_set_step_us(50000ULL);
    assert(clock_is_sim_mode());
    assert(!clock_rt_latency_valid());
    assert(clock_now_us() == 1000000ULL);
    assert(clock_get_step_us() == 50000ULL);

    uint64_t seq0 = clock_get_tick_seq();
    clock_advance_us(50000ULL);
    assert(clock_now_us() == 1050000ULL);
    assert(clock_get_tick_seq() == seq0 + 1ULL);

    clock_set_mode(CLOCK_MODE_LOCK_STEP);
    assert(clock_get_mode() == CLOCK_MODE_LOCK_STEP);
    assert(clock_is_sim_mode());
    assert(!clock_rt_latency_valid());
    assert(strcmp(clock_mode_name(CLOCK_MODE_LOCK_STEP), "lock-step") == 0);
    clock_advance_us(20000ULL);
    assert(clock_now_us() == 1070000ULL);

    clock_set_mode(CLOCK_MODE_SOFT_RT);
    assert(clock_rt_latency_valid());
}

static void test_clock_shm_and_seed(void) {
    char name[64];
    snprintf(name, sizeof(name), "/flowengine_clock_test_%d", (int)getpid());

    assert(clock_attach_shm(name, true) == 0);
    clock_set_mode(CLOCK_MODE_LOCK_STEP);
    clock_set_step_us(10000ULL);
    clock_set_sim_time(500000ULL);
    clock_set_seed(424242ULL);

    assert(clock_now_us() == 500000ULL);
    assert(clock_get_step_us() == 10000ULL);
    assert(clock_get_seed() == 424242ULL);

    uint64_t seq_before = clock_get_tick_seq();
    clock_advance_us(10000ULL);
    assert(clock_now_us() == 510000ULL);
    assert(clock_get_tick_seq() == seq_before + 1ULL);

    clock_detach_shm();
    clock_set_mode(CLOCK_MODE_SOFT_RT);
}

typedef struct {
    int slot_id;
    int ticks_target;
    uint64_t sum_times;
} LockStepWorkerArg;

static void* lockstep_worker(void* p) {
    LockStepWorkerArg* arg = (LockStepWorkerArg*)p;
    /* 注册不算就绪：先 done(0) 再等 tick 1（与节点 lockstep_sync 同序）。 */
    clock_barrier_done_tick(arg->slot_id, 0);
    for (int i = 1; i <= arg->ticks_target; i++) {
        assert(clock_barrier_wait_tick((uint64_t)i, 2000));
        arg->sum_times += clock_now_us();
        clock_barrier_done_tick(arg->slot_id, (uint64_t)i);
    }
    return NULL;
}

static void test_lockstep_barrier(void) {
    char name[64];
    snprintf(name, sizeof(name), "/flowengine_clock_barrier_%d", (int)getpid());
    assert(clock_attach_shm(name, true) == 0);
    clock_set_sim_time(0);
    clock_set_step_us(10000ULL);
    clock_set_mode(CLOCK_MODE_LOCK_STEP);

    LockStepWorkerArg a = { .slot_id = clock_barrier_register(), .ticks_target = 5, .sum_times = 0 };
    LockStepWorkerArg b = { .slot_id = clock_barrier_register(), .ticks_target = 5, .sum_times = 0 };
    assert(a.slot_id >= 0 && b.slot_id >= 0 && a.slot_id != b.slot_id);

    pthread_t ta, tb;
    assert(pthread_create(&ta, NULL, lockstep_worker, &a) == 0);
    assert(pthread_create(&tb, NULL, lockstep_worker, &b) == 0);

    for (int i = 0; i < 5; i++) {
        int ready = clock_barrier_step_all(10000ULL, 2000);
        assert(ready == 2);
    }
    /* Final wait so workers finish tick 5 before cleanup */
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);

    /* Ticks 1..5 -> 10000+20000+30000+40000+50000 = 150000 */
    assert(a.sum_times == 150000ULL);
    assert(b.sum_times == 150000ULL);

    clock_detach_shm();
    clock_set_mode(CLOCK_MODE_SOFT_RT);
}

/* Fail-closed 负例：参与方不全/超时不推进、注销后可推进、槽位复用、
 * 节点 sync 超时显式 false、SHM 0600+owner+O_EXCL。 */
static void test_lockstep_fail_closed(void) {
    char name[64];
    snprintf(name, sizeof(name), "/flowengine_clock_failclosed_%d",
             (int)getpid());
    assert(clock_attach_shm(name, true) == 0);
    /* 同名二次 create 必须失败（O_EXCL，不抢占已有段）：子进程试。 */
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        _exit(clock_attach_shm(name, true) == -1 ? 0 : 1);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* SHM 权限 0600。 */
    char shm_path[96];
    snprintf(shm_path, sizeof(shm_path), "/dev/shm%s", name);
    struct stat st;
    assert(stat(shm_path, &st) == 0);
    assert((st.st_mode & 0077) == 0);
    assert(st.st_uid == getuid());

    clock_set_sim_time(0);
    clock_set_step_us(10000ULL);
    clock_set_mode(CLOCK_MODE_LOCK_STEP);
    clock_barrier_set_expected(2);

    int a = clock_barrier_register();
    assert(a >= 0);
    clock_barrier_done_tick(a, 0);
    uint64_t tick0 = clock_get_tick_seq();
    uint64_t time0 = clock_now_us();
    /* 参与方不全（expected=2 只到 1）：超时返回 -1 且时钟不推进。 */
    assert(clock_barrier_step_all(10000ULL, 200) == -1);
    assert(clock_get_tick_seq() == tick0);
    assert(clock_now_us() == time0);
    assert(clock_barrier_failed_tick() == tick0);

    /* 第二方到齐但未 done：仍不推进（注册不算就绪）。 */
    int b = clock_barrier_register();
    assert(b >= 0 && b != a);
    assert(clock_barrier_step_all(10000ULL, 200) == -1);
    assert(clock_get_tick_seq() == tick0);

    /* 注销第二方后 active+left=expected 且 active 全就绪：推进。 */
    clock_barrier_unregister(b);
    assert(clock_barrier_step_all(10000ULL, 200) == 1);
    assert(clock_get_tick_seq() == tick0 + 1);
    assert(clock_barrier_failed_tick() == UINT64_MAX);

    /* 槽位复用：新注册应拿到已注销的槽。 */
    int c = clock_barrier_register();
    assert(c == b);
    clock_barrier_unregister(c);
    clock_barrier_unregister(a);

    /* 节点 sync 等待超时显式 false（cap 300ms），不静默照跑。 */
    setenv("FLOW_LOCKSTEP_STALL_CAP_MS", "300", 1);
    ClockLockstepSlot slot;
    assert(clock_lockstep_init(&slot));
    uint64_t w0 = clock_now_monotonic_wall_us();
    assert(!clock_lockstep_sync(&slot, 50));
    uint64_t waited_ms =
        (clock_now_monotonic_wall_us() - w0) / 1000ULL;
    assert(waited_ms >= 300 && waited_ms < 5000);
    clock_lockstep_deinit(&slot);
    unsetenv("FLOW_LOCKSTEP_STALL_CAP_MS");

    clock_barrier_set_expected(0);
    clock_detach_shm();
    clock_set_mode(CLOCK_MODE_SOFT_RT);
}

int main(void) {
    test_clock_modes();
    test_clock_shm_and_seed();
    test_lockstep_barrier();
    test_lockstep_fail_closed();
    printf("test_clock_service: ALL PASSED\n");
    return 0;
}
