#ifndef FLOWENGINE_PEM_LOG_H
#define FLOWENGINE_PEM_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#if defined(_WIN32)
#include <windows.h>
typedef CRITICAL_SECTION PemLogMutex;
#else
#include <pthread.h>
typedef pthread_mutex_t PemLogMutex;
#endif

#define PEM_RECORD_MAGIC 0x314D4550u
#define PEM_RECORD_VERSION 1u
#define PEM_RECORD_NAME_SIZE 64u
#define PEM_RECORD_VALUE_COUNT 8u
#define PEM_RECORD_SYSTEM 1u
#define PEM_RECORD_TOPIC 2u
#define PEM_RECORD_HEALTH 3u
#define PEM_RECORD_EVENT 4u
#define PEM_RECORD_BUSINESS 5u
/* flags bit0 is owned by pem_log_write's `critical` argument (⑯ R6
 * critical 归一): callers must not set it via `flags` — the writer
 * clears it and re-derives it from `critical`, so the on-disk mark
 * and the fsync decision can never disagree. Other flag bits pass
 * through unchanged. */
#define PEM_FLAG_CRITICAL 1u

/* Layout is shared with tools/pem_dump.py through include/pem_log_layout.def. */
typedef struct {
#define PEM_FIELD(name, size) uint8_t name[size];
#include "pem_log_layout.def"
#undef PEM_FIELD
} PemRecordLayout;

#define PEM_RECORD_SIZE ((size_t)sizeof(PemRecordLayout))
#define PEM_RECORD_MAGIC_OFFSET offsetof(PemRecordLayout, magic)
#define PEM_RECORD_VERSION_OFFSET offsetof(PemRecordLayout, version)
#define PEM_RECORD_TYPE_OFFSET offsetof(PemRecordLayout, type)
#define PEM_RECORD_SIZE_OFFSET offsetof(PemRecordLayout, size)
#define PEM_RECORD_CRC_OFFSET offsetof(PemRecordLayout, crc32)
#define PEM_RECORD_MONOTONIC_OFFSET offsetof(PemRecordLayout, monotonic_us)
#define PEM_RECORD_REALTIME_OFFSET offsetof(PemRecordLayout, realtime_us)
#define PEM_RECORD_SEQUENCE_OFFSET offsetof(PemRecordLayout, sequence)
#define PEM_RECORD_FLAGS_OFFSET offsetof(PemRecordLayout, flags)
#define PEM_RECORD_NAME_OFFSET offsetof(PemRecordLayout, name)
#define PEM_RECORD_VALUES_OFFSET offsetof(PemRecordLayout, values)

/*
 * PemLog is safe for concurrent writes, but callers must stop writers before
 * pem_log_close(). Records are serialized through one lock and preserve write
 * order. Prefer one monitor-owned writer so a slow filesystem cannot block
 * unrelated worker threads.
 */
typedef struct {
    FILE* file;
    char base_path[512];
    char current_path[576];
    uint64_t opened_us;
    uint64_t bytes_written;
    uint64_t rotate_us;
    uint64_t rotate_bytes;
    uint64_t max_total_bytes;
    uint64_t last_flush_us;
    uint32_t sequence;
    uint32_t record_sequence;
    uint32_t pending_records;
    uint32_t max_segments;
    /* Retention/durability accounting (⑯ R6): prune failures and
     * stream failures latch here instead of vanishing; pem_log_close
     * reports -1 if either is non-zero, even when the stream already
     * failed earlier and there is no file left to close. */
    uint64_t pruned_segments;
    uint64_t pruned_empty_segments;
    uint64_t prune_failures;
    /* Segments prune skipped because a live peer writer holds the
     * segment flock (⑯ R7 ownership), and times this writer found
     * its own segment unlinked/replaced and recovered into a fresh
     * one. Neither is a failure by itself; lost records latch
     * stream_failed instead. */
    uint64_t prune_skipped_locked;
    uint64_t unlinked_recoveries;
    /* Times this writer found its segment externally truncated
     * (same inode, size below the flushed byte count, ⑯ R8):
     * recovered into a fresh segment, loss latched stream_failed.
     * Struct layout grew — out-of-tree users must recompile. */
    uint64_t truncated_recoveries;
    /* Exact flushed byte count for the current segment (⑯ R9):
     * segment_state compares on-disk size against this, not a
     * pending-derived range. The writer owns a stdio buffer larger
     * than the batch window, so pending records truly have not
     * reached the fd yet and flushed_bytes is the whole on-disk
     * truth. Struct layout grew — out-of-tree users must recompile.
     * Integrity boundary is size+inode, not content: a same-size
     * in-place content replacement is not detected here; the dump
     * side CRC catches the corrupted records. */
    uint64_t flushed_bytes;
    char* io_buffer;  /* owned stdio buffer, freed with the segment */
    bool stream_failed;
    PemLogMutex mutex;
    bool mutex_initialized;
} PemLog;

#ifdef __cplusplus
extern "C" {
#endif

/* Eagerly creates the first segment (⑯ R5): an unwritable/nonexistent
 * directory fails here, not at first write after init reported success.
 * Overlong paths are rejected, never truncated to a different stream.
 * The eager empty segment does not count toward retention and opening
 * never prunes data segments (⑯ R6 eager prune): a restart loop must
 * not eat recorded history one segment per restart before any new
 * record lands. Retention is enforced once the segment carries data
 * (first write / rotation); stale empty segments older than 60s are
 * cleaned up then. Segment ownership is an flock held by the writer
 * for the segment's whole life (⑯ R7): prune never unlinks a
 * segment a live peer owns, whatever its age, and a writer whose
 * segment was unlinked/replaced/externally truncated under it
 * recovers into a fresh segment (latching stream_failed if records
 * were lost) instead of writing into an unlinked inode or past a
 * truncation hole and reporting success (⑯ R8). Windows
 * has neither flock nor inode checks yet — same-base multi-writer
 * there is unprotected and must not be configured. */
int pem_log_open(PemLog* log, const char* path, uint64_t rotate_sec,
                 uint64_t rotate_bytes, uint32_t max_segments,
                 uint64_t max_total_bytes);
int pem_log_write(PemLog* log, uint16_t type, uint16_t flags,
                  uint64_t monotonic_us, uint64_t realtime_us,
                  const char* name, const double values[8], bool critical);
/* Flush+fsync+close; returns 0 only if all three succeeded (⑯ R5:
 * close errors were silently ignored, last records could vanish)
 * and no earlier write/rotation/prune failure latched (⑯ R6 close
 * 传播: a stream that failed mid-run has no file left, but close
 * must still report the loss instead of returning clean). Callers
 * must check the return value. */
int pem_log_close(PemLog* log);

#ifdef __cplusplus
}
#endif

#endif
