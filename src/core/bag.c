/**
 * bag.c — 消息录制与回放实现 (v5 格式，记录完整性契约)
 *
 * 文件格式 v5（LE-only）：
 *   [Header: magic(4B)|version(4B)|msg_count(8B)|duration_us(8B)|
 *            index_offset(8B)|flags(4B)|records_crc32(4B)|
 *            header_crc32(4B)|reserved(20B)] — 64 bytes total
 *   [Records: type_id(4B)|schema_hash(4B)|schema_ver(1B)|endian(1B)|ts(8B)|topic_len(1B)|
 *             topic(N)|data_size(4B)|data(N)] × msg_count
 *   [Index: entry_count(8B)|entries[topic(64B)|count(8B)|first_off(8B)|last_off(8B)|
 *            type_id(4B)|schema_hash(4B)|schema_ver(1B)]|
 *            crc32(4B)] — IEEE CRC-32 覆盖 entry_count+entries 全部字节；
 *            records_crc32 覆盖记录区、header_crc32 覆盖 header（自身按 0）。
 *
 * 兼容：v3 旧 writer 索引条目漏写 schema_hash 且 CRC 写死 0（写读错位），
 * reader 按其实际布局（93B/条目）解析、索引 schema_hash 按 0，旧文件可读回；
 * v2 record 与索引均无 schema_hash；未知 version/截断/CRC 不符显式失败。
 * msg_count 只计真落盘记录；enqueued/written/dropped 三计数见 BagWriterStats。
 */

#include "bag.h"
#include "clock_service.h"
#include "serializer.h"
#include "error_codes.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <inttypes.h>
#include <limits.h>
#include <errno.h>
#if !defined(_WIN32)
#include <fcntl.h>
#else
#include <io.h>
#endif

/* ── 文件格式常量 ──────────────────────────────────────────── */

#define BAG_MAGIC        0x5F424C46u  /* "FLB_" in LE */

#define BAG_VERSION      5  /* v5: records+header CRC, incomplete flags, salvage */
#define BAG_HEADER_SIZE  64
#define BAG_RESERVED_SIZE 32
#define BAG_INDEX_ENTRY_TOPIC_LEN 64

/* ── Index entry (used during write and read) ──────────────── */

typedef struct {
    char     topic[BAG_INDEX_ENTRY_TOPIC_LEN];
    uint64_t count;
    uint64_t first_offset;
    uint64_t last_offset;
    uint32_t type_id;
    uint32_t schema_hash;   /* D2-07 phase 2 (A-F4): 字段级布局哈希；旧 bag 文件 0 兼容 */
    uint8_t  schema_version;
} BagIndexEntry;

#define BAG_MAX_INDEX_ENTRIES 256
/* 索引条目序列化长度：v4=97（含 schema_hash），v2/v3 实际布局=93 */
#define BAG_INDEX_ENTRY_SIZE_V4 97
#define BAG_INDEX_ENTRY_SIZE_LEGACY 93

/* IEEE CRC-32（与 zlib crc32 同多项式），增量更新。 */
static uint32_t bag_crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static bool bag_host_is_le(void) {
    const uint32_t one = 1;
    return *(const uint8_t*)&one == 1;
}

/* fwrite 全查：完整写出才算成功。 */
static int bag_write_all(FILE* fp, const void* data, size_t len) {
    if (len == 0) return 0;
    return fwrite(data, 1, len, fp) == len ? 0 : ERR_IO;
}

/* ─────────────────────────────────────────────────────── */
/* Writer (async ring-buffer + background flush thread)    */
/* ─────────────────────────────────────────────────────── */

#define BAG_RING_SIZE  (1024 * 1024)    /* 1 MB ring buffer */
/* A record carries a Message payload plus v2 metadata and topic bytes. */
#define BAG_MAX_RECORD (MSG_BUS_MAX_DATA_SIZE + 128)
#define BAG_PENDING_CAP 65536  /* > ring 1MB / 最小记录 23B 的在途上限 */

struct BagWriter {
    FILE*            fp;
    char*            io_buf;
    pthread_mutex_t  mutex;
    pthread_cond_t   flush_cv;          /* signal: data available */
    bool             attached;
    bool             running;
    bool             stop_flush;
    bool             closing;     /* close 进行中：write 拒绝并计 dropped */
    MessageBus*      bus;

    /* Ring buffer: callback writes here, flush thread drains */
    uint8_t*         ring;
    size_t           ring_w;            /* write cursor */
    size_t           ring_r;            /* read cursor (only flush thread) */
    size_t           ring_len;          /* bytes available to read */

    /* Stats: enqueued/written/dropped 三计数互不冒充 */
    uint64_t         enqueued;
    uint64_t         written;
    uint64_t         dropped;
    uint64_t         bytes_written;   /* flush 完整 fwrite 的记录字节 */
    uint64_t         enqueued_bytes;  /* 入队记录字节累计（FIFO 判 written 用） */
    int              write_error;     /* 首个写错误码，0=无 */
    uint64_t         index_overflow_records; /* 已落盘但 topic 超上限未索引 */
    uint64_t         index_conflicts;        /* 同 topic 类型变更，索引记首条 */
    uint32_t         records_crc;            /* 已交 OS 记录区 CRC（增量） */
    uint64_t         complete_bytes;         /* 完整记录字节（salvage 截断点） */
    uint64_t         written_first_ts;
    uint64_t         written_last_ts;
    /* 在途记录环形 FIFO（有界）：ring 1MB / 最小记录 23B < 65536，
     * 满则丢弃计数，内存不随录制时长增长。bytes_written 越过 end
     * 即计 written 并推进 written_index（salvage 索引只含落盘前缀）。 */
    struct BagPending {
        uint64_t end;          /* 累计结束字节偏移 */
        uint64_t offset;       /* 文件偏移 */
        uint64_t ts;
        int32_t  topic_idx;    /* enqueued index 下标，-1=溢出未索引 */
        uint32_t type_id;
        uint32_t schema_hash;
        uint8_t  schema_version;
    }*               pending;
    size_t           pending_head;
    size_t           pending_tail;
    size_t           pending_len;
    uint64_t         first_ts;
    uint64_t         last_ts;

    /* File offset tracker (updated by flush thread) */
    uint64_t         file_offset;
    uint64_t         enqueued_offset;

    /* Index (built during write)：index=enqueued 口径（topic 槽位分配），
     * written_index=已落盘口径（close 写文件用，salvage 裁剪到前缀） */
    BagIndexEntry    index[BAG_MAX_INDEX_ENTRIES];
    BagIndexEntry    written_index[BAG_MAX_INDEX_ENTRIES];
    int              index_count;

    /* Flush thread */
    pthread_t        flush_thread;
};

/* ── Ring buffer helpers ────────────────────────────────── */

static size_t ring_write_space(BagWriter* w) {
    return BAG_RING_SIZE - w->ring_len;
}

static void ring_advance_write(BagWriter* w, size_t n) {
    w->ring_w = (w->ring_w + n) % BAG_RING_SIZE;
    w->ring_len += n;
}

static void ring_write_bytes(BagWriter* w, const void* src, size_t n) {
    const uint8_t* input = (const uint8_t*)src;
    while (n > 0) {
        size_t contiguous = BAG_RING_SIZE - w->ring_w;
        size_t chunk = n < contiguous ? n : contiguous;
        memcpy(w->ring + w->ring_w, input, chunk);
        ring_advance_write(w, chunk);
        input += chunk;
        n -= chunk;
    }
}

static size_t ring_contig_read(BagWriter* w) {
    if (w->ring_len == 0) return 0;
    size_t tail = BAG_RING_SIZE - w->ring_r;
    return w->ring_len < tail ? w->ring_len : tail;
}

static void ring_advance_read(BagWriter* w, size_t n) {
    w->ring_r = (w->ring_r + n) % BAG_RING_SIZE;
    w->ring_len -= n;
}

/* ── Flush thread: drains ring buffer → disk ────────────── */

/* flush 一块 ring 字节：fwrite+fflush 全查，完整交 OS 才推进 written
 * 计数与 records_crc。任一失败记 write_error 且不推进（保守口径：
 * 已写出的半条记录在 close salvage 时截断掉）。已有写错误时直接
 * 丢弃剩余字节（drain 不阻塞 close），不冒充落盘。 */
