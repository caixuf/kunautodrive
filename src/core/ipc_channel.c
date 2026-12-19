/**
 * ipc_channel.c — 跨进程共享内存通道实现（广播 / 多订阅者扇出）
 *
 * 使用 POSIX shm_open + mmap 实现进程间通信, 互斥/唤醒使用存放在共享内存中的
 * process-shared pthread_mutex_t + pthread_cond_t（而非命名信号量 + 轮询）。
 * 环形缓冲区存储在共享内存中。
 *
 * 共享内存布局：
 *   [ShmHeader{mutex,cond,head,...}][ShmSlot * queue_depth]
 *
 * 广播语义（重要）:
 *   同一个 topic 可能有多个订阅者进程，它们打开的是同一块共享内存。
 *   若采用「单消费者队列」(消费即出队) 语义, 每条消息只会被其中一个订阅者
 *   抢到, 导致多进程模式下各节点各自只收到 ~1/N 的消息, 出现丢帧 / 卡顿。
 *
 *   因此本实现采用「广播环形缓冲」:
 *     - 发布者只递增全局写游标 head, 覆盖最旧的槽 (drop_oldest), 从不阻塞;
 *     - 每个订阅者在自己的进程内维护独立读游标 read_cursor, 只读不出队;
 *     - 订阅者落后超过 queue_depth 时自动跳到最新窗口 (丢弃过期消息)。
 *   这样每个订阅者都能独立读到全部消息, 实现真正的 pub/sub 扇出。
 *
 * 延迟/唤醒（重要）:
 *   早期实现里订阅者后台线程用 usleep(1ms) 轮询检查 head 是否前进, 这会带来
 *   约 0.5~1ms 的固定附加延迟和抖动, 在多跳流水线上会累积放大, 明显比同进程
 *   下 pthread_cond 事件唤醒的多线程模式"卡"。现在发布者写入后在共享内存里
 *   对 process-shared 条件变量做 broadcast, 所有订阅者进程的等待线程被立即
 *   唤醒（而不是等下一次轮询窗口）; 仍保留一个较长的 timedwait 兜底超时,
 *   用于响应停止请求 / 容错漏唤醒。
 */

#include "ipc_channel.h"
#include "clock_service.h"
#include "error_codes.h"
#include "platform_pal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <errno.h>

/* ── 段头契约（POSIX / Windows 共用）─────────────────────
 * 共享内存段在发布进程退出/崩溃后不会自动消失（close 不 unlink，
 * 见 ipc_channel_close 注释）。因此段必须自带身份与代际，订阅端
 * 打开时先验明正身，残留段一律 fail-closed：
 *   magic/version —— 区分本协议段与外来/旧格式段；
 *   epoch         —— 每一任发布者建段时生成的代际号，订阅端绑定
 *                    打开时看到的 epoch，段被换代后旧映射不再投递；
 *   owner_pid     —— 发布进程 pid，订阅端打开时验存活，发布端
 *                    close 时清零（显式关闭标记）；
 *   heartbeat_us  —— 最近一次 publish 的 monotonic 时间戳。
 * 另外投递侧还有消息新鲜度门（IPC_CHANNEL_MAX_MESSAGE_AGE_SEC）：
 * 即使发布者还活着但已挂死/停发，环里超过年龄上限的消息也不得
 * 被迟到订阅者回放成新数据。 */
#define IPC_SHM_MAGIC   0x46495043u  /* "FIPC" */
#define IPC_SHM_VERSION 2u  /* v2: ready flag + owner start ticks */
#define IPC_MESSAGE_MAX_AGE_US \
    ((uint64_t)IPC_CHANNEL_MAX_MESSAGE_AGE_SEC * 1000000ULL)
#define IPC_MESSAGE_MAX_FUTURE_SKEW_US 1000000ULL
#define IPC_OWNER_HEARTBEAT_TIMEOUT_US \
    ((uint64_t)IPC_CHANNEL_OWNER_HEARTBEAT_TIMEOUT_SEC * 1000000ULL)

/* 消息是否可作为 live 数据投递：时间戳必须存在、不在未来、
 * 且年龄不超过契约上限。timestamp_us 是同机 CLOCK_MONOTONIC
 * 墙钟（Windows 为 GetTickCount64 同源换算），跨进程可比。 */
static bool ipc_message_is_fresh(uint64_t timestamp_us, uint64_t now_us) {
    if (timestamp_us == 0) return false;
    if (timestamp_us > now_us) {
        /* Future timestamp: compare the skew directly. The naive
         * now+skew / now-timestamp forms overflow/underflow in
         * unsigned arithmetic and would wave far-future stamps
         * through as fresh (R2 G1). */
        return timestamp_us - now_us <= IPC_MESSAGE_MAX_FUTURE_SKEW_US;
    }
    return now_us - timestamp_us <= IPC_MESSAGE_MAX_AGE_US;
}

bool ipc_channel_message_is_fresh(uint64_t timestamp_us, uint64_t now_us) {
    return ipc_message_is_fresh(timestamp_us, now_us);
}

/* Heartbeat age gate (owner hung/stopped publishing). Single
 * source of truth: IPC_CHANNEL_OWNER_HEARTBEAT_TIMEOUT_SEC. */
static bool ipc_heartbeat_stale(uint64_t heartbeat_us, uint64_t now_us) {
    if (heartbeat_us == 0) return true;
    if (heartbeat_us > now_us) {
        /* Future heartbeat: same skew gate as message freshness
         * (R3 M4). A heartbeat stamped far in the future would
         * otherwise never age out and the hung/forged publisher
         * would look live forever. */
        return heartbeat_us - now_us > IPC_MESSAGE_MAX_FUTURE_SKEW_US;
    }
    return now_us - heartbeat_us > IPC_OWNER_HEARTBEAT_TIMEOUT_US;
}

bool ipc_channel_heartbeat_is_stale(uint64_t heartbeat_us, uint64_t now_us) {
    return ipc_heartbeat_stale(heartbeat_us, now_us);
}

/* Heartbeat age for health reporting: far-future stamps report
 * as huge age (stale), within-skew future stamps as 0. */
static double ipc_heartbeat_age_sec(uint64_t heartbeat_us, uint64_t now_us) {
    if (heartbeat_us == 0) return 1e9;
    if (heartbeat_us > now_us)
        return heartbeat_us - now_us > IPC_MESSAGE_MAX_FUTURE_SKEW_US
                   ? 1e9 : 0.0;
    return (double)(now_us - heartbeat_us) / 1000000.0;
}

/* Segment lock acquisition bound (R4 H2): a hung process holding
 * the segment mutex must not wedge publish/read/health forever.
 * Robust mutexes only rescue a dead owner, not a hung one. */
#define IPC_SEGMENT_LOCK_TIMEOUT_MS 100
/* Publisher creation flock bound (R4 G2): a squatted/held lock
 * file refuses creation after this bound instead of hanging. */
#define IPC_PUBLISHER_LOCK_TIMEOUT_MS 1000
/* Hard segment size cap: depth cap alone is not enough on
 * Windows where a slot carries the full 64KB inline payload. */
#define IPC_MAX_SEGMENT_BYTES (128u * 1024u * 1024u)

/* Name/depth contract (R4 H1): reject explicitly, never truncate.
 * Truncation made distinct long names collide into one segment /
 * lock / mapping name (Windows _map/_mtx/_evt suffixes fell off
 * the end of fixed buffers), and an unbounded depth let a caller
 * (or a foreign segment) force a multi-GB memset/mmap.
 * Backslash is rejected on both platforms (R5): it is the Windows
 * named-object namespace separator, so a name POSIX happily
 * accepts ("a\\evil") would silently fail to open on Windows
 * (Local\\flowipc_...\\evil_map is not a legal object name).
 * One contract, both platforms: no '/', no '\\', no controls. */
static bool ipc_name_depth_valid(const char* channel_name,
                                 uint32_t queue_depth) {
    if (!channel_name || !channel_name[0]) return false;
    size_t len = strlen(channel_name);
    if (len > IPC_CHANNEL_MAX_NAME_LEN) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)channel_name[i];
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f) return false;
    }
    if (queue_depth == 0 || queue_depth > IPC_CHANNEL_MAX_QUEUE_DEPTH)
        return false;
    return true;
}


/* Unbounded-wait diagnostics (R5/R6): close drain, concurrent
 * stopper wait and the main stopper's recv-thread join are all
 * unbounded by contract (force-teardown is use-after-unmap),
 * but none of them may be silent. Warn cadence is measured on
 * the monotonic wall clock, not by counting 1ms poll loops
 * (R6: loop counting drifts under load and the "5s" wording
 * was only approximate). Elapsed in the message is the real
 * waited time. Note: the WARN goes to stderr; a full stderr
 * pipe can back-pressure the waiting thread (fail-safe
 * direction, registered, not silently bounded). */
#define IPC_WAIT_WARN_INTERVAL_US 5000000ULL
typedef struct {
    uint64_t start_us;
    uint64_t next_warn_us;
} IpcWaitWarn;
static void ipc_wait_warn_init(IpcWaitWarn* w) {
    w->start_us = clock_now_monotonic_wall_us();
    w->next_warn_us = w->start_us + IPC_WAIT_WARN_INTERVAL_US;
}
/* True (with real elapsed seconds) once per warn interval. */
static bool ipc_wait_warn_due(IpcWaitWarn* w, uint64_t* elapsed_sec) {
    uint64_t now = clock_now_monotonic_wall_us();
    /* 250ms tolerance (R7): a 5s timeout slice can return a
     * hair before the monotonic mark (clock granularity);
     * without it the first Windows join WARN slipped to 10s.
     * Elapsed is rounded so the wording stays honest. */
    if (now + 250000ULL < w->next_warn_us) return false;
    uint64_t elapsed = now - w->start_us;
    *elapsed_sec = (elapsed + 500000ULL) / 1000000ULL;
    /* Advance from the scheduled mark, not from elapsed (R8):
     * recomputing start+(elapsed/5s+1)*5s inside the 250ms
     * tolerance window (elapsed 4.8s) yields the same 5s mark
     * again, so 1ms-polling bystander/drain waits re-triggered
     * every poll for ~250ms (229 WARN lines in review probe).
     * Stepping the schedule forward past the tolerance window
     * fires exactly once per interval and skips missed marks
     * if the caller was late. */
    do {
        w->next_warn_us += IPC_WAIT_WARN_INTERVAL_US;
    } while (w->next_warn_us <= now + 250000ULL);
    return true;
}

/* Recv-thread axis, mechanismized (R7): every recv_state
 * write on both platforms goes through this transition table
 * (caller holds the state lock). Legal: STOPPED->RUNNING
 * (start; caller re-checked closing under the same lock hold
 * before creating the thread, so a close racing the create
 * either blocks in stop until RUNNING is published and joins
 * it, or has already exchanged closing and start refuses),
 * RUNNING->STOPPING (main stopper), STOPPING->STOPPED
 * (join done). Anything else is a programming error: WARN
 * and refuse instead of silently corrupting the axis. The
 * closing axis stays atomic (enter_op/retain/health read it
 * lock-free); collapsing both into one enum would force
 * those paths under the state lock and break bounded health,
 * so the mechanism is the table + the under-lock closing
 * re-check in start, not a single-axis rewrite. */
enum {
    IPC_RECV_STOPPED = 0,
    IPC_RECV_RUNNING = 1,
    IPC_RECV_STOPPING = 2,
    /* Terminal (R10): STOPPED publish was abandoned after the
     * recv thread was already joined. The axis must not sit
     * in RUNNING with no thread behind it -- a later start
     * would idempotently return 0 and silently never receive.
     * FAILED makes start fail explicitly (ERR_IO), stop/close
     * treat it as already-stopped (thread joined, unmap
     * safe), and health reports degraded permanently via
     * recv_failed. Only reachable from the abandon path. */
    IPC_RECV_FAILED = 3
};
static bool ipc_recv_state_transition(int* state, int to,
                                      const char* channel_name) {
    int from = *state;
    bool legal = (from == IPC_RECV_STOPPED && to == IPC_RECV_RUNNING) ||
                 (from == IPC_RECV_RUNNING && to == IPC_RECV_STOPPING) ||
                 (from == IPC_RECV_STOPPING && to == IPC_RECV_STOPPED) ||
                 (to == IPC_RECV_FAILED && from != IPC_RECV_STOPPED &&
                  from != IPC_RECV_FAILED);
    if (!legal) {
        fprintf(stderr, "[ipc_channel] illegal recv_state "
                        "transition %d->%d refused (channel '%s')\n",
                from, to, channel_name);
        return false;
    }
    *state = to;
    return true;
}

/* Delivery epoch stamp (R10): try_read_one captures the bound
 * epoch under the state lock at frame-read time and the
 * delivery site publishes it in thread-local storage for the
 * duration of the callback batch. ipc_channel_get_epoch()
 * inside a callback therefore returns the generation the
 * frame was read from -- not whatever epoch_mirror happens
 * to hold when the callback runs. Before R10 the callback
 * re-read epoch_mirror lock-free, which was only correct
 * under a single serial delivery thread: a concurrent
 * recv_once/start could swap the generation between read
 * and callback and stamp an old-generation frame with the
 * new epoch. The stamp is per-thread, so concurrent
 * recv_once callers each see their own frame's epoch, and
 * push/pop restores any outer stamp for nested delivery. */
#if defined(_WIN32)
#define IPC_TLS __declspec(thread)
#else
#define IPC_TLS _Thread_local
#endif
/* The stamp is a STACK, not a single slot (R12): a callback
 * may nest recv_once on another channel, whose callback may
 * nest back -- with a single slot the innermost stamp hid
 * every outer delivery, so close/stop of an OUTER channel
 * from the innermost callback was not refused and drain-
 * waited on its own stack frame forever (both review seats
 * reproduced the hang). Each delivery site keeps its stamp
 * node on its own stack frame and links it for the callback
 * batch; close/stop refuse if the channel appears at ANY
 * depth, and get_epoch returns the innermost stamp for the
 * channel (the frame currently being delivered for it). */
typedef struct IpcDeliveryStamp {
    const void*              channel;
    uint64_t                 epoch;
    struct IpcDeliveryStamp* prev;
} IpcDeliveryStamp;
static IPC_TLS IpcDeliveryStamp* ipc_tls_delivery_top;
static void ipc_delivery_stamp_push(IpcDeliveryStamp* stamp,
                                    const void* ch, uint64_t epoch) {
    stamp->channel = ch;
    stamp->epoch   = epoch;
    stamp->prev    = ipc_tls_delivery_top;
    ipc_tls_delivery_top = stamp;
}
static void ipc_delivery_stamp_pop(IpcDeliveryStamp* stamp) {
    /* Deliveries nest strictly (push/pop bracket the callback
     * batch on the same thread), so the top must be ours. */
    if (ipc_tls_delivery_top == stamp)
        ipc_tls_delivery_top = stamp->prev;
}
static bool ipc_delivery_in_stack(const void* ch) {
    for (IpcDeliveryStamp* s = ipc_tls_delivery_top; s; s = s->prev)
        if (s->channel == ch) return true;
    return false;
}
static bool ipc_delivery_epoch_for(const void* ch, uint64_t* epoch_out) {
    for (IpcDeliveryStamp* s = ipc_tls_delivery_top; s; s = s->prev) {
        if (s->channel == ch) {
            if (epoch_out) *epoch_out = s->epoch;
            return true;
        }
    }
    return false;
}

/* 槽内消息的结构完整性（防外来/撕裂写入被当正常消息解析）。 */
static bool ipc_message_shape_valid(const Message* msg) {
    if (msg->data_size > MSG_ARENA_MAX_PAYLOAD_SIZE) return false;
    if (msg->payload_kind > MSG_PAYLOAD_LOANED) return false;
    if (!memchr(msg->topic, '\0', MSG_BUS_MAX_TOPIC_LEN)) return false;
    if (!memchr(msg->sender, '\0', MSG_BUS_MAX_SENDER_LEN)) return false;
    return true;
}

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>

/* Every field a subscriber may read without the named mutex is
 * _Atomic (R3 M2): lock-free header reads during an in-place
 * generation swap then observe defined (possibly transient)
 * values and fail closed via epoch/ready, never torn reads.
 * head is only touched under the named mutex. Layout/sizes are
 * unchanged from R2, so IPC_SHM_VERSION stays 2. */
