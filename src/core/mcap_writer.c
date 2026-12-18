/**
 * mcap_writer.c — 轻量 MCAP 录制器（JSON 编码）
 *
 * 生成 Foxglove Studio 直接可打开的 .mcap 文件。
 * 只依赖标准 C 库，无需 protobuf/zstd。
 *
 * 用法:
 *   McapWriter* w = mcap_writer_open("demo.mcap");
 *   mcap_writer_register_channel(w, "sensor/lidar", "LidarFrame", lidar_schema_json);
 *   mcap_writer_write_msg(w, ch_id, timestamp_ns, json_data, json_len);
 *   mcap_writer_close(w);
 */

#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <inttypes.h>
#include <time.h>

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#include <arpa/inet.h>  /* htonl, htonll */
#else
/* 简单回退 */
#define htonl(x) ((((x)&0xFF)<<24)|(((x)&0xFF00)<<8)|(((x)&0xFF0000)>>8)|(((x)&0xFF000000)>>24))
static inline uint64_t htonll(uint64_t x) {
    return ((uint64_t)htonl((uint32_t)(x))<<32)|htonl((uint32_t)(x>>32));
}
#endif

#define MCAP_MAGIC "\x89MCAP0\r\n"  /* 标准 magic（旧私有格式 reader 只读兼容） */
#define MCAP_MAGIC_LEN 8

#define MCAP_OP_HEADER       1
#define MCAP_OP_FOOTER       2
#define MCAP_OP_SCHEMA       3
#define MCAP_OP_CHANNEL      4
#define MCAP_OP_MESSAGE      5
#define MCAP_OP_CHUNK        6
#define MCAP_OP_MESSAGE_INDEX 7
#define MCAP_OP_CHUNK_INDEX   8
#define MCAP_OP_DATA_END      15

#define MCAP_MAX_CHANNELS 32
#define MCAP_BUF_SIZE (4*1024*1024)

typedef struct {
    uint16_t id;
    char     topic[128];
    char     schema_name[64];
    char     encoding[16];
    uint16_t schema_id;
    uint64_t message_count;
} McapChannel;

typedef struct {
    FILE*    fp;
    char     profile[32];
    uint64_t start_time;       /* ns since epoch */
    uint64_t last_write_offset; /* for summary */

    McapChannel channels[MCAP_MAX_CHANNELS];
    uint16_t channel_count;
    uint16_t schema_count;

    uint8_t  buf[MCAP_BUF_SIZE];  /* 写缓冲 */
    size_t   buf_used;
} McapWriter;

/* ── 小端序写入 ──────────────────────────────────────────── */

static inline void w8(uint8_t* dst, uint8_t v)  { dst[0] = v; }
static inline void w16(uint8_t* dst, uint16_t v) { dst[0]=v; dst[1]=v>>8; }
static inline void w32(uint8_t* dst, uint32_t v) { dst[0]=v;dst[1]=v>>8;dst[2]=v>>16;dst[3]=v>>24; }
static inline void w64(uint8_t* dst, uint64_t v) {
    w32(dst, (uint32_t)v); w32(dst+4, (uint32_t)(v>>32));
}

/* ── 内部: 写一条 MCAP 记录 ─────────────────────────────── */

static int write_record(FILE* fp, uint8_t op, const uint8_t* data, uint32_t len) {
    uint8_t hdr[5];
    hdr[0] = op;
    w32(hdr+1, len);
    if (fwrite(hdr, 5, 1, fp) != 1) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;
    return 0;
}

/* ── 内部: 写一条 MCAP 记录（两段拼接，减少 malloc）────── */

static int write_record2(FILE* fp, uint8_t op,
                         const uint8_t* d1, uint32_t l1,
                         const uint8_t* d2, uint32_t l2) {
    uint32_t total = l1 + l2;
    uint8_t hdr[5];
    hdr[0] = op;
    w32(hdr+1, total);
    if (fwrite(hdr, 5, 1, fp) != 1) return -1;
    if (l1 > 0 && fwrite(d1, 1, l1, fp) != l1) return -1;
    if (l2 > 0 && fwrite(d2, 1, l2, fp) != l2) return -1;
    return 0;
}

/* ── 内部: 写 Header ─────────────────────────────────────── */