static void bag_flush_chunk(BagWriter* w, const uint8_t* chunk, size_t n) {
    /* 4KB 子块逐块 fwrite+fflush：写错误时已落盘前缀有信用，
     * salvage 能保住完整记录，而不是整块失败 written=0。 */
    size_t off = 0;
    while (off < n) {
        size_t sub = n - off > 4096 ? 4096 : n - off;
        pthread_mutex_lock(&w->mutex);
        bool failed = w->write_error != 0;
        pthread_mutex_unlock(&w->mutex);
        if (failed) return;
        size_t done = fwrite(chunk + off, 1, sub, w->fp);
        int flush_rc = (done == sub) ? fflush(w->fp) : -1;
        pthread_mutex_lock(&w->mutex);
        if (done < sub || flush_rc != 0) {
            if (w->write_error == 0) w->write_error = ERR_IO;
            pthread_mutex_unlock(&w->mutex);
            return;
        }
        w->records_crc = bag_crc32_update(w->records_crc, chunk + off, sub);
        w->bytes_written += sub;
        while (w->pending_len > 0 &&
               w->pending[w->pending_head].end <= w->bytes_written) {
            struct BagPending* rec = &w->pending[w->pending_head];
            w->complete_bytes = rec->end;
            if (w->written == 0) w->written_first_ts = rec->ts;
            w->written_last_ts = rec->ts;
            if (rec->topic_idx >= 0) {
                BagIndexEntry* e = &w->written_index[rec->topic_idx];
                if (e->count == 0) {
                    snprintf(e->topic, BAG_INDEX_ENTRY_TOPIC_LEN, "%s",
                             w->index[rec->topic_idx].topic);
                    e->first_offset = rec->offset;
                    e->type_id = rec->type_id;
                    e->schema_hash = rec->schema_hash;
                    e->schema_version = rec->schema_version;
                }
                if (e->count > 0 &&
                    (e->type_id != rec->type_id ||
                     e->schema_hash != rec->schema_hash ||
                     e->schema_version != rec->schema_version)) {
                    /* 类型冲突记录不计入索引计数/last_offset：索引只代表
                     * 首条类型，差值由 INDEX_PARTIAL 解释。否则 indexed
                     * == msg_count 与 partial 例外自相矛盾，自产文件被
                     * 自家 reader 拒开（R2 评审 H1）。 */
                    w->index_conflicts++;
                } else {
                    e->last_offset = rec->offset;
                    e->count++;
                }
            } else {
                w->index_overflow_records++;
            }
            w->pending_head = (w->pending_head + 1) % BAG_PENDING_CAP;
            w->pending_len--;
            w->written++;
        }
        pthread_mutex_unlock(&w->mutex);
        off += sub;
    }
}

static void* bag_flush_thread(void* arg) {
    BagWriter* w = (BagWriter*)arg;
    uint8_t* chunk = (uint8_t*)malloc(BAG_RING_SIZE);
    if (!chunk) {
        pthread_mutex_lock(&w->mutex);
        if (w->write_error == 0) w->write_error = ERR_NOMEM;
        pthread_mutex_unlock(&w->mutex);
        return NULL;
    }

    for (;;) {
        pthread_mutex_lock(&w->mutex);
        while (w->ring_len == 0 && !w->stop_flush)
            pthread_cond_wait(&w->flush_cv, &w->mutex);
        if (w->ring_len == 0 && w->stop_flush) {
            pthread_mutex_unlock(&w->mutex);
            break;
        }
        size_t n = ring_contig_read(w);
        memcpy(chunk, w->ring + w->ring_r, n);
        ring_advance_read(w, n);
        pthread_mutex_unlock(&w->mutex);
        bag_flush_chunk(w, chunk, n);
    }

    free(chunk);
    return NULL;
}

/* ── Public API ─────────────────────────────────────────── */

BagWriter* bag_writer_open(const char* path) {
    if (!path || !bag_host_is_le()) return NULL;  /* v5 LE-only，明说拒绝 */
    FILE* fp = fopen(path, "w+b");  /* close 时回读记录区重算 CRC */
    if (!fp) return NULL;

    BagWriter* w = (BagWriter*)calloc(1, sizeof(BagWriter));
    if (!w) { fclose(fp); return NULL; }
    w->fp       = fp;
    w->running  = true;
    w->ring     = (uint8_t*)malloc(BAG_RING_SIZE);
    w->pending  = (struct BagPending*)calloc(BAG_PENDING_CAP,
                                             sizeof(struct BagPending));
    if (!w->ring || !w->pending) {
        fclose(fp); free(w->ring); free(w->pending); free(w); return NULL;
    }
    w->io_buf = (char*)malloc(256 * 1024);
    pthread_mutex_init(&w->mutex, NULL);
    pthread_cond_init(&w->flush_cv, NULL);

    if (w->io_buf) setvbuf(fp, w->io_buf, _IOFBF, 256 * 1024);

    /* Write placeholder header (overwritten in close) */
    uint8_t header[BAG_HEADER_SIZE];
    memset(header, 0, sizeof(header));
    if (bag_write_all(fp, header, sizeof(header)) != 0 || fflush(fp) != 0) {
        fclose(fp);
        free(w->io_buf);
        free(w->ring);
        free(w->pending);
        pthread_mutex_destroy(&w->mutex);
        pthread_cond_destroy(&w->flush_cv);
        free(w);
        return NULL;
    }
    w->file_offset = BAG_HEADER_SIZE;
    w->enqueued_offset = BAG_HEADER_SIZE;

    /* Start background flush thread */
    if (pthread_create(&w->flush_thread, NULL, bag_flush_thread, w) != 0) {
        fclose(fp);
        free(w->io_buf);
        free(w->ring);
        free(w->pending);
        pthread_mutex_destroy(&w->mutex);
        pthread_cond_destroy(&w->flush_cv);
        free(w);
        return NULL;
    }

    return w;
}

static BagIndexEntry* find_or_create_index(BagWriter* w, const char* topic) {
    for (int i = 0; i < w->index_count; i++) {
        if (strcmp(w->index[i].topic, topic) == 0) return &w->index[i];
    }
    if (w->index_count >= BAG_MAX_INDEX_ENTRIES) return NULL;
    BagIndexEntry* e = &w->index[w->index_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->topic, BAG_INDEX_ENTRY_TOPIC_LEN, "%s", topic);
    return e;
}

int bag_writer_write(BagWriter* w, const Message* msg) {
    if (!w || !msg) return ERR_INVALID_PARAM;

    uint64_t ts    = msg->timestamp_us;
    /* topic 契约：非空、<64 且 NUL 结尾。长 topic 不截断进索引撞名，
     * 无 NUL 不静默截断——显式拒绝并计 dropped（close 必非零）。 */
    size_t topic_len = strnlen(msg->topic, MSG_BUS_MAX_TOPIC_LEN);
    uint32_t dsize = msg->data_size;
    if (topic_len == 0 || topic_len >= MSG_BUS_MAX_TOPIC_LEN ||
        dsize > MSG_BUS_MAX_DATA_SIZE ||
        (dsize > 0 && !message_bus_message_data(msg))) {
        pthread_mutex_lock(&w->mutex);
        w->dropped++;
        pthread_mutex_unlock(&w->mutex);
        return dsize > MSG_BUS_MAX_DATA_SIZE ? ERR_OVERFLOW
                                             : ERR_INVALID_PARAM;
    }
    uint8_t tlen = (uint8_t)topic_len;

    /* Build serialized record: [type_id:4B][schema_ver:1B][endian:1B]
     * [ts:8B][tlen:1B][topic:N][dsize:4B][data:N]
     * Same on-disk format as before — no extra framing in ring buffer. */
    uint32_t rec_size = 4 + 4 + 1 + 1 + 8 + 1 + (uint32_t)tlen + 4 + dsize;  /* +4 for schema_hash */
    pthread_mutex_lock(&w->mutex);
    if (w->closing) {
        w->dropped++;
        pthread_mutex_unlock(&w->mutex);
        return ERR_BUSY;  /* close 进行中：在途回调安全拒绝，丢失计数 */
    }
    if (rec_size > BAG_MAX_RECORD || w->pending_len >= BAG_PENDING_CAP) {
        w->dropped++;
        pthread_mutex_unlock(&w->mutex);
        return ERR_OVERFLOW;
    }
    if (w->write_error != 0) {
        w->dropped++;
        int rc = w->write_error;
        pthread_mutex_unlock(&w->mutex);
        return rc;
    }

    /* Wait for space in ring buffer (bounded: drop if full > 10ms) */
    int waits = 0;
    while (ring_write_space(w) < rec_size && waits < 10) {
        pthread_mutex_unlock(&w->mutex);
        usleep(1000);
        pthread_mutex_lock(&w->mutex);
        waits++;
    }
    if (ring_write_space(w) < rec_size) {
        w->dropped++;
        pthread_mutex_unlock(&w->mutex);
        return ERR_OVERFLOW;  /* drop — don't block the pipeline, but counted */
    }
    if (w->closing) {
        w->dropped++;
        pthread_mutex_unlock(&w->mutex);
        return ERR_BUSY;
    }
    if (w->write_error != 0) {
        w->dropped++;
        int rc = w->write_error;
        pthread_mutex_unlock(&w->mutex);
        return rc;
    }

    /* Pack record into the ring in chunks so a record crossing its physical
     * end is still serialized contiguously on disk by the flush thread. */
    ring_write_bytes(w, &msg->type_id, 4);
    ring_write_bytes(w, &msg->schema_hash, 4);  /* D2-07 phase 2 (A-F4) */
    ring_write_bytes(w, &msg->schema_version, 1);
    ring_write_bytes(w, &msg->endian_marker, 1);
    ring_write_bytes(w, &ts, 8);
    ring_write_bytes(w, &tlen, 1);
    if (tlen > 0) ring_write_bytes(w, msg->topic, tlen);
    ring_write_bytes(w, &dsize, 4);
    if (dsize > 0) ring_write_bytes(w, message_bus_message_data(msg), dsize);

    /* Index offsets are based on the serialized stream, not asynchronous
     * flush progress, and are therefore exact even while the ring is queued. */
    BagIndexEntry* ie = find_or_create_index(w, msg->topic);
    int32_t topic_idx = ie ? (int32_t)(ie - w->index) : -1;
    if (ie) {
        if (ie->count == 0) {
            ie->first_offset   = w->enqueued_offset;
            ie->type_id        = msg->type_id;
            ie->schema_hash    = msg->schema_hash;
            ie->schema_version = msg->schema_version;
        }
        ie->last_offset = w->enqueued_offset;
        ie->count++;
    }
    struct BagPending* pend = &w->pending[w->pending_tail];
    pend->offset = w->enqueued_offset;
    pend->ts = ts;
    pend->topic_idx = topic_idx;
    pend->type_id = msg->type_id;
    pend->schema_hash = msg->schema_hash;
    pend->schema_version = msg->schema_version;
    w->enqueued_offset += rec_size;
    w->enqueued_bytes += rec_size;
    pend->end = w->enqueued_bytes;
    w->pending_tail = (w->pending_tail + 1) % BAG_PENDING_CAP;
    w->pending_len++;

    if (w->enqueued == 0) w->first_ts = ts;
    w->last_ts = ts;
    w->enqueued++;

    pthread_cond_signal(&w->flush_cv);
    pthread_mutex_unlock(&w->mutex);
    return 0;
}

