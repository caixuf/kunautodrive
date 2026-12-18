/**
 * mcap_reader.c — MCAP file reader implementation.
 *
 * Parses the MCAP binary format:
 *   Magic(8) + [Op(1) Len(4) Data(Len)]* + Footer + Magic(8)
 *
 * 标准 magic "\x89MCAP0\r\n" + 标准字符串编码（u32 长度）；
 * 旧私有 magic "\x89MCAP\r\n\x1a\n" + u16 字符串编码只读兼容，
 * 尾 magic 必须与头一致。
 *
 * 失效语义（⑧ R2）：Chunk/Attachment/未知 op 显式 -1（不支持），
 * 不静默跳过冒充播完；唯一正常 EOF 是 Footer + 尾 magic + 真文件尾
 * （尾随垃圾报错）；summary_crc 非零时真验。MessageIndex/ChunkIndex/
 * Statistics/Metadata/SummaryOffset/DataEnd 是索引/统计面，跳过不丢
 * 消息数据。channel 中途注册（首条 Message 后出现新 channel）不支持，
 * 显式 -1；summary 区重复的已知 channel/schema 跳过。
 */

#include "mcap_reader.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define MCAP_MAGIC_LEN 8
#define MCAP_MAGIC_STD    "\x89MCAP0\r\n"
#define MCAP_MAGIC_LEGACY "\x89MCAP\r\n\x1a\n"

/* Op codes（标准） */
#define MCAP_OP_HEADER         1
#define MCAP_OP_FOOTER         2
#define MCAP_OP_SCHEMA         3
#define MCAP_OP_CHANNEL        4
#define MCAP_OP_MESSAGE        5
#define MCAP_OP_CHUNK          6
#define MCAP_OP_MESSAGE_INDEX  7
#define MCAP_OP_CHUNK_INDEX    8
#define MCAP_OP_ATTACHMENT     9
#define MCAP_OP_ATTACHMENT_IDX 10
#define MCAP_OP_STATISTICS     11
#define MCAP_OP_METADATA       12
#define MCAP_OP_METADATA_INDEX 13
#define MCAP_OP_SUMMARY_OFFSET 14
#define MCAP_OP_DATA_END       15
/* 旧私有格式 op 编号 */
#define MCAP_OP_LEGACY_CHUNK_INDEX   7
#define MCAP_OP_LEGACY_MESSAGE_INDEX 8
#define MCAP_OP_LEGACY_DATA_END      9

/* ── 小端序读取 ──────────────────────────────────────────────── */

static inline uint16_t r16(const uint8_t* d) { return (uint16_t)d[0] | ((uint16_t)d[1]<<8); }
static inline uint32_t r32(const uint8_t* d) { return (uint32_t)d[0]|((uint32_t)d[1]<<8)|((uint32_t)d[2]<<16)|((uint32_t)d[3]<<24); }
static inline uint64_t r64(const uint8_t* d) {
    return (uint64_t)r32(d) | ((uint64_t)r32(d+4) << 32);
}

static uint32_t mcap_crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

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

/* 字符串字段：标准 u32 长度 / legacy u16 长度。成功推进 *off。 */
static int read_str(const uint8_t* data, uint32_t len, uint32_t* off,
                    int legacy, const uint8_t** out, uint32_t* out_len) {
    uint32_t slen;
    if (legacy) {
        if (*off + 2 > len) return -1;
        slen = r16(data + *off);
        *off += 2;
    } else {
        if (*off + 4 > len) return -1;
        slen = r32(data + *off);
        *off += 4;
    }
    if (slen > len - *off) return -1;
    *out = data + *off;
    *out_len = slen;
    *off += slen;
    return 0;
}

static int copy_str(char* dst, size_t dst_sz,
                    const uint8_t* src, uint32_t src_len) {
    if (src_len >= dst_sz) return -1;  /* 截断不静默 */
    memcpy(dst, src, src_len);
    dst[src_len] = '\0';
    return 0;
}

/* ── 解析 Header ─────────────────────────────────────────────── */

