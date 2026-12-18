/**
 * mcap_reader.c — MCAP file reader implementation.
 *
 * Parses the MCAP binary format:
 *   Magic(8) + [Op(1) Len(4) Data(Len)]* + Footer + Magic(8)
 *
 * Only cares about: Header, Schema, Channel, Message records.
 * Skips: Chunk, ChunkIndex, MessageIndex, DataEnd.
 */

#include "mcap_reader.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define MCAP_MAGIC_LEN 8
#define MCAP_MAGIC     "\x89MCAP\r\n\x1a\n"

/* Op codes */
#define MCAP_OP_HEADER       1
#define MCAP_OP_FOOTER       2
#define MCAP_OP_SCHEMA       3
#define MCAP_OP_CHANNEL      4
#define MCAP_OP_MESSAGE      5
#define MCAP_OP_CHUNK        6
#define MCAP_OP_CHUNK_INDEX  7
#define MCAP_OP_MESSAGE_INDEX 8
#define MCAP_OP_DATA_END     9

/* ── 小端序读取 ──────────────────────────────────────────────── */

static inline uint16_t r16(const uint8_t* d) { return (uint16_t)d[0] | ((uint16_t)d[1]<<8); }
static inline uint32_t r32(const uint8_t* d) { return (uint32_t)d[0]|((uint32_t)d[1]<<8)|((uint32_t)d[2]<<16)|((uint32_t)d[3]<<24); }
static inline uint64_t r64(const uint8_t* d) {
    return (uint64_t)r32(d) | ((uint64_t)r32(d+4) << 32);
}

/* ── 读取足够字节 ────────────────────────────────────────────── */

/* 1=读满, 0=起始处干净 EOF（0 字节）, -1=截断/读错误。截断 ≠ EOF。 */
static int read_exact(FILE* fp, uint8_t* buf, size_t n) {
    size_t total = 0;
    while (total < n) {
        size_t got = fread(buf + total, 1, n - total, fp);
        if (got == 0) return total == 0 && feof(fp) ? 0 : -1;
        total += got;
    }
    return 1;
}

/* 跳过 len 字节并校验不越过文件尾（fseek 越界不报错，必须先查剩余）。 */
static int skip_record(McapReader* r, uint32_t len) {
    long pos = ftell(r->fp);
    if (pos < 0 || (uint64_t)pos + len > r->file_size) return -1;
    return fseek(r->fp, (long)len, SEEK_CUR) == 0 ? 0 : -1;
}

/* ── 解析 Header (获取 profile) ───────────────────────────────── */

static int parse_header(const uint8_t* data, uint32_t len, char* profile, size_t prof_sz) {
    uint32_t off = 0;
    while (off < len) {
        if (off + 5 > len) break;
        uint32_t key_len = r32(data + off); off += 4;
        if (off + key_len > len) break;
        /* Only care about "profile" key */
        if (key_len == 7 && memcmp(data + off, "profile", 7) == 0) {
            off += key_len;
            if (off + 4 > len) break;
            uint32_t val_len = r32(data + off); off += 4;
            if (off + val_len > len) break;
            size_t copy = val_len < prof_sz - 1 ? val_len : prof_sz - 1;
            memcpy(profile, data + off, copy);
            profile[copy] = '\0';
            return 0;
        }
        off += key_len;
        if (off + 4 > len) break;
        uint32_t val_len = r32(data + off); off += 4;
        off += val_len;
    }
    return -1;
}

/* ── 解析 Schema ──────────────────────────────────────────────── */

static int parse_schema(const uint8_t* data, uint32_t len,
                         uint16_t* id, char* name, size_t name_sz) {
    if (len < 4) return -1;
    uint32_t off = 2; /* skip id (we read it for verification but don't store) */
    *id = r16(data);
    if (off + 2 > len) return -1;
    uint16_t nlen = r16(data + off); off += 2;
    if (off + nlen > len) return -1;
    size_t copy = nlen < name_sz - 1 ? nlen : name_sz - 1;
    memcpy(name, data + off, copy);
    name[copy] = '\0';
    return 0;
}

/* ── 解析 Channel ─────────────────────────────────────────────── */