static void bag_record_callback(const Message* msg, void* user_data) {
    bag_writer_write((BagWriter*)user_data, msg);
}

int bag_writer_attach(BagWriter* w, MessageBus* bus) {
    if (!w || !bus) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&w->mutex);
    if (w->closing || w->attached) {
        pthread_mutex_unlock(&w->mutex);
        return ERR_BUSY;
    }
    pthread_mutex_unlock(&w->mutex);
    int rc = message_bus_subscribe(bus, "*", bag_record_callback, w);
    if (rc != ERR_OK) return rc;  /* 订阅失败不标 attached 冒充录制中 */
    pthread_mutex_lock(&w->mutex);
    w->bus      = bus;
    w->attached = true;
    pthread_mutex_unlock(&w->mutex);
    return ERR_OK;
}

int bag_writer_stats(BagWriter* w, BagWriterStats* stats) {
    if (!w || !stats) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&w->mutex);
    stats->enqueued = w->enqueued;
    stats->written = w->written;
    stats->dropped = w->dropped;
    stats->bytes_written = w->complete_bytes;
    stats->index_overflow_records = w->index_overflow_records;
    stats->index_conflicts = w->index_conflicts;
    stats->write_error = w->write_error;
    pthread_mutex_unlock(&w->mutex);
    return ERR_OK;
}

int bag_writer_close_with_stats(BagWriter* w, BagWriterStats* stats) {
    if (!w) return ERR_INVALID_PARAM;

    /* 先置 closing：在途回调/并发 write 安全拒绝并计 dropped，
     * 不往已停 flush 的 ring 里塞无人落盘的记录。 */
    pthread_mutex_lock(&w->mutex);
    w->closing = true;
    bool attached = w->attached;
    MessageBus* bus = w->bus;
    pthread_mutex_unlock(&w->mutex);
    if (attached && bus)
        message_bus_unsubscribe(bus, "*", bag_record_callback);

    /* Stop flush thread and drain remaining */
    pthread_mutex_lock(&w->mutex);
    w->stop_flush = true;
    pthread_cond_signal(&w->flush_cv);
    pthread_mutex_unlock(&w->mutex);
    pthread_join(w->flush_thread, NULL);

    int rc = w->write_error;
    if (w->written != w->enqueued && rc == ERR_OK) rc = ERR_IO;
    if (w->dropped > 0 && rc == ERR_OK) rc = ERR_OVERFLOW;
    if ((w->index_overflow_records > 0 || w->index_conflicts > 0) &&
        rc == ERR_OK)
        rc = ERR_OVERFLOW;

    /* Salvage：截断到完整记录前缀（半条记录/未交 OS 的尾巴不留），
     * 索引只写 written_index，已落盘部分可读、丢失靠 flags+rc 显形，
     * 不再全有全无。records_crc 只覆盖完整前缀：flush 失败的 chunk
     * 未推进 CRC，但成功 chunk 可能含下一条记录的前半——其字节在
     * complete_bytes 之外，CRC 须按截断后长度重算，不能沿用增量值。 */
    uint64_t index_offset = BAG_HEADER_SIZE + w->complete_bytes;
    if (fflush(w->fp) != 0 && rc == ERR_OK) rc = ERR_IO;
#if !defined(_WIN32)
    if (ftruncate(fileno(w->fp), (off_t)index_offset) != 0 && rc == ERR_OK)
        rc = ERR_IO;
#else
    if (_chsize(_fileno(w->fp), (long)index_offset) != 0 && rc == ERR_OK)
        rc = ERR_IO;
#endif
    uint32_t records_crc = 0;
    if (fseek(w->fp, BAG_HEADER_SIZE, SEEK_SET) != 0) {
        if (rc == ERR_OK) rc = ERR_IO;
    } else {
        uint64_t left = w->complete_bytes;
        uint8_t buf[65536];
        while (left > 0) {
            size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
            size_t got = fread(buf, 1, want, w->fp);
            if (got == 0) { if (rc == ERR_OK) rc = ERR_IO; break; }
            records_crc = bag_crc32_update(records_crc, buf, got);
            left -= got;
        }
    }
    if (fseek(w->fp, (long)index_offset, SEEK_SET) != 0 && rc == ERR_OK)
        rc = ERR_IO;

    uint64_t entry_count = 0;
    for (int i = 0; i < w->index_count; i++)
        if (w->written_index[i].count > 0) entry_count++;
    uint32_t crc = bag_crc32_update(0, (const uint8_t*)&entry_count,
                                    sizeof(entry_count));
    if (bag_write_all(w->fp, &entry_count, sizeof(entry_count)) != 0 &&
        rc == ERR_OK)
        rc = ERR_IO;
    for (int i = 0; i < w->index_count; i++) {
        BagIndexEntry* e = &w->written_index[i];
        if (e->count == 0) continue;
        uint8_t entry[BAG_INDEX_ENTRY_SIZE_V4];
        memset(entry, 0, sizeof(entry));
        snprintf((char*)entry, BAG_INDEX_ENTRY_TOPIC_LEN, "%s", e->topic);
        memcpy(entry + 64, &e->count, 8);
        memcpy(entry + 72, &e->first_offset, 8);
        memcpy(entry + 80, &e->last_offset, 8);
        memcpy(entry + 88, &e->type_id, 4);
        memcpy(entry + 92, &e->schema_hash, 4);
        entry[96] = e->schema_version;
        crc = bag_crc32_update(crc, entry, sizeof(entry));
        if (bag_write_all(w->fp, entry, sizeof(entry)) != 0 && rc == ERR_OK)
            rc = ERR_IO;
    }
    if (bag_write_all(w->fp, &crc, sizeof(crc)) != 0 && rc == ERR_OK)
        rc = ERR_IO;

    /* Rewrite header v5: msg_count=written，flags 显形丢失，
     * records/header 双 CRC。flags 在索引写完后按当时 rc 定稿；
     * 其后 header 写/fflush/fsync/fclose 再失败时 close 返回非零，
     * 调用方须以 rc 为准——rc 非零的文件整体不可信，flags 仅供
     * 参考，不许只看 flags=0 就当完整录制。 */
    uint32_t flags = 0;
    if (rc != ERR_OK || w->dropped > 0 || w->written != w->enqueued)
        flags |= BAG_FLAG_INCOMPLETE;
    if (w->index_overflow_records > 0 || w->index_conflicts > 0)
        flags |= BAG_FLAG_INDEX_PARTIAL;
    if (fseek(w->fp, 0, SEEK_SET) != 0 && rc == ERR_OK) rc = ERR_IO;
    uint8_t header[BAG_HEADER_SIZE];
    memset(header, 0, sizeof(header));
    uint32_t magic = BAG_MAGIC;
    uint32_t version = BAG_VERSION;
    uint64_t dur = (w->written_last_ts > w->written_first_ts)
                       ? (w->written_last_ts - w->written_first_ts) : 0;
    memcpy(header, &magic, 4);
    memcpy(header + 4, &version, 4);
    memcpy(header + 8, &w->written, 8);
    memcpy(header + 16, &dur, 8);
    memcpy(header + 24, &index_offset, 8);
    memcpy(header + 32, &flags, 4);
    memcpy(header + 36, &records_crc, 4);
    uint32_t header_crc = bag_crc32_update(0, header, sizeof(header));
    memcpy(header + 40, &header_crc, 4);
    if (bag_write_all(w->fp, header, sizeof(header)) != 0 && rc == ERR_OK)
        rc = ERR_IO;
    if (fflush(w->fp) != 0 && rc == ERR_OK) rc = ERR_IO;
#if !defined(_WIN32)
    if (fsync(fileno(w->fp)) != 0 && rc == ERR_OK) rc = ERR_IO;
#else
    if (_commit(_fileno(w->fp)) != 0 && rc == ERR_OK) rc = ERR_IO;
#endif
    if (fclose(w->fp) != 0 && rc == ERR_OK) rc = ERR_IO;
    w->fp = NULL;

    if (stats) {
        stats->enqueued = w->enqueued;
        stats->written = w->written;
        stats->dropped = w->dropped;
        stats->bytes_written = w->complete_bytes;
        stats->index_overflow_records = w->index_overflow_records;
        stats->index_conflicts = w->index_conflicts;
        stats->write_error = rc;
    }

    free(w->io_buf);
    free(w->ring);
    free(w->pending);
    pthread_mutex_destroy(&w->mutex);
    pthread_cond_destroy(&w->flush_cv);
    free(w);
    return rc;
}