static int parse_header(const uint8_t* data, uint32_t len, int legacy,
                        char* profile, size_t prof_sz) {
    uint32_t off = 0;
    if (!legacy) {
        /* 标准：profile string + library string，精确消费 */
        const uint8_t* str; uint32_t slen;
        if (read_str(data, len, &off, 0, &str, &slen) != 0 ||
            copy_str(profile, prof_sz, str, slen) != 0)
            return -1;
        if (read_str(data, len, &off, 0, &str, &slen) != 0) return -1;
        return off == len ? 0 : -1;
    }
    /* legacy map：key_len 是单字节？旧 writer 写 data[0]=7 后跟 key，
     * value 是 u32 长度。按实际布局解析，畸形显式失败。 */
    if (len < 1) return -1;
    uint32_t key_len = data[0];
    off = 1;
    if (key_len > len - off) return -1;
    int is_profile = key_len == 7 && memcmp(data + off, "profile", 7) == 0;
    off += key_len;
    if (off + 4 > len) return -1;
    uint32_t val_len = r32(data + off); off += 4;
    if (val_len > len - off) return -1;
    if (is_profile && copy_str(profile, prof_sz, data + off, val_len) != 0)
        return -1;
    off += val_len;
    return off == len ? 0 : -1;
}

/* ── 解析 Schema ─────────────────────────────────────────────── */

static int parse_schema(const uint8_t* data, uint32_t len, int legacy,
                        uint16_t* id, char* name, size_t name_sz) {
    if (len < 2) return -1;
    *id = r16(data);
    uint32_t off = 2;
    const uint8_t* str; uint32_t slen;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0 ||
        copy_str(name, name_sz, str, slen) != 0)
        return -1;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0) return -1;
    /* schema data：标准/legacy 均为 u32 长度字节串 */
    if (off + 4 > len) return -1;
    uint32_t dlen = r32(data + off); off += 4;
    if (dlen > len - off) return -1;
    off += dlen;
    return off == len ? 0 : -1;
}

/* ── 解析 Channel ────────────────────────────────────────────── */

static int parse_channel(const uint8_t* data, uint32_t len, int legacy,
                         McapChannelInfo* ch) {
    if (len < 4) return -1;
    uint32_t off = 0;
    ch->id        = r16(data + off); off += 2;
    ch->schema_id = r16(data + off); off += 2;
    const uint8_t* str; uint32_t slen;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0 ||
        copy_str(ch->topic, sizeof(ch->topic), str, slen) != 0)
        return -1;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0) return -1;
    /* metadata map：标准 u32 条数 / legacy u16 条数，条目 u32 键值串 */
    uint32_t pairs;
    if (legacy) {
        if (off + 2 > len) return -1;
        pairs = r16(data + off); off += 2;
    } else {
        if (off + 4 > len) return -1;
        pairs = r32(data + off); off += 4;
    }
    for (uint32_t i = 0; i < pairs; i++) {
        if (read_str(data, len, &off, 0, &str, &slen) != 0) return -1;
        if (read_str(data, len, &off, 0, &str, &slen) != 0) return -1;
    }
    ch->message_count = 0;
    return off == len ? 0 : -1;
}

