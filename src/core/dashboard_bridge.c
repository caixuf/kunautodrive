/**
 * dashboard_bridge.c — Cross-process dashboard JSON IPC bridge
 *
 * Ships the full dashboard JSON (vehicle, scene, sysmon, registry, etc.)
 * from monitor_node to flowmond via a POSIX shared-memory IPC channel.
 *
 * Chunking protocol:
 *   - Single-chunk messages have seq=0, idx=0, count=1 and are
 *     delivered immediately; they also discard any partial
 *     multi-chunk reassembly (a newer complete snapshot
 *     supersedes an older partial -- completing the partial
 *     afterwards would deliver a stale snapshot out of order).
 *   - Multi-chunk messages set seq to a monotonic counter, count>1,
 *     and idx from 0 to count-1. The receiver waits for all chunks of
 *     the same seq before delivering the reassembled JSON to the callback.
 *   - Reassembly is bound to (epoch, seq, count): a chunk from a
 *     new channel epoch, or same seq+epoch with a different count,
 *     never splices into the partial. A duplicate idx with
 *     identical content is idempotent; a duplicate idx with
 *     different content is crosstalk and discards the whole
 *     snapshot (never deliver OLD0+NEW1 splices).
 */

#include "dashboard_bridge.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

/* Reassembly state lock (R10): concurrent recv_once callers /
 * recv thread + recv_once can deliver chunks on several
 * threads; BridgeSubState was lock-free, so concurrent
 * callbacks raced the mask/buffer. The lock is held across
 * the user callback to keep snapshot delivery serial and
 * ordered -- the callback must therefore not call
 * dashboard_bridge_subscriber_close() on its own channel
 * (detected via TLS below and refused, mirroring
 * ipc_channel_close-from-callback). */
#if defined(_WIN32)
typedef CRITICAL_SECTION BridgeLock;
#define bridge_lock_init(l)    InitializeCriticalSection(l)
#define bridge_lock(l)         EnterCriticalSection(l)
#define bridge_unlock(l)       LeaveCriticalSection(l)
#define bridge_lock_destroy(l) DeleteCriticalSection(l)
#define BRIDGE_TLS __declspec(thread)
#else
typedef pthread_mutex_t BridgeLock;
#define bridge_lock_init(l)    pthread_mutex_init((l), NULL)
#define bridge_lock(l)         pthread_mutex_lock(l)
#define bridge_unlock(l)       pthread_mutex_unlock(l)
#define bridge_lock_destroy(l) pthread_mutex_destroy(l)
#define BRIDGE_TLS _Thread_local
#endif

/* ── Private reassembly state (per subscriber instance) ──── */

typedef struct {
    DashboardJsonCallback callback;
    void*                 user_data;
    IpcChannel*           ch;  /* for epoch reads in the callback */
    BridgeLock            lock;  /* serializes reassembly (R10) */

    /* Reassembly buffer (heap, grows as needed) */
    char*    buf;
    size_t   buf_cap;
    size_t   buf_len;

    /* Current snapshot being assembled.
     *
     * Reassembly completeness is tracked with a bitmap (received_mask) rather
     * than a counter, so that a missing middle chunk can never be masked by a
     * duplicate or out-of-order delivery: completion requires every expected
     * bit set, exactly. The maximum supported chunk count is 64 (≈4 MB JSON
     * at DASHBOARD_CHUNK_DATA_SIZE ≈ 65 KB/chunk, far beyond anything the
     * dashboard produces); larger counts are rejected as malformed.
     *
     * last_chunk_len records the payload_len of the idx == count-1 chunk so
     * the final total length can be computed even if chunks arrive out of
     * order — completion may be triggered by any chunk, not necessarily the
     * last one. */
    uint32_t current_seq;
    /* Segment generation the partial reassembly belongs to
     * (R9): the publisher's seq counter restarts at 1 on
     * every incarnation, so seq alone cannot tell an old
     * generation's residual chunks from the new one's --
     * a residual mask {0,1} plus the new generation's
     * idx=2 under the same seq would splice two snapshots
     * into one fake JSON. Any chunk arriving under a
     * different channel epoch resets the reassembly. */
    uint64_t current_epoch;
    uint64_t received_mask;
    int      chunks_expected;
    size_t   last_chunk_len;
    /* Per-chunk payload lengths (R10): a duplicate idx is
     * compared byte-for-byte against what is already in the
     * buffer; identical is idempotent, different is
     * crosstalk and discards the whole snapshot. */
    size_t   chunk_lens[64];
} BridgeSubState;