int bag_writer_close(BagWriter* w) {
    return bag_writer_close_with_stats(w, NULL);
}

/* ─────────────────────────────────────────────────────── */
/* Reader                                                  */
/* ─────────────────────────────────────────────────────── */

struct BagReader {
    FILE*   fp;
    char    path[512];
    bool    is_v2;               /* true = new format, false = legacy */
    uint32_t bag_version;        /* A-F4: 2=v2, 3=v3 (with schema_hash)；legacy=0 */
    uint64_t msg_count;          /* from header (v2) or computed (legacy) */
    uint64_t duration_us;        /* from header (v2) or computed (legacy) */
    uint64_t first_ts_us;        /* cached: first record timestamp */
    uint64_t last_ts_us;         /* cached: last record timestamp */
    bool     time_bounds_valid;
    uint64_t index_offset;       /* v2: first byte of index section; 0 if absent */
    uint32_t flags;              /* v5 BAG_FLAG_*；旧格式 0 */
    bool     integrity_warned;   /* play 入口完整性 WARN 只打一次 */
    bool     strict_snapshot;    /* strict 快照交付（源后改不影响） */
    /* Index (v2 only) */
    BagIndexEntry index[BAG_MAX_INDEX_ENTRIES];
    int      index_count;
    /* Cached: first record offset */
    uint64_t data_start;
};


/* strict 快照：把源文件整份拷贝到匿名临时文件，预验与交付只读
 * 快照。源文件在 open 后被改写/覆盖不影响已交付数据（预验保证
 * 绑定到交付的同一份字节，不是打开时刻的路径）。拷贝期间源文件
 * 变长/变短显式失败；拷贝中途被改的撕裂快照过不了 CRC 预验，
 * fail-closed。代价：strict 打开多一份文件大小的临时磁盘。 */
static FILE* snapshot_file(const char* path) {
    FILE* src = fopen(path, "rb");
    if (!src) return NULL;
    if (fseek(src, 0, SEEK_END) != 0) { fclose(src); return NULL; }
    long size = ftell(src);
    if (size < 0 || fseek(src, 0, SEEK_SET) != 0) {
        fclose(src); return NULL;
    }
    FILE* snap = tmpfile();
    if (!snap) { fclose(src); return NULL; }
    uint8_t buf[65536];
    long left = size;
    while (left > 0) {
        size_t want = left > (long)sizeof(buf) ? sizeof(buf)
                                               : (size_t)left;
        size_t got = fread(buf, 1, want, src);
        if (got == 0 || fwrite(buf, 1, got, snap) != got) {
            fclose(src); fclose(snap); return NULL;
        }
        left -= (long)got;
    }
    if (fgetc(src) != EOF || !feof(src)) {
        fclose(src); fclose(snap); return NULL;  /* 拷贝期间变长 */
    }
    fclose(src);
    if (fflush(snap) != 0 || fseek(snap, 0, SEEK_SET) != 0) {
        fclose(snap); return NULL;
    }
    return snap;
}

