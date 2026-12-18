/**
 * mcap_reader.c — MCAP file reader implementation.
 *
 * 标准 MCAP（mcap.dev/spec）：Magic + [Op(1) Len(u64 LE) Data]* +
 * Footer + Magic。字符串 u32 长度，map 为 u32 字节长+条目。
 * DataEnd 的 data_section_crc 覆盖文件头到 DataEnd 记录前全部字节，
 * Footer summary_crc 覆盖 summary_start 到 footer 的
 * summary_offset_start 字段末；非零时真验，等级经
 * mcap_reader_integrity 显形。CRC 只防损坏不防伪造。
 *
 * 历史私有形态只读兼容（framing 字段区分，open 时试解析 Header
 * 精确消费判定，不靠猜）：
 *   framing=1：R2 的标准 magic + u32 记录分帧 + metadata u32 条数；
 *   framing=2：旧私有 magic "\x89MCAP\r\n\x1a\n" + u16 字符串。
 * 两者无 data/summary CRC 保证，完整性等级 none。
 *
 * 失效语义：Chunk/Attachment/未知 op 显式 -1（不支持），不静默
 * 跳过冒充播完；唯一正常 EOF 是 Footer + 尾 magic + 真文件尾
 * （尾随垃圾报错）。MessageIndex/ChunkIndex/Statistics/Metadata/
 * SummaryOffset 等索引/统计面跳过不丢消息数据。channel 中途注册
 * （首条 Message 后出现新 channel）不支持，显式 -1；summary 区
 * 重复的已知 channel/schema 跳过。
 */

#include "mcap_reader.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define MCAP_MAGIC_LEN 8
#define MCAP_MAGIC_STD    "\x89MCAP0\r\n"
#define MCAP_MAGIC_LEGACY "\x89MCAP\r\n\x1a\n"

#define MCAP_FRAMING_STD    0  /* 标准 u64 分帧 */
#define MCAP_FRAMING_R2     1  /* R2 私有 u32 分帧（标准 magic） */
#define MCAP_FRAMING_LEGACY 2  /* 旧私有 magic/u16 字符串 */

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

/* 校验文件区间 [start, end) 的 CRC32。0=相符，-1=不符/读失败。
 * 调用后文件位置恢复到 saved_pos。 */
static int verify_file_crc(McapReader* r, uint64_t start, uint64_t end,
                           uint32_t expected, long saved_pos) {
    if (end < start || end > r->file_size) return -1;
    if (fseek(r->fp, (long)start, SEEK_SET) != 0) return -1;
    uint32_t crc = 0;
    uint64_t left = end - start;
    uint8_t buf[65536];
    while (left > 0) {
        size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
        size_t got = fread(buf, 1, want, r->fp);
        if (got == 0) return -1;
        crc = mcap_crc32_update(crc, buf, got);
        left -= got;
    }
    if (saved_pos >= 0) fseek(r->fp, saved_pos, SEEK_SET);
    return crc == expected ? 0 : -1;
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

static size_t record_header_size(const McapReader* r) {
    return r->framing == MCAP_FRAMING_STD ? 9 : 5;
}

/* 读记录头：标准 op+u64 长度，私有形态 op+u32 长度。1 成功 -1 失败。 */
static int read_record_header(McapReader* r, uint8_t* op, uint64_t* len) {
    uint8_t buf[9];
    size_t hdr = record_header_size(r);
    if (read_exact(r->fp, buf, hdr) != 1) return -1;
    *op = buf[0];
    *len = r->framing == MCAP_FRAMING_STD ? r64(buf + 1) : r32(buf + 1);
    return 1;
}

/* 跳过 len 字节并校验不越过文件尾（fseek 越界不报错，必须先查剩余）。 */
static int skip_record(McapReader* r, uint64_t len) {
    long pos = ftell(r->fp);
    if (pos < 0 || (uint64_t)pos + len > r->file_size) return -1;
    return fseek(r->fp, (long)len, SEEK_CUR) == 0 ? 0 : -1;
}

/* 字符串字段：标准/R2 u32 长度 / legacy u16 长度。成功推进 *off。 */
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

static int parse_channel(const uint8_t* data, uint32_t len, int framing,
                         McapChannelInfo* ch) {
    int legacy = framing == MCAP_FRAMING_LEGACY;
    if (len < 4) return -1;
    uint32_t off = 0;
    ch->id        = r16(data + off); off += 2;
    ch->schema_id = r16(data + off); off += 2;
    const uint8_t* str; uint32_t slen;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0 ||
        copy_str(ch->topic, sizeof(ch->topic), str, slen) != 0)
        return -1;
    if (read_str(data, len, &off, legacy, &str, &slen) != 0) return -1;
    if (framing == MCAP_FRAMING_STD) {
        /* metadata map<string,string>：u32 字节长 + 条目，精确消费 */
        if (off + 4 > len) return -1;
        uint32_t map_bytes = r32(data + off); off += 4;
        if (map_bytes > len - off) return -1;
        uint32_t map_end = off + map_bytes;
        while (off < map_end) {
            if (read_str(data, map_end, &off, 0, &str, &slen) != 0)
                return -1;
            if (read_str(data, map_end, &off, 0, &str, &slen) != 0)
                return -1;
        }
        if (off != map_end) return -1;
    } else {
        /* 私有形态 metadata：legacy u16 条数 / R2 u32 条数，
         * 条目 u32 键值串（旧 writer 实际布局） */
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
    }
    ch->message_count = 0;
    return off == len ? 0 : -1;
}

