#include "clock_service.h"
#include "platform_pal.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define FLOW_CLOCK_SHM_MAGIC   0x46434C4BU /* "FCLK" */
#define FLOW_CLOCK_SHM_VERSION 3U

/* 槽位状态：empty 可 claim；active 参与中；left 已注销（可复用）。 */
enum {
    FLOW_SLOT_EMPTY  = 0,
    FLOW_SLOT_ACTIVE = 1,
    FLOW_SLOT_LEFT   = 2,
    FLOW_SLOT_CLAIMING = 3,  /* claim 中：算 active 但未就绪 */
};

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t mode;
    uint32_t barrier_expected;   /* 期望参与方总数，0=未声明 */
    uint32_t barrier_held;       /* tick 预算冻结中 */
    uint32_t owner_pid;          /* 创建者 pid（attach 时验活） */
    uint32_t owner_uid;          /* 创建者 uid（attach 时核对） */
    uint64_t sim_time_us;
    uint64_t step_us;
    uint64_t tick_seq;
    uint64_t random_seed;
    uint64_t barrier_failed_tick; /* 最近 step 失败 tick，UINT64_MAX=无 */
    /* slot_done_tick 存 tick+1：注册时存当前 tick 表示"尚未完成当前
     * tick"，协调器要求存值 > 当前 tick 才算就绪，首 tick 不白送。 */
    uint64_t slot_done_tick[CLOCK_BARRIER_MAX_SLOTS];
    uint32_t slot_state[CLOCK_BARRIER_MAX_SLOTS];
    uint32_t slot_owner_pid[CLOCK_BARRIER_MAX_SLOTS];
} FlowSimClockShm;

static pthread_mutex_t  g_clock_mutex = PTHREAD_MUTEX_INITIALIZER;
static ClockMode        g_mode        = CLOCK_MODE_SOFT_RT;
static uint64_t         g_sim_time    = 0;
static uint64_t         g_step_us     = 0;
static uint64_t         g_tick_seq    = 0;
static uint64_t         g_seed        = 0;
static uint32_t         g_local_expected = 0;
static uint32_t         g_local_held = 0;
static uint64_t         g_local_failed_tick = UINT64_MAX;
static uint64_t         g_local_done[CLOCK_BARRIER_MAX_SLOTS] = {0};
static uint32_t         g_local_state[CLOCK_BARRIER_MAX_SLOTS] = {0};
static uint32_t         g_local_owner_pid[CLOCK_BARRIER_MAX_SLOTS] = {0};

static FlowSimClockShm* g_shm         = NULL;
static bool             g_shm_owner   = false;
static uint32_t         g_shm_owner_pid = 0;
static char             g_shm_name[128] = {0};

