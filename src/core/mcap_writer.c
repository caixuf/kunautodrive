/**
 * mcap_writer.c — 轻量 MCAP 录制器（JSON 编码）
 *
 * 按 MCAP 规范（mcap.dev/spec）写标准格式：记录分帧
 * opcode(1B)+content_length(u64 LE)，字符串 u32 长度，map 为
 * u32 字节长+条目；DataEnd 带 data_section_crc（文件头到 DataEnd
 * 记录前全部字节），summary 区复制 Schema/Channel 并写 Statistics，
 * SummaryOffset 分组，Footer summary_crc 覆盖 summary 起到 footer
 * 的 summary_offset_start 字段末。无 chunk（消息直写 data section，
 * 规范允许），标准工具可读。只依赖标准 C 库。
 * CRC 只防损坏不防伪造（与 bag 同口径）。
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

typedef struct {
    uint16_t id;
    char     topic[128];
    char     schema_name[64];
    char     encoding[16];
    uint16_t schema_id;
    uint64_t message_count;
    char*    schema_json;  /* summary 区复制 Schema 记录用 */
} McapChannel;

typedef struct {
    FILE*    fp;
    char     profile[32];
    uint64_t start_time;       /* ns since epoch */
    uint64_t last_write_offset; /* for summary */

    McapChannel channels[MCAP_MAX_CHANNELS];
    uint16_t channel_count;
    uint16_t schema_count;
    uint64_t total_messages;
    uint64_t first_log_time_ns;
    uint64_t last_log_time_ns;
    uint64_t offset;        /* 已写字节数（summary 偏移对账用） */
    uint32_t data_crc;      /* data section CRC（DataEnd 前全部字节） */
    uint32_t summary_crc;   /* summary 起的增量 CRC */
    int      in_summary;    /* summary 区已开始，字节进 summary_crc */
    int      write_error;   /* 写失败锁存：文件已污染，后续全拒绝 */
} McapWriter;

/* ── 小端序写入 ──────────────────────────────────────────── */

static inline void w8(uint8_t* dst, uint8_t v)  { dst[0] = v; }
static inline void w16(uint8_t* dst, uint16_t v) { dst[0]=v; dst[1]=v>>8; }
static inline void w32(uint8_t* dst, uint32_t v) { dst[0]=v;dst[1]=v>>8;dst[2]=v>>16;dst[3]=v>>24; }
static inline void w64(uint8_t* dst, uint64_t v) {
    w32(dst, (uint32_t)v); w32(dst+4, (uint32_t)(v>>32));
}

/* ── CRC32（IEEE，与 bag 同多项式）──────────────────────── */