/* 接管 fp 所有权（失败时关闭）；path 只作显示名。 */
static BagReader* bag_reader_open_fp(FILE* fp, const char* path) {
    if (!path || !fp) { if (fp) fclose(fp); return NULL; }

    BagReader* r = (BagReader*)calloc(1, sizeof(BagReader));
    if (!r) { fclose(fp); return NULL; }
    r->fp = fp;
    snprintf(r->path, sizeof(r->path), "%s", path);

    /* Detect format: read first 4 bytes */
    uint32_t first_word = 0;
    size_t nread = fread(&first_word, sizeof(first_word), 1, fp);
    rewind(fp);

    if (nread == 1 && first_word == BAG_MAGIC) {
        /* ── v2/v3/v4/v5 format（LE-only）── */
        if (!bag_host_is_le()) { fclose(fp); free(r); return NULL; }
        r->is_v2 = true;
        uint8_t header[BAG_HEADER_SIZE];
        uint32_t magic = 0, version = 0;
        uint64_t index_offset = 0;
        int header_ok = fread(header, 1, sizeof(header), fp) == sizeof(header);
        if (header_ok) {
            memcpy(&magic, header, 4);
            memcpy(&version, header + 4, 4);
            memcpy(&r->msg_count, header + 8, 8);
            memcpy(&r->duration_us, header + 16, 8);
            memcpy(&index_offset, header + 24, 8);
            header_ok = magic == BAG_MAGIC;
        }
        r->bag_version = version;
        r->index_offset = index_offset;

        /* 文件大小与版本/索引边界全校验：截断与损坏显式 open 失败，
         * 不降级成「无索引全扫描」冒充正常。 */
        long file_end = -1;
        if (header_ok && fseek(fp, 0, SEEK_END) == 0) file_end = ftell(fp);
        size_t entry_size = (version >= 4) ? BAG_INDEX_ENTRY_SIZE_V4
                                           : BAG_INDEX_ENTRY_SIZE_LEGACY;
        if (!header_ok || file_end < BAG_HEADER_SIZE ||
            version < 2 || version > BAG_VERSION ||
            index_offset < BAG_HEADER_SIZE ||
            index_offset + 8 + 4 > (uint64_t)file_end ||
            (r->msg_count == 0 && index_offset != BAG_HEADER_SIZE)) {
            fclose(fp);
            free(r);
            return NULL;
        }
        uint32_t v5_records_crc = 0;
        if (version >= 5) {
            uint32_t flags = 0, header_crc = 0;
            memcpy(&flags, header + 32, 4);
            memcpy(&v5_records_crc, header + 36, 4);
            memcpy(&header_crc, header + 40, 4);
            uint8_t zeroed[BAG_HEADER_SIZE];
            memcpy(zeroed, header, sizeof(zeroed));
            memset(zeroed + 40, 0, 4);
            bool reserved_zero = true;
            for (int i = 44; i < BAG_HEADER_SIZE; i++)
                if (header[i] != 0) reserved_zero = false;
            if ((flags & ~(BAG_FLAG_INCOMPLETE | BAG_FLAG_INDEX_PARTIAL)) ||
                !reserved_zero ||
                bag_crc32_update(0, zeroed, sizeof(zeroed)) != header_crc) {
                fclose(fp); free(r); return NULL;  /* header 伪造/损坏 */
            }
            r->flags = flags;
            /* 记录区 CRC+语义对账在索引读完后同趟做（见下方），
             * payload 翻字节与索引/记录不一致都挡在 open。 */
        }
        r->data_start = BAG_HEADER_SIZE;

        /* Read + validate index (v4 CRC 真验；v2/v3 按实际布局解析) */
        if (fseek(fp, (long)index_offset, SEEK_SET) != 0) {
            fclose(fp); free(r); return NULL;
        }
        uint64_t entry_count = 0;
        if (fread(&entry_count, sizeof(entry_count), 1, fp) != 1 ||
            entry_count > BAG_MAX_INDEX_ENTRIES ||
            index_offset + 8 + entry_count * entry_size + 4 !=
                (uint64_t)file_end ||
            (r->msg_count == 0 && entry_count != 0)) {
            fclose(fp); free(r); return NULL;
        }
        uint32_t crc = bag_crc32_update(0, (const uint8_t*)&entry_count,
                                        sizeof(entry_count));
        uint64_t indexed_total = 0;
        for (uint64_t i = 0; i < entry_count; i++) {
            uint8_t raw[BAG_INDEX_ENTRY_SIZE_V4];
            if (fread(raw, 1, entry_size, fp) != entry_size ||
                !memchr(raw, '\0', BAG_INDEX_ENTRY_TOPIC_LEN)) {
                fclose(fp); free(r); return NULL;
            }
            crc = bag_crc32_update(crc, raw, entry_size);
            BagIndexEntry* e = &r->index[r->index_count];
            memset(e, 0, sizeof(*e));
            memcpy(e->topic, raw, BAG_INDEX_ENTRY_TOPIC_LEN - 1);
            memcpy(&e->count, raw + 64, 8);
            memcpy(&e->first_offset, raw + 72, 8);
            memcpy(&e->last_offset, raw + 80, 8);
            memcpy(&e->type_id, raw + 88, 4);
            if (version >= 4) {
                memcpy(&e->schema_hash, raw + 92, 4);
                e->schema_version = raw[96];
            } else {
                /* v2/v3 索引无 schema_hash（v3 旧 writer 漏写），按 0 */
                e->schema_hash = 0;
                e->schema_version = raw[92];
            }
            if (e->count == 0 || e->topic[0] == '\0' ||
                e->first_offset < BAG_HEADER_SIZE ||
                e->last_offset < e->first_offset ||
                e->last_offset >= index_offset ||
                e->count > r->msg_count ||
                indexed_total > r->msg_count - e->count) {
                fclose(fp); free(r); return NULL;  /* 含计数回绕防护 */
            }
            for (int j = 0; j < r->index_count; j++) {
                if (strcmp(r->index[j].topic, e->topic) == 0) {
                    fclose(fp); free(r); return NULL;  /* 重复 topic 条目 */
                }
            }
            indexed_total += e->count;
            r->index_count++;
        }
        uint32_t stored_crc = 0;
        /* v4/v5 索引计数和须等于 msg_count；唯一例外 v5 INDEX_PARTIAL
         * （须同时 INCOMPLETE 且 indexed_total <= msg_count，差值有标记
         * 解释；<= 兼容 R2 已写出的类型冲突文件，其索引计数含冲突
         * 记录 indexed==msg_count）。msg_count 伪造大/小都挡在这里，
         * v5 另有下方记录扫描对账兜底。 */
        bool count_ok;
        if (version >= 5 && (r->flags & BAG_FLAG_INDEX_PARTIAL))
            count_ok = (r->flags & BAG_FLAG_INCOMPLETE) &&
                       indexed_total <= r->msg_count;
        else if (version >= 4)
            count_ok = indexed_total == r->msg_count;
        else
            count_ok = indexed_total <= r->msg_count;  /* v2/v3 无完整性保证 */
        if (fread(&stored_crc, sizeof(stored_crc), 1, fp) != 1 ||
            !count_ok ||
            (version >= 4 && stored_crc != crc)) {
            fclose(fp); free(r); return NULL;
        }
        if (version >= 5) {
            /* 记录区同趟 CRC + 语义对账：逐条解析记录，计数/首尾偏移/
             * 首条类型与索引对账。CRC 只防损坏不防伪造，但重算 CRC 的
             * crafted 文件索引与记录不一致也在这里拒绝，不让 info/
             * get_topics 报与记录区不符的事实。 */
            uint64_t* actual = (uint64_t*)calloc(
                r->index_count > 0 ? (size_t)r->index_count : 1,
                sizeof(uint64_t));
            bool* last_seen = (bool*)calloc(
                r->index_count > 0 ? (size_t)r->index_count : 1, sizeof(bool));
            if (!actual || !last_seen ||
                fseek(fp, BAG_HEADER_SIZE, SEEK_SET) != 0) {
                free(actual); free(last_seen); fclose(fp); free(r);
                return NULL;
            }
            uint32_t rcrc = 0;
            uint64_t pos = BAG_HEADER_SIZE;
            uint64_t scanned = 0;
            uint64_t first_ts = 0, last_ts = 0;
            int last_idx = -1;
            bool scan_ok = true;
            while (scan_ok && pos < index_offset) {
                uint64_t rec_pos = pos;
                uint8_t fixed[19];
                if (index_offset - pos < sizeof(fixed) + 4 ||
                    fread(fixed, 1, sizeof(fixed), fp) != sizeof(fixed)) {
                    scan_ok = false; break;
                }
                rcrc = bag_crc32_update(rcrc, fixed, sizeof(fixed));
                pos += sizeof(fixed);
                uint32_t type_id, schema_hash;
                memcpy(&type_id, fixed, 4);
                memcpy(&schema_hash, fixed + 4, 4);
                uint8_t schema_ver = fixed[8];
                uint8_t endian = fixed[9];
                uint64_t rec_ts;
                memcpy(&rec_ts, fixed + 10, 8);
                if (scanned == 0) first_ts = rec_ts;
                last_ts = rec_ts;
                uint8_t tlen = fixed[18];
                if ((endian != 0 && endian != 0x12 && endian != 0x21) ||
                    tlen == 0 || tlen >= MSG_BUS_MAX_TOPIC_LEN ||
                    index_offset - pos < (uint64_t)tlen + 4) {
                    scan_ok = false; break;
                }
                char topic[MSG_BUS_MAX_TOPIC_LEN];
                memset(topic, 0, sizeof(topic));
                uint8_t dsize_buf[4];
                if (fread(topic, 1, tlen, fp) != tlen ||
                    fread(dsize_buf, 1, 4, fp) != 4) {
                    scan_ok = false; break;
                }
                rcrc = bag_crc32_update(rcrc, (const uint8_t*)topic, tlen);
                rcrc = bag_crc32_update(rcrc, dsize_buf, 4);
                pos += (uint64_t)tlen + 4;
                uint32_t dsize;
                memcpy(&dsize, dsize_buf, 4);
                if (dsize > MSG_BUS_MAX_DATA_SIZE ||
                    index_offset - pos < dsize) {
                    scan_ok = false; break;
                }
                int idx = -1;
                if (last_idx >= 0 &&
                    strcmp(r->index[last_idx].topic, topic) == 0) {
                    idx = last_idx;
                } else {
                    for (int i = 0; i < r->index_count; i++) {
                        if (strcmp(r->index[i].topic, topic) == 0) {
                            idx = i; break;
                        }
                    }
                    last_idx = idx;
                }
                if (idx < 0) {
                    /* 索引外 topic 只许 INDEX_PARTIAL（溢出）解释 */
                    if (!(r->flags & BAG_FLAG_INDEX_PARTIAL))
                        scan_ok = false;
                } else {
                    BagIndexEntry* e = &r->index[idx];
                    if (actual[idx] == 0 && e->first_offset != rec_pos)
                        scan_ok = false;
                    /* 逐条类型对账：非 partial 文件每条记录的
                     * type/schema 必须与索引一致——只验首条时 crafted
                     * 文件改后续记录类型+重算 CRC 能以 full-crc/flags=0
                     * 过 strict，而 writer 对同形态必打 INDEX_PARTIAL。
                     * partial 文件允许冲突记录（flags 已显形、strict
                     * 拒绝），索引 type 只代表首条。 */
                    if (!(r->flags & BAG_FLAG_INDEX_PARTIAL) &&
                        (e->type_id != type_id ||
                         e->schema_hash != schema_hash ||
                         e->schema_version != schema_ver))
                        scan_ok = false;
                    if (actual[idx] == 0 &&
                        (e->type_id != type_id ||
                         e->schema_hash != schema_hash ||
                         e->schema_version != schema_ver))
                        scan_ok = false;  /* 首条与索引不一致，partial 也不许 */
                    if (rec_pos == e->last_offset) last_seen[idx] = true;
                    actual[idx]++;
                }
                uint32_t left = dsize;
                uint8_t buf[65536];
                while (scan_ok && left > 0) {
                    size_t want = left > sizeof(buf) ? sizeof(buf) : left;
                    size_t got = fread(buf, 1, want, fp);
                    if (got == 0) { scan_ok = false; break; }
                    rcrc = bag_crc32_update(rcrc, buf, got);
                    left -= (uint32_t)got;
                    pos += got;
                }
                scanned++;
            }
            if (scan_ok) {
                /* header duration 与首末记录时间戳对账（writer 口径：
                 * last>first ? last-first : 0，空 bag 为 0） */
                uint64_t expect_dur =
                    (scanned > 0 && last_ts > first_ts)
                        ? last_ts - first_ts : 0;
                scan_ok = pos == index_offset && rcrc == v5_records_crc &&
                          scanned == r->msg_count &&
                          r->duration_us == expect_dur;
                for (int i = 0; scan_ok && i < r->index_count; i++) {
                    if (!last_seen[i]) scan_ok = false;
                    else if (r->flags & BAG_FLAG_INDEX_PARTIAL)
                        scan_ok = actual[i] >= r->index[i].count;
                    else
                        scan_ok = actual[i] == r->index[i].count;
                }
            }
            free(actual); free(last_seen);
            if (!scan_ok) { fclose(fp); free(r); return NULL; }
        }
        fseek(fp, (long)r->data_start, SEEK_SET);
    } else {
        /* ── Legacy format：空文件/首记录不合规显式失败，
         * magic 损坏的 v2+ 文件不换身份蒙混。无完整性保证。 ── */
        r->is_v2       = false;
        r->data_start  = 0;
        if (fseek(fp, 0, SEEK_END) != 0 || ftell(fp) <= 0 ||
            fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp); free(r); return NULL;
        }
        /* 首记录合理性在 read_record 定义后无法前置调用，改在下方
         * 用等价的字段范围检查（ts/tlen/dsize 与文件长对账）。 */
        uint64_t ts = 0;
        uint8_t tlen = 0;
        uint32_t dsize = 0;
        long fsize = 0;
        fseek(fp, 0, SEEK_END); fsize = ftell(fp); fseek(fp, 0, SEEK_SET);
        bool ok = fread(&ts, sizeof(ts), 1, fp) == 1 &&
                  fread(&tlen, sizeof(tlen), 1, fp) == 1 &&
                  tlen > 0 && tlen < MSG_BUS_MAX_TOPIC_LEN &&
                  fseek(fp, tlen, SEEK_CUR) == 0 &&
                  fread(&dsize, sizeof(dsize), 1, fp) == 1 &&
                  dsize <= MSG_BUS_MAX_DATA_SIZE &&
                  (uint64_t)ftell(fp) + dsize <= (uint64_t)fsize;
        if (!ok) { fclose(fp); free(r); return NULL; }
        fseek(fp, 0, SEEK_SET);
        /* msg_count and duration computed on first info() call */
    }

    return r;
}

