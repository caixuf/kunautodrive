#ifndef DASHBOARD_BRIDGE_H
#define DASHBOARD_BRIDGE_H

/**
 * @file dashboard_bridge.h
 * @brief Cross-process dashboard JSON IPC bridge
 *
 * Enables monitor_node to ship the full dashboard JSON (vehicle, scene,
 * sysmon, registry, etc.) to flowmond over a POSIX shared-memory IPC channel.
 *
 * The JSON may exceed MSG_BUS_MAX_DATA_SIZE (4096 bytes), so the bridge
 * transparently chunks the payload on the publisher side and reassembles
 * on the subscriber side.
 *
 * Architecture:
 *   monitor_node ── DashboardChunk[] ──► IPC shm ──► flowmond ──► /api/topology
 *
 * Publisher side (monitor_node):
 *   IpcChannel* ch = dashboard_bridge_publisher_open();
 *   dashboard_bridge_publish(ch, json_str, json_len);
 *
 * Subscriber side (flowmond):
 *   IpcChannel* ch = dashboard_bridge_subscriber_open(on_dashboard_json, user_data);
 *   if (ch) ipc_channel_start(ch);
 */

#include "message_bus.h"
#include "ipc_channel.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Constants ──────────────────────────────────────────── */

/** Well-known IPC channel name for dashboard JSON */
#define DASHBOARD_BRIDGE_CHANNEL     "flow_dashboard"

/** Topic name used inside the IPC Message envelope */
#define DASHBOARD_BRIDGE_TOPIC       "_dashboard"

/** IPC ring-buffer depth (chunks, not full snapshots) */
#define DASHBOARD_BRIDGE_QUEUE_DEPTH 8

/** Max bytes of payload data per chunk */
#define DASHBOARD_CHUNK_DATA_SIZE    (MSG_BUS_MAX_DATA_SIZE - 12)

/* ── Chunk protocol ────────────────────────────────────── */

/**
 * Each IPC Message carries one DashboardChunk as its payload.
 * seq=0, idx=0, count=1 is a single-chunk message, delivered
 * immediately (no reassembly); it also discards any partial
 * multi-chunk reassembly, since completing an older partial
 * afterwards would deliver a stale snapshot out of order (R10).
 * count>1 means the receiver must wait for all chunks of the same seq.
 *
 * Reassembly is bound to (epoch, seq, count, chunk shape):
 * non-final chunks must be full-size, seq is monotonic per
 * epoch (stale/regressed seq dropped, single-chunk supersedes
 * all multi seq seen so far; R11). Seq restarts
 * at 1 for every publisher incarnation, so a chunk arriving under
 * a new epoch discards any partial reassembly from the previous
 * generation instead of splicing residual chunks with new ones
 * that happen to share the seq (R9; the epoch is stamped at
 * frame-read time, R10). Same seq+epoch with a different
 * count is dropped as crosstalk without disturbing the partial
 * (including via idx=0, R10). A duplicate idx with identical
 * content is idempotent; with different content it discards
 * the whole snapshot rather than splicing (R10). A short
 * non-final chunk inside the partial being assembled (same
 * seq and count) poisons that seq; for a never-seen
 * far-future seq it is only dropped and never raises the
 * barrier over legitimate snapshots (R12), and a same-seq
 * different-count short chunk is crosstalk -- dropped,
 * partial kept (R13). Chunks stamped with a retired epoch
 * are dropped,
 * never re-adopted over a newer generation (R12).
 */
typedef struct {
    uint32_t seq;                        /**< Monotonic snapshot sequence number */
    uint16_t idx;                        /**< Chunk index (0-based) */
    uint16_t count;                      /**< Total chunks in this snapshot */
    char     data[DASHBOARD_CHUNK_DATA_SIZE]; /**< Partial JSON payload (NOT null-terminated) */
} DashboardChunk;

/* Compile-time check: one chunk fits in one IPC message */
typedef char dashboard_chunk_size_check[
    sizeof(DashboardChunk) <= MSG_BUS_MAX_DATA_SIZE ? 1 : -1];

/* ── Callback type for subscriber ──────────────────────── */

/**
 * Called when a complete dashboard JSON snapshot has been reassembled.
 * @param json      Null-terminated JSON string (valid only during callback)
 * @param len       Length of json (excluding null terminator)
 * @param user_data User pointer registered at subscription time
 */
typedef void (*DashboardJsonCallback)(const char* json, size_t len, void* user_data);

/* ── API ─────────────────────────────────────────────────── */

/**
 * Open the IPC channel as publisher (creates shared memory).
 * Call once at startup in monitor_node.
 * @return IpcChannel pointer, or NULL on failure.
 */
IpcChannel* dashboard_bridge_publisher_open(void);

/**
 * Publish a full dashboard JSON snapshot via IPC.
 * Transparently chunks if len > DASHBOARD_CHUNK_DATA_SIZE.
 * Safe to call from any thread. Silently drops if channel is full.
 * @param ch   Publisher channel from dashboard_bridge_publisher_open()
 * @param json The JSON string to publish
 * @param len  Length of json (must be > 0)
 * @return 0 on success, -1 on failure
 */
int dashboard_bridge_publish(IpcChannel* ch, const char* json, size_t len);

/**
 * Open the IPC channel as subscriber with a reassembly callback.
 * Returns NULL if the publisher process has not started yet; caller should retry.
 * @param callback   Called with each fully reassembled dashboard JSON
 * @param user_data  Passed through to callback
 * @return IpcChannel pointer, or NULL if channel not yet available.
 */
IpcChannel* dashboard_bridge_subscriber_open(DashboardJsonCallback callback,
                                              void* user_data);

/**
 * Close the subscriber IPC channel and release all reassembly resources.
 * Stops the channel before freeing reassembly state; the
 * channel drain covers pending and in-progress deliveries
 * (R11), so no delivery can touch freed memory. Must not be
 * called from inside any dashboard delivery callback --
 * own or another subscriber's (refused, channels left
 * running; mutual close from callbacks could deadlock).
 * The callback itself runs outside the reassembly lock and
 * may call ipc_channel_recv_once() for nested delivery --
 * on its own channel, or through another subscriber and
 * back (A->B->A cycle): delivery-stack detection (R12)
 * keeps that from re-taking a delivery lock this thread
 * already holds, identically on POSIX and Windows. At most
 * 16 bridge subscribers may be open
 * concurrently; opening a 17th fails explicitly with NULL.
 * @param ch Subscriber channel from dashboard_bridge_subscriber_open()
 */
void dashboard_bridge_subscriber_close(IpcChannel* ch);

#ifdef __cplusplus
}
#endif

#endif /* DASHBOARD_BRIDGE_H */