/* op 分类：1=可跳过（索引/统计面，不含消息数据），0=其它 */
static int op_is_skippable(const McapReader* r, uint8_t op) {
    if (r->legacy_format)
        return op == MCAP_OP_LEGACY_CHUNK_INDEX ||
               op == MCAP_OP_LEGACY_MESSAGE_INDEX ||
               op == MCAP_OP_LEGACY_DATA_END;
    return op == MCAP_OP_MESSAGE_INDEX || op == MCAP_OP_CHUNK_INDEX ||
           op == MCAP_OP_ATTACHMENT_IDX || op == MCAP_OP_STATISTICS ||
           op == MCAP_OP_METADATA || op == MCAP_OP_METADATA_INDEX ||
           op == MCAP_OP_SUMMARY_OFFSET || op == MCAP_OP_DATA_END;
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

McapReader* mcap_reader_open(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;

    uint8_t magic[MCAP_MAGIC_LEN];
    if (read_exact(fp, magic, MCAP_MAGIC_LEN) != 1) { fclose(fp); return NULL; }
    int legacy;
    if (memcmp(magic, MCAP_MAGIC_STD, MCAP_MAGIC_LEN) == 0) legacy = 0;
    else if (memcmp(magic, MCAP_MAGIC_LEGACY, MCAP_MAGIC_LEN) == 0) legacy = 1;
    else { fclose(fp); return NULL; }

    McapReader* r = (McapReader*)calloc(1, sizeof(McapReader));
    if (!r) { fclose(fp); return NULL; }
    r->fp = fp;
    r->legacy_format = legacy;
    r->speed = 1.0;
    r->loop = 0;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); free(r); return NULL; }
    long fsize = ftell(fp);
    if (fsize < 2 * MCAP_MAGIC_LEN) { fclose(fp); free(r); return NULL; }
    r->file_size = (uint64_t)fsize;
    fseek(fp, MCAP_MAGIC_LEN, SEEK_SET);

    /* Parse records up to first Message/Footer/Chunk to build channel map.
     * 截断/越界/畸形/超限显式 open 失败，不把烂文件当空文件；
     * Chunk/未知 op 停在 data_start，由 next() 显式 -1。 */
    struct { uint16_t id; char name[64]; } schemas[MCAP_READER_MAX_CHANNELS];
    int schema_count = 0;

    for (;;) {
        long rec_pos = ftell(fp);
        uint8_t op_buf[5];
        if (read_exact(fp, op_buf, 5) != 1) {
            fclose(fp); free(r); return NULL;  /* 无 footer 的 EOF=截断 */
        }
        uint8_t  op  = op_buf[0];
        uint32_t len = r32(op_buf + 1);
        if (rec_pos < 0 || (uint64_t)rec_pos + 5 + len > r->file_size) {
            fclose(fp); free(r); return NULL;
        }

        if (op == MCAP_OP_FOOTER || op == MCAP_OP_MESSAGE ||
            op == MCAP_OP_CHUNK || op == MCAP_OP_ATTACHMENT ||
            (!op_is_skippable(r, op) && op != MCAP_OP_HEADER &&
             op != MCAP_OP_SCHEMA && op != MCAP_OP_CHANNEL)) {
            /* data_start 指向该记录；next() 对 Chunk/未知 op 显式报错 */
            r->data_start = (uint64_t)rec_pos;
            break;
        }
        if (op_is_skippable(r, op)) {
            if (skip_record(r, len) != 0) { fclose(fp); free(r); return NULL; }
            continue;
        }
        if ((op == MCAP_OP_HEADER && len >= 4096) ||
            (op == MCAP_OP_SCHEMA && len >= 65536) ||
            (op == MCAP_OP_CHANNEL && len >= 4096)) {
            fclose(fp); free(r); return NULL;   /* 超限不静默跳过 */
        }
        uint8_t* buf = (uint8_t*)malloc(len ? len : 1);
        if (!buf || read_exact(fp, buf, len) != 1) {
            free(buf); fclose(fp); free(r); return NULL;
        }
        int parse_rc = 0;
        if (op == MCAP_OP_HEADER) {
            parse_rc = parse_header(buf, len, legacy,
                                    r->profile, sizeof(r->profile));
        } else if (op == MCAP_OP_SCHEMA) {
            if (schema_count >= MCAP_READER_MAX_CHANNELS) parse_rc = -1;
            else {
                parse_rc = parse_schema(buf, len, legacy,
                                        &schemas[schema_count].id,
                                        schemas[schema_count].name, 64);
                if (parse_rc == 0) schema_count++;
            }
        } else {  /* CHANNEL */
            if (r->channel_count >= MCAP_READER_MAX_CHANNELS) {
                parse_rc = -1;  /* 超限显式失败，不静默不注册 */
            } else {
                McapChannelInfo* ch = &r->channels[r->channel_count];
                parse_rc = parse_channel(buf, len, legacy, ch);
                if (parse_rc == 0) {
                    for (int i = 0; i < r->channel_count; i++)
                        if (r->channels[i].id == ch->id) parse_rc = -1;
                    for (int i = 0; i < schema_count; i++)
                        if (schemas[i].id == ch->schema_id)
                            snprintf(ch->schema_name,
                                     sizeof(ch->schema_name), "%s",
                                     schemas[i].name);
                    if (parse_rc == 0) r->channel_count++;
                }
            }
        }
        free(buf);
        if (parse_rc != 0) { fclose(fp); free(r); return NULL; }
    }
    fseek(fp, (long)r->data_start, SEEK_SET);
    return r;
}

