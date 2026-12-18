#ifndef BAG_H
#define BAG_H

/**
 * @file bag.h
 * @brief 消息录制与回放（Bag）
 *
 * 文件格式 v5（记录完整性契约，2026-12-18 ⑧ R2；小端 LE-only，
 * 大端主机 writer/reader 显式拒绝，不静默写出不可读文件）：
 *   [Header: magic("FLB_") 4B | version 4B | msg_count 8B | duration_us 8B |
 *            index_offset 8B | flags 4B | records_crc32 4B |
 *            header_crc32 4B | reserved 20B] — 64B
 *   [Records: type_id(4B)|schema_hash(4B)|schema_ver(1B)|endian(1B)|ts(8B)|
 *             topic_len(1B)|topic(N)|data_size(4B)|data(N)] × msg_count
 *   [Index: entry_count(8B) |
 *           entries[topic(64B)|count(8B)|first_off(8B)|last_off(8B)|
 *                   type_id(4B)|schema_hash(4B)|schema_ver(1B)] |
 *           crc32(4B)]
 *   records_crc32 = IEEE CRC-32 覆盖整个记录区 [64, index_offset)；
 *   header_crc32 覆盖 header 全 64B（该字段本身按 0 计）；
 *   索引 crc32 覆盖 entry_count+entries。任一不符 open 失败——payload
 *   翻字节、msg_count 伪造都挡在 open，不下发损坏数据。
 *   flags: BAG_FLAG_INCOMPLETE = 录制有丢失（dropped/写错误 salvage/
 *          索引溢出），文件只含已落盘前缀且可读，但不是完整录制；
 *          BAG_FLAG_INDEX_PARTIAL = 索引未覆盖全部记录（topic 超上限
 *          或同 topic 类型变更），索引清单不完整（get_topics 此时全
 *          扫描给精确计数，不拿残缺索引冒充完整清单）。
 *          无 INDEX_PARTIAL 时索引计数和必须等于 msg_count；
 *          INDEX_PARTIAL 时索引计数和 <= msg_count（差值由标记解释，
 *          类型冲突记录不计入索引计数）。
 *   威胁模型：CRC 只防损坏（截断/翻字节/写坏），不防伪造——能重算
 *   全部 CRC 的 crafted 文件必然通过，records_crc 不是防篡改签名。
 *   v5 open 同趟做记录解析+索引语义对账（计数/首尾偏移/逐条类型/
 *   header duration 与首末记录时间戳），crafted 文件的索引与记录区
 *   不一致也在 open 拒绝。非 INDEX_PARTIAL 时每条记录的 type/schema
 *   必须与索引一致；INDEX_PARTIAL 允许同 topic 类型冲突记录（flags
 *   显形、strict 拒绝），但首条仍须与索引一致。
 *
 * 兼容口径（reader 按 version 分发，写读一致）：
 *   v5 = 当前格式（上）。
 *   v4 = 索引含 schema_hash 且索引 CRC 真验，但记录区/header 无 CRC；
 *        索引计数和须等于 msg_count。完整性只到索引层（明说）。
 *   v3 = 旧 writer 实际写出的布局（record 含 schema_hash，但索引条目漏写
 *        schema_hash、CRC 写死 0）；reader 按实际布局解析（索引 schema_hash
 *        按 0，record 内 schema_hash 不受影响），旧文件可读回，无完整性保证。
 *   v2 = record 与索引均无 schema_hash，按 0 处理，无完整性保证。
 *   legacy = 前 4 字节 ≠ "FLB_" 的最旧格式；空文件/首记录不合规 open
 *        失败，无完整性保证。magic 损坏的 v2+ 文件落入 legacy 时靠首记录
 *        合理性校验拦截，不换身份蒙混。
 *   未知 version / 截断 / CRC 不符一律显式失败，不冒充正常 EOF。
 *   bag_reader_info 对 v5 返回已验证 header；对 v2-v4/legacy 全扫描
 *   实数，不把未验证 header 当事实报。
 *   完整性等级必须显形（bag_reader_integrity）：v5=full-crc、
 *   v4=index-crc-only、v2/v3/legacy=none。降级文件（改 version 字节）
 *   与可信录制在运行时可区分：info/check 打印等级、play 对非
 *   full-crc 或 INCOMPLETE 打 WARN，严格用途用 bag_reader_open_strict
 *   直接拒绝非 full-crc / 带 flags 的文件。
 *   v2-v4/legacy 的 open 只保证结构（v4 另验索引 CRC）；索引与记录
 *   区的语义一致性在 info/play/get_topics 全扫描时暴露。
 *
 * 录制：
 *   BagWriter* w = bag_writer_open("out.bag");
 *   bag_writer_attach(w, bus);       // 自动录制所有 topic
 *   bag_writer_close(w);
 *
 * 回放：
 *   BagReader* r = bag_reader_open("out.bag");
 *   bag_reader_play(r, bus, 1.0f);  // 1.0 = 实时速度
 *   bag_reader_close(r);
 */

