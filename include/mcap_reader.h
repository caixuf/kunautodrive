/**
 * mcap_reader.h — 轻量 MCAP 回放器
 *
 * 读取标准 MCAP 文件（mcap.dev/spec：记录分帧 opcode+u64 长度、
 * 字符串 u32 长度、map u32 字节长），按 topic 和 timestamp 顺序
 * 回放消息。兼容两种历史私有形态（只读）：R2 的标准 magic+u32
 * 分帧、更旧的私有 magic+u16 字符串。完整性：标准文件 DataEnd 的
 * data_section_crc 与 Footer summary_crc 非零时真验（覆盖范围按
 * 规范），mcap_reader_integrity 显形验到哪一层；CRC 只防损坏
 * 不防伪造。Chunk：无压缩 chunk（compression=""）与 zstd
 * chunk（构建期找到 libzstd 时，FLOWENGINE_USE_ZSTD）真交付
 * 内层 Schema/Channel/Message；chunk 头先验 uncompressed_size
 * 上限、时间窗与消息 log_time 对账、uncompressed_crc 非零时
 * 真验（CRC=0 按规范表示未提供，不验、靠外层双 CRC 兜底，
 * strict 模式外层双 CRC 必须非零）。lz4/其它压缩、或构建期
 * 无 libzstd 时的 zstd chunk，显式 -1 并经
 * mcap_reader_last_error 点名 compression，不静默丢数据、
 * 不冒充播完。内层只许 Schema/Channel/Message，MessageIndex
 * 在 chunk 外（规范），内层出现即拒绝。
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
 * 用法（-1 是错误终态，不能当真值循环）:
 *   McapReader* r = mcap_reader_open("demo.mcap");
 *   McapMessage msg;
 *   int rc;
 *   while ((rc = mcap_reader_next(r, &msg)) == 1) {
 *       // 通过 transport 发布 msg.topic, msg.data, msg.data_len
 *   }
 *   if (rc < 0) { // mcap_reader_last_error(r) 点名原因 }
 *   mcap_reader_close(r);
 *
 * 双格式权威（R9 定案）：生产录制权威是 bag（flow_launcher/
 * flowrec 只写 bag，strict 回放以 bag 为准）；MCAP 是外部互操作
 * 读入面（官方工具产的 chunk/zstd 文件经本 reader 验后回放），
 * mcap_writer 目前无生产调用方、不双写。事故复盘引用录制时以
 * bag 的 integrity/flags 为准，MCAP 文件按本头 strict 口径验。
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
#define MCAP_READER_MAX_CHUNK_LEN (64u * 1024u * 1024u) /* 单 chunk 上限，防 OOM */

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
    uint32_t stats_chunk_count;  /**< Statistics 宣称的 chunk 数，Footer 对账 */
    uint64_t stats_start_time_ns;
    uint64_t stats_end_time_ns;
    uint16_t stats_channel_ids[MCAP_READER_MAX_CHANNELS];
    uint64_t stats_channel_counts[MCAP_READER_MAX_CHANNELS];
    uint16_t stats_channel_n;
    uint64_t delivered_total;
    uint64_t delivered_by_channel[MCAP_READER_MAX_CHANNELS];
    uint64_t delivered_min_log_ns;
    uint64_t delivered_max_log_ns;
    uint64_t chunks_seen;        /**< 本趟已见 chunk 数（seek_start 清零） */
    uint8_t* chunk_buf;          /**< 当前无压缩 chunk 内层记录缓冲 */
    uint32_t chunk_len;          /**< chunk_buf 有效字节 */
    uint32_t chunk_pos;          /**< chunk_buf 已消费偏移 */
    uint64_t chunk_start_ns;     /**< 当前 chunk 宣称时间窗 */
    uint64_t chunk_end_ns;
    char     last_error[160];    /**< 最近一次 -1 的点名原因（无则空串） */
    int      failed;             /**< 错误锁存：-1 后 next 恒 -1 直至 seek_start */
    int      eof;                /**< EOF 锁存：0 后 next 恒 0 直至 seek_start
                                      （loop 模式不置位，自动重播） */
    void*    index_state;        /**< 内部索引对账状态（chunk/message index
                                      与实际 chunk 对账，勿触碰） */
    /* ABI: 本结构体字段随版本增补（R8 failed、R9 eof/index_state），
     * 仓外预编译消费方每轮须按新头文件重编，不得混用旧布局。 */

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
 * summary_crc 均非零且相符、结构分区合法（压缩 chunk/未知 op/
 * 未知 channel/重复或 data 区 Statistics/DataEnd 后新 schema 或
 * channel 等一律拒绝）、Statistics（若有）与实际消息数对账、
 * 索引记录内容与实际 chunk 对账（MessageIndex 逐条
 * log_time/offset、ChunkIndex 的 offset/length/compression/
 * 尺寸/message_index_offsets、SummaryOffset 组长被同 opcode
 * 记录精确消费、Metadata/AttachmentIndex 目标 opcode/总长/
 * name，说谎索引交付前拒绝）。索引缺席不等于说谎：无
 * ChunkIndex/MessageIndex 的文件照常接受，覆盖对账只在出现
 * 过 ChunkIndex 时成立（出现即须每 chunk 一条）。索引登记
 * 内存有硬帽（chunk 数组+MI 位置合计、msg 数组各 16MiB，
 * 按实际分配容量计，超帽显式拒绝；单 chunk 消息数超约
 * 69 万即触 msg 帽，为明说兼容天花板），crafted 多小
 * chunk 文件不能把输入放大成无界 RSS。SummaryOffset 每
 * group_opcode 至多一条（重复即拒）、组扫描累计记录数
 * 有硬帽、组区间须落在 footer 声明的 summary 区内且不
 * 重叠，crafted 多 SO 文件不能把校验放大成二次方 CPU。
 * footer 声明的 summary_start/summary_offset_start 须与
 * 实测真实边界对齐（DataEnd 结束偏移、首条 summary 记录、
 * 首条 SummaryOffset 记录），声明说谎进 data 区或跳过首批
 * summary 记录同样拒绝（流式同口径，Footer 处 -1）。索引
 * 预算为稳态分配口径，realloc 瞬间 RSS 可达约 1.5 倍。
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
 * 无压缩/zstd chunk 内层消息照常交付（chunk 内注册的 channel
 * 动态登记，open 时 channel 列表可能还不全）；lz4 等不支持的
 * 压缩/Attachment/未知 op 显式 -1 并点名原因
 * （mcap_reader_last_error），不静默跳过冒充播完。-1 是终态
 * 锁存：其后 next 恒返回 -1（last_error 保留首因），重试不会
 * 跳过损坏段走到干净 EOF；mcap_reader_seek_start 清锁存重播。
 * 成功交付一条后 last_error 清空。0 亦是终态锁存：干净 EOF 后
 * 再调恒返回 0（不改判损坏），seek_start 清锁存重播；loop
 * 模式下 EOF 自动 seek 重播、不置 eof（零消息文件例外：本趟
 * 无交付进展时 loop 直接返回 0 并置 eof，不无限忙循环）。唯一正常 EOF 是 Footer+尾 magic+真文件尾，
 * 且 Statistics（若有，含 chunk_count）与实际交付对账相符。
 * DataEnd 之前出现的新 Channel 记录（中途注册，标准允许）动态
 * 登记，channel 列表随回放增长；DataEnd 之后的新 channel 拒绝。
 * data_len == MCAP_READER_MAX_MSG_LEN 时 data 不保证 NUL 结尾。
 */
int mcap_reader_next(McapReader* r, McapMessage* msg);

/**
 * 本构建是否带 zstd chunk 解压（构建期 libzstd 探测结果）。
 * 1=支持，0=不支持（zstd chunk 显式点名拒绝）。能力随构建环境
 * 漂移，消费方/CI 应显式断言本函数而非靠测试条件分支把能力
 * 缺席测成绿；CMake -DFLOWENGINE_REQUIRE_ZSTD=ON 可把缺失升为
 * configure 失败（CI 形态建议开启，合并时与 ⑰ 依赖契约对齐）。
 */
int mcap_reader_zstd_supported(void);

/**
 * 最近一次失败的点名原因（如压缩 chunk 的 compression 名）。
 * 无失败记录时返回空串；r 为 NULL 返回空串。指针归 reader 所有，
 * 下一次 next/seek/close 后失效。
 */
const char* mcap_reader_last_error(const McapReader* r);

/**
 * 跳到文件开头重新回放（清错误锁存与 last_error）。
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
