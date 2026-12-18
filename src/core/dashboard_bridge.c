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
 *   - Reassembly is bound to (epoch, seq, count, chunk shape):
 *     a chunk from a new channel epoch, or same seq+epoch with
 *     a different count, never splices into the partial. A
 *     duplicate idx with identical content is idempotent; a
 *     duplicate idx with different content is crosstalk and
 *     discards the whole snapshot (never deliver OLD0+NEW1
 *     splices). Non-final chunks must be full
 *     (DASHBOARD_CHUNK_DATA_SIZE bytes, no NUL): a short
 *     non-final chunk is malformed -- total length is
 *     computed from full chunks, so accepting a short one
 *     would splice residual bytes of a previous snapshot
 *     into the delivered JSON (R11). Inside the partial
 *     being assembled (same seq and count) it poisons that
 *     seq; for a never-seen far-future seq it is only
 *     dropped, never raising the barrier over legitimate
 *     snapshots (R12), and a same-seq different-count short
 *     chunk is crosstalk -- dropped, partial kept (R13).
 *     Chunks
 *     stamped with a retired epoch are dropped, never
 *     re-adopted over a newer generation (R12).
 *   - Seq is monotonic per epoch (R11): chunks at or below the
 *     last delivered/superseded seq, or below the highest seq
 *     seen, are stale and dropped, so an old snapshot can
 *     never be delivered after a newer one. A single-chunk
 *     snapshot supersedes every multi-chunk seq seen so far.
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

/* Reassembly locks (R10/R11): concurrent recv_once callers /
 * recv thread + recv_once can deliver chunks on several
 * threads; BridgeSubState was lock-free, so concurrent
 * callbacks raced the mask/buffer.
 *   - delivery_lock serializes whole chunk processing +
 *     user callback, keeping snapshot delivery ordered.
 *   - lock (state) guards the reassembly fields only and is
 *     RELEASED before the user callback runs on a copied
 *     snapshot (R11): holding it across the callback made a
 *     nested ipc_channel_recv_once() from inside the callback
 *     self-deadlock on POSIX (non-recursive mutex) while
 *     Windows CRITICAL_SECTION recursed -- platform-divergent
 *     semantics. A nested delivery for a state already on
 *     this thread's delivery STACK skips delivery_lock (the
 *     outer frame holds it) and delivers reentrantly,
 *     identically on both platforms. The stack -- not a
 *     single TLS slot (R12) -- is what makes an A->B->A
 *     callback cycle work: with one slot the innermost
 *     state hid A, the inner A delivery re-took A's
 *     delivery_lock, and POSIX self-deadlocked while Windows
 *     recursed, reviving the divergence in cycle form.
 *   - dashboard_bridge_subscriber_close() from inside ANY
 *     dashboard delivery callback is refused (TLS, checked
 *     before the registry is touched): closing another
 *     subscriber from a callback could AB-BA deadlock against
 *     that subscriber's callback closing this one (R11). */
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
    BridgeLock            lock;  /* guards reassembly fields */
    BridgeLock            delivery_lock;  /* serializes delivery */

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
    /* Seq monotonicity per epoch (R11): highest multi-chunk
     * seq accepted, and the delivered/superseded barrier.
     * Chunks below the high-water mark, or at/below the
     * barrier, are stale. Compared with int32 difference so
     * uint32 seq wraparound stays forward. Reset on epoch
     * change (seq restarts at 1 per incarnation). */
    uint32_t seq_high_water;
    int      seq_high_water_valid;
    uint32_t seq_barrier;
    int      seq_barrier_valid;
    /* Retired epochs (R12): generations already superseded.
     * Concurrent recv_once callers can read a frame under
     * the old epoch, lose the race into on_raw_chunk to a
     * new-epoch frame, and arrive afterwards -- adopting
     * the old epoch back would reset seq monotonicity and
     * deliver the stale snapshot after the newer one. A
     * chunk stamped with a retired epoch is dropped, never
     * re-adopted. Ring of the last 16 retirements; a frame
     * delayed across more generations than that is also
     * far past the channel freshness gate. */
    uint64_t retired_epochs[16];
    int      retired_next;
} BridgeSubState;

