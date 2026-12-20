#include <pem_log.h>

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#define PEM_FSYNC _commit
#define PEM_FILENO _fileno
#else
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#define PEM_FSYNC fsync
#define PEM_FILENO fileno
#endif

#define PEM_BATCH_RECORDS 50u
#define PEM_FLUSH_INTERVAL_US 1000000ULL
/* Writer-owned stdio buffer (⑯ R9 H1): must exceed the whole batch
 * window (50 records x 168B = 8400B) so stdio never auto-flushes
 * behind the accounting. The R8 segment_state lower bound assumed
 * pending records were still in the stdio buffer, but the default
 * ~4KB buffer auto-flushed first: 40 non-critical records had
 * 4264B on disk while pending claimed 39 unflushed, so an external
 * truncate to 168B passed the size window and write/close both
 * reported clean over a zero hole. With this buffer, bytes reach
 * the fd only at explicit fflush points and flushed_bytes is exact. */
#define PEM_IO_BUFFER_SIZE 16384u
/* Total flock wait budget across segment name attempts (⑯ R9):
 * per-name 100ms x 1000 attempts let a hostile/faulty peer stall
 * open for ~100s. Fail closed, but bounded and documented. */
#define PEM_FLOCK_BUDGET_MS 2000ULL

/* 宿主单调钟（独立库，不链接 clock_service）：flock 等待预算量的是
 * 真实流逝，caller/sim 时钟暂停或回放时不得让预算永不过期/瞬间过期。
 * clock-service-gate 因此只扫 modules/adas_nodes（节点插件面）。 */
static uint64_t pem_monotonic_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#endif
}

/* fclose + release the owned stdio buffer (setvbuf buffer must
 * outlive the stream and be freed only after fclose). */
static int pem_close_file(PemLog* log) {
    int rc = 0;
    if (log->file) {
        if (fclose(log->file) != 0) rc = -1;
        log->file = NULL;
    }
    free(log->io_buffer);
    log->io_buffer = NULL;
    return rc;
}

static void put_u16_le(uint8_t* dst, uint16_t value) {
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
}

static void put_u32_le(uint8_t* dst, uint32_t value) {
    for (int i = 0; i < 4; i++) dst[i] = (uint8_t)(value >> (8 * i));
}

static void put_u64_le(uint8_t* dst, uint64_t value) {
    for (int i = 0; i < 8; i++) dst[i] = (uint8_t)(value >> (8 * i));
}