#include "message_bus.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Writer ───────────────────────────────────────────── */

typedef struct BagWriter BagWriter;

/**
 * 打开 bag 文件准备录制
 * @param path  输出文件路径
 * @return 写入器指针，失败返回 NULL
 */
BagWriter* bag_writer_open(const char* path);

/**
 * 手动写入一条消息（用于自定义录制逻辑）。
 * topic 须非空且 <64 字节（无 NUL 截断不静默接受）；data_size 超上限
 * 计 dropped 并返回 ERR_OVERFLOW。close 进行中调用安全（返回 ERR_BUSY
 * 并计 dropped）；close 返回后指针失效，调用方须先停生产者再 close，
 * 不得 double-close / close 后 write。
 */
int bag_writer_write(BagWriter* w, const Message* msg);

/**
 * 订阅总线上的所有 topic，自动录制（非阻塞，启动后台录制线程）
 * @return 0 成功
 */
int bag_writer_attach(BagWriter* w, MessageBus* bus);

/** Writer 三计数：入队 / 已交 OS（fwrite+fflush 完整成功）/ 丢弃，互不冒充。
 *  written 不是耐久保证：崩溃/断电仍可能丢，耐久只在 close 返回 0
 *  （含 fsync 成功）后成立。占位 header 意味着崩溃未 close 的文件
 *  reader 拒绝打开、无 salvage——有意取舍：不把半成品冒充录制，
 *  事故复盘靠 close 的 salvage 前缀（写错误时仍写索引/header）。 */
typedef struct {
    uint64_t enqueued;     /**< 成功入 ring 的记录数 */
    uint64_t written;      /**< 字节已完整 fwrite 到文件的记录数 */
    uint64_t dropped;      /**< ring 满 / 超大 / 写错误后被拒的记录数 */
    uint64_t bytes_written;/**< 已交 OS 的完整记录字节数（不含 header/index/半条记录） */
    uint64_t index_overflow_records; /**< topic 超索引上限、未进索引的已落盘记录数 */
    uint64_t index_conflicts; /**< 同 topic 类型/schema 变更、索引只记首条的记录数 */
    int      write_error;  /**< 首个写错误码（0=无，负数见 error_codes.h） */
} BagWriterStats;

/** 查询 writer 当前三计数（close 前可调）。0 成功，负数错误。 */
int bag_writer_stats(BagWriter* w, BagWriterStats* stats);

/**
 * 停止录制并关闭文件。所有 fwrite/fflush/fsync/fclose 均查返回值。
 * @return 0 全部落盘且 fsync 成功；负数 = 有丢失（dropped>0/写错误/
 *         索引溢出/close 期写入）。负数时文件仍可能是可读的 salvage
 *         前缀（flags 带 BAG_FLAG_INCOMPLETE），但勿当完整录制用；
 *         调用方必须查返回值并报计数，不许无条件报 "saved"。
 */
int bag_writer_close(BagWriter* w);

/** 同 bag_writer_close，并把最终三计数写回 stats（可为 NULL）。 */
int bag_writer_close_with_stats(BagWriter* w, BagWriterStats* stats);

/* ── Reader ───────────────────────────────────────────── */

typedef struct BagReader BagReader;

typedef int (*BagReplayPublishFn)(const Message* msg, void* user_data);
typedef bool (*BagReplayShouldStopFn)(void* user_data);

