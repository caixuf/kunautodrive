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
 * 失效语义：无压缩/zstd chunk 真交付内层记录（zstd 需构建期
 * libzstd，FLOWENGINE_USE_ZSTD；头 size 上限/时间窗先验、
 * uncompressed_crc 非零真验、=0 按规范未提供不验，内层只许
 * Schema/Channel/Message，内层 MessageIndex/嵌套 chunk 拒绝）；
 * lz4 等不支持的压缩/Attachment/未知 op 显式 -1 并点名原因
 * （last_error），且 -1 锁存为终态（重试恒 -1，seek_start 清），
 * 不跳过损坏段冒充播完；Statistics 的
 * chunk_count 与本趟实际 chunk 数在 Footer 对账。唯一正常 EOF
 * 是 Footer + 尾 magic + 真文件尾
 * （尾随垃圾报错）且 Statistics 对账相符。MessageIndex/
 * ChunkIndex/Metadata/SummaryOffset 等索引面跳过不丢消息数据；
 * Statistics 解析存档、Footer 处与实际交付对账。channel 中途
 * 注册（DataEnd 前出现新 channel）动态登记，DataEnd 后新
 * channel 显式 -1；summary 区重复的已知 channel/schema 跳过。
 * open_strict 全文件预验（双 CRC 非零相符+结构+Statistics），
 * 损坏/降级文件在交付任何消息前拒绝。
 */

#include "mcap_reader.h"
#include "record_snapshot.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#if defined(FLOWENGINE_USE_ZSTD)
#include <zstd.h>
#endif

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

/* 点名失败原因：-1 不再是哑巴，调用方能区分压缩 chunk 不支持
 * 与文件损坏。返回 -1 供直接 return。 */
