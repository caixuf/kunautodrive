#include "task_interface.h"
#include "task_lifecycle_internal.h"
#include "scheduler.h"
#include "message_bus.h"
#include "error_codes.h"
#include "clock_service.h"
#include "platform_pal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sched.h>
#include <errno.h>

/* ── 生命周期单一真相源（契约见 task_interface.h 文件头）────────
 * TaskBase.state 为唯一权威，转移表在此裁决；反射状态机 sm 只是
 * 投影，镜像被拒显式计数后强制对齐，决策永不读 sm.current。
 *
 * 锁序（全局）：scheduler mutex > lifecycle_mutex > task mutex；
 * trigger_mutex 只在 scheduler mutex 之下或单独持有，持 trigger
 * 时可读 task mutex，不得反向。execute/cleanup/join/等 lease
 * 一律在 lifecycle_mutex 外；SM 镜像回调在 lifecycle_mutex 下
 * 运行，禁止重入生命周期 API。R3：initialize/cleanup 移出
 * lifecycle_mutex，靠 initializing 守卫显式拒绝重入；自有线程
 * execute+cleanup 与 dispatch 共用 in-flight lease 记账。 */

bool task_abi_valid(const TaskBase* task) {
    /* Atomic magic: a concurrent destroy loser reads it while
     * the winner clears it (TSAN-verified). */
    return task &&
           __atomic_load_n(&task->magic, __ATOMIC_ACQUIRE) ==
               TASK_BASE_MAGIC &&
           task->abi_version == TASK_BASE_ABI_VERSION &&
           task->struct_size == (uint32_t)sizeof(TaskBase);
}

/* R3: initialize/cleanup callback reentrancy guard.  The callback
 * runs outside lifecycle_mutex (slow initialize must not block
 * stop/state queries), so a lifecycle API called from inside it
 * would otherwise self-deadlock or corrupt the landing; refuse
 * explicitly with ERR_BUSY instead. */
static bool callback_self(TaskBase* task) {
    if (!task_abi_valid(task)) return false;
    pthread_mutex_lock(&task->mutex);
    bool self = task->initializing &&
                pthread_equal(pthread_self(), task->initializing_thread);
    pthread_mutex_unlock(&task->mutex);
    return self;
}

static int reject_callback_reentry(TaskBase* task, const char* api) {
    if (!callback_self(task)) return 0;
    fprintf(stderr, "[task] '%s': %s re-entered from initialize/cleanup "
            "callback, refusing (ERR_BUSY)\n", task->config.name, api);
    return ERR_BUSY;
}

static void callback_guard_begin(TaskBase* task) {
    pthread_mutex_lock(&task->mutex);
    task->initializing = true;
    task->initializing_thread = pthread_self();
    pthread_mutex_unlock(&task->mutex);
}

static void callback_guard_end(TaskBase* task) {
    pthread_mutex_lock(&task->mutex);
    task->initializing = false;
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_cond_broadcast(&task->lifecycle_cv);
    pthread_mutex_unlock(&task->lifecycle_mutex);
}

/* Run cleanup under the reentrancy guard (caller holds no locks). */
static void run_cleanup(TaskBase* task) {
    if (!task->vtable || !task->vtable->cleanup) return;
    callback_guard_begin(task);
    task->vtable->cleanup(task);
    callback_guard_end(task);
}

const char* task_state_name(TaskState state) {
    switch (state) {
        case TASK_STATE_UNKNOWN:     return "UNKNOWN";
        case TASK_STATE_INITIALIZED: return "INITIALIZED";
        case TASK_STATE_RUNNING:     return "RUNNING";
        case TASK_STATE_STOPPING:    return "STOPPING";
        case TASK_STATE_STOPPED:     return "STOPPED";
        case TASK_STATE_ERROR:       return "ERROR";
        default:                     return "INVALID";
    }
}

static bool lifecycle_legal(TaskState from, TaskState to) {
    switch (from) {
        case TASK_STATE_INITIALIZED:
            return to == TASK_STATE_RUNNING || to == TASK_STATE_STOPPED ||
                   to == TASK_STATE_ERROR;
        case TASK_STATE_RUNNING:
            return to == TASK_STATE_STOPPING || to == TASK_STATE_STOPPED ||
                   to == TASK_STATE_ERROR;
        case TASK_STATE_STOPPING:
            return to == TASK_STATE_STOPPED || to == TASK_STATE_ERROR;
        case TASK_STATE_STOPPED:
        case TASK_STATE_ERROR:
            return to == TASK_STATE_INITIALIZED;
        case TASK_STATE_UNKNOWN:
        default:
            return false;
    }
}

/* Map a target TaskState to the SM event that mirrors it. */
static EventId task_state_to_event(TaskState new_state) {
    switch (new_state) {
        case TASK_STATE_RUNNING:     return SM_EVENT_START;
        case TASK_STATE_STOPPING:    return SM_EVENT_STOP;
        case TASK_STATE_STOPPED:     return SM_EVENT_DONE;
        case TASK_STATE_ERROR:       return SM_EVENT_ERROR;
        case TASK_STATE_INITIALIZED: return SM_EVENT_RESTART;
        default:                     return SM_EVENT_NONE;
    }
}

