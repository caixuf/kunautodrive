#include "task_interface.h"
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
 * 投影，镜像被拒显式计数+日志，决策永不读 sm.current。 */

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

/* Caller must hold task->lifecycle_mutex.  SM callbacks (guard/entry)
 * run under it: they must not call lifecycle APIs (task_start/stop/
 * transition) re-entrantly.  No in-tree task registers such callbacks. */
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
    pthread_mutex_unlock(&task->mutex);

    /* Mirror into the reflective SM (projection only).  The standard
     * table (③) lacks INITIALIZED->STOPPED and STOPPING->ERROR, so a
     * mirror rejection there is expected until ③ completes the table;
     * count and log it instead of silently forking. */
    if (task->sm_enabled) {
        EventId ev = task_state_to_event(new_state);
        if (ev != SM_EVENT_NONE) {
            int rc = statem_send_event_ex(&task->sm, ev, task);
            if (rc != ERR_OK) {
                pthread_mutex_lock(&task->mutex);
                task->sm_mirror_reject_count++;
                uint32_t rejects = task->sm_mirror_reject_count;
                pthread_mutex_unlock(&task->mutex);
                fprintf(stderr,
                        "[task] '%s': SM mirror %s -> %s rejected rc=%d "
                        "(mirror reject #%u; TaskState remains authoritative)\n",
                        task->config.name, task_state_name(old),
                        task_state_name(new_state), rc, rejects);
            }
        }
    }
    return 0;
}

int task_transition_state(TaskBase* task, TaskState new_state) {
    if (!task) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&task->lifecycle_mutex);
    int rc = transition_locked(task, new_state);
    pthread_mutex_unlock(&task->lifecycle_mutex);
    return rc;
}

void task_note_execution_result(TaskBase* task, int ret) {
    if (!task) return;
    pthread_mutex_lock(&task->mutex);
    task->stats.execution_count++;
    if (ret != 0) task->stats.error_count++;
    pthread_mutex_unlock(&task->mutex);
}

/* ── Thread entry ─────────────────────────────────────── */

static void* task_thread_fn(void* arg) {
    TaskBase* task = (TaskBase*)arg;

    /* 设置线程名（调试友好 — 统一由基础设施层收口，各节点无需再手动 setname）*/
    flow_pal_thread_set_current_name(task->config.name);

    /* State is already RUNNING: task_start claimed it atomically before
     * pthread_create, so a stop racing initialize is seen below instead
     * of being dropped by an INITIALIZED early-return. */
    int final_ret = 0;
    bool ran_execute = false;

    if (task->vtable && task->vtable->initialize) {
        int ret = task->vtable->initialize(task);
        if (ret != 0) {
            task_note_execution_result(task, ret);
            task_transition_state(task, TASK_STATE_ERROR);
            return NULL;
        }
    }

    pthread_mutex_lock(&task->mutex);
    /* 运行时长用 monotonic 墙钟：仿真时钟冻结/快进不得扭曲时长口径。 */
    task->stats.start_time = clock_now_monotonic_wall_us();
    bool stop_requested = task->should_stop ||
                          task->state == TASK_STATE_STOPPING;
    pthread_mutex_unlock(&task->mutex);

    if (!stop_requested && task->vtable && task->vtable->execute) {
        ran_execute = true;
        final_ret = task->vtable->execute(task);
        task_note_execution_result(task, final_ret);
    }

    if (task->vtable && task->vtable->cleanup) {
        task->vtable->cleanup(task);
    }

    pthread_mutex_lock(&task->mutex);
    uint64_t end = clock_now_monotonic_wall_us();
    if (task->stats.start_time > 0 && end > task->stats.start_time)
        task->stats.total_run_time += end - task->stats.start_time;
    TaskState cur = task->state;
    pthread_mutex_unlock(&task->mutex);

    /* 落点：execute/initialize 失败 -> ERROR（含 STOPPING 期间出错，
     * 错误不被停机吞掉）；正常结束/停机 -> STOPPED。已在终态
     * （execute 自行转移）则吸收，不再二次转移。 */
    if (cur == TASK_STATE_RUNNING || cur == TASK_STATE_STOPPING) {
        task_transition_state(task, (ran_execute && final_ret != 0)
                                        ? TASK_STATE_ERROR
                                        : TASK_STATE_STOPPED);
    }

    return NULL;
}