static int parse_channel(const uint8_t* data, uint32_t len,
                          McapChannelInfo* ch) {
    if (len < 8) return -1;
    uint32_t off = 0;
    ch->id        = r16(data + off); off += 2;
    ch->schema_id = r16(data + off); off += 2;
    uint16_t tlen = r16(data + off); off += 2;
    if (off + tlen > len) return -1;
    size_t copy = tlen < sizeof(ch->topic) - 1 ? tlen : sizeof(ch->topic) - 1;
    memcpy(ch->topic, data + off, copy);
    ch->topic[copy] = '\0';
    off += tlen;
    /* skip encoding */
    if (off + 2 > len) return -1;
    uint16_t elen = r16(data + off); off += 2;
    off += elen;
    /* metadata pairs */
    if (off + 2 > len) return -1;
    uint16_t meta_pairs = r16(data + off); off += 2;
    for (uint16_t i = 0; i < meta_pairs && off < len; i++) {
        if (off + 4 > len) break;
        uint32_t klen = r32(data + off); off += 4;
        if (off + klen > len) break;
        off += klen;
        if (off + 4 > len) break;
        uint32_t vlen = r32(data + off); off += 4;
        if (off + vlen > len) break;
        off += vlen;
    }
    ch->message_count = 0;
    return 0;
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

McapReader* mcap_reader_open(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;

    /* Verify magic */
    uint8_t magic[MCAP_MAGIC_LEN];
    if (read_exact(fp, magic, MCAP_MAGIC_LEN) != 1 ||
        memcmp(magic, MCAP_MAGIC, MCAP_MAGIC_LEN) != 0) {
        fclose(fp); return NULL;
    }

    McapReader* r = (McapReader*)calloc(1, sizeof(McapReader));
    if (!r) { fclose(fp); return NULL; }
    r->fp = fp;
    r->speed = 1.0;
    r->loop = 0;

    /* Get file size */
    fseek(fp, 0, SEEK_END);
    r->file_size = (uint64_t)ftell(fp);
    fseek(fp, MCAP_MAGIC_LEN, SEEK_SET);

    /* Parse records up to first Message/Footer to build channel map.
     * 截断/越界显式 open 失败，不把烂文件当空文件。 */
    if (r->file_size < 2 * MCAP_MAGIC_LEN) {
        fclose(fp); free(r); return NULL;
    }
    char schema_names[MCAP_READER_MAX_CHANNELS][64];
    int schema_count = 0;

    for (;;) {
        long rec_pos = ftell(fp);
        uint8_t op_buf[5];
        int rr = read_exact(fp, op_buf, 5);
        if (rr != 1) { fclose(fp); free(r); return NULL; }  /* 无 footer 的 EOF=截断 */
        uint8_t  op  = op_buf[0];
        uint32_t len = r32(op_buf + 1);
        if ((uint64_t)rec_pos + 5 + len > r->file_size) {
            fclose(fp); free(r); return NULL;
        }

        if (op == MCAP_OP_FOOTER) {
            /* 无消息文件：data_start 指向 footer，next() 校验尾 magic 后 EOF */
            r->data_start = (uint64_t)rec_pos;
            break;
        }
        if (op == MCAP_OP_MESSAGE) {
            r->data_start = (uint64_t)rec_pos;
            fseek(fp, rec_pos, SEEK_SET);
            break;
        }
        if ((op == MCAP_OP_HEADER && len >= 4096) ||
            (op == MCAP_OP_SCHEMA && len >= 8192) ||
            (op == MCAP_OP_CHANNEL && len >= 512)) {
            fclose(fp); free(r); return NULL;   /* 超限不静默跳过 */
        }
        if (op == MCAP_OP_HEADER || op == MCAP_OP_SCHEMA ||
            op == MCAP_OP_CHANNEL) {
            uint8_t* buf = (uint8_t*)malloc(len ? len : 1);
            if (!buf || read_exact(fp, buf, len) != 1) {
                free(buf); fclose(fp); free(r); return NULL;
            }
            if (op == MCAP_OP_HEADER) {
                parse_header(buf, len, r->profile, sizeof(r->profile));
            } else if (op == MCAP_OP_SCHEMA) {
                if (schema_count < MCAP_READER_MAX_CHANNELS) {
                    uint16_t sid;
                    if (parse_schema(buf, len, &sid,
                                     schema_names[schema_count], 64) == 0)
                        schema_count++;
                }
            } else if (r->channel_count < MCAP_READER_MAX_CHANNELS) {
                McapChannelInfo* ch = &r->channels[r->channel_count];
                if (parse_channel(buf, len, ch) != 0) {
                    free(buf); fclose(fp); free(r); return NULL;
                }
                if (ch->schema_id > 0 &&
                    ch->schema_id <= (uint16_t)schema_count)
                    snprintf(ch->schema_name, sizeof(ch->schema_name),
                             "%s", schema_names[ch->schema_id - 1]);
                r->channel_count++;
            }
            free(buf);
        } else {
            /* Chunk/Index/DataEnd 等跳过（chunk/index 支持登记后续），
             * 但长度越界已在上面拦截。 */
            if (skip_record(r, len) != 0) {
                fclose(fp); free(r); return NULL;
            }
        }
    }
    fseek(fp, (long)r->data_start, SEEK_SET);

    return r;
}

int mcap_reader_next(McapReader* r, McapMessage* msg) {
    if (!r || !msg) return -1;

    for (;;) {
        long rec_pos = ftell(r->fp);
        uint8_t op_buf[5];
        int rr = read_exact(r->fp, op_buf, 5);
        if (rr != 1) return -1;  /* footer 前 EOF/截断 ≠ 正常结束 */

        uint8_t  op  = op_buf[0];
        uint32_t len = r32(op_buf + 1);
        if (rec_pos < 0 || (uint64_t)rec_pos + 5 + len > r->file_size)
            return -1;           /* 记录长度越过文件尾 = 截断/损坏 */

        if (op == MCAP_OP_FOOTER) {
            if (len != 20) return -1;
            if (skip_record(r, len) != 0) return -1;
            uint8_t magic[MCAP_MAGIC_LEN];
            if (read_exact(r->fp, magic, MCAP_MAGIC_LEN) != 1 ||
                memcmp(magic, MCAP_MAGIC, MCAP_MAGIC_LEN) != 0)
                return -1;       /* 尾 magic 缺失/不符 = 截断 */
            if (r->loop) {
                mcap_reader_seek_start(r);
                continue;
            }
            return 0;            /* 唯一正常 EOF */
        }
        if (op != MCAP_OP_MESSAGE) {
            if (skip_record(r, len) != 0) return -1;
            continue;
        }
        /* Message：畸形/超大显式报错，不静默跳过冒充播完 */
        if (len < 22 || len - 22 > MCAP_READER_MAX_MSG_LEN) return -1;

        uint8_t hdr[22];
        if (read_exact(r->fp, hdr, 22) != 1) return -1;
        uint16_t ch_id = r16(hdr);
        msg->channel_id = ch_id;
        msg->sequence    = r32(hdr + 2);
        msg->log_time_ns = r64(hdr + 6);
        msg->publish_time_ns = r64(hdr + 14);
        if (r->base_time_ns == 0) r->base_time_ns = msg->log_time_ns;

        uint32_t data_len = len - 22;
        if (read_exact(r->fp, msg->data, data_len) != 1) return -1;
        msg->data[data_len] = '\0';
        msg->data_len = data_len;

        msg->topic[0] = '\0';
        for (int i = 0; i < r->channel_count; i++) {
            if (r->channels[i].id == ch_id) {
                snprintf(msg->topic, sizeof(msg->topic), "%s",
                         r->channels[i].topic);
                r->channels[i].message_count++;
                break;
            }
        }
        if (msg->topic[0] == '\0') return -1;  /* 未知 channel 不交付空 topic */
        return 1;
    }
}

int mcap_reader_seek_start(McapReader* r) {
    if (!r) return -1;
    fseek(r->fp, (long)r->data_start, SEEK_SET);
    return 0;
}

int mcap_reader_channel_count(const McapReader* r) {
    return r ? (int)r->channel_count : 0;
}

const McapChannelInfo* mcap_reader_get_channel(const McapReader* r, int idx) {
    if (!r || idx < 0 || idx >= r->channel_count) return NULL;
    return &r->channels[idx];
}

void mcap_reader_close(McapReader* r) {
    if (!r) return;
    if (r->fp) fclose(r->fp);
    free(r);
}
