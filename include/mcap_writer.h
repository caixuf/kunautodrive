#pragma once
#include <stdint.h>
#include <stdarg.h>

typedef struct McapWriter McapWriter;

/** 创建 MCAP 文件并写 Header（标准 MCAP 格式：magic、u64 记录
 *  分帧、u32 字符串、map 字节长；close 写 DataEnd+summary+
 *  Statistics+SummaryOffset+Footer，双 CRC 真算；无 chunk）。
 *  profile: "x-json" 或 "ros2" 等 */
McapWriter* mcap_writer_open(const char* path, const char* profile);

/** 注册 channel，返回 channel_id（>=1），失败返回 0。
 *  schema_json: JSON Schema 字符串，Foxglove 用来自动推断消息结构。
 *  encoding 固定为 "json"，schema_name 用于标识消息类型。
 *  允许写消息后中途注册新 channel（标准 MCAP 形态）：自家 reader
 *  在 DataEnd 前动态登记，自产文件自家可读（含 strict 预验）。 */
uint16_t    mcap_writer_register_channel(McapWriter* w, const char* topic,
                                         const char* schema_name,
                                         const char* schema_json);

/** 写一条 JSON 消息。log_time_ns=0 用当前系统时间。 */
int         mcap_writer_write_msg(McapWriter* w, uint16_t channel_id,
                                  uint64_t log_time_ns,
                                  const char* json_data, uint32_t json_len);

/** printf 风格便捷写入 */
int         mcap_writer_write_json(McapWriter* w, uint16_t channel_id,
                                   uint64_t log_time_ns,
                                   const char* fmt, ...);

/** 关闭文件：写 DataEnd（data_section_crc）、summary 区
 *  （Schema/Channel 复制+Statistics）、SummaryOffset、Footer
 *  （summary_crc 真算）和 trailing magic。任一写失败（含此前
 *  register/write 锁存的失败）返回 -1，文件不可信。 */
int         mcap_writer_close(McapWriter** pw);

/* ── 全局单例 ────────────────────────────────────────────── */
McapWriter* mcap_writer_global(void);
void        mcap_writer_set_global(McapWriter* w);
