/**
 * mcap_reader.h — 轻量 MCAP 回放器
 *
 * 读取标准 MCAP 文件（mcap.dev/spec：记录分帧 opcode+u64 长度、
 * 字符串 u32 长度、map u32 字节长），按 topic 和 timestamp 顺序
 * 回放消息。兼容两种历史私有形态（只读）：R2 的标准 magic+u32
 * 分帧、更旧的私有 magic+u16 字符串。完整性：标准文件 DataEnd 的
 * data_section_crc 与 Footer summary_crc 非零时真验（覆盖范围按
 * 规范），mcap_reader_integrity 显形验到哪一层；CRC 只防损坏
 * 不防伪造。Chunk 解压未实现，显式报错不静默丢数据。
 *
 * 两种打开模式：
 *   mcap_reader_open        流式：消息先交付、DataEnd/Footer 处才
 *                           验 CRC，损坏数据可能已交付后才报错；
 *                           CRC 字段为 0（规范允许未提供）时等级
 *                           显形 none/partial，照常交付。标准分帧
 *                           的结构分区与 strict 同口径（第二条
 *                           Header、data 区/重复 Statistics、第二
 *                           条 DataEnd、DataEnd 后新 schema、
 *                           DataEnd 前 summary 索引记录、缺
 *                           DataEnd 的 Footer 均显式 -1）；私有/
 *                           旧形态按旧口径只读兼容，无分区保证。
 *   mcap_reader_open_strict 证据级：open 时先把文件快照到匿名
 *                           临时文件，预验与交付只读快照（源文件
 *                           open 后被改写不影响交付字节）；全文件
 *                           预验——标准分帧、双 CRC 必须非零且
 *                           相符、结构分区合法（Header 只许首条、
 *                           Statistics 只许 summary 区一条、summary
 *                           索引记录只许 DataEnd 后、新 schema/
 *                           channel 只许 DataEnd 前登记）、
 *                           Statistics（若有；strict 不保证其存在，
 *                           无 Statistics 时只验双 CRC）与实际
 *                           消息数对账，全部通过才返回 reader，
 *                           损坏/降级文件一条消息都不交付。
 * Statistics 的 message_count 与逐 channel 计数在 Footer 处与实际
 * 交付数对账（两种模式），summary 说谎显式 -1，不冒充播完。
 *
 * 用法:
 *   McapReader* r = mcap_reader_open("demo.mcap");
 *   McapMessage msg;
 *   while (mcap_reader_next(r, &msg)) {
 *       // 通过 transport 发布 msg.topic, msg.data, msg.data_len
 *   }
 *   mcap_reader_close(r);
 */

#ifndef MCAP_READER_H
#define MCAP_READER_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MCAP_READER_MAX_CHANNELS 64
#define MCAP_READER_MAX_MSG_LEN  (64 * 1024)  /* 64KB max single message */

/* ── 单条消息 ────────────────────────────────────────────────── */

typedef struct {
    uint16_t channel_id;
    char     topic[128];
    uint64_t log_time_ns;    /**< 录制时间戳 */
    uint64_t publish_time_ns;
    uint32_t sequence;
    uint8_t  data[MCAP_READER_MAX_MSG_LEN];
    uint32_t data_len;
} McapMessage;

/* ── Channel 信息 ────────────────────────────────────────────── */

typedef struct {
    uint16_t id;
    uint16_t schema_id;
    char     topic[128];
    char     schema_name[64];
    uint64_t message_count;
} McapChannelInfo;

/* ── Reader 实例 ─────────────────────────────────────────────── */