typedef struct {
    _Atomic uint32_t magic;
    _Atomic uint32_t version;
    _Atomic uint64_t epoch;
    _Atomic int32_t  owner_pid;
    _Atomic uint32_t queue_depth;
    _Atomic uint64_t created_us;
    _Atomic uint64_t heartbeat_us;
    _Atomic uint64_t head;  /* atomic so health can peek pending
                               frames lock-free (draining, R4) */
    _Atomic uint64_t owner_start_ticks;  /* process creation FILETIME */
    _Atomic uint32_t ready;      /* release-stored last by publisher */
} WinShmHeader;

typedef struct {
    uint64_t seq;
    Message  msg;
} WinShmSlot;

/* Windows has no POSIX shm arena: MSG_INLINE_MAX_SIZE is the full 64 KB bus
 * limit there, so ipc_channel_publish()'s memcpy into slot->msg.data is safe.
 * This guard catches a future shrink of Message.data on Windows. */
_Static_assert(sizeof(((Message*)0)->data) >= MSG_BUS_MAX_DATA_SIZE,
               "Windows IPC requires a full-size inline Message.data");

struct IpcChannel {
    IpcRole role;
    char channel_name[128];
    char map_name[144];
    char mutex_name[144];
    char event_name[144];

    HANDLE map_handle;
    HANDLE mutex_handle;
    HANDLE event_handle;

    void* shm_ptr;
    size_t shm_size;
    uint32_t queue_depth;
    uint64_t epoch;          /* 打开时绑定的段代际 */

    uint64_t read_cursor;
    bool cursor_init;

    MessageCallback callbacks[8];
    void* callback_data[8];
    int cb_count;

    HANDLE recv_thread;
    DWORD recv_thread_id;
    volatile LONG recv_running;
    int recv_state;  /* IPC_RECV_* (state_lock) */

    /* Lifecycle (R4): closing transition + in-flight drain +
     * external refcount. close shuts the channel down; the
     * struct is freed only when the last reference is released.
     * Two-axis invariant (R5; mechanismized R7): header state
     * machine is closing (atomic) x recv_state (state lock).
     * All recv_state writes go through
     * ipc_recv_state_transition's table; start re-checks
     * closing under the state lock before creating the
     * thread, so close-vs-start cannot leave a running
     * thread behind close's stop+drain. */
    _Atomic int closing;
    _Atomic int in_flight;
    _Atomic int ref_count;
    _Atomic uint64_t epoch_mirror;
    _Atomic int pub_degraded;
    _Atomic uint64_t publish_failure_count;

    _Atomic uint64_t drop_count;
    _Atomic uint64_t reconnect_count;
    _Atomic int degraded;
    _Atomic int draining;  /* degraded but draining fresh frames */
    uint64_t last_reconnect_attempt_us;
    uint64_t last_owner_check_us;
    bool owner_alive_cached;
    bool degraded_logged;

    /* Local mutex serializing health snapshots against the
     * reconnect swap/unmap and every shm_ptr/epoch/depth access
     * (R3 M1). Lock order: state_lock -> named mutex. Functions
     * suffixed _locked require it held. */
    CRITICAL_SECTION state_lock;
    bool state_lock_init;
    /* Bystander/drain waits sleep on this instead of 1ms
     * polling (R10): broadcast on STOPPED/FAILED publish and
     * when in_flight drains to zero. */
    CONDITION_VARIABLE state_cond;
    _Atomic int recv_failed;  /* terminal axis failure (R10) */

    /* Event waiters without state_lock + retired mappings, same
     * contract as POSIX (R4): reconnect must not close the event
     * handle under a waiter. */
    int wait_refs;
    struct { void* ptr; HANDLE event; HANDLE mutex; HANDLE map; }
        retired[4];
    int retired_count;
};

static WinShmHeader* win_get_header(IpcChannel* ch) {
    return (WinShmHeader*)ch->shm_ptr;
}

static WinShmSlot* win_get_slots(IpcChannel* ch) {
    return (WinShmSlot*)((char*)ch->shm_ptr + sizeof(WinShmHeader));
}

static void win_state_lock(IpcChannel* ch) {
    EnterCriticalSection(&ch->state_lock);
}
static void win_state_unlock(IpcChannel* ch) {
    LeaveCriticalSection(&ch->state_lock);
}

/* Bounded state_lock for health (R4 H2): CRITICAL_SECTION has no
 * timed wait, so poll TryEnter up to the health bound. */
static bool win_state_trylock_bounded(IpcChannel* ch, DWORD timeout_ms) {
    DWORD waited = 0;
    for (;;) {
        if (TryEnterCriticalSection(&ch->state_lock)) return true;
        if (waited >= timeout_ms) return false;
        Sleep(1);
        waited++;
    }
}

static bool win_enter_op(IpcChannel* ch) {
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return false;
    atomic_fetch_add_explicit(&ch->in_flight, 1, memory_order_acq_rel);
    if (atomic_load_explicit(&ch->closing, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&ch->in_flight, 1, memory_order_acq_rel);
        return false;
    }
    return true;
}
static void win_exit_op(IpcChannel* ch) {
    if (atomic_fetch_sub_explicit(&ch->in_flight, 1,
                                  memory_order_acq_rel) == 1)
        WakeAllConditionVariable(&ch->state_cond);
}

static bool win_header_identity_valid(WinShmHeader* hdr, uint64_t epoch) {
    if (atomic_load_explicit(&hdr->ready, memory_order_acquire) != 1)
        return false;
    uint64_t seg_epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
    return atomic_load_explicit(&hdr->magic, memory_order_acquire) == IPC_SHM_MAGIC &&
           atomic_load_explicit(&hdr->version, memory_order_acquire) == IPC_SHM_VERSION &&
           seg_epoch != 0 &&
           (epoch == 0 || seg_epoch == epoch);
}

static size_t win_shm_total_size(uint32_t depth) {
    if (depth == 0 || depth > IPC_CHANNEL_MAX_QUEUE_DEPTH) return 0;
    size_t total = sizeof(WinShmHeader) + (size_t)depth * sizeof(WinShmSlot);
    return total <= IPC_MAX_SEGMENT_BYTES ? total : 0;
}

static bool win_mutex_wait_ok(DWORD wait_result) {
    return wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED;
}

/* Bounded named-mutex wait (R4 H2): never INFINITE on paths that
 * hold state_lock, or a hung segment-lock holder wedges health. */
static bool win_mutex_lock_bounded(HANDLE mutex_handle, DWORD timeout_ms) {
    return win_mutex_wait_ok(WaitForSingleObject(mutex_handle, timeout_ms));
}

static bool win_ipc_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        char buf[8];
        DWORD n = GetEnvironmentVariableA("FLOW_IPC_DEBUG", buf, (DWORD)sizeof(buf));
        cached = (n > 0 && buf[0] != '0') ? 1 : 0;
    }
    return cached != 0;
}

static void win_make_names(IpcChannel* ch, const char* channel_name) {
    snprintf(ch->channel_name, sizeof(ch->channel_name), "%s", channel_name);
    snprintf(ch->map_name, sizeof(ch->map_name), "Local\\flowipc_%s_map", channel_name);
    snprintf(ch->mutex_name, sizeof(ch->mutex_name), "Local\\flowipc_%s_mtx", channel_name);
    snprintf(ch->event_name, sizeof(ch->event_name), "Local\\flowipc_%s_evt", channel_name);
}

static uint64_t win_now_us(void) {
    return (uint64_t)GetTickCount64() * 1000ULL;
}

static uint64_t win_process_start_ticks(HANDLE h) {
    FILETIME create, exit_t, kernel, user;
    if (!GetProcessTimes(h, &create, &exit_t, &kernel, &user)) return 0;
    return ((uint64_t)create.dwHighDateTime << 32) | create.dwLowDateTime;
}

static uint64_t win_self_start_ticks(void) {
    return win_process_start_ticks(GetCurrentProcess());
}

/* Owner liveness with pid-reuse guard: a live pid whose creation
 * time differs from the segment's owner_start_ticks is a different
 * process that recycled the pid — the publisher is dead. */
static bool win_owner_alive(int32_t pid, uint64_t start_ticks) {
    if (pid <= 0) return false;
    if ((DWORD)pid == GetCurrentProcessId()) {
        return start_ticks == 0 || start_ticks == win_self_start_ticks();
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (h) {
        bool alive = true;
        DWORD exit_code = 0;
        if (GetExitCodeProcess(h, &exit_code) && exit_code != STILL_ACTIVE)
            alive = false;
        if (alive && start_ticks != 0) {
            uint64_t actual = win_process_start_ticks(h);
            if (actual != 0 && actual != start_ticks) alive = false;
        }
        CloseHandle(h);
        return alive;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
}

static uint64_t win_make_epoch(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t epoch = ((uint64_t)GetCurrentProcessId() << 32) ^
                     ((uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime) ^
                     win_now_us();
    return epoch ? epoch : 1;
}

/* Lock-free segment health snapshot for the subscriber bound to
 * ch->epoch. Returns true when the bound publisher is gone
 * (closed/dead/replaced) or its heartbeat timed out: the channel
 * is degraded and must reconnect, never silently pretend live. */
static bool win_subscriber_degraded_now_locked(IpcChannel* ch) {
    WinShmHeader* hdr = win_get_header(ch);
    if (!hdr) return true;
    if (!win_header_identity_valid(hdr, ch->epoch)) return true;
    int32_t owner = atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
    if (owner <= 0) return true;
    uint64_t now = win_now_us();
    if (now - ch->last_owner_check_us >= 200000ULL) {
        ch->last_owner_check_us = now;
        ch->owner_alive_cached = win_owner_alive(
            owner, atomic_load_explicit(&hdr->owner_start_ticks,
                                        memory_order_acquire));
    }
    if (!ch->owner_alive_cached) return true;
    uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
    return ipc_heartbeat_stale(hb, now);
}

static void win_mark_degraded(IpcChannel* ch, const char* why) {
    if (atomic_exchange_explicit(&ch->degraded, 1, memory_order_acq_rel) == 0 &&
        !ch->degraded_logged) {
        fprintf(stderr, "[ipc_channel] channel '%s' degraded (%s); "
                        "reconnecting to next publisher generation\n",
                ch->channel_name, why);
        ch->degraded_logged = true;
    }
}

/* Caller holds state_lock. */
static void win_cleanup_retired_locked(IpcChannel* ch) {
    if (ch->wait_refs > 0) return;
    for (int i = 0; i < ch->retired_count; i++) {
        if (ch->retired[i].ptr) UnmapViewOfFile(ch->retired[i].ptr);
        if (ch->retired[i].event) CloseHandle(ch->retired[i].event);
        if (ch->retired[i].mutex) CloseHandle(ch->retired[i].mutex);
        if (ch->retired[i].map) CloseHandle(ch->retired[i].map);
    }
    ch->retired_count = 0;
}

/* Wait on the event WITHOUT holding state_lock (R4). */
static void win_wait_for_data(IpcChannel* ch) {
    win_state_lock(ch);
    HANDLE event_handle = ch->event_handle;
    if (!event_handle) {
        win_state_unlock(ch);
        Sleep(10);
        return;
    }
    ch->wait_refs++;
    win_state_unlock(ch);
    (void)WaitForSingleObject(event_handle, 50);
    win_state_lock(ch);
    ch->wait_refs--;
    win_cleanup_retired_locked(ch);
    win_state_unlock(ch);
}

/* Re-open the named mapping and adopt a newer segment generation.
 * Same-epoch + healthy clears degraded; same-epoch + stale stays
 * degraded (hung publisher, visible). Throttled by the caller.
 * Caller holds state_lock: the swap/unmap below can never race a
 * concurrent health snapshot (R3 M1).
 * A new generation may carry a different queue_depth: adopt the
 * segment's actual depth/size like POSIX does from fstat
 * (R3 M2), instead of requiring the old depth forever. */
static void win_try_reconnect_locked(IpcChannel* ch) {
    uint64_t now = win_now_us();
    if (now - ch->last_reconnect_attempt_us < 200000ULL) return;
    ch->last_reconnect_attempt_us = now;

    HANDLE map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ch->map_name);
    if (!map) return;
    HANDLE mtx = OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, ch->mutex_name);
    HANDLE evt = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ch->event_name);
    if (!mtx || !evt) {
        if (evt) CloseHandle(evt);
        if (mtx) CloseHandle(mtx);
        CloseHandle(map);
        return;
    }
    /* Map the whole mapping (size 0) and measure it: the new
     * generation's depth is whatever the segment actually holds. */
    void* ptr = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!ptr) {
        CloseHandle(evt); CloseHandle(mtx); CloseHandle(map);
        return;
    }
    MEMORY_BASIC_INFORMATION mbi;
    size_t region = 0;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == sizeof(mbi))
        region = (size_t)mbi.RegionSize;
    WinShmHeader* hdr = (WinShmHeader*)ptr;
    bool adopt = false, healthy_same = false;
    uint64_t new_epoch = 0;
    uint32_t new_depth = 0;
    if (region >= sizeof(WinShmHeader) &&
        win_mutex_lock_bounded(mtx, IPC_SEGMENT_LOCK_TIMEOUT_MS)) {
        new_epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
        new_depth = atomic_load_explicit(&hdr->queue_depth, memory_order_acquire);
        int32_t owner = atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
        uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        bool valid = win_header_identity_valid(hdr, 0) && new_depth != 0 &&
                     win_shm_total_size(new_depth) != 0 &&
                     win_shm_total_size(new_depth) <= region &&
                     win_owner_alive(owner,
                         atomic_load_explicit(&hdr->owner_start_ticks,
                                              memory_order_acquire));
        if (valid && new_epoch != ch->epoch) adopt = true;
        if (valid && new_epoch == ch->epoch &&
            !ipc_heartbeat_stale(hb, win_now_us())) healthy_same = true;
        ReleaseMutex(mtx);
    }
    if (adopt && ch->wait_refs > 0 && ch->retired_count >= 4) {
        adopt = false;  /* retry after waiters drain */
    }
    if (adopt) {
        if (ch->wait_refs > 0) {
            ch->retired[ch->retired_count].ptr = ch->shm_ptr;
            ch->retired[ch->retired_count].event = ch->event_handle;
            ch->retired[ch->retired_count].mutex = ch->mutex_handle;
            ch->retired[ch->retired_count].map = ch->map_handle;
            ch->retired_count++;
        } else {
            UnmapViewOfFile(ch->shm_ptr);
            CloseHandle(ch->event_handle);
            CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle);
        }
        ch->shm_ptr = ptr;
        ch->shm_size = win_shm_total_size(new_depth);
        ch->queue_depth = new_depth;
        ch->map_handle = map;
        ch->mutex_handle = mtx;
        ch->event_handle = evt;
        ch->epoch = new_epoch;
        atomic_store_explicit(&ch->epoch_mirror, new_epoch,
                              memory_order_release);
        ch->cursor_init = false;
        ch->last_owner_check_us = 0;  /* new owner: recheck liveness */
        atomic_fetch_add_explicit(&ch->reconnect_count, 1, memory_order_relaxed);
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        atomic_store_explicit(&ch->draining, 0, memory_order_release);
        ch->degraded_logged = false;
        fprintf(stderr, "[ipc_channel] channel '%s' reconnected to new "
                        "publisher generation\n", ch->channel_name);
        return;
    }
    if (healthy_same) {
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        atomic_store_explicit(&ch->draining, 0, memory_order_release);
        ch->degraded_logged = false;
    }
    UnmapViewOfFile(ptr);
    CloseHandle(evt); CloseHandle(mtx); CloseHandle(map);
}

/* Returns ERR_OK, ERR_IO (caught up / degraded), or 1 = retry
 * immediately (reconnected to a new generation). Caller holds
 * state_lock for the whole read so the mapping cannot be swapped
 * or unmapped under it (R3 M1). */
