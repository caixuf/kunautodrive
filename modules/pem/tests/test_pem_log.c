#include <pem_log.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glob.h>
#include <fcntl.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

#ifndef PEM_TEST_OUTPUT_DIR
#define PEM_TEST_OUTPUT_DIR "."
#endif

typedef struct {
    PemLog* log;
    uint64_t first_timestamp;
    int failed;
} Writer;

static void* write_records(void* opaque) {
    Writer* writer = (Writer*)opaque;
    const double values[8] = {0};
    for (int i = 0; i < 32; i++) {
        if (pem_log_write(writer->log, PEM_RECORD_TOPIC, 0,
                          writer->first_timestamp + (uint64_t)i,
                          writer->first_timestamp + (uint64_t)i,
                          "concurrent", values, false) != 0) {
            writer->failed = 1;
            break;
        }
    }
    return NULL;
}

int main(void) {
    char base[128];
    snprintf(base, sizeof(base), "%s/kunautodrive_pem_unit_%ld",
             PEM_TEST_OUTPUT_DIR, (long)getpid());
    PemLog log;
    CHECK(PEM_RECORD_SIZE == 168);
    CHECK(PEM_RECORD_CRC_OFFSET == 12);
    CHECK(PEM_RECORD_NAME_OFFSET == 40);
    CHECK(PEM_RECORD_VALUES_OFFSET == 104);
    CHECK(pem_log_open(&log, base, 300, 100 * 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    double values[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 1, 123, 456,
                        "unit_event", values, true) == 0);
    char path[sizeof(log.current_path)];
    snprintf(path, sizeof(path), "%s", log.current_path);
    pem_log_close(&log);

    struct stat st;
    CHECK(stat(path, &st) == 0);
    CHECK(st.st_size == (off_t)PEM_RECORD_SIZE);
    FILE* file = fopen(path, "rb");
    CHECK(file);
    uint8_t record[PEM_RECORD_SIZE];
    CHECK(fread(record, sizeof(record), 1, file) == 1);
    fclose(file);
    CHECK(memcmp(record, "PEM1", 4) == 0);
    CHECK(record[4] == 1 && record[6] == PEM_RECORD_EVENT);
    CHECK(memcmp(record + 40, "unit_event", 10) == 0);
    remove(path);

    CHECK(pem_log_open(&log, base, 300, 1, 8,
                       1024ULL * 1024 * 1024) == 0);
    CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 1000, 2000,
                        "first", values, false) == 0);
    char first_path[sizeof(log.current_path)];
    snprintf(first_path, sizeof(first_path), "%s", log.current_path);
    CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 1001, 2001,
                        "second", values, false) == 0);
    CHECK(strcmp(first_path, log.current_path) != 0);
    char second_path[sizeof(log.current_path)];
    snprintf(second_path, sizeof(second_path), "%s", log.current_path);
    pem_log_close(&log);
    remove(first_path);
    remove(second_path);

    CHECK(pem_log_open(&log, base, 300, 100 * 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 0, 2000, 3000,
                        "restart", values, false) == 0);
    char restart_a[sizeof(log.current_path)];
    snprintf(restart_a, sizeof(restart_a), "%s", log.current_path);
    pem_log_close(&log);
    CHECK(pem_log_open(&log, base, 300, 100 * 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 0, 2001, 3001,
                        "restart", values, false) == 0);
    CHECK(strcmp(restart_a, log.current_path) != 0);
    char restart_b[sizeof(log.current_path)];
    snprintf(restart_b, sizeof(restart_b), "%s", log.current_path);
    pem_log_close(&log);
    remove(restart_a);
    remove(restart_b);

    /* A retention limit removes oldest closed segments before storage grows
     * without bound. The current segment is always retained. */
    CHECK(pem_log_open(&log, base, 300, 1, 2, 1024 * 1024) == 0);
    for (int i = 0; i < 4; i++) {
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 3000 + (uint64_t)i,
                            4000 + (uint64_t)i, "retention", values, false) == 0);
    }
    pem_log_close(&log);
    char pattern[sizeof(base) + 8];
    snprintf(pattern, sizeof(pattern), "%s_*.pem", base);
    glob_t matches;
    memset(&matches, 0, sizeof(matches));
    CHECK(glob(pattern, 0, NULL, &matches) == 0);
    CHECK(matches.gl_pathc == 2);
    for (size_t i = 0; i < matches.gl_pathc; i++) remove(matches.gl_pathv[i]);
    globfree(&matches);

    /* Directory quota is enforced alongside segment count. */
    CHECK(pem_log_open(&log, base, 300, 1, 8, PEM_RECORD_SIZE * 2) == 0);
    for (int i = 0; i < 4; i++) {
        CHECK(pem_log_write(&log, PEM_RECORD_TOPIC, 0, 5000 + (uint64_t)i,
                            6000 + (uint64_t)i, "quota", values, false) == 0);
    }
    pem_log_close(&log);
    memset(&matches, 0, sizeof(matches));
    CHECK(glob(pattern, 0, NULL, &matches) == 0);
    uint64_t retained_bytes = 0;
    for (size_t i = 0; i < matches.gl_pathc; i++) {
        CHECK(stat(matches.gl_pathv[i], &st) == 0);
        retained_bytes += (uint64_t)st.st_size;
        remove(matches.gl_pathv[i]);
    }
    CHECK(retained_bytes <= PEM_RECORD_SIZE * 2);
    globfree(&matches);

    /* Concurrent producers serialize through PemLog's internal writer lock. */
    CHECK(pem_log_open(&log, base, 300, 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    Writer writers[2] = {
        {.log = &log, .first_timestamp = 7000, .failed = 0},
        {.log = &log, .first_timestamp = 8000, .failed = 0},
    };
    pthread_t threads[2];
    CHECK(pthread_create(&threads[0], NULL, write_records, &writers[0]) == 0);
    CHECK(pthread_create(&threads[1], NULL, write_records, &writers[1]) == 0);
    CHECK(pthread_join(threads[0], NULL) == 0);
    CHECK(pthread_join(threads[1], NULL) == 0);
    CHECK(!writers[0].failed && !writers[1].failed);
    char concurrent_path[sizeof(log.current_path)];
    snprintf(concurrent_path, sizeof(concurrent_path), "%s", log.current_path);
    pem_log_close(&log);
    CHECK(stat(concurrent_path, &st) == 0);
    CHECK(st.st_size == (off_t)(64 * PEM_RECORD_SIZE));
    file = fopen(concurrent_path, "rb");
    CHECK(file);
    bool seen_sequence[64] = {false};
    for (int i = 0; i < 64; i++) {
        CHECK(fread(record, sizeof(record), 1, file) == 1);
        uint32_t sequence = (uint32_t)record[PEM_RECORD_SEQUENCE_OFFSET] |
                            ((uint32_t)record[PEM_RECORD_SEQUENCE_OFFSET + 1] << 8) |
                            ((uint32_t)record[PEM_RECORD_SEQUENCE_OFFSET + 2] << 16) |
                            ((uint32_t)record[PEM_RECORD_SEQUENCE_OFFSET + 3] << 24);
        CHECK(sequence < 64 && !seen_sequence[sequence]);
        seen_sequence[sequence] = true;
    }
    fclose(file);
    remove(concurrent_path);


    /* R5: eager segment — unwritable/missing directory fails open,
     * not first write after init reported success. */
    {
        char bad_base[256];
        snprintf(bad_base, sizeof(bad_base),
                 "%s/no_such_dir_%ld/pem", PEM_TEST_OUTPUT_DIR,
                 (long)getpid());
        PemLog bad;
        CHECK(pem_log_open(&bad, bad_base, 300, 1024, 8, 1024) != 0);
        /* Overlong base path rejects instead of truncating. */
        char long_path[600];
        memset(long_path, 'a', sizeof(long_path) - 1);
        long_path[sizeof(long_path) - 1] = '\0';
        CHECK(pem_log_open(&bad, long_path, 300, 1024, 8, 1024) != 0);
    }

    /* R5: critical flag lands in flags bit0 (pem_dump reads it),
     * overlong record name rejects, close reports success rc. */
    CHECK(pem_log_open(&log, base, 300, 100 * 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    /* Eager segment exists before any write. */
    CHECK(stat(log.current_path, &st) == 0 && st.st_size == 0);
    char long_name[80];
    memset(long_name, 'n', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 0, 9000, 9000,
                        long_name, values, false) != 0);
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 0, 9001, 9001,
                        "critical_flag", values, true) == 0);
    char crit_path[sizeof(log.current_path)];
    snprintf(crit_path, sizeof(crit_path), "%s", log.current_path);
    CHECK(pem_log_close(&log) == 0);
    file = fopen(crit_path, "rb");
    CHECK(file);
    CHECK(fread(record, sizeof(record), 1, file) == 1);
    fclose(file);
    /* flags offset: after sequence; layout pinned by static checks
     * above (name at 40, flags two bytes before reserved/name). */
    CHECK((record[PEM_RECORD_FLAGS_OFFSET] & 1u) == 1u);
    remove(crit_path);

    /* R6 eager prune: reopening with a full retention budget must
     * not delete a data segment for the eager empty one; retention
     * bites at first record. Stale empties are cleaned, fresh
     * empties (a peer's eager segment) are left alone. */
    {
        char base2[160];
        snprintf(base2, sizeof(base2), "%s_eager", base);
        CHECK(pem_log_open(&log, base2, 300, 1, 2, 1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 10000, 10000,
                            "d1", values, false) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 10001, 10001,
                            "d2", values, false) == 0);
        CHECK(pem_log_close(&log) == 0);
        char pattern2[sizeof(base2) + 8];
        snprintf(pattern2, sizeof(pattern2), "%s_*.pem", base2);
        memset(&matches, 0, sizeof(matches));
        CHECK(glob(pattern2, 0, NULL, &matches) == 0);
        CHECK(matches.gl_pathc == 2);
        globfree(&matches);
        /* Stale + fresh empty segments next to the data. */
        char stale_empty[sizeof(base2) + 32], fresh_empty[sizeof(base2) + 32];
        snprintf(stale_empty, sizeof(stale_empty),
                 "%s_20000101_000000_000.pem", base2);
        snprintf(fresh_empty, sizeof(fresh_empty),
                 "%s_20990101_000000_000.pem", base2);
        FILE* ef = fopen(stale_empty, "w"); CHECK(ef); fclose(ef);
        ef = fopen(fresh_empty, "w"); CHECK(ef); fclose(ef);
        struct timespec old_ts[2] = {{946684800, 0}, {946684800, 0}};
        CHECK(utimensat(AT_FDCWD, stale_empty, old_ts, 0) == 0);
        CHECK(pem_log_open(&log, base2, 300, 100 * 1024 * 1024, 2,
                           1024 * 1024) == 0);
        /* Eager open: both data segments survive, stale empty gone,
         * fresh empty untouched. */
        CHECK(log.pruned_empty_segments == 1);
        CHECK(stat(stale_empty, &st) != 0);
        CHECK(stat(fresh_empty, &st) == 0);
        memset(&matches, 0, sizeof(matches));
        CHECK(glob(pattern2, 0, NULL, &matches) == 0);
        size_t nonempty = 0;
        for (size_t i = 0; i < matches.gl_pathc; i++) {
            CHECK(stat(matches.gl_pathv[i], &st) == 0);
            if (st.st_size > 0) nonempty++;
        }
        CHECK(nonempty == 2);
        globfree(&matches);
        /* First record: segment counts now, oldest data pruned. */
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 10002, 10002,
                            "d3", values, false) == 0);
        CHECK(log.pruned_segments >= 1);
        CHECK(pem_log_close(&log) == 0);
        memset(&matches, 0, sizeof(matches));
        CHECK(glob(pattern2, 0, NULL, &matches) == 0);
        nonempty = 0;
        for (size_t i = 0; i < matches.gl_pathc; i++) {
            CHECK(stat(matches.gl_pathv[i], &st) == 0);
            if (st.st_size > 0) nonempty++;
            remove(matches.gl_pathv[i]);
        }
        CHECK(nonempty == 2);
        globfree(&matches);
    }

    /* R6 critical 归一: flags bit0 from caller is overridden by the
     * critical argument; other bits pass through. */
    CHECK(pem_log_open(&log, base, 300, 100 * 1024 * 1024, 8,
                       1024ULL * 1024 * 1024) == 0);
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, PEM_FLAG_CRITICAL,
                        11000, 11000, "not_critical", values, false) == 0);
    CHECK(pem_log_write(&log, PEM_RECORD_EVENT, 0x8000,
                        11001, 11001, "critical_hi", values, true) == 0);
    {
        char norm_path[sizeof(log.current_path)];
        snprintf(norm_path, sizeof(norm_path), "%s", log.current_path);
        CHECK(pem_log_close(&log) == 0);
        file = fopen(norm_path, "rb");
        CHECK(file);
        CHECK(fread(record, sizeof(record), 1, file) == 1);
        CHECK((record[PEM_RECORD_FLAGS_OFFSET] & 1u) == 0u);
        CHECK(fread(record, sizeof(record), 1, file) == 1);
        CHECK(record[PEM_RECORD_FLAGS_OFFSET] == 1u);
        CHECK(record[PEM_RECORD_FLAGS_OFFSET + 1] == 0x80u);
        fclose(file);
        remove(norm_path);
    }

    /* R6 close 传播: a mid-run stream failure latches; close must
     * report -1 even though no file remains to close. */
    {
        char dir[160], base3[192];
        snprintf(dir, sizeof(dir), "%s_close_dir", base);
        CHECK(mkdir(dir, 0755) == 0);
        snprintf(base3, sizeof(base3), "%s/pem", dir);
        CHECK(pem_log_open(&log, base3, 300, 1, 8, 1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 12000, 12000,
                            "before", values, false) == 0);
        CHECK(chmod(dir, 0555) == 0);
        /* Rotation cannot create the next segment in a read-only dir. */
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 12001, 12001,
                            "during", values, false) != 0);
        CHECK(chmod(dir, 0755) == 0);
        CHECK(pem_log_close(&log) != 0);
        char pattern3[sizeof(base3) + 8];
        snprintf(pattern3, sizeof(pattern3), "%s_*.pem", base3);
        memset(&matches, 0, sizeof(matches));
        if (glob(pattern3, 0, NULL, &matches) == 0) {
            for (size_t i = 0; i < matches.gl_pathc; i++)
                remove(matches.gl_pathv[i]);
            globfree(&matches);
        }
        rmdir(dir);
    }


    /* R7 H2 ownership: a live peer's stale eager segment must not
     * be unlinked by a same-base opener (flock), and retention must
     * not delete a live peer's data segment either. */
    {
        char base4[160];
        snprintf(base4, sizeof(base4), "%s_peer", base);
        PemLog peer;
        CHECK(pem_log_open(&peer, base4, 300, 100 * 1024 * 1024, 1,
                           1024 * 1024) == 0);
        char peer_path[sizeof(peer.current_path)];
        snprintf(peer_path, sizeof(peer_path), "%s", peer.current_path);
        struct timespec old_ts[2] = {{946684800, 0}, {946684800, 0}};
        CHECK(utimensat(AT_FDCWD, peer_path, old_ts, 0) == 0);
        CHECK(pem_log_open(&log, base4, 300, 100 * 1024 * 1024, 1,
                           1024 * 1024) == 0);
        CHECK(stat(peer_path, &st) == 0);       /* not unlinked */
        CHECK(log.prune_skipped_locked >= 1);
        /* Peer writes into its segment: evidence lands, rc=0. */
        CHECK(pem_log_write(&peer, PEM_RECORD_SYSTEM, 0, 13000, 13000,
                            "peer", values, false) == 0);
        CHECK(utimensat(AT_FDCWD, peer_path, old_ts, 0) == 0);
        /* Our first write triggers retention (max 1): peer's older
         * data segment is locked, must survive. */
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 13001, 13001,
                            "ours", values, false) == 0);
        CHECK(stat(peer_path, &st) == 0 && st.st_size > 0);
        CHECK(pem_log_close(&peer) == 0);
        CHECK(pem_log_close(&log) == 0);
        char pattern4[sizeof(base4) + 8];
        snprintf(pattern4, sizeof(pattern4), "%s_*.pem", base4);
        memset(&matches, 0, sizeof(matches));
        if (glob(pattern4, 0, NULL, &matches) == 0) {
            for (size_t i = 0; i < matches.gl_pathc; i++)
                remove(matches.gl_pathv[i]);
            globfree(&matches);
        }
    }

    /* R7 H2 second layer: own segment unlinked under us. Empty
     * eager segment recovers into a fresh segment rc=0; a data
     * segment recovers too but close reports the loss. */
    {
        char base5[160];
        snprintf(base5, sizeof(base5), "%s_unlinked", base);
        CHECK(pem_log_open(&log, base5, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(unlink(log.current_path) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 14000, 14000,
                            "recovered", values, false) == 0);
        CHECK(log.unlinked_recoveries == 1);
        char rec_path[sizeof(log.current_path)];
        snprintf(rec_path, sizeof(rec_path), "%s", log.current_path);
        CHECK(stat(rec_path, &st) == 0 &&
              st.st_size == (off_t)PEM_RECORD_SIZE);
        CHECK(pem_log_close(&log) == 0);
        remove(rec_path);

        CHECK(pem_log_open(&log, base5, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 14001, 14001,
                            "lost", values, false) == 0);
        CHECK(unlink(log.current_path) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 14002, 14002,
                            "after_loss", values, false) == 0);
        CHECK(log.unlinked_recoveries == 1);
        snprintf(rec_path, sizeof(rec_path), "%s", log.current_path);
        CHECK(stat(rec_path, &st) == 0 &&
              st.st_size == (off_t)PEM_RECORD_SIZE);
        CHECK(pem_log_close(&log) != 0);  /* lost record not clean */
        remove(rec_path);
    }

    /* R7 prune 分账: glob metacharacters in base_path still match
     * own segments; a dangling symlink matching the pattern is a
     * foreign object, not a prune failure poisoning close. */
    {
        char dir[160], base6[224], link_path[288];
        snprintf(dir, sizeof(dir), "%s_d[3]", base);
        CHECK(mkdir(dir, 0755) == 0);
        snprintf(base6, sizeof(base6), "%s/pem", dir);
        snprintf(link_path, sizeof(link_path),
                 "%s/pem_20000101_000000_000.pem", dir);
        CHECK(symlink("nonexistent_target", link_path) == 0);
        CHECK(pem_log_open(&log, base6, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 15000, 15000,
                            "meta", values, false) == 0);
        char meta_path[sizeof(log.current_path)];
        snprintf(meta_path, sizeof(meta_path), "%s", log.current_path);
        CHECK(log.prune_failures == 0);
        CHECK(pem_log_close(&log) == 0);
        CHECK(stat(meta_path, &st) == 0 && st.st_size > 0);
        remove(meta_path);
        unlink(link_path);
        rmdir(dir);
    }

    /* R8 truncation: external truncate of the same inode must not
     * write past a zero hole reporting clean (reviewer probe:
     * write, truncate(path,0), write, close all rc=0 over a
     * corrupt file). Recovery into a fresh segment, loss latched.
     * Truncate-then-close and external append likewise. */
    {
        char base7[160];
        snprintf(base7, sizeof(base7), "%s_truncated", base);
        CHECK(pem_log_open(&log, base7, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 16000, 16000,
                            "before_truncate", values, true) == 0);
        char trunc_path[sizeof(log.current_path)];
        snprintf(trunc_path, sizeof(trunc_path), "%s", log.current_path);
        CHECK(truncate(trunc_path, 0) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 16001, 16001,
                            "after_truncate", values, false) == 0);
        CHECK(log.truncated_recoveries == 1);
        CHECK(strcmp(trunc_path, log.current_path) != 0);
        char rec7[sizeof(log.current_path)];
        snprintf(rec7, sizeof(rec7), "%s", log.current_path);
        CHECK(stat(rec7, &st) == 0 &&
              st.st_size == (off_t)PEM_RECORD_SIZE);
        CHECK(pem_log_close(&log) != 0);  /* truncated record lost */
        remove(trunc_path);
        remove(rec7);

        /* Truncate after last write: close itself must not be clean. */
        CHECK(pem_log_open(&log, base7, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 16002, 16002,
                            "close_truncate", values, true) == 0);
        snprintf(trunc_path, sizeof(trunc_path), "%s", log.current_path);
        CHECK(truncate(trunc_path, 0) == 0);
        CHECK(pem_log_close(&log) != 0);
        remove(trunc_path);

        /* External append (size beyond accounted bytes) is the
         * same integrity break, not free extra evidence. */
        CHECK(pem_log_open(&log, base7, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 16003, 16003,
                            "before_append", values, true) == 0);
        snprintf(trunc_path, sizeof(trunc_path), "%s", log.current_path);
        FILE* af = fopen(trunc_path, "ab");
        CHECK(af);
        CHECK(fwrite("garbage!", 1, 8, af) == 8);
        fclose(af);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 16004, 16004,
                            "after_append", values, false) == 0);
        CHECK(log.truncated_recoveries == 1);
        snprintf(rec7, sizeof(rec7), "%s", log.current_path);
        CHECK(pem_log_close(&log) != 0);
        remove(trunc_path);
        remove(rec7);
    }

    /* R9 batch-window truncation (arch H1 probe): 40 non-critical
     * records inside the 50-record batch window. The writer-owned
     * stdio buffer must keep pending records off disk (only the
     * first record flushed), so flushed accounting is exact and an
     * external truncate below it is detected with loss latched.
     * Truncate exactly to the flushed size loses nothing (pending
     * records are still in the buffer) and must stay clean. */
    {
        char base8[160];
        snprintf(base8, sizeof(base8), "%s_batchwin", base);
        CHECK(pem_log_open(&log, base8, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        for (int i = 0; i < 40; i++)
            CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0,
                                17000 + (uint64_t)i, 17000 + (uint64_t)i,
                                "batch", values, false) == 0);
        char batch_path[sizeof(log.current_path)];
        snprintf(batch_path, sizeof(batch_path), "%s", log.current_path);
        CHECK(stat(batch_path, &st) == 0 &&
              st.st_size == (off_t)PEM_RECORD_SIZE);  /* no auto-flush */
        CHECK(log.flushed_bytes == PEM_RECORD_SIZE);
        CHECK(truncate(batch_path, 0) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 17041, 17041,
                            "after_batch_truncate", values, false) == 0);
        CHECK(log.truncated_recoveries == 1);
        char rec8[sizeof(log.current_path)];
        snprintf(rec8, sizeof(rec8), "%s", log.current_path);
        CHECK(pem_log_close(&log) != 0);  /* flushed record lost */
        remove(batch_path);
        remove(rec8);

        /* Truncate to exactly flushed_bytes: no flushed byte lost,
         * pending buffer writes land contiguously, close clean. */
        CHECK(pem_log_open(&log, base8, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        for (int i = 0; i < 40; i++)
            CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0,
                                17100 + (uint64_t)i, 17100 + (uint64_t)i,
                                "batch", values, false) == 0);
        snprintf(batch_path, sizeof(batch_path), "%s", log.current_path);
        CHECK(truncate(batch_path, (off_t)PEM_RECORD_SIZE) == 0);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 17141, 17141,
                            "batch_tail", values, false) == 0);
        CHECK(log.truncated_recoveries == 0);
        CHECK(pem_log_close(&log) == 0);
        CHECK(stat(batch_path, &st) == 0 &&
              st.st_size == (off_t)(41 * PEM_RECORD_SIZE));
        remove(batch_path);

        /* External append inside the batch window likewise. */
        CHECK(pem_log_open(&log, base8, 300, 100 * 1024 * 1024, 8,
                           1024 * 1024) == 0);
        for (int i = 0; i < 40; i++)
            CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0,
                                17200 + (uint64_t)i, 17200 + (uint64_t)i,
                                "batch", values, false) == 0);
        snprintf(batch_path, sizeof(batch_path), "%s", log.current_path);
        FILE* bf = fopen(batch_path, "ab");
        CHECK(bf);
        CHECK(fwrite("garbage!", 1, 8, bf) == 8);
        fclose(bf);
        CHECK(pem_log_write(&log, PEM_RECORD_SYSTEM, 0, 17241, 17241,
                            "after_batch_append", values, false) == 0);
        CHECK(log.truncated_recoveries == 1);
        snprintf(rec8, sizeof(rec8), "%s", log.current_path);
        CHECK(pem_log_close(&log) != 0);
        remove(batch_path);
        remove(rec8);
    }

    puts("PEM log protocol PASS");
    return 0;
}