static uint32_t crc32_bytes(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static int pem_mutex_init(PemLog* log) {
#if defined(_WIN32)
    InitializeCriticalSection(&log->mutex);
    return 0;
#else
    return pthread_mutex_init(&log->mutex, NULL);
#endif
}

static void pem_mutex_destroy(PemLog* log) {
#if defined(_WIN32)
    DeleteCriticalSection(&log->mutex);
#else
    pthread_mutex_destroy(&log->mutex);
#endif
    log->mutex_initialized = false;
}

static void pem_mutex_lock(PemLog* log) {
#if defined(_WIN32)
    EnterCriticalSection(&log->mutex);
#else
    pthread_mutex_lock(&log->mutex);
#endif
}

static void pem_mutex_unlock(PemLog* log) {
#if defined(_WIN32)
    LeaveCriticalSection(&log->mutex);
#else
    pthread_mutex_unlock(&log->mutex);
#endif
}

#if !defined(_WIN32)
static int sync_parent_dir(const char* path) {
    char directory[512];
    if (snprintf(directory, sizeof(directory), "%s", path) >= (int)sizeof(directory))
        return -1;
    char* slash = strrchr(directory, '/');
    if (!slash) return 0;
    if (slash == directory) slash[1] = '\0';
    else *slash = '\0';
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    int fd = open(directory, flags);
    if (fd < 0) return -1;
    int rc = PEM_FSYNC(fd);
    close(fd);
    return rc;
}

typedef struct {
    char* path;
    uint64_t size;
    time_t mtime;
} PemSegment;

static int compare_segments(const void* lhs, const void* rhs) {
    const PemSegment* a = (const PemSegment*)lhs;
    const PemSegment* b = (const PemSegment*)rhs;
    if (a->mtime != b->mtime) return a->mtime < b->mtime ? -1 : 1;
    return strcmp(a->path, b->path);
}

/* Empty segments younger than this may be another process's eager
 * segment that has not taken its first record yet. Age alone is not
 * ownership (⑯ R7 H2): a live peer idle >60s had its eager segment
 * unlinked by a same-base opener and then wrote/closed rc=0 into an
 * unlinked inode — evidence silently gone. Ownership is now the
 * flock the writer holds on its segment for its whole life (taken
 * in open_segment); prune only unlinks a segment it can lock
 * itself, i.e. one no live writer owns. The 60s threshold remains
 * as the residue-cleanup gate for unlocked empties. */
#define PEM_EMPTY_SEGMENT_STALE_SEC 60

/* Unlink `path` only if no live writer holds its flock. The lock is
 * held across the inode re-check + unlink so a peer cannot slip in
 * between. Return codes are split (⑯ R8: prune_skipped_locked used
 * to absorb every skip, misleading the quota diagnosis and stalling
 * retention when the oldest segment had simply vanished):
 *   1 deleted; 0 locked by a live peer (only this counts as
 *   prune_skipped_locked); 2 vanished (ENOENT — retention may move
 *   on to the next segment); 3 changed under us (path replaced, or
 *   no longer stale-empty — not ours to judge, not locked);
 *  -1 real failure. When require_stale_empty is set, the segment
 * must still be empty and stale under the lock. */
static int unlink_segment_if_unlocked(const char* path,
                                      bool require_stale_empty,
                                      time_t now) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? 2 : -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        return saved == EWOULDBLOCK ? 0 : -1;
    }
    struct stat fst, pst;
    int rc = -1;
    if (fstat(fd, &fst) != 0) goto done;
    if (lstat(path, &pst) != 0) {
        rc = errno == ENOENT ? 2 : -1;
        goto done;
    }
    if (fst.st_ino != pst.st_ino || fst.st_dev != pst.st_dev) {
        rc = 3;  /* path was replaced; the new file is not ours to judge */
        goto done;
    }
    if (require_stale_empty &&
        (fst.st_size != 0 ||
         now - fst.st_mtime < PEM_EMPTY_SEGMENT_STALE_SEC)) {
        rc = 3;  /* gained data / refreshed under us: not locked */
        goto done;
    }
    rc = unlink(path) == 0 ? 1 : (errno == ENOENT ? 2 : -1);
done:
    close(fd);  /* releases the flock */
    return rc;
}