static int write_header(McapWriter* w) {
    /* 标准 Header: profile string + library string（u32 长度） */
    uint8_t data[512];
    size_t off = 0;
    uint32_t plen = (uint32_t)strlen(w->profile);
    const char* library = "kunautodrive";
    uint32_t llen = (uint32_t)strlen(library);
    if (4 + plen + 4 + llen > sizeof(data)) return -1;
    w32(data + off, plen); off += 4;
    memcpy(data + off, w->profile, plen); off += plen;
    w32(data + off, llen); off += 4;
    memcpy(data + off, library, llen); off += llen;
    return write_record(w->fp, MCAP_OP_HEADER, data, (uint32_t)off);
}

/* ── 内部: 写 Footer ─────────────────────────────────────── */

static int write_footer(McapWriter* w) {
    uint8_t data[20];
    w64(data,     0);                     /* summary_start (0 = no summary) */
    w64(data+8,   0);                     /* summary_offset_start */
    w32(data+16,  0);                     /* summary_crc */
    return write_record(w->fp, MCAP_OP_FOOTER, data, 20);
}

/* ── 内部: 写 Schema ─────────────────────────────────────── */

static int write_schema(McapWriter* w, uint16_t id, const char* name,
                        const char* encoding, const char* schema_data) {
    /* 标准 Schema: id(2) + name/encoding string(u32) + data bytes(u32) */
    uint32_t nlen = (uint32_t)strlen(name);
    uint32_t elen = (uint32_t)strlen(encoding);
    uint32_t dlen = (uint32_t)strlen(schema_data);
    uint32_t total = 2 + 4 + nlen + 4 + elen + 4 + dlen;

    uint8_t* buf = (uint8_t*)malloc(total);
    if (!buf) return -1;
    size_t off = 0;
    w16(buf+off, id); off += 2;
    w32(buf+off, nlen); off += 4;
    memcpy(buf+off, name, nlen); off += nlen;
    w32(buf+off, elen); off += 4;
    memcpy(buf+off, encoding, elen); off += elen;
    w32(buf+off, dlen); off += 4;
    memcpy(buf+off, schema_data, dlen); off += dlen;

    int rc = write_record(w->fp, MCAP_OP_SCHEMA, buf, (uint32_t)off);
    free(buf);
    return rc;
}

/* ── 内部: 写 Channel 记录 ───────────────────────────────── */

static int write_channel_record(McapWriter* w, McapChannel* ch) {
    /* 标准 Channel: id/schema_id(2+2) + topic/encoding string(u32)
     * + metadata map(u32 条数) */
    uint32_t tlen = (uint32_t)strlen(ch->topic);
    uint8_t buf[256];
    size_t off = 0;
    if (2 + 2 + 4 + tlen + 4 + 4 + 4 > sizeof(buf)) return -1;
    w16(buf+off, ch->id); off += 2;
    w16(buf+off, ch->schema_id); off += 2;
    w32(buf+off, tlen); off += 4;
    memcpy(buf+off, ch->topic, tlen); off += tlen;
    w32(buf+off, 4); off += 4;  /* message_encoding "json" */
    memcpy(buf+off, "json", 4); off += 4;
    w32(buf+off, 0); off += 4;  /* metadata: 0 entries */
    return write_record(w->fp, MCAP_OP_CHANNEL, buf, (uint32_t)off);
}

/* ══════════════════════════════════════════════════════════ */
/* 公共 API                                                    */
/* ══════════════════════════════════════════════════════════ */