static int win_try_read_one_locked(IpcChannel* ch, Message* out,
                                   uint64_t* epoch_out) {
    /* Drain still-fresh messages from the bound generation first;
     * reconnect happens when caught up (below), so a publisher
     * that died right after publishing does not lose its last
     * fresh frames. Draining is explicit state: delivering a
     * drained frame must NOT clear degraded (R3 general). */
    bool degraded = win_subscriber_degraded_now_locked(ch);
    if (degraded)
        win_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
    WinShmHeader* hdr = win_get_header(ch);
    if (!hdr) return ERR_IO;
    if (!win_mutex_lock_bounded(ch->mutex_handle,
                                IPC_SEGMENT_LOCK_TIMEOUT_MS)) {
        win_mark_degraded(ch, "segment mutex lock timeout");
        return ERR_IO;
    }

    /* Segment identity/generation changed under the mapping
     * (in-place Windows generation swap): never serve it, and
     * trigger reconnect here so recv_once callers also self-heal
     * instead of spinning on the dead epoch forever (R3 M2). */
    uint32_t depth = atomic_load_explicit(&hdr->queue_depth,
                                          memory_order_acquire);
    if (depth == 0 || depth != ch->queue_depth ||
        !win_header_identity_valid(hdr, ch->epoch)) {
        ReleaseMutex(ch->mutex_handle);
        win_mark_degraded(ch, "segment generation changed");
        atomic_store_explicit(&ch->draining, 0, memory_order_release);
        win_try_reconnect_locked(ch);
        return atomic_load_explicit(&ch->degraded, memory_order_acquire)
                   ? ERR_IO : 1;
    }

    WinShmSlot* slots = win_get_slots(ch);
    uint64_t now_us = win_now_us();

    for (;;) {
        uint64_t head = atomic_load_explicit(&hdr->head, memory_order_acquire);
        if (!ch->cursor_init) {
            ch->read_cursor = (head > depth) ? (head - depth) : 0;
            ch->cursor_init = true;
        }
        if (head < ch->read_cursor) {
            ch->read_cursor = head;
        }
        if (head - ch->read_cursor > depth) {
            atomic_fetch_add_explicit(&ch->drop_count,
                (head - depth) - ch->read_cursor, memory_order_relaxed);
            ch->read_cursor = head - depth;
        }
        if (ch->read_cursor >= head) {
            ReleaseMutex(ch->mutex_handle);
            atomic_store_explicit(&ch->draining, 0, memory_order_release);
            if (degraded) {
                win_try_reconnect_locked(ch);
                if (!atomic_load_explicit(&ch->degraded, memory_order_acquire))
                    return 1;  /* new generation: retry */
            }
            return ERR_IO;
        }
        WinShmSlot* slot = &slots[ch->read_cursor % depth];
        uint64_t expect_seq = ch->read_cursor + 1;
        ch->read_cursor++;
        if (slot->seq != expect_seq ||
            !ipc_message_shape_valid(&slot->msg) ||
            !ipc_message_is_fresh(slot->msg.timestamp_us, now_us)) {
            atomic_fetch_add_explicit(&ch->drop_count, 1, memory_order_relaxed);
            continue;
        }
        *out = slot->msg;
        /* Stamp the frame's generation here, under state_lock
         * with identity just validated (R10): the callback
         * must never re-derive it from epoch_mirror later. */
        if (epoch_out) *epoch_out = ch->epoch;
        ReleaseMutex(ch->mutex_handle);
        if (degraded) {
            /* Still draining the dead generation's fresh frames:
             * degraded stays set until reconnect/heal. */
            atomic_store_explicit(&ch->draining, 1, memory_order_release);
        } else {
            atomic_store_explicit(&ch->degraded, 0, memory_order_release);
            atomic_store_explicit(&ch->draining, 0, memory_order_release);
            ch->degraded_logged = false;
        }
        return ERR_OK;
    }
}

static int win_try_read_one(IpcChannel* ch, Message* out,
                            uint64_t* epoch_out) {
    if (!ch || !out) return ERR_IO;
    if (epoch_out) *epoch_out = 0;
    win_state_lock(ch);
    int rc;
    do {
        rc = win_try_read_one_locked(ch, out, epoch_out);
    } while (rc == 1);
    win_state_unlock(ch);
    return rc;
}

/* Snapshot callbacks under state_lock, invoke outside it. */
static int win_snapshot_callbacks(IpcChannel* ch, MessageCallback* cbs,
                                  void** datas) {
    win_state_lock(ch);
    int n = ch->cb_count;
    for (int i = 0; i < n; i++) {
        cbs[i] = ch->callbacks[i];
        datas[i] = ch->callback_data[i];
    }
    win_state_unlock(ch);
    return n;
}

static unsigned __stdcall win_recv_thread_fn(void* arg) {
    IpcChannel* ch = (IpcChannel*)arg;
    while (InterlockedCompareExchange(&ch->recv_running, 0, 0) != 0) {
        Message msg;
        int delivered = 0;
        uint64_t frame_epoch = 0;
        while (win_try_read_one(ch, &msg, &frame_epoch) == ERR_OK) {
            delivered = 1;
            MessageCallback cbs[8]; void* datas[8];
            int n = win_snapshot_callbacks(ch, cbs, datas);
            IpcDeliveryStamp stamp;
            ipc_delivery_stamp_push(&stamp, ch, frame_epoch);
            for (int i = 0; i < n; i++)
                if (cbs[i]) cbs[i](&msg, datas[i]);
            ipc_delivery_stamp_pop(&stamp);
        }
        if (delivered) continue;
        win_state_lock(ch);
        if (win_subscriber_degraded_now_locked(ch)) {
            win_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
            win_try_reconnect_locked(ch);
        }
        win_state_unlock(ch);
        win_wait_for_data(ch);
    }
    return 0;
}

static IpcChannel* win_open_fail(IpcChannel* ch) {
    if (ch->shm_ptr) UnmapViewOfFile(ch->shm_ptr);
    if (ch->event_handle) CloseHandle(ch->event_handle);
    if (ch->mutex_handle) CloseHandle(ch->mutex_handle);
    if (ch->map_handle) CloseHandle(ch->map_handle);
    if (ch->state_lock_init) DeleteCriticalSection(&ch->state_lock);
    free(ch);
    return NULL;
}

IpcChannel* ipc_channel_open(const char* channel_name, IpcRole role,
                              uint32_t queue_depth) {
    if (!ipc_name_depth_valid(channel_name, queue_depth)) {
        errno = EINVAL;
        return NULL;
    }

    IpcChannel* ch = (IpcChannel*)calloc(1, sizeof(IpcChannel));
    if (!ch) return NULL;
    InitializeCriticalSection(&ch->state_lock);
    ch->state_lock_init = true;
    InitializeConditionVariable(&ch->state_cond);

    ch->role = role;
    ch->queue_depth = queue_depth;
    atomic_store_explicit(&ch->ref_count, 1, memory_order_relaxed);
    win_make_names(ch, channel_name);
    ch->shm_size = win_shm_total_size(queue_depth);
    if (ch->shm_size == 0) { errno = EINVAL; return win_open_fail(ch); }

    if (role == IPC_ROLE_PUBLISHER) {
        /* Named mutex/event first: the generation swap below must
         * hold the same mutex subscribers read under, so no mapped
         * subscriber can observe a half-memset segment (R2 H1).
         * POSIX gets this from unlink+recreate (old mapping keeps
         * the old inode); Windows reuses the named mapping in
         * place, so the mutex + epoch check is the equivalent
         * protocol — semantics aligned, mechanism differs. */
        ch->mutex_handle = CreateMutexA(NULL, FALSE, ch->mutex_name);
        if (!ch->mutex_handle) return win_open_fail(ch);
        ch->event_handle = CreateEventA(NULL, FALSE, FALSE, ch->event_name);
        if (!ch->event_handle) return win_open_fail(ch);
        ch->map_handle = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                            0, (DWORD)ch->shm_size, ch->map_name);
        if (!ch->map_handle) return win_open_fail(ch);
        bool already_existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        /* Map whole mapping: an existing segment may be larger
         * (previous generation with a bigger depth). */
        ch->shm_ptr = MapViewOfFile(ch->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        if (!ch->shm_ptr) return win_open_fail(ch);
        /* An existing mapping cannot grow: if the previous
         * generation was smaller than this depth needs, fail
         * explicitly instead of memset-ing past the mapping.
         * (Depth shrink/equal adopts fine; grow requires the old
         * mapping to be fully released first.) */
        MEMORY_BASIC_INFORMATION mbi;
        size_t region = 0;
        if (VirtualQuery(ch->shm_ptr, &mbi, sizeof(mbi)) == sizeof(mbi))
            region = (size_t)mbi.RegionSize;
        if (region < ch->shm_size) {
            fprintf(stderr, "[ipc_channel] channel '%s': existing mapping "
                            "too small for depth %u; refusing\n",
                    channel_name, queue_depth);
            return win_open_fail(ch);
        }
        if (!win_mutex_lock_bounded(ch->mutex_handle,
                                    IPC_PUBLISHER_LOCK_TIMEOUT_MS))
            return win_open_fail(ch);
        WinShmHeader* hdr = win_get_header(ch);
        /* Single-publisher invariant: a live publisher already owns
         * this segment — refuse explicitly instead of split-brain. */
        if (already_existed && win_header_identity_valid(hdr, 0) &&
            win_owner_alive(atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                            atomic_load_explicit(&hdr->owner_start_ticks,
                                                 memory_order_acquire))) {
            fprintf(stderr, "[ipc_channel] channel '%s' already has a live "
                            "publisher; refusing second publisher\n", channel_name);
            ReleaseMutex(ch->mutex_handle);
            return win_open_fail(ch);
        }
        /* Generation swap under the named mutex: mapped subscribers
         * block in try_read, then observe the new epoch and go
         * degraded/reconnect instead of reading torn state. Only
         * our own generation's footprint is cleared. */
        memset(ch->shm_ptr, 0, ch->shm_size);
        uint64_t created_us = win_now_us();
        atomic_store_explicit(&hdr->magic, IPC_SHM_MAGIC, memory_order_relaxed);
        atomic_store_explicit(&hdr->version, IPC_SHM_VERSION, memory_order_relaxed);
        atomic_store_explicit(&hdr->epoch, win_make_epoch(), memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_pid, (int32_t)GetCurrentProcessId(),
                              memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_start_ticks, win_self_start_ticks(),
                              memory_order_relaxed);
        atomic_store_explicit(&hdr->created_us, created_us, memory_order_relaxed);
        atomic_store_explicit(&hdr->heartbeat_us, created_us, memory_order_relaxed);
        atomic_store_explicit(&hdr->head, 0, memory_order_relaxed);
        atomic_store_explicit(&hdr->queue_depth, queue_depth, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&hdr->ready, 1, memory_order_release);
        ch->epoch = atomic_load_explicit(&hdr->epoch, memory_order_relaxed);
        atomic_store_explicit(&ch->epoch_mirror, ch->epoch,
                              memory_order_release);
        ReleaseMutex(ch->mutex_handle);
        SetEvent(ch->event_handle);  /* wake subscribers to reconnect */
    } else {
        ch->map_handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ch->map_name);
        if (!ch->map_handle) return win_open_fail(ch);
        ch->mutex_handle = OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, ch->mutex_name);
        if (!ch->mutex_handle) return win_open_fail(ch);
        ch->event_handle = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ch->event_name);
        if (!ch->event_handle) return win_open_fail(ch);
        /* Adopt the publisher's actual depth (POSIX parity, R3 M2):
         * map the whole mapping and measure it. */
        ch->shm_ptr = MapViewOfFile(ch->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        if (!ch->shm_ptr) return win_open_fail(ch);
        MEMORY_BASIC_INFORMATION mbi;
        size_t region = 0;
        if (VirtualQuery(ch->shm_ptr, &mbi, sizeof(mbi)) == sizeof(mbi))
            region = (size_t)mbi.RegionSize;
        /* Header validation under the named mutex: never read a
         * segment mid-generation-swap. */
        WinShmHeader* hdr = win_get_header(ch);
        bool valid = false;
        if (region >= sizeof(WinShmHeader) &&
            win_mutex_lock_bounded(ch->mutex_handle,
                                   IPC_PUBLISHER_LOCK_TIMEOUT_MS)) {
            uint32_t depth = atomic_load_explicit(&hdr->queue_depth,
                                                  memory_order_acquire);
            valid = win_header_identity_valid(hdr, 0) && depth != 0 &&
                    win_shm_total_size(depth) != 0 &&
                    win_shm_total_size(depth) <= region &&
                    win_owner_alive(
                        atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                        atomic_load_explicit(&hdr->owner_start_ticks,
                                             memory_order_acquire));
            if (valid) {
                ch->epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
                atomic_store_explicit(&ch->epoch_mirror, ch->epoch,
                                      memory_order_release);
                ch->queue_depth = depth;
                ch->shm_size = win_shm_total_size(depth);
            }
            ReleaseMutex(ch->mutex_handle);
        }
        if (!valid) return win_open_fail(ch);
    }
    return ch;
}

/* Join the recv thread: timed wait + WARN cadence, unbounded
 * (abandoning it would race unmap/free). WAIT_FAILED keeps
 * waiting -- thread state unknown is never force-unmapped.
 * Caller does not hold the state lock; closes the handle. */
static void win_join_recv_thread(IpcChannel* ch, HANDLE thread) {
    IpcWaitWarn join_warn;
    ipc_wait_warn_init(&join_warn);
    for (;;) {
        DWORD wr = WaitForSingleObject(thread, 5000);
        if (wr == WAIT_OBJECT_0) return;
        if (wr == WAIT_TIMEOUT) {
            uint64_t waited_sec = 0;
            if (ipc_wait_warn_due(&join_warn, &waited_sec))
                fprintf(stderr, "[ipc_channel] stop waiting "
                                "%llus joining recv thread "
                                "(channel '%s'); recv "
                                "callback may be hung\n",
                        (unsigned long long)waited_sec,
                        ch->channel_name);
            continue;
        }
        fprintf(stderr, "[ipc_channel] stop join wait "
                        "failed (result %lu, error %lu, "
                        "channel '%s'); recv thread state "
                        "unknown, still waiting, not "
                        "force-unmapping\n",
                (unsigned long)wr,
                (unsigned long)GetLastError(),
                ch->channel_name);
        Sleep(5000);
    }
}

/* Internal stop: caller does not hold state_lock. Joins the recv
 * thread outside the lock; concurrent stoppers wait for the
 * STOPPING -> STOPPED transition instead of double-joining. */
static void win_stop_internal(IpcChannel* ch) {
    IpcWaitWarn stop_warn;  /* unbounded wait, but not silent */
    ipc_wait_warn_init(&stop_warn);
    for (;;) {
        win_state_lock(ch);
        if (ch->recv_state == IPC_RECV_STOPPED ||
            ch->recv_state == IPC_RECV_FAILED) {  /* stopped/terminal */
            win_state_unlock(ch);
            return;
        }
        if (ch->recv_state == IPC_RECV_STOPPING) {  /* another thread is stopping */
            /* Sleep on state_cond (broadcast at STOPPED/FAILED
             * publish), 100ms slice only re-checks the WARN
             * cadence -- no 1ms poll/lock contention (R10). */
            SleepConditionVariableCS(&ch->state_cond,
                                     &ch->state_lock, 100);
            win_state_unlock(ch);
            uint64_t waited_sec = 0;
            if (ipc_wait_warn_due(&stop_warn, &waited_sec))
                fprintf(stderr, "[ipc_channel] stop waiting %llus for "
                                "concurrent stopper (channel '%s'); "
                                "recv callback may be hung\n",
                        (unsigned long long)waited_sec, ch->channel_name);
            continue;
        }
        if (!ipc_recv_state_transition(&ch->recv_state,
                                       IPC_RECV_STOPPING,
                                       ch->channel_name)) {
            /* Refused (R8): do not join a thread this stopper
             * does not own the STOPPING claim on; loop and
             * re-read the state under the lock. The state
             * was neither STOPPED nor STOPPING above, so a
             * refusal means the axis is outside its three
             * states -- retry on the 5s WARN cadence, not
             * 1ms: the table WARNs on every refusal, and a
             * 1ms loop would flood stderr ~1000 lines/s
             * from inside the fail-safe itself (R9). */
            win_state_unlock(ch);
            Sleep(5000);
            continue;
        }
        InterlockedExchange(&ch->recv_running, 0);
        HANDLE thread = ch->recv_thread;
        if (ch->event_handle) SetEvent(ch->event_handle);
        win_state_unlock(ch);
        if (thread) {
            win_join_recv_thread(ch, thread);
            CloseHandle(thread);
        }
        /* Publish STOPPED only via the table (R8), but do
         * not retry a refusal forever (R9): if the axis is
         * no longer STOPPING, no other actor can move it
         * back (start needs STOPPED, stop-claim needs
         * RUNNING), so retrying can never succeed -- it
         * would hang stop permanently, WARNing every 5s.
         * Already STOPPED counts as done; any other state
         * is named and the publish is abandoned instead
         * (do not fake STOPPED either: a later start must
         * not double-run on a forged axis). The thread is
         * already joined either way, so close/unmap stays
         * safe. Unreachable in the current call graph
         * (claim is exclusive, check+transition under the
         * same lock). */
        win_state_lock(ch);
        ch->recv_thread = NULL;
        ch->recv_thread_id = 0;
        if (ch->recv_state != IPC_RECV_STOPPED &&
            !ipc_recv_state_transition(&ch->recv_state,
                                       IPC_RECV_STOPPED,
                                       ch->channel_name)) {
            /* Terminal FAILED (R10): never leave the axis in
             * RUNNING with the thread joined -- start would
             * idempotently succeed and silently never
             * receive. FAILED makes start fail explicitly
             * and health degraded permanently. */
            fprintf(stderr, "[ipc_channel] stop abandoning "
                            "STOPPED publish: recv_state=%d "
                            "(channel '%s'); recv thread "
                            "already joined, axis FAILED\n",
                    ch->recv_state, ch->channel_name);
            ipc_recv_state_transition(&ch->recv_state,
                                      IPC_RECV_FAILED,
                                      ch->channel_name);
            atomic_store_explicit(&ch->recv_failed, 1,
                                  memory_order_release);
            atomic_store_explicit(&ch->degraded, 1,
                                  memory_order_release);
        }
        WakeAllConditionVariable(&ch->state_cond);
        win_state_unlock(ch);
        return;
    }
}