static StateId task_state_to_sm(TaskState state) {
    switch (state) {
        case TASK_STATE_INITIALIZED: return SM_STATE_INITIALIZED;
        case TASK_STATE_RUNNING:     return SM_STATE_RUNNING;
        case TASK_STATE_STOPPING:    return SM_STATE_STOPPING;
        case TASK_STATE_STOPPED:     return SM_STATE_STOPPED;
        case TASK_STATE_ERROR:       return SM_STATE_ERROR;
        default:                     return SM_STATE_UNKNOWN;
    }
}

/* Caller must hold task->lifecycle_mutex.  SM callbacks (guard/entry)
 * run under it: they must not call lifecycle APIs (task_start/stop/
 * restart/transition) re-entrantly.  No in-tree task registers such
 * callbacks. */
static int transition_locked(TaskBase* task, TaskState new_state) {
    pthread_mutex_lock(&task->mutex);
    TaskState old = task->state;
    if (!lifecycle_legal(old, new_state)) {
        task->transition_reject_count++;
        uint32_t rejects = task->transition_reject_count;
        pthread_mutex_unlock(&task->mutex);
        fprintf(stderr,
                "[task] '%s': illegal transition %s -> %s rejected "
                "(reject #%u, state unchanged)\n",
                task->config.name, task_state_name(old),
                task_state_name(new_state), rejects);
        return ERR_ILLEGAL_TRANSITION;
    }
    task->state = new_state;
    /* Own-thread ownership ends at terminal landing: the thread is
     * done, so the task may be registered to a scheduler or
     * restarted without a stale dual-driver refusal.  Scheduler
     * ownership (DISPATCH/OBSERVE) survives terminal states until
     * unregister/destroy. */
    if ((new_state == TASK_STATE_STOPPED || new_state == TASK_STATE_ERROR) &&
        task->drive_owner == TASK_DRIVE_OWN_THREAD)
        task->drive_owner = TASK_DRIVE_NONE;
    pthread_mutex_unlock(&task->mutex);

    /* Mirror into the reflective SM (projection only).  The standard
     * table (③) lacks INITIALIZED->STOPPED and STOPPING->ERROR, so a
     * mirror rejection there is expected until ③ completes the table.
     * R2: after counting the rejection, force-align the projection to
     * the authoritative state so sm.current never lags/forks; the
     * reject counter stays as the acceptance signal for ③.  Forced
     * alignment does not run SM entry callbacks (projection only). */
    if (task->sm_enabled) {
        EventId ev = task_state_to_event(new_state);
        if (ev != SM_EVENT_NONE) {
            int rc = statem_send_event_ex(&task->sm, ev, task);
            StateId want = task_state_to_sm(new_state);
            if (rc != ERR_OK || task->sm.current != want) {
                pthread_mutex_lock(&task->mutex);
                task->sm_mirror_reject_count++;
                uint32_t rejects = task->sm_mirror_reject_count;
                pthread_mutex_unlock(&task->mutex);
                fprintf(stderr,
                        "[task] '%s': SM mirror %s -> %s rejected rc=%d "
                        "(mirror reject #%u; projection force-aligned, "
                        "TaskState remains authoritative)\n",
                        task->config.name, task_state_name(old),
                        task_state_name(new_state), rc, rejects);
                task->sm.previous = task_state_to_sm(old);
                task->sm.current = want;
                task->sm.last_event = ev;
                task->sm.entered_at_us = clock_now_monotonic_wall_us();
            }
        }
    }
    return 0;
}

int task_transition_state(TaskBase* task, TaskState new_state) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_transition_state");
    if (reentry) return reentry;
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    bool destroying = task->destroying;
    pthread_mutex_unlock(&task->mutex);
    if (destroying) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    int rc = transition_locked(task, new_state);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return rc;
}

void task_note_execution_result(TaskBase* task, int ret) {
    if (!task_abi_valid(task)) return;
    pthread_mutex_lock(&task->mutex);
    task->stats.execution_count++;
    if (ret != 0) task->stats.error_count++;
    pthread_mutex_unlock(&task->mutex);
}

/* ── Drive ownership ──────────────────────────────────── */

int task_drive_claim(TaskBase* task, TaskDriveOwner owner,
                     void* scheduler_ref, int entry_id) {
    if (!task_abi_valid(task) || !scheduler_ref) return ERR_INVALID_PARAM;
    if (owner != TASK_DRIVE_SCHEDULER_DISPATCH &&
        owner != TASK_DRIVE_SCHEDULER_OBSERVE) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_drive_claim");
    if (reentry) return reentry;
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    bool destroying = task->destroying;
    bool executing = task->dispatch_in_flight > 0 || task->initializing;
    bool thread_alive = task->thread_joinable;
    pthread_mutex_unlock(&task->mutex);
    if (destroying) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    /* R3: a DISPATCH claim must never land while an own-thread
     * execute/cleanup is in flight or its thread is unreaped
     * (OBSERVE unregister-while-running then re-register DISPATCH
     * was the dual-execute bypass).  OBSERVE re-claim is harmless:
     * workers never dispatch it. */
    if (owner == TASK_DRIVE_SCHEDULER_DISPATCH &&
        (executing || thread_alive)) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr,
                "[task] '%s': DISPATCH claim refused, own-thread "
                "execute/thread still live (dual-driver guard)\n",
                task->config.name);
        return ERR_BUSY;
    }
    if (task->drive_owner != TASK_DRIVE_NONE) {
        TaskDriveOwner cur = task->drive_owner;
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr,
                "[task] '%s': drive ownership already held (%d), "
                "refusing second driver (%d)\n",
                task->config.name, (int)cur, (int)owner);
        return ERR_BUSY;
    }
    task->drive_owner = owner;
    task->drive_owner_ref = scheduler_ref;
    task->drive_entry_id = entry_id;
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return 0;
}