static void prune_segments(PemLog* log, bool enforce_retention) {
    if (log->max_segments == 0 && log->max_total_bytes == 0 && enforce_retention) return;
    /* Escape glob metacharacters in base_path (⑯ R7): a base like
     * "d[3]/pem" matched nothing, retention silently never ran and
     * every close reported prune failure. */
    char pattern[sizeof(log->base_path) * 2 + 8];
    size_t plen = 0;
    for (const char* c = log->base_path; *c; c++) {
        if (strchr("\\*?[", *c)) {
            if (plen + 2 >= sizeof(pattern)) { log->prune_failures++; return; }
            pattern[plen++] = '\\';
        }
        if (plen + 1 >= sizeof(pattern)) { log->prune_failures++; return; }
        pattern[plen++] = *c;
    }
    if (snprintf(pattern + plen, sizeof(pattern) - plen, "_*.pem") >=
        (int)(sizeof(pattern) - plen)) {
        log->prune_failures++;
        return;
    }

    glob_t matches;
    memset(&matches, 0, sizeof(matches));
    int glob_rc = glob(pattern, 0, NULL, &matches);
    if (glob_rc != 0) {
        /* GLOB_NOMATCH cannot happen (current segment exists); any
         * failure means retention state is unknown, not clean. */
        log->prune_failures++;
        globfree(&matches);
        return;
    }
    PemSegment* segments = calloc(matches.gl_pathc, sizeof(*segments));
    if (!segments) {
        log->prune_failures++;
        globfree(&matches);
        return;
    }

    const time_t now = time(NULL);
    size_t count = 0;
    uint64_t total = 0;
    for (size_t i = 0; i < matches.gl_pathc; i++) {
        struct stat st;
        if (lstat(matches.gl_pathv[i], &st) != 0) {
            /* Vanished under us is a race, not a failure; anything
             * else means retention state is unknown (⑯ R7 分账). */
            if (errno != ENOENT) log->prune_failures++;
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            /* Symlink/foreign object matching the pattern is not a
             * segment we wrote: never follow, never delete, and do
             * not poison close for it (⑯ R7: a dangling symlink
             * used to latch prune_failures and fail every close
             * while the evidence was intact). */
            continue;
        }
        bool is_current = strcmp(matches.gl_pathv[i], log->current_path) == 0;
        if (st.st_size == 0 && !is_current) {
            /* Empty segments carry no evidence and never count
             * toward retention (⑯ R6 eager prune). Clean up stale
             * ones; fresh ones may be a peer's eager segment. */
            if (now - st.st_mtime >= PEM_EMPTY_SEGMENT_STALE_SEC) {
                int rc = unlink_segment_if_unlocked(matches.gl_pathv[i],
                                                    true, now);
                if (rc == 1)
                    log->pruned_empty_segments++;
                else if (rc == 0)
                    log->prune_skipped_locked++;  /* live peer's eager segment */
                else if (rc == 2 || rc == 3) {
                    /* vanished/changed (⑯ R9): peer deleted or
                     * refreshed it first — not deleted by us, not
                     * locked, not a failure. rc>0 used to count
                     * these as pruned_empty_segments, contradicting
                     * the R8 split-accounting comment. */
                } else
                    log->prune_failures++;
            }
            continue;
        }
        if (is_current && log->bytes_written == 0) {
            /* Our own eager segment before its first record: it
             * must not evict a data segment. Retention starts
             * counting it once it carries data (first write
             * re-runs prune). */
            continue;
        }
        segments[count].path = matches.gl_pathv[i];
        segments[count].size = (uint64_t)st.st_size;
        segments[count].mtime = st.st_mtime;
        total += segments[count].size;
        count++;
    }
    if (!enforce_retention) {
        /* Eager open: stale-empty cleanup above only. Deleting data
         * segments here would let a restart loop eat history before
         * any new record lands (⑯ R6 eager prune). */
        free(segments);
        globfree(&matches);
        return;
    }
    qsort(segments, count, sizeof(*segments), compare_segments);
    /* Reserve one segment's configured budget before writing the new segment.
     * This keeps a quota from being exceeded only after the next rotation. */
    uint64_t quota_before_write = log->max_total_bytes;
    if (quota_before_write > log->rotate_bytes)
        quota_before_write -= log->rotate_bytes;
    for (size_t i = 0; i < count; i++) {
        bool too_many = log->max_segments > 0 && count > log->max_segments;
        bool too_large = log->max_total_bytes > 0 && total > quota_before_write;
        if (!too_many && !too_large) break;
        if (strcmp(segments[i].path, log->current_path) == 0) continue;
        int rc = unlink_segment_if_unlocked(segments[i].path, false, now);
        if (rc == 2) {
            /* Oldest already vanished (peer retention beat us):
             * it no longer counts toward quota — move on instead
             * of stalling retention until the next prune (⑯ R8). */
            total -= segments[i].size;
            count--;
            continue;
        }
        if (rc == 3) {
            /* Path replaced under us: the new file's ownership is
             * unknown, oldest-first order forbids deleting newer
             * evidence instead. Stop, but do not call it locked. */
            break;
        }
        if (rc == 0) {
            /* Oldest segment is held by a live peer writer: never
             * unlink under it (its records would land in an
             * unlinked inode). Oldest-first order also forbids
             * deleting newer evidence instead; retention resumes
             * once the peer closes. Counted, not a failure. */
            log->prune_skipped_locked++;
            break;
        }
        if (rc < 0) {
            /* Oldest-first order is the retention contract: if the
             * oldest cannot be removed, stop instead of deleting
             * newer evidence to make the numbers fit, and latch
             * the failure for close/health to report. */
            log->prune_failures++;
            break;
        }
        log->pruned_segments++;
        total -= segments[i].size;
        count--;
    }
    free(segments);
    globfree(&matches);
}
#else
/* Windows package builds do not include node plugins yet. Keep the API
 * explicit here rather than silently pretending retention is configured. */