/* Delivery stack for this thread (R12): one node per
 * on_raw_chunk frame currently inside the user callback,
 * kept on that frame's stack. A single TLS slot (R10/R11)
 * hid outer deliveries during cross-subscriber nesting:
 * A callback -> recv_once(B) -> B callback -> recv_once(A)
 * saw only B and re-took A's delivery_lock (POSIX
 * self-deadlock, Windows recursion). Membership at any
 * depth means this thread already holds that state's
 * delivery_lock in an outer frame. */
typedef struct BridgeDeliveryFrame {
    BridgeSubState*             st;
    struct BridgeDeliveryFrame* prev;
} BridgeDeliveryFrame;
static BRIDGE_TLS BridgeDeliveryFrame* tls_delivery_top;

static int bridge_delivery_in_stack(const BridgeSubState* st) {
    for (BridgeDeliveryFrame* fr = tls_delivery_top; fr; fr = fr->prev)
        if (fr->st == st) return 1;
    return 0;
}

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

static int bridge_seq_after(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

/* Raise the delivered/superseded barrier to seq (never lower
 * it): chunks at/below it are stale forever in this epoch. */
static void bridge_raise_barrier(BridgeSubState* st, uint32_t seq) {
    if (!st->seq_barrier_valid || bridge_seq_after(seq, st->seq_barrier)) {
        st->seq_barrier = seq;
        st->seq_barrier_valid = 1;
    }
}

static void on_raw_chunk(const Message* msg, void* user_data) {
    if (!msg || msg->data_size < sizeof(DashboardChunk)) return;

    BridgeSubState* st = (BridgeSubState*)user_data;
    const DashboardChunk* chunk = (const DashboardChunk*)message_bus_message_data(msg);
    if (!chunk) return;

    /* Nested delivery for a state already on this thread's
     * delivery stack (callback nested recv_once, possibly
     * through other subscribers A->B->A): an outer frame
     * holds delivery_lock on this thread; taking it again
     * would deadlock on POSIX and recurse on Windows
     * (R11/R12). Deliver reentrantly instead -- the state
     * lock is free because outer callbacks run outside it.
     * Ordering note: the inner snapshot delivers before the
     * outer callback returns; that is the nested caller's
     * explicit request, same as the R11 same-state case. */
    int nested = bridge_delivery_in_stack(st);
    if (!nested) bridge_lock(&st->delivery_lock);

    char*  deliver_buf = NULL;
    size_t deliver_len = 0;

    bridge_lock(&st->lock);

    /* Epoch gate (R9/R10), before everything including the
     * single-chunk path: ipc_channel_get_epoch() inside this
     * delivery callback returns the epoch stamped at
     * frame-read time under the channel state lock, so it is
     * this chunk's generation even if another thread has
     * since reconnected the channel. A change discards any
     * partial reassembly from the previous incarnation and
     * resets seq monotonicity (seq restarts per epoch). */
    uint64_t epoch = ipc_channel_get_epoch(st->ch);
    if (epoch != st->current_epoch) {
        /* Retired generation flipping back (R12): a frame
         * read under the old epoch but delivered after a
         * new-epoch frame must not re-adopt the old epoch
         * and reset seq monotonicity under the newer
         * snapshot. Drop it; current state is untouched. */
        for (int i = 0; i < 16; i++)
            if (epoch != 0 && st->retired_epochs[i] == epoch)
                goto out;
        if (st->current_epoch != 0) {
            st->retired_epochs[st->retired_next] = st->current_epoch;
            st->retired_next = (st->retired_next + 1) % 16;
        }
        st->current_epoch = epoch;
        bridge_reset_partial(st);
        st->seq_high_water_valid = 0;
        st->seq_barrier_valid = 0;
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

    /* Header shape before anything else (R11): count/idx in
     * range; single-chunk is exactly seq=0, idx=0, count=1
     * with a non-empty payload (seq=999/count=1 or idx=5/
     * count=1 previously delivered as a snapshot). */
    if (count == 0 || count > 64 || idx >= count) goto out;
    if (count == 1 && (seq != 0 || idx != 0 || payload_len == 0))
        goto out;

    /* Single-chunk message: deliver immediately. It also
     * discards any partial multi-chunk reassembly (R10) and
     * supersedes every multi-chunk seq seen so far (R11):
     * a delayed chunk of an older multi snapshot arriving
     * after this newer complete one must not resurrect it. */
    if (count == 1) {
        if (st->seq_high_water_valid)
            bridge_raise_barrier(st, st->seq_high_water);
        bridge_reset_partial(st);
        deliver_buf = (char*)malloc(payload_len + 1);
        if (deliver_buf) {
            memcpy(deliver_buf, chunk->data, payload_len);
            deliver_buf[payload_len] = '\0';
            deliver_len = payload_len;
        }
        goto out;
    }

    if (seq == 0 || payload_len == 0) goto out;

    /* Seq monotonicity (R11): at/below the delivered/
     * superseded barrier, below the high-water mark, or a
     * high-water seq whose partial is already gone
     * (discarded/superseded) are all stale. Only the live
     * partial's own seq may continue at the high-water. */
    if (st->seq_barrier_valid && !bridge_seq_after(seq, st->seq_barrier))
        goto out;
    if (st->seq_high_water_valid) {
        if (bridge_seq_after(st->seq_high_water, seq)) goto out;
        if (seq == st->seq_high_water && seq != st->current_seq)
            goto out;
    }

    /* Chunk shape (R11): every non-final chunk of a real
     * snapshot is full. A short one is malformed/crosstalk;
     * accepting it would splice residual bytes of a previous
     * snapshot into the delivered JSON because total length
     * assumes full chunks. Poison the seq so the snapshot
     * can never complete from later chunks either. */
    if (idx < (uint16_t)(count - 1) && payload_len != chunk_data_size) {
        /* Poison only the live partial's own seq+count
         * (R12/R13): a short chunk for a never-seen
         * far-future seq must not raise the barrier to
         * that seq -- one malformed chunk would otherwise
         * kill every legitimate snapshot for the rest of
         * the epoch. An unseen seq's short chunk is simply
         * dropped (and does not advance the high-water
         * mark); if a well-formed full set for that seq
         * later arrives it may still complete. A short
         * chunk inside the partial being assembled poisons
         * that seq against resurrection -- but only when
         * its count matches the partial's expected count.
         * Same seq with a different count is crosstalk
         * (R9/R10): it does not belong to this partial, so
         * drop the chunk and keep the partial, exactly as
         * the count check below does for well-formed
         * chunks. Shape runs before that check, so the
         * count binding has to live here too. */
        if (seq == st->current_seq &&
            (int)count == st->chunks_expected) {
            bridge_reset_partial(st);
            bridge_raise_barrier(st, seq);
        }
        goto out;
    }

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
     * snapshot as crosstalk. A newer seq supersedes an
     * incomplete older partial (its chunks are stale now). */
    if (seq != st->current_seq) {
        bridge_reset_partial(st);
        st->current_seq     = seq;
        st->chunks_expected = (int)count;
        st->seq_high_water  = seq;
        st->seq_high_water_valid = 1;
        size_t needed = (size_t)count * chunk_data_size + 1;
        if (st->buf_cap < needed) {
            char* newbuf = (char*)realloc(st->buf, needed);
            if (!newbuf) {          /* OOM — skip snapshot */
                bridge_reset_partial(st);
                bridge_raise_barrier(st, seq);
                goto out;
            }
            st->buf     = newbuf;
            st->buf_cap = needed;
        }
    }

    /* Duplicate idx (R10): identical content is idempotent;
     * different content under the same (epoch, seq, count,
     * idx) means two snapshots are being spliced -- discard
     * the whole partial rather than deliver OLD+NEW, and
     * poison the seq against resurrection (R11). */
    size_t offset = (size_t)idx * chunk_data_size;
    if (st->received_mask & (1ULL << idx)) {
        if (st->chunk_lens[idx] == payload_len &&
            memcmp(st->buf + offset, chunk->data, payload_len) == 0)
            goto out;               /* exact duplicate: keep */
        bridge_reset_partial(st);   /* crosstalk: drop all */
        bridge_raise_barrier(st, seq);
        goto out;
    }

    if (offset + payload_len > st->buf_cap) goto out;
    memcpy(st->buf + offset, chunk->data, payload_len);
    st->chunk_lens[idx] = payload_len;
    st->received_mask |= (1ULL << idx);
    if (idx == (uint16_t)count - 1)
        st->last_chunk_len = payload_len;

    /* Complete iff every expected chunk bit is set. Copy the
     * snapshot out so the user callback runs outside the
     * state lock (R11). */
    uint64_t expected_mask = (count == 64) ? ~0ULL : ((1ULL << count) - 1);
    if (st->received_mask == expected_mask) {
        size_t total_len = (size_t)(st->chunks_expected - 1) * chunk_data_size
                           + st->last_chunk_len;
        deliver_buf = (char*)malloc(total_len + 1);
        if (deliver_buf) {
            memcpy(deliver_buf, st->buf, total_len);
            deliver_buf[total_len] = '\0';
            deliver_len = total_len;
        }
        bridge_raise_barrier(st, seq);
        bridge_reset_partial(st);
    }

out:
    bridge_unlock(&st->lock);
    if (deliver_buf) {
        if (st->callback) {
            BridgeDeliveryFrame frame;
            frame.st = st;
            frame.prev = tls_delivery_top;
            tls_delivery_top = &frame;
            st->callback(deliver_buf, deliver_len, st->user_data);
            if (tls_delivery_top == &frame)
                tls_delivery_top = frame.prev;
        }
        free(deliver_buf);
    }
    if (!nested) bridge_unlock(&st->delivery_lock);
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
    bridge_lock_init(&st->delivery_lock);

    IpcChannel* ch = ipc_channel_open(DASHBOARD_BRIDGE_CHANNEL,
                                      IPC_ROLE_SUBSCRIBER,
                                      DASHBOARD_BRIDGE_QUEUE_DEPTH);
    if (!ch) {
        bridge_lock_destroy(&st->delivery_lock);
        bridge_lock_destroy(&st->lock);
        free(st);
        return NULL;
    }

    st->ch = ch;
    if (ipc_channel_subscribe(ch, on_raw_chunk, st) != 0) {
        ipc_channel_close(ch);
        bridge_lock_destroy(&st->delivery_lock);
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
        bridge_lock_destroy(&st->delivery_lock);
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
    /* Close from inside ANY dashboard delivery callback is
     * refused BEFORE the registry is touched (R11): closing
     * own state would free it under on_raw_chunk's frame;
     * closing another subscriber could AB-BA deadlock
     * against that subscriber's callback closing this one.
     * Checking first also removes the old remove-then-
     * re-register race (registry filling in the window lost
     * the state permanently). Channel(s) left running. */
    if (tls_delivery_top != NULL) {
        fprintf(stderr, "[dashboard_bridge] subscriber_close "
                        "from delivery callback refused\n");
        return;
    }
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

    /* Stop the channel FIRST: joins the recv thread and
     * drains in-flight recv_once deliveries -- in_flight
     * covers the callback batch since R11, including a
     * frame read but not yet delivered, so no delivery can
     * touch the state after this returns. Only then free. */
    ipc_channel_close(ch);
    if (st) {
        bridge_lock(&st->delivery_lock);
        bridge_lock(&st->lock);
        bridge_unlock(&st->lock);
        bridge_unlock(&st->delivery_lock);
        free(st->buf);
        bridge_lock_destroy(&st->delivery_lock);
        bridge_lock_destroy(&st->lock);
        free(st);
    }
}