int task_drive_release(TaskBase* task, void* scheduler_ref) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&task->lifecycle_mutex);
    if ((task->drive_owner == TASK_DRIVE_SCHEDULER_DISPATCH ||
         task->drive_owner == TASK_DRIVE_SCHEDULER_OBSERVE) &&
        task->drive_owner_ref == scheduler_ref) {
        pthread_mutex_lock(&task->mutex);
        bool executing = task->dispatch_in_flight > 0 ||
                         task->initializing;
        pthread_mutex_unlock(&task->mutex);
        /* R3: DISPATCH ownership cannot be released mid-execute;
         * that silently handed the task to a second driver.
         * OBSERVE release is a choreo/stats detach only: the
         * own-thread lease keeps blocking DISPATCH claims. */
        if (task->drive_owner == TASK_DRIVE_SCHEDULER_DISPATCH &&
            executing) {
            pthread_mutex_unlock(&task->lifecycle_mutex);
            fprintf(stderr,
                    "[task] '%s': drive release refused, DISPATCH "
                    "execute in flight (ERR_BUSY)\n",
                    task->config.name);
            return ERR_BUSY;
        }
        task->drive_owner = TASK_DRIVE_NONE;
        task->drive_owner_ref = NULL;
        task->drive_entry_id = -1;
    }
    pthread_cond_broadcast(&task->lifecycle_cv);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return 0;
}

bool task_execute_busy(TaskBase* task) {
    if (!task_abi_valid(task)) return false;
    pthread_mutex_lock(&task->mutex);
    bool busy = task->dispatch_in_flight > 0 || task->initializing;
    pthread_mutex_unlock(&task->mutex);
    return busy;
}

TaskDriveOwner task_get_drive_owner(TaskBase* task) {
    if (!task_abi_valid(task)) return TASK_DRIVE_NONE;
    pthread_mutex_lock(&task->lifecycle_mutex);
    TaskDriveOwner owner = task->drive_owner;
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return owner;
}

/* ── Dispatch lease ───────────────────────────────────── */

int task_dispatch_claim(TaskBase* task, void* scheduler_ref) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_dispatch_claim");
    if (reentry) return reentry;
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    bool destroying = task->destroying;
    pthread_mutex_unlock(&task->mutex);
    if (destroying) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    if (task->drive_owner != TASK_DRIVE_SCHEDULER_DISPATCH ||
        task->drive_owner_ref != scheduler_ref) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    pthread_mutex_lock(&task->mutex);
    TaskState state = task->state;
    bool should_stop = task->should_stop;
    uint32_t in_flight = task->dispatch_in_flight;
    pthread_mutex_unlock(&task->mutex);

    if (in_flight > 0) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    if (should_stop ||
        (state != TASK_STATE_INITIALIZED && state != TASK_STATE_RUNNING)) {
        /* Stop won the race (or terminal): execute must not run.
         * Not counted as an illegal-transition attempt by the task;
         * the scheduler counts the dropped dispatch. */
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_ILLEGAL_TRANSITION;
    }
    if (state == TASK_STATE_INITIALIZED) {
        int rc = transition_locked(task, TASK_STATE_RUNNING);
        if (rc != 0) {
            pthread_mutex_unlock(&task->lifecycle_mutex);
            return rc;
        }
    }
    pthread_mutex_lock(&task->mutex);
    task->dispatch_in_flight = 1;
    task->dispatch_thread = pthread_self();
    task->dispatch_thread_valid = true;
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return 0;
}

int task_ensure_initialized(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_ensure_initialized");
    if (reentry) return reentry;
    pthread_mutex_lock(&task->mutex);
    bool done = task->initialize_done;
    bool busy = task->initializing;
    pthread_mutex_unlock(&task->mutex);
    if (done) return 0;
    if (busy) return ERR_BUSY;  /* lease guarantees single initializer */

    /* R3: initialize runs outside lifecycle_mutex (a slow
     * initialize must not block stop/state queries) under the
     * reentrancy guard; the caller's execute lease stays held, so
     * unregister/destroy/DISPATCH-claim remain blocked meanwhile. */
    callback_guard_begin(task);
    int ret = 0;
    if (task->vtable && task->vtable->initialize)
        ret = task->vtable->initialize(task);
    callback_guard_end(task);
    if (ret != 0) {
        fprintf(stderr, "[task] '%s': initialize failed ret=%d, "
                "landing ERROR (cleanup not called)\n",
                task->config.name, ret);
        task_note_execution_result(task, ret);
        /* Land ERROR from RUNNING/STOPPING/INITIALIZED alike; a
         * stop that raced initialize waits on the lease and then
         * observes the ERROR landing (never masked as STOPPED). */
        pthread_mutex_lock(&task->lifecycle_mutex);
        pthread_mutex_lock(&task->mutex);
        TaskState cur = task->state;
        pthread_mutex_unlock(&task->mutex);
        if (cur == TASK_STATE_RUNNING || cur == TASK_STATE_STOPPING ||
            cur == TASK_STATE_INITIALIZED)
            transition_locked(task, TASK_STATE_ERROR);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ret < 0 ? ret : ERR_INTERNAL;
    }
    pthread_mutex_lock(&task->mutex);
    task->initialize_done = true;
    pthread_mutex_unlock(&task->mutex);
    return 0;
}