static void win_destroy_struct(IpcChannel* ch) {
    if (ch->state_lock_init) DeleteCriticalSection(&ch->state_lock);
    free(ch);
}

IpcChannel* ipc_channel_retain(IpcChannel* ch) {
    if (!ch) return NULL;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return NULL;
    int refs = atomic_fetch_add_explicit(&ch->ref_count, 1,
                                         memory_order_acq_rel) + 1;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire) ||
        refs > 1000000) {
        ipc_channel_release(ch);
        return NULL;
    }
    return ch;
}

void ipc_channel_release(IpcChannel* ch) {
    if (!ch) return;
    if (atomic_fetch_sub_explicit(&ch->ref_count, 1,
                                  memory_order_acq_rel) == 1)
        win_destroy_struct(ch);
}

void ipc_channel_close(IpcChannel* ch) {
    if (!ch) return;
    /* Self-close from a delivery callback would join itself
     * (recv thread) or drain-wait on its own in-flight
     * recv_once delivery (R11: in_flight now covers the
     * callback batch, so close can never free callback
     * user_data under a pending/in-progress delivery). */
    win_state_lock(ch);
    bool self = (ch->recv_state == IPC_RECV_RUNNING &&
                 ch->recv_thread_id == GetCurrentThreadId()) ||
                ipc_delivery_in_stack((const void*)ch);
    win_state_unlock(ch);
    if (self) {
        fprintf(stderr, "[ipc_channel] close from recv callback "
                        "refused (would self-join)\n");
        return;
    }
    if (atomic_exchange_explicit(&ch->closing, 1,
                                 memory_order_acq_rel) != 0)
        return;  /* second close while closing: no-op */
    win_stop_internal(ch);
    /* Drain in-flight operations (publish arena-less here, but
     * health/recv/subscribe may be mid-flight): they either
     * complete against the still-mapped segment or have already
     * failed on the closing flag. */
    IpcWaitWarn drain_warn;  /* unbounded wait, but not silent */
    ipc_wait_warn_init(&drain_warn);
    while (atomic_load_explicit(&ch->in_flight, memory_order_acquire) > 0) {
        win_state_lock(ch);
        if (atomic_load_explicit(&ch->in_flight,
                                 memory_order_acquire) > 0)
            SleepConditionVariableCS(&ch->state_cond,
                                     &ch->state_lock, 100);
        win_state_unlock(ch);
        uint64_t waited_sec = 0;
        if (ipc_wait_warn_due(&drain_warn, &waited_sec))
            fprintf(stderr, "[ipc_channel] close draining %llus: %d "
                            "in-flight op(s) still running (channel "
                            "'%s'); waiting, not force-unmapping\n",
                    (unsigned long long)waited_sec,
                    atomic_load_explicit(&ch->in_flight,
                                         memory_order_acquire),
                    ch->channel_name);
    }
    win_state_lock(ch);
    if (ch->role == IPC_ROLE_PUBLISHER && ch->shm_ptr && ch->mutex_handle) {
        WinShmHeader* hdr = win_get_header(ch);
        bool locked = win_mutex_lock_bounded(
            ch->mutex_handle, IPC_SEGMENT_LOCK_TIMEOUT_MS);
        if (atomic_load_explicit(&hdr->epoch, memory_order_acquire) ==
            ch->epoch) {
            atomic_store_explicit(&hdr->owner_pid, 0, memory_order_release);
            atomic_store_explicit(&hdr->heartbeat_us, 0,
                                  memory_order_release);
        }
        if (locked) ReleaseMutex(ch->mutex_handle);
        if (ch->event_handle) SetEvent(ch->event_handle);
    }
    if (ch->shm_ptr) UnmapViewOfFile(ch->shm_ptr);
    ch->shm_ptr = NULL;
    if (ch->event_handle) CloseHandle(ch->event_handle);
    if (ch->mutex_handle) CloseHandle(ch->mutex_handle);
    if (ch->map_handle) CloseHandle(ch->map_handle);
    ch->event_handle = ch->mutex_handle = ch->map_handle = NULL;
    win_cleanup_retired_locked(ch);
    win_state_unlock(ch);
    /* Release the open reference; retained references keep the
     * tombstone struct alive for explicit-failure semantics. */
    ipc_channel_release(ch);
}

int ipc_channel_publish(IpcChannel* ch, const char* topic, const char* sender,
                        const void* data, uint32_t size) {
    if (!ch || ch->role != IPC_ROLE_PUBLISHER) return ERR_IO;
    if (!topic || size > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;
    if (!win_enter_op(ch)) return ERR_IO;
    int rc = ERR_IO;
    win_state_lock(ch);
    if (!ch->shm_ptr ||
        !win_mutex_lock_bounded(ch->mutex_handle,
                                IPC_SEGMENT_LOCK_TIMEOUT_MS)) {
        atomic_store_explicit(&ch->pub_degraded, 1, memory_order_release);
        atomic_fetch_add_explicit(&ch->publish_failure_count, 1,
                                  memory_order_relaxed);
        win_state_unlock(ch);
        win_exit_op(ch);
        return ERR_IO;
    }
    WinShmHeader* hdr = win_get_header(ch);
    uint32_t depth = atomic_load_explicit(&hdr->queue_depth,
                                          memory_order_acquire);
    if (depth == 0 || depth > IPC_CHANNEL_MAX_QUEUE_DEPTH ||
        !win_header_identity_valid(hdr, ch->epoch)) {
        ReleaseMutex(ch->mutex_handle);
        atomic_store_explicit(&ch->pub_degraded, 1, memory_order_release);
        atomic_fetch_add_explicit(&ch->publish_failure_count, 1,
                                  memory_order_relaxed);
        win_state_unlock(ch);
        win_exit_op(ch);
        return ERR_IO;
    }
    WinShmSlot* slots = win_get_slots(ch);
    uint64_t idx = atomic_load_explicit(&hdr->head, memory_order_acquire);
    WinShmSlot* slot = &slots[idx % depth];
    memset(&slot->msg, 0, sizeof(slot->msg));
    snprintf(slot->msg.topic, MSG_BUS_MAX_TOPIC_LEN, "%s", topic);
    if (sender) snprintf(slot->msg.sender, MSG_BUS_MAX_SENDER_LEN, "%s", sender);
    slot->msg.type = MSG_TYPE_PUBLISH;
    slot->msg.data_size = size;
    slot->msg.timestamp_us = win_now_us();
    atomic_store_explicit(&hdr->heartbeat_us, slot->msg.timestamp_us,
                          memory_order_release);
    if (data && size > 0) memcpy(slot->msg.data, data, size);
    slot->seq = idx + 1;
    atomic_store_explicit(&hdr->head, idx + 1, memory_order_release);
    ReleaseMutex(ch->mutex_handle);
    SetEvent(ch->event_handle);
    atomic_store_explicit(&ch->pub_degraded, 0, memory_order_release);
    rc = ERR_OK;
    win_state_unlock(ch);
    win_exit_op(ch);
    return rc;
}

int ipc_channel_subscribe(IpcChannel* ch, MessageCallback callback, void* user_data) {
    if (!ch || !callback) return ERR_IO;
    if (!win_enter_op(ch)) return ERR_IO;
    win_state_lock(ch);
    int rc = ERR_IO;
    if (ch->cb_count < 8) {
        ch->callbacks[ch->cb_count] = callback;
        ch->callback_data[ch->cb_count] = user_data;
        ch->cb_count++;
        rc = ERR_OK;
    }
    win_state_unlock(ch);
    win_exit_op(ch);
    return rc;
}

int ipc_channel_start(IpcChannel* ch) {
    if (!ch) return ERR_IO;
    if (!win_enter_op(ch)) return ERR_IO;
    win_state_lock(ch);
    int rc = ERR_OK;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire)) {
        rc = ERR_IO;  /* close won the race: never start (R7) */
    } else if (ch->recv_state == IPC_RECV_RUNNING) {
        /* already running: idempotent */
    } else if (ch->recv_state == IPC_RECV_STOPPING) {
        rc = ERR_IO;  /* stopping: busy, retry */
    } else if (ch->recv_state == IPC_RECV_FAILED) {
        rc = ERR_IO;  /* terminal axis failure (R10): explicit */
    } else {
        InterlockedExchange(&ch->recv_running, 1);
        unsigned tid = 0;
        uintptr_t h = _beginthreadex(NULL, 0, win_recv_thread_fn, ch, 0, &tid);
        if (!h) {
            InterlockedExchange(&ch->recv_running, 0);
            rc = ERR_IO;
        } else {
            ch->recv_thread = (HANDLE)h;
            ch->recv_thread_id = (DWORD)tid;
            if (!ipc_recv_state_transition(&ch->recv_state,
                                           IPC_RECV_RUNNING,
                                           ch->channel_name)) {
                /* Refused (R8): never report start success with
                 * the axis not RUNNING (stop would no-op and
                 * close could unmap under a live thread). Shut
                 * the just-created thread down and fail. */
                InterlockedExchange(&ch->recv_running, 0);
                if (ch->event_handle) SetEvent(ch->event_handle);
                win_state_unlock(ch);
                win_join_recv_thread(ch, (HANDLE)h);
                CloseHandle((HANDLE)h);
                win_state_lock(ch);
                ch->recv_thread = NULL;
                ch->recv_thread_id = 0;
                rc = ERR_IO;
            }
        }
    }
    win_state_unlock(ch);
    win_exit_op(ch);
    return rc;
}

void ipc_channel_stop(IpcChannel* ch) {
    if (!ch) return;
    win_state_lock(ch);
    bool self = (ch->recv_state == IPC_RECV_RUNNING &&
                 ch->recv_thread_id == GetCurrentThreadId()) ||
                ipc_delivery_in_stack((const void*)ch);
    win_state_unlock(ch);
    if (self) {
        fprintf(stderr, "[ipc_channel] stop from recv callback "
                        "refused (would self-join)\n");
        return;
    }
    if (!win_enter_op(ch)) return;  /* closing: close stops it */
    win_stop_internal(ch);
    win_exit_op(ch);
}

int ipc_channel_recv_once(IpcChannel* ch, uint32_t timeout_ms) {
    if (!ch) return ERR_IO;
    uint64_t deadline = win_now_us() + (uint64_t)timeout_ms * 1000ULL;
    for (;;) {
        if (!win_enter_op(ch)) return ERR_IO;
        Message msg;
        uint64_t frame_epoch = 0;
        int got = win_try_read_one(ch, &msg, &frame_epoch) == ERR_OK;
        MessageCallback cbs[8]; void* datas[8];
        int n = 0;
        if (got) n = win_snapshot_callbacks(ch, cbs, datas);
        if (got) {
            /* In-flight covers the callback batch (R11): a
             * concurrent close drains this delivery instead
             * of returning while a read-but-not-yet-delivered
             * frame is still heading into user_data that the
             * closer may free. Self-close/stop from the
             * callback is refused via the TLS stamp. */
            IpcDeliveryStamp stamp;
            ipc_delivery_stamp_push(&stamp, ch, frame_epoch);
            for (int i = 0; i < n; i++)
                if (cbs[i]) cbs[i](&msg, datas[i]);
            ipc_delivery_stamp_pop(&stamp);
            win_exit_op(ch);
            return ERR_OK;
        }
        win_exit_op(ch);
        if (timeout_ms != 0 && win_now_us() >= deadline) return ERR_IO;
        if (!win_enter_op(ch)) return ERR_IO;
        win_wait_for_data(ch);
        win_exit_op(ch);
    }
}

uint64_t ipc_channel_get_epoch(IpcChannel* ch) {
    if (!ch) return 0;
    /* Inside a delivery callback: the frame's stamped epoch
     * (R10), even if a concurrent close has begun -- the
     * frame was read from that generation. */
    uint64_t stamped_epoch = 0;
    if (ipc_delivery_epoch_for((const void*)ch, &stamped_epoch))
        return stamped_epoch;
    /* Outside delivery: closing reports 0 like the other
     * getters (R10); a retained tombstone must not keep
     * reporting its last generation as if still bound.
     * The caller must hold a reference (retain) or otherwise
     * guarantee the handle outlives this call -- a borrowed
     * pointer racing close is use-after-free, per the header
     * lifecycle contract. */
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return 0;
    return atomic_load_explicit(&ch->epoch_mirror,
                                memory_order_acquire);
}

uint64_t ipc_channel_get_drop_count(IpcChannel* ch) {
    if (!ch || !win_enter_op(ch)) return 0;
    uint64_t v = atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    win_exit_op(ch);
    return v;
}

void ipc_channel_reset_drop_count(IpcChannel* ch) {
    if (!ch || !win_enter_op(ch)) return;
    atomic_store_explicit(&ch->drop_count, 0, memory_order_relaxed);
    win_exit_op(ch);
}

/* Degraded snapshot without touching the segment: used when
 * closing or when the state lock cannot be taken within the
 * health bound. Health must report the fault, not join it. */
static void win_health_fallback(IpcChannel* ch, IpcChannelHealth* out) {
    memset(out, 0, sizeof(*out));
    out->degraded = true;
    out->drop_count =
        atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    out->reconnect_count =
        atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = atomic_load_explicit(&ch->epoch_mirror,
                                      memory_order_acquire);
    out->heartbeat_age_sec = 1e9;
    out->publish_failure_count = atomic_load_explicit(
        &ch->publish_failure_count, memory_order_relaxed);
}

int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out) {
    if (!ch || !out) return ERR_IO;
    if (!win_enter_op(ch)) {
        win_health_fallback(ch, out);
        return ERR_OK;
    }
    if (!win_state_trylock_bounded(ch, IPC_CHANNEL_HEALTH_MAX_WAIT_MS)) {
        win_health_fallback(ch, out);
        win_exit_op(ch);
        return ERR_OK;
    }
    memset(out, 0, sizeof(*out));
    WinShmHeader* hdr = win_get_header(ch);
    out->heartbeat_age_sec = 1e9;
    if (ch->role == IPC_ROLE_SUBSCRIBER) {
        out->degraded =
            atomic_load_explicit(&ch->degraded, memory_order_acquire) != 0 ||
            atomic_load_explicit(&ch->recv_failed,
                                 memory_order_acquire) != 0 ||
            win_subscriber_degraded_now_locked(ch);
        if (out->degraded && hdr) {
            uint64_t head = atomic_load_explicit(&hdr->head,
                                                 memory_order_acquire);
            out->draining = ch->cursor_init ? (ch->read_cursor < head)
                                            : (head > 0);
        }
    } else {
        /* Publisher health (R4 G3): segment taken over / closed
         * marker / identity broken / last publish failed. Idle
         * heartbeat alone is not degraded: the publisher knows
         * it is alive. */
        bool identity_ok = hdr && win_header_identity_valid(hdr, ch->epoch) &&
            atomic_load_explicit(&hdr->owner_pid, memory_order_acquire) ==
                (int32_t)GetCurrentProcessId();
        out->degraded = !identity_ok ||
            atomic_load_explicit(&ch->pub_degraded, memory_order_acquire) != 0;
    }
    if (!out->degraded && hdr && ch->mutex_handle) {
        if (win_mutex_lock_bounded(ch->mutex_handle, 20))
            ReleaseMutex(ch->mutex_handle);
        else
            out->degraded = true;
    }
    out->drop_count =
        atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    out->reconnect_count =
        atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = ch->epoch;
    out->publish_failure_count = atomic_load_explicit(
        &ch->publish_failure_count, memory_order_relaxed);
    if (hdr) {
        out->owner_pid = atomic_load_explicit(&hdr->owner_pid,
                                              memory_order_acquire);
        uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us,
                                           memory_order_acquire);
        out->heartbeat_age_sec = ipc_heartbeat_age_sec(hb, win_now_us());
    }
    win_state_unlock(ch);
    win_exit_op(ch);
    return ERR_OK;
}