static void prune_segments(PemLog* log, bool enforce_retention) {
    (void)log;
    (void)enforce_retention;
}
#endif

static int open_segment(PemLog* log, uint64_t now_us, bool eager_initial) {
    time_t now = time(NULL);
    struct tm tm_now;
#if defined(_WIN32)
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm_now);
    int fd = -1;
    uint64_t flock_deadline_ms = pem_monotonic_ms() + PEM_FLOCK_BUDGET_MS;
    for (uint32_t attempt = 0; attempt < 1000; attempt++) {
        snprintf(log->current_path, sizeof(log->current_path), "%s_%s_%03u.pem",
                 log->base_path, stamp, log->sequence++);
#if defined(_WIN32)
        fd = _open(log->current_path, O_CREAT | O_EXCL | O_WRONLY | O_BINARY,
                   _S_IREAD | _S_IWRITE);
#else
        fd = open(log->current_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
#endif
        if (fd < 0) {
            if (errno != EEXIST) return -1;
            continue;
        }
#if !defined(_WIN32)
        /* Ownership lock for the segment's whole life (⑯ R7 H2):
         * prune in any same-base process must prove no live writer
         * owns a segment before unlinking it. Creation window
         * (⑯ R8): between our O_EXCL create and flock, a peer prune
         * can open+lock the fresh empty segment first. That holder
         * re-checks stale-empty under its lock, sees a fresh file,
         * and releases without unlinking — so retry briefly instead
         * of failing open. If the lock stays held, abandon this
         * name WITHOUT unlinking: the path may be the peer's locked
         * file (or already replaced), and unlinking it was the old
         * bug. The empty residue is stale-cleaned later. */
        bool locked = false;
        for (int spin = 0; spin < 100; spin++) {
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) { locked = true; break; }
            if (errno != EWOULDBLOCK) break;
            if (pem_monotonic_ms() >= flock_deadline_ms) break;
            struct timespec pause_ts = {0, 1000000};  /* 1ms, <=100ms/name */
            nanosleep(&pause_ts, NULL);
        }
        if (!locked) {
            close(fd);
            fd = -1;
            /* Total budget across names (⑯ R9): a peer grabbing
             * every fresh name must not stall open ~100s. */
            if (pem_monotonic_ms() >= flock_deadline_ms) return -1;
            continue;  /* try the next sequence name, never unlink */
        }
#endif
        break;
    }
    if (fd < 0) return -1;
#if defined(_WIN32)
    log->file = _fdopen(fd, "wb");
#else
    log->file = fdopen(fd, "wb");
#endif
    if (!log->file) {
#if defined(_WIN32)
        _close(fd);
#else
        close(fd);
#endif
        return -1;
    }
    /* Owned buffer larger than the batch window (⑯ R9 H1, see
     * PEM_IO_BUFFER_SIZE). setvbuf failure is fatal: falling back
     * to the default buffer would silently break flushed_bytes. */
    log->io_buffer = (char*)malloc(PEM_IO_BUFFER_SIZE);
    if (!log->io_buffer ||
        setvbuf(log->file, log->io_buffer, _IOFBF, PEM_IO_BUFFER_SIZE) != 0) {
#if !defined(_WIN32)
        struct stat fst, pst;
        bool ours = fstat(PEM_FILENO(log->file), &fst) == 0 &&
                    stat(log->current_path, &pst) == 0 &&
                    fst.st_ino == pst.st_ino && fst.st_dev == pst.st_dev;
        pem_close_file(log);
        if (ours) unlink(log->current_path);
#else
        pem_close_file(log);
#endif
        return -1;
    }
    log->opened_us = now_us;
    log->bytes_written = 0;
    log->flushed_bytes = 0;
    log->pending_records = 0;
    log->last_flush_us = now_us;