typedef struct {
    /**
     * 目标总线；若非 NULL，则按本地 MessageBus 注入。
     * 与 publish_fn 二选一；两者都为 NULL 时仅打印消息。
     */
    MessageBus* bus;

    /**
     * 自定义发布回调（例如 IPC / transport 注入）。
     * 返回 0 表示继续；负数错误码会中止回放。
     */
    BagReplayPublishFn publish_fn;
    void* publish_user_data;

    /**
     * 回放速度倍数。
     *   1.0 = 实时
     *   2.0 = 2 倍速
     *   0.0 = 尽快回放（不 sleep）
     */
    double speed;

    /**
     * 仅回放匹配 topic（NULL / "" / "*" 表示全部）。
     * 当前为精确匹配，不支持通配符列表。
     */
    const char* topic_filter;

    /**
     * 相对 bag 起始时间的窗口偏移（微秒）。
     * 例如 start_offset_us=2e6 表示从 bag 开头 2 秒处开始。
     * end_offset_us=0 表示直到结尾。
     */
    uint64_t start_offset_us;
    uint64_t end_offset_us;

    /**
     * true = EOF 后从头继续，直到 should_stop 返回 true。
     * false = 播放一遍即结束。
     */
    bool loop;

    /**
     * true = 每条消息前把 clock_now_us() 逻辑时间推进到录制时间戳。
     * 仅对当前进程生效。
     */
    bool drive_sim_clock;

    /**
     * 可选停止条件。常用于响应 SIGINT / duration 截止 / 测试终止。
     * 返回 true 时，回放在下一安全点停止并返回已播放消息数。
     */
    BagReplayShouldStopFn should_stop;
    void* should_stop_user_data;
} BagReplayOptions;

/**
 * 打开 bag 文件准备回放
 */
BagReader* bag_reader_open(const char* path);

/** 完整性等级：文件自带校验覆盖到哪一层，运行时显形不靠猜 version。 */
typedef enum {
    BAG_INTEGRITY_NONE = 0,      /**< v2/v3/legacy：无 CRC，损坏不可检 */
    BAG_INTEGRITY_INDEX_CRC = 1, /**< v4：只有索引 CRC，记录区裸奔 */
    BAG_INTEGRITY_FULL_CRC = 2,  /**< v5：header+记录区+索引三 CRC 全验 */
} BagIntegrityLevel;

/** 等级名（"none"/"index-crc-only"/"full-crc"），info/check 打印用。 */
const char* bag_integrity_level_name(BagIntegrityLevel level);

/** 取完整性等级与 flags（任一输出可为 NULL）。0 成功，负数错误。 */
int bag_reader_integrity(BagReader* r, BagIntegrityLevel* level,
                         uint32_t* flags);

/**
 * 严格打开：只接受 full-crc 且 flags==0 的完整录制；降级/旧格式/
 * salvage 前缀（INCOMPLETE/INDEX_PARTIAL）一律拒绝返回 NULL。
 * 打开时把文件快照到匿名临时文件，验证与回放只读快照——源
 * 文件 open 后被改写不影响交付字节（代价多一份文件大小的
 * 临时磁盘；tmpfs 临时目录下占内存，空间不足显式失败不
 * 降级；尺寸 64 位，>2GB 录制不截断）。
 * 事故复盘/评估判定等不许拿残缺录制冒充完整证据的入口用这个。
 */
BagReader* bag_reader_open_strict(const char* path);

/**
 * 回放整个 bag 到 message_bus
 * @param bus    目标总线（若为 NULL 则仅打印消息）
 * @param speed  回放速度倍数（1.0 = 实时，0 = 尽快回放）
 * @return 回放的消息条数，-1 失败
 */
int bag_reader_play(BagReader* r, MessageBus* bus, float speed);

/**
 * 带过滤器的回放
 * @param bus          目标总线（若为 NULL 则仅打印消息）
 * @param speed        回放速度倍数（1.0 = 实时，0 = 尽快回放）
 * @param topic_filter 仅回放匹配的 topic（NULL 或 "*" 表示全部）
 * @param start_us     起始时间戳（0 表示从头）
 * @param end_us       结束时间戳（0 表示到末尾）
 * @return 回放的消息条数，-1 失败
 */