static inline uint32_t shm_load32(const uint32_t* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void shm_store32(uint32_t* p, uint32_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
static inline uint64_t shm_load64(const uint64_t* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void shm_store64(uint64_t* p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

uint64_t clock_now_realtime_us(void) {
    struct timespec ts;
    flow_pal_clock_gettime_realtime(&ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

uint64_t clock_now_monotonic_wall_us(void) {
    struct timespec ts;
    flow_pal_clock_gettime_monotonic(&ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

uint64_t clock_now_us(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        ClockMode mode = (ClockMode)shm_load32(&shm->mode);
        if (mode != CLOCK_MODE_SOFT_RT) {
            return shm_load64(&shm->sim_time_us);
        }
        return clock_now_monotonic_wall_us();
    }

    pthread_mutex_lock(&g_clock_mutex);
    ClockMode mode = g_mode;
    uint64_t t = g_sim_time;
    pthread_mutex_unlock(&g_clock_mutex);

    if (mode != CLOCK_MODE_SOFT_RT) {
        return t;
    }
    return clock_now_monotonic_wall_us();
}

void clock_set_mode(ClockMode mode) {
    pthread_mutex_lock(&g_clock_mutex);
    g_mode = mode;
    if (g_shm) {
        shm_store32(&g_shm->mode, (uint32_t)mode);
    }
    pthread_mutex_unlock(&g_clock_mutex);
}

ClockMode clock_get_mode(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        return (ClockMode)shm_load32(&shm->mode);
    }
    pthread_mutex_lock(&g_clock_mutex);
    ClockMode mode = g_mode;
    pthread_mutex_unlock(&g_clock_mutex);
    return mode;
}

const char* clock_mode_name(ClockMode mode) {
    switch (mode) {
        case CLOCK_MODE_SOFT_RT:   return "soft-rt";
        case CLOCK_MODE_FAST_TIME: return "fast-time";
        case CLOCK_MODE_LOCK_STEP: return "lock-step";
        default:                   return "unknown";
    }
}

bool clock_rt_latency_valid(void) {
    return clock_get_mode() == CLOCK_MODE_SOFT_RT;
}

void clock_set_sim_mode(bool enable) {
    clock_set_mode(enable ? CLOCK_MODE_FAST_TIME : CLOCK_MODE_SOFT_RT);
}

void clock_set_sim_time(uint64_t timestamp_us) {
    pthread_mutex_lock(&g_clock_mutex);
    g_sim_time = timestamp_us;
    if (timestamp_us == 0) {
        g_tick_seq = 0;
    }
    if (g_shm) {
        shm_store64(&g_shm->sim_time_us, timestamp_us);
        if (timestamp_us == 0) {
            shm_store64(&g_shm->tick_seq, 0);
        }
    }
    pthread_mutex_unlock(&g_clock_mutex);
}

bool clock_is_sim_mode(void) {
    return clock_get_mode() != CLOCK_MODE_SOFT_RT;
}

void clock_advance_us(uint64_t delta_us) {
    pthread_mutex_lock(&g_clock_mutex);
    if (g_shm && shm_load32(&g_shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        ClockMode mode = (ClockMode)shm_load32(&g_shm->mode);
        if (mode != CLOCK_MODE_SOFT_RT) {
            uint64_t next_t = shm_load64(&g_shm->sim_time_us) + delta_us;
            shm_store64(&g_shm->sim_time_us, next_t);
            __atomic_fetch_add(&g_shm->tick_seq, 1ULL, __ATOMIC_RELEASE);
            g_sim_time = next_t;
            g_tick_seq = shm_load64(&g_shm->tick_seq);
        }
    } else if (g_mode != CLOCK_MODE_SOFT_RT) {
        g_sim_time += delta_us;
        g_tick_seq += 1ULL;
    }
    pthread_mutex_unlock(&g_clock_mutex);
}

void clock_set_step_us(uint64_t step_us) {
    pthread_mutex_lock(&g_clock_mutex);
    g_step_us = step_us;
    if (g_shm) {
        shm_store64(&g_shm->step_us, step_us);
    }
    pthread_mutex_unlock(&g_clock_mutex);
}

uint64_t clock_get_step_us(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        return shm_load64(&shm->step_us);
    }
    pthread_mutex_lock(&g_clock_mutex);
    uint64_t s = g_step_us;
    pthread_mutex_unlock(&g_clock_mutex);
    return s;
}

uint64_t clock_get_tick_seq(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        return shm_load64(&shm->tick_seq);
    }
    pthread_mutex_lock(&g_clock_mutex);
    uint64_t seq = g_tick_seq;
    pthread_mutex_unlock(&g_clock_mutex);
    return seq;
}

void clock_set_seed(uint64_t seed) {
    pthread_mutex_lock(&g_clock_mutex);
    g_seed = seed;
    if (g_shm) {
        shm_store64(&g_shm->random_seed, seed);
    }
    pthread_mutex_unlock(&g_clock_mutex);
}

uint64_t clock_get_seed(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) {
        return shm_load64(&shm->random_seed);
    }
    pthread_mutex_lock(&g_clock_mutex);
    uint64_t s = g_seed;
    pthread_mutex_unlock(&g_clock_mutex);
    return s;
}

int clock_attach_shm(const char* shm_name, bool create) {
#if defined(_WIN32)
    (void)shm_name;
    (void)create;
    return -1;
#else
    if (!shm_name || !shm_name[0]) return -1;

    clock_detach_shm();

    /* 权限收紧 0600（此前 0666：同机任意用户可读写仿真时钟/屏障）；
     * create 用 O_EXCL：残留段/他人段不静默 memset 抢占，显式失败。 */
    int flags = create ? (O_CREAT | O_EXCL | O_RDWR) : O_RDWR;
    int fd = shm_open(shm_name, flags, 0600);
    if (fd < 0) {
        fprintf(stderr,
                "[clock] shm_open(%s, create=%d) failed: %s\n",
                shm_name, create ? 1 : 0, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        if (create) shm_unlink(shm_name);
        return -1;
    }
    if (create) {
        /* umask 只会收紧不会放宽，但仍显式 fchmod 钉死 0600。 */
        if (fchmod(fd, 0600) != 0 ||
            ftruncate(fd, (off_t)sizeof(FlowSimClockShm)) != 0) {
            close(fd);
            shm_unlink(shm_name);
            return -1;
        }
    } else if (st.st_uid != getuid() || (st.st_mode & 0077) != 0 ||
               st.st_size < (off_t)sizeof(FlowSimClockShm)) {
        /* attach 只认本用户 0600 段：权限被放宽/异主/截断段一律拒绝。 */
        fprintf(stderr,
                "[clock] shm %s rejected: uid=%u mode=%o size=%lld "
                "(want own uid, 0600, >=%zu)\n",
                shm_name, (unsigned)st.st_uid,
                (unsigned)(st.st_mode & 0777), (long long)st.st_size,
                sizeof(FlowSimClockShm));
        close(fd);
        return -1;
    }

    void* ptr = mmap(NULL, sizeof(FlowSimClockShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) {
        if (create) shm_unlink(shm_name);
        return -1;
    }

    FlowSimClockShm* shm = (FlowSimClockShm*)ptr;
    pthread_mutex_lock(&g_clock_mutex);
    if (create) {
        memset(shm, 0, sizeof(*shm));
        shm_store32(&shm->version, FLOW_CLOCK_SHM_VERSION);
        shm_store32(&shm->mode, (uint32_t)g_mode);
        shm_store32(&shm->owner_pid, (uint32_t)getpid());
        shm_store32(&shm->owner_uid, (uint32_t)getuid());
        shm_store32(&shm->barrier_expected, g_local_expected);
        shm_store64(&shm->barrier_failed_tick, UINT64_MAX);
        shm_store64(&shm->sim_time_us, g_sim_time);
        shm_store64(&shm->step_us, g_step_us);
        shm_store64(&shm->tick_seq, g_tick_seq);
        shm_store64(&shm->random_seed, g_seed);
        shm_store32(&shm->magic, FLOW_CLOCK_SHM_MAGIC);
    } else {
        uint32_t owner_pid = shm_load32(&shm->owner_pid);
        bool owner_alive = owner_pid > 0 &&
            (kill((pid_t)owner_pid, 0) == 0 || errno == EPERM);
        if (shm_load32(&shm->magic) != FLOW_CLOCK_SHM_MAGIC ||
            shm_load32(&shm->version) != FLOW_CLOCK_SHM_VERSION ||
            shm_load32(&shm->owner_uid) != (uint32_t)getuid() ||
            !owner_alive) {
            fprintf(stderr,
                    "[clock] shm %s rejected: magic/version/owner "
                    "mismatch (owner_pid=%u alive=%d)\n",
                    shm_name, owner_pid, owner_alive ? 1 : 0);
            pthread_mutex_unlock(&g_clock_mutex);
            munmap(ptr, sizeof(FlowSimClockShm));
            return -1;
        }
    }
    snprintf(g_shm_name, sizeof(g_shm_name), "%s", shm_name);
    g_shm_owner = create;
    g_shm_owner_pid = shm_load32(&shm->owner_pid);
    __atomic_store_n(&g_shm, shm, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_clock_mutex);
    return 0;
#endif
}

int clock_attach_env_shm(void) {
    const char* name = getenv("FLOW_CLOCK_SHM");
    if (!name || !name[0]) return -1;
    return clock_attach_shm(name, false);
}

void clock_detach_shm(void) {
#if !defined(_WIN32)
    pthread_mutex_lock(&g_clock_mutex);
    FlowSimClockShm* shm = g_shm;
    /* fork 子进程继承 owner 标记但不是创建者：只 munmap 不 unlink，
     * 否则子进程 detach 会删掉父进程的时钟段。 */
    bool owner = g_shm_owner && g_shm_owner_pid == (uint32_t)getpid();
    char name[128];
    snprintf(name, sizeof(name), "%s", g_shm_name);
    __atomic_store_n(&g_shm, NULL, __ATOMIC_RELEASE);
    g_shm_owner = false;
    g_shm_name[0] = '\0';
    pthread_mutex_unlock(&g_clock_mutex);

    if (shm) {
        munmap(shm, sizeof(FlowSimClockShm));
    }
    if (owner && name[0]) {
        shm_unlink(name);
    }
#endif
}

/* ── Lock-step 屏障（fail-closed） ─────────────────────────────── */

static FlowSimClockShm* barrier_shm(void) {
    FlowSimClockShm* shm = __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
    if (shm && shm_load32(&shm->magic) == FLOW_CLOCK_SHM_MAGIC) return shm;
    return NULL;
}

int clock_barrier_register(void) {
    FlowSimClockShm* shm = barrier_shm();
    uint64_t cur = clock_get_tick_seq();
    uint32_t self_pid = 0;
#if !defined(_WIN32)
    self_pid = (uint32_t)getpid();
#endif
    for (int i = 0; i < CLOCK_BARRIER_MAX_SLOTS; i++) {
        uint32_t* state_p = shm ? &shm->slot_state[i] : &g_local_state[i];
        uint32_t prev = __atomic_load_n(state_p, __ATOMIC_ACQUIRE);
        if (prev == FLOW_SLOT_ACTIVE || prev == FLOW_SLOT_CLAIMING) {
            continue;
        }
        if (!__atomic_compare_exchange_n(state_p, &prev,
                                         FLOW_SLOT_CLAIMING,
                                         false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            continue;  /* 被别人抢先 claim，试下一槽 */
        }
        /* 存 cur（= done cur-1）：注册不算就绪，必须真 sync 一次。
         * 先写 done/owner 再发布 active，协调器不会读到旧占用者的
         * stale done 误判就绪。 */
        if (shm) {
            shm_store64(&shm->slot_done_tick[i], cur);
            shm_store32(&shm->slot_owner_pid[i], self_pid);
        } else {
            __atomic_store_n(&g_local_done[i], cur, __ATOMIC_RELEASE);
            __atomic_store_n(&g_local_owner_pid[i], self_pid,
                             __ATOMIC_RELEASE);
        }
        __atomic_store_n(state_p, FLOW_SLOT_ACTIVE, __ATOMIC_RELEASE);
        return i;
    }
    fprintf(stderr, "[clock] barrier register failed: all %d slots active\n",
            CLOCK_BARRIER_MAX_SLOTS);
    return -1;
}

void clock_barrier_unregister(int slot_id) {
    if (slot_id < 0 || slot_id >= CLOCK_BARRIER_MAX_SLOTS) return;
    FlowSimClockShm* shm = barrier_shm();
    uint32_t* state_p = shm ? &shm->slot_state[slot_id]
                            : &g_local_state[slot_id];
    uint32_t prev = FLOW_SLOT_ACTIVE;
    /* 只有 active 能转 left；重复注销/注销空槽是空操作。 */
    (void)__atomic_compare_exchange_n(state_p, &prev, FLOW_SLOT_LEFT,
                                      false, __ATOMIC_ACQ_REL,
                                      __ATOMIC_ACQUIRE);
}

void clock_barrier_done_tick(int slot_id, uint64_t tick_seq) {
    if (slot_id < 0 || slot_id >= CLOCK_BARRIER_MAX_SLOTS) return;
    FlowSimClockShm* shm = barrier_shm();
    if (shm) {
        shm_store64(&shm->slot_done_tick[slot_id], tick_seq + 1);
        return;
    }
    __atomic_store_n(&g_local_done[slot_id], tick_seq + 1, __ATOMIC_RELEASE);
}

bool clock_barrier_wait_tick(uint64_t expected_tick, uint32_t timeout_ms) {
    uint64_t deadline = clock_now_monotonic_wall_us() + (uint64_t)timeout_ms * 1000ULL;
    for (;;) {
        if (clock_get_mode() != CLOCK_MODE_LOCK_STEP) return false;
        if (clock_get_tick_seq() >= expected_tick) return true;
        if (timeout_ms > 0 && clock_now_monotonic_wall_us() >= deadline) return false;
        flow_pal_sleep_us(50);
    }
}

void clock_barrier_set_expected(uint32_t expected) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) shm_store32(&shm->barrier_expected, expected);
    __atomic_store_n(&g_local_expected, expected, __ATOMIC_RELEASE);
}

uint32_t clock_barrier_get_expected(void) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) return shm_load32(&shm->barrier_expected);
    return __atomic_load_n(&g_local_expected, __ATOMIC_ACQUIRE);
}

void clock_barrier_set_held(bool held) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) shm_store32(&shm->barrier_held, held ? 1U : 0U);
    __atomic_store_n(&g_local_held, held ? 1U : 0U, __ATOMIC_RELEASE);
}

bool clock_barrier_is_held(void) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) return shm_load32(&shm->barrier_held) != 0;
    return __atomic_load_n(&g_local_held, __ATOMIC_ACQUIRE) != 0;
}