#if !defined(_WIN32)
    /* fsync the directory after O_EXCL creation so a critical record's file
     * name survives an abrupt power loss as well as its contents. */
    if (sync_parent_dir(log->current_path) != 0) {
        /* Unlink only if the path still names our inode (⑯ R8):
         * a replaced path is someone else's file. */
        struct stat fst, pst;
        bool ours = fstat(PEM_FILENO(log->file), &fst) == 0 &&
                    stat(log->current_path, &pst) == 0 &&
                    fst.st_ino == pst.st_ino && fst.st_dev == pst.st_dev;
        pem_close_file(log);
        if (ours) unlink(log->current_path);
        return -1;
    }
#endif
    prune_segments(log, !eager_initial);
    return 0;
}

static int fail_stream(PemLog* log) {
    /* Latch the loss (⑯ R6 close 传播): after this there may be no
     * file left for pem_log_close to fail on, but close must still
     * report that records were lost. */
    log->stream_failed = true;
    if (pem_close_file(log) != 0) log->stream_failed = true;
    log->pending_records = 0;
    return -1;
}

#if !defined(_WIN32)
/* Segment integrity states (⑯ R7 H2 + R8 truncation). */
enum {
    PEM_SEGMENT_INTACT = 0,
    PEM_SEGMENT_PATH_LOST = 1,   /* unlinked or replaced */
    PEM_SEGMENT_TRUNCATED = 2,   /* same inode, size shrank/grew */
};

/* The segment path must still name the inode we hold open, at the
 * size our writes account for. Unlinked/replaced: writing on lands
 * records in an unlinked inode and reports success. Externally
 * truncated (same inode, e.g. operator truncate(path,0)): the
 * stdio offset stays put, the next fwrite leaves a zero hole, and
 * write/close both reported clean over a corrupt file (⑯ R8,
 * reviewer probe). On-disk size must equal flushed_bytes exactly
 * (⑯ R9): the writer-owned stdio buffer exceeds the batch window,
 * so pending records provably have not reached the fd and nothing
 * beyond flushed_bytes can be ours. The R8 pending-derived range
 * was unsound because the default stdio buffer auto-flushed inside
 * the batch window. Same-size in-place content replacement is
 * outside this size+inode boundary; dump-side CRC catches it. */
static int segment_state(PemLog* log) {
    struct stat fst, pst;
    if (fstat(PEM_FILENO(log->file), &fst) != 0)
        return PEM_SEGMENT_PATH_LOST;
    if (stat(log->current_path, &pst) != 0)
        return PEM_SEGMENT_PATH_LOST;
    if (fst.st_ino != pst.st_ino || fst.st_dev != pst.st_dev)
        return PEM_SEGMENT_PATH_LOST;
    if (fst.st_size < 0 || (uint64_t)fst.st_size != log->flushed_bytes)
        return PEM_SEGMENT_TRUNCATED;
    return PEM_SEGMENT_INTACT;
}
#endif