bool ipc_channel_is_degraded(IpcChannel* ch) {
    IpcChannelHealth h;
    return ipc_channel_get_health(ch, &h) == ERR_OK && h.degraded;
}

#else

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
#include <signal.h>

#include <time.h>

/* Portable sleep for the 5s WARN-cadence retries (R9):
 * usleep() with an argument >= 1000000 is unspecified by
 * POSIX -- on a platform where it returns EINVAL at once,
 * the join/transition retry loops below would degrade to
 * a WARN flood, the exact failure the cadence exists to
 * prevent. nanosleep has no such bound. */
static void ipc_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* ── Shared memory header (lives inside the shm region) ─
 * mutex/cond are PTHREAD_PROCESS_SHARED so every process that mmaps this
 * region can lock/wait/broadcast on the *same* underlying primitive — this
 * replaces the old named-semaphore + fixed-interval polling scheme with
 * real event-driven wakeups across process boundaries. */
typedef struct {
    pthread_mutex_t mutex;      /* protects head + slot array */
    pthread_cond_t  cond;       /* broadcast by publisher after each write */
    /* Every field read without the segment mutex is _Atomic
     * (R3 M2 parity): lock-free identity/health reads observe
     * defined values, never torn ones. head is mutex-only.
     * Layout/sizes unchanged from R2; version stays 2. */
    _Atomic uint32_t magic;        /* IPC_SHM_MAGIC */
    _Atomic uint32_t version;      /* IPC_SHM_VERSION */
    _Atomic uint64_t epoch;        /* generation id of this publisher incarnation */
    _Atomic int32_t  owner_pid;    /* publisher pid; 0 = explicitly closed */
    _Atomic uint32_t queue_depth;  /* capacity (number of slots) */
    _Atomic uint64_t created_us;   /* monotonic us at segment creation */
    _Atomic uint64_t heartbeat_us; /* monotonic us of last publish; 0 = closed */
    _Atomic uint64_t head;  /* messages ever written; atomic so health
                               can peek pending frames lock-free */
    _Atomic uint64_t owner_start_ticks; /* /proc/<pid>/stat starttime */
    _Atomic uint32_t ready; /* release-stored last; subscribers acquire-load
                               it before trusting any other header field,
                               so lock-free header reads cannot tear */
} ShmHeader;

/* One ring slot: a sequence stamp + the payload message.
 * seq == (write_index + 1) of the message currently stored here; 0 = empty.
 * Storing seq lets subscribers detect how far the publisher has advanced. */
typedef struct {
    uint64_t seq;
    Message  msg;
} ShmSlot;

#define SHM_NAME_MAX 128

/* Fallback bound used by the subscriber receive thread when waiting on the
 * process-shared condvar. Under normal operation the publisher's broadcast
 * wakes the waiter immediately (sub-millisecond); this timeout only protects
 * against a missed wakeup and lets the thread recheck recv_running so
 * ipc_channel_stop() doesn't hang. */
#define IPC_RECV_WAIT_MS 50

/* ── Subscriber callbacks ─────────────────────────────── */

#define IPC_MAX_CALLBACKS 8

typedef struct {
    MessageCallback cb;
    void*           user_data;
} CbEntry;

/* ── IpcChannel (opaque) ─────────────────────────────── */

struct IpcChannel {
    IpcRole   role;
    char      channel_name[128];
    char      shm_name[SHM_NAME_MAX];

    int       shm_fd;
    void*     shm_ptr;        /* mmap pointer */
    size_t    shm_size;
    uint32_t  queue_depth;
    uint64_t  epoch;          /* segment generation bound at open */

    /* Subscriber-side independent read cursor (broadcast semantics).
     * cursor_init defers initialization until the first receive so the
     * subscriber starts from the publisher's current window. */
    uint64_t  read_cursor;
    bool      cursor_init;

    /* Subscriber-side drop counter: incremented every time the read cursor
     * is jumped forward because the subscriber fell behind by more than
     * queue_depth (drop-oldest broadcast semantics). Mirrors the per-topic
     * drop_count exposed by message_bus so transport-level QoS/telemetry
     * can report IPC drops the same way as in-process bus drops. Updated
     * under ShmHeader::mutex, so the getters below also take that mutex. */
    _Atomic uint64_t drop_count;
    _Atomic uint64_t reconnect_count;
    _Atomic int      degraded;
    _Atomic int      draining;  /* degraded but draining fresh frames */
    uint64_t  last_reconnect_attempt_us;
    uint64_t  last_owner_check_us;
    bool      owner_alive_cached;
    bool      degraded_logged;

    CbEntry   callbacks[IPC_MAX_CALLBACKS];
    int       cb_count;

    pthread_t recv_thread;
    pthread_t recv_thread_id;
    _Atomic int recv_running;
    int recv_state;  /* IPC_RECV_* (state_mutex) */

    /* Lifecycle (R4): closing transition + in-flight drain +
     * external refcount. close shuts the channel down; the
     * struct is freed only when the last reference is released.
     * Two-axis invariant (R5; mechanismized R7): header state
     * machine is closing (atomic) x recv_state (state lock).
     * All recv_state writes go through
     * ipc_recv_state_transition's table; start re-checks
     * closing under the state lock before creating the
     * thread, so close-vs-start cannot leave a running
     * thread behind close's stop+drain. */
    _Atomic int closing;
    _Atomic int in_flight;
    _Atomic int ref_count;
    _Atomic uint64_t epoch_mirror;
    _Atomic int pub_degraded;
    _Atomic uint64_t publish_failure_count;

    /* Local mutex serializing health snapshots against the
     * reconnect swap/unmap and every shm_ptr/epoch/depth/arena
     * access (R3 M1). Lock order: state_mutex -> segment mutex.
     * Functions suffixed _locked require it held. */
    pthread_mutex_t state_mutex;
    bool state_mutex_init;
    /* Bystander/drain waits sleep on this instead of 1ms
     * polling (R10): broadcast on STOPPED/FAILED publish and
     * when in_flight drains to zero. */
    pthread_cond_t state_cond;
    bool state_cond_init;
    _Atomic int recv_failed;  /* terminal axis failure (R10) */

    ShmArena* arena;              /* >4KB payload SHM arena */
    char      arena_name[128];

    /* Waiters waiting on the segment condvar WITHOUT holding
     * state_mutex (R4: a 50ms wait slice holding state starved
     * bounded health into false degraded). Reconnect retires
     * the old mapping here instead of unmapping it under a
     * waiter; the last waiter out unmaps retired mappings. */
    int wait_refs;
    struct { void* ptr; size_t size; int fd; } retired[4];
    int retired_count;
};

/* ── Helpers ─────────────────────────────────────────── */

static void ipc_state_lock(IpcChannel* ch) {
    pthread_mutex_lock(&ch->state_mutex);
}
static void ipc_state_unlock(IpcChannel* ch) {
    pthread_mutex_unlock(&ch->state_mutex);
}

/* Bounded state_mutex for health (R4 H2). */
static bool ipc_state_trylock_bounded(IpcChannel* ch, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_mutex_timedlock(&ch->state_mutex, &ts) == 0;
}

static bool ipc_enter_op(IpcChannel* ch) {
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return false;
    atomic_fetch_add_explicit(&ch->in_flight, 1, memory_order_acq_rel);
    if (atomic_load_explicit(&ch->closing, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&ch->in_flight, 1, memory_order_acq_rel);
        return false;
    }
    return true;
}
static void ipc_exit_op(IpcChannel* ch) {
    if (atomic_fetch_sub_explicit(&ch->in_flight, 1,
                                  memory_order_acq_rel) == 1)
        pthread_cond_broadcast(&ch->state_cond);
}

static ShmHeader* get_header(IpcChannel* ch) {
    return (ShmHeader*)ch->shm_ptr;
}

static ShmSlot* get_slot_array(IpcChannel* ch) {
    return (ShmSlot*)((uint8_t*)ch->shm_ptr + sizeof(ShmHeader));
}

static size_t shm_total_size(uint32_t depth) {
    if (depth == 0 || depth > IPC_CHANNEL_MAX_QUEUE_DEPTH) return 0;
    size_t total = sizeof(ShmHeader) + (size_t)depth * sizeof(ShmSlot);
    return total <= IPC_MAX_SEGMENT_BYTES ? total : 0;
}

/* /proc/<pid>/stat: state (field 3) + starttime (field 22).
 * comm may contain spaces/parens, so parse after the last ')'. */
static bool ipc_proc_stat(int32_t pid, char* state_out, uint64_t* start_out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return false;
    buf[n] = '\0';
    char* rp = strrchr(buf, ')');
    if (!rp || rp[1] != ' ') return false;
    char* save = NULL;
    char* tok = strtok_r(rp + 2, " ", &save);  /* field 3: state */
    if (!tok) return false;
    if (state_out) *state_out = tok[0];
    uint64_t start = 0;
    for (int field = 4; field <= 22 && tok; field++) {
        tok = strtok_r(NULL, " ", &save);
        if (field == 22 && tok) start = strtoull(tok, NULL, 10);
    }
    if (start_out) *start_out = start;
    return start != 0;
}

static uint64_t ipc_self_start_ticks(void) {
    uint64_t start = 0;
    ipc_proc_stat((int32_t)getpid(), NULL, &start);
    return start;
}

/* Owner liveness, hardened (R2 G2): zombie/dead states count as
 * dead (kill(pid,0) succeeds on zombies), and a starttime
 * mismatch means the pid was recycled by another process.
 * Same-uid forgery of the header is out of the threat model:
 * magic is identification, not authentication; segment mode
 * 0600 is the boundary. */
static bool ipc_owner_alive(int32_t pid, uint64_t start_ticks) {
    if (pid <= 0) return false;
    if (pid == (int32_t)getpid()) {
        if (start_ticks == 0) return true;
        uint64_t self = ipc_self_start_ticks();
        return self == 0 || self == start_ticks;
    }
    if (kill((pid_t)pid, 0) != 0 && errno != EPERM) return false;
    char state = 0;
    uint64_t actual = 0;
    if (ipc_proc_stat(pid, &state, &actual)) {
        if (state == 'Z' || state == 'X' || state == 'x') return false;
        if (start_ticks != 0 && actual != start_ticks) return false;
    }
    return true;
}

/* Bounded segment lock (R4 H2): return value honored (R2 G7)
 * and acquisition timed, so a hung lock holder surfaces as
 * ERR_IO/degraded within IPC_SEGMENT_LOCK_TIMEOUT_MS instead of
 * wedging every path that holds state_mutex (health included).
 * EOWNERDEAD (robust mutex, owner died) is made consistent and
 * treated as acquired, same as flow_pal_ipc_mutex_lock. */
static int ipc_lock_timeout(ShmHeader* hdr, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    int rc = pthread_mutex_timedlock(&hdr->mutex, &ts);
#if FLOW_PAL_HAS_ROBUST_MUTEX
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(&hdr->mutex);
        return ERR_OK;
    }
#endif
    return rc == 0 ? ERR_OK : ERR_IO;
}
static int ipc_lock(ShmHeader* hdr) {
    return ipc_lock_timeout(hdr, IPC_SEGMENT_LOCK_TIMEOUT_MS);
}

static uint64_t ipc_make_epoch(uint64_t created_us) {
    uint64_t epoch = ((uint64_t)(uint32_t)getpid() << 32) ^
                     clock_now_realtime_us() ^ created_us ^
                     (uint64_t)(uintptr_t)&epoch;
    return epoch ? epoch : 1;
}

/* Segment identity check shared by subscriber open and delivery:
 * foreign/old-format segments and segments from a previous
 * publisher incarnation must never be served as live data. */
static bool ipc_header_identity_valid(const ShmHeader* hdr, uint64_t epoch) {
    if (atomic_load_explicit(&hdr->ready, memory_order_acquire) != 1)
        return false;
    uint64_t seg_epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
    return atomic_load_explicit(&hdr->magic, memory_order_acquire) == IPC_SHM_MAGIC &&
           atomic_load_explicit(&hdr->version, memory_order_acquire) == IPC_SHM_VERSION &&
           seg_epoch != 0 &&
           (epoch == 0 || seg_epoch == epoch);
}

/* ── Subscriber segment mapping (open + reconnect share this) ── */

typedef struct {
    int      fd;
    void*    ptr;
    size_t   size;
    uint32_t depth;
    uint64_t epoch;
} IpcSegMap;

/* Map and validate the currently-named segment. Fail-closed on
 * foreign/old-format/not-ready/dead-owner/closed segments. */
static bool ipc_map_subscriber_segment(const char* shm_name, IpcSegMap* out) {
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    int fd = flow_pal_shared_memory_open(shm_name, O_RDWR, 0600);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(ShmHeader)) {
        close(fd); return false;
    }
    size_t actual = (size_t)st.st_size;
    if (actual > IPC_MAX_SEGMENT_BYTES) { close(fd); return false; }
    size_t slots_size = actual - sizeof(ShmHeader);
    if (slots_size == 0 || slots_size % sizeof(ShmSlot) != 0 ||
        slots_size / sizeof(ShmSlot) > IPC_CHANNEL_MAX_QUEUE_DEPTH) {
        close(fd); return false;
    }
    void* ptr = flow_pal_shared_memory_map(fd, actual);
    if (ptr == MAP_FAILED) { close(fd); return false; }
    ShmHeader* hdr = (ShmHeader*)ptr;
    /* Acquire-load ready first: publisher release-stored it after
     * writing every identity field, so the fields below are not
     * torn even though this read is lock-free (R2 G7). */
    uint32_t depth = (uint32_t)(slots_size / sizeof(ShmSlot));
    bool valid = ipc_header_identity_valid(hdr, 0) &&
                 atomic_load_explicit(&hdr->queue_depth,
                                      memory_order_acquire) == depth &&
                 ipc_owner_alive(
                     atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                     atomic_load_explicit(&hdr->owner_start_ticks,
                                          memory_order_acquire));
    if (!valid) {
        flow_pal_shared_memory_unmap(ptr, actual);
        close(fd);
        return false;
    }
    out->fd = fd;
    out->ptr = ptr;
    out->size = actual;
    out->depth = depth;
    out->epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
    return true;
}

static bool ipc_subscriber_degraded_now_locked(IpcChannel* ch) {
    if (!ch->shm_ptr || ch->shm_ptr == MAP_FAILED) return true;
    ShmHeader* hdr = get_header(ch);
    if (!ipc_header_identity_valid(hdr, ch->epoch)) return true;
    int32_t owner =
        atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
    if (owner <= 0) return true;
    /* Owner liveness reads /proc: throttle to 5 Hz on the hot
     * receive path; epoch/heartbeat checks stay lock-free. */
    uint64_t now = clock_now_monotonic_wall_us();
    if (now - ch->last_owner_check_us >= 200000ULL) {
        ch->last_owner_check_us = now;
        ch->owner_alive_cached = ipc_owner_alive(
            owner, atomic_load_explicit(&hdr->owner_start_ticks,
                                        memory_order_acquire));
    }
    if (!ch->owner_alive_cached) return true;
    uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
    return ipc_heartbeat_stale(hb, now);
}

static void ipc_mark_degraded(IpcChannel* ch, const char* why) {
    if (atomic_exchange_explicit(&ch->degraded, 1, memory_order_acq_rel) == 0 &&
        !ch->degraded_logged) {
        fprintf(stderr, "[ipc_channel] channel '%s' degraded (%s); "
                        "reconnecting to next publisher generation\n",
                ch->channel_name, why);
        ch->degraded_logged = true;
    }
}

/* Caller holds state_mutex. */
static void ipc_cleanup_retired_locked(IpcChannel* ch) {
    if (ch->wait_refs > 0) return;
    for (int i = 0; i < ch->retired_count; i++) {
        if (ch->retired[i].ptr && ch->retired[i].ptr != MAP_FAILED)
            flow_pal_shared_memory_unmap(ch->retired[i].ptr,
                                         ch->retired[i].size);
        if (ch->retired[i].fd >= 0) close(ch->retired[i].fd);
    }
    ch->retired_count = 0;
}