void task_dispatch_release(TaskBase* task, int exec_ret, bool ran_execute) {
    if (!task_abi_valid(task)) return;

    if (ran_execute) task_note_execution_result(task, exec_ret);

    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    TaskState state = task->state;
    bool initialize_done = task->initialize_done;
    pthread_mutex_unlock(&task->mutex);

    /* Landing: error always lands ERROR (never masked by STOPPING);
     * success while STOPPING lands STOPPED; a claimed-but-not-run
     * dispatch (gate denial / stop raced in) while STOPPING also
     * lands STOPPED so task_stop never waits on a dangling state. */
    TaskState target = TASK_STATE_UNKNOWN;
    if (ran_execute && exec_ret != 0 &&
        (state == TASK_STATE_RUNNING || state == TASK_STATE_STOPPING))
        target = TASK_STATE_ERROR;
    else if (state == TASK_STATE_STOPPING)
        target = TASK_STATE_STOPPED;

    if (target != TASK_STATE_UNKNOWN && initialize_done &&
        task->vtable && task->vtable->cleanup) {
        /* Cleanup outside lifecycle_mutex, lease still held so a
         * concurrent task_stop keeps waiting for the landing. */
        pthread_mutex_unlock(&task->lifecycle_mutex);
        run_cleanup(task);
        pthread_mutex_lock(&task->lifecycle_mutex);
        pthread_mutex_lock(&task->mutex);
        task->initialize_done = false;
        pthread_mutex_unlock(&task->mutex);
    }

    if (target != TASK_STATE_UNKNOWN) {
        pthread_mutex_lock(&task->mutex);
        TaskState cur = task->state;
        pthread_mutex_unlock(&task->mutex);
        if (cur == TASK_STATE_RUNNING || cur == TASK_STATE_STOPPING)
            transition_locked(task, target);
    }

    pthread_mutex_lock(&task->mutex);
    if (task->dispatch_in_flight > 0) task->dispatch_in_flight--;
    task->dispatch_thread_valid = false;
    pthread_mutex_unlock(&task->mutex);
    pthread_cond_broadcast(&task->lifecycle_cv);
    pthread_mutex_unlock(&task->lifecycle_mutex);
}

int task_lifecycle_reset(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_lifecycle_reset");
    if (reentry) return reentry;
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    TaskState state = task->state;
    bool destroying = task->destroying;
    bool executing = task->dispatch_in_flight > 0 || task->initializing;
    pthread_mutex_unlock(&task->mutex);
    if (destroying || executing) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    if (state != TASK_STATE_STOPPED && state != TASK_STATE_ERROR) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_ILLEGAL_TRANSITION;
    }
    int rc = transition_locked(task, TASK_STATE_INITIALIZED);
    if (rc == 0) {
        pthread_mutex_lock(&task->mutex);
        task->should_stop = false;
        task->initialize_done = false;
        task->thread_join_claimed = false;
        if (task->drive_owner == TASK_DRIVE_OWN_THREAD)
            task->drive_owner = TASK_DRIVE_NONE;
        pthread_mutex_unlock(&task->mutex);
    }
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return rc;
}

/* ── Thread entry ─────────────────────────────────────── */

static void* task_thread_fn(void* arg) {
    TaskBase* task = (TaskBase*)arg;

    flow_pal_thread_set_current_name(task->config.name);

    /* initialize already ran synchronously in task_start; state is
     * RUNNING.  A stop racing thread creation is seen via
     * should_stop/STOPPING and execute is skipped, cleanup still runs. */
    pthread_mutex_lock(&task->mutex);
    task->stats.start_time = clock_now_monotonic_wall_us();
    /* R3: own-thread execute+cleanup holds the same in-flight
     * lease as a scheduler dispatch, so unregister/DISPATCH-claim/
     * destroy can see it and never dual-drive this task. */
    task->dispatch_in_flight = 1;
    task->dispatch_thread = pthread_self();
    task->dispatch_thread_valid = true;
    bool stop_requested = task->should_stop ||
                          task->state == TASK_STATE_STOPPING;
    pthread_mutex_unlock(&task->mutex);

    int final_ret = 0;
    bool ran_execute = false;
    if (!stop_requested && task->vtable && task->vtable->execute) {
        ran_execute = true;
        final_ret = task->vtable->execute(task);
        task_note_execution_result(task, final_ret);
    }

    pthread_mutex_lock(&task->mutex);
    bool initialize_done = task->initialize_done;
    pthread_mutex_unlock(&task->mutex);
    if (initialize_done)
        run_cleanup(task);

    pthread_mutex_lock(&task->mutex);
    task->initialize_done = false;
    uint64_t end = clock_now_monotonic_wall_us();
    if (task->stats.start_time > 0 && end > task->stats.start_time)
        task->stats.total_run_time += end - task->stats.start_time;
    TaskState cur = task->state;
    pthread_mutex_unlock(&task->mutex);

    if (cur == TASK_STATE_RUNNING || cur == TASK_STATE_STOPPING) {
        task_transition_state(task, (ran_execute && final_ret != 0)
                                        ? TASK_STATE_ERROR
                                        : TASK_STATE_STOPPED);
    }
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    task->dispatch_in_flight = 0;
    task->dispatch_thread_valid = false;
    pthread_mutex_unlock(&task->mutex);
    pthread_cond_broadcast(&task->lifecycle_cv);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return NULL;
}