/* Thread currently inside on_raw_chunk for this state, for
 * self-close detection (R10). */
static BRIDGE_TLS BridgeSubState* tls_delivering_state;

static void bridge_reset_partial(BridgeSubState* st) {
    st->current_seq     = 0;
    st->received_mask   = 0;
    st->chunks_expected = 0;
    st->last_chunk_len  = 0;
    st->buf_len         = 0;
    memset(st->chunk_lens, 0, sizeof(st->chunk_lens));
}

/* ── Publisher API ──────────────────────────────────────── */

IpcChannel* dashboard_bridge_publisher_open(void) {
    IpcChannel* ch = ipc_channel_open(DASHBOARD_BRIDGE_CHANNEL,
                                      IPC_ROLE_PUBLISHER,
                                      DASHBOARD_BRIDGE_QUEUE_DEPTH);
    if (!ch)
        fprintf(stderr, "[dashboard_bridge] failed to open publisher channel '%s'\n",
                DASHBOARD_BRIDGE_CHANNEL);
    return ch;
}

int dashboard_bridge_publish(IpcChannel* ch, const char* json, size_t len) {
    if (!ch || !json || len == 0) return -1;

    static _Atomic uint32_t g_seq = 0;

    const size_t chunk_max = DASHBOARD_CHUNK_DATA_SIZE;
    uint16_t total_chunks = (uint16_t)((len + chunk_max - 1) / chunk_max);
    if (total_chunks == 0) total_chunks = 1;

    uint32_t seq;
    if (total_chunks > 1) {
        seq = atomic_fetch_add(&g_seq, 1u) + 1u;
    } else {
        seq = 0;  /* single-chunk: seq=0 signals no reassembly needed */
    }

    for (uint16_t idx = 0; idx < total_chunks; idx++) {
        DashboardChunk chunk;
        chunk.seq   = seq;
        chunk.idx   = idx;
        chunk.count = total_chunks;

        size_t offset = (size_t)idx * chunk_max;
        size_t remain = len - offset;
        size_t copy   = remain < chunk_max ? remain : chunk_max;

        if (copy > 0) {
            memcpy(chunk.data, json + offset, copy);
        }
        /* Zero-fill the remainder (safety) */
        if (copy < chunk_max) {
            memset(chunk.data + copy, 0, chunk_max - copy);
        }

        int ret = ipc_channel_publish(ch, DASHBOARD_BRIDGE_TOPIC,
                                      "monitor_node", &chunk, sizeof(chunk));
        if (ret != 0) return ret;
    }

    return 0;
}

/* ── Subscriber: IPC raw message → reassembly callback ── */