/* Adopt a newer segment generation under the same name. This is
 * the self-heal for publisher restart (R2 H3): an already-open
 * subscriber must not sit on the dead mapping forever silently.
 * Same-epoch healthy clears degraded; same-epoch stale (hung
 * publisher) stays degraded and visible. Throttled to 5 Hz. */
static void ipc_try_reconnect_locked(IpcChannel* ch) {
    uint64_t now = clock_now_monotonic_wall_us();
    if (now - ch->last_reconnect_attempt_us < 200000ULL) return;
    ch->last_reconnect_attempt_us = now;
    IpcSegMap seg;
    if (!ipc_map_subscriber_segment(ch->shm_name, &seg)) return;
    if (seg.epoch == ch->epoch) {
        ShmHeader* hdr = (ShmHeader*)seg.ptr;
        uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        if (!ipc_heartbeat_stale(hb, clock_now_monotonic_wall_us())) {
            atomic_store_explicit(&ch->degraded, 0, memory_order_release);
            atomic_store_explicit(&ch->draining, 0, memory_order_release);
            ch->degraded_logged = false;
        }
        flow_pal_shared_memory_unmap(seg.ptr, seg.size);
        close(seg.fd);
        return;
    }
    /* New generation: swap mapping, reset cursor, drop the old
     * arena binding (epoch-bound, R2 G6) so payload refs from the
     * dead incarnation can never resolve against the new arena. */
    if (ch->wait_refs > 0 && ch->retired_count >= 4) {
        /* Cannot retire the old mapping safely yet; stay degraded
         * and retry after waiters drain (slices are 50ms). */
        flow_pal_shared_memory_unmap(seg.ptr, seg.size);
        close(seg.fd);
        return;
    }
    void* old_ptr = ch->shm_ptr;
    size_t old_size = ch->shm_size;
    int old_fd = ch->shm_fd;
    ch->shm_ptr = seg.ptr;
    ch->shm_size = seg.size;
    ch->shm_fd = seg.fd;
    ch->queue_depth = seg.depth;
    ch->epoch = seg.epoch;
    atomic_store_explicit(&ch->epoch_mirror, seg.epoch,
                          memory_order_release);
    ch->cursor_init = false;
    ch->last_owner_check_us = 0;  /* new owner: recheck liveness */
    if (ch->arena) {
        shm_arena_destroy(ch->arena, false);
        ch->arena = NULL;
    }
    if (ch->wait_refs > 0) {
        ch->retired[ch->retired_count].ptr = old_ptr;
        ch->retired[ch->retired_count].size = old_size;
        ch->retired[ch->retired_count].fd = old_fd;
        ch->retired_count++;
    } else {
        if (old_ptr && old_ptr != MAP_FAILED)
            flow_pal_shared_memory_unmap(old_ptr, old_size);
        if (old_fd >= 0) close(old_fd);
    }
    atomic_fetch_add_explicit(&ch->reconnect_count, 1, memory_order_relaxed);
    atomic_store_explicit(&ch->degraded, 0, memory_order_release);
    atomic_store_explicit(&ch->draining, 0, memory_order_release);
    ch->degraded_logged = false;
    fprintf(stderr, "[ipc_channel] channel '%s' reconnected to new "
                    "publisher generation\n", ch->channel_name);
}

/* ── Open ─────────────────────────────────────────────── */

static IpcChannel* ipc_open_fail(IpcChannel* ch, int lock_fd, bool unlink_seg) {
    if (ch->arena) shm_arena_destroy(ch->arena, false);
    if (ch->shm_ptr && ch->shm_ptr != MAP_FAILED)
        flow_pal_shared_memory_unmap(ch->shm_ptr, ch->shm_size);
    if (ch->shm_fd >= 0) close(ch->shm_fd);
    if (unlink_seg) flow_pal_shared_memory_unlink(ch->shm_name);
    if (lock_fd >= 0) close(lock_fd);  /* releases flock */
    if (ch->state_cond_init) pthread_cond_destroy(&ch->state_cond);
    if (ch->state_mutex_init) pthread_mutex_destroy(&ch->state_mutex);
    free(ch);
    return NULL;
}

IpcChannel* ipc_channel_open(const char* channel_name, IpcRole role,
                              uint32_t queue_depth) {
    if (!ipc_name_depth_valid(channel_name, queue_depth)) {
        errno = EINVAL;
        return NULL;
    }
    if (!flow_pal_has_capability(FLOW_PAL_CAP_SHARED_MEMORY_IPC)) {
        errno = ENOTSUP;
        return NULL;
    }

    IpcChannel* ch = (IpcChannel*)calloc(1, sizeof(IpcChannel));
    if (!ch) return NULL;
    if (pthread_mutex_init(&ch->state_mutex, NULL) != 0) {
        free(ch);
        return NULL;
    }
    ch->state_mutex_init = true;
    if (pthread_cond_init(&ch->state_cond, NULL) != 0) {
        pthread_mutex_destroy(&ch->state_mutex);
        free(ch);
        return NULL;
    }
    ch->state_cond_init = true;

    ch->role        = role;
    ch->queue_depth = queue_depth;
    ch->shm_fd      = -1;
    atomic_store_explicit(&ch->ref_count, 1, memory_order_relaxed);
    snprintf(ch->channel_name, sizeof(ch->channel_name), "%s", channel_name);
    snprintf(ch->shm_name, sizeof(ch->shm_name), "/%s_shm", channel_name);
    snprintf(ch->arena_name, sizeof(ch->arena_name), "flow_ipc_arena_%s", channel_name);
    ch->shm_size = shm_total_size(queue_depth);
    if (ch->shm_size == 0) { errno = EINVAL; return ipc_open_fail(ch, -1, false); }

    if (role == IPC_ROLE_PUBLISHER) {
        /* Serialize publisher creation per channel with an flock:
         * check-live + unlink + O_EXCL create + ready must be one
         * critical section, otherwise two racing publishers can
         * unlink each other's fresh segment (split-brain).
         * Fail-closed (R3 M3): if the lock file cannot be opened,
         * owned, chmodded or flocked, refuse to create the
         * segment at all — proceeding unlocked reopens the
         * split-brain race this lock exists to close. */
        char safe_name[128];
        snprintf(safe_name, sizeof(safe_name), "%s", channel_name);
        for (char* q = safe_name; *q; q++) {
            char c = *q;
            bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-';
            if (!ok) *q = '_';
        }
        char lock_path[224];
        snprintf(lock_path, sizeof(lock_path), "/dev/shm/flowipc_%s_pub.lock",
                 safe_name);
        int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
        if (lock_fd < 0) {
            fprintf(stderr, "[ipc_channel] channel '%s': publisher lock "
                            "open failed (%s); refusing unlocked create\n",
                    channel_name, strerror(errno));
            return ipc_open_fail(ch, -1, false);
        }
        struct stat lst;
        if (fstat(lock_fd, &lst) != 0 || lst.st_uid != getuid() ||
            !S_ISREG(lst.st_mode) || fchmod(lock_fd, 0600) != 0) {
            /* Squatted by another uid / not a regular file: in
             * sticky /dev/shm we cannot remove it. Refuse
             * explicitly (availability boundary, R4 G2) instead
             * of proceeding unlocked or hanging. */
            fprintf(stderr, "[ipc_channel] channel '%s': publisher lock "
                            "not ownable (%s); refusing\n",
                    channel_name, strerror(errno));
            return ipc_open_fail(ch, lock_fd, false);
        }
        /* Bounded flock (R4 G2): a held lock (hung creator or
         * squatter) refuses creation after the bound, never
         * hangs the publisher open forever. */
        bool flocked = false;
        for (int waited = 0; waited <= IPC_PUBLISHER_LOCK_TIMEOUT_MS;
             waited += 10) {
            if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
                flocked = true;
                break;
            }
            if (errno != EWOULDBLOCK) break;
            usleep(10000);
        }
        if (!flocked) {
            fprintf(stderr, "[ipc_channel] channel '%s': publisher lock "
                            "held >%dms; refusing unlocked create\n",
                    channel_name, IPC_PUBLISHER_LOCK_TIMEOUT_MS);
            return ipc_open_fail(ch, lock_fd, false);
        }
        uint64_t created_us = clock_now_monotonic_wall_us();
        uint64_t epoch = ipc_make_epoch(created_us);

        /* Single-publisher invariant: if a valid segment with a
         * live owner already exists under this name, refuse
         * explicitly instead of unlinking it into split-brain. */
        IpcSegMap existing;
        if (ipc_map_subscriber_segment(ch->shm_name, &existing)) {
            fprintf(stderr, "[ipc_channel] channel '%s' already has a live "
                            "publisher; refusing second publisher\n", channel_name);
            flow_pal_shared_memory_unmap(existing.ptr, existing.size);
            close(existing.fd);
            errno = EEXIST;
            return ipc_open_fail(ch, lock_fd, false);
        }

        /* Replace stale/foreign/closed segment. O_EXCL after the
         * unlink makes a simultaneous second publisher lose the
         * race explicitly instead of both initializing. */
        flow_pal_shared_memory_unlink(ch->shm_name);
        ch->shm_fd = flow_pal_shared_memory_open(
            ch->shm_name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (ch->shm_fd < 0) return ipc_open_fail(ch, lock_fd, false);
        if (fchmod(ch->shm_fd, 0600) != 0)
            return ipc_open_fail(ch, lock_fd, true);

        if (flow_pal_shared_memory_resize(ch->shm_fd, (off_t)ch->shm_size) != 0)
            return ipc_open_fail(ch, lock_fd, true);
        ch->shm_ptr = flow_pal_shared_memory_map(ch->shm_fd, ch->shm_size);
        if (ch->shm_ptr == MAP_FAILED)
            return ipc_open_fail(ch, lock_fd, true);

        ShmHeader* hdr = get_header(ch);
        memset(ch->shm_ptr, 0, ch->shm_size);
        if (flow_pal_ipc_sync_init(&hdr->mutex, &hdr->cond) != 0)
            return ipc_open_fail(ch, lock_fd, true);

        /* Arena bound to this channel epoch (R2 G6), created
         * before ready is published so subscribers resolving
         * payload refs always find the matching generation.
         * Fail-closed (R3 M3): no arena = no channel, instead of
         * a publisher that silently cannot carry >inline payloads
         * while looking healthy. */
        ch->arena = shm_arena_create_epoch(ch->arena_name, 2u,
                                           SHM_ARENA_DEFAULT_CAPACITY, epoch);
        if (!ch->arena) {
            fprintf(stderr, "[ipc_channel] channel '%s': arena create "
                            "failed; refusing publisher create\n",
                    channel_name);
            return ipc_open_fail(ch, lock_fd, true);
        }

        atomic_store_explicit(&hdr->magic, IPC_SHM_MAGIC, memory_order_relaxed);
        atomic_store_explicit(&hdr->version, IPC_SHM_VERSION, memory_order_relaxed);
        atomic_store_explicit(&hdr->created_us, created_us, memory_order_relaxed);
        atomic_store_explicit(&hdr->epoch, epoch, memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_pid, (int32_t)getpid(),
                              memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_start_ticks, ipc_self_start_ticks(),
                              memory_order_relaxed);
        atomic_store_explicit(&hdr->heartbeat_us, created_us, memory_order_relaxed);
        atomic_store_explicit(&hdr->head, 0, memory_order_relaxed);
        atomic_store_explicit(&hdr->queue_depth, queue_depth, memory_order_relaxed);
        /* Publish: fence + release-store ready last. Subscribers
         * acquire-load ready before trusting identity fields. */
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&hdr->ready, 1, memory_order_release);
        ch->epoch = epoch;
        atomic_store_explicit(&ch->epoch_mirror, epoch,
                              memory_order_release);
        close(lock_fd);  /* releases flock */
    } else {
        IpcSegMap seg;
        if (!ipc_map_subscriber_segment(ch->shm_name, &seg))
            return ipc_open_fail(ch, -1, false);
        ch->shm_fd = seg.fd;
        ch->shm_ptr = seg.ptr;
        ch->shm_size = seg.size;
        ch->queue_depth = seg.depth;
        ch->epoch = seg.epoch;
        atomic_store_explicit(&ch->epoch_mirror, seg.epoch,
                              memory_order_release);
    }

    return ch;
}

/* ── Close ────────────────────────────────────────────── */

/* Join the recv thread: timed join + WARN cadence on glibc,
 * unbounded (abandoning it would race unmap/free).
 * Caller does not hold state_mutex. */
static void ipc_join_recv_thread(IpcChannel* ch,
                                 pthread_t thread) {
    /* Main stopper join (R6): timed join + WARN, same
     * cadence as the bystander waits. A hung callback
     * blocks here, not in the close drain loop, so this
     * is the wait that must not be silent. Still
     * unbounded: abandoning the thread would race
     * unmap/free. Non-glibc POSIX has no timed join, so
     * no periodic WARN there, but the join result is
     * still checked (R8, below). */
#if defined(__GLIBC__)
    {
        IpcWaitWarn join_warn;
        ipc_wait_warn_init(&join_warn);
        for (;;) {
            struct timespec deadline;
            /* pthread_timedjoin_np abstime is CLOCK_REALTIME
             * (R7 fix: R6 passed a MONOTONIC deadline, i.e.
             * an abstime in the past -- every slice returned
             * ETIMEDOUT immediately and the join busy-spun
             * until the thread exited; the due-gated WARN
             * masked it). */
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 5;
            int rc = pthread_timedjoin_np(thread, NULL, &deadline);
            if (rc == 0) break;
            if (rc != ETIMEDOUT) {
                /* Join-failure parity with Windows (R8),
                 * claim narrowed (R9): ESRCH/EINVAL in
                 * general do not prove no live thread (a
                 * detached thread can be alive, EINVAL can
                 * mean a bad abstime), but this code never
                 * detaches the recv thread and builds the
                 * deadline itself, so here they only mean
                 * already joined. Anything else leaves the
                 * thread state unknown: WARN and keep
                 * waiting like WAIT_FAILED, never proceed
                 * to STOPPED/unmap on an unknown thread.
                 * EDEADLK (self-join) is unreachable --
                 * stop/close refuse self-calls up front --
                 * and lands in the same WARN-retry
                 * fail-safe if it ever fires. */
                if (rc == ESRCH || rc == EINVAL) break;
                int jrc = pthread_join(thread, NULL);
                if (jrc == 0 || jrc == ESRCH || jrc == EINVAL)
                    break;
                fprintf(stderr, "[ipc_channel] stop join "
                                "failed (timedjoin rc %d, "
                                "join rc %d, channel '%s'); "
                                "recv thread state unknown, "
                                "still waiting, not "
                                "force-unmapping\n",
                        rc, jrc, ch->channel_name);
                ipc_sleep_ms(5000);  /* WARN each retry: 5s cadence */
                continue;
            }
            uint64_t waited_sec = 0;
            if (ipc_wait_warn_due(&join_warn, &waited_sec))
                fprintf(stderr, "[ipc_channel] stop waiting %llus "
                                "joining recv thread (channel "
                                "'%s'); recv callback may be "
                                "hung\n",
                        (unsigned long long)waited_sec,
                        ch->channel_name);
        }
}
#else
/* No timed join: still check the result (R8 parity).
 * ESRCH/EINVAL here only mean already joined (this code
 * never detaches the recv thread, R9); anything else is
 * unknown state -- WARN and retry, never proceed to
 * STOPPED/unmap on an unknown thread. */
for (;;) {
    int jrc = pthread_join(thread, NULL);
    if (jrc == 0 || jrc == ESRCH || jrc == EINVAL) break;
    fprintf(stderr, "[ipc_channel] stop join failed "
                    "(join rc %d, channel '%s'); recv "
                    "thread state unknown, still waiting, "
                    "not force-unmapping\n",
            jrc, ch->channel_name);
    ipc_sleep_ms(5000);
}
#endif
}

/* Internal stop: joins recv thread outside state_mutex;
 * concurrent stoppers wait for STOPPING -> STOPPED. */