/* ── Public API ───────────────────────────────────────── */

int task_base_init(TaskBase* task, const TaskInterface* vtable,
                   const TaskConfig* config) {
    if (!task || !config) return ERR_INVALID_PARAM;

    if (__atomic_load_n(&task->magic, __ATOMIC_ACQUIRE) ==
        TASK_BASE_MAGIC) {
        if (!task_abi_valid(task)) {
            fprintf(stderr, "[task_base_init] ABI mismatch "
                    "(version/size), refusing to touch old-layout task\n");
            return ERR_INVALID_PARAM;
        }
        /* Re-init of a live task would memset its mutexes/lease:
         * refuse while running, registered, or holding a lease. */
        pthread_mutex_lock(&task->lifecycle_mutex);
        pthread_mutex_lock(&task->mutex);
        bool live = task->state == TASK_STATE_RUNNING ||
                    task->state == TASK_STATE_STOPPING ||
                    task->dispatch_in_flight > 0 ||
                    task->initializing || task->destroying ||
                    task->thread_joinable ||
                    task->drive_owner != TASK_DRIVE_NONE;
        pthread_mutex_unlock(&task->mutex);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        if (live) {
            fprintf(stderr, "[task_base_init] '%s': task still live/"
                    "registered, refusing re-init\n", task->config.name);
            return ERR_BUSY;
        }
        statem_cleanup(&task->sm);
        pthread_cond_destroy(&task->lifecycle_cv);
        pthread_mutex_destroy(&task->mutex);
        pthread_mutex_destroy(&task->lifecycle_mutex);
    }

    memset(task, 0, sizeof(*task));
    task->vtable = vtable;
    task->config = *config;
    task->state  = TASK_STATE_INITIALIZED;
    task->drive_entry_id = -1;

    /* Reflective SM (projection only).  statem_init copies the name
     * into its own buffer, so the stack config name is safe. */
    statem_init(&task->sm, SM_TABLE_STANDARD,
                SM_STATE_INITIALIZED, task->config.name);
    task->sm_enabled = true;
    task->sm.trace_enabled = true;
    statem_set_illegal_policy(&task->sm, SM_ILLEGAL_REJECT);

    if (pthread_mutex_init(&task->mutex, NULL) != 0) return ERR_INTERNAL;
    if (pthread_mutex_init(&task->lifecycle_mutex, NULL) != 0) {
        pthread_mutex_destroy(&task->mutex);
        return ERR_INTERNAL;
    }
    if (pthread_cond_init(&task->lifecycle_cv, NULL) != 0) {
        pthread_mutex_destroy(&task->lifecycle_mutex);
        pthread_mutex_destroy(&task->mutex);
        return ERR_INTERNAL;
    }
    /* Handshake last: magic present means sync primitives are live. */
    task->abi_version = TASK_BASE_ABI_VERSION;
    task->struct_size = (uint32_t)sizeof(TaskBase);
    __atomic_store_n(&task->magic, TASK_BASE_MAGIC, __ATOMIC_RELEASE);
    return 0;
}

static void destroy_claim_clear(TaskBase* task) {
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    task->destroying = false;
    pthread_mutex_unlock(&task->mutex);
    pthread_cond_broadcast(&task->lifecycle_cv);
    pthread_mutex_unlock(&task->lifecycle_mutex);
}