static void on_raw_chunk(const Message* msg, void* user_data) {
    if (!msg || msg->data_size < sizeof(DashboardChunk)) return;

    BridgeSubState* st = (BridgeSubState*)user_data;
    const DashboardChunk* chunk = (const DashboardChunk*)message_bus_message_data(msg);
    if (!chunk) return;

    bridge_lock(&st->lock);
    BridgeSubState* prev_delivering = tls_delivering_state;
    tls_delivering_state = st;

    /* Epoch gate (R9/R10), before everything including the
     * single-chunk path: ipc_channel_get_epoch() inside this
     * delivery callback returns the epoch stamped at
     * frame-read time under the channel state lock, so it is
     * this chunk's generation even if another thread has
     * since reconnected the channel. A change discards any
     * partial reassembly from the previous incarnation. */
    uint64_t epoch = ipc_channel_get_epoch(st->ch);
    if (epoch != st->current_epoch) {
        st->current_epoch = epoch;
        bridge_reset_partial(st);
    }

    uint32_t seq   = chunk->seq;
    uint16_t count = chunk->count;
    uint16_t idx   = chunk->idx;

    const size_t chunk_data_size = DASHBOARD_CHUNK_DATA_SIZE;
    size_t payload_len = chunk_data_size;
    {
        size_t i;
        for (i = 0; i < chunk_data_size; i++) {
            if (chunk->data[i] == '\0') break;
        }
        payload_len = i;
    }

    /* Single-chunk message: deliver immediately. It also
     * discards any partial multi-chunk reassembly (R10): the
     * partial is an older snapshot, and letting later chunks
     * complete it would deliver stale JSON after this newer
     * complete one. */
    if (count == 1 && seq == 0) {
        bridge_reset_partial(st);
        if (st->callback) {
            char* tmp = (char*)malloc(payload_len + 1);
            if (tmp) {
                memcpy(tmp, chunk->data, payload_len);
                tmp[payload_len] = '\0';
                st->callback(tmp, payload_len, st->user_data);
                free(tmp);
            }
        }
        goto out;
    }

    /* Validate chunk header BEFORE any allocation. */
    if (count == 0 || count > 64 || idx >= count) goto out;
    if (seq == 0) goto out;

    /* Same seq+epoch, different count: crosstalk (R9), and
     * checked BEFORE any reset (R10): an idx=0 chunk with a
     * different count must not destroy the partial being
     * assembled or rewrite its expected shape -- the old
     * reset-first order let exactly that through. Drop the
     * chunk, keep the partial. */
    if (seq == st->current_seq && st->chunks_expected != 0 &&
        (int)count != st->chunks_expected)
        goto out;

    /* First chunk of a new sequence: reset and size buffer.
     * A repeated idx=0 of the same seq is NOT a reset any
     * more (R10): the publisher never retries a seq, so a
     * duplicate goes through the duplicate check below --
     * identical is idempotent, different discards the whole
     * snapshot as crosstalk. */
    if (seq != st->current_seq) {
        bridge_reset_partial(st);
        st->current_seq     = seq;
        st->chunks_expected = (int)count;
        size_t needed = (size_t)count * chunk_data_size + 1;
        if (st->buf_cap < needed) {
            char* newbuf = (char*)realloc(st->buf, needed);
            if (!newbuf) {          /* OOM — skip snapshot */
                bridge_reset_partial(st);
                goto out;
            }
            st->buf     = newbuf;
            st->buf_cap = needed;
        }
    }

    /* Duplicate idx (R10): identical content is idempotent;
     * different content under the same (epoch, seq, count,
     * idx) means two snapshots are being spliced -- discard
     * the whole partial rather than deliver OLD+NEW. */
    size_t offset = (size_t)idx * chunk_data_size;
    if (st->received_mask & (1ULL << idx)) {
        if (st->chunk_lens[idx] == payload_len &&
            memcmp(st->buf + offset, chunk->data, payload_len) == 0)
            goto out;               /* exact duplicate: keep */
        bridge_reset_partial(st);   /* crosstalk: drop all */
        goto out;
    }

    if (offset + payload_len > st->buf_cap) goto out;
    memcpy(st->buf + offset, chunk->data, payload_len);
    st->chunk_lens[idx] = payload_len;
    st->received_mask |= (1ULL << idx);
    if (idx == (uint16_t)count - 1)
        st->last_chunk_len = payload_len;

    /* Complete iff every expected chunk bit is set. */
    uint64_t expected_mask = (count == 64) ? ~0ULL : ((1ULL << count) - 1);
    if (st->received_mask == expected_mask) {
        size_t total_len = (size_t)(st->chunks_expected - 1) * chunk_data_size
                           + st->last_chunk_len;
        if (total_len < st->buf_cap) {
            st->buf[total_len] = '\0';
        } else if (st->buf_cap > 0) {
            st->buf[st->buf_cap - 1] = '\0';
        }
        if (st->callback) {
            st->callback(st->buf, total_len, st->user_data);
        }
        bridge_reset_partial(st);
    }

out:
    tls_delivering_state = prev_delivering;
    bridge_unlock(&st->lock);
}

