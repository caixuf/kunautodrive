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
 * 不跳过损坏段冒充播完；干净 EOF（0）同为终态锁存（重试恒 0，
 * 不事后改判损坏）；索引记录内容与实际 chunk 对账
 * （MessageIndex 逐条、ChunkIndex 全字段），说谎索引显式 -1，
 * strict 在交付前拒绝；Statistics 的
 * chunk_count 与本趟实际 chunk 数在 Footer 对账；SummaryOffset
 * 组长须被同 opcode 记录精确消费、Metadata/AttachmentIndex
 * 目标 opcode/总长/name 对账；索引登记内存有硬帽（见下），
 * crafted 多小 chunk 文件不能把输入放大成无界 RSS。唯一正常 EOF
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

/* ── 索引对账状态（R9）────────────────────────────────────────
 * 索引面不再只跳过：实际 chunk（offset/长度/时间窗/compression/
 * 尺寸）与 chunk 内每条消息（channel/log_time/在未压缩 records
 * 内的偏移）逐趟登记，MessageIndex/ChunkIndex 出现时逐字段
 * 对账。说谎索引（offset 指向别处、条目垃圾、尺寸对不上）在
 * 流式模式显式 -1、strict 预验在交付前拒绝，不让按索引寻址的
 * 外部消费方被误导。seek_start/预验起止清零本趟登记。 */
/* 索引登记内存硬帽（R10，R11 账面=实际分配）：ChunkInfo
 * 紧凑化（MI 位置按需堆分配、compression 只存枚举——能登记的
 * chunk 只有 ""/zstd，其余在 load_chunk 已点名拒绝），chunk
 * 数组+MI 数组合计、msg 数组各有 16MiB 预算，预算按实际分配
 * 容量（cap*sizeof，含翻倍预留与 MI 数组）计、增长钳到预算
 * 内，不再账面条数与分配差一倍。超帽显式 -1 点名，不静默吃
 * 内存。兼容天花板明说：msg 预算是单 chunk 上限，单 chunk
 * 消息数超 16MiB/sizeof(MsgIndexExpect)（约 69 万）显式拒绝。
 * 预算为稳态分配口径：realloc 增长瞬间旧+新块并存，RSS
 * 瞬时可达约 1.5 倍预算，仍有界（R12 明说）。
 * SummaryOffset 扫描同理有工作量预算（R11）：group_opcode
 * 每种至多一条（规范口径，重复即拒——N 条 SO 全指向同一组
 * 的二次方扫描在第二条就断），且本趟累计扫描组内记录数有
 * 硬帽，嵌套后缀/多组叠加也凑不出无界 CPU。 */
#define MCAP_INDEX_CHUNK_BUDGET (16u * 1024u * 1024u)
#define MCAP_INDEX_MSG_BUDGET   (16u * 1024u * 1024u)
#define MCAP_SUMMARY_SCAN_BUDGET_RECORDS 2000000u

typedef struct {
    uint16_t channel_id;
    uint64_t offset;          /* MessageIndex 记录文件偏移 */
} MiPos;

typedef struct {
    uint64_t start_ns, end_ns;
    uint64_t offset;          /* chunk 记录在文件中的起始偏移 */
    uint64_t length;          /* chunk 记录总长（9 字节头+payload） */
    uint64_t compressed_size;
    uint64_t uncompressed_size;
    uint64_t mi_total_len;    /* MI 记录总长之和（头+payload） */
    MiPos*   mi;              /* 本 chunk 的 MI 实测位置（按需分配） */
    int      mi_n, mi_cap;
    int      index_seen;      /* 已有 ChunkIndex 对账通过 */
    int      is_zstd;         /* compression: 0="" 1="zstd" */
} ChunkInfo;

typedef struct {
    uint16_t channel_id;
    uint64_t log_ns;
    uint64_t offset;          /* 消息记录在未压缩 records 内的偏移 */
} MsgIndexExpect;

typedef struct {
    uint8_t group_op;
    uint64_t start, length;   /* 组区间（length=0 为空组） */
    uint64_t rec_pos;         /* SummaryOffset 记录自身偏移 */
} SummaryGroup;