uint64_t clock_barrier_failed_tick(void) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) return shm_load64(&shm->barrier_failed_tick);
    return __atomic_load_n(&g_local_failed_tick, __ATOMIC_ACQUIRE);
}

static void barrier_set_failed_tick(uint64_t tick) {
    FlowSimClockShm* shm = barrier_shm();
    if (shm) shm_store64(&shm->barrier_failed_tick, tick);
    __atomic_store_n(&g_local_failed_tick, tick, __ATOMIC_RELEASE);
}

/* 快照：ready = active 中已完成 cur_tick 的数量；dead = active 但
 * owner 进程已死（跨进程参与方缺席，单进程同 pid 不判死）。 */
static void barrier_snapshot(uint64_t cur_tick, uint32_t* active,
                             uint32_t* left, uint32_t* ready,
                             uint32_t* dead) {
    FlowSimClockShm* shm = barrier_shm();
    uint32_t a = 0, l = 0, r = 0, d = 0;
    uint32_t self_pid = 0;
#if !defined(_WIN32)
    self_pid = (uint32_t)getpid();
#endif
    for (int i = 0; i < CLOCK_BARRIER_MAX_SLOTS; i++) {
        uint32_t state = shm ? shm_load32(&shm->slot_state[i])
                             : __atomic_load_n(&g_local_state[i],
                                               __ATOMIC_ACQUIRE);
        if (state == FLOW_SLOT_LEFT) { l++; continue; }
        if (state != FLOW_SLOT_ACTIVE && state != FLOW_SLOT_CLAIMING) {
            continue;
        }
        a++;
        if (state == FLOW_SLOT_CLAIMING) continue;  /* 未就绪 */
        uint64_t done = shm ? shm_load64(&shm->slot_done_tick[i])
                            : __atomic_load_n(&g_local_done[i],
                                              __ATOMIC_ACQUIRE);
        if (done > cur_tick) r++;
#if !defined(_WIN32)
        uint32_t owner = shm ? shm_load32(&shm->slot_owner_pid[i])
                             : __atomic_load_n(&g_local_owner_pid[i],
                                               __ATOMIC_ACQUIRE);
        if (owner != 0 && owner != self_pid &&
            kill((pid_t)owner, 0) != 0 && errno == ESRCH) {
            d++;
        }
#endif
    }
    *active = a; *left = l; *ready = r; *dead = d;
}