static void ipc_stop_internal(IpcChannel* ch) {
    IpcWaitWarn stop_warn;  /* unbounded wait, but not silent */
    ipc_wait_warn_init(&stop_warn);
    for (;;) {
        ipc_state_lock(ch);
        if (ch->recv_state == IPC_RECV_STOPPED ||
            ch->recv_state == IPC_RECV_FAILED) {
            ipc_state_unlock(ch);
            return;
        }
        if (ch->recv_state == IPC_RECV_STOPPING) {
            /* Sleep on state_cond (broadcast at STOPPED/FAILED
             * publish); the 100ms slice only re-checks the
             * WARN cadence -- no 1ms poll or state-lock
             * contention while a callback is hung (R10). */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++; ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&ch->state_cond,
                                   &ch->state_mutex, &ts);
            ipc_state_unlock(ch);
            uint64_t waited_sec = 0;
            if (ipc_wait_warn_due(&stop_warn, &waited_sec))
                fprintf(stderr, "[ipc_channel] stop waiting %llus for "
                                "concurrent stopper (channel '%s'); "
                                "recv callback may be hung\n",
                        (unsigned long long)waited_sec, ch->channel_name);
            continue;
        }
        if (!ipc_recv_state_transition(&ch->recv_state,
                                       IPC_RECV_STOPPING,
                                       ch->channel_name)) {
            /* Refused (R8): do not join a thread this stopper
             * does not own the STOPPING claim on; loop and
             * re-read the state under the lock. The state
             * was neither STOPPED nor STOPPING above, so a
             * refusal means the axis is outside its three
             * states -- retry on the 5s WARN cadence, not
             * 1ms: the table WARNs on every refusal, and a
             * 1ms loop would flood stderr ~1000 lines/s
             * from inside the fail-safe itself (R9). */
            ipc_state_unlock(ch);
            ipc_sleep_ms(5000);
            continue;
        }
        atomic_store_explicit(&ch->recv_running, 0, memory_order_release);
        pthread_t thread = ch->recv_thread;
        ipc_state_unlock(ch);
        ipc_join_recv_thread(ch, thread);
        /* Publish STOPPED only via the table (R8), but do
         * not retry a refusal forever (R9): if the axis is
         * no longer STOPPING, no other actor can move it
         * back (start needs STOPPED, stop-claim needs
         * RUNNING), so retrying can never succeed -- it
         * would hang stop permanently, WARNing every 5s.
         * Already STOPPED counts as done; any other state
         * is named and the publish is abandoned instead.
         * The thread is already joined either way, so
         * close/unmap stays safe; the axis being wrong is
         * a programming error the WARNs make visible, and
         * hanging forever would not fix it. Unreachable in
         * the current call graph (claim is exclusive,
         * check+transition under the same lock). */
        ipc_state_lock(ch);
        /* Clear joined thread fields like Windows (R10): a
         * stale pthread_t must not linger -- after an
         * abandoned publish a later stop could otherwise
         * re-join it, and a recycled thread id could make
         * that join hit an unrelated thread. */
        memset(&ch->recv_thread, 0, sizeof(ch->recv_thread));
        memset(&ch->recv_thread_id, 0, sizeof(ch->recv_thread_id));
        if (ch->recv_state != IPC_RECV_STOPPED &&
            !ipc_recv_state_transition(&ch->recv_state,
                                       IPC_RECV_STOPPED,
                                       ch->channel_name)) {
            /* Terminal FAILED (R10), same contract as
             * Windows: start fails explicitly, health
             * degraded permanently, never fake-running. */
            fprintf(stderr, "[ipc_channel] stop abandoning "
                            "STOPPED publish: recv_state=%d "
                            "(channel '%s'); recv thread "
                            "already joined, axis FAILED\n",
                    ch->recv_state, ch->channel_name);
            ipc_recv_state_transition(&ch->recv_state,
                                      IPC_RECV_FAILED,
                                      ch->channel_name);
            atomic_store_explicit(&ch->recv_failed, 1,
                                  memory_order_release);
            atomic_store_explicit(&ch->degraded, 1,
                                  memory_order_release);
        }
        pthread_cond_broadcast(&ch->state_cond);
        ipc_state_unlock(ch);
        return;
    }
}

static bool ipc_is_recv_thread(IpcChannel* ch) {
    ipc_state_lock(ch);
    bool self = ch->recv_state == IPC_RECV_RUNNING &&
                pthread_equal(ch->recv_thread_id, pthread_self());
    ipc_state_unlock(ch);
    return self;
}

IpcChannel* ipc_channel_retain(IpcChannel* ch) {
    if (!ch) return NULL;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return NULL;
    int refs = atomic_fetch_add_explicit(&ch->ref_count, 1,
                                         memory_order_acq_rel) + 1;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire) ||
        refs > 1000000) {
        ipc_channel_release(ch);
        return NULL;
    }
    return ch;
}

void ipc_channel_release(IpcChannel* ch) {
    if (!ch) return;
    if (atomic_fetch_sub_explicit(&ch->ref_count, 1,
                                  memory_order_acq_rel) == 1) {
        if (ch->state_cond_init) pthread_cond_destroy(&ch->state_cond);
        if (ch->state_mutex_init) pthread_mutex_destroy(&ch->state_mutex);
        free(ch);
    }
}

void ipc_channel_close(IpcChannel* ch) {
    if (!ch) return;
    if (ipc_is_recv_thread(ch) ||
        ipc_delivery_in_stack((const void*)ch)) {
        fprintf(stderr, "[ipc_channel] close from recv callback "
                        "refused (would self-join)\n");
        return;
    }
    if (atomic_exchange_explicit(&ch->closing, 1,
                                 memory_order_acq_rel) != 0)
        return;  /* second close while closing: no-op */
    ipc_stop_internal(ch);
    /* Drain in-flight ops (R4 G1): a publish preparing an arena
     * payload outside state_mutex is counted here, so arena
     * destroy/unmap below can never race it. Ops that arrive
     * after the closing transition fail explicitly. */
    IpcWaitWarn drain_warn;  /* unbounded wait, but not silent */
    ipc_wait_warn_init(&drain_warn);
    while (atomic_load_explicit(&ch->in_flight, memory_order_acquire) > 0) {
        ipc_state_lock(ch);
        if (atomic_load_explicit(&ch->in_flight,
                                 memory_order_acquire) > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++; ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&ch->state_cond,
                                   &ch->state_mutex, &ts);
        }
        ipc_state_unlock(ch);
        uint64_t waited_sec = 0;
        if (ipc_wait_warn_due(&drain_warn, &waited_sec))
            fprintf(stderr, "[ipc_channel] close draining %llus: %d "
                            "in-flight op(s) still running (channel "
                            "'%s'); waiting, not force-unmapping\n",
                    (unsigned long long)waited_sec,
                    atomic_load_explicit(&ch->in_flight,
                                         memory_order_acquire),
                    ch->channel_name);
    }

    ipc_state_lock(ch);
    /* Publisher explicitly marks the segment closed before unmapping:
     * new subscribers are rejected (owner cleared) instead of
     * replaying residual messages as live data. Subscribers that
     * already mapped the segment keep a valid mapping and may drain
     * still-fresh messages; the freshness gate bounds that drain.
     * Segment lock is bounded: on timeout the mark is still made
     * lock-free (atomics) so close itself cannot hang. */
    if (ch->role == IPC_ROLE_PUBLISHER && ch->shm_ptr &&
        ch->shm_ptr != MAP_FAILED) {
        ShmHeader* hdr = get_header(ch);
        bool locked = ipc_lock(hdr) == ERR_OK;
        if (atomic_load_explicit(&hdr->epoch, memory_order_acquire) ==
            ch->epoch) {
            atomic_store_explicit(&hdr->owner_pid, 0, memory_order_release);
            atomic_store_explicit(&hdr->heartbeat_us, 0,
                                  memory_order_release);
            if (locked) pthread_cond_broadcast(&hdr->cond);
        }
        if (locked) pthread_mutex_unlock(&hdr->mutex);
    }

    if (ch->shm_ptr && ch->shm_ptr != MAP_FAILED)
        flow_pal_shared_memory_unmap(ch->shm_ptr, ch->shm_size);
    ch->shm_ptr = NULL;
    if (ch->shm_fd >= 0)
        close(ch->shm_fd);
    ch->shm_fd = -1;
    if (ch->arena) {
        shm_arena_destroy(ch->arena, false);
        ch->arena = NULL;
    }
    ipc_cleanup_retired_locked(ch);
    ipc_state_unlock(ch);

    /* Do NOT unlink the shared memory here, and do NOT destroy the
     * process-shared mutex/cond: subscribers may still have the region
     * mapped and may still be waiting on the condvar. Cleanup of stale
     * names is performed by the next publisher open.
     * Release the open reference; retained references keep the
     * tombstone struct alive for explicit-failure semantics. */
    ipc_channel_release(ch);
}

/* ── Publish ──────────────────────────────────────────── */

int ipc_channel_publish(IpcChannel* ch, const char* topic, const char* sender,
                        const void* data, uint32_t size) {
    if (!ch || ch->role != IPC_ROLE_PUBLISHER) return ERR_IO;
    if (!topic || size > MSG_ARENA_MAX_PAYLOAD_SIZE) return ERR_IO;
    /* In-flight for the whole publish including arena prep
     * outside state_mutex (R4 G1): close drains us before
     * destroying the arena/unmapping. */
    if (!ipc_enter_op(ch)) return ERR_IO;

    /* Snapshot the arena under state_mutex, prepare the payload
     * outside every lock, then write the slot under
     * state_mutex + segment mutex (lock order, R3 M1). */
    ipc_state_lock(ch);
    ShmArena* arena = ch->arena;
    ipc_state_unlock(ch);

    ShmPayloadRef arena_ref;
    bool use_arena = false;
    if (data && size > MSG_INLINE_MAX_SIZE) {
        void* arena_ptr = NULL;
        if (!arena || shm_arena_alloc(arena, size, 8u, &arena_ref, &arena_ptr) != 0) {
            ipc_exit_op(ch);
            return ERR_OVERFLOW;
        }
        memcpy(arena_ptr, data, size);
        use_arena = true;
    }

    ipc_state_lock(ch);
    ShmHeader* hdr = get_header(ch);
    if (!hdr || ipc_lock(hdr) != ERR_OK) {
        atomic_store_explicit(&ch->pub_degraded, 1, memory_order_release);
        atomic_fetch_add_explicit(&ch->publish_failure_count, 1,
                                  memory_order_relaxed);
        ipc_state_unlock(ch);
        ipc_exit_op(ch);
        return ERR_IO;
    }
    uint32_t depth = atomic_load_explicit(&hdr->queue_depth,
                                          memory_order_acquire);
    if (depth == 0 || depth > IPC_CHANNEL_MAX_QUEUE_DEPTH ||
        !ipc_header_identity_valid(hdr, ch->epoch)) {
        pthread_mutex_unlock(&hdr->mutex);
        atomic_store_explicit(&ch->pub_degraded, 1, memory_order_release);
        atomic_fetch_add_explicit(&ch->publish_failure_count, 1,
                                  memory_order_relaxed);
        ipc_state_unlock(ch);
        ipc_exit_op(ch);
        return ERR_IO;
    }

    ShmSlot*   arr = get_slot_array(ch);
    uint64_t   idx = atomic_load_explicit(&hdr->head, memory_order_acquire);
    ShmSlot*   slot = &arr[idx % depth];

    memset(&slot->msg, 0, sizeof(slot->msg));
    snprintf(slot->msg.topic, MSG_BUS_MAX_TOPIC_LEN, "%s", topic);
    if (sender) snprintf(slot->msg.sender, MSG_BUS_MAX_SENDER_LEN, "%s", sender);
    slot->msg.type      = MSG_TYPE_PUBLISH;
    slot->msg.data_size = size;

    slot->msg.timestamp_us = clock_now_monotonic_wall_us();
    atomic_store_explicit(&hdr->heartbeat_us, slot->msg.timestamp_us,
                          memory_order_release);

    if (use_arena) {
        slot->msg.payload_kind = MSG_PAYLOAD_SHM_REF;
        slot->msg.shm_ref = arena_ref;
    } else if (data && size > 0) {
        slot->msg.payload_kind = MSG_PAYLOAD_INLINE;
        memcpy(slot->msg.data, data, size);
    } else {
        slot->msg.payload_kind = MSG_PAYLOAD_INLINE;
    }

    slot->seq = idx + 1;      /* stamp before advancing head */
    atomic_store_explicit(&hdr->head, idx + 1, memory_order_release);

    pthread_cond_broadcast(&hdr->cond);
    pthread_mutex_unlock(&hdr->mutex);
    atomic_store_explicit(&ch->pub_degraded, 0, memory_order_release);
    ipc_state_unlock(ch);
    ipc_exit_op(ch);
    return 0;
}

/* ── Subscribe ────────────────────────────────────────── */

int ipc_channel_subscribe(IpcChannel* ch, MessageCallback callback, void* user_data) {
    if (!ch || !callback) return ERR_IO;
    if (!ipc_enter_op(ch)) return ERR_IO;
    ipc_state_lock(ch);
    int rc = ERR_IO;
    if (ch->cb_count < IPC_MAX_CALLBACKS) {
        ch->callbacks[ch->cb_count].cb        = callback;
        ch->callbacks[ch->cb_count].user_data = user_data;
        ch->cb_count++;
        rc = 0;
    }
    ipc_state_unlock(ch);
    ipc_exit_op(ch);
    return rc;
}

/* Snapshot callbacks under state_mutex, invoke outside it. */
static int ipc_snapshot_callbacks(IpcChannel* ch, CbEntry* out) {
    ipc_state_lock(ch);
    int n = ch->cb_count;
    for (int i = 0; i < n; i++) out[i] = ch->callbacks[i];
    ipc_state_unlock(ch);
    return n;
}

/* ── Receive one message ──────────────────────────────── */

/* Try to read a single message at the subscriber's cursor.
 * Returns 0 (filled *out), ERR_IO (caught up/degraded), or 1 =
 * retry immediately (reconnected to a new generation).
 * Caller holds state_mutex for the whole read: the mapping and
 * arena cannot be swapped/unmapped under it (R3 M1). */
static int try_read_one_locked(IpcChannel* ch, Message* out,
                               uint64_t* epoch_out) {
    /* Publisher restart self-heal (R2 H3): dead/closed/hung owner
     * means degraded + reconnect, never silent no-data. Still-
     * fresh messages from the bound generation drain first;
     * reconnect happens when caught up (below). Draining is
     * explicit state: delivering a drained frame must NOT clear
     * degraded (R3 general). */
    bool degraded = ipc_subscriber_degraded_now_locked(ch);
    if (degraded)
        ipc_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
    ShmHeader* hdr = get_header(ch);
    if (!hdr || ipc_lock(hdr) != ERR_OK) {
        ipc_mark_degraded(ch, "segment mutex lock failed/timeout");
        return ERR_IO;
    }
    ShmSlot*   arr = get_slot_array(ch);
    uint32_t   depth = atomic_load_explicit(&hdr->queue_depth,
                                            memory_order_acquire);

    if (depth == 0 || depth != ch->queue_depth ||
        !ipc_header_identity_valid(hdr, ch->epoch)) {
        pthread_mutex_unlock(&hdr->mutex);
        ipc_mark_degraded(ch, "segment generation changed");
        atomic_store_explicit(&ch->draining, 0, memory_order_release);
        ipc_try_reconnect_locked(ch);
        return atomic_load_explicit(&ch->degraded, memory_order_acquire)
                   ? ERR_IO : 1;
    }

    uint64_t now_us = clock_now_monotonic_wall_us();
    for (;;) {
        uint64_t head = atomic_load_explicit(&hdr->head, memory_order_acquire);

        if (!ch->cursor_init) {
            ch->read_cursor = (head > depth) ? head - depth : 0;
            ch->cursor_init = true;
        }
        if (head < ch->read_cursor) {
            ch->read_cursor = head;
        }
        if (head - ch->read_cursor > depth) {
            atomic_fetch_add_explicit(&ch->drop_count,
                (head - depth) - ch->read_cursor, memory_order_relaxed);
            ch->read_cursor = head - depth;
        }

        if (ch->read_cursor >= head) {
            pthread_mutex_unlock(&hdr->mutex);
            atomic_store_explicit(&ch->draining, 0, memory_order_release);
            if (degraded) {
                ipc_try_reconnect_locked(ch);
                if (!atomic_load_explicit(&ch->degraded, memory_order_acquire))
                    return 1;  /* new generation: retry */
            }
            return ERR_IO; /* caught up, nothing new */
        }

        ShmSlot* slot = &arr[ch->read_cursor % depth];
        uint64_t expect_seq = ch->read_cursor + 1;
        ch->read_cursor++;

        /* Sequence stamp, structural shape and freshness are all
         * delivery gates: a slot failing any of them is residual,
         * torn or foreign data. Skip it (counted as dropped) and
         * keep scanning — never hand it to callbacks as new data. */
        if (slot->seq != expect_seq ||
            !ipc_message_shape_valid(&slot->msg) ||
            !ipc_message_is_fresh(slot->msg.timestamp_us, now_us)) {
            atomic_fetch_add_explicit(&ch->drop_count, 1, memory_order_relaxed);
            continue;
        }

        *out = slot->msg;       /* copy payload under the mutex (no torn read) */
        /* Stamp the frame's generation here, under state_mutex
         * with identity just validated (R10). */
        if (epoch_out) *epoch_out = ch->epoch;
        break;
    }
    pthread_mutex_unlock(&hdr->mutex);

    out->_shm_ptr = NULL;
    if (out->payload_kind == MSG_PAYLOAD_SHM_REF) {
        /* Arena must belong to this channel generation (R2 G6):
         * a ref from a dead incarnation never resolves against
         * the new arena, and vice versa. */
        if (ch->arena && shm_arena_epoch(ch->arena) != ch->epoch) {
            shm_arena_destroy(ch->arena, false);
            ch->arena = NULL;
        }
        if (!ch->arena)
            ch->arena = shm_arena_open_epoch(ch->arena_name, ch->epoch);
        out->_shm_ptr = ch->arena
            ? (const uint8_t*)shm_arena_resolve(ch->arena, &out->shm_ref)
            : NULL;
        if (!out->_shm_ptr && out->data_size > 0) {
            atomic_fetch_add_explicit(&ch->drop_count, 1, memory_order_relaxed);
            return ERR_IO;  /* unresolvable ref: counted drop, not fake data */
        }
    }
    if (degraded) {
        atomic_store_explicit(&ch->draining, 1, memory_order_release);
    } else {
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        atomic_store_explicit(&ch->draining, 0, memory_order_release);
        ch->degraded_logged = false;
    }
    return 0;
}