typedef struct {
    FILE*    fp;
    char     profile[32];
    uint64_t data_start;         /**< 第一条 Message 的文件偏移 */
    uint64_t file_size;

    McapChannelInfo channels[MCAP_READER_MAX_CHANNELS];
    uint16_t channel_count;
    struct { uint16_t id; char name[64]; }
             schemas[MCAP_READER_MAX_CHANNELS];
    uint16_t schema_count;
    int      legacy_format;      /**< 1=旧私有 magic/u16 字符串格式（只读兼容） */
    int      framing;            /**< 0=标准 u64 分帧, 1=R2 u32 分帧, 2=旧私有 */
    int      data_crc_verified;  /**< DataEnd data_section_crc 已真验 */
    int      summary_crc_verified; /**< Footer summary_crc 已真验 */
    int      strict;             /**< open_strict 预验通过（双 CRC 非零相符） */
    int      snapshot;           /**< strict 快照交付（源文件后改不影响） */
    int      seen_data_end;      /**< 本趟已过 DataEnd（其后新 channel 拒绝） */
    int      statistics_records; /**< 本趟已见 Statistics 条数（seek_start 清零） */
    /* Statistics 对账：summary 宣称 vs 本趟实际交付（seek_start 清零） */
    int      stats_present;
    uint64_t stats_message_count;
    uint16_t stats_schema_count;
    uint32_t stats_channel_count;
    uint64_t stats_start_time_ns;
    uint64_t stats_end_time_ns;
    uint16_t stats_channel_ids[MCAP_READER_MAX_CHANNELS];
    uint64_t stats_channel_counts[MCAP_READER_MAX_CHANNELS];
    uint16_t stats_channel_n;
    uint64_t delivered_total;
    uint64_t delivered_by_channel[MCAP_READER_MAX_CHANNELS];
    uint64_t delivered_min_log_ns;
    uint64_t delivered_max_log_ns;

    /* 回放控制 */
    uint64_t base_time_ns;       /**< 第一条消息的时间戳 */
    double   speed;              /**< 回放速度倍率 (1.0=实时) */
    int      loop;               /**< 循环回放 */
} McapReader;

/* ── API ────────────────────────────────────────────────────── */

/**
 * 打开 MCAP 文件准备回放。
 * @param path  .mcap 文件路径
 * @return reader 实例，失败返回 NULL
 */
McapReader* mcap_reader_open(const char* path);

/**
 * 严格打开：快照+全文件预验后才返回 reader，交付读快照。
 * 要求标准 u64 分帧、DataEnd data_section_crc 与 Footer
 * summary_crc 均非零且相符、结构分区合法（chunk/未知 op/未知
 * channel/重复或 data 区 Statistics/DataEnd 后新 schema 或
 * channel 等一律拒绝）、Statistics（若有）与实际消息数对账。
 * 任一不符返回 NULL 且不交付任何消息——CRC 清零降级、payload
 * 翻字节、summary 说谎都在交付前挡住；源文件 open 后被改写
 * 也不影响交付（快照绑定）。私有/旧形态一律拒绝。代价：多
 * 一份文件大小的临时磁盘（tmpfs 临时目录下占内存，空间不足
 * 显式失败不降级；尺寸 64 位，>2GB 不截断）。
 */
McapReader* mcap_reader_open_strict(const char* path);

/**
 * 读取下一条消息。
 * @param r     reader
 * @param msg   输出消息（调用者提供内存）
 * @return      1=成功, 0=文件结束, -1=错误/不支持
 * Chunk/Attachment/未知 op 显式 -1，不静默跳过冒充播完（chunk 解压
 * 未实现，登记后续）；唯一正常 EOF 是 Footer+尾 magic+真文件尾，
 * 且 Statistics（若有）与实际交付数对账相符。DataEnd 之前出现的
 * 新 Channel 记录（中途注册，标准允许）动态登记，channel 列表随
 * 回放增长；DataEnd 之后的新 channel 拒绝。data_len ==
 * MCAP_READER_MAX_MSG_LEN 时 data 不保证 NUL 结尾。
 */
int mcap_reader_next(McapReader* r, McapMessage* msg);

/**
 * 跳到文件开头重新回放。
 */
int mcap_reader_seek_start(McapReader* r);

/**
 * 获取 channel 数量。
 */
int mcap_reader_channel_count(const McapReader* r);

/**
 * 获取 channel 信息。
 */
const McapChannelInfo* mcap_reader_get_channel(const McapReader* r, int idx);

/**
 * 关闭并释放资源。
 */
void mcap_reader_close(McapReader* r);

/** MCAP 完整性等级（运行时显形，不靠猜格式年代）。 */
typedef enum {
    MCAP_INTEGRITY_NONE = 0,     /**< 私有/旧格式或 CRC 字段为 0，未验 */
    MCAP_INTEGRITY_PARTIAL = 1,  /**< data/summary CRC 只验了一层 */
    MCAP_INTEGRITY_FULL = 2,     /**< data_section_crc + summary_crc 全验 */
} McapIntegrityLevel;

const char* mcap_integrity_level_name(McapIntegrityLevel level);

/**
 * 取完整性等级。data_crc_verified 在读到 DataEnd 后才置位，
 * summary_crc_verified 在读到 Footer 后才置位——播完（next 返回 0）
 * 后查才是最终等级。0 成功，-1 参数非法。
 */
int mcap_reader_integrity(const McapReader* r, McapIntegrityLevel* level);

#ifdef __cplusplus
}
#endif

#endif /* MCAP_READER_H */
