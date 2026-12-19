/**
 * nmea_parser.h — NMEA 0183 GPS 报文解析器（真实传感器格式接入）
 *
 * 解析真实 GNSS 接收机通过串口/UDP 输出的标准 NMEA 0183 语句，
 * 将其转换为 FlowEngine 内部的 `GpsData` 消息。
 *
 * 支持的语句类型（兼容 GP/GN/GL/GA/BD 等 talker id）：
 *   - $--GGA : 定位质量、经纬度、海拔、卫星数、HDOP
 *   - $--RMC : 推荐最小定位信息（经纬度、地速、航向、日期时间、有效性）
 *
 * 典型用法（逐行喂入串口读到的每一行）：
 *   NmeaParser p;
 *   nmea_parser_init(&p);
 *   GpsData gps;
 *   if (nmea_parse_line(&p, "$GPRMC,...*3F", &gps) == NMEA_OK) {
 *       // gps 为累积快照：失效字段以 NaN 显形（timestamp_us=0），
 *       // 消费前须逐字段判有限/非零，不可整帧当全有效
 *   }
 *
 * 说明：
 *   - 校验和（*HH）必填且须在句尾，缺失/不匹配返回 NMEA_ERR_CHECKSUM；
 *     超长行、字段非法、数值量程外整帧拒绝且不污染累积状态。
 *   - GGA 与 RMC 字段互补：解析器内部维护累积状态，
 *     每成功解析一条会把已知字段合并进输出，避免单条语句字段缺失。
 *   - 字段级新鲜度：speed/heading/accuracy/timestamp 各有 validity
 *     （has_speed/has_heading/has_accuracy/has_gnss_time）。本句型
 *     字段为空立即失效；异句型未刷新超过 3 条已接受语句（GGA/RMC
 *     计数）过期失效。失效字段在 GpsData 里以 NaN 显形（timestamp
 *     为 0），不拿旧值冒充当前测量——GpsData 线上无 validity 字段，
 *     消费方须按 NaN/0 判无效（fusion 速度门与 EKF 入口门均拒绝
 *     非有限值）。NO_FIX 清除全部 validity 与坐标。
 *   - timestamp 的日期分量同样有新鲜度：GGA 只复用 3 条已接受
 *     语句内 RMC 刷新的日期；RMC 停发后日期过期、或 GGA 时分秒
 *     跨午夜使组装时间戳回退时，timestamp 失效为 0（不拿旧日期
 *     拼出回退近一天的时间戳），等下一条 RMC 刷新日期恢复。
 *   - 时间戳纪元门：小回退（<=5s，乱序/抖动）只失效当帧、
 *     保留缓存日期，下一帧前进即恢复；大幅回退或大幅前跳
 *     （>300s）不立即发布、不抬高水位——单帧大幅未来日期
 *     不得毒化后续正确帧（<=300s 前跳单帧照常发布并抬高
 *     水位，正确帧须经下述重锚恢复）。连续 3 条一致的 RMC
 *     证明新纪元（接收机时钟重置/回放 seek/首帧日期错误）
 *     后重锚高水位并发布，ts_reanchors 计数显形；一致指
 *     相邻候选步长 <=300s（超步长重启计数为 1，同秒重复
 *     不推进），且候选须在 3 条已接受语句内刷新（句序过期
 *     重启），NO_FIX/坏帧/无时间 RMC 清除候选（不支持的
 *     句型如 GSA/GSV 交织不参与也不清除）。GGA 不参与纪元
 *     确认：候选待确认期间 GGA 时间戳失效（候选纪元内或
 *     旧纪元均不发布、不清除候选；句序过期后下一条候选
 *     RMC 重启计数，GGA 日期缓存同窗过期不续命）；
 *     大幅偏差被拒的 RMC/GGA 帧计 ts_rollbacks（候选纪元
 *     内的 GGA 不计）。
 *   - 数值字段只认十进制数字串（无空白/加号/十六进制/科学计数）；
 *     RMC mode='N' 或 nav status='V' 按 NO_FIX；闰秒 ss=60 拒绝
 *     （该秒帧丢弃，下一帧恢复）。
 *   - 经纬度按 NMEA ddmm.mmmm / dddmm.mmmm 格式转换为十进制度，
 *     并根据 N/S、E/W 象限取正负号。
 *   - RMC 地速单位为节(knots)，转换为 m/s（1 knot = 0.514444 m/s）。
 */

#ifndef NMEA_PARSER_H
#define NMEA_PARSER_H

/* GpsData 来自代码生成头 adas_msgs_gen.h（单一真实来源，由 msg/adas_msgs.msg 生成）。
 * 调用方必须先 #include "adas_msgs_gen.h"（或具体到 GpsData.h），
 * 此头文件本身不重复定义 GpsData 以避免与生成头漂移。 */
