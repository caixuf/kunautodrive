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
    int      legacy_format;      /**< 1=旧私有 magic/u16 字符串格式（只读兼容） */
    int      framing;            /**< 0=标准 u64 分帧, 1=R2 u32 分帧, 2=旧私有 */
    int      data_crc_verified;  /**< DataEnd data_section_crc 已真验 */
    int      summary_crc_verified; /**< Footer summary_crc 已真验 */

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
 * 读取下一条消息。
 * @param r     reader
 * @param msg   输出消息（调用者提供内存）
 * @return      1=成功, 0=文件结束, -1=错误/不支持
 * Chunk/Attachment/未知 op 显式 -1，不静默跳过冒充播完（chunk 解压
 * 未实现，登记后续）；唯一正常 EOF 是 Footer+尾 magic+真文件尾。
 * data_len == MCAP_READER_MAX_MSG_LEN 时 data 不保证 NUL 结尾。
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