McapWriter* mcap_writer_open(const char* path, const char* profile) {
    if (!path || (profile && strlen(profile) >= 32)) return NULL;
    McapWriter* w = (McapWriter*)calloc(1, sizeof(McapWriter));
    if (!w) return NULL;

    w->fp = fopen(path, "wb");
    if (!w->fp) { free(w); return NULL; }

    snprintf(w->profile, sizeof(w->profile), "%s", profile ? profile : "x-json");
    /* Magic + Header 写失败显式 open 失败，不留半成品 writer */
    if (fwrite(MCAP_MAGIC, 1, MCAP_MAGIC_LEN, w->fp) != MCAP_MAGIC_LEN ||
        write_header(w) != 0) {
        fclose(w->fp);
        free(w);
        return NULL;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    w->start_time = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

    return w;
}

uint16_t mcap_writer_register_channel(McapWriter* w, const char* topic,
                                      const char* schema_name,
                                      const char* schema_json) {
    if (!w || !topic || !schema_name || !schema_json ||
        w->channel_count >= MCAP_MAX_CHANNELS ||
        strlen(topic) >= sizeof(w->channels[0].topic) ||
        strlen(schema_name) >= sizeof(w->channels[0].schema_name))
        return 0;  /* 超长不截断登记 */

    McapChannel* ch = &w->channels[w->channel_count];
    ch->id         = (uint16_t)(w->channel_count + 1);
    ch->schema_id  = (uint16_t)(w->schema_count + 1);

    snprintf(ch->topic, sizeof(ch->topic), "%s", topic);
    snprintf(ch->schema_name, sizeof(ch->schema_name), "%s", schema_name);
    snprintf(ch->encoding, sizeof(ch->encoding), "json");

    /* Schema/Channel 任一写失败返回 0 号 id 显式失败，不登记半成品 channel */
    if (write_schema(w, ch->schema_id, schema_name, "jsonschema",
                     schema_json) != 0)
        return 0;
    w->schema_count++;
    if (write_channel_record(w, ch) != 0) return 0;

    w->channel_count++;
    return ch->id;
}

int mcap_writer_write_msg(McapWriter* w, uint16_t channel_id,
                          uint64_t log_time_ns, /* 0 表示用当前时间 */
                          const char* json_data, uint32_t json_len) {
    if (!w || channel_id == 0 || channel_id > w->channel_count ||
        (json_len > 0 && !json_data)) return -1;

    if (log_time_ns == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        log_time_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }

    McapChannel* ch = &w->channels[channel_id - 1];

    /* Message record: channel_id(2) + sequence(4) + log_time(8) + publish_time(8) + data */
    uint32_t seq = (uint32_t)(ch->message_count + 1);
    uint8_t hdr[22];
    w16(hdr,     channel_id);
    w32(hdr+2,   seq);
    w64(hdr+6,   log_time_ns);
    w64(hdr+14,  log_time_ns); /* publish_time = log_time for simplicity */

    int rc = write_record2(w->fp, MCAP_OP_MESSAGE, hdr, 22,
                           (const uint8_t*)json_data, json_len);
    if (rc == 0) {
        ch->message_count++;
        w->last_write_offset = (uint64_t)ftell(w->fp);
    }
    return rc;
}

int mcap_writer_close(McapWriter** pw) {
    if (!pw || !*pw) return -1;
    McapWriter* w = *pw;

    int rc = 0;
    if (write_footer(w) != 0) rc = -1;
    if (fwrite(MCAP_MAGIC, 1, MCAP_MAGIC_LEN, w->fp) != MCAP_MAGIC_LEN)
        rc = -1;
    if (fflush(w->fp) != 0) rc = -1;
    uint64_t total_bytes = (uint64_t)ftell(w->fp);

    printf("\n[McapWriter] %s: %"PRIu64" bytes, %u channels\n",
           "closed", total_bytes, w->channel_count);
    for (uint16_t i = 0; i < w->channel_count; i++) {
        printf("  channel[%u] \"%s\": %"PRIu64" msgs\n",
               w->channels[i].id, w->channels[i].topic,
               w->channels[i].message_count);
    }

    if (fclose(w->fp) != 0) rc = -1;
    free(w);
    *pw = NULL;
    return rc;
}

/* ── 便捷: 构造简单 JSON 消息 ─────────────────────────────── */

int mcap_writer_write_json(McapWriter* w, uint16_t channel_id,
                           uint64_t log_time_ns,
                           const char* fmt, ...) {
    char json[4096];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(json, sizeof(json), fmt, ap);
    va_end(ap);
    if (len < 0 || (size_t)len >= sizeof(json)) return -1;
    return mcap_writer_write_msg(w, channel_id, log_time_ns, json, (uint32_t)len);
}

/* ── 全局单例（方便各模块共享同一个 mcap 文件）────────────── */

static McapWriter* g_mcap = NULL;

McapWriter* mcap_writer_global(void) { return g_mcap; }

void mcap_writer_set_global(McapWriter* w) { g_mcap = w; }
