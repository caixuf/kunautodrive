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
    if (heartbeat_us > now_us) return false;  /* small clock skew */
    return now_us - heartbeat_us > IPC_OWNER_HEARTBEAT_TIMEOUT_US;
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

typedef struct {
    uint32_t magic;
    uint32_t version;
    _Atomic uint64_t epoch;
    _Atomic int32_t  owner_pid;
    uint32_t queue_depth;
    uint64_t created_us;
    _Atomic uint64_t heartbeat_us;
    uint64_t head;
    uint64_t owner_start_ticks;  /* process creation FILETIME, anti pid-reuse */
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
    char channel_name[64];
    char map_name[96];
    char mutex_name[96];
    char event_name[96];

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
    volatile LONG recv_running;

    _Atomic uint64_t drop_count;
    _Atomic uint64_t reconnect_count;
    _Atomic int degraded;
    uint64_t last_reconnect_attempt_us;
    uint64_t last_owner_check_us;
    bool owner_alive_cached;
    bool degraded_logged;
};

static WinShmHeader* win_get_header(IpcChannel* ch) {
    return (WinShmHeader*)ch->shm_ptr;
}

static WinShmSlot* win_get_slots(IpcChannel* ch) {
    return (WinShmSlot*)((char*)ch->shm_ptr + sizeof(WinShmHeader));
}

static size_t win_shm_total_size(uint32_t depth) {
    return sizeof(WinShmHeader) + (size_t)depth * sizeof(WinShmSlot);
}