int task_base_destroy(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_base_destroy");
    if (reentry) return reentry;

    /* R3: single destroy claim.  While claimed, start/dispatch/
     * drive-claim/transition refuse, so the live check below
     * cannot be raced into a half-destroyed task; a concurrent
     * second destroy gets ERR_BUSY instead of double-destroying
     * the sync primitives.  Every BUSY path clears the claim and
     * leaves entry/ownership/state untouched (no side effects). */
    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    if (task->destroying) {
        pthread_mutex_unlock(&task->mutex);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }
    task->destroying = true;
    bool live = task->state == TASK_STATE_RUNNING ||
                task->state == TASK_STATE_STOPPING ||
                task->dispatch_in_flight > 0 ||
                task->initializing ||
                task->thread_joinable;
    TaskDriveOwner owner = task->drive_owner;
    void* owner_ref = task->drive_owner_ref;
    int entry_id = task->drive_entry_id;
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    if (live) {
        fprintf(stderr, "[task_base_destroy] '%s': task still live, "
                "refusing destroy (stop it first)\n", task->config.name);
        destroy_claim_clear(task);
        return ERR_BUSY;
    }

    /* Unregister first so no scheduler entry dangles into freed
     * sync primitives; this also releases drive ownership.  A
     * BUSY unregister (execute raced in before the claim) aborts
     * the destroy with ownership/entry intact. */
    if ((owner == TASK_DRIVE_SCHEDULER_DISPATCH ||
         owner == TASK_DRIVE_SCHEDULER_OBSERVE) && owner_ref && entry_id >= 0) {
        int rc = scheduler_unregister_task((Scheduler*)owner_ref, entry_id);
        if (rc != 0 && task_get_drive_owner(task) != TASK_DRIVE_NONE) {
            destroy_claim_clear(task);
            return rc;
        }
    }

    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    live = task->state == TASK_STATE_RUNNING ||
           task->state == TASK_STATE_STOPPING ||
           task->dispatch_in_flight > 0 || task->initializing ||
           task->thread_joinable;
    if (!live) {
        task->state = TASK_STATE_UNKNOWN;
        __atomic_store_n(&task->magic, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    if (live) {
        destroy_claim_clear(task);
        return ERR_BUSY;
    }

    statem_cleanup(&task->sm);
    /* Sync primitives intentionally NOT pthread_*_destroy'ed:
     * a concurrent destroy loser may still be locking them to
     * observe the claim/magic and must fail cleanly (ERR_BUSY /
     * ERR_INVALID_PARAM), not lock destroyed primitives.  The
     * storage is caller-owned; task_base_init memsets and
     * re-initializes before any reuse. */
    return 0;
}

int task_start(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_start");
    if (reentry) return reentry;
    if (!task->vtable || !task->vtable->execute) {
        fprintf(stderr, "[task_start] '%s': no execute(), refusing "
                "fake start\n", task->config.name);
        return ERR_INVALID_PARAM;
    }

    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    TaskState s = task->state;
    bool destroying = task->destroying;
    pthread_mutex_unlock(&task->mutex);
    if (destroying) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_BUSY;
    }

    if (s == TASK_STATE_RUNNING || s == TASK_STATE_STOPPING) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr, "[task_start] '%s': already %s, refusing second thread\n",
                task->config.name, task_state_name(s));
        return ERR_BUSY;
    }
    if (s != TASK_STATE_INITIALIZED) {
        int rc = transition_locked(task, TASK_STATE_RUNNING);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return rc;
    }
    if (task->drive_owner == TASK_DRIVE_SCHEDULER_DISPATCH) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr, "[task_start] '%s': scheduler-driven task, "
                "refusing own-thread start (dual driver)\n",
                task->config.name);
        return ERR_BUSY;
    }
    if (task->drive_owner == TASK_DRIVE_NONE)
        task->drive_owner = TASK_DRIVE_OWN_THREAD;

    pthread_mutex_lock(&task->mutex);
    task->should_stop = false;
    task->thread_join_claimed = false;
    pthread_mutex_unlock(&task->mutex);

    /* R3: claim RUNNING + execute lease first, then run initialize
     * outside lifecycle_mutex.  A slow initialize no longer blocks
     * stop/state queries; a racing stop transitions to STOPPING
     * and waits on the lease, and start then refuses to create
     * the thread (stop finalizes cleanup + STOPPED).  Initialize
     * failure lands ERROR, never a fake Started, no cleanup. */
    int rc = transition_locked(task, TASK_STATE_RUNNING);
    if (rc != 0) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return rc;
    }
    pthread_mutex_lock(&task->mutex);
    task->dispatch_in_flight = 1;
    task->dispatch_thread = pthread_self();
    task->dispatch_thread_valid = true;
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);

    int init_rc = task_ensure_initialized(task);

    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    task->dispatch_in_flight = 0;
    task->dispatch_thread_valid = false;
    TaskState after_init = task->state;
    bool initialize_done = task->initialize_done;
    pthread_mutex_unlock(&task->mutex);
    pthread_cond_broadcast(&task->lifecycle_cv);
    if (init_rc != 0) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return init_rc;
    }
    if (after_init != TASK_STATE_RUNNING) {
        /* Stop (or a terminal landing) raced initialize: do not
         * create the thread.  STOPPING cleanup is owned by the
         * waiting stop; a terminal landing here cleans up once. */
        pthread_mutex_unlock(&task->lifecycle_mutex);
        if (after_init == TASK_STATE_STOPPED ||
            after_init == TASK_STATE_ERROR) {
            if (initialize_done) run_cleanup(task);
            pthread_mutex_lock(&task->mutex);
            task->initialize_done = false;
            pthread_mutex_unlock(&task->mutex);
        }
        fprintf(stderr, "[task_start] '%s': stop raced initialize "
                "(state %s), thread not created\n",
                task->config.name, task_state_name(after_init));
        return ERR_BUSY;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

    bool want_fifo = task->config.priority >= TASK_PRIORITY_HIGH;
    bool fifo_armed = false;
    if (want_fifo) {
        struct sched_param sp;
        sp.sched_priority = (task->config.priority == TASK_PRIORITY_CRITICAL) ? 80 : 60;
        if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0 &&
            pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == 0 &&
            pthread_attr_setschedparam(&attr, &sp) == 0) {
            fifo_armed = true;
        } else {
            fprintf(stderr,
                    "[task_start] '%s': SCHED_FIFO attr refused, using SCHED_OTHER\n",
                    task->config.name);
        }
    }

    if (task->config.cpu_affinity_mask != 0 &&
        flow_pal_has_capability(FLOW_PAL_CAP_THREAD_AFFINITY)) {
        if (flow_pal_thread_attr_set_affinity(&attr, task->config.cpu_affinity_mask) != 0) {
            fprintf(stderr, "[task_start] '%s': cpu affinity mask 0x%lx refused\n",
                    task->config.name,
                    (unsigned long)task->config.cpu_affinity_mask);
        }
    }

    int ret = pthread_create(&task->thread, &attr, task_thread_fn, task);
    if (ret != 0 && fifo_armed) {
        fprintf(stderr,
                "[task_start] '%s': pthread_create with SCHED_FIFO failed (%s), "
                "retrying with SCHED_OTHER\n",
                task->config.name, strerror(ret));
        pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED);
        pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
        fifo_armed = false;
        ret = pthread_create(&task->thread, &attr, task_thread_fn, task);
    }
    pthread_attr_destroy(&attr);

    if (ret != 0) {
        fprintf(stderr, "[task_start] pthread_create failed for '%s': %s\n",
                task->config.name, strerror(ret));
        /* initialize succeeded, so cleanup runs (outside the
         * lifecycle lock, under the reentrancy guard) before the
         * ERROR landing. */
        pthread_mutex_unlock(&task->lifecycle_mutex);
        run_cleanup(task);
        pthread_mutex_lock(&task->lifecycle_mutex);
        pthread_mutex_lock(&task->mutex);
        task->initialize_done = false;
        TaskState cur = task->state;
        pthread_mutex_unlock(&task->mutex);
        if (cur == TASK_STATE_RUNNING || cur == TASK_STATE_STOPPING)
            transition_locked(task, TASK_STATE_ERROR);
        pthread_cond_broadcast(&task->lifecycle_cv);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return ERR_INTERNAL;
    }

    pthread_mutex_lock(&task->mutex);
    task->thread_joinable = true;
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);

    if (want_fifo || task->config.cpu_affinity_mask) {
        printf("[task_start] '%s': prio=%d, policy=%s, cpu_mask=0x%lx\n",
               task->config.name, task->config.priority,
               fifo_armed ? "FIFO" : "OTHER",
               (unsigned long)task->config.cpu_affinity_mask);
    }
    return 0;
}