#include "adas_msgs_gen.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 返回码 ──────────────────────────────────────────────────── */
typedef enum {
    NMEA_OK            = 0,   /**< 成功解析并更新了 out */
    NMEA_ERR_ARG       = -1,  /**< 参数非法（NULL 等） */
    NMEA_ERR_FORMAT    = -2,  /**< 非 NMEA 语句（缺少 '$'）或字段不足 */
    NMEA_ERR_CHECKSUM  = -3,  /**< 校验和不匹配 */
    NMEA_ERR_UNSUPPORTED = -4,/**< 语句类型不支持（非 GGA/RMC） */
    NMEA_ERR_NO_FIX    = -5,  /**< 语句有效但当前无定位（未更新坐标） */
} NmeaStatus;

/* ── 解析器状态（累积 GGA/RMC 字段）─────────────────────────── */
typedef struct {
    GpsData  last;            /**< 最近一次合并后的 GPS 数据 */
    bool     has_position;    /**< 经纬度当前有效（NO_FIX 后清除） */
    bool     has_velocity;    /**< has_speed || has_heading（派生） */
    uint32_t sentences_ok;    /**< 成功解析的语句计数 */
    uint32_t sentences_bad;   /**< 解析失败（校验/格式）的语句计数 */
    char     last_date[7];    /**< 最近一次 RMC 日期 "ddmmyy\0"，供 GGA 复用 */
    bool     has_gnss_time;   /**< timestamp_us 当前有效（未过期/未清空） */
    /* 字段级 validity 与句序新鲜度（尾部追加，仓外调用方须重编） */
    bool     has_speed;       /**< speed_mps 当前有效 */
    bool     has_heading;     /**< heading_deg 当前有效 */
    bool     has_accuracy;    /**< accuracy_m 当前有效 */
    uint32_t ok_seq;          /**< 已接受 GGA/RMC 语句序号 */
    uint32_t speed_seq;       /**< speed 最近刷新时的 ok_seq */
    uint32_t heading_seq;     /**< heading 最近刷新时的 ok_seq */
    uint32_t accuracy_seq;    /**< accuracy 最近刷新时的 ok_seq */
    uint32_t timestamp_seq;   /**< timestamp 最近刷新时的 ok_seq */
    uint32_t date_seq;        /**< last_date 最近刷新时的 ok_seq */
    uint64_t ts_high_water;   /**< 已发布 timestamp 最大值（防回退） */
    /* 纪元门状态（尾部追加，仓外调用方须重编） */
    uint64_t ts_candidate;    /**< 待确认新纪元的最近 RMC 时间戳 */
    uint32_t ts_candidate_count; /**< 连续一致候选 RMC 条数 */
    uint32_t ts_reanchors;    /**< 纪元重锚次数（诊断显形） */
    uint32_t ts_rollbacks;    /**< 大幅回退/前跳被拒帧数（诊断） */
    uint32_t ts_candidate_seq; /**< 候选最近刷新时的 ok_seq（句序过期） */
} NmeaParser;

/* ── API ─────────────────────────────────────────────────────── */

/** 初始化解析器（清零状态） */
void nmea_parser_init(NmeaParser* p);

/**
 * 将 NMEA UTC 时间 + 日期转换为 UNIX epoch 微秒。
 * @param time_field NMEA 时间字段 "hhmmss.ss"（如 "123519.000"）
 * @param date_field NMEA 日期字段 "ddmmyy"（如 "230394" = 1994-03-23）
 * @return 微秒级 epoch（UTC）；任一字段非法返回 0
 */
uint64_t nmea_utc_to_epoch_us(const char* time_field, const char* date_field);

/**
 * 计算 NMEA 语句的校验和（'$' 与 '*' 之间所有字符的 XOR）。
 * @param sentence 完整语句（可含或不含前导 '$' 与尾部 *HH）
 * @return 8-bit 校验和
 */
uint8_t nmea_checksum(const char* sentence);

/**
 * 解析单条 NMEA 语句并把结果合并进解析器状态与 out。
 * @param p    解析器（维护累积状态）
 * @param line 单条语句（允许含尾部 CR/LF）
 * @param out  输出：成功时填充为当前累积的 GpsData（可为 NULL）
 * @return NmeaStatus
 */
int nmea_parse_line(NmeaParser* p, const char* line, GpsData* out);

/** 返回当前累积的 GPS 数据快照（未解析成功过则坐标/速度/航向/
 *  精度为 NaN、timestamp_us=0，与字段失效哨兵同形）。 */
const GpsData* nmea_parser_last(const NmeaParser* p);

#ifdef __cplusplus
}
#endif

#endif /* NMEA_PARSER_H */