static bool win_mutex_wait_ok(DWORD wait_result) {
    return wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED;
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
static bool win_subscriber_degraded_now(IpcChannel* ch) {
    WinShmHeader* hdr = win_get_header(ch);
    if (!hdr) return true;
    if (atomic_load_explicit(&hdr->ready, memory_order_acquire) != 1 ||
        hdr->magic != IPC_SHM_MAGIC || hdr->version != IPC_SHM_VERSION ||
        atomic_load_explicit(&hdr->epoch, memory_order_acquire) != ch->epoch)
        return true;
    int32_t owner = atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
    if (owner <= 0) return true;
    uint64_t now = win_now_us();
    if (now - ch->last_owner_check_us >= 200000ULL) {
        ch->last_owner_check_us = now;
        ch->owner_alive_cached = win_owner_alive(owner, hdr->owner_start_ticks);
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

/* Re-open the named mapping and adopt a newer segment generation.
 * Same-epoch + healthy clears degraded; same-epoch + stale stays
 * degraded (hung publisher, visible). Throttled by the caller. */
static void win_try_reconnect(IpcChannel* ch) {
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
    void* ptr = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, ch->shm_size);
    if (!ptr) {
        CloseHandle(evt); CloseHandle(mtx); CloseHandle(map);
        return;
    }
    WinShmHeader* hdr = (WinShmHeader*)ptr;
    bool adopt = false, healthy_same = false;
    uint64_t new_epoch = 0;
    if (win_mutex_wait_ok(WaitForSingleObject(mtx, 1000))) {
        new_epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
        int32_t owner = atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
        uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        bool valid = atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1 &&
                     hdr->magic == IPC_SHM_MAGIC &&
                     hdr->version == IPC_SHM_VERSION && new_epoch != 0 &&
                     hdr->queue_depth == ch->queue_depth &&
                     win_owner_alive(owner, hdr->owner_start_ticks);
        if (valid && new_epoch != ch->epoch) adopt = true;
        if (valid && new_epoch == ch->epoch &&
            !ipc_heartbeat_stale(hb, win_now_us())) healthy_same = true;
        ReleaseMutex(mtx);
    }
    if (adopt) {
        UnmapViewOfFile(ch->shm_ptr);
        CloseHandle(ch->event_handle);
        CloseHandle(ch->mutex_handle);
        CloseHandle(ch->map_handle);
        ch->shm_ptr = ptr;
        ch->map_handle = map;
        ch->mutex_handle = mtx;
        ch->event_handle = evt;
        ch->epoch = new_epoch;
        ch->cursor_init = false;
        ch->last_owner_check_us = 0;  /* new owner: recheck liveness */
        atomic_fetch_add_explicit(&ch->reconnect_count, 1, memory_order_relaxed);
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        ch->degraded_logged = false;
        fprintf(stderr, "[ipc_channel] channel '%s' reconnected to new "
                        "publisher generation\n", ch->channel_name);
        return;
    }
    if (healthy_same) {
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        ch->degraded_logged = false;
    }
    UnmapViewOfFile(ptr);
    CloseHandle(evt); CloseHandle(mtx); CloseHandle(map);
}

static int win_try_read_one(IpcChannel* ch, Message* out) {
    if (!ch || !out) return ERR_IO;
    /* Drain still-fresh messages from the bound generation first;
     * reconnect happens when caught up (below), so a publisher
     * that died right after publishing does not lose its last
     * fresh frames. */
    bool degraded = win_subscriber_degraded_now(ch);
    if (degraded)
        win_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
    WinShmHeader* hdr = win_get_header(ch);
    if (!win_mutex_wait_ok(WaitForSingleObject(ch->mutex_handle, INFINITE))) return ERR_IO;

    /* 段身份/代际与打开时不一致：残留段被换代或外来写入，不投递。 */
    if (hdr->magic != IPC_SHM_MAGIC || hdr->version != IPC_SHM_VERSION ||
        atomic_load_explicit(&hdr->epoch, memory_order_acquire) != ch->epoch ||
        hdr->queue_depth == 0) {
        ReleaseMutex(ch->mutex_handle);
        win_mark_degraded(ch, "segment generation changed");
        return ERR_IO;
    }

    uint32_t depth = hdr->queue_depth;
    WinShmSlot* slots = win_get_slots(ch);
    uint64_t now_us = win_now_us();

    for (;;) {
        uint64_t head = hdr->head;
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
            if (degraded) {
                win_try_reconnect(ch);
                if (!atomic_load_explicit(&ch->degraded, memory_order_acquire))
                    return win_try_read_one(ch, out);  /* new generation */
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
        ReleaseMutex(ch->mutex_handle);
        atomic_store_explicit(&ch->degraded, 0, memory_order_release);
        ch->degraded_logged = false;
        return ERR_OK;
    }
}

static unsigned __stdcall win_recv_thread_fn(void* arg) {
    IpcChannel* ch = (IpcChannel*)arg;
    while (InterlockedCompareExchange(&ch->recv_running, 0, 0) != 0) {
        Message msg;
        int delivered = 0;
        while (win_try_read_one(ch, &msg) == ERR_OK) {
            delivered = 1;
            for (int i = 0; i < ch->cb_count; i++) {
                if (ch->callbacks[i]) ch->callbacks[i](&msg, ch->callback_data[i]);
            }
        }
        if (delivered) continue;
        if (win_subscriber_degraded_now(ch)) {
            win_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
            win_try_reconnect(ch);
        }
        (void)WaitForSingleObject(ch->event_handle, 50);
    }
    return 0;
}

IpcChannel* ipc_channel_open(const char* channel_name, IpcRole role,
                              uint32_t queue_depth) {
    if (!channel_name || queue_depth == 0) return NULL;

    IpcChannel* ch = (IpcChannel*)calloc(1, sizeof(IpcChannel));
    if (!ch) return NULL;

    ch->role = role;
    ch->queue_depth = queue_depth;
    win_make_names(ch, channel_name);
    ch->shm_size = win_shm_total_size(queue_depth);

    if (role == IPC_ROLE_PUBLISHER) {
        /* Named mutex/event first: the generation swap below must
         * hold the same mutex subscribers read under, so no mapped
         * subscriber can observe a half-memset segment (R2 H1).
         * POSIX gets this from unlink+recreate (old mapping keeps
         * the old inode); Windows reuses the named mapping in
         * place, so the mutex + epoch check is the equivalent
         * protocol — semantics aligned, mechanism differs. */
        ch->mutex_handle = CreateMutexA(NULL, FALSE, ch->mutex_name);
        if (!ch->mutex_handle) { free(ch); return NULL; }
        ch->event_handle = CreateEventA(NULL, FALSE, FALSE, ch->event_name);
        if (!ch->event_handle) {
            CloseHandle(ch->mutex_handle); free(ch); return NULL;
        }
        ch->map_handle = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                            0, (DWORD)ch->shm_size, ch->map_name);
        if (!ch->map_handle) {
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            free(ch); return NULL;
        }
        bool already_existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        ch->shm_ptr = MapViewOfFile(ch->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, ch->shm_size);
        if (!ch->shm_ptr) {
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle); free(ch); return NULL;
        }
        if (!win_mutex_wait_ok(WaitForSingleObject(ch->mutex_handle, INFINITE))) {
            UnmapViewOfFile(ch->shm_ptr);
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle); free(ch); return NULL;
        }
        WinShmHeader* hdr = win_get_header(ch);
        /* Single-publisher invariant: a live publisher already owns
         * this segment — refuse explicitly instead of split-brain. */
        if (already_existed &&
            atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1 &&
            hdr->magic == IPC_SHM_MAGIC && hdr->version == IPC_SHM_VERSION &&
            win_owner_alive(atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                            hdr->owner_start_ticks)) {
            fprintf(stderr, "[ipc_channel] channel '%s' already has a live "
                            "publisher; refusing second publisher\n", channel_name);
            ReleaseMutex(ch->mutex_handle);
            UnmapViewOfFile(ch->shm_ptr);
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle); free(ch); return NULL;
        }
        /* Generation swap under the named mutex: mapped subscribers
         * block in try_read, then observe the new epoch and go
         * degraded/reconnect instead of reading torn state. */
        memset(ch->shm_ptr, 0, ch->shm_size);
        hdr->magic = IPC_SHM_MAGIC;
        hdr->version = IPC_SHM_VERSION;
        atomic_store_explicit(&hdr->epoch, win_make_epoch(), memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_pid, (int32_t)GetCurrentProcessId(),
                              memory_order_relaxed);
        hdr->owner_start_ticks = win_self_start_ticks();
        hdr->created_us = win_now_us();
        atomic_store_explicit(&hdr->heartbeat_us, hdr->created_us, memory_order_relaxed);
        hdr->head = 0;
        hdr->queue_depth = queue_depth;
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&hdr->ready, 1, memory_order_release);
        ch->epoch = atomic_load_explicit(&hdr->epoch, memory_order_relaxed);
        ReleaseMutex(ch->mutex_handle);
        SetEvent(ch->event_handle);  /* wake subscribers to reconnect */
    } else {
        ch->map_handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ch->map_name);
        if (!ch->map_handle) { free(ch); return NULL; }
        ch->mutex_handle = OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, ch->mutex_name);
        if (!ch->mutex_handle) { CloseHandle(ch->map_handle); free(ch); return NULL; }
        ch->event_handle = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ch->event_name);
        if (!ch->event_handle) {
            CloseHandle(ch->mutex_handle); CloseHandle(ch->map_handle);
            free(ch); return NULL;
        }
        ch->shm_ptr = MapViewOfFile(ch->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, ch->shm_size);
        if (!ch->shm_ptr) {
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle); free(ch); return NULL;
        }
        /* Header validation under the named mutex: never read a
         * segment mid-generation-swap. */
        WinShmHeader* hdr = win_get_header(ch);
        bool valid = false;
        if (win_mutex_wait_ok(WaitForSingleObject(ch->mutex_handle, INFINITE))) {
            valid = atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1 &&
                    hdr->magic == IPC_SHM_MAGIC && hdr->version == IPC_SHM_VERSION &&
                    atomic_load_explicit(&hdr->epoch, memory_order_acquire) != 0 &&
                    hdr->queue_depth == queue_depth &&
                    win_owner_alive(atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                                    hdr->owner_start_ticks);
            if (valid)
                ch->epoch = atomic_load_explicit(&hdr->epoch, memory_order_acquire);
            ReleaseMutex(ch->mutex_handle);
        }
        if (!valid) {
            UnmapViewOfFile(ch->shm_ptr);
            CloseHandle(ch->event_handle); CloseHandle(ch->mutex_handle);
            CloseHandle(ch->map_handle); free(ch); return NULL;
        }
    }
    return ch;
}