typedef struct {
    ChunkInfo* chunks;
    size_t chunk_n, chunk_cap;
    size_t mi_alloc_bytes;    /* 全部 chunk 的 MI 数组分配字节 */
    MsgIndexExpect* msgs;     /* 最近一个 chunk 的消息登记 */
    size_t msg_n, msg_cap;
    uint64_t cur_base;        /* 当前 chunk_buf 中 records 起点偏移 */
    int msg_index_open;       /* chunk 刚耗尽，MessageIndex 可跟随 */
    uint64_t chunk_index_records; /* 本趟已对账 ChunkIndex 条数 */
    SummaryGroup so_groups[6]; /* 每 group_opcode 至多一条 */
    int so_n;
    uint64_t so_scan_records; /* 本趟 SO 组扫描累计记录数 */
    /* Footer 区间真实边界（R12）：本趟实测 DataEnd 记录结束
     * 偏移、DataEnd 后首条 summary 记录与首条 SummaryOffset
     * 记录偏移、summary 记录实际结束偏移。footer 声明的
     * summary_start/summary_offset_start 须与实测对账，不只
     * 验组落在声明区间内——声明本身说谎进 data 区同样拒绝。 */
    uint64_t data_end_end;
    uint64_t first_summary_pos;
    uint64_t first_so_pos;
    uint64_t summary_end;
} IndexState;

static IndexState* index_state(McapReader* r) {
    if (!r->index_state)
        r->index_state = calloc(1, sizeof(IndexState));
    return (IndexState*)r->index_state;
}

static void index_reset(McapReader* r) {
    IndexState* s = (IndexState*)r->index_state;
    if (!s) return;
    for (size_t i = 0; i < s->chunk_n; i++) {
        free(s->chunks[i].mi);
        s->chunks[i].mi = NULL;
        s->chunks[i].mi_n = s->chunks[i].mi_cap = 0;
    }
    s->chunk_n = 0;
    s->mi_alloc_bytes = 0;
    s->msg_n = 0;
    s->cur_base = 0;
    s->msg_index_open = 0;
    s->chunk_index_records = 0;
    s->so_n = 0;
    s->so_scan_records = 0;
    s->data_end_end = 0;
    s->first_summary_pos = 0;
    s->first_so_pos = 0;
    s->summary_end = 0;
}

/* 登记一条顶层记录的真实分区边界（strict 预验与流式交付
 * 共用）。seen_data_end_before 为本记录之前是否已过 DataEnd。
 * chunk 内层记录不走这里（属 data 区）。 */
static void note_record_boundary(McapReader* r, uint8_t op,
                                 uint64_t rec_pos, uint64_t rec_end,
                                 int seen_data_end_before) {
    if (r->framing != MCAP_FRAMING_STD) return;
    IndexState* s = index_state(r);
    if (!s) return;
    if (op == MCAP_OP_DATA_END) {
        if (!s->data_end_end) s->data_end_end = rec_end;
        return;
    }
    if (!seen_data_end_before || op == MCAP_OP_FOOTER) return;
    if (op == MCAP_OP_SUMMARY_OFFSET) {
        if (!s->first_so_pos) s->first_so_pos = rec_pos;
    } else {
        if (!s->first_summary_pos) s->first_summary_pos = rec_pos;
        if (rec_end > s->summary_end) s->summary_end = rec_end;
    }
}

static void index_free(McapReader* r) {
    IndexState* s = (IndexState*)r->index_state;
    if (!s) return;
    for (size_t i = 0; i < s->chunk_n; i++) free(s->chunks[i].mi);
    free(s->chunks);
    free(s->msgs);
    free(s);
    r->index_state = NULL;
}

static int index_append_chunk(McapReader* r, const ChunkInfo* info) {
    IndexState* s = index_state(r);
    if (!s) return set_error(r, "chunk index state allocation failed");
    if (s->chunk_n == s->chunk_cap) {
        /* 增长钳到预算内：chunk 数组 cap + MI 数组实际分配
         * 合计不超预算（账面=分配，不差翻倍预留那一倍） */
        size_t afford = (MCAP_INDEX_CHUNK_BUDGET -
                         s->mi_alloc_bytes) / sizeof(ChunkInfo);
        size_t cap = s->chunk_cap ? s->chunk_cap * 2 : 16;
        if (cap > afford) cap = afford;
        if (cap <= s->chunk_n)
            return set_error(r, "chunk index registration budget "
                                "exceeded (%zu chunks); refusing "
                                "unbounded index memory for crafted "
                                "many-small-chunk file", s->chunk_n);
        ChunkInfo* grown = realloc(s->chunks, cap * sizeof(*grown));
        if (!grown)
            return set_error(r, "chunk index state allocation failed");
        s->chunks = grown;
        s->chunk_cap = cap;
    }
    s->chunks[s->chunk_n++] = *info;
    s->msg_n = 0;             /* 新 chunk 的消息登记从零起 */
    s->msg_index_open = 0;
    return 0;
}