int task_stop(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_stop");
    if (reentry) return reentry;

    pthread_mutex_lock(&task->lifecycle_mutex);

    /* Self-stop can neither join nor wait for itself: explicit busy,
     * state untouched, external thread must stop the task. */
    pthread_mutex_lock(&task->mutex);
    bool self_dispatch = task->dispatch_thread_valid &&
                         pthread_equal(pthread_self(), task->dispatch_thread);
    bool self_thread = task->thread_joinable &&
                       pthread_equal(pthread_self(), task->thread);
    pthread_mutex_unlock(&task->mutex);
    if (self_dispatch || self_thread) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr, "[task_stop] '%s': self-stop refused (ERR_BUSY)\n",
                task->config.name);
        return ERR_BUSY;
    }

    for (;;) {
        pthread_mutex_lock(&task->mutex);
        TaskState s = task->state;
        bool joinable = task->thread_joinable;
        bool join_claimed = task->thread_join_claimed;
        uint32_t in_flight = task->dispatch_in_flight;
        pthread_t to_join = task->thread;
        pthread_mutex_unlock(&task->mutex);

        if (s == TASK_STATE_UNKNOWN || s == TASK_STATE_INITIALIZED) {
            int rc = transition_locked(task, TASK_STATE_STOPPED);
            pthread_mutex_unlock(&task->lifecycle_mutex);
            return rc;
        }
        if (s == TASK_STATE_RUNNING) {
            int rc = transition_locked(task, TASK_STATE_STOPPING);
            if (rc != 0) {
                pthread_mutex_unlock(&task->lifecycle_mutex);
                return rc;
            }
            pthread_mutex_lock(&task->mutex);
            task->should_stop = true;
            pthread_mutex_unlock(&task->mutex);
            continue;
        }
        if (s == TASK_STATE_STOPPING) {
            pthread_mutex_lock(&task->mutex);
            task->should_stop = true;
            pthread_mutex_unlock(&task->mutex);
        }

        /* STOPPING / STOPPED / ERROR: reap thread, wait lease, or
         * finalize a scheduler-driven task with nothing in flight.
         * thread_join_claimed doubles as the finalize claim so
         * concurrent stops wait instead of double-join/cleanup. */
        if (joinable && !join_claimed) {
            pthread_mutex_lock(&task->mutex);
            task->thread_joinable = false;
            task->thread_join_claimed = true;
            pthread_mutex_unlock(&task->mutex);
            pthread_mutex_unlock(&task->lifecycle_mutex);
            pthread_join(to_join, NULL);
            pthread_mutex_lock(&task->lifecycle_mutex);
            pthread_cond_broadcast(&task->lifecycle_cv);
            continue;
        }
        if (join_claimed && s == TASK_STATE_STOPPING) {
            /* Another stop is joining/finalizing; wait for landing. */
            pthread_cond_wait(&task->lifecycle_cv, &task->lifecycle_mutex);
            continue;
        }
        if (in_flight > 0) {
            /* Dispatch lease held: execute (and its ERROR landing)
             * completes before stop returns. */
            pthread_cond_wait(&task->lifecycle_cv, &task->lifecycle_mutex);
            continue;
        }
        if (s == TASK_STATE_STOPPING) {
            pthread_mutex_lock(&task->mutex);
            task->thread_join_claimed = true; /* finalize claim */
            bool initialize_done = task->initialize_done;
            pthread_mutex_unlock(&task->mutex);
            if (initialize_done && task->vtable && task->vtable->cleanup) {
                pthread_mutex_unlock(&task->lifecycle_mutex);
                run_cleanup(task);
                pthread_mutex_lock(&task->lifecycle_mutex);
                pthread_mutex_lock(&task->mutex);
                task->initialize_done = false;
                pthread_mutex_unlock(&task->mutex);
            }
            pthread_mutex_lock(&task->mutex);
            TaskState cur = task->state;
            pthread_mutex_unlock(&task->mutex);
            if (cur == TASK_STATE_STOPPING)
                transition_locked(task, TASK_STATE_STOPPED);
            pthread_cond_broadcast(&task->lifecycle_cv);
            pthread_mutex_unlock(&task->lifecycle_mutex);
            return 0;
        }
        /* STOPPED/ERROR, thread reaped, no lease: idempotent. */
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return 0;
    }
}