void bag_reader_close(BagReader* r) {
    if (!r) return;
    if (r->fp) fclose(r->fp);
    free(r);
}

const char* bag_integrity_level_name(BagIntegrityLevel level) {
    switch (level) {
        case BAG_INTEGRITY_FULL_CRC:  return "full-crc";
        case BAG_INTEGRITY_INDEX_CRC: return "index-crc-only";
        default:                      return "none";
    }
}

static BagIntegrityLevel bag_reader_level(const BagReader* r) {
    if (!r || !r->is_v2) return BAG_INTEGRITY_NONE;
    if (r->bag_version >= 5) return BAG_INTEGRITY_FULL_CRC;
    if (r->bag_version == 4) return BAG_INTEGRITY_INDEX_CRC;
    return BAG_INTEGRITY_NONE;
}

int bag_reader_integrity(BagReader* r, BagIntegrityLevel* level,
                         uint32_t* flags) {
    if (!r) return ERR_INVALID_PARAM;
    if (level) *level = bag_reader_level(r);
    if (flags) *flags = r->flags;
    return ERR_OK;
}

BagReader* bag_reader_open(const char* path) {
    if (!path) return NULL;
    return bag_reader_open_fp(fopen(path, "rb"), path);
}

BagReader* bag_reader_open_strict(const char* path) {
    if (!path) return NULL;
    /* 与 MCAP strict 同口径：验证与交付绑定同一份快照字节，
     * 源文件 open 后被改写不影响回放数据。 */
    BagReader* r = bag_reader_open_fp(snapshot_file(path), path);
    if (!r) return NULL;
    r->strict_snapshot = true;
    if (bag_reader_level(r) != BAG_INTEGRITY_FULL_CRC || r->flags != 0) {
        bag_reader_close(r);
        return NULL;  /* 降级/旧格式/salvage 前缀不冒充完整证据 */
    }
    return r;
}

/* ── Read one record ──────────────────────────────────────── */

/**
 * Load a record payload into a Message.
 *
 * Small payloads stay inline. Payloads larger than MSG_INLINE_MAX_SIZE are
 * heap-allocated and exposed through `_loaned_data`; callers must release them
 * with release_record_payload() after the message has been delivered. Keeping
 * the heap allocation out of Message.data[] is required because Message.data
 * is only MSG_INLINE_MAX_SIZE bytes since the zero-copy refactor.
 */