/* ── Public API ───────────────────────────────────────── */

int task_base_init(TaskBase* task, const TaskInterface* vtable, const TaskConfig* config) {
    if (!task || !vtable || !config) return ERR_INVALID_PARAM;

    memset(task, 0, sizeof(*task));
    task->vtable = vtable;
    task->config = *config;
    task->state  = TASK_STATE_INITIALIZED;

    /* Initialize reflective state machine (projection only).
     * 注意必须传 task->config.name（本结构体内的副本）而非 config->name：
     * statem_init 把 task_name 当指针存下来不做拷贝，而各节点的 TaskConfig
     * 都是 xxx_init() 里的栈变量，init 返回后 config->name 即为野指针，
     * 工作线程打 trace 日志时会 stack-use-after-return。 */
    statem_init(&task->sm, SM_TABLE_STANDARD,
                SM_STATE_INITIALIZED, task->config.name);
    task->sm_enabled = true;  /* enabled by default */
    /* Enable trace by default for easy debugging */
    task->sm.trace_enabled = true;
    /* Mirror rejections are logged/counted by transition_locked itself;
     * REJECT keeps the SM from double-logging the same event. */
    statem_set_illegal_policy(&task->sm, SM_ILLEGAL_REJECT);

    if (pthread_mutex_init(&task->mutex, NULL) != 0) return ERR_INTERNAL;
    if (pthread_mutex_init(&task->lifecycle_mutex, NULL) != 0) {
        pthread_mutex_destroy(&task->mutex);
        return ERR_INTERNAL;
    }
    return 0;
}

void task_base_destroy(TaskBase* task) {
    if (!task) return;
    /* Caller must have stopped the task; destroying with a live thread
     * was already undefined before this change. */
    pthread_mutex_destroy(&task->lifecycle_mutex);
    pthread_mutex_destroy(&task->mutex);
}

int task_start(TaskBase* task) {
    if (!task) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&task->lifecycle_mutex);

    pthread_mutex_lock(&task->mutex);
    TaskState s = task->state;
    pthread_mutex_unlock(&task->mutex);

    if (s == TASK_STATE_RUNNING || s == TASK_STATE_STOPPING) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        fprintf(stderr, "[task_start] '%s': already %s, refusing second thread\n",
                task->config.name, task_state_name(s));
        return ERR_BUSY;
    }
    if (s != TASK_STATE_INITIALIZED) {
        /* STOPPED/ERROR 终态吸收、UNKNOWN 未初始化：显式拒绝，
         * 复活只能走 task_restart / 重新 task_base_init。 */
        int rc = transition_locked(task, TASK_STATE_RUNNING);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return rc;
    }

    pthread_mutex_lock(&task->mutex);
    task->should_stop = false;
    task->thread_join_claimed = false;
    pthread_mutex_unlock(&task->mutex);

    /* Claim RUNNING before creating the thread: concurrent start sees
     * RUNNING (ERR_BUSY), concurrent stop sees a joinable lifecycle. */
    int rc = transition_locked(task, TASK_STATE_RUNNING);
    if (rc != 0) {
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return rc;
    }

    /* ── Phase 2: Build thread attributes with scheduling + affinity ── */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

    /* Priority scheduling must be explicit or the attr policy is
     * silently ignored (inherit).  SCHED_FIFO needs privilege: if the
     * attr or the create is refused, fall back loudly, never log a
     * policy that did not take effect. */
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

    /* The PAL preserves Linux affinity and reports it unavailable elsewhere. */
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
        transition_locked(task, TASK_STATE_ERROR);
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
    if (!task) return ERR_INVALID_PARAM;

    pthread_t to_join;
    bool join_needed = false;

    pthread_mutex_lock(&task->lifecycle_mutex);
    pthread_mutex_lock(&task->mutex);
    TaskState s = task->state;
    pthread_mutex_unlock(&task->mutex);

    if (s == TASK_STATE_UNKNOWN) {
        int rc = transition_locked(task, TASK_STATE_STOPPED);
        pthread_mutex_unlock(&task->lifecycle_mutex);
        return rc;
    }

    if (s == TASK_STATE_INITIALIZED) {
        /* Never started: explicit terminal, no thread to join.  A later
         * start must go through task_restart / re-init. */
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
    }

    pthread_mutex_lock(&task->mutex);
    task->should_stop = true;
    bool join_claimed = task->thread_join_claimed;
    if (task->thread_joinable) {
        /* Claim the join exactly once: concurrent stop cannot double-join. */
        task->thread_joinable = false;
        task->thread_join_claimed = true;
        to_join = task->thread;
        join_needed = true;
    }
    pthread_mutex_unlock(&task->mutex);
    pthread_mutex_unlock(&task->lifecycle_mutex);

    if (!join_needed) {
        if (s == TASK_STATE_STOPPING && join_claimed) {
            /* Another stop is joining the worker thread. */
            return ERR_BUSY;
        }
        if (s == TASK_STATE_RUNNING || s == TASK_STATE_STOPPING) {
            /* Scheduler-driven task (no own thread): land STOPPED here.
             * A worker mid-execute sees the terminal state afterwards;
             * its failure transition is then rejected and counted. */
            return task_transition_state(task, TASK_STATE_STOPPED);
        }
        /* STOPPED/ERROR with the thread already reaped: idempotent. */
        return 0;
    }

    /* Join outside lifecycle_mutex: the worker needs it for its final
     * transition to STOPPED/ERROR. */
    pthread_join(to_join, NULL);

    pthread_mutex_lock(&task->mutex);
    s = task->state;
    pthread_mutex_unlock(&task->mutex);
    if (s == TASK_STATE_STOPPING) {
        /* Defensive: worker always lands terminal; never leave STOPPING
         * dangling after its thread is gone. */
        task_transition_state(task, TASK_STATE_STOPPED);
    }
    return 0;
}