static int index_append_msg(McapReader* r, uint16_t channel_id,
                            uint64_t log_ns, uint64_t offset) {
    IndexState* s = index_state(r);
    if (!s) return set_error(r, "chunk index state allocation failed");
    if (s->msg_n == s->msg_cap) {
        size_t afford = MCAP_INDEX_MSG_BUDGET /
                        sizeof(MsgIndexExpect);
        size_t cap = s->msg_cap ? s->msg_cap * 2 : 64;
        if (cap > afford) cap = afford;
        if (cap <= s->msg_n)
            return set_error(r, "message index registration budget "
                                "exceeded (%zu messages in one "
                                "chunk)", s->msg_n);
        MsgIndexExpect* grown = realloc(s->msgs, cap * sizeof(*grown));
        if (!grown)
            return set_error(r, "chunk index state allocation failed");
        s->msgs = grown;
        s->msg_cap = cap;
    }
    s->msgs[s->msg_n].channel_id = channel_id;
    s->msgs[s->msg_n].log_ns = log_ns;
    s->msgs[s->msg_n].offset = offset;
    s->msg_n++;
    return 0;
}

/* MessageIndex（channel_id u16 + records 数组 u32 字节长 +
 * (log_time u64, offset u64)*）：只许紧随 chunk 出现，条目须与
 * 该 chunk 内该 channel 的实际消息逐条相等（顺序/偏移单调由
 * 精确对账蕴含）。rec_pos 为本记录文件偏移（ChunkIndex 对账）。 */
static int validate_message_index(McapReader* r, const uint8_t* data,
                                  uint32_t len, uint64_t rec_pos) {
    IndexState* s = index_state(r);
    if (!s || !s->msg_index_open || s->chunk_n == 0)
        return set_error(r, "message index record not after a chunk");
    if (len < 6) return set_error(r, "message index record truncated");
    uint16_t channel_id = r16(data);
    uint32_t rec_bytes = r32(data + 2);
    if (rec_bytes % 16 != 0 || 6ull + rec_bytes != len)
        return set_error(r, "message index records length invalid");
    if (find_channel(r, channel_id) < 0)
        return set_error(r, "message index on unknown channel %u",
                         channel_id);
    ChunkInfo* chunk = &s->chunks[s->chunk_n - 1];
    for (int i = 0; i < chunk->mi_n; i++)
        if (chunk->mi[i].channel_id == channel_id)
            return set_error(r, "duplicate message index for channel %u",
                             channel_id);
    uint32_t n = rec_bytes / 16;
    size_t expect_n = 0;
    for (size_t i = 0; i < s->msg_n; i++)
        if (s->msgs[i].channel_id == channel_id) expect_n++;
    if (expect_n != n)
        return set_error(r, "message index count mismatch for channel "
                            "%u (index %u, actual %zu)",
                         channel_id, n, expect_n);
    size_t k = 0;
    for (size_t i = 0; i < s->msg_n; i++) {
        if (s->msgs[i].channel_id != channel_id) continue;
        uint64_t log_ns = r64(data + 6 + k * 16);
        uint64_t offset = r64(data + 6 + k * 16 + 8);
        if (log_ns != s->msgs[i].log_ns || offset != s->msgs[i].offset)
            return set_error(r, "message index entry mismatch for "
                                "channel %u", channel_id);
        k++;
    }
    if (chunk->mi_n >= MCAP_READER_MAX_CHANNELS)
        return set_error(r, "too many message index records");
    if (chunk->mi_n == chunk->mi_cap) {
        int cap = chunk->mi_cap ? chunk->mi_cap * 2 : 4;
        size_t delta = (size_t)(cap - chunk->mi_cap) * sizeof(MiPos);
        if (s->chunk_cap * sizeof(ChunkInfo) + s->mi_alloc_bytes +
                delta > MCAP_INDEX_CHUNK_BUDGET)
            return set_error(r, "chunk index registration budget "
                                "exceeded (message index positions)");
        MiPos* grown = realloc(chunk->mi, (size_t)cap * sizeof(*grown));
        if (!grown)
            return set_error(r, "chunk index state allocation failed");
        chunk->mi = grown;
        chunk->mi_cap = cap;
        s->mi_alloc_bytes += delta;
    }
    chunk->mi[chunk->mi_n].channel_id = channel_id;
    chunk->mi[chunk->mi_n].offset = rec_pos;
    chunk->mi_n++;
    chunk->mi_total_len += 9ull + len;
    return 0;
}

/* ChunkIndex（start/end/chunk_start_offset/chunk_length u64*4 +
 * message_index_offsets map<u16,u64> + message_index_length u64 +
 * compression string + compressed/uncompressed_size u64，精确
 * 消费）：逐字段与实际 chunk 对账，map 须与实测 MessageIndex
 * 记录位置集合相等。 */