static int rotate_if_needed(PemLog* log, uint64_t now_us) {
#if !defined(_WIN32)
    int seg_state = log->file ? segment_state(log) : PEM_SEGMENT_INTACT;
    if (seg_state != PEM_SEGMENT_INTACT) {
        /* Recover into a fresh segment so future evidence lands.
         * Records already in the lost/truncated segment are gone
         * from the evidence directory: latch stream_failed so
         * close reports -1 instead of clean. An empty eager
         * segment loses nothing and recovers silently-but-counted. */
        bool lost = log->bytes_written > 0;
        pem_close_file(log);
        log->pending_records = 0;
        if (lost) log->stream_failed = true;
        if (seg_state == PEM_SEGMENT_TRUNCATED)
            log->truncated_recoveries++;
        else
            log->unlinked_recoveries++;
        if (open_segment(log, now_us, false) != 0) {
            log->stream_failed = true;
            return -1;
        }
        return 0;
    }
#endif
    if (!log->file) {
        if (open_segment(log, now_us, false) != 0) {
            log->stream_failed = true;
            return -1;
        }
        return 0;
    }
    /* Eager segment from pem_log_open has opened_us==0: adopt the first
     * writer's monotonic clock instead of rotating immediately (caller
     * clocks may be sim time, unrelated to wall/monotonic host time). */
    if (log->opened_us == 0) {
        log->opened_us = now_us;
        log->last_flush_us = now_us;
        return 0;
    }
    /* Caller clock going backwards (sim reset, two producers with
     * skewed clocks) must not underflow into an instant rotation
     * (⑯ R7, ASAN concurrent-writer probe: 63+1 split). */
    bool by_time = log->rotate_us > 0 && now_us >= log->opened_us &&
                   now_us - log->opened_us >= log->rotate_us;
    bool by_size = log->rotate_bytes > 0 && log->bytes_written >= log->rotate_bytes;
    if (!by_time && !by_size) return 0;
    if (fflush(log->file) != 0 || PEM_FSYNC(PEM_FILENO(log->file)) != 0)
        return fail_stream(log);
    log->flushed_bytes = log->bytes_written;
    if (pem_close_file(log) != 0)
        return fail_stream(log);
    log->pending_records = 0;
    if (open_segment(log, now_us, false) != 0) {
        log->stream_failed = true;
        return -1;
    }
    return 0;
}

int pem_log_open(PemLog* log, const char* path, uint64_t rotate_sec,
                 uint64_t rotate_bytes, uint32_t max_segments,
                 uint64_t max_total_bytes) {
    if (!log || !path || !path[0]) return -1;
    /* Reject instead of truncating: a truncated base path silently
     * writes a different stream than configured (⑯ R5). Segment names
     * append "_YYYYMMDD_HHMMSS_NNN.pem" (21 chars) to base_path. */
    if (strlen(path) >= sizeof(log->base_path) ||
        strlen(path) + 21 >= sizeof(log->current_path))
        return -1;
    if (rotate_sec > UINT64_MAX / 1000000ULL) return -1;
    memset(log, 0, sizeof(*log));
    if (pem_mutex_init(log) != 0) return -1;
    log->mutex_initialized = true;
    snprintf(log->base_path, sizeof(log->base_path), "%s", path);
    log->rotate_us = rotate_sec * 1000000ULL;
    log->rotate_bytes = rotate_bytes;
    log->max_segments = max_segments;
    log->max_total_bytes = max_total_bytes;
    /* Eager first segment (⑯ R5, audit H5): path unwritable or parent
     * missing fails open/init/health now, not at first drain after
     * init already reported success. opened_us stays 0 until first
     * write adopts the caller clock (see rotate_if_needed). */
    if (open_segment(log, 0, true) != 0) {
        pem_mutex_destroy(log);
        return -1;
    }
    return 0;
}