static int try_read_one(IpcChannel* ch, Message* out,
                        uint64_t* epoch_out) {
    if (epoch_out) *epoch_out = 0;
    ipc_state_lock(ch);
    int rc;
    do {
        rc = try_read_one_locked(ch, out, epoch_out);
    } while (rc == 1);
    ipc_state_unlock(ch);
    return rc;
}

/* Compute an absolute deadline `IPC_RECV_WAIT_MS` in the future, using the
 * same clock the process-shared condvar was configured with. */
static void compute_wait_deadline(struct timespec* ts) {
#if FLOW_PAL_HAS_MONOTONIC_COND_CLOCK
    uint64_t deadline_us = clock_now_monotonic_wall_us() +
                           (uint64_t)IPC_RECV_WAIT_MS * 1000ULL;
#else
    uint64_t deadline_us = clock_now_realtime_us() +
                           (uint64_t)IPC_RECV_WAIT_MS * 1000ULL;
#endif
    ts->tv_sec = (time_t)(deadline_us / 1000000ULL);
    ts->tv_nsec = (long)((deadline_us % 1000000ULL) * 1000ULL);
}

/* Block (bounded by IPC_RECV_WAIT_MS) until the publisher signals
 * new data, WITHOUT holding state_mutex (R4): the wait slice used
 * to hold state for 50ms, starving bounded health into false
 * degraded snapshots under load. Safety against reconnect/close
 * unmapping the segment under the waiter comes from wait_refs +
 * retired mappings (reconnect) and in-flight drain (close). */
static void wait_for_data(IpcChannel* ch) {
    ipc_state_lock(ch);
    ShmHeader* hdr = (ch->shm_ptr && ch->shm_ptr != MAP_FAILED)
                         ? get_header(ch) : NULL;
    uint64_t epoch = ch->epoch;
    bool cursor_init = ch->cursor_init;
    uint64_t cursor = ch->read_cursor;
    if (!hdr) {
        ipc_state_unlock(ch);
        usleep(10000);
        return;
    }
    ch->wait_refs++;
    ipc_state_unlock(ch);

    bool lock_failed = false;
    if (ipc_lock(hdr) != ERR_OK) {
        lock_failed = true;
    } else {
        uint64_t head = atomic_load_explicit(&hdr->head,
                                             memory_order_acquire);
        bool have_data = ipc_header_identity_valid(hdr, epoch) &&
                         cursor_init && cursor != head;
        if (!have_data && ipc_header_identity_valid(hdr, epoch)) {
            struct timespec ts;
            compute_wait_deadline(&ts);
            int rc = pthread_cond_timedwait(&hdr->cond, &hdr->mutex, &ts);
            if (rc == EOWNERDEAD) {
                /* Robust mutex: we now own it; mark consistent
                 * before unlocking or every later lock returns
                 * ENOTRECOVERABLE and the channel never recovers
                 * from a hung-then-killed lock holder. */
                pthread_mutex_consistent(&hdr->mutex);
            } else if (rc != 0 && rc != ETIMEDOUT) {
                fprintf(stderr, "[ipc_channel] pthread_cond_timedwait "
                                "unexpected error: %d (%s)\n",
                        rc, strerror(rc));
            }
        }
        pthread_mutex_unlock(&hdr->mutex);
    }

    ipc_state_lock(ch);
    if (lock_failed)
        ipc_mark_degraded(ch, "segment mutex lock failed/timeout");
    ch->wait_refs--;
    ipc_cleanup_retired_locked(ch);
    ipc_state_unlock(ch);
    if (lock_failed) usleep(10000);
}

int ipc_channel_recv_once(IpcChannel* ch, uint32_t timeout_ms) {
    if (!ch || ch->role != IPC_ROLE_SUBSCRIBER) return ERR_IO;

    Message msg;
    uint64_t deadline_us = clock_now_monotonic_wall_us() +
                           (uint64_t)timeout_ms * 1000ULL;

    for (;;) {
        /* In-flight covers the read AND the callback batch
         * (R11): close drains a read-but-not-yet-delivered
         * frame instead of returning while it is still
         * heading into callback user_data the closer may
         * free (dashboard_bridge subscriber_close). A hung
         * callback therefore delays close, with the drain
         * WARN cadence naming it -- same as the recv-thread
         * path, where stop joins the thread. Self-close/
         * stop from the callback is refused via the TLS
         * delivery stamp, so this cannot self-deadlock. */
        if (!ipc_enter_op(ch)) return ERR_IO;
        uint64_t frame_epoch = 0;
        int got = try_read_one(ch, &msg, &frame_epoch) == 0;
        CbEntry cbs[IPC_MAX_CALLBACKS];
        int n = got ? ipc_snapshot_callbacks(ch, cbs) : 0;
        if (got) {
            IpcDeliveryStamp stamp;
            ipc_delivery_stamp_push(&stamp, ch, frame_epoch);
            for (int i = 0; i < n; i++)
                cbs[i].cb(&msg, cbs[i].user_data);
            ipc_delivery_stamp_pop(&stamp);
            ipc_exit_op(ch);
            return 0;
        }
        ipc_exit_op(ch);
        if (timeout_ms != 0 &&
            clock_now_monotonic_wall_us() >= deadline_us) return ERR_IO;
        if (!ipc_enter_op(ch)) return ERR_IO;
        wait_for_data(ch);
        ipc_exit_op(ch);
    }
}

/* ── Background receive thread ────────────────────────── */

static void* recv_thread_fn(void* arg) {
    IpcChannel* ch = (IpcChannel*)arg;
    Message msg;
    while (atomic_load_explicit(&ch->recv_running, memory_order_acquire)) {
        int drained = 0;
        uint64_t frame_epoch = 0;
        while (atomic_load_explicit(&ch->recv_running, memory_order_acquire) &&
               try_read_one(ch, &msg, &frame_epoch) == 0) {
            CbEntry cbs[IPC_MAX_CALLBACKS];
            int n = ipc_snapshot_callbacks(ch, cbs);
            IpcDeliveryStamp stamp;
            ipc_delivery_stamp_push(&stamp, ch, frame_epoch);
            for (int i = 0; i < n; i++)
                cbs[i].cb(&msg, cbs[i].user_data);
            ipc_delivery_stamp_pop(&stamp);
            drained = 1;
        }
        if (!drained &&
            atomic_load_explicit(&ch->recv_running, memory_order_acquire)) {
            ipc_state_lock(ch);
            if (ipc_subscriber_degraded_now_locked(ch)) {
                ipc_mark_degraded(ch,
                    "publisher dead/closed/heartbeat timeout");
                ipc_try_reconnect_locked(ch);
            }
            ipc_state_unlock(ch);
            wait_for_data(ch);
        }
    }
    return NULL;
}

int ipc_channel_start(IpcChannel* ch) {
    if (!ch) return ERR_IO;
    if (!ipc_enter_op(ch)) return ERR_IO;
    ipc_state_lock(ch);
    int rc = 0;
    if (atomic_load_explicit(&ch->closing, memory_order_acquire)) {
        rc = ERR_IO;  /* close won the race: never start (R7) */
    } else if (ch->recv_state == IPC_RECV_RUNNING) {
        /* already running: idempotent */
    } else if (ch->recv_state == IPC_RECV_STOPPING) {
        rc = ERR_IO;  /* stopping: busy, retry (no double-start) */
    } else if (ch->recv_state == IPC_RECV_FAILED) {
        rc = ERR_IO;  /* terminal axis failure (R10): explicit */
    } else {
        atomic_store_explicit(&ch->recv_running, 1, memory_order_release);
        /* Create under state_mutex so recv_state/handle are
         * published atomically w.r.t. stop; the new thread's
         * first read simply waits for the lock. */
        int ret = pthread_create(&ch->recv_thread, NULL, recv_thread_fn, ch);
        if (ret != 0) {
            atomic_store_explicit(&ch->recv_running, 0,
                                  memory_order_release);
            rc = ERR_IO;
        } else {
            ch->recv_thread_id = ch->recv_thread;
            if (!ipc_recv_state_transition(&ch->recv_state,
                                           IPC_RECV_RUNNING,
                                           ch->channel_name)) {
                /* Refused (R8): never report start success with
                 * the axis not RUNNING (stop would no-op and
                 * close could unmap under a live thread). Shut
                 * the just-created thread down and fail. */
                atomic_store_explicit(&ch->recv_running, 0,
                                      memory_order_release);
                pthread_t created = ch->recv_thread;
                ipc_state_unlock(ch);
                ipc_join_recv_thread(ch, created);
                ipc_state_lock(ch);
                /* Clear the joined thread's fields like the
                 * Windows path (R9): a stale pthread_t/id
                 * must not linger for the next start or a
                 * self-call check to trip over. */
                memset(&ch->recv_thread, 0, sizeof(ch->recv_thread));
                memset(&ch->recv_thread_id, 0,
                       sizeof(ch->recv_thread_id));
                rc = ERR_IO;
            }
        }
    }
    ipc_state_unlock(ch);
    ipc_exit_op(ch);
    return rc;
}

void ipc_channel_stop(IpcChannel* ch) {
    if (!ch) return;
    if (ipc_is_recv_thread(ch) ||
        ipc_delivery_in_stack((const void*)ch)) {
        fprintf(stderr, "[ipc_channel] stop from recv callback "
                        "refused (would self-join)\n");
        return;
    }
    if (!ipc_enter_op(ch)) return;  /* closing: close stops it */
    ipc_stop_internal(ch);
    ipc_exit_op(ch);
}

/* ── Drop-count / health telemetry ────────────────────── */

uint64_t ipc_channel_get_epoch(IpcChannel* ch) {
    if (!ch) return 0;
    /* Inside a delivery callback: the frame's stamped epoch
     * (R10), even if a concurrent close has begun -- the
     * frame was read from that generation. */
    uint64_t stamped_epoch = 0;
    if (ipc_delivery_epoch_for((const void*)ch, &stamped_epoch))
        return stamped_epoch;
    /* Outside delivery: closing reports 0 like the other
     * getters (R10); a retained tombstone must not keep
     * reporting its last generation as if still bound.
     * The caller must hold a reference (retain) or otherwise
     * guarantee the handle outlives this call -- a borrowed
     * pointer racing close is use-after-free, per the header
     * lifecycle contract. */
    if (atomic_load_explicit(&ch->closing, memory_order_acquire))
        return 0;
    return atomic_load_explicit(&ch->epoch_mirror,
                                memory_order_acquire);
}

uint64_t ipc_channel_get_drop_count(IpcChannel* ch) {
    if (!ch || !ipc_enter_op(ch)) return 0;
    uint64_t v = atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    ipc_exit_op(ch);
    return v;
}

void ipc_channel_reset_drop_count(IpcChannel* ch) {
    if (!ch || !ipc_enter_op(ch)) return;
    atomic_store_explicit(&ch->drop_count, 0, memory_order_relaxed);
    ipc_exit_op(ch);
}

/* Degraded snapshot without touching the segment: closing, or
 * state_mutex not acquired within the health bound. */
static void ipc_health_fallback(IpcChannel* ch, IpcChannelHealth* out) {
    memset(out, 0, sizeof(*out));
    out->degraded = true;
    out->drop_count =
        atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    out->reconnect_count =
        atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = atomic_load_explicit(&ch->epoch_mirror,
                                      memory_order_acquire);
    out->heartbeat_age_sec = 1e9;
    out->publish_failure_count = atomic_load_explicit(
        &ch->publish_failure_count, memory_order_relaxed);
}

int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out) {
    if (!ch || !out) return ERR_IO;
    if (!ipc_enter_op(ch)) {
        ipc_health_fallback(ch, out);
        return ERR_OK;
    }
    /* Bounded (R4 H2): if a hung segment-lock holder or a recv
     * wait slice keeps state_mutex past the health bound, report
     * degraded from atomics instead of joining the hang. */
    if (!ipc_state_trylock_bounded(ch, IPC_CHANNEL_HEALTH_MAX_WAIT_MS)) {
        ipc_health_fallback(ch, out);
        ipc_exit_op(ch);
        return ERR_OK;
    }
    memset(out, 0, sizeof(*out));
    ShmHeader* hdr = (ch->shm_ptr && ch->shm_ptr != MAP_FAILED)
                         ? get_header(ch) : NULL;
    out->heartbeat_age_sec = 1e9;
    if (ch->role == IPC_ROLE_SUBSCRIBER) {
        out->degraded =
            atomic_load_explicit(&ch->degraded, memory_order_acquire) != 0 ||
            atomic_load_explicit(&ch->recv_failed,
                                 memory_order_acquire) != 0 ||
            ipc_subscriber_degraded_now_locked(ch);
        if (out->degraded && hdr) {
            /* Dynamic draining (no one-frame lag): pending frames
             * between cursor and head, peeked lock-free. */
            uint64_t head = atomic_load_explicit(&hdr->head,
                                                 memory_order_acquire);
            out->draining = ch->cursor_init ? (ch->read_cursor < head)
                                            : (head > 0);
        }
    } else {
        /* Publisher health (R4 G3): segment taken over / closed
         * marker / identity broken / last publish failed. Idle
         * heartbeat alone is not degraded. */
        bool identity_ok = hdr && ipc_header_identity_valid(hdr, ch->epoch) &&
            atomic_load_explicit(&hdr->owner_pid, memory_order_acquire) ==
                (int32_t)getpid();
        out->degraded = !identity_ok ||
            atomic_load_explicit(&ch->pub_degraded, memory_order_acquire) != 0;
    }
    if (!out->degraded && hdr) {
        /* Segment-lock probe (R4 H2): health itself must report
         * degraded when an external hung process holds the segment
         * mutex, not only after the receive path marks it. Short
         * bound inside the health budget; a legit publisher holds
         * the lock only for a slot copy. */
        if (ipc_lock_timeout(hdr, 20) == ERR_OK)
            pthread_mutex_unlock(&hdr->mutex);
        else
            out->degraded = true;
    }
    out->drop_count =
        atomic_load_explicit(&ch->drop_count, memory_order_relaxed);
    out->reconnect_count =
        atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = ch->epoch;
    out->publish_failure_count = atomic_load_explicit(
        &ch->publish_failure_count, memory_order_relaxed);
    if (hdr) {
        out->owner_pid =
            atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
        uint64_t hb =
            atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        out->heartbeat_age_sec =
            ipc_heartbeat_age_sec(hb, clock_now_monotonic_wall_us());
    }
    ipc_state_unlock(ch);
    ipc_exit_op(ch);
    return ERR_OK;
}

bool ipc_channel_is_degraded(IpcChannel* ch) {
    IpcChannelHealth h;
    return ipc_channel_get_health(ch, &h) == ERR_OK && h.degraded;
}

#endif /* _WIN32 */