static int validate_chunk_index(McapReader* r, const uint8_t* data,
                                uint32_t len) {
    IndexState* s = index_state(r);
    if (!s) return set_error(r, "chunk index state allocation failed");
    if (len < 36) return set_error(r, "chunk index record truncated");
    uint64_t start_ns = r64(data);
    uint64_t end_ns = r64(data + 8);
    uint64_t chunk_offset = r64(data + 16);
    uint64_t chunk_length = r64(data + 24);
    uint32_t map_bytes = r32(data + 32);
    if (map_bytes % 10 != 0 || 36ull + map_bytes + 8 > len)
        return set_error(r, "chunk index offsets map invalid");
    uint32_t map_n = map_bytes / 10;
    if (map_n > MCAP_READER_MAX_CHANNELS)
        return set_error(r, "chunk index offsets map too large");
    uint32_t off = 36 + map_bytes;
    uint64_t mi_length = r64(data + off); off += 8;
    const uint8_t* comp; uint32_t comp_len;
    if (read_str(data, len, &off, 0, &comp, &comp_len) != 0)
        return set_error(r, "chunk index compression invalid");
    if (off + 16 != len)
        return set_error(r, "chunk index record length invalid");
    uint64_t compressed_size = r64(data + off);
    uint64_t uncompressed_size = r64(data + off + 8);
    /* chunk 按文件序登记、offset 单调，二分查找（线性扫在
     * 多 chunk 文件上是 O(n^2) CPU 放大，同属资源面） */
    ChunkInfo* chunk = NULL;
    size_t lo = 0, hi = s->chunk_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->chunks[mid].offset < chunk_offset) lo = mid + 1;
        else if (s->chunks[mid].offset > chunk_offset) hi = mid;
        else { chunk = &s->chunks[mid]; break; }
    }
    if (!chunk)
        return set_error(r, "chunk index references unknown chunk "
                            "offset %llu",
                         (unsigned long long)chunk_offset);
    if (chunk->index_seen)
        return set_error(r, "duplicate chunk index for chunk at %llu",
                         (unsigned long long)chunk_offset);
    if (start_ns != chunk->start_ns || end_ns != chunk->end_ns ||
        chunk_length != chunk->length ||
        compressed_size != chunk->compressed_size ||
        uncompressed_size != chunk->uncompressed_size ||
        comp_len != (chunk->is_zstd ? 4u : 0u) ||
        (chunk->is_zstd && memcmp(comp, "zstd", 4) != 0))
        return set_error(r, "chunk index fields mismatch actual chunk "
                            "at %llu",
                         (unsigned long long)chunk_offset);
    if (mi_length != chunk->mi_total_len || (int)map_n != chunk->mi_n)
        return set_error(r, "chunk index message index summary "
                            "mismatch for chunk at %llu",
                         (unsigned long long)chunk_offset);
    for (uint32_t i = 0; i < map_n; i++) {
        uint16_t channel_id = r16(data + 36 + i * 10);
        uint64_t mi_offset = r64(data + 36 + i * 10 + 2);
        int found = 0;
        for (int j = 0; j < chunk->mi_n; j++)
            if (chunk->mi[j].channel_id == channel_id &&
                chunk->mi[j].offset == mi_offset)
                found = 1;
        if (!found)
            return set_error(r, "chunk index message index offset "
                                "mismatch for channel %u", channel_id);
        for (uint32_t j = 0; j < i; j++)
            if (r16(data + 36 + j * 10) == channel_id)
                return set_error(r, "chunk index offsets map duplicate "
                                    "channel %u", channel_id);
    }
    chunk->index_seen = 1;
    s->chunk_index_records++;
    return 0;
}

/* SummaryOffset（group_opcode u8 + group_start/length u64，17B）：
 * 组区间须在文件内、group_opcode 须是 summary 面 opcode，且组长
 * 被同 opcode 记录逐条精确消费（只验首字节时 length=1/5 的截断
 * 宣称、length 吞进下一组都照常过 strict——按 SummaryOffset
 * 寻址的外部消费方读到截断组仍被误导）。Metadata/Attachment
 * Index（offset/length u64 + name string）：目标须确为对应记录
 * （opcode/记录总长/name 三对账），区间在文件内不够——指向
 * Header 的假目标旧形态照常交付。索引面说谎不静默跳过。 */