void ipc_channel_close(IpcChannel* ch) {
    if (!ch) return;
    ipc_channel_stop(ch);
    if (ch->role == IPC_ROLE_PUBLISHER && ch->shm_ptr && ch->mutex_handle &&
        win_mutex_wait_ok(WaitForSingleObject(ch->mutex_handle, INFINITE))) {
        WinShmHeader* hdr = win_get_header(ch);
        if (atomic_load_explicit(&hdr->epoch, memory_order_acquire) == ch->epoch) {
            atomic_store_explicit(&hdr->owner_pid, 0, memory_order_release);
            atomic_store_explicit(&hdr->heartbeat_us, 0, memory_order_release);
        }
        ReleaseMutex(ch->mutex_handle);
        if (ch->event_handle) SetEvent(ch->event_handle);
    }
    if (ch->shm_ptr) UnmapViewOfFile(ch->shm_ptr);
    if (ch->event_handle) CloseHandle(ch->event_handle);
    if (ch->mutex_handle) CloseHandle(ch->mutex_handle);
    if (ch->map_handle) CloseHandle(ch->map_handle);
    free(ch);
}

int ipc_channel_publish(IpcChannel* ch, const char* topic, const char* sender,
                        const void* data, uint32_t size) {
    if (!ch || ch->role != IPC_ROLE_PUBLISHER) return ERR_IO;
    if (!topic || size > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;
    if (!win_mutex_wait_ok(WaitForSingleObject(ch->mutex_handle, INFINITE)))
        return ERR_IO;
    WinShmHeader* hdr = win_get_header(ch);
    if (!hdr || hdr->queue_depth == 0 || hdr->magic != IPC_SHM_MAGIC ||
        atomic_load_explicit(&hdr->epoch, memory_order_acquire) != ch->epoch) {
        ReleaseMutex(ch->mutex_handle);
        return ERR_IO;
    }
    WinShmSlot* slots = win_get_slots(ch);
    uint64_t idx = hdr->head;
    WinShmSlot* slot = &slots[idx % hdr->queue_depth];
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
    hdr->head = idx + 1;
    ReleaseMutex(ch->mutex_handle);
    SetEvent(ch->event_handle);
    return ERR_OK;
}

int ipc_channel_subscribe(IpcChannel* ch, MessageCallback callback, void* user_data) {
    if (!ch || !callback) return ERR_IO;
    if (ch->cb_count >= 8) return ERR_IO;
    ch->callbacks[ch->cb_count] = callback;
    ch->callback_data[ch->cb_count] = user_data;
    ch->cb_count++;
    return ERR_OK;
}

int ipc_channel_start(IpcChannel* ch) {
    if (!ch) return ERR_IO;
    if (ch->recv_running) return ERR_OK;
    InterlockedExchange(&ch->recv_running, 1);
    uintptr_t h = _beginthreadex(NULL, 0, win_recv_thread_fn, ch, 0, NULL);
    if (!h) {
        InterlockedExchange(&ch->recv_running, 0);
        return ERR_IO;
    }
    ch->recv_thread = (HANDLE)h;
    return ERR_OK;
}

void ipc_channel_stop(IpcChannel* ch) {
    if (!ch || !ch->recv_running) return;
    InterlockedExchange(&ch->recv_running, 0);
    SetEvent(ch->event_handle);
    if (ch->recv_thread) {
        WaitForSingleObject(ch->recv_thread, INFINITE);
        CloseHandle(ch->recv_thread);
        ch->recv_thread = NULL;
    }
}

int ipc_channel_recv_once(IpcChannel* ch, uint32_t timeout_ms) {
    if (!ch) return ERR_IO;
    uint64_t deadline = win_now_us() + (uint64_t)timeout_ms * 1000ULL;
    for (;;) {
        Message msg;
        if (win_try_read_one(ch, &msg) == ERR_OK) {
            for (int i = 0; i < ch->cb_count; i++) {
                if (ch->callbacks[i]) ch->callbacks[i](&msg, ch->callback_data[i]);
            }
            return ERR_OK;
        }
        if (timeout_ms != 0 && win_now_us() >= deadline) return ERR_IO;
        /* Bounded wait so degraded/reconnect is rechecked even when
         * no event fires (publisher crashed without signaling). */
        (void)WaitForSingleObject(ch->event_handle, 50);
    }
}

uint64_t ipc_channel_get_drop_count(IpcChannel* ch) {
    return ch ? atomic_load_explicit(&ch->drop_count, memory_order_relaxed) : 0;
}

void ipc_channel_reset_drop_count(IpcChannel* ch) {
    if (ch) atomic_store_explicit(&ch->drop_count, 0, memory_order_relaxed);
}

int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out) {
    if (!ch || !out) return ERR_IO;
    memset(out, 0, sizeof(*out));
    out->degraded = atomic_load_explicit(&ch->degraded, memory_order_acquire) != 0 ||
                    (ch->role == IPC_ROLE_SUBSCRIBER && win_subscriber_degraded_now(ch));
    out->drop_count = ipc_channel_get_drop_count(ch);
    out->reconnect_count = atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = ch->epoch;
    WinShmHeader* hdr = win_get_header(ch);
    if (hdr) {
        out->owner_pid = atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
        uint64_t hb = atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        uint64_t now = win_now_us();
        out->heartbeat_age_sec = (hb == 0) ? 1e9
            : (hb > now ? 0.0 : (double)(now - hb) / 1000000.0);
    } else {
        out->heartbeat_age_sec = 1e9;
    }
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

/* ── Shared memory header (lives inside the shm region) ─
 * mutex/cond are PTHREAD_PROCESS_SHARED so every process that mmaps this
 * region can lock/wait/broadcast on the *same* underlying primitive — this
 * replaces the old named-semaphore + fixed-interval polling scheme with
 * real event-driven wakeups across process boundaries. */
typedef struct {
    pthread_mutex_t mutex;      /* protects head + slot array */
    pthread_cond_t  cond;       /* broadcast by publisher after each write */
    uint32_t  magic;        /* IPC_SHM_MAGIC */
    uint32_t  version;      /* IPC_SHM_VERSION */
    _Atomic uint64_t epoch;        /* generation id of this publisher incarnation */
    _Atomic int32_t  owner_pid;    /* publisher pid; 0 = explicitly closed */
    uint32_t  queue_depth;  /* capacity (number of slots) */
    uint64_t  created_us;   /* monotonic us at segment creation */
    _Atomic uint64_t heartbeat_us; /* monotonic us of last publish; 0 = closed */
    uint64_t  head;         /* monotonic count of messages ever written */
    uint64_t  owner_start_ticks; /* /proc/<pid>/stat starttime, anti pid-reuse */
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
    char      channel_name[64];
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
    uint64_t  last_reconnect_attempt_us;
    uint64_t  last_owner_check_us;
    bool      owner_alive_cached;
    bool      degraded_logged;

    CbEntry   callbacks[IPC_MAX_CALLBACKS];
    int       cb_count;

    pthread_t recv_thread;
    volatile bool recv_running;   /* read by recv thread + writer; volatile for visibility */

    ShmArena* arena;              /* >4KB payload SHM arena */
    char      arena_name[SHM_ARENA_NAME_MAX];
};

/* ── Helpers ─────────────────────────────────────────── */

static ShmHeader* get_header(IpcChannel* ch) {
    return (ShmHeader*)ch->shm_ptr;
}

static ShmSlot* get_slot_array(IpcChannel* ch) {
    return (ShmSlot*)((uint8_t*)ch->shm_ptr + sizeof(ShmHeader));
}

static size_t shm_total_size(uint32_t depth) {
    return sizeof(ShmHeader) + (size_t)depth * sizeof(ShmSlot);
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

/* Lock with the return value honored (R2 G7): a failed lock
 * (e.g. owner died holding a non-robust mutex) is an error the
 * caller must surface as degraded, never proceed unlocked. */
static int ipc_lock(ShmHeader* hdr) {
    return flow_pal_ipc_mutex_lock(&hdr->mutex) == 0 ? ERR_OK : ERR_IO;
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
    return hdr->magic == IPC_SHM_MAGIC &&
           hdr->version == IPC_SHM_VERSION &&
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
    size_t slots_size = actual - sizeof(ShmHeader);
    if (slots_size == 0 || slots_size % sizeof(ShmSlot) != 0 ||
        slots_size / sizeof(ShmSlot) > UINT32_MAX) {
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
                 hdr->queue_depth == depth &&
                 ipc_owner_alive(
                     atomic_load_explicit(&hdr->owner_pid, memory_order_acquire),
                     hdr->owner_start_ticks);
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

static bool ipc_subscriber_degraded_now(IpcChannel* ch) {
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
        ch->owner_alive_cached = ipc_owner_alive(owner, hdr->owner_start_ticks);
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

/* Adopt a newer segment generation under the same name. This is
 * the self-heal for publisher restart (R2 H3): an already-open
 * subscriber must not sit on the dead mapping forever silently.
 * Same-epoch healthy clears degraded; same-epoch stale (hung
 * publisher) stays degraded and visible. Throttled to 5 Hz. */
static void ipc_try_reconnect(IpcChannel* ch) {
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
            ch->degraded_logged = false;
        }
        flow_pal_shared_memory_unmap(seg.ptr, seg.size);
        close(seg.fd);
        return;
    }
    /* New generation: swap mapping, reset cursor, drop the old
     * arena binding (epoch-bound, R2 G6) so payload refs from the
     * dead incarnation can never resolve against the new arena. */
    void* old_ptr = ch->shm_ptr;
    size_t old_size = ch->shm_size;
    int old_fd = ch->shm_fd;
    ch->shm_ptr = seg.ptr;
    ch->shm_size = seg.size;
    ch->shm_fd = seg.fd;
    ch->queue_depth = seg.depth;
    ch->epoch = seg.epoch;
    ch->cursor_init = false;
    ch->last_owner_check_us = 0;  /* new owner: recheck liveness */
    if (ch->arena) {
        shm_arena_destroy(ch->arena, false);
        ch->arena = NULL;
    }
    if (old_ptr && old_ptr != MAP_FAILED)
        flow_pal_shared_memory_unmap(old_ptr, old_size);
    if (old_fd >= 0) close(old_fd);
    atomic_fetch_add_explicit(&ch->reconnect_count, 1, memory_order_relaxed);
    atomic_store_explicit(&ch->degraded, 0, memory_order_release);
    ch->degraded_logged = false;
    fprintf(stderr, "[ipc_channel] channel '%s' reconnected to new "
                    "publisher generation\n", ch->channel_name);
}

/* ── Open ─────────────────────────────────────────────── */

IpcChannel* ipc_channel_open(const char* channel_name, IpcRole role,
                              uint32_t queue_depth) {
    if (!channel_name || queue_depth == 0) return NULL;
    if (!flow_pal_has_capability(FLOW_PAL_CAP_SHARED_MEMORY_IPC)) {
        errno = ENOTSUP;
        return NULL;
    }

    IpcChannel* ch = (IpcChannel*)calloc(1, sizeof(IpcChannel));
    if (!ch) return NULL;

    ch->role        = role;
    ch->queue_depth = queue_depth;
    ch->shm_fd      = -1;
    snprintf(ch->channel_name, sizeof(ch->channel_name), "%s", channel_name);
    snprintf(ch->shm_name, sizeof(ch->shm_name), "/%s_shm", channel_name);
    snprintf(ch->arena_name, sizeof(ch->arena_name), "flow_ipc_arena_%s", channel_name);
    ch->shm_size = shm_total_size(queue_depth);

    if (role == IPC_ROLE_PUBLISHER) {
        /* Serialize publisher creation per channel with an flock:
         * check-live + unlink + O_EXCL create + ready must be one
         * critical section, otherwise two racing publishers can
         * unlink each other's fresh segment (split-brain). */
        char lock_path[160];
        snprintf(lock_path, sizeof(lock_path), "/dev/shm/flowipc_%s_pub.lock",
                 channel_name);
        for (char* q = lock_path + 20; *q; q++)
            if (*q == '/') *q = '_';
        int lock_fd = open(lock_path, O_CREAT | O_RDWR, 0600);
        if (lock_fd >= 0) flock(lock_fd, LOCK_EX);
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
            if (lock_fd >= 0) close(lock_fd);
            free(ch);
            errno = EEXIST;
            return NULL;
        }

        /* Replace stale/foreign/closed segment. O_EXCL after the
         * unlink makes a simultaneous second publisher lose the
         * race explicitly instead of both initializing. */
        flow_pal_shared_memory_unlink(ch->shm_name);
        ch->shm_fd = flow_pal_shared_memory_open(
            ch->shm_name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (ch->shm_fd < 0) { if (lock_fd >= 0) close(lock_fd); free(ch); return NULL; }

        if (flow_pal_shared_memory_resize(ch->shm_fd, (off_t)ch->shm_size) != 0) {
            close(ch->shm_fd);
            flow_pal_shared_memory_unlink(ch->shm_name);
            if (lock_fd >= 0) close(lock_fd);
            free(ch);
            return NULL;
        }
        ch->shm_ptr = flow_pal_shared_memory_map(ch->shm_fd, ch->shm_size);
        if (ch->shm_ptr == MAP_FAILED) {
            close(ch->shm_fd);
            flow_pal_shared_memory_unlink(ch->shm_name);
            if (lock_fd >= 0) close(lock_fd);
            free(ch);
            return NULL;
        }

        ShmHeader* hdr = get_header(ch);
        memset(ch->shm_ptr, 0, ch->shm_size);
        if (flow_pal_ipc_sync_init(&hdr->mutex, &hdr->cond) != 0) {
            flow_pal_shared_memory_unmap(ch->shm_ptr, ch->shm_size);
            close(ch->shm_fd);
            flow_pal_shared_memory_unlink(ch->shm_name);
            if (lock_fd >= 0) close(lock_fd);
            free(ch);
            return NULL;
        }

        /* Arena bound to this channel epoch (R2 G6), created
         * before ready is published so subscribers resolving
         * payload refs always find the matching generation. */
        ch->arena = shm_arena_create_epoch(ch->arena_name, 2u,
                                           SHM_ARENA_DEFAULT_CAPACITY, epoch);

        hdr->magic = IPC_SHM_MAGIC;
        hdr->version = IPC_SHM_VERSION;
        hdr->created_us = created_us;
        atomic_store_explicit(&hdr->epoch, epoch, memory_order_relaxed);
        atomic_store_explicit(&hdr->owner_pid, (int32_t)getpid(),
                              memory_order_relaxed);
        hdr->owner_start_ticks = ipc_self_start_ticks();
        atomic_store_explicit(&hdr->heartbeat_us, created_us, memory_order_relaxed);
        hdr->head = 0;
        hdr->queue_depth = queue_depth;
        /* Publish: fence + release-store ready last. Subscribers
         * acquire-load ready before trusting identity fields. */
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&hdr->ready, 1, memory_order_release);
        ch->epoch = epoch;
        if (lock_fd >= 0) close(lock_fd);  /* releases flock */
    } else {
        IpcSegMap seg;
        if (!ipc_map_subscriber_segment(ch->shm_name, &seg)) {
            free(ch);
            return NULL;
        }
        ch->shm_fd = seg.fd;
        ch->shm_ptr = seg.ptr;
        ch->shm_size = seg.size;
        ch->queue_depth = seg.depth;
        ch->epoch = seg.epoch;
    }

    return ch;
}

/* ── Close ────────────────────────────────────────────── */

void ipc_channel_close(IpcChannel* ch) {
    if (!ch) return;

    ipc_channel_stop(ch);

    /* Publisher explicitly marks the segment closed before unmapping:
     * new subscribers are rejected (owner cleared) instead of
     * replaying residual messages as live data. Subscribers that
     * already mapped the segment keep a valid mapping and may drain
     * still-fresh messages; the freshness gate bounds that drain. */
    if (ch->role == IPC_ROLE_PUBLISHER && ch->shm_ptr &&
        ch->shm_ptr != MAP_FAILED) {
        ShmHeader* hdr = get_header(ch);
        if (ipc_lock(hdr) == ERR_OK) {
            if (atomic_load_explicit(&hdr->epoch, memory_order_acquire) == ch->epoch) {
                atomic_store_explicit(&hdr->owner_pid, 0, memory_order_release);
                atomic_store_explicit(&hdr->heartbeat_us, 0, memory_order_release);
                pthread_cond_broadcast(&hdr->cond);
            }
            pthread_mutex_unlock(&hdr->mutex);
        } else {
            /* Lock failed: still mark closed lock-free so new
             * subscribers and health checks see it. */
            atomic_store_explicit(&hdr->owner_pid, 0, memory_order_release);
            atomic_store_explicit(&hdr->heartbeat_us, 0, memory_order_release);
        }
    }

    if (ch->shm_ptr && ch->shm_ptr != MAP_FAILED)
        flow_pal_shared_memory_unmap(ch->shm_ptr, ch->shm_size);
    if (ch->shm_fd >= 0)
        close(ch->shm_fd);
    if (ch->arena) {
        shm_arena_destroy(ch->arena, false);
        ch->arena = NULL;
    }

    if (ch->role == IPC_ROLE_PUBLISHER) {
        /* Do NOT unlink the shared memory here, and do NOT destroy the
         * process-shared mutex/cond: subscribers may still have the region
         * mapped and may still be waiting on the condvar. POSIX guarantees
         * an existing mmap remains valid after shm_unlink (the name is
         * removed but the backing object lives until all processes close
         * their last mmap/fd reference). Cleanup of stale names is already
         * performed at the start of ipc_channel_open() (IPC_ROLE_PUBLISHER
         * branch) so there is no permanent name leak. */
    }

    free(ch);
}

/* ── Publish ──────────────────────────────────────────── */

int ipc_channel_publish(IpcChannel* ch, const char* topic, const char* sender,
                        const void* data, uint32_t size) {
    if (!ch || ch->role != IPC_ROLE_PUBLISHER) return ERR_IO;
    if (!topic || size > MSG_ARENA_MAX_PAYLOAD_SIZE) return ERR_IO;

    /* Prepare SHM arena payload outside the channel mutex if > MSG_INLINE_MAX_SIZE */
    ShmPayloadRef arena_ref;
    bool use_arena = false;
    if (data && size > MSG_INLINE_MAX_SIZE) {
        void* arena_ptr = NULL;
        if (!ch->arena || shm_arena_alloc(ch->arena, size, 8u, &arena_ref, &arena_ptr) != 0) {
            return ERR_OVERFLOW;
        }
        memcpy(arena_ptr, data, size);
        use_arena = true;
    }

    /* Broadcast ring: never block. Overwrite the oldest slot (drop_oldest for
     * any subscriber that has fallen behind). This avoids publisher stalls that
     * previously occurred when a slow/absent subscriber left the ring full. */
    ShmHeader* hdr = get_header(ch);
    if (ipc_lock(hdr) != ERR_OK) return ERR_IO;

    if (!ipc_header_identity_valid(hdr, ch->epoch)) {
        pthread_mutex_unlock(&hdr->mutex);
        return ERR_IO;
    }

    ShmSlot*   arr = get_slot_array(ch);
    uint64_t   idx = hdr->head;
    ShmSlot*   slot = &arr[idx % hdr->queue_depth];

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
    hdr->head = idx + 1;

    /* Wake every subscriber process/thread waiting on this channel — this is
     * the event-driven replacement for the old fixed-interval polling loop. */
    pthread_cond_broadcast(&hdr->cond);
    pthread_mutex_unlock(&hdr->mutex);
    return 0;
}

/* ── Subscribe ────────────────────────────────────────── */

int ipc_channel_subscribe(IpcChannel* ch, MessageCallback callback, void* user_data) {
    if (!ch || !callback) return ERR_IO;
    if (ch->cb_count >= IPC_MAX_CALLBACKS) return ERR_IO;
    ch->callbacks[ch->cb_count].cb        = callback;
    ch->callbacks[ch->cb_count].user_data = user_data;
    ch->cb_count++;
    return 0;
}

/* ── Receive one message ──────────────────────────────── */

/* Try to read a single message at the subscriber's cursor (non-blocking).
 * Returns 0 and fills *out if a message was available, ERR_IO if caught up. */
static int try_read_one(IpcChannel* ch, Message* out) {
    /* Publisher restart self-heal (R2 H3): dead/closed/hung owner
     * means degraded + reconnect, never silent no-data. Still-
     * fresh messages from the bound generation drain first;
     * reconnect happens when caught up (below). */
    bool degraded = ipc_subscriber_degraded_now(ch);
    if (degraded)
        ipc_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
    ShmHeader* hdr = get_header(ch);
    if (ipc_lock(hdr) != ERR_OK) {
        ipc_mark_degraded(ch, "segment mutex lock failed");
        return ERR_IO;
    }
    ShmSlot*   arr = get_slot_array(ch);
    uint32_t   depth = hdr->queue_depth;

    /* Segment identity/generation must still match what this
     * subscriber bound at open; a replaced or foreign segment
     * under the mapping is never served. */
    if (depth == 0 || !ipc_header_identity_valid(hdr, ch->epoch)) {
        pthread_mutex_unlock(&hdr->mutex);
        return ERR_IO;
    }

    uint64_t now_us = clock_now_monotonic_wall_us();
    for (;;) {
        uint64_t head = hdr->head;

        /* Lazily anchor the cursor to the publisher's current window so a
         * late subscriber starts from recent history (up to `depth`
         * messages) instead of replaying the entire ring. The freshness
         * gate below decides which of that history may still be served:
         * only messages inside the age contract count as live. */
        if (!ch->cursor_init) {
            ch->read_cursor = (head > depth) ? head - depth : 0;
            ch->cursor_init = true;
        }

        if (head < ch->read_cursor) {
            /* head moved backwards: segment was reset in place, the
             * old cursor is meaningless. Re-anchor instead of letting
             * the unsigned gap arithmetic below explode. */
            ch->read_cursor = head;
        }

        /* Fell behind further than the ring can hold: skip to the oldest
         * valid message still present (drop the overwritten ones). The
         * gap between the stale cursor and the new window is exactly the
         * number of messages that have been overwritten and are therefore
         * lost to this subscriber — accumulate it into drop_count for
         * QoS/telemetry. */
        if (head - ch->read_cursor > depth) {
            atomic_fetch_add_explicit(&ch->drop_count,
                (head - depth) - ch->read_cursor, memory_order_relaxed);
            ch->read_cursor = head - depth;
        }

        if (ch->read_cursor >= head) {
            pthread_mutex_unlock(&hdr->mutex);
            if (degraded) {
                ipc_try_reconnect(ch);
                if (!atomic_load_explicit(&ch->degraded, memory_order_acquire))
                    return try_read_one(ch, out);  /* new generation */
            }
            return ERR_IO; /* caught up, nothing new */
        }

        ShmSlot* slot = &arr[ch->read_cursor % depth];
        uint64_t expect_seq = ch->read_cursor + 1;
        ch->read_cursor++;

        /* Sequence stamp, structural shape and freshness are all
         * delivery gates: a slot failing any of them is residual,
         * torn or foreign data. Skip it (counted as dropped) and
         * keep scanning — never hand it to callbacks as new data.
         * This is what stops a dead publisher's ring (or a hung
         * publisher's old frames) from being replayed as live. */
        if (slot->seq != expect_seq ||
            !ipc_message_shape_valid(&slot->msg) ||
            !ipc_message_is_fresh(slot->msg.timestamp_us, now_us)) {
            atomic_fetch_add_explicit(&ch->drop_count, 1, memory_order_relaxed);
            continue;
        }

        *out = slot->msg;       /* copy payload under the mutex (no torn read) */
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
        if (!ch->arena) {
            ch->arena = shm_arena_open_epoch(ch->arena_name, ch->epoch);
        }
        out->_shm_ptr = ch->arena
            ? (const uint8_t*)shm_arena_resolve(ch->arena, &out->shm_ref)
            : NULL;
        if (!out->_shm_ptr && out->data_size > 0) {
            atomic_fetch_add_explicit(&ch->drop_count, 1, memory_order_relaxed);
            return ERR_IO;  /* unresolvable ref: counted drop, not fake data */
        }
    }
    atomic_store_explicit(&ch->degraded, 0, memory_order_release);
    ch->degraded_logged = false;
    return 0;
}

/* Compute an absolute deadline `IPC_RECV_WAIT_MS` in the future, using the
 * same clock the process-shared condvar was configured with. Shared by every
 * caller of pthread_cond_timedwait() on this channel to avoid duplicating
 * (and risking divergence in) the overflow-carry arithmetic. */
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

/* Block (bounded by IPC_RECV_WAIT_MS) until the publisher signals new data,
 * or until it becomes available anyway. Returns immediately if data is
 * already there. This replaces the old fixed-interval usleep() spin. */
static void wait_for_data(IpcChannel* ch) {
    ShmHeader* hdr = get_header(ch);
    if (ipc_lock(hdr) != ERR_OK) {
        ipc_mark_degraded(ch, "segment mutex lock failed");
        usleep(10000);
        return;
    }

    /* Apply the same sliding-window clamp as try_read_one() before deciding
     * whether data is already available: a read_cursor that fell behind by
     * more than queue_depth is stale and must be pulled back into the valid
     * window, otherwise this fast path could wrongly conclude "nothing new"
     * (or wait on a cursor that no longer points at a real message). */
    if (ch->cursor_init) {
        uint64_t head  = hdr->head;
        uint32_t depth = hdr->queue_depth;
        if (head < ch->read_cursor) {
            ch->read_cursor = head;
        }
        if (depth > 0 && head - ch->read_cursor > depth) {
            ch->read_cursor = head - depth;
        }
        if (ch->read_cursor < head) {
            pthread_mutex_unlock(&hdr->mutex);
            return; /* already have data, no need to wait */
        }
    }

    struct timespec ts;
    compute_wait_deadline(&ts);
    int rc = pthread_cond_timedwait(&hdr->cond, &hdr->mutex, &ts);
    if (rc != 0 && rc != ETIMEDOUT) {
        fprintf(stderr, "[ipc_channel] pthread_cond_timedwait unexpected error: %d (%s)\n",
                rc, strerror(rc));
    }
    pthread_mutex_unlock(&hdr->mutex);
}

int ipc_channel_recv_once(IpcChannel* ch, uint32_t timeout_ms) {
    if (!ch || ch->role != IPC_ROLE_SUBSCRIBER) return ERR_IO;

    Message msg;
    uint64_t deadline_us = clock_now_monotonic_wall_us() +
                           (uint64_t)timeout_ms * 1000ULL;

    for (;;) {
        if (try_read_one(ch, &msg) == 0) {
            for (int i = 0; i < ch->cb_count; i++) {
                ch->callbacks[i].cb(&msg, ch->callbacks[i].user_data);
            }
            return 0;
        }
        if (timeout_ms == 0) {
            /* Block until a message arrives (event-driven wait). */
            wait_for_data(ch);
            continue;
        }
        if (clock_now_monotonic_wall_us() >= deadline_us) return ERR_IO;
        wait_for_data(ch);
    }
}

/* ── Background receive thread ────────────────────────── */

static void* recv_thread_fn(void* arg) {
    IpcChannel* ch = (IpcChannel*)arg;
    Message msg;
    while (ch->recv_running) {
        /* Drain all messages currently available (batched delivery), then
         * sleep on the condvar until the publisher signals more (or the
         * bounded fallback timeout elapses so recv_running is rechecked). */
        int drained = 0;
        while (ch->recv_running && try_read_one(ch, &msg) == 0) {
            for (int i = 0; i < ch->cb_count; i++) {
                ch->callbacks[i].cb(&msg, ch->callbacks[i].user_data);
            }
            drained = 1;
        }
        if (!drained && ch->recv_running) {
            if (ipc_subscriber_degraded_now(ch)) {
                ipc_mark_degraded(ch, "publisher dead/closed/heartbeat timeout");
                ipc_try_reconnect(ch);
            }
            wait_for_data(ch);
        }
    }
    return NULL;
}

int ipc_channel_start(IpcChannel* ch) {
    if (!ch || ch->recv_running) return 0;
    ch->recv_running = true;
    int ret = pthread_create(&ch->recv_thread, NULL, recv_thread_fn, ch);
    if (ret != 0) { ch->recv_running = false; return ERR_IO; }
    return 0;
}

void ipc_channel_stop(IpcChannel* ch) {
    if (!ch || !ch->recv_running) return;
    ch->recv_running = false;
    pthread_join(ch->recv_thread, NULL);
}

/* ── Drop-count / health telemetry ────────────────────── */

uint64_t ipc_channel_get_drop_count(IpcChannel* ch) {
    return ch ? atomic_load_explicit(&ch->drop_count, memory_order_relaxed) : 0;
}

void ipc_channel_reset_drop_count(IpcChannel* ch) {
    if (ch) atomic_store_explicit(&ch->drop_count, 0, memory_order_relaxed);
}

int ipc_channel_get_health(IpcChannel* ch, IpcChannelHealth* out) {
    if (!ch || !out) return ERR_IO;
    memset(out, 0, sizeof(*out));
    out->degraded = atomic_load_explicit(&ch->degraded, memory_order_acquire) != 0 ||
                    (ch->role == IPC_ROLE_SUBSCRIBER &&
                     ipc_subscriber_degraded_now(ch));
    out->drop_count = ipc_channel_get_drop_count(ch);
    out->reconnect_count =
        atomic_load_explicit(&ch->reconnect_count, memory_order_relaxed);
    out->epoch = ch->epoch;
    out->heartbeat_age_sec = 1e9;
    if (ch->shm_ptr && ch->shm_ptr != MAP_FAILED) {
        ShmHeader* hdr = get_header(ch);
        out->owner_pid =
            atomic_load_explicit(&hdr->owner_pid, memory_order_acquire);
        uint64_t hb =
            atomic_load_explicit(&hdr->heartbeat_us, memory_order_acquire);
        uint64_t now = clock_now_monotonic_wall_us();
        if (hb != 0)
            out->heartbeat_age_sec = hb > now ? 0.0
                : (double)(now - hb) / 1000000.0;
    }
    return ERR_OK;
}

bool ipc_channel_is_degraded(IpcChannel* ch) {
    IpcChannelHealth h;
    return ipc_channel_get_health(ch, &h) == ERR_OK && h.degraded;
}

#endif /* _WIN32 */