void clock_barrier_counts(uint32_t* active, uint32_t* left,
                          uint32_t* ready, uint32_t* expected) {
    uint32_t a, l, r, d;
    barrier_snapshot(clock_get_tick_seq(), &a, &l, &r, &d);
    if (active) *active = a;
    if (left) *left = l;
    if (ready) *ready = r;
    if (expected) *expected = clock_barrier_get_expected();
}

int clock_barrier_step_all(uint64_t delta_us, uint32_t timeout_ms) {
    uint64_t cur_tick = clock_get_tick_seq();
    uint64_t deadline = clock_now_monotonic_wall_us() +
                        (uint64_t)timeout_ms * 1000ULL;
    for (;;) {
        uint32_t active, left, ready, dead;
        barrier_snapshot(cur_tick, &active, &left, &ready, &dead);
        uint32_t expected = clock_barrier_get_expected();
        bool joined = (expected == 0) ? (active > 0)
                                      : (active + left >= expected);
        if (joined && active > 0 && ready >= active) {
            barrier_set_failed_tick(UINT64_MAX);
            clock_advance_us(delta_us);
            return (int)ready;
        }
        bool timed_out = timeout_ms > 0 &&
                         clock_now_monotonic_wall_us() >= deadline;
        if (dead > 0 || timed_out) {
            /* Fail-closed：超时/参与方缺席/不全一律不推进。 */
            barrier_set_failed_tick(cur_tick);
            fprintf(stderr,
                    "[clock] barrier step FAILED tick=%llu active=%u "
                    "ready=%u left=%u expected=%u dead=%u — clock NOT "
                    "advanced\n",
                    (unsigned long long)cur_tick, active, ready, left,
                    expected, dead);
            return -1;
        }
        flow_pal_sleep_us(50);
    }
}