static int validate_summary_index_record(McapReader* r, uint8_t op,
                                         const uint8_t* data,
                                         uint32_t len, uint64_t rec_pos) {
    int64_t saved = record_ftell64(r->fp);
    if (saved < 0) return set_error(r, "summary index seek failed");
    int rc = -1;
    if (op == MCAP_OP_SUMMARY_OFFSET) {
        if (len != 17)
            return set_error(r, "summary offset record length invalid");
        uint8_t group_op = data[0];
        uint64_t start = r64(data + 1);
        uint64_t length = r64(data + 9);
        if (group_op != MCAP_OP_SCHEMA && group_op != MCAP_OP_CHANNEL &&
            group_op != MCAP_OP_CHUNK_INDEX &&
            group_op != MCAP_OP_ATTACHMENT_IDX &&
            group_op != MCAP_OP_STATISTICS &&
            group_op != MCAP_OP_METADATA_INDEX)
            return set_error(r, "summary offset group opcode %u is "
                                "not a summary opcode", group_op);
        IndexState* s = index_state(r);
        if (!s) return set_error(r, "chunk index state allocation failed");
        /* 每 group_opcode 至多一条 SummaryOffset（规范：每组
         * 一条）：重复即拒。N 条 SO 全指向同一大组逐条重扫的
         * 二次方 CPU 放大在第二条就断，不靠缓存（后缀嵌套组
         * 同 opcode 同样被重复口径挡住）。 */
        for (int i = 0; i < s->so_n; i++)
            if (s->so_groups[i].group_op == group_op)
                return set_error(r, "duplicate summary offset for "
                                    "group opcode %u", group_op);
        if (s->so_n >= 6)
            return set_error(r, "too many summary offset records");
        if (length == 0) {
            /* 空组先登记，Footer 处与 summary 区间对账（空组
             * start 须落在 summary 区间内，不指向 data 区） */
            if (start > r->file_size)
                return set_error(r, "summary offset empty group "
                                    "out of bounds");
            s->so_groups[s->so_n++] = (SummaryGroup){
                group_op, start, length, rec_pos};
            return 0;
        }
        if (start >= r->file_size || length > r->file_size - start)
            return set_error(r, "summary offset group out of bounds");
        /* 逐条走组内记录头（顺序读、不逐条绝对 seek）：每条
         * opcode 须等于 group_op、记录总长不越组尾、组长被
         * 精确消费；累计扫描记录数有硬帽，超帽点名 budget。 */
        uint64_t pos = start, group_end = start + length;
        rc = 0;
        if (record_fseek64(r->fp, (int64_t)pos, SEEK_SET) != 0)
            rc = set_error(r, "summary offset group seek failed");
        while (rc == 0 && pos < group_end) {
            uint8_t hdr[9];
            if (group_end - pos < 9 ||
                fread(hdr, 1, 9, r->fp) != 9 || hdr[0] != group_op ||
                r64(hdr + 1) > group_end - pos - 9) {
                rc = set_error(r, "summary offset group length "
                                  "mismatch (group_opcode %u, "
                                  "start %llu, length %llu)",
                               group_op,
                               (unsigned long long)start,
                               (unsigned long long)length);
                break;
            }
            if (++s->so_scan_records >
                MCAP_SUMMARY_SCAN_BUDGET_RECORDS) {
                rc = set_error(r, "summary offset scan budget "
                                  "exceeded (%llu records); "
                                  "refusing unbounded index scan",
                               (unsigned long long)
                                   s->so_scan_records);
                break;
            }
            uint64_t payload = r64(hdr + 1);
            pos += 9 + payload;
            if (payload > 0 && pos < group_end &&
                record_fseek64(r->fp, (int64_t)payload,
                               SEEK_CUR) != 0)
                rc = set_error(r, "summary offset group seek failed");
        }
        if (rc == 0 && pos != group_end)
            rc = set_error(r, "summary offset group length mismatch");
        if (rc == 0)
            s->so_groups[s->so_n++] = (SummaryGroup){
                group_op, start, length, rec_pos};
    } else {
        /* MetadataIndex / AttachmentIndex */
        if (len < 16)
            return set_error(r, "summary index record truncated");
        uint64_t offset = r64(data);
        uint64_t length = r64(data + 8);
        uint32_t off = 16;
        const uint8_t* name; uint32_t name_len;
        if (read_str(data, len, &off, 0, &name, &name_len) != 0 ||
            off != len)
            return set_error(r, "summary index record length invalid");
        if (length < 9 || offset >= r->file_size ||
            length > r->file_size - offset)
            return set_error(r, "summary index target out of bounds");
        uint8_t want_op = op == MCAP_OP_METADATA_INDEX
                              ? MCAP_OP_METADATA : MCAP_OP_ATTACHMENT;
        uint8_t hdr[9];
        if (record_fseek64(r->fp, (int64_t)offset, SEEK_SET) != 0 ||
            fread(hdr, 1, 9, r->fp) != 9 || hdr[0] != want_op ||
            9 + r64(hdr + 1) != length) {
            rc = set_error(r, "summary index target is not a %s "
                              "record of the declared length",
                           want_op == MCAP_OP_METADATA ? "metadata"
                                                       : "attachment");
        } else {
            /* 目标 name 对账：Metadata 记录 name 在 payload 首；
             * Attachment 记录 log/create_time u64*2 后才是 name。
             * 只读 name 字段，不整条装载（attachment 可很大）。 */
            uint64_t name_pos = offset + 9 +
                (want_op == MCAP_OP_ATTACHMENT ? 16 : 0);
            uint8_t nlen_buf[4];
            rc = -1;
            if (name_pos + 4 <= offset + length &&
                record_fseek64(r->fp, (int64_t)name_pos, SEEK_SET) == 0 &&
                fread(nlen_buf, 1, 4, r->fp) == 4 &&
                r32(nlen_buf) == name_len &&
                name_pos + 4 + name_len <= offset + length) {
                uint8_t* tname = malloc(name_len ? name_len : 1);
                if (tname && fread(tname, 1, name_len, r->fp) == name_len &&
                    memcmp(tname, name, name_len) == 0)
                    rc = 0;
                free(tname);
            }
            if (rc != 0)
                rc = set_error(r, "summary index name mismatch "
                                  "target record");
        }
    }
    if (record_fseek64(r->fp, saved, SEEK_SET) != 0 && rc == 0)
        rc = set_error(r, "summary index seek-back failed");
    return rc;
}