int task_restart(TaskBase* task) {
    if (!task) return ERR_INVALID_PARAM;

    int rc = task_stop(task);
    if (rc != 0) return rc;

    /* STOPPED/ERROR -> INITIALIZED is the only way out of a terminal
     * state (terminal absorption), then the normal start claim. */
    rc = task_transition_state(task, TASK_STATE_INITIALIZED);
    if (rc != 0) return rc;

    pthread_mutex_lock(&task->mutex);
    task->restart_count++;
    pthread_mutex_unlock(&task->mutex);

    return task_start(task);
}

TaskState task_get_state(TaskBase* task) {
    if (!task) return TASK_STATE_UNKNOWN;
    pthread_mutex_lock(&task->mutex);
    TaskState s = task->state;
    pthread_mutex_unlock(&task->mutex);
    return s;
}

const TaskStats* task_get_stats(TaskBase* task) {
    if (!task) return NULL;
    return &task->stats;
}

void task_update_heartbeat(TaskBase* task) {
    if (!task) return;
    pthread_mutex_lock(&task->mutex);
    /* 判死口径 monotonic 墙钟：仿真暂停不得让心跳永不过期，
     * 快进不得误判超时（③ 拥有判死阈值，本层只供时基）。 */
    task->stats.last_heartbeat = clock_now_monotonic_wall_us();
    pthread_mutex_unlock(&task->mutex);
}

bool task_should_stop(TaskBase* task) {
    if (!task) return true;
    pthread_mutex_lock(&task->mutex);
    bool s = task->should_stop;
    pthread_mutex_unlock(&task->mutex);
    return s;
}

void task_set_custom_config(TaskBase* task, void* config) {
    if (!task) return;
    task->config.custom_config = config;
}

void* task_get_custom_config(TaskBase* task) {
    if (!task) return NULL;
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
    if (!task || !bus || !topic) return ERR_INTERNAL;

    TaskSubCtx* ctx = (TaskSubCtx*)malloc(sizeof(TaskSubCtx));
    if (!ctx) return ERR_INTERNAL;
    ctx->task = task;
    ctx->bus  = bus;
    snprintf(ctx->topic, sizeof(ctx->topic), "%s", topic);

    int ret = message_bus_subscribe(bus, topic, task_sub_callback, ctx);
    if (ret != 0) { free(ctx); return ERR_INTERNAL; }
    return 0;
}