int task_restart(TaskBase* task) {
    if (!task_abi_valid(task)) return ERR_INVALID_PARAM;
    int reentry = reject_callback_reentry(task, "task_restart");
    if (reentry) return reentry;
    if (task_get_drive_owner(task) == TASK_DRIVE_SCHEDULER_DISPATCH) {
        fprintf(stderr, "[task_restart] '%s': scheduler-driven task, "
                "refusing own-thread restart (dual driver)\n",
                task->config.name);
        return ERR_BUSY;
    }
    int rc = task_stop(task);
    if (rc != 0) return rc;
    rc = task_lifecycle_reset(task);
    if (rc != 0) return rc;
    pthread_mutex_lock(&task->mutex);
    task->restart_count++;
    pthread_mutex_unlock(&task->mutex);
    return task_start(task);
}

TaskState task_get_state(TaskBase* task) {
    if (!task_abi_valid(task)) return TASK_STATE_UNKNOWN;
    pthread_mutex_lock(&task->mutex);
    TaskState s = task->state;
    pthread_mutex_unlock(&task->mutex);
    return s;
}

const TaskStats* task_get_stats(TaskBase* task) {
    if (!task_abi_valid(task)) return NULL;
    return &task->stats;
}

int task_get_stats_snapshot(TaskBase* task, TaskStats* out) {
    if (!task_abi_valid(task) || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&task->mutex);
    *out = task->stats;
    pthread_mutex_unlock(&task->mutex);
    return 0;
}

void task_update_heartbeat(TaskBase* task) {
    if (!task_abi_valid(task)) return;
    pthread_mutex_lock(&task->mutex);
    task->stats.last_heartbeat = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&task->mutex);
}

bool task_should_stop(TaskBase* task) {
    if (!task_abi_valid(task)) return true;
    pthread_mutex_lock(&task->mutex);
    bool s = task->should_stop;
    pthread_mutex_unlock(&task->mutex);
    return s;
}

void task_set_custom_config(TaskBase* task, void* config) {
    if (!task_abi_valid(task)) return;
    task->config.custom_config = config;
}

void* task_get_custom_config(TaskBase* task) {
    if (!task_abi_valid(task)) return NULL;
    return task->config.custom_config;
}

/* ── Message-driven subscription (Step 4) ──────────────── */

typedef struct {
    TaskBase*    task;
    MessageBus*  bus;
    char         topic[MSG_BUS_MAX_TOPIC_LEN];
} TaskSubCtx;

static void task_sub_callback(const Message* msg, void* user_data) {
    TaskSubCtx* ctx = (TaskSubCtx*)user_data;
    if (!ctx || !ctx->task) return;
    if (ctx->task->vtable && ctx->task->vtable->on_message) {
        ctx->task->vtable->on_message(ctx->task, msg);
    }
}

int task_subscribe(TaskBase* task, struct MessageBus* bus, const char* topic) {
    if (!task_abi_valid(task) || !bus || !topic) return ERR_INVALID_PARAM;
    if (!task->vtable || !task->vtable->on_message) {
        fprintf(stderr, "[task_subscribe] '%s': no on_message, "
                "refusing dead subscription\n", task->config.name);
        return ERR_INVALID_PARAM;
    }

    TaskSubCtx* ctx = (TaskSubCtx*)malloc(sizeof(TaskSubCtx));
    if (!ctx) return ERR_INTERNAL;
    ctx->task = task;
    ctx->bus  = bus;
    snprintf(ctx->topic, sizeof(ctx->topic), "%s", topic);

    int ret = message_bus_subscribe(bus, topic, task_sub_callback, ctx);
    if (ret != 0) { free(ctx); return ERR_INTERNAL; }
    return 0;
}