/* Footer 处索引覆盖对账：出现过 ChunkIndex 就须每个 chunk 一条。 */
static int reconcile_chunk_indexes(McapReader* r) {
    IndexState* s = (IndexState*)r->index_state;
    if (!s || s->chunk_index_records == 0) return 0;
    if (s->chunk_index_records != s->chunk_n)
        return set_error(r, "chunk index coverage mismatch "
                            "(%llu indexes, %zu chunks)",
                         (unsigned long long)s->chunk_index_records,
                         s->chunk_n);
    return 0;
}

/* Footer 处 SummaryOffset 对账：SO 出现即须 footer 的
 * summary/summary_offset 区间自洽——SO 记录落在 summary_offset
 * 区、每组（含空组）落在 summary 区内、组间不重叠。组指向
 * data 区/与 SO 区交叠/空组 start 乱指都在此拒绝（组长精确
 * 消费在 validate 时已验，这里验区间归属）。组不要求覆盖
 * 整个 summary（索引缺席≠说谎）。 */
static int reconcile_summary_offsets(McapReader* r,
                                     uint64_t summary_start,
                                     uint64_t summary_offset_start,
                                     uint64_t footer_pos) {
    IndexState* s = (IndexState*)r->index_state;
    if (!s || s->so_n == 0) return 0;
    if (summary_start == 0 || summary_offset_start == 0 ||
        summary_offset_start < summary_start)
        return set_error(r, "summary offset records present but "
                            "footer summary offsets absent/invalid");
    for (int i = 0; i < s->so_n; i++) {
        SummaryGroup* g = &s->so_groups[i];
        if (g->rec_pos < summary_offset_start ||
            g->rec_pos >= footer_pos)
            return set_error(r, "summary offset record outside "
                                "summary offset section");
        if (g->start < summary_start ||
            g->start > summary_offset_start ||
            g->length > summary_offset_start - g->start ||
            /* 空组 start 恰等于 summary_offset_start 是指向 SO
             * 区而非 summary 区（summary 非空时拒绝；summary
             * 本身为空、两起点重合时才合法） */
            (g->length == 0 && g->start == summary_offset_start &&
             summary_start < summary_offset_start))
            return set_error(r, "summary offset group outside "
                                "summary section (group_opcode %u)",
                             g->group_op);
        for (int j = 0; j < i; j++) {
            SummaryGroup* o = &s->so_groups[j];
            if (g->length && o->length &&
                g->start < o->start + o->length &&
                o->start < g->start + g->length)
                return set_error(r, "summary offset groups overlap");
        }
    }
    return 0;
}

/* Footer 声明区间与真实边界对账（R12）：summary_start /
 * summary_offset_start 不只须自洽，还须与本趟实测的 DataEnd
 * 结束偏移、首条 summary 记录、首条 SummaryOffset 记录精确
 * 对齐。summary_start 谎报进 data 区（组随之指向 data 区
 * 记录、双 CRC 按谎报范围重算）在此拒绝，按索引寻址的外部
 * 消费方不会把 data 区当 summary 区解析。无 summary 记录时
 * 非零 summary_start 只许等于 SO 区起点（或 Footer 起点）；
 * 无 SO 记录时非零 summary_offset_start 只许等于 Footer
 * 起点。summary 记录出现在 SO 之后（summary_end 越过首条
 * SO）亦拒绝。 */