int pem_log_write(PemLog* log, uint16_t type, uint16_t flags,
                  uint64_t monotonic_us, uint64_t realtime_us,
                  const char* name, const double values[8], bool critical) {
    if (!log || !log->mutex_initialized || !name || !values) return -1;
    /* Overlong names reject, never truncate-collide two streams into
     * one record name (⑯ R5). */
    if (strnlen(name, PEM_RECORD_NAME_SIZE) >= PEM_RECORD_NAME_SIZE)
        return -1;
    pem_mutex_lock(log);
    int rc = -1;
    if (rotate_if_needed(log, monotonic_us) != 0) goto done;

    uint8_t record[PEM_RECORD_SIZE] = {0};
    put_u32_le(record + PEM_RECORD_MAGIC_OFFSET, PEM_RECORD_MAGIC);
    put_u16_le(record + PEM_RECORD_VERSION_OFFSET, PEM_RECORD_VERSION);
    put_u16_le(record + PEM_RECORD_TYPE_OFFSET, type);
    put_u32_le(record + PEM_RECORD_SIZE_OFFSET, (uint32_t)PEM_RECORD_SIZE);
    put_u64_le(record + PEM_RECORD_MONOTONIC_OFFSET, monotonic_us);
    put_u64_le(record + PEM_RECORD_REALTIME_OFFSET, realtime_us);
    put_u32_le(record + PEM_RECORD_SEQUENCE_OFFSET, log->record_sequence++);
    /* critical 落盘到 flags bit0（⑯ R5）：pem_dump 以 flags&1 读
     * critical，旧 writer 只 fsync 不落标记，事故分析读数误导。
     * bit0 单源归一（⑯ R6）：清掉调用方 flags 里的 bit0，只认
     * critical 参数——否则 flags=1/critical=false 的记录读回
     * critical 却没 fsync，标记与耐久口径分叉。 */
    put_u16_le(record + PEM_RECORD_FLAGS_OFFSET,
               (uint16_t)((flags & ~PEM_FLAG_CRITICAL) |
                          (critical ? PEM_FLAG_CRITICAL : 0u)));
    size_t name_len = strnlen(name, PEM_RECORD_NAME_SIZE - 1);
    memcpy(record + PEM_RECORD_NAME_OFFSET, name, name_len);
    for (size_t i = 0; i < PEM_RECORD_VALUE_COUNT; i++) {
        uint64_t bits = 0;
        memcpy(&bits, &values[i], sizeof(bits));
        put_u64_le(record + PEM_RECORD_VALUES_OFFSET + (size_t)i * sizeof(bits), bits);
    }
    put_u32_le(record + PEM_RECORD_CRC_OFFSET, crc32_bytes(record, sizeof(record)));

    bool first_record_in_segment = log->bytes_written == 0;
    if (fwrite(record, sizeof(record), 1, log->file) != 1)
        goto failed;
    log->bytes_written += sizeof(record);
    log->pending_records++;
    if (critical || first_record_in_segment ||
        log->pending_records >= PEM_BATCH_RECORDS ||
        (monotonic_us >= log->last_flush_us &&
         monotonic_us - log->last_flush_us >= PEM_FLUSH_INTERVAL_US)) {
        if (fflush(log->file) != 0) goto failed;
        log->flushed_bytes = log->bytes_written;
        log->pending_records = 0;
        log->last_flush_us = monotonic_us;
        /* First record in a segment is fsynced before retention
         * may delete the oldest segment for it: never trade durable
         * evidence for a record still only in the stdio buffer. */
        if ((critical || first_record_in_segment) &&
            PEM_FSYNC(PEM_FILENO(log->file)) != 0) goto failed;
    }
    if (first_record_in_segment) {
        /* The eager/rotated segment now carries durable data and
         * starts counting toward retention (⑯ R6 eager prune). */
        prune_segments(log, true);
    }
    rc = 0;
    goto done;

failed:
    fail_stream(log);
done:
    pem_mutex_unlock(log);
    return rc;
}

int pem_log_close(PemLog* log) {
    if (!log || !log->mutex_initialized) return -1;
    int rc = 0;
    pem_mutex_lock(log);
    if (log->file) {
#if !defined(_WIN32)
        /* Data segment unlinked/replaced/truncated since the last
         * write: the evidence is not intact in the directory,
         * close must not report clean (⑯ R7 H2, R8 truncation).
         * Empty eager segment: nothing was lost. */
        if (log->bytes_written > 0 &&
            segment_state(log) != PEM_SEGMENT_INTACT) rc = -1;
#endif
        /* Errors are reported, not swallowed (⑯ R5): a failed final
         * flush/fsync/close means tail records may not be durable. */
        if (fflush(log->file) != 0) rc = -1;
        else log->flushed_bytes = log->bytes_written;
        if (PEM_FSYNC(PEM_FILENO(log->file)) != 0) rc = -1;
        if (pem_close_file(log) != 0) rc = -1;
    }
    if (log->stream_failed || log->prune_failures > 0) rc = -1;
    pem_mutex_unlock(log);
    pem_mutex_destroy(log);
    return rc;
}