/* ── 节点侧封装 ─────────────────────────────────────────────────── */

static uint32_t lockstep_stall_cap_ms(void) {
    const char* env = getenv("FLOW_LOCKSTEP_STALL_CAP_MS");
    if (env && env[0]) {
        long v = strtol(env, NULL, 10);
        if (v > 0) return (uint32_t)v;
    }
    return 30000U;
}

bool clock_lockstep_init(ClockLockstepSlot* s) {
    if (!s) return false;
    s->slot = -1;
    s->tick = 0;
    if (clock_get_mode() != CLOCK_MODE_LOCK_STEP) return true;
    s->slot = clock_barrier_register();
    if (s->slot < 0) {
        fprintf(stderr,
                "[clock] lock-step register failed — node must not run "
                "unsynchronized\n");
        return false;
    }
    s->tick = clock_get_tick_seq();
    return true;
}

void clock_lockstep_deinit(ClockLockstepSlot* s) {
    if (!s) return;
    if (s->slot >= 0) clock_barrier_unregister(s->slot);
    s->slot = -1;
}

bool clock_lockstep_sync(ClockLockstepSlot* s, uint32_t timeout_ms) {
    if (!s) return false;
    if (clock_get_mode() != CLOCK_MODE_LOCK_STEP) return true;
    if (s->slot < 0) {
        fprintf(stderr,
                "[clock] lock-step sync without slot — explicit failure\n");
        return false;
    }
    /* 捕获槽位：stop 路径 deinit 会把 s->slot 置 -1，
     * 本函数后续检查必须用捕获值，不能读共享字段。 */
    int slot_id = s->slot;
    clock_barrier_done_tick(slot_id, s->tick);
    s->tick++;
    uint32_t chunk_ms = timeout_ms > 0 ? timeout_ms : 100U;
    uint32_t cap_ms = lockstep_stall_cap_ms();
    uint64_t stall_start = clock_now_monotonic_wall_us();
    uint64_t last_report = stall_start;
    for (;;) {
        if (clock_barrier_wait_tick(s->tick, chunk_ms)) return true;
        if (clock_get_mode() != CLOCK_MODE_LOCK_STEP) return false;
        /* stop 路径注销槽位后 sync 立即退出，不等停滞上限
         * （否则 duration 关停时节点楔在 sync 里 join 不回来）。 */
        {
            FlowSimClockShm* shm = barrier_shm();
            uint32_t state = shm
                ? shm_load32(&shm->slot_state[slot_id])
                : __atomic_load_n(&g_local_state[slot_id],
                                  __ATOMIC_ACQUIRE);
            if (state == FLOW_SLOT_LEFT) return false;
        }
        uint64_t now = clock_now_monotonic_wall_us();
        if (clock_barrier_is_held()) {
            /* tick 预算冻结：等待不算停滞，重置计时。 */
            stall_start = now;
            last_report = now;
            continue;
        }
        if (now - last_report >= 1000000ULL) {
            uint32_t active, left, ready, expected;
            clock_barrier_counts(&active, &left, &ready, &expected);
            fprintf(stderr,
                    "[clock] lock-step stall: slot=%d waiting tick=%llu "
                    "for %llums (active=%u ready=%u left=%u expected=%u "
                    "failed_tick=%llu)\n",
                    s->slot, (unsigned long long)s->tick,
                    (unsigned long long)((now - stall_start) / 1000ULL),
                    active, ready, left, expected,
                    (unsigned long long)clock_barrier_failed_tick());
            last_report = now;
        }
        if (now - stall_start >= (uint64_t)cap_ms * 1000ULL) {
            fprintf(stderr,
                    "[clock] lock-step sync FAILED slot=%d tick=%llu "
                    "stalled %ums (cap) — explicit failure, not "
                    "proceeding unsynchronized\n",
                    slot_id, (unsigned long long)s->tick, cap_ms);
            return false;
        }
    }
}