static int reconcile_footer_offsets(McapReader* r,
                                    uint64_t summary_start,
                                    uint64_t summary_offset_start,
                                    uint64_t footer_pos) {
    IndexState* s = index_state(r);
    if (!s || s->data_end_end == 0)
        return set_error(r, "footer before DataEnd boundary known");
    if (summary_start != 0 && summary_start < s->data_end_end)
        return set_error(r, "footer summary_start %llu inside "
                            "data section (DataEnd ends %llu)",
                         (unsigned long long)summary_start,
                         (unsigned long long)s->data_end_end);
    if (summary_offset_start != 0 &&
        summary_offset_start < s->data_end_end)
        return set_error(r, "footer summary_offset_start %llu "
                            "inside data section (DataEnd ends %llu)",
                         (unsigned long long)summary_offset_start,
                         (unsigned long long)s->data_end_end);
    if (s->first_summary_pos != 0) {
        if (summary_start != s->first_summary_pos)
            return set_error(r, "footer summary_start %llu != "
                                "first summary record %llu",
                             (unsigned long long)summary_start,
                             (unsigned long long)s->first_summary_pos);
    } else if (summary_start != 0 &&
               summary_start != (s->first_so_pos ? s->first_so_pos
                                                 : footer_pos)) {
        return set_error(r, "footer summary_start %llu but no "
                            "summary records present",
                         (unsigned long long)summary_start);
    }
    if (s->first_so_pos != 0) {
        if (summary_offset_start != s->first_so_pos)
            return set_error(r, "footer summary_offset_start %llu "
                                "!= first summary offset record %llu",
                             (unsigned long long)summary_offset_start,
                             (unsigned long long)s->first_so_pos);
    } else if (summary_offset_start != 0 &&
               summary_offset_start != footer_pos) {
        return set_error(r, "footer summary_offset_start %llu but "
                            "no summary offset records present",
                         (unsigned long long)summary_offset_start);
    }
    if (s->first_so_pos != 0 && s->summary_end > s->first_so_pos)
        return set_error(r, "summary records after summary offset "
                            "section start");
    return 0;
}

/* 读入一条索引面记录 payload 并校验（标准分帧）。文件位置在
 * payload 起点。0 成功 -1 拒绝（last_error 点名）。 */
static int handle_index_record(McapReader* r, uint8_t op, uint64_t len64,
                               uint64_t rec_pos) {
    if (len64 > MCAP_READER_MAX_CHUNK_LEN)
        return set_error(r, "index record length out of bounds");
    uint8_t* buf = (uint8_t*)malloc(len64 ? (size_t)len64 : 1);
    if (!buf) return set_error(r, "index record allocation failed");
    if (read_exact(r->fp, buf, (size_t)len64) != 1) {
        free(buf);
        return set_error(r, "index record truncated");
    }
    int rc;
    if (op == MCAP_OP_MESSAGE_INDEX)
        rc = validate_message_index(r, buf, (uint32_t)len64, rec_pos);
    else if (op == MCAP_OP_CHUNK_INDEX)
        rc = validate_chunk_index(r, buf, (uint32_t)len64);
    else
        rc = validate_summary_index_record(r, op, buf,
                                           (uint32_t)len64, rec_pos);
    free(buf);
    return rc;
}