/* Subscriber registry, lock-guarded (R10): concurrent
 * open/close raced the plain arrays before. */
static BridgeSubState* s_sub_states[16];
static IpcChannel*     s_sub_channels[16];
static int             s_sub_count = 0;
#if defined(_WIN32)
static SRWLOCK s_sub_lock = SRWLOCK_INIT;
#define sub_lock()   AcquireSRWLockExclusive(&s_sub_lock)
#define sub_unlock() ReleaseSRWLockExclusive(&s_sub_lock)
#else
static pthread_mutex_t s_sub_lock = PTHREAD_MUTEX_INITIALIZER;
#define sub_lock()   pthread_mutex_lock(&s_sub_lock)
#define sub_unlock() pthread_mutex_unlock(&s_sub_lock)
#endif

IpcChannel* dashboard_bridge_subscriber_open(DashboardJsonCallback callback,
                                              void* user_data) {
    BridgeSubState* st = (BridgeSubState*)calloc(1, sizeof(BridgeSubState));
    if (!st) return NULL;
    st->callback  = callback;
    st->user_data = user_data;
    bridge_lock_init(&st->lock);

    IpcChannel* ch = ipc_channel_open(DASHBOARD_BRIDGE_CHANNEL,
                                      IPC_ROLE_SUBSCRIBER,
                                      DASHBOARD_BRIDGE_QUEUE_DEPTH);
    if (!ch) {
        bridge_lock_destroy(&st->lock);
        free(st);
        return NULL;
    }

    st->ch = ch;
    if (ipc_channel_subscribe(ch, on_raw_chunk, st) != 0) {
        ipc_channel_close(ch);
        bridge_lock_destroy(&st->lock);
        free(st);
        return NULL;
    }

    sub_lock();
    if (s_sub_count >= 16) {
        /* Registry full: fail explicitly (R10). The old code
         * returned the channel unregistered, leaking the
         * reassembly state on close. */
        sub_unlock();
        ipc_channel_close(ch);
        bridge_lock_destroy(&st->lock);
        free(st);
        return NULL;
    }
    s_sub_channels[s_sub_count] = ch;
    s_sub_states[s_sub_count]   = st;
    s_sub_count++;
    sub_unlock();

    return ch;
}

void dashboard_bridge_subscriber_close(IpcChannel* ch) {
    if (!ch) return;
    BridgeSubState* st = NULL;
    sub_lock();
    for (int i = 0; i < s_sub_count; i++) {
        if (s_sub_channels[i] == ch) {
            st = s_sub_states[i];
            s_sub_channels[i] = s_sub_channels[s_sub_count - 1];
            s_sub_states[i]   = s_sub_states[s_sub_count - 1];
            s_sub_count--;
            break;
        }
    }
    sub_unlock();

    /* Self-close from inside the delivery callback would
     * free the state under on_raw_chunk's own frame: refuse
     * and leave the channel running, mirroring
     * ipc_channel_close-from-callback (R10). */
    if (st && tls_delivering_state == st) {
        fprintf(stderr, "[dashboard_bridge] subscriber_close "
                        "from delivery callback refused\n");
        sub_lock();
        if (s_sub_count < 16) {
            s_sub_channels[s_sub_count] = ch;
            s_sub_states[s_sub_count]   = st;
            s_sub_count++;
        }
        sub_unlock();
        return;
    }

    /* Stop the channel FIRST (joins the recv thread, drains
     * in-flight reads), then take the state lock to wait out
     * any recv_once-thread callback still inside
     * on_raw_chunk, and only then free (R10). The old order
     * freed the reassembly state while the recv thread could
     * still be delivering into it. */
    ipc_channel_close(ch);
    if (st) {
        bridge_lock(&st->lock);
        bridge_unlock(&st->lock);
        free(st->buf);
        bridge_lock_destroy(&st->lock);
        free(st);
    }
}