int bag_reader_play_filtered(BagReader* r, MessageBus* bus, float speed,
                             const char* topic_filter,
                             uint64_t start_us, uint64_t end_us);

/**
 * 高级回放接口。
 * - 相对时间窗口：start/end_offset_us 以 bag 起点为基准
 * - 可选 loop / stop 回调
 * - 可发布到本地总线或自定义注入回调（如 IPC）
 *
 * @param options      回放选项（不可为 NULL）
 * @param played_count 输出：实际播放消息条数（可为 NULL）
 * @return 0 成功；负数错误码见 error_codes.h
 */
int bag_reader_play_with_options(BagReader* r,
                                 const BagReplayOptions* options,
                                 uint64_t* played_count);

/**
 * 获取 bag 文件元数据（topic 列表、总时长、消息总数）
 * @param r          Reader 指针
 * @param msg_count  输出：消息总数（可为 NULL）
 * @param duration_us 输出：总时长（微秒，可为 NULL）
 * @return 0 成功，-1 失败
 */
int bag_reader_info(BagReader* r, uint64_t* msg_count, uint64_t* duration_us);

/**
 * 获取 bag 首尾时间戳（微秒）。
 * 空 bag 时 first_ts_us / last_ts_us 都返回 0。
 */
int bag_reader_get_time_bounds(BagReader* r,
                               uint64_t* first_ts_us,
                               uint64_t* last_ts_us);

/**
 * 获取 bag 文件中的 topic 列表及其消息计数。
 * @param topics    输出缓冲区（每个 topic 64 字节）
 * @param max_count 最多返回的 topic 数
 * @param counts    各 topic 的消息计数（可为 NULL）
 * @return 返回的 topic 数（<= max_count，超出截断），负数失败。
 *         INDEX_PARTIAL / 旧格式时全扫描给精确计数，不返回残缺索引
 *         清单；调用方要判完整性查 bag_reader_integrity 的 flags。
 */
int bag_reader_get_topics(BagReader* r, char topics[][64], int max_count,
                          uint64_t* counts);

/**
 * 获取指定 topic 的类型信息（仅 v2 格式有效）。
 * @param type_id     输出：FNV-1a 类型 ID（可为 NULL）
 * @param schema_ver  输出：schema 版本号（可为 NULL）
 * @return 0 成功，-1 未找到或不适用
 */
int bag_reader_get_type_info(BagReader* r, const char* topic,
                             uint32_t* type_id, uint8_t* schema_ver);

/** 同上，并输出索引中的 schema_hash（v2/v3 索引无此字段，按 0）。 */
int bag_reader_get_type_info_ex(BagReader* r, const char* topic,
                                uint32_t* type_id, uint32_t* schema_hash,
                                uint8_t* schema_ver);

/** 索引条目逐字段视图（往返断言 / 完整性核对用）。 */
typedef struct {
    char     topic[64];
    uint64_t count;
    uint64_t first_offset;
    uint64_t last_offset;
    uint32_t type_id;
    uint32_t schema_hash;
    uint8_t  schema_version;
} BagIndexInfo;

/** 按 topic 取索引条目。0 成功，负数 = 未找到/无索引。 */
int bag_reader_get_index_entry(BagReader* r, const char* topic,
                               BagIndexInfo* entry);

/** 文件 flags（v5 header；旧格式按 0）。 */
#define BAG_FLAG_INCOMPLETE    0x1u  /**< 录制有丢失，只含已落盘前缀 */
#define BAG_FLAG_INDEX_PARTIAL 0x2u  /**< 索引未覆盖全部记录，清单不完整 */

/** 取文件 flags。0 成功，负数错误。回放/复盘前应查 INCOMPLETE；
 *  play 入口已对 INCOMPLETE/非 full-crc 打 WARN，严格入口用
 *  bag_reader_open_strict 直接拒绝。 */
int bag_reader_flags(BagReader* r, uint32_t* flags);

/**
 * 关闭 bag 文件
 */
void bag_reader_close(BagReader* r);

#ifdef __cplusplus
}
#endif

#endif /* BAG_H */