static int is_index_op(uint8_t op) {
    return op == MCAP_OP_MESSAGE_INDEX || op == MCAP_OP_CHUNK_INDEX ||
           op == MCAP_OP_SUMMARY_OFFSET ||
           op == MCAP_OP_METADATA_INDEX ||
           op == MCAP_OP_ATTACHMENT_IDX;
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
 * payload 长，rec_pos 为记录头文件偏移，供 ChunkIndex 对账）。
 * 无压缩/zstd chunk 验头后把内层记录装入 chunk_buf 待逐条
 * 交付；lz4 等不支持的压缩点名 compression 显式 -1（不静默
 * 丢）。0 成功 -1 拒绝（last_error 点名）。 */
static int load_chunk(McapReader* r, uint64_t len64, uint64_t rec_pos) {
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
    /* 登记实际 chunk 供 MessageIndex/ChunkIndex 对账 */
    ChunkInfo info;
    memset(&info, 0, sizeof(info));
    info.start_ns = start_ns;
    info.end_ns = end_ns;
    info.offset = rec_pos;
    info.length = 9 + len64;
    info.compressed_size = records_len;
    info.uncompressed_size = uncomp_size;
    info.is_zstd = comp_len == 4;  /* 非空只剩 zstd（其余已拒绝） */
    if (index_append_chunk(r, &info) != 0) {
        chunk_clear(r);
        return -1;
    }
    IndexState* s = index_state(r);
    if (s) s->cur_base = inner_pos;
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
        IndexState* s = index_state(r);
        if (index_append_msg(r, ch_id, log_ns,
                             pos - (s ? s->cur_base : 0)) != 0) {
            chunk_clear(r);
            return -1;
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
    IndexState* s = index_state(r);
    if (s) s->msg_index_open = 1;  /* 其后可跟 MessageIndex 记录 */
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
            (framing == MCAP_FRAMING_STD &&
             op == MCAP_OP_MESSAGE_INDEX) ||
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
    index_reset(r);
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
        if (op != MCAP_OP_MESSAGE_INDEX) {
            IndexState* s = index_state(r);
            if (s) s->msg_index_open = 0;
        }
        note_record_boundary(r, op, (uint64_t)rec_pos,
                             (uint64_t)rec_pos +
                                 record_header_size(r) + len64,
                             saw_data_end);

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
            if (reconcile_footer_offsets(r, summary_start,
                                         summary_offset_start,
                                         (uint64_t)rec_pos) != 0)
                return -1;
            if (reconcile_summary_offsets(r, summary_start,
                                          summary_offset_start,
                                          (uint64_t)rec_pos) != 0)
                return -1;
            if (reconcile_chunk_indexes(r) != 0) return -1;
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
        if (is_index_op(op)) {
            /* 索引面内容对账（MessageIndex 只许紧随 chunk；
             * ChunkIndex/SummaryOffset 等只许 DataEnd 后） */
            if (op != MCAP_OP_MESSAGE_INDEX && !saw_data_end)
                return -1;
            if (handle_index_record(r, op, len64,
                                    (uint64_t)rec_pos) != 0)
                return -1;
            continue;
        }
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
            if (load_chunk(r, len64, (uint64_t)rec_pos) != 0) return -1;
            continue;
        }
        return set_error(r, "unsupported op %u in strict pre-verify", op);
    }
    r->seen_data_end = 0;
    r->statistics_records = 0;
    r->chunks_seen = 0;
    chunk_clear(r);
    index_reset(r);  /* 交付趟重新登记对账 */
    r->failed = 0;
    r->eof = 0;
    r->last_error[0] = '\0';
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
        if (op != MCAP_OP_MESSAGE_INDEX) {
            IndexState* s = index_state(r);
            if (s) s->msg_index_open = 0;
        }
        note_record_boundary(r, op, (uint64_t)rec_pos,
                             (uint64_t)rec_pos +
                                 record_header_size(r) + len64,
                             r->seen_data_end);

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
            if (r->framing == MCAP_FRAMING_STD &&
                reconcile_footer_offsets(r, summary_start,
                                         summary_offset_start,
                                         (uint64_t)rec_pos) != 0)
                return -1;
            if (r->framing == MCAP_FRAMING_STD &&
                reconcile_summary_offsets(r, summary_start,
                                          summary_offset_start,
                                          (uint64_t)rec_pos) != 0)
                return -1;
            if (r->framing == MCAP_FRAMING_STD &&
                reconcile_chunk_indexes(r) != 0)
                return -1;
            /* Statistics 与实际交付对账：summary 说谎不冒充播完 */
            if (reconcile_statistics(r, r->delivered_total,
                                     r->delivered_by_channel,
                                     r->delivered_min_log_ns,
                                     r->delivered_max_log_ns) != 0)
                return -1;
            if (r->loop && r->delivered_total > 0) {
                mcap_reader_seek_start(r);
                continue;
            }
            /* loop + 零消息文件：本趟无交付进展，重播只会无限
             * 忙循环（单次 next 永不返回），按干净 EOF 返回并
             * 置 eof 锁存（wrapper） */
            return 0;            /* 唯一正常 EOF */
        }
        if (op == MCAP_OP_CHUNK) {
            if (load_chunk(r, len64, (uint64_t)rec_pos) != 0) return -1;
            continue;
        }
        if (r->framing == MCAP_FRAMING_STD && is_index_op(op)) {
            /* 索引面内容对账（与 strict 同口径）：MessageIndex
             * 只许紧随 chunk，其余索引只许 DataEnd 后 */
            if (op != MCAP_OP_MESSAGE_INDEX && !r->seen_data_end)
                return -1;
            if (handle_index_record(r, op, len64,
                                    (uint64_t)rec_pos) != 0)
                return -1;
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
    if (r->eof) return 0;  /* EOF 终态：重试恒 0，不改判损坏 */
    int rc = mcap_reader_next_impl(r, msg);
    if (rc < 0) {
        r->failed = 1;
        if (!r->last_error[0])
            set_error(r, "mcap read error (corrupt/truncated file)");
    } else if (rc == 1) {
        r->last_error[0] = '\0';  /* 成功交付后旧错误串不残留 */
    } else {
        r->eof = 1;
    }
    return rc;
}

int mcap_reader_zstd_supported(void) {
#if defined(FLOWENGINE_USE_ZSTD)
    return 1;
#else
    return 0;
#endif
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
    index_reset(r);
    r->failed = 0;
    r->eof = 0;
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
    index_free(r);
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