static int attach_record_payload(FILE* fp, uint32_t dsize, Message* msg_out) {
    if (dsize > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;
    if (!msg_out) {
        return (dsize == 0 || fseek(fp, (long)dsize, SEEK_CUR) == 0) ? 0 : ERR_IO;
    }
    if (dsize == 0) {
        msg_out->payload_kind = MSG_PAYLOAD_INLINE;
        return 0;
    }
    if (dsize <= MSG_INLINE_MAX_SIZE) {
        if (fread(msg_out->data, 1, dsize, fp) != dsize) return ERR_IO;
        msg_out->payload_kind = MSG_PAYLOAD_INLINE;
        return 0;
    }
    uint8_t* heap = (uint8_t*)malloc(dsize);
    if (!heap) return ERR_NOMEM;
    if (fread(heap, 1, dsize, fp) != dsize) {
        free(heap);
        return ERR_IO;
    }
    msg_out->_loaned_data = heap;
    msg_out->payload_kind = MSG_PAYLOAD_LOANED;
    return 0;
}

/** Release a payload allocated by attach_record_payload(). */
static void release_record_payload(Message* msg) {
    if (!msg) return;
    if (msg->payload_kind == MSG_PAYLOAD_LOANED && msg->_loaned_data) {
        free((void*)msg->_loaned_data);
    }
    msg->_loaned_data = NULL;
    msg->payload_kind = MSG_PAYLOAD_INLINE;
    msg->data_size = 0;
}

/**
 * Read one v2 record.
 * Returns 1 on success, 0 on EOF, -1 on error.
 */
static int read_record_v3(FILE* fp, uint64_t* ts_out, Message* msg_out) {
    uint32_t type_id, schema_hash;
    uint8_t  schema_ver, endian;
    size_t got = fread(&type_id, 1, sizeof(type_id), fp);
    if (got == 0) return feof(fp) ? 0 : ERR_IO;   /* 正常 EOF */
    if (got < sizeof(type_id)) return ERR_IO;     /* 截断 ≠ EOF */
    if (fread(&schema_hash, sizeof(schema_hash), 1, fp) != 1) return ERR_IO;  /* v3 +4B */
    if (fread(&schema_ver, sizeof(schema_ver), 1, fp) != 1) return ERR_IO;
    if (fread(&endian, sizeof(endian), 1, fp) != 1) return ERR_IO;
    if (endian != 0 && endian != 0x12 && endian != 0x21) return ERR_IO;

    uint64_t ts;
    if (fread(&ts, sizeof(ts), 1, fp) != 1) return ERR_IO;

    uint8_t tlen;
    if (fread(&tlen, sizeof(tlen), 1, fp) != 1) return ERR_IO;

    /* Clamp tlen to fit buffer — defensive against corrupted files.
     * Also avoids FORTIFY_SOURCE false-positive stack overflow when
     * the compiler cannot prove tlen < sizeof(topic). */
    if (tlen >= MSG_BUS_MAX_TOPIC_LEN) return ERR_IO;

    char topic[MSG_BUS_MAX_TOPIC_LEN];
    memset(topic, 0, sizeof(topic));
    if (tlen > 0 && fread(topic, 1, tlen, fp) != tlen) return ERR_IO;

    uint32_t dsize;
    if (fread(&dsize, sizeof(dsize), 1, fp) != 1) return ERR_IO;
    if (dsize > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;

    if (ts_out)  *ts_out = ts;
    if (msg_out) {
        memset(msg_out, 0, sizeof(*msg_out));
        snprintf(msg_out->topic,  MSG_BUS_MAX_TOPIC_LEN,  "%s", topic);
        snprintf(msg_out->sender, MSG_BUS_MAX_SENDER_LEN, "bag_replay");
        msg_out->timestamp_us   = ts;
        msg_out->type           = MSG_TYPE_PUBLISH;
        msg_out->data_size      = dsize;
        msg_out->type_id        = type_id;
        msg_out->schema_hash    = schema_hash;
        msg_out->schema_version = schema_ver;
        msg_out->endian_marker  = endian;
    }
    int payload_rc = attach_record_payload(fp, dsize, msg_out);
    if (payload_rc != 0) return payload_rc;
    return 1;
}

/* v2 reader: schema_hash 默认 0（serializer_check_compat 退化路径），
 * 保留以兼容 v2 录制的 bag 文件回放。 */
static int read_record_v2(FILE* fp, uint64_t* ts_out, Message* msg_out) {
    uint32_t type_id;
    uint8_t  schema_ver, endian;
    size_t got = fread(&type_id, 1, sizeof(type_id), fp);
    if (got == 0) return feof(fp) ? 0 : ERR_IO;
    if (got < sizeof(type_id)) return ERR_IO;
    if (fread(&schema_ver, sizeof(schema_ver), 1, fp) != 1) return ERR_IO;
    if (fread(&endian, sizeof(endian), 1, fp) != 1) return ERR_IO;
    if (endian != 0 && endian != 0x12 && endian != 0x21) return ERR_IO;

    uint64_t ts;
    if (fread(&ts, sizeof(ts), 1, fp) != 1) return ERR_IO;

    uint8_t tlen;
    if (fread(&tlen, sizeof(tlen), 1, fp) != 1) return ERR_IO;

    /* Clamp tlen to fit buffer — defensive against corrupted files.
     * Also avoids FORTIFY_SOURCE false-positive stack overflow when
     * the compiler cannot prove tlen < sizeof(topic). */
    if (tlen >= MSG_BUS_MAX_TOPIC_LEN) return ERR_IO;

    char topic[MSG_BUS_MAX_TOPIC_LEN];
    memset(topic, 0, sizeof(topic));
    if (tlen > 0 && fread(topic, 1, tlen, fp) != tlen) return ERR_IO;

    uint32_t dsize;
    if (fread(&dsize, sizeof(dsize), 1, fp) != 1) return ERR_IO;
    if (dsize > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;

    if (ts_out)  *ts_out = ts;
    if (msg_out) {
        memset(msg_out, 0, sizeof(*msg_out));
        snprintf(msg_out->topic,  MSG_BUS_MAX_TOPIC_LEN,  "%s", topic);
        snprintf(msg_out->sender, MSG_BUS_MAX_SENDER_LEN, "bag_replay");
        msg_out->timestamp_us   = ts;
        msg_out->type           = MSG_TYPE_PUBLISH;
        msg_out->data_size      = dsize;
        msg_out->type_id        = type_id;
        msg_out->schema_hash    = 0;  /* v2 file 缺，按 0 处理 */
        msg_out->schema_version = schema_ver;
        msg_out->endian_marker  = endian;
    }
    int payload_rc = attach_record_payload(fp, dsize, msg_out);
    if (payload_rc != 0) return payload_rc;
    return 1;
}

/**
 * Read one legacy record.
 * Returns 1 on success, 0 on EOF, -1 on error.
 */
static int read_record_legacy(FILE* fp, uint64_t* ts_out, Message* msg_out) {
    uint64_t ts;
    size_t got = fread(&ts, 1, sizeof(ts), fp);
    if (got == 0) return feof(fp) ? 0 : ERR_IO;
    if (got < sizeof(ts)) return ERR_IO;          /* 截断 ≠ EOF */

    uint8_t tlen;
    if (fread(&tlen, sizeof(tlen), 1, fp) != 1) return ERR_IO;

    /* Clamp tlen to fit buffer — defensive against corrupted files.
     * Also avoids FORTIFY_SOURCE false-positive stack overflow when
     * the compiler cannot prove tlen < sizeof(topic). */
    if (tlen >= MSG_BUS_MAX_TOPIC_LEN) return ERR_IO;

    char topic[MSG_BUS_MAX_TOPIC_LEN];
    memset(topic, 0, sizeof(topic));
    if (tlen > 0 && fread(topic, 1, tlen, fp) != tlen) return ERR_IO;

    uint32_t dsize;
    if (fread(&dsize, sizeof(dsize), 1, fp) != 1) return ERR_IO;

    if (dsize > MSG_BUS_MAX_DATA_SIZE) return ERR_IO;

    if (ts_out)  *ts_out = ts;
    if (msg_out) {
        memset(msg_out, 0, sizeof(*msg_out));
        snprintf(msg_out->topic, MSG_BUS_MAX_TOPIC_LEN, "%s", topic);
        snprintf(msg_out->sender, MSG_BUS_MAX_SENDER_LEN, "%s", "bag_replay");
        msg_out->timestamp_us = ts;
        msg_out->type         = MSG_TYPE_PUBLISH;
        msg_out->data_size    = dsize;
        /* Legacy: type_id = 0 (raw) */
    }
    int payload_rc = attach_record_payload(fp, dsize, msg_out);
    if (payload_rc != 0) return payload_rc;
    return 1;
}

static int read_record(BagReader* r, uint64_t* ts_out, Message* msg_out) {
    if (r && r->is_v2 && r->index_offset >= r->data_start) {
        long pos = ftell(r->fp);
        if (pos >= 0 && (uint64_t)pos >= r->index_offset)
            return 0;
    }
    if (r->is_v2) {
        /* v3/v4 record 头部含 schema_hash；v2 缺字段按 0 处理 */
        int rc = (r->bag_version >= 3) ? read_record_v3(r->fp, ts_out, msg_out)
                                       : read_record_v2(r->fp, ts_out, msg_out);
        if (rc == 1) {
            long pos = ftell(r->fp);
            if (pos < 0 || (uint64_t)pos > r->index_offset) return ERR_IO;
        }
        return rc;
    }
    return read_record_legacy(r->fp, ts_out, msg_out);
}

/* ── Sleep ────────────────────────────────────────────────── */

static void sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(us / 1000000ULL);
    ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    nanosleep(&ts, NULL);
}

static bool should_stop_replay(const BagReplayOptions* options) {
    return options && options->should_stop &&
           options->should_stop(options->should_stop_user_data);
}

static int sleep_interruptible_us(uint64_t us, const BagReplayOptions* options) {
    while (us > 0) {
        if (should_stop_replay(options)) return ERR_TIMEOUT;
        uint64_t chunk = (us > 10000ULL) ? 10000ULL : us;
        sleep_us(chunk);
        us -= chunk;
    }
    return ERR_OK;
}

static bool topic_matches_filter(const char* topic, const char* topic_filter) {
    if (!topic_filter || topic_filter[0] == '\0' || strcmp(topic_filter, "*") == 0)
        return true;
    return strcmp(topic, topic_filter) == 0;
}

static int deliver_replayed_message(const BagReplayOptions* options, const Message* msg) {
    if (!options || !msg) return ERR_INVALID_PARAM;
    if (options->publish_fn)
        return options->publish_fn(msg, options->publish_user_data);
    if (options->bus)
        return message_bus_publish(options->bus, msg->topic, msg->sender,
                                   message_bus_message_data(msg), msg->data_size);
    printf("[bag_play] ts=%" PRIu64 " topic=%s size=%u type_id=0x%08x\n",
           msg->timestamp_us, msg->topic, msg->data_size, msg->type_id);
    return ERR_OK;
}

int bag_reader_get_time_bounds(BagReader* r, uint64_t* first_ts_us, uint64_t* last_ts_us) {
    if (!r || !r->fp) return ERR_INVALID_PARAM;
    if (r->time_bounds_valid) {
        if (first_ts_us) *first_ts_us = r->first_ts_us;
        if (last_ts_us)  *last_ts_us  = r->last_ts_us;
        return ERR_OK;
    }

    if (r->is_v2 && r->msg_count == 0) {
        r->first_ts_us = 0;
        r->last_ts_us = 0;
        r->time_bounds_valid = true;
        if (first_ts_us) *first_ts_us = 0;
        if (last_ts_us)  *last_ts_us = 0;
        return ERR_OK;
    }

    long saved_pos = ftell(r->fp);
    if (saved_pos < 0) saved_pos = (long)r->data_start;

    if (r->is_v2) {
        Message msg;
        uint64_t ts = 0;
        fseek(r->fp, (long)r->data_start, SEEK_SET);
        int rc = read_record(r, &ts, &msg);
        if (rc != 1) {
            release_record_payload(&msg);
            fseek(r->fp, saved_pos, SEEK_SET);
            return ERR_IO;
        }
        release_record_payload(&msg);
        r->first_ts_us = ts;
        r->last_ts_us = ts + r->duration_us;
    } else {
        fseek(r->fp, (long)r->data_start, SEEK_SET);
        Message msg;
        uint64_t ts = 0;
        bool first = true;
        int rc = 0;
        while ((rc = read_record(r, &ts, &msg)) == 1) {
            release_record_payload(&msg);
            if (first) {
                r->first_ts_us = ts;
                first = false;
            }
            r->last_ts_us = ts;
        }
        if (rc < 0) {
            fseek(r->fp, saved_pos, SEEK_SET);
            return rc;
        }
        if (first) {
            r->first_ts_us = 0;
            r->last_ts_us = 0;
        }
    }

    r->time_bounds_valid = true;
    fseek(r->fp, saved_pos, SEEK_SET);
    if (first_ts_us) *first_ts_us = r->first_ts_us;
    if (last_ts_us)  *last_ts_us  = r->last_ts_us;
    return ERR_OK;
}

static int bag_reader_play_absolute_window(BagReader* r,
                                           const BagReplayOptions* options,
                                           uint64_t start_us,
                                           uint64_t end_us,
                                           uint64_t* played_count) {
    if (!r || !r->fp || !options) return ERR_INVALID_PARAM;
    if (options->speed < 0.0) return ERR_INVALID_PARAM;
    if (!r->integrity_warned) {
        r->integrity_warned = true;
        BagIntegrityLevel level = bag_reader_level(r);
        if (level != BAG_INTEGRITY_FULL_CRC || r->flags != 0) {
            fprintf(stderr,
                    "[bag] WARN replaying '%s': integrity=%s flags=0x%x"
                    "%s%s — not a complete verified recording\n",
                    r->path, bag_integrity_level_name(level), r->flags,
                    (r->flags & BAG_FLAG_INCOMPLETE) ? " INCOMPLETE" : "",
                    (r->flags & BAG_FLAG_INDEX_PARTIAL)
                        ? " INDEX_PARTIAL" : "");
        }
    }
    if (end_us > 0 && end_us < start_us) return ERR_INVALID_PARAM;

    uint64_t total = 0;
    int rc = ERR_OK;

    do {
        if (should_stop_replay(options)) break;
        fseek(r->fp, (long)r->data_start, SEEK_SET);

        uint64_t prev_ts = 0;
        bool first_emitted = true;
        bool emitted_this_pass = false;
        uint64_t scanned_this_pass = 0;
        bool reached_eof = false;
        Message msg;
        uint64_t ts = 0;

        while (!should_stop_replay(options)) {
            rc = read_record(r, &ts, &msg);
            if (rc == 0) { rc = ERR_OK; reached_eof = true; break; }
            if (rc < 0)  goto done;
            scanned_this_pass++;

            if (start_us > 0 && ts < start_us) {
                release_record_payload(&msg);
                continue;
            }
            if (end_us   > 0 && ts > end_us) {
                release_record_payload(&msg);
                rc = ERR_OK;
                break;
            }
            if (!topic_matches_filter(msg.topic, options->topic_filter)) {
                release_record_payload(&msg);
                continue;
            }

            if (first_emitted) {
                prev_ts = ts;
                first_emitted = false;
            } else if (options->speed > 0.0) {
                /* 多线程录制时不同 topic 的时钟源/写入顺序可能使相邻记录时间戳
                 * 轻微倒挂(实测 up to ~300us, 数百处)。若直接 uint64 相减会下溢
                 * 成 ~584 年 → sleep_interruptible_us 近似永久睡眠, 1× 回放冻结。
                 * 倒挂视为 0 间隙(不 sleep), 不追赶、不倒退。 */
                uint64_t gap_us = (ts > prev_ts) ? (ts - prev_ts) : 0;
                uint64_t delay = (uint64_t)((double)gap_us / options->speed);
                rc = sleep_interruptible_us(delay, options);
                if (rc == ERR_TIMEOUT) { rc = ERR_OK; release_record_payload(&msg); goto done; }
                if (rc != ERR_OK) { release_record_payload(&msg); goto done; }
                prev_ts = ts;
            }

            if (options->drive_sim_clock || clock_is_sim_mode())
                clock_set_sim_time(ts);

            rc = deliver_replayed_message(options, &msg);
            release_record_payload(&msg);
            if (rc != ERR_OK) goto done;
            total++;
            emitted_this_pass = true;
        }
        /* 干净 EOF 但扫描数 ≠ header msg_count = 记录区截断/损坏，
         * 与正常播完分开报错（窗口提前结束/should_stop 不在此列）。 */
        if (reached_eof && r->is_v2 && scanned_this_pass != r->msg_count) {
            rc = ERR_IO;
            goto done;
        }
        if (!emitted_this_pass) break;
    } while (options->loop && !should_stop_replay(options));

done:
    if (played_count) *played_count = total;
    return rc;
}

/* ── Playback ──────────────────────────────────────────────── */

int bag_reader_play_with_options(BagReader* r,
                                 const BagReplayOptions* options,
                                 uint64_t* played_count) {
    if (!r || !options) return ERR_INVALID_PARAM;

    uint64_t first_ts = 0;
    int rc = bag_reader_get_time_bounds(r, &first_ts, NULL);
    if (rc != ERR_OK) {
        if (played_count) *played_count = 0;
        return rc;
    }

    uint64_t start_us = 0;
    uint64_t end_us = 0;
    if (options->start_offset_us > 0) start_us = first_ts + options->start_offset_us;
    if (options->end_offset_us > 0)   end_us   = first_ts + options->end_offset_us;
    if (end_us > 0 && end_us < start_us) {
        if (played_count) *played_count = 0;
        return ERR_INVALID_PARAM;
    }
    return bag_reader_play_absolute_window(r, options, start_us, end_us, played_count);
}

int bag_reader_play_filtered(BagReader* r, MessageBus* bus, float speed,
                             const char* topic_filter,
                             uint64_t start_us, uint64_t end_us) {
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.bus = bus;
    options.speed = speed;
    options.topic_filter = topic_filter;
    options.drive_sim_clock = clock_is_sim_mode();

    uint64_t played = 0;
    int rc = bag_reader_play_absolute_window(r, &options, start_us, end_us, &played);
    if (rc != ERR_OK) return rc;
    if (played > (uint64_t)INT_MAX) return ERR_OVERFLOW;
    return (int)played;
}

int bag_reader_play(BagReader* r, MessageBus* bus, float speed) {
    return bag_reader_play_filtered(r, bus, speed, NULL, 0, 0);
}

/* ── Metadata ──────────────────────────────────────────────── */

int bag_reader_info(BagReader* r, uint64_t* msg_count, uint64_t* duration_us) {
    if (!r || !r->fp) return ERR_INVALID_PARAM;

    if (r->is_v2 && r->bag_version >= 5) {
        /* v5 header 已经 CRC 验证，可信 */
        if (msg_count)   *msg_count   = r->msg_count;
        if (duration_us) *duration_us = r->duration_us;
        return 0;
    }

    /* v2-v4/legacy: header 未验证，全扫描实数不冒充事实 */
    fseek(r->fp, (long)r->data_start, SEEK_SET);

    uint64_t count    = 0;
    uint64_t first_ts = 0;
    uint64_t last_ts  = 0;
    bool     first    = true;

    uint64_t ts;
    Message msg;

    int scan_rc = 0;
    while ((scan_rc = read_record(r, &ts, &msg)) == 1) {
        release_record_payload(&msg);
        count++;
        if (first) { first_ts = ts; first = false; }
        last_ts = ts;
    }

    if (scan_rc < 0) return scan_rc;   /* 截断不冒充完整扫描 */
    if (r->is_v2 && count != r->msg_count) return ERR_IO;
    if (msg_count)   *msg_count   = count;
    if (duration_us) *duration_us = (last_ts > first_ts) ? (last_ts - first_ts) : 0;
    r->msg_count = count;
    r->duration_us = (last_ts > first_ts) ? (last_ts - first_ts) : 0;
    r->first_ts_us = first ? 0 : first_ts;
    r->last_ts_us = first ? 0 : last_ts;
    r->time_bounds_valid = true;

    fseek(r->fp, (long)r->data_start, SEEK_SET);
    return 0;
}

int bag_reader_flags(BagReader* r, uint32_t* flags) {
    if (!r || !flags) return ERR_INVALID_PARAM;
    *flags = r->flags;
    return ERR_OK;
}

int bag_reader_get_topics(BagReader* r, char topics[][64], int max_count,
                          uint64_t* counts) {
    if (!r || !r->fp || !topics || max_count <= 0) return ERR_INVALID_PARAM;

    if (r->is_v2 && r->msg_count == 0) return 0;
    if (r->is_v2 && r->bag_version >= 5 &&
        !(r->flags & BAG_FLAG_INDEX_PARTIAL) && r->index_count > 0) {
        /* v5 非 partial：索引已在 open 与记录区对账，快路径可信 */
        int n = (r->index_count < max_count) ? r->index_count : max_count;
        for (int i = 0; i < n; i++) {
            snprintf(topics[i], 64, "%s", r->index[i].topic);
            if (counts) counts[i] = r->index[i].count;
        }
        return n;
    }

    /* INDEX_PARTIAL / 旧格式 / legacy：全扫描精确计数，不拿残缺索引
     * 或未验证索引冒充完整清单（溢出 topic 不静默缺席）。 */
    fseek(r->fp, (long)r->data_start, SEEK_SET);

    typedef struct { char topic[64]; uint64_t count; } SeenTopic;
    SeenTopic* seen = NULL;
    size_t seen_count = 0, seen_cap = 0;
    uint64_t scanned = 0;
    uint64_t ts;
    Message msg;
    int scan_rc = 0;
    while ((scan_rc = read_record(r, &ts, &msg)) == 1) {
        release_record_payload(&msg);
        scanned++;
        size_t i;
        for (i = 0; i < seen_count; i++) {
            if (strcmp(seen[i].topic, msg.topic) == 0) {
                seen[i].count++;
                break;
            }
        }
        if (i == seen_count) {
            if (seen_count == seen_cap) {
                size_t cap = seen_cap ? seen_cap * 2 : 64;
                SeenTopic* grown =
                    (SeenTopic*)realloc(seen, cap * sizeof(SeenTopic));
                if (!grown) { free(seen); return ERR_NOMEM; }
                seen = grown;
                seen_cap = cap;
            }
            snprintf(seen[seen_count].topic, 64, "%s", msg.topic);
            seen[seen_count].count = 1;
            seen_count++;
        }
    }
    if (scan_rc < 0) { free(seen); return scan_rc; }
    if (r->is_v2 && scanned != r->msg_count) {
        free(seen);
        return ERR_IO;  /* 索引/header 与记录区不一致显形 */
    }
    int n = seen_count < (size_t)max_count ? (int)seen_count : max_count;
    for (int i = 0; i < n; i++) {
        snprintf(topics[i], 64, "%s", seen[i].topic);
        if (counts) counts[i] = seen[i].count;
    }
    free(seen);
    fseek(r->fp, (long)r->data_start, SEEK_SET);
    return n;
}

int bag_reader_get_index_entry(BagReader* r, const char* topic,
                               BagIndexInfo* entry) {
    if (!r || !topic || !entry) return ERR_INVALID_PARAM;
    for (int i = 0; i < r->index_count; i++) {
        if (strcmp(r->index[i].topic, topic) == 0) {
            memset(entry, 0, sizeof(*entry));
            snprintf(entry->topic, sizeof(entry->topic), "%s", r->index[i].topic);
            entry->count = r->index[i].count;
            entry->first_offset = r->index[i].first_offset;
            entry->last_offset = r->index[i].last_offset;
            entry->type_id = r->index[i].type_id;
            entry->schema_hash = r->index[i].schema_hash;
            entry->schema_version = r->index[i].schema_version;
            return ERR_OK;
        }
    }
    return ERR_NOT_FOUND;
}

int bag_reader_get_type_info_ex(BagReader* r, const char* topic,
                                uint32_t* type_id, uint32_t* schema_hash,
                                uint8_t* schema_ver) {
    BagIndexInfo entry;
    int rc = bag_reader_get_index_entry(r, topic, &entry);
    if (rc != ERR_OK) return rc;
    if (type_id)     *type_id     = entry.type_id;
    if (schema_hash) *schema_hash = entry.schema_hash;
    if (schema_ver)  *schema_ver  = entry.schema_version;
    return ERR_OK;
}

int bag_reader_get_type_info(BagReader* r, const char* topic,
                             uint32_t* type_id, uint8_t* schema_ver) {
    return bag_reader_get_type_info_ex(r, topic, type_id, NULL, schema_ver);
}