static uint32_t mcap_crc32_update(uint32_t crc, const uint8_t* data,
                                  size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

/* 所有字节经此落盘：偏移对账 + data/summary 双 CRC 增量。
 * 任一失败锁存 write_error，文件已污染不冒充可继续写。 */
static int write_bytes(McapWriter* w, const uint8_t* data, size_t len) {
    if (w->write_error) return -1;
    if (len > 0 && fwrite(data, 1, len, w->fp) != len) {
        w->write_error = 1;
        return -1;
    }
    if (w->in_summary)
        w->summary_crc = mcap_crc32_update(w->summary_crc, data, len);
    else
        w->data_crc = mcap_crc32_update(w->data_crc, data, len);
    w->offset += len;
    return 0;
}

/* ── 内部: 写一条 MCAP 记录（标准分帧 op + u64 长度）────── */

static int write_record(McapWriter* w, uint8_t op, const uint8_t* data,
                        uint32_t len) {
    uint8_t hdr[9];
    hdr[0] = op;
    w64(hdr + 1, len);
    if (write_bytes(w, hdr, sizeof(hdr)) != 0) return -1;
    if (len > 0 && write_bytes(w, data, len) != 0) return -1;
    return 0;
}

static int write_record2(McapWriter* w, uint8_t op,
                         const uint8_t* d1, uint32_t l1,
                         const uint8_t* d2, uint32_t l2) {
    uint8_t hdr[9];
    hdr[0] = op;
    w64(hdr + 1, (uint64_t)l1 + l2);
    if (write_bytes(w, hdr, sizeof(hdr)) != 0) return -1;
    if (l1 > 0 && write_bytes(w, d1, l1) != 0) return -1;
    if (l2 > 0 && write_bytes(w, d2, l2) != 0) return -1;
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
    return write_record(w, MCAP_OP_HEADER, data, (uint32_t)off);
}

/* ── 内部: Statistics / SummaryOffset / Footer ──────────── */

#define MCAP_OP_STATISTICS     11
#define MCAP_OP_SUMMARY_OFFSET 14

static int write_statistics(McapWriter* w) {
    /* message_count u64, schema_count u16, channel/attachment/
     * metadata/chunk_count u32, start/end u64,
     * channel_message_counts map<u16,u64>(u32 字节长+条目) */
    uint32_t map_bytes = (uint32_t)w->channel_count * (2 + 8);
    uint32_t total = 8 + 2 + 4 + 4 + 4 + 4 + 8 + 8 + 4 + map_bytes;
    uint8_t* buf = (uint8_t*)malloc(total);
    if (!buf) { w->write_error = 1; return -1; }
    size_t off = 0;
    w64(buf + off, w->total_messages); off += 8;
    w16(buf + off, w->schema_count); off += 2;
    w32(buf + off, w->channel_count); off += 4;
    w32(buf + off, 0); off += 4;  /* attachment_count */
    w32(buf + off, 0); off += 4;  /* metadata_count */
    w32(buf + off, 0); off += 4;  /* chunk_count */
    w64(buf + off, w->first_log_time_ns); off += 8;
    w64(buf + off, w->last_log_time_ns); off += 8;
    w32(buf + off, map_bytes); off += 4;
    for (uint16_t i = 0; i < w->channel_count; i++) {
        w16(buf + off, w->channels[i].id); off += 2;
        w64(buf + off, w->channels[i].message_count); off += 8;
    }
    int rc = write_record(w, MCAP_OP_STATISTICS, buf, (uint32_t)off);
    free(buf);
    return rc;
}

static int write_summary_offset(McapWriter* w, uint8_t group_opcode,
                                uint64_t group_start, uint64_t group_length) {
    uint8_t data[17];
    data[0] = group_opcode;
    w64(data + 1, group_start);
    w64(data + 9, group_length);
    return write_record(w, MCAP_OP_SUMMARY_OFFSET, data, sizeof(data));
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

    int rc = write_record(w, MCAP_OP_SCHEMA, buf, (uint32_t)off);
    free(buf);
    return rc;
}

/* ── 内部: 写 Channel 记录 ───────────────────────────────── */

static int write_channel_record(McapWriter* w, McapChannel* ch) {
    /* 标准 Channel: id/schema_id(2+2) + topic/encoding string(u32)
     * + metadata map(u32 字节长+条目；空 map 字节长 0) */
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
    w32(buf+off, 0); off += 4;  /* metadata map: 0 bytes */
    return write_record(w, MCAP_OP_CHANNEL, buf, (uint32_t)off);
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
    /* Magic + Header 写失败显式 open 失败，不留半成品 writer。
     * data_section_crc 覆盖文件头（含 magic）到 DataEnd 记录前。 */
    if (write_bytes(w, (const uint8_t*)MCAP_MAGIC, MCAP_MAGIC_LEN) != 0 ||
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
    if (!w || w->write_error || !topic || !schema_name || !schema_json ||
        w->channel_count >= MCAP_MAX_CHANNELS ||
        strlen(topic) >= sizeof(w->channels[0].topic) ||
        strlen(schema_name) >= sizeof(w->channels[0].schema_name))
        return 0;  /* 超长不截断登记；写失败锁存后不再登记 */

    McapChannel* ch = &w->channels[w->channel_count];
    memset(ch, 0, sizeof(*ch));
    ch->id         = (uint16_t)(w->channel_count + 1);
    ch->schema_id  = (uint16_t)(w->schema_count + 1);
    snprintf(ch->topic, sizeof(ch->topic), "%s", topic);
    snprintf(ch->schema_name, sizeof(ch->schema_name), "%s", schema_name);
    snprintf(ch->encoding, sizeof(ch->encoding), "json");
    ch->schema_json = (char*)malloc(strlen(schema_json) + 1);
    if (!ch->schema_json) return 0;
    strcpy(ch->schema_json, schema_json);

    /* Schema 写成功、Channel 写失败时文件已有孤儿 schema：write_error
     * 已锁存，后续 register/write 全拒绝、close 非零，不复用 schema_id
     * 冒充没发生过。 */
    if (write_schema(w, ch->schema_id, schema_name, "jsonschema",
                     schema_json) != 0) {
        free(ch->schema_json); ch->schema_json = NULL;
        return 0;
    }
    w->schema_count++;
    if (write_channel_record(w, ch) != 0) {
        free(ch->schema_json); ch->schema_json = NULL;
        return 0;
    }
    w->channel_count++;
    return ch->id;
}

int mcap_writer_write_msg(McapWriter* w, uint16_t channel_id,
                          uint64_t log_time_ns, /* 0 表示用当前时间 */
                          const char* json_data, uint32_t json_len) {
    if (!w || w->write_error || channel_id == 0 ||
        channel_id > w->channel_count ||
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

    int rc = write_record2(w, MCAP_OP_MESSAGE, hdr, 22,
                           (const uint8_t*)json_data, json_len);
    if (rc == 0) {
        ch->message_count++;
        w->total_messages++;
        if (w->total_messages == 1 || log_time_ns < w->first_log_time_ns)
            w->first_log_time_ns = log_time_ns;
        if (log_time_ns > w->last_log_time_ns)
            w->last_log_time_ns = log_time_ns;
        w->last_write_offset = w->offset;
    }
    return rc;
}

int mcap_writer_close(McapWriter** pw) {
    if (!pw || !*pw) return -1;
    McapWriter* w = *pw;
    int rc = w->write_error ? -1 : 0;

    /* DataEnd: data_section_crc = 文件头到本记录前全部字节。
     * 先定稿 CRC 再写记录（记录自身不进 data_crc）。 */
    uint8_t data_end[4];
    w32(data_end, w->data_crc);
    if (write_record(w, MCAP_OP_DATA_END, data_end, sizeof(data_end)) != 0)
        rc = -1;

    /* Summary 区：Schema 组 → Channel 组 → Statistics，按 opcode 分组；
     * 字节从 summary_start 起进 summary_crc。 */
    uint64_t summary_start = w->offset;
    w->in_summary = 1;
    uint64_t schema_group_start = w->offset;
    for (uint16_t i = 0; i < w->channel_count; i++) {
        McapChannel* ch = &w->channels[i];
        if (write_schema(w, ch->schema_id, ch->schema_name, "jsonschema",
                         ch->schema_json ? ch->schema_json : "") != 0)
            rc = -1;
    }
    uint64_t schema_group_len = w->offset - schema_group_start;
    uint64_t channel_group_start = w->offset;
    for (uint16_t i = 0; i < w->channel_count; i++) {
        if (write_channel_record(w, &w->channels[i]) != 0) rc = -1;
    }
    uint64_t channel_group_len = w->offset - channel_group_start;
    uint64_t stats_group_start = w->offset;
    if (write_statistics(w) != 0) rc = -1;
    uint64_t stats_group_len = w->offset - stats_group_start;

    /* SummaryOffset 区 */
    uint64_t summary_offset_start = w->offset;
    if (w->channel_count > 0) {
        if (write_summary_offset(w, MCAP_OP_SCHEMA, schema_group_start,
                                 schema_group_len) != 0)
            rc = -1;
        if (write_summary_offset(w, MCAP_OP_CHANNEL, channel_group_start,
                                 channel_group_len) != 0)
            rc = -1;
    }
    if (write_summary_offset(w, MCAP_OP_STATISTICS, stats_group_start,
                             stats_group_len) != 0)
        rc = -1;

    /* Footer: summary_crc 覆盖 summary_start 到本记录
     * summary_offset_start 字段末（含 footer opcode+u64 长度）。
     * 先把 footer 前缀字节喂 CRC 再拼 crc 字段落盘。 */
    uint8_t footer_prefix[9 + 16];
    footer_prefix[0] = MCAP_OP_FOOTER;
    w64(footer_prefix + 1, 20);
    w64(footer_prefix + 9, summary_start);
    w64(footer_prefix + 17, summary_offset_start);
    uint32_t summary_crc = mcap_crc32_update(w->summary_crc, footer_prefix,
                                             sizeof(footer_prefix));
    if (write_bytes(w, footer_prefix, sizeof(footer_prefix)) != 0) rc = -1;
    uint8_t crc_buf[4];
    w32(crc_buf, summary_crc);
    if (write_bytes(w, crc_buf, sizeof(crc_buf)) != 0) rc = -1;
    if (write_bytes(w, (const uint8_t*)MCAP_MAGIC, MCAP_MAGIC_LEN) != 0)
        rc = -1;
    if (fflush(w->fp) != 0) rc = -1;
    uint64_t total_bytes = w->offset;

    printf("\n[McapWriter] %s: %"PRIu64" bytes, %u channels\n",
           "closed", total_bytes, w->channel_count);
    for (uint16_t i = 0; i < w->channel_count; i++) {
        printf("  channel[%u] \"%s\": %"PRIu64" msgs\n",
               w->channels[i].id, w->channels[i].topic,
               w->channels[i].message_count);
        free(w->channels[i].schema_json);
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