/* op 分类：1=可跳过（索引/统计面，不含消息数据），0=其它。
 * DataEnd 不在此列：标准/R2 形态在 next() 验 CRC 后跳过。 */
static int op_is_skippable(const McapReader* r, uint8_t op) {
    if (r->framing == MCAP_FRAMING_LEGACY)
        return op == MCAP_OP_LEGACY_CHUNK_INDEX ||
               op == MCAP_OP_LEGACY_MESSAGE_INDEX ||
               op == MCAP_OP_LEGACY_DATA_END;
    return op == MCAP_OP_MESSAGE_INDEX || op == MCAP_OP_CHUNK_INDEX ||
           op == MCAP_OP_ATTACHMENT_IDX || op == MCAP_OP_STATISTICS ||
           op == MCAP_OP_METADATA || op == MCAP_OP_METADATA_INDEX ||
           op == MCAP_OP_SUMMARY_OFFSET;
}

/* 标准 magic 下区分标准 u64 分帧与 R2 u32 分帧：试解析首条 Header
 * 记录，精确消费才算数；两者都合（crafted）优先标准。-1=都不合。 */
static int detect_framing(FILE* fp, uint64_t file_size) {
    if (file_size < MCAP_MAGIC_LEN + 9) return -1;
    uint8_t buf[9 + 4096];
    size_t want = file_size - MCAP_MAGIC_LEN;
    if (want > sizeof(buf)) want = sizeof(buf);
    if (fseek(fp, MCAP_MAGIC_LEN, SEEK_SET) != 0 ||
        fread(buf, 1, want, fp) != want)
        return -1;
    if (buf[0] != MCAP_OP_HEADER) return -1;
    char profile[32];
    uint64_t len64 = r64(buf + 1);
    if (len64 < 4096 && MCAP_MAGIC_LEN + 9 + len64 <= file_size &&
        9 + len64 <= want &&
        parse_header(buf + 9, (uint32_t)len64, 0,
                     profile, sizeof(profile)) == 0)
        return MCAP_FRAMING_STD;
    uint32_t len32 = r32(buf + 1);
    if (len32 < 4096 && MCAP_MAGIC_LEN + 5 + len32 <= file_size &&
        5 + len32 <= want &&
        parse_header(buf + 5, len32, 0, profile, sizeof(profile)) == 0)
        return MCAP_FRAMING_R2;
    return -1;
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

McapReader* mcap_reader_open(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;

    uint8_t magic[MCAP_MAGIC_LEN];
    if (read_exact(fp, magic, MCAP_MAGIC_LEN) != 1) { fclose(fp); return NULL; }
    int is_std_magic = memcmp(magic, MCAP_MAGIC_STD, MCAP_MAGIC_LEN) == 0;
    int is_legacy_magic =
        memcmp(magic, MCAP_MAGIC_LEGACY, MCAP_MAGIC_LEN) == 0;
    if (!is_std_magic && !is_legacy_magic) { fclose(fp); return NULL; }

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long fsize = ftell(fp);
    if (fsize < 2 * MCAP_MAGIC_LEN) { fclose(fp); return NULL; }

    int framing = is_legacy_magic
                      ? MCAP_FRAMING_LEGACY
                      : detect_framing(fp, (uint64_t)fsize);
    if (framing < 0) { fclose(fp); return NULL; }

    McapReader* r = (McapReader*)calloc(1, sizeof(McapReader));
    if (!r) { fclose(fp); return NULL; }
    r->fp = fp;
    r->framing = framing;
    r->legacy_format = framing == MCAP_FRAMING_LEGACY;
    r->speed = 1.0;
    r->loop = 0;
    r->file_size = (uint64_t)fsize;
    fseek(fp, MCAP_MAGIC_LEN, SEEK_SET);

    /* Parse records up to first Message/Footer/Chunk/DataEnd/summary
     * to build channel map. 截断/越界/畸形/超限显式 open 失败，不把
     * 烂文件当空文件；Chunk/未知 op 停在 data_start，由 next() 显式
     * -1。DataEnd/summary 面停住，避免 summary 重复 channel 被当
     * 中途注册拒绝（无消息文件 open 循环会走进 summary）。 */
    struct { uint16_t id; char name[64]; } schemas[MCAP_READER_MAX_CHANNELS];
    int schema_count = 0;
    int legacy = r->legacy_format;

    for (;;) {
        long rec_pos = ftell(fp);
        uint8_t op;
        uint64_t len64;
        if (rec_pos < 0 || read_record_header(r, &op, &len64) != 1) {
            fclose(fp); free(r); return NULL;  /* 无 footer 的 EOF=截断 */
        }
        if ((uint64_t)rec_pos + record_header_size(r) + len64 >
            r->file_size) {
            fclose(fp); free(r); return NULL;
        }
        uint32_t len = len64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)len64;

        int is_data_end = framing != MCAP_FRAMING_LEGACY &&
                          op == MCAP_OP_DATA_END;
        int is_summary_op = framing != MCAP_FRAMING_LEGACY &&
                            (op == MCAP_OP_STATISTICS ||
                             op == MCAP_OP_CHUNK_INDEX ||
                             op == MCAP_OP_SUMMARY_OFFSET ||
                             op == MCAP_OP_ATTACHMENT_IDX ||
                             op == MCAP_OP_METADATA_INDEX);
        if (op == MCAP_OP_FOOTER || op == MCAP_OP_MESSAGE ||
            op == MCAP_OP_CHUNK || op == MCAP_OP_ATTACHMENT ||
            is_data_end || is_summary_op ||
            (!op_is_skippable(r, op) && op != MCAP_OP_HEADER &&
             op != MCAP_OP_SCHEMA && op != MCAP_OP_CHANNEL)) {
            /* data_start 指向该记录；next() 对 Chunk/未知 op 显式报错，
             * 对 DataEnd 验 CRC 后继续进 summary/footer。 */
            r->data_start = (uint64_t)rec_pos;
            break;
        }
        if (op_is_skippable(r, op)) {
            if (skip_record(r, len64) != 0) { fclose(fp); free(r); return NULL; }
            continue;
        }
        if ((op == MCAP_OP_HEADER && len64 >= 4096) ||
            (op == MCAP_OP_SCHEMA && len64 >= 65536) ||
            (op == MCAP_OP_CHANNEL && len64 >= 4096)) {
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
                parse_rc = parse_channel(buf, len, framing, ch);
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
        uint8_t op;
        uint64_t len64;
        if (rec_pos < 0 || read_record_header(r, &op, &len64) != 1)
            return -1;
        if ((uint64_t)rec_pos + record_header_size(r) + len64 >
            r->file_size)
            return -1;           /* 记录长度越过文件尾 = 截断/损坏 */
        uint32_t len = len64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)len64;

        if (op == MCAP_OP_FOOTER) {
            if (len64 != 20) return -1;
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
            if (summary_start > (uint64_t)rec_pos ||
                summary_offset_start > (uint64_t)rec_pos ||
                (summary_start != 0 && summary_offset_start != 0 &&
                 summary_offset_start < summary_start))
                return -1;       /* summary 偏移越界/倒置 */
            if (summary_crc != 0) {
                /* 规范：CRC 覆盖 summary_start 到 footer 的
                 * summary_offset_start 字段末（含 footer 分帧头）。
                 * 无 summary 时从 footer 记录起。私有形态按 R2 旧口径
                 * [summary_start, footer 起点)。 */
                uint64_t start, end;
                if (r->framing == MCAP_FRAMING_STD) {
                    start = summary_start ? summary_start
                                          : (uint64_t)rec_pos;
                    end = (uint64_t)rec_pos + 9 + 16;
                } else {
                    if (summary_start == 0) return -1;
                    start = summary_start;
                    end = (uint64_t)rec_pos;
                }
                if (verify_file_crc(r, start, end, summary_crc,
                                    tail_pos) != 0)
                    return -1;
                r->summary_crc_verified = 1;
            }
            if (r->loop) {
                mcap_reader_seek_start(r);
                continue;
            }
            return 0;            /* 唯一正常 EOF */
        }
        if (op == MCAP_OP_CHUNK || op == MCAP_OP_ATTACHMENT)
            return -1;           /* 不支持显式报错，不静默丢数据 */
        if (r->framing != MCAP_FRAMING_LEGACY && op == MCAP_OP_DATA_END) {
            if (len64 != 4) return -1;
            uint8_t crc_buf[4];
            if (read_exact(r->fp, crc_buf, sizeof(crc_buf)) != 1)
                return -1;
            uint32_t data_crc = r32(crc_buf);
            if (data_crc != 0) {
                /* 规范：文件头到 DataEnd 记录前全部字节 */
                long saved = ftell(r->fp);
                if (verify_file_crc(r, 0, (uint64_t)rec_pos, data_crc,
                                    saved) != 0)
                    return -1;
                r->data_crc_verified = 1;
            }
            continue;
        }
        if (op_is_skippable(r, op) || op == MCAP_OP_HEADER ||
            op == MCAP_OP_SCHEMA) {
            if (skip_record(r, len64) != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_CHANNEL) {
            /* summary 区重复已知 channel 跳过；新 channel 中途注册
             * 不支持，显式报错不交付空 topic。 */
            if (len64 < 2 || len64 >= 4096) return -1;
            uint8_t* buf = (uint8_t*)malloc(len);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            McapChannelInfo ch;
            memset(&ch, 0, sizeof(ch));
            int rc = parse_channel(buf, len, r->framing, &ch);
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
        if (len64 < 22 || len64 - 22 > MCAP_READER_MAX_MSG_LEN) return -1;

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

const char* mcap_integrity_level_name(McapIntegrityLevel level) {
    switch (level) {
        case MCAP_INTEGRITY_FULL:    return "full-crc";
        case MCAP_INTEGRITY_PARTIAL: return "partial-crc";
        default:                     return "none";
    }
}

int mcap_reader_integrity(const McapReader* r, McapIntegrityLevel* level) {
    if (!r || !level) return -1;
    int verified = (r->data_crc_verified ? 1 : 0) +
                   (r->summary_crc_verified ? 1 : 0);
    *level = verified == 2 ? MCAP_INTEGRITY_FULL
             : verified == 1 ? MCAP_INTEGRITY_PARTIAL
                             : MCAP_INTEGRITY_NONE;
    return 0;
}