static int set_error(McapReader* r, const char* fmt, ...) {
    if (r) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(r->last_error, sizeof(r->last_error), fmt, ap);
        va_end(ap);
    }
    return -1;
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
                           uint32_t expected, int64_t saved_pos) {
    if (end < start || end > r->file_size) return -1;
    if (record_fseek64(r->fp, (int64_t)(start), SEEK_SET) != 0) return -1;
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
    if (saved_pos >= 0) record_fseek64(r->fp, saved_pos, SEEK_SET);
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
    int64_t pos = record_ftell64(r->fp);
    if (pos < 0 || (uint64_t)pos + len > r->file_size) return -1;
    return record_fseek64(r->fp, (int64_t)(len), SEEK_CUR) == 0 ? 0 : -1;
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

/* op 分类：1=可跳过（索引面，不含消息数据），0=其它。
 * DataEnd/Statistics 不在此列：next()/预验显式处理（验 CRC/对账）。 */
static int op_is_skippable(const McapReader* r, uint8_t op) {
    if (r->framing == MCAP_FRAMING_LEGACY)
        return op == MCAP_OP_LEGACY_CHUNK_INDEX ||
               op == MCAP_OP_LEGACY_MESSAGE_INDEX ||
               op == MCAP_OP_LEGACY_DATA_END;
    return op == MCAP_OP_MESSAGE_INDEX || op == MCAP_OP_CHUNK_INDEX ||
           op == MCAP_OP_ATTACHMENT_IDX ||
           op == MCAP_OP_METADATA || op == MCAP_OP_METADATA_INDEX ||
           op == MCAP_OP_SUMMARY_OFFSET;
}

/* 登记 schema（id 重复且同名跳过，异名冲突 -1，超限 -1）。 */
static int register_schema(McapReader* r, uint16_t id, const char* name) {
    for (int i = 0; i < r->schema_count; i++) {
        if (r->schemas[i].id == id)
            return strcmp(r->schemas[i].name, name) == 0 ? 0 : -1;
    }
    if (r->schema_count >= MCAP_READER_MAX_CHANNELS) return -1;
    r->schemas[r->schema_count].id = id;
    snprintf(r->schemas[r->schema_count].name,
             sizeof(r->schemas[r->schema_count].name), "%s", name);
    r->schema_count++;
    return 0;
}

/* 登记 channel：已知 id 须同 topic（summary 复制/重播跳过），
 * 新 id 动态登记（中途注册）；DataEnd 后新 id、超限、异 topic
 * 同 id 一律 -1。0 成功。 */
static int register_channel(McapReader* r, const McapChannelInfo* ch) {
    if (ch->topic[0] == '\0') return -1;
    for (int i = 0; i < r->channel_count; i++) {
        if (r->channels[i].id == ch->id)
            return strcmp(r->channels[i].topic, ch->topic) == 0 ? 0 : -1;
    }
    if (r->seen_data_end) return -1;
    if (r->channel_count >= MCAP_READER_MAX_CHANNELS) return -1;
    McapChannelInfo* dst = &r->channels[r->channel_count];
    *dst = *ch;
    dst->message_count = 0;
    dst->schema_name[0] = '\0';
    for (int i = 0; i < r->schema_count; i++)
        if (r->schemas[i].id == dst->schema_id)
            snprintf(dst->schema_name, sizeof(dst->schema_name),
                     "%s", r->schemas[i].name);
    r->channel_count++;
    return 0;
}

static int find_channel(const McapReader* r, uint16_t id) {
    for (int i = 0; i < r->channel_count; i++)
        if (r->channels[i].id == id) return i;
    return -1;
}

/* Statistics（标准布局）：message_count u64, schema_count u16,
 * channel/attachment/metadata/chunk_count u32, start/end u64,
 * channel_message_counts map<u16,u64>（u32 字节长+条目）。
 * 精确消费才算数，存入 r 供 Footer 对账。0 成功 -1 畸形。 */
static int parse_statistics(McapReader* r, const uint8_t* data,
                            uint32_t len) {
    if (len < 46) return -1;
    uint64_t msg_count = r64(data);
    uint32_t map_bytes = r32(data + 42);
    if (map_bytes % 10 != 0 || 46 + (uint64_t)map_bytes != len) return -1;
    uint32_t n = map_bytes / 10;
    if (n > MCAP_READER_MAX_CHANNELS) return -1;
    uint16_t ids[MCAP_READER_MAX_CHANNELS];
    uint64_t counts[MCAP_READER_MAX_CHANNELS];
    for (uint32_t i = 0; i < n; i++) {
        ids[i] = r16(data + 46 + i * 10);
        counts[i] = r64(data + 46 + i * 10 + 2);
        for (uint32_t j = 0; j < i; j++)
            if (ids[j] == ids[i])
                return -1;  /* map 内重复 channel id */
    }
    if (r->stats_present) {
        /* 第二条 Statistics：与已存档逐字段相同才放行（strict 预验
         * 后交付趟重读同一条）；内容不同 = 重复 Statistics 后者
         * 覆盖前者的 crafted 形态，显式拒绝不静默换账。 */
        if (r->stats_message_count != msg_count ||
            r->stats_schema_count != r16(data + 8) ||
            r->stats_channel_count != r32(data + 10) ||
            r->stats_chunk_count != r32(data + 22) ||
            r->stats_start_time_ns != r64(data + 26) ||
            r->stats_end_time_ns != r64(data + 34) ||
            r->stats_channel_n != n)
            return -1;
        for (uint32_t i = 0; i < n; i++) {
            int found = 0;
            for (int j = 0; j < r->stats_channel_n; j++)
                if (r->stats_channel_ids[j] == ids[i] &&
                    r->stats_channel_counts[j] == counts[i])
                    found = 1;
            if (!found) return -1;
        }
        return 0;
    }
    r->stats_present = 1;
    r->stats_message_count = msg_count;
    r->stats_schema_count = r16(data + 8);
    r->stats_channel_count = r32(data + 10);
    r->stats_chunk_count = r32(data + 22);
    r->stats_start_time_ns = r64(data + 26);
    r->stats_end_time_ns = r64(data + 34);
    r->stats_channel_n = (uint16_t)n;
    for (uint32_t i = 0; i < n; i++) {
        r->stats_channel_ids[i] = ids[i];
        r->stats_channel_counts[i] = counts[i];
    }
    return 0;
}

/* Statistics 与实际交付对账：总数须相等，map 每条须与该 channel
 * 实际交付相等（未知 id 宣称 >0 亦不符）；strict 另要求每个有
 * 交付的 channel 都在 map 中。无 Statistics 时 0。 */
static int reconcile_statistics(const McapReader* r,
                                uint64_t delivered_total,
                                const uint64_t* delivered_by_channel,
                                uint64_t delivered_min_log_ns,
                                uint64_t delivered_max_log_ns) {
    if (!r->stats_present) return 0;
    if (delivered_total != r->stats_message_count) return -1;
    if ((uint64_t)r->stats_chunk_count != r->chunks_seen) return -1;
    if (r->stats_channel_count != r->channel_count ||
        r->stats_schema_count != r->schema_count)
        return -1;
    if (delivered_total > 0 &&
        (r->stats_start_time_ns != delivered_min_log_ns ||
         r->stats_end_time_ns != delivered_max_log_ns))
        return -1;
    for (int i = 0; i < r->stats_channel_n; i++) {
        int idx = find_channel(r, r->stats_channel_ids[i]);
        uint64_t actual = idx >= 0 ? delivered_by_channel[idx] : 0;
        if (actual != r->stats_channel_counts[i]) return -1;
    }
    if (r->strict) {
        for (int i = 0; i < r->channel_count; i++) {
            if (delivered_by_channel[i] == 0) continue;
            int listed = 0;
            for (int j = 0; j < r->stats_channel_n; j++)
                if (r->stats_channel_ids[j] == r->channels[i].id)
                    listed = 1;
            if (!listed) return -1;
        }
    }
    return 0;
}


/* 交付记账：未知 channel -1 不交付空 topic；计数供 Statistics 对账。
 * 返回 channel 下标。外层 Message 与 chunk 内层 Message 共用。 */
static int account_message(McapReader* r, uint16_t ch_id, uint64_t log_ns) {
    int idx = find_channel(r, ch_id);
    if (idx < 0) return -1;
    r->channels[idx].message_count++;
    if (r->delivered_total == 0 || log_ns < r->delivered_min_log_ns)
        r->delivered_min_log_ns = log_ns;
    if (r->delivered_total == 0 || log_ns > r->delivered_max_log_ns)
        r->delivered_max_log_ns = log_ns;
    r->delivered_by_channel[idx]++;
    r->delivered_total++;
    return idx;
}

static void chunk_clear(McapReader* r) {
    free(r->chunk_buf);
    r->chunk_buf = NULL;
    r->chunk_len = 0;
    r->chunk_pos = 0;
    r->chunk_start_ns = 0;
    r->chunk_end_ns = 0;
}

/* 读入一条 Chunk 记录（文件位置在记录 payload 起点，len64 为
 * payload 长）。无压缩 chunk 验头后把内层记录装入 chunk_buf
 * 待逐条交付；压缩 chunk 点名 compression 显式 -1（解压未
 * 实现，不静默丢）。0 成功 -1 拒绝（last_error 点名）。 */
static int load_chunk(McapReader* r, uint64_t len64) {
    if (r->framing != MCAP_FRAMING_STD)
        return set_error(r, "chunk record in private/legacy MCAP "
                            "framing is not supported");
    if (r->seen_data_end)
        return set_error(r, "chunk record after DataEnd");
    if (len64 < 40 || len64 > (uint64_t)MCAP_READER_MAX_CHUNK_LEN + 4096)
        return set_error(r, "chunk record length %llu out of bounds",
                         (unsigned long long)len64);
    uint8_t* buf = (uint8_t*)malloc((size_t)len64);
    if (!buf) return set_error(r, "chunk allocation failed");
    if (read_exact(r->fp, buf, (size_t)len64) != 1) {
        free(buf);
        return set_error(r, "chunk record truncated");
    }
    uint64_t start_ns = r64(buf);
    uint64_t end_ns = r64(buf + 8);
    uint64_t uncomp_size = r64(buf + 16);
    uint32_t uncomp_crc = r32(buf + 24);
    uint32_t comp_len = r32(buf + 28);
    if (32ull + comp_len + 8 > len64) {
        free(buf);
        return set_error(r, "chunk compression field overruns record");
    }
    char compression[32];
    uint32_t cn = comp_len < sizeof(compression) - 1
                      ? comp_len : (uint32_t)sizeof(compression) - 1;
    for (uint32_t i = 0; i < cn; i++) {
        uint8_t c = buf[32 + i];
        compression[i] = c >= 0x20 && c < 0x7f ? (char)c : '?';
    }
    compression[cn] = '\0';
    uint64_t records_off = 32ull + comp_len + 8;
    uint64_t records_len = r64(buf + 32 + comp_len);
    if (records_off + records_len != len64) {
        free(buf);
        return set_error(r, "chunk records length mismatch");
    }
    if (uncomp_size > MCAP_READER_MAX_CHUNK_LEN) {
        free(buf);
        return set_error(r, "chunk uncompressed_size %llu over limit",
                         (unsigned long long)uncomp_size);
    }
    if (start_ns > end_ns) {
        free(buf);
        return set_error(r, "chunk message time window inverted");
    }
    const uint8_t* records = buf + records_off;
    uint8_t* inner = NULL;
    uint32_t inner_len = 0;
    uint32_t inner_pos = 0;
    if (comp_len == 0) {
        if (uncomp_size != records_len) {
            free(buf);
            return set_error(r, "chunk uncompressed_size %llu mismatch",
                             (unsigned long long)uncomp_size);
        }
        /* 不再整份拷贝内层：chunk_buf 直接持有记录缓冲，
         * chunk_pos 从 records 偏移起消费（省一份 64MiB 上限内存） */
        inner = buf;
        inner_len = (uint32_t)len64;
        inner_pos = (uint32_t)records_off;
        buf = NULL;
    } else if (comp_len == 4 && memcmp(buf + 32, "zstd", 4) == 0) {
#if defined(FLOWENGINE_USE_ZSTD)
        inner = (uint8_t*)malloc(uncomp_size ? (size_t)uncomp_size : 1);
        if (!inner) {
            free(buf);
            return set_error(r, "chunk allocation failed");
        }
        size_t got = ZSTD_decompress(inner, (size_t)uncomp_size,
                                     records, (size_t)records_len);
        if (ZSTD_isError(got) || got != (size_t)uncomp_size) {
            free(inner);
            free(buf);
            return set_error(r, "chunk zstd decompress failed "
                                "(%s, got %llu want %llu)",
                             ZSTD_isError(got) ? ZSTD_getErrorName(got)
                                               : "size mismatch",
                             (unsigned long long)(ZSTD_isError(got) ? 0 : got),
                             (unsigned long long)uncomp_size);
        }
        inner_len = (uint32_t)uncomp_size;
        free(buf);
        buf = NULL;
#else
        free(buf);
        return set_error(r, "unsupported MCAP chunk compression 'zstd' "
                            "(built without libzstd; rebuild with "
                            "libzstd-dev for zstd chunk support)");
#endif
    } else {
        free(buf);
        return set_error(r, "unsupported MCAP chunk compression '%s' "
                            "(only uncompressed/zstd chunks are "
                            "readable; lz4 decompression not "
                            "implemented)", compression);
    }
    /* uncompressed_crc=0 按规范表示未提供，不验（strict 靠外层
     * 双 CRC 覆盖 chunk 字节）；非零必须真验后才交付。 */
    if (uncomp_crc != 0 &&
        mcap_crc32_update(0, inner + inner_pos,
                          inner_len - inner_pos) != uncomp_crc) {
        free(inner);
        return set_error(r, "chunk uncompressed_crc mismatch");
    }
    chunk_clear(r);
    r->chunk_buf = inner;
    r->chunk_len = inner_len;
    r->chunk_pos = inner_pos;
    r->chunk_start_ns = start_ns;
    r->chunk_end_ns = end_ns;
    r->chunks_seen++;
    return 0;
}

/* 消费当前 chunk 的下一条内层记录。msg 非 NULL 时交付消息，
 * NULL 时只记账（strict 预验）。1=交付一条，0=chunk 耗尽，
 * -1=损坏/不支持（last_error 点名）。内层只许 Schema/Channel/
 * Message；内层 MessageIndex/嵌套 chunk 与其它 op 显式拒绝。 */
static int chunk_next(McapReader* r, McapMessage* msg) {
    while (r->chunk_pos < r->chunk_len) {
        uint32_t pos = r->chunk_pos;
        if (r->chunk_len - pos < 9) {
            chunk_clear(r);
            return set_error(r, "chunk inner record header truncated");
        }
        uint8_t op = r->chunk_buf[pos];
        uint64_t len64 = r64(r->chunk_buf + pos + 1);
        if (len64 > r->chunk_len - pos - 9) {
            chunk_clear(r);
            return set_error(r, "chunk inner record overruns chunk");
        }
        const uint8_t* payload = r->chunk_buf + pos + 9;
        uint32_t len = (uint32_t)len64;
        r->chunk_pos = pos + 9 + len;
        if (op == MCAP_OP_MESSAGE_INDEX) {
            /* 规范：MessageIndex 在 chunk 外、紧随 chunk；内层
             * 出现（含垃圾 payload）是结构损坏，不跳过放行 */
            chunk_clear(r);
            return set_error(r, "message index record inside chunk");
        }
        if (op == MCAP_OP_SCHEMA || op == MCAP_OP_CHANNEL) {
            uint32_t cap = op == MCAP_OP_SCHEMA ? 65536 : 4096;
            if (len64 >= cap) {
                chunk_clear(r);
                return set_error(r, "chunk inner schema/channel too large");
            }
            int rc;
            if (op == MCAP_OP_SCHEMA) {
                uint16_t schema_id;
                char schema_name[64];
                rc = parse_schema(payload, len, 0, &schema_id,
                                  schema_name, sizeof(schema_name));
                if (rc == 0) rc = register_schema(r, schema_id, schema_name);
            } else {
                McapChannelInfo ch;
                memset(&ch, 0, sizeof(ch));
                rc = parse_channel(payload, len, r->framing, &ch);
                if (rc == 0) rc = register_channel(r, &ch);
            }
            if (rc != 0) {
                chunk_clear(r);
                return set_error(r, "chunk inner schema/channel invalid");
            }
            continue;
        }
        if (op != MCAP_OP_MESSAGE) {
            chunk_clear(r);
            return set_error(r, op == MCAP_OP_CHUNK
                ? "nested chunk record not supported"
                : "unsupported op %u inside chunk", op);
        }
        if (len64 < 22 || len64 - 22 > MCAP_READER_MAX_MSG_LEN) {
            chunk_clear(r);
            return set_error(r, "chunk inner message length invalid");
        }
        uint16_t ch_id = r16(payload);
        uint64_t log_ns = r64(payload + 6);
        if (log_ns < r->chunk_start_ns || log_ns > r->chunk_end_ns) {
            /* 时间窗 0/0 配非零 log_time 同样是说谎，不豁免 */
            chunk_clear(r);
            return set_error(r, "chunk message log_time outside "
                                "chunk time window");
        }
        int idx = account_message(r, ch_id, log_ns);
        if (idx < 0) {
            chunk_clear(r);
            return set_error(r, "chunk message on unknown channel %u",
                             ch_id);
        }
        if (msg) {
            msg->channel_id = ch_id;
            msg->sequence = r32(payload + 2);
            msg->log_time_ns = log_ns;
            msg->publish_time_ns = r64(payload + 14);
            if (r->base_time_ns == 0) r->base_time_ns = log_ns;
            uint32_t data_len = len - 22;
            memcpy(msg->data, payload + 22, data_len);
            if (data_len < MCAP_READER_MAX_MSG_LEN)
                msg->data[data_len] = '\0';
            msg->data_len = data_len;
            snprintf(msg->topic, sizeof(msg->topic), "%s",
                     r->channels[idx].topic);
        }
        return 1;
    }
    chunk_clear(r);
    return 0;
}

/* 标准 magic 下区分标准 u64 分帧与 R2 u32 分帧：试解析首条 Header
 * 记录，精确消费才算数；两者都合（crafted）优先标准。-1=都不合。 */
static int detect_framing(FILE* fp, uint64_t file_size) {
    if (file_size < MCAP_MAGIC_LEN + 9) return -1;
    uint8_t buf[9 + 4096];
    size_t want = file_size - MCAP_MAGIC_LEN;
    if (want > sizeof(buf)) want = sizeof(buf);
    if (record_fseek64(fp, MCAP_MAGIC_LEN, SEEK_SET) != 0 ||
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


/* 接管 fp 所有权（失败时关闭）。 */
static McapReader* mcap_reader_open_fp(FILE* fp) {
    if (!fp) return NULL;

    uint8_t magic[MCAP_MAGIC_LEN];
    if (read_exact(fp, magic, MCAP_MAGIC_LEN) != 1) { fclose(fp); return NULL; }
    int is_std_magic = memcmp(magic, MCAP_MAGIC_STD, MCAP_MAGIC_LEN) == 0;
    int is_legacy_magic =
        memcmp(magic, MCAP_MAGIC_LEGACY, MCAP_MAGIC_LEN) == 0;
    if (!is_std_magic && !is_legacy_magic) { fclose(fp); return NULL; }

    if (record_fseek64(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    int64_t fsize = record_ftell64(fp);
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
    record_fseek64(fp, MCAP_MAGIC_LEN, SEEK_SET);

    /* Parse records up to first Message/Footer/Chunk/DataEnd/summary
     * to build channel map. 截断/越界/畸形/超限显式 open 失败，不把
     * 烂文件当空文件；Chunk/未知 op 停在 data_start，由 next()
     * 装载交付或显式 -1 点名。DataEnd/summary 面停住，避免
     * summary 重复 channel 被当
     * 中途注册拒绝（无消息文件 open 循环会走进 summary）。 */
    int legacy = r->legacy_format;
    int seen_header = 0;

    for (;;) {
        int64_t rec_pos = record_ftell64(fp);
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
            if (seen_header) {  /* Header 只许是首条记录 */
                free(buf); fclose(fp); free(r); return NULL;
            }
            seen_header = 1;
            parse_rc = parse_header(buf, len, legacy,
                                    r->profile, sizeof(r->profile));
        } else if (op == MCAP_OP_SCHEMA) {
            uint16_t schema_id;
            char schema_name[64];
            parse_rc = parse_schema(buf, len, legacy,
                                    &schema_id, schema_name,
                                    sizeof(schema_name));
            if (parse_rc == 0)
                parse_rc = register_schema(r, schema_id, schema_name);
        } else {  /* CHANNEL */
            McapChannelInfo ch;
            memset(&ch, 0, sizeof(ch));
            parse_rc = parse_channel(buf, len, framing, &ch);
            if (parse_rc == 0)
                parse_rc = register_channel(r, &ch);
        }
        free(buf);
        if (parse_rc != 0) { fclose(fp); free(r); return NULL; }
    }
    record_fseek64(fp, (int64_t)(r->data_start), SEEK_SET);
    return r;
}

McapReader* mcap_reader_open(const char* path) {
    if (!path) return NULL;
    return mcap_reader_open_fp(fopen(path, "rb"));
}

/* strict 预验：从 data_start 全程扫描到 Footer，结构/双 CRC/
 * Statistics 对账全部通过才算数。消息只计数不交付；中途注册的
 * channel/schema 登记进 r（交付时再遇同记录按已知跳过）。
 * 0 通过，-1 拒绝。调用后文件位置回到 data_start。 */
static int mcap_preverify(McapReader* r) {
    int saw_data_end = 0;
    int stats_records = 0;
    r->delivered_total = 0;
    r->delivered_min_log_ns = 0;
    r->delivered_max_log_ns = 0;
    memset(r->delivered_by_channel, 0, sizeof(r->delivered_by_channel));
    r->chunks_seen = 0;
    chunk_clear(r);
    if (record_fseek64(r->fp, (int64_t)(r->data_start), SEEK_SET) != 0) return -1;
    for (;;) {
        if (r->chunk_buf) {
            int crc_rc = chunk_next(r, NULL);
            if (crc_rc < 0) return -1;
            if (crc_rc == 1) continue;
        }
        int64_t rec_pos = record_ftell64(r->fp);
        uint8_t op;
        uint64_t len64;
        if (rec_pos < 0 || read_record_header(r, &op, &len64) != 1)
            return -1;
        if ((uint64_t)rec_pos + record_header_size(r) + len64 >
            r->file_size)
            return -1;
        uint32_t len = len64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)len64;

        if (op == MCAP_OP_FOOTER) {
            if (!saw_data_end || len64 != 20) return -1;
            uint8_t footer[20];
            if (read_exact(r->fp, footer, sizeof(footer)) != 1) return -1;
            uint64_t summary_start = r64(footer);
            uint64_t summary_offset_start = r64(footer + 8);
            uint32_t summary_crc = r32(footer + 16);
            uint8_t magic[MCAP_MAGIC_LEN];
            if (read_exact(r->fp, magic, MCAP_MAGIC_LEN) != 1 ||
                memcmp(magic, MCAP_MAGIC_STD, MCAP_MAGIC_LEN) != 0)
                return -1;
            int64_t tail_pos = record_ftell64(r->fp);
            if (tail_pos < 0 || (uint64_t)tail_pos != r->file_size)
                return -1;
            if (summary_start > (uint64_t)rec_pos ||
                summary_offset_start > (uint64_t)rec_pos ||
                (summary_start != 0 && summary_offset_start != 0 &&
                 summary_offset_start < summary_start))
                return -1;
            if (summary_crc == 0) return -1;  /* CRC 清零降级拒绝 */
            uint64_t start = summary_start ? summary_start
                                           : (uint64_t)rec_pos;
            if (verify_file_crc(r, start, (uint64_t)rec_pos + 9 + 16,
                                summary_crc, tail_pos) != 0)
                return -1;
            r->summary_crc_verified = 1;
            if (reconcile_statistics(r, r->delivered_total,
                                     r->delivered_by_channel,
                                     r->delivered_min_log_ns,
                                     r->delivered_max_log_ns) != 0)
                return -1;
            break;
        }
        if (op == MCAP_OP_DATA_END) {
            if (saw_data_end || len64 != 4) return -1;
            uint8_t crc_buf[4];
            if (read_exact(r->fp, crc_buf, sizeof(crc_buf)) != 1)
                return -1;
            uint32_t data_crc = r32(crc_buf);
            if (data_crc == 0) return -1;  /* CRC 清零降级拒绝 */
            int64_t saved = record_ftell64(r->fp);
            if (verify_file_crc(r, 0, (uint64_t)rec_pos, data_crc,
                                saved) != 0)
                return -1;
            r->data_crc_verified = 1;
            saw_data_end = 1;
            r->seen_data_end = 1;
            continue;
        }
        if (op == MCAP_OP_MESSAGE) {
            if (saw_data_end) return -1;
            if (len64 < 22 || len64 - 22 > MCAP_READER_MAX_MSG_LEN)
                return -1;
            uint8_t hdr[22];
            if (read_exact(r->fp, hdr, sizeof(hdr)) != 1) return -1;
            if (skip_record(r, len64 - 22) != 0) return -1;
            if (account_message(r, r16(hdr), r64(hdr + 6)) < 0)
                return -1;  /* 未知 channel */
            continue;
        }
        if (op == MCAP_OP_CHANNEL || op == MCAP_OP_SCHEMA ||
            op == MCAP_OP_STATISTICS) {
            uint32_t cap = op == MCAP_OP_SCHEMA ? 65536 : 4096;
            if (len64 >= cap) return -1;
            uint8_t* buf = (uint8_t*)malloc(len ? len : 1);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            int rc;
            if (op == MCAP_OP_STATISTICS &&
                (!saw_data_end || ++stats_records > 1)) {
                /* Statistics 只许在 summary 区出现一次：data 区藏
                 * Statistics / 重复 Statistics 均拒绝（结构分区） */
                free(buf); return -1;
            }
            if (op == MCAP_OP_CHANNEL) {
                McapChannelInfo ch;
                memset(&ch, 0, sizeof(ch));
                rc = parse_channel(buf, len, r->framing, &ch);
                if (rc == 0) rc = register_channel(r, &ch);
            } else if (op == MCAP_OP_SCHEMA) {
                uint16_t schema_id;
                char schema_name[64];
                rc = parse_schema(buf, len, 0, &schema_id, schema_name,
                                  sizeof(schema_name));
                if (rc == 0 && saw_data_end) {
                    /* summary 区只许复制已知 schema，新 schema 登记
                     * 必须在 DataEnd 前（与 channel 同口径） */
                    int known = 0;
                    for (int i = 0; i < r->schema_count; i++)
                        if (r->schemas[i].id == schema_id) known = 1;
                    if (!known) rc = -1;
                }
                if (rc == 0) rc = register_schema(r, schema_id,
                                                  schema_name);
            } else {
                rc = parse_statistics(r, buf, len);
            }
            free(buf);
            if (rc != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_HEADER) return -1;  /* Header 只许首条 */
        if (op_is_skippable(r, op)) {
            /* summary 面索引记录（SummaryOffset/ChunkIndex/
             * MetadataIndex/AttachmentIndex）只许在 DataEnd 后；
             * Metadata/MessageIndex 属 data 区可先行。 */
            if (!saw_data_end &&
                (op == MCAP_OP_SUMMARY_OFFSET ||
                 op == MCAP_OP_CHUNK_INDEX ||
                 op == MCAP_OP_METADATA_INDEX ||
                 op == MCAP_OP_ATTACHMENT_IDX))
                return -1;
            if (skip_record(r, len64) != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_CHUNK) {
            if (load_chunk(r, len64) != 0) return -1;
            continue;
        }
        return set_error(r, "unsupported op %u in strict pre-verify", op);
    }
    r->seen_data_end = 0;
    r->statistics_records = 0;
    r->chunks_seen = 0;
    chunk_clear(r);
    for (int i = 0; i < r->channel_count; i++)
        r->channels[i].message_count = 0;  /* 预验计数不冒充已交付 */
    r->delivered_total = 0;
    r->delivered_min_log_ns = 0;
    r->delivered_max_log_ns = 0;
    memset(r->delivered_by_channel, 0, sizeof(r->delivered_by_channel));
    return record_fseek64(r->fp, (int64_t)(r->data_start), SEEK_SET) == 0 ? 0 : -1;
}

McapReader* mcap_reader_open_strict(const char* path) {
    if (!path) return NULL;
    /* 预验与交付绑定同一份快照字节：源文件 open 后被改写，
     * 交付的仍是预验通过的那份，不先交付篡改消息后报错。 */
    McapReader* r = mcap_reader_open_fp(record_snapshot_file(path));
    if (!r) return NULL;
    if (r->framing != MCAP_FRAMING_STD) {
        mcap_reader_close(r);
        return NULL;  /* 私有/旧形态无 CRC 保证，strict 拒绝 */
    }
    r->strict = 1;
    r->snapshot = 1;
    if (mcap_preverify(r) != 0) {
        mcap_reader_close(r);
        return NULL;
    }
    return r;
}

static int mcap_reader_next_impl(McapReader* r, McapMessage* msg) {

    for (;;) {
        if (r->chunk_buf) {
            int crc_rc = chunk_next(r, msg);
            if (crc_rc != 0) return crc_rc;
            continue;
        }
        int64_t rec_pos = record_ftell64(r->fp);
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
            if (r->framing == MCAP_FRAMING_STD && !r->seen_data_end)
                return -1;  /* 标准分区：Footer 前必须有 DataEnd */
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
            int64_t tail_pos = record_ftell64(r->fp);
            if (tail_pos < 0 || (uint64_t)tail_pos != r->file_size)
                return -1;       /* 尾随垃圾 ≠ 干净 EOF */
            if (summary_start > (uint64_t)rec_pos ||
                summary_offset_start > (uint64_t)rec_pos ||
                (summary_start != 0 && summary_offset_start != 0 &&
                 summary_offset_start < summary_start))
                return -1;       /* summary 偏移越界/倒置 */
            if (r->strict && summary_crc == 0)
                return -1;       /* strict 不接受 CRC 清零降级 */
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
            /* Statistics 与实际交付对账：summary 说谎不冒充播完 */
            if (reconcile_statistics(r, r->delivered_total,
                                     r->delivered_by_channel,
                                     r->delivered_min_log_ns,
                                     r->delivered_max_log_ns) != 0)
                return -1;
            if (r->loop) {
                mcap_reader_seek_start(r);
                continue;
            }
            return 0;            /* 唯一正常 EOF */
        }
        if (op == MCAP_OP_CHUNK) {
            if (load_chunk(r, len64) != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_ATTACHMENT)
            return set_error(r, "attachment records not supported");
        if (r->framing != MCAP_FRAMING_LEGACY && op == MCAP_OP_DATA_END) {
            if (len64 != 4 || r->seen_data_end) return -1;  /* 只许一条 */
            uint8_t crc_buf[4];
            if (read_exact(r->fp, crc_buf, sizeof(crc_buf)) != 1)
                return -1;
            uint32_t data_crc = r32(crc_buf);
            if (r->strict && data_crc == 0)
                return -1;       /* strict 不接受 CRC 清零降级 */
            if (data_crc != 0) {
                /* 规范：文件头到 DataEnd 记录前全部字节 */
                int64_t saved = record_ftell64(r->fp);
                if (verify_file_crc(r, 0, (uint64_t)rec_pos, data_crc,
                                    saved) != 0)
                    return -1;
                r->data_crc_verified = 1;
            }
            r->seen_data_end = 1;
            continue;
        }
        if (op == MCAP_OP_STATISTICS && r->framing == MCAP_FRAMING_STD) {
            /* 分区与 strict 同口径：Statistics 只许 summary 区一条。
             * strict 交付趟重读预验已存档的同一条由 parse_statistics
             * 相同内容放行（文件里真有两条 strict 预验已拒绝）；
             * 流式第二条一律拒绝，不分相同与否。 */
            if (!r->seen_data_end) return -1;
            if (r->statistics_records > 0 && !r->strict) return -1;
            if (len64 >= 4096) return -1;
            uint8_t* buf = (uint8_t*)malloc(len ? len : 1);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            int rc = parse_statistics(r, buf, len);
            free(buf);
            if (rc != 0) return -1;  /* 畸形 Statistics 不静默跳过 */
            r->statistics_records++;
            continue;
        }
        if (op == MCAP_OP_HEADER)
            return -1;  /* Header 只许首条（open 已消费），再现即分区损坏 */
        if (op_is_skippable(r, op) || op == MCAP_OP_STATISTICS) {
            /* summary 索引记录只许 DataEnd 后（标准分帧，与 strict
             * 同口径）；Metadata/MessageIndex 属 data 区可先行。
             * 非标准形态按旧口径跳过（无分区/对账保证，明说）。 */
            if (r->framing == MCAP_FRAMING_STD && !r->seen_data_end &&
                (op == MCAP_OP_SUMMARY_OFFSET ||
                 op == MCAP_OP_CHUNK_INDEX ||
                 op == MCAP_OP_METADATA_INDEX ||
                 op == MCAP_OP_ATTACHMENT_IDX))
                return -1;
            if (skip_record(r, len64) != 0) return -1;
            continue;
        }
        if (op == MCAP_OP_SCHEMA) {
            if (len64 >= 65536) return -1;
            uint8_t* buf = (uint8_t*)malloc(len ? len : 1);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            uint16_t schema_id;
            char schema_name[64];
            int rc = parse_schema(buf, len, r->legacy_format,
                                  &schema_id, schema_name,
                                  sizeof(schema_name));
            free(buf);
            if (rc == 0 && r->framing == MCAP_FRAMING_STD &&
                r->seen_data_end) {
                /* summary 区只许复制已知 schema（与 strict 同口径） */
                int known = 0;
                for (int i = 0; i < r->schema_count; i++)
                    if (r->schemas[i].id == schema_id) known = 1;
                if (!known) return -1;
            }
            if (rc != 0 ||
                register_schema(r, schema_id, schema_name) != 0)
                return -1;
            continue;
        }
        if (op == MCAP_OP_CHANNEL) {
            /* 已知 channel（summary 复制/重播）跳过；DataEnd 前的
             * 新 channel 中途注册动态登记；DataEnd 后新 channel
             * 拒绝。 */
            if (len64 < 2 || len64 >= 4096) return -1;
            uint8_t* buf = (uint8_t*)malloc(len);
            if (!buf || read_exact(r->fp, buf, len) != 1) {
                free(buf); return -1;
            }
            McapChannelInfo ch;
            memset(&ch, 0, sizeof(ch));
            int rc = parse_channel(buf, len, r->framing, &ch);
            free(buf);
            if (rc != 0 || register_channel(r, &ch) != 0) return -1;
            continue;
        }
        if (op != MCAP_OP_MESSAGE)
            return set_error(r, "unsupported op %u", op);
        if (r->seen_data_end) return -1;  /* summary 区不许藏消息 */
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

        int ch_idx = account_message(r, ch_id, msg->log_time_ns);
        if (ch_idx < 0)
            return set_error(r, "message on unknown channel %u", ch_id);
        snprintf(msg->topic, sizeof(msg->topic), "%s",
                 r->channels[ch_idx].topic);
        return 1;
    }
}

int mcap_reader_next(McapReader* r, McapMessage* msg) {
    if (!r || !msg) return -1;
    /* 错误锁存：-1 是终态，重试恒 -1 且保留首因，不跳过损坏
     * 段（压缩 chunk/内层垃圾等）走到干净 EOF 冒充播完。
     * seek_start 清锁存后可重播。 */
    if (r->failed) return -1;
    int rc = mcap_reader_next_impl(r, msg);
    if (rc < 0) {
        r->failed = 1;
        if (!r->last_error[0])
            set_error(r, "mcap read error (corrupt/truncated file)");
    } else if (rc == 1) {
        r->last_error[0] = '\0';  /* 成功交付后旧错误串不残留 */
    }
    return rc;
}

int mcap_reader_seek_start(McapReader* r) {
    if (!r) return -1;
    if (record_fseek64(r->fp, (int64_t)(r->data_start), SEEK_SET) != 0) return -1;
    /* 本趟交付计数清零，Statistics 对账按趟算；已登记的
     * channel/schema 与 CRC 已验标志保留。 */
    r->seen_data_end = 0;
    r->statistics_records = 0;
    r->chunks_seen = 0;
    chunk_clear(r);
    r->failed = 0;
    r->last_error[0] = '\0';
    r->delivered_total = 0;
    r->delivered_min_log_ns = 0;
    r->delivered_max_log_ns = 0;
    memset(r->delivered_by_channel, 0, sizeof(r->delivered_by_channel));
    return 0;
}

const char* mcap_reader_last_error(const McapReader* r) {
    return r ? r->last_error : "";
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
    chunk_clear(r);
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