int mcap_reader_next(McapReader* r, McapMessage* msg) {
    if (!r || !msg) return -1;

    for (;;) {
        long rec_pos = ftell(r->fp);
        uint8_t op_buf[5];
        if (read_exact(r->fp, op_buf, 5) != 1) return -1;

        uint8_t  op  = op_buf[0];
        uint32_t len = r32(op_buf + 1);
        if (rec_pos < 0 || (uint64_t)rec_pos + 5 + len > r->file_size)
            return -1;           /* 记录长度越过文件尾 = 截断/损坏 */

        if (op == MCAP_OP_FOOTER) {
            if (len != 20) return -1;
            uint8_t footer[20];
            if (read_exact(r->fp, footer, sizeof(footer)) != 1) return -1;
            uint64_t summary_start = r64(footer);
            uint64_t summary_offset_start = r64(footer + 8);
            uint32_t summary_crc = r32(footer + 16);
            uint8_t magic[MCAP_MAGIC_LEN];
            if (read_exact(r->fp, magic, MCAP_MAGIC_LEN) != 1 ||
                memcmp(magic, r->legacy_format ? MCAP_MAGIC_LEGACY
                                               : MCAP_MAGIC_STD,
                       MCAP_MAGIC_LEN) != 0)
                return -1;       /* 尾 magic 缺失/与头不一致 = 截断 */
            long tail_pos = ftell(r->fp);
            if (tail_pos < 0 || (uint64_t)tail_pos != r->file_size)
                return -1;       /* 尾随垃圾 ≠ 干净 EOF */
            if (summary_crc != 0) {
                /* summary_crc 覆盖 [summary_start, footer 记录起点) */
                if (summary_start == 0 || summary_start > (uint64_t)rec_pos ||
                    (summary_offset_start != 0 &&
                     (summary_offset_start < summary_start ||
                      summary_offset_start > (uint64_t)rec_pos)))
                    return -1;
                long saved = ftell(r->fp);
                if (fseek(r->fp, (long)summary_start, SEEK_SET) != 0)
                    return -1;
                uint32_t crc = 0;
                uint64_t left = (uint64_t)rec_pos - summary_start;
                uint8_t buf[65536];
                while (left > 0) {
                    size_t want = left > sizeof(buf) ? sizeof(buf)
                                                      : (size_t)left;
                    size_t got = fread(buf, 1, want, r->fp);
                    if (got == 0) return -1;
                    crc = mcap_crc32_update(crc, buf, got);
                    left -= got;
                }
                fseek(r->fp, saved, SEEK_SET);
                if (crc != summary_crc) return -1;
            }
            if (r->loop) {
                mcap_reader_seek_start(r);
                continue;
            }
            return 0;            /* 唯一正常 EOF */
        }
        if (op == MCAP_OP_CHUNK || op == MCAP_OP_ATTACHMENT)
            return -1;           /* 不支持显式报错，不静默丢数据 */
        if (op_is_skippable(r, op) || op == MCAP_OP_HEADER ||
            op == MCAP_OP_SCHEMA) {
            if (skip_record(r, len) != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_CHANNEL) {
            /* summary 区重复已知 channel 跳过；新 channel 中途注册
             * 不支持，显式报错不交付空 topic。 */
            if (len < 2 || len >= 4096) return -1;
            uint8_t* buf = (uint8_t*)malloc(len);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            McapChannelInfo ch;
            memset(&ch, 0, sizeof(ch));
            int rc = parse_channel(buf, len, r->legacy_format, &ch);
            free(buf);
            if (rc != 0) return -1;
            int known = 0;
            for (int i = 0; i < r->channel_count; i++)
                if (r->channels[i].id == ch.id &&
                    strcmp(r->channels[i].topic, ch.topic) == 0)
                    known = 1;
            if (!known) return -1;
            continue;
        }
        if (op != MCAP_OP_MESSAGE) return -1;  /* 未知 op 不静默丢帧 */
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
        if (data_len < MCAP_READER_MAX_MSG_LEN)
            msg->data[data_len] = '\0';  /* 满长时不越界写，见头文件契约 */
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
    return fseek(r->fp, (long)r->data_start, SEEK_SET) == 0 ? 0 : -1;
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
