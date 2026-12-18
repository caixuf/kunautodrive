/**
 * nmea_parser.c — NMEA 0183 GPS 报文解析器实现
 *
 * 见 nmea_parser.h。纯 C，无外部依赖。
 *
 * 失败语义（2026-12-18 ⑮解析器第一刀）：
 *   - 校验和 *HH 必填且须在句尾：旧实现无校验和照常接受，
 *     超长行截断到 127 字符后校验和被切掉也照常解析前缀；
 *   - 超长行/字段数超限/非打印字符显式 FORMAT，不截断冒充；
 *   - 数值字段全串严格解析+量程（旧 atof/atoi：垃圾/负速度/
 *     1e308 航向照常进 GpsData，象限垃圾默认北/东）；
 *   - 纬度 ≤90、经度 ≤180 分开验（旧统一 180，纬度 120 合法）；
 *   - 整帧事务性：任一在场字段非法整帧拒绝且不污染累积状态
 *     （旧坐标坏但速度好仍更新速度并报 OK）；
 *   - 日期按真实日历验（旧 2 月 31 日照常换算 epoch）。
 *
 * 失败语义续（2026-12-18 ⑮收口轮，两席 8.9/8.6 一般项）：
 *   - 字段级新鲜度：累积状态旧实现无 validity/年龄，RMC 速度
 *     字段为空保留上一帧速度以 OK 发布、RMC 停发 GGA 续发时
 *     速度永久冻结冒充当前值。现空字段立即失效、异句型超过
 *     3 条已接受语句未刷新过期，失效字段 NaN 显形（timestamp 0）；
 *   - NO_FIX 先验在场字段：旧 fix=0/status=V 短路在校验之前，
 *     坐标/时间全垃圾也计 sentences_ok；现垃圾帧 FORMAT 计 bad，
 *     合法 NO_FIX 清除全部 validity（旧 has_position 不清）；
 *   - 数值全串严格收紧为十进制数字串：旧 strtod 放行十六进制
 *     浮点 0x1p4、科学计数、前导空白/加号；HDOP 量程对齐
 *     宣称 (0,100]（旧 [0,100]，HDOP=0 照常 OK 且 accuracy 陈旧）；
 *   - 尾部语义字段校验：GGA 海拔/geoid/单位/DGPS、RMC 磁偏角/
 *     mode/nav status，字段数超标准上限拒绝（旧任意垃圾尾字段 OK，
 *     mode='N' 数据无效照常发布）。
 *
 * 失败语义续（2026-12-18 ⑮下一轮，两席 8.9/8.9 一般项）：
 *   - timestamp 日期分量新鲜度：旧 last_date 无年龄永不过期，
 *     GGA 每帧用旧日期组时间戳并刷新 validity，RMC 停发后
 *     日期冻结、跨午夜回退近一天且 has_gnss_time 恒真。现
 *     日期与其它字段同享 3 条句序过期，组装候选小于已发布
 *     最大值（回退）即失效并弃缓存日期，等 RMC 刷新恢复。
 *
 * 失败语义续（2026-12-18 ⑮下一轮，两席 8.9/8.8 一般项）：
 *   - ts_high_water 无纪元恢复：一帧校验和合法的未来日期
 *     RMC 把高水位毒化到未来，正确帧此后全失效、除重 init
 *     无恢复；且小回退（乱序 1s）弃缓存日期打死后续 GGA。
 *     现纪元门分级：小回退只失效当帧保留日期；大幅回退/
 *     前跳单帧不发布不抬高水位，连续 3 条单调一致 RMC
 *     确认新纪元后重锚并计数显形。
 *
 * 失败语义续（2026-12-18 ⑮下一轮，两席 8.9/8.9 一般项）：
 *   - 纪元候选只验严格单调：+301s/+10 年/+20 年三帧互不
 *     一致也能攒满确认重锚，且候选不被 NO_FIX/坏帧隔断、
 *     无句序过期。现候选步长帽 300s（超步长重启计数）、
 *     3 条已接受语句内须刷新、NO_FIX/坏帧/无时间 RMC 清
 *     候选；候选待确认期间 GGA 不发布旧纪元组装时间戳
 *     （真纪元切换时旧日期 GGA 每帧清候选、永不重锚），
 *     候选纪元内 GGA 不计 ts_rollbacks。
 */

#include "nmea_parser.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NMEA_MAX_LINE   128
#define NMEA_MAX_FIELDS  32

#define KNOTS_TO_MPS     0.514444
#define HDOP_TO_METERS   5.0
#define NMEA_SPEED_KN_MAX 600.0   /* ~308 m/s，超音速以下全覆盖 */
#define NMEA_HDOP_MAX     100.0

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint8_t nmea_checksum(const char* sentence) {
    if (!sentence) return 0;
    const char* p = sentence;
    if (*p == '$' || *p == '!') p++;
    uint8_t cs = 0;
    for (; *p && *p != '*'; ++p) cs ^= (uint8_t)(*p);
    return cs;
}

/* 十进制数字串严格数值：-?digits(.digits)? 全串。
 * strtod/strtol 本身放行前导空白、加号、十六进制浮点（0x1p4）、
 * 科学计数（1e2）——真实接收机不产生这些形态，严格口径先做
 * 字符集门再转换。空串返回 false（调用方决定空字段是否允许）。 */
static bool decimal_syntax(const char* field, bool allow_frac) {
    const char* c = field;
    if (*c == '-') c++;
    if (*c < '0' || *c > '9') return false;
    while (*c >= '0' && *c <= '9') c++;
    if (*c == '.') {
        if (!allow_frac) return false;
        c++;
        if (*c < '0' || *c > '9') return false;
        while (*c >= '0' && *c <= '9') c++;
    }
    return *c == '\0';
}

static bool parse_num(const char* field, double lo, double hi, double* out) {
    if (!field || !*field || !decimal_syntax(field, true)) return false;
    double v = strtod(field, NULL);
    if (!isfinite(v) || v < lo || v > hi) return false;
    *out = v;
    return true;
}

static bool parse_int(const char* field, long lo, long hi, long* out) {
    if (!field || !*field || !decimal_syntax(field, false)) return false;
    if (strlen(field) > 10) return false;  /* 防 strtol 溢出饱和 */
    long v = strtol(field, NULL, 10);
    if (v < lo || v > hi) return false;
    *out = v;
    return true;
}

/* 可选数值字段：空 = 缺席（present=false，合法）；
 * 在场必须严格十进制且落量程。 */
static bool parse_opt_num(const char* field, double lo, double hi,
                          bool* present, double* out) {
    *present = field && field[0] != '\0';
    if (!*present) return true;
    return parse_num(field, lo, hi, out);
}

static bool parse_opt_int(const char* field, long lo, long hi,
                          bool* present, long* out) {
    *present = field && field[0] != '\0';
    if (!*present) return true;
    return parse_int(field, lo, hi, out);
}

/* ddmm.mmmm（纬，整数部恰 4 位）/ dddmm.mmmm（经，恰 5 位） */
static bool nmea_coord_to_deg(const char* field, const char* quad_field,
                              bool is_lat, double* out_deg) {
    if (!field || !*field || !quad_field || !out_deg) return false;
    if (quad_field[0] == '\0' || quad_field[1] != '\0') return false;
    char quad = quad_field[0];
    bool neg;
    if (is_lat) {
        if (quad == 'N' || quad == 'n') neg = false;
        else if (quad == 'S' || quad == 's') neg = true;
        else return false;
    } else {
        if (quad == 'E' || quad == 'e') neg = false;
        else if (quad == 'W' || quad == 'w') neg = true;
        else return false;
    }
    int dots = 0;
    for (const char* c = field; *c; ++c) {
        if (*c == '.') { if (++dots > 1) return false; }
        else if (*c < '0' || *c > '9') return false;
    }
    const char* dot = strchr(field, '.');
    size_t int_len = dot ? (size_t)(dot - field) : strlen(field);
    if (int_len != (is_lat ? 4u : 5u)) return false;
    if (dot && dot[1] == '\0') return false;
    size_t deg_len = int_len - 2;
    char deg_buf[8];
    memcpy(deg_buf, field, deg_len);
    deg_buf[deg_len] = '\0';
    double deg = atof(deg_buf);
    double minutes = atof(field + deg_len);
    double limit = is_lat ? 90.0 : 180.0;
    if (minutes >= 60.0 || deg > limit) return false;
    if (deg == limit && minutes != 0.0) return false;
    double val = deg + minutes / 60.0;
    *out_deg = neg ? -val : val;
    return true;
}

/* 原地分割；字段超限返回 -1（旧静默截断丢尾字段） */
static int nmea_split(char* buf, char* fields[], int max_fields) {
    int n = 0;
    fields[n++] = buf;
    for (char* p = buf; *p; ++p) {
        if (*p == ',') {
            *p = '\0';
            if (n >= max_fields) return -1;
            fields[n++] = p + 1;
        }
    }
    return n;
}

/* validity -> 输出哨兵同步：失效字段 NaN 显形（timestamp 0），
 * 不拿旧值/0 冒充当前测量。has_velocity 为派生标志。 */
static void nmea_sync_validity(NmeaParser* p) {
    if (!p->has_position) {
        p->last.latitude = NAN;
        p->last.longitude = NAN;
    }
    if (!p->has_speed) p->last.speed_mps = NAN;
    if (!p->has_heading) p->last.heading_deg = NAN;
    if (!p->has_accuracy) p->last.accuracy_m = NAN;
    if (!p->has_gnss_time) p->last.timestamp_us = 0;
    p->has_velocity = p->has_speed || p->has_heading;
}

void nmea_parser_init(NmeaParser* p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
    nmea_sync_validity(p);
}

const GpsData* nmea_parser_last(const NmeaParser* p) {
    return p ? &p->last : NULL;
}

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

uint64_t nmea_utc_to_epoch_us(const char* time_field, const char* date_field) {
    if (!time_field || !date_field) return 0;
    /* 时间 "hhmmss" 或 "hhmmss.ffffff"（亚秒 1-6 位），全串严格 */
    size_t tlen = strlen(time_field);
    if (tlen != 6 && (tlen < 8 || tlen > 13 || time_field[6] != '.'))
        return 0;
    for (size_t i = 0; i < tlen; i++) {
        if (i == 6) continue;
        if (time_field[i] < '0' || time_field[i] > '9') return 0;
    }
    unsigned hh = (unsigned)(time_field[0]-'0')*10 + (unsigned)(time_field[1]-'0');
    unsigned mm = (unsigned)(time_field[2]-'0')*10 + (unsigned)(time_field[3]-'0');
    unsigned ss = (unsigned)(time_field[4]-'0')*10 + (unsigned)(time_field[5]-'0');
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    uint32_t frac_us = 0;
    if (tlen > 6) {
        uint32_t scale = 100000;
        for (size_t i = 7; i < tlen; i++) {
            frac_us += (uint32_t)(time_field[i] - '0') * scale;
            scale /= 10;
        }
    }
    /* 日期 "ddmmyy" 恰 6 位 + 真实日历 */
    if (strlen(date_field) != 6) return 0;
    for (int i = 0; i < 6; i++)
        if (date_field[i] < '0' || date_field[i] > '9') return 0;
    unsigned dd = (unsigned)(date_field[0]-'0')*10 + (unsigned)(date_field[1]-'0');
    unsigned mo = (unsigned)(date_field[2]-'0')*10 + (unsigned)(date_field[3]-'0');
    unsigned yy = (unsigned)(date_field[4]-'0')*10 + (unsigned)(date_field[5]-'0');
    int year = (yy >= 80) ? (int)(1900 + yy) : (int)(2000 + yy);
    if (mo < 1 || mo > 12 || dd < 1) return 0;
    static const unsigned mdays[12] =
        {31,28,31,30,31,30,31,31,30,31,30,31};
    unsigned dmax = mdays[mo - 1];
    if (mo == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        dmax = 29;
    if (dd > dmax) return 0;

    int64_t days = days_from_civil(year, mo, dd);
    int64_t epoch_us = days * 86400LL * 1000000LL
                     + (int64_t)hh * 3600LL * 1000000LL
                     + (int64_t)mm * 60LL * 1000000LL
                     + (int64_t)ss * 1000000LL
                     + (int64_t)frac_us;
    if (epoch_us <= 0) return 0;
    return (uint64_t)epoch_us;
}

/* 异句型字段最大年龄（已接受 GGA/RMC 语句数）：GGA/RMC 交替
 * 1Hz 时对方字段年龄恒 1；一方停发后约 3 条语句过期失效，
 * 不永久冻结冒充当前值。本句型字段为空则立即失效（不等过期）。 */
#define NMEA_FIELD_MAX_AGE 3u

static void nmea_expire_stale(NmeaParser* p) {
    if (p->has_speed && p->ok_seq - p->speed_seq > NMEA_FIELD_MAX_AGE)
        p->has_speed = false;
    if (p->has_heading && p->ok_seq - p->heading_seq > NMEA_FIELD_MAX_AGE)
        p->has_heading = false;
    if (p->has_accuracy && p->ok_seq - p->accuracy_seq > NMEA_FIELD_MAX_AGE)
        p->has_accuracy = false;
    if (p->has_gnss_time &&
        p->ok_seq - p->timestamp_seq > NMEA_FIELD_MAX_AGE)
        p->has_gnss_time = false;
    nmea_sync_validity(p);
}

/* 时间戳纪元门阈值：小回退容忍乱序/抖动；大幅前跳/回退
 * 视为纪元候选，须连续一致 RMC 确认才重锚。一致 = 相邻
 * 候选步长 <=300s（旧只验严格单调，+301s/+10 年/+20 年
 * 三帧互不一致也能重锚）且候选在 3 条已接受语句内刷新
 * （句序过期重启，与字段新鲜度同口径）；NO_FIX/坏帧/无
 * 时间 RMC 清候选（见 nmea_parse_line 包装层），不支持的
 * 句型交织不参与也不清除。<=300s 前跳单帧照常发布抬高
 * 水位，属暂停恢复容忍取舍，正确帧经重锚恢复。 */
#define NMEA_TS_SMALL_ROLLBACK_US  5000000ULL    /* 5s */
#define NMEA_TS_FORWARD_JUMP_US    300000000ULL  /* 300s */
#define NMEA_TS_CANDIDATE_MAX_STEP_US NMEA_TS_FORWARD_JUMP_US
#define NMEA_TS_EPOCH_CONFIRM      3u

static void nmea_ts_candidate_clear(NmeaParser* p) {
    p->ts_candidate_count = 0;
}

/* 纪元门：返回可发布时间戳（0=本帧失效）。
 * is_rmc 时 *cache_date 指示调用方是否缓存本帧日期：
 * 回退候选缓存（GGA 组装同纪元、失效但不弃日期），前跳
 * 候选不缓存（毒化日期不得经 GGA 组装绕过纪元门）。
 * GGA 不参与纪元确认：候选待确认且未句序过期时 GGA 时间
 * 戳一律失效且不清除候选——候选纪元内 GGA 是预期交织
 * （不计 ts_rollbacks），旧纪元 GGA 若照常发布并清候选，
 * 真纪元切换（RMC 日期变、GGA 仍拼旧日期）将永不重锚
 * 且持续发布旧日期时间戳。无候选时 GGA 大幅偏差失效并
 * 弃可疑缓存日期。RMC 可发布帧清候选：当前纪元仍在产
 * 出可发布帧时，候选纪元被证伪。 */
static uint64_t nmea_ts_gate(NmeaParser* p, uint64_t ts, bool is_rmc,
                             bool* cache_date) {
    *cache_date = false;
    if (ts == 0) return 0;
    uint64_t high = p->ts_high_water;
    uint32_t cur_seq = p->ok_seq + 1;  /* 本帧接受后的 ok_seq */
    bool candidate_pending = p->ts_candidate_count > 0;
    if (candidate_pending &&
        cur_seq - p->ts_candidate_seq > NMEA_FIELD_MAX_AGE) {
        /* 句序过期：候选不再连续，RMC 候选从本帧重启
         * 计数（下方 count==0 路径）；GGA 日期缓存同窗
         * 过期，组装不出时间戳也不会续命 */
        nmea_ts_candidate_clear(p);
        candidate_pending = false;
    }
    if (!is_rmc && candidate_pending) {
        bool in_candidate_epoch =
            ts + NMEA_TS_SMALL_ROLLBACK_US >= p->ts_candidate &&
            ts <= p->ts_candidate + NMEA_TS_CANDIDATE_MAX_STEP_US;
        if (in_candidate_epoch) return 0;  /* 预期交织，不计数 */
        bool large_deviation =
            (ts > high && ts - high > NMEA_TS_FORWARD_JUMP_US) ||
            (ts < high && high - ts > NMEA_TS_SMALL_ROLLBACK_US);
        if (large_deviation) {
            /* 与两纪元都不一致：计数、弃日期、清候选 */
            if (p->ts_rollbacks < UINT32_MAX) p->ts_rollbacks++;
            p->last_date[0] = '\0';
            nmea_ts_candidate_clear(p);
        }
        /* 旧纪元可发布形态：失效但保留候选等 RMC 裁决 */
        return 0;
    }
    if (high == 0 ||
        (ts >= high && ts - high <= NMEA_TS_FORWARD_JUMP_US)) {
        nmea_ts_candidate_clear(p);
        *cache_date = true;
        return ts;
    }
    if (ts < high && high - ts <= NMEA_TS_SMALL_ROLLBACK_US) {
        /* 乱序小回退：只失效当帧，保留缓存日期等下一帧前进 */
        nmea_ts_candidate_clear(p);
        *cache_date = true;
        return 0;
    }
    /* 大幅回退或前跳 */
    if (p->ts_rollbacks < UINT32_MAX) p->ts_rollbacks++;
    if (!is_rmc) {
        p->last_date[0] = '\0';
        return 0;
    }
    if (candidate_pending && ts > p->ts_candidate &&
        ts - p->ts_candidate <= NMEA_TS_CANDIDATE_MAX_STEP_US) {
        p->ts_candidate_count++;
    } else if (candidate_pending && ts == p->ts_candidate) {
        /* 同秒重复帧不推进确认计数，但刷新句序年龄 */
    } else {
        /* 新候选、步长超帽或与候选不一致：重启计数为 1 */
        p->ts_candidate_count = 1;
    }
    p->ts_candidate = ts;
    p->ts_candidate_seq = cur_seq;
    if (p->ts_candidate_count >= NMEA_TS_EPOCH_CONFIRM) {
        nmea_ts_candidate_clear(p);
        if (p->ts_reanchors < UINT32_MAX) p->ts_reanchors++;
        *cache_date = true;
        return ts;  /* 重锚：调用方把高水位改到新纪元 */
    }
    *cache_date = ts < high;
    return 0;
}

/* NO_FIX：清除全部 validity 与坐标（旧 has_position/last 保留，
 * 靠消费方不发布 NO_FIX 兜底，状态机本身不自洽）。 */
static int nmea_no_fix(NmeaParser* p) {
    p->has_position = false;
    p->has_speed = false;
    p->has_heading = false;
    p->has_accuracy = false;
    p->has_gnss_time = false;
    nmea_sync_validity(p);
    p->ok_seq++;        /* 已接受语句：推进句序年龄（含日期缓存） */
    p->sentences_ok++;  /* 合法语句计 ok；字段垃圾在调用前已计 bad */
    return NMEA_ERR_NO_FIX;
}

static bool time_syntax_ok(const char* field) {
    return nmea_utc_to_epoch_us(field, "010100") != 0;
}

static bool date_syntax_ok(const char* field) {
    return nmea_utc_to_epoch_us("000000", field) != 0;
}

/* 坐标对可选校验（NO_FIX 帧）：两字段全空合法；任一在场则
 * 必须成对且坐标合法。present 表示坐标对在场。 */
static bool coord_pair_opt(const char* coord, const char* quad, bool is_lat,
                           bool* present, double* out) {
    *present = coord[0] != '\0' || quad[0] != '\0';
    if (!*present) return true;
    return nmea_coord_to_deg(coord, quad, is_lat, out);
}

static int nmea_parse_line_inner(NmeaParser* p, const char* line,
                                 GpsData* out) {
    if (!p || !line) return NMEA_ERR_ARG;

    /* 整行拷贝：超长显式拒绝（旧截断前缀冒充完整句）；
     * 仅允许句尾 CR/LF，其余控制字符拒绝。 */
    char buf[NMEA_MAX_LINE];
    size_t len = 0;
    for (const char* s = line; *s; ++s) {
        if (*s == '\r' || *s == '\n') {
            for (const char* t = s; *t; ++t)
                if (*t != '\r' && *t != '\n') {
                    p->sentences_bad++;
                    return NMEA_ERR_FORMAT;
                }
            break;
        }
        if ((unsigned char)*s < 0x20 || (unsigned char)*s > 0x7e) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (len >= sizeof(buf) - 1) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        buf[len++] = *s;
    }
    buf[len] = '\0';

    if (len < 6 || (buf[0] != '$' && buf[0] != '!')) {
        p->sentences_bad++;
        return NMEA_ERR_FORMAT;
    }

    /* 校验和必填且恰在句尾 *HH */
    char* star = strchr(buf, '*');
    if (!star || star != buf + len - 3) {
        p->sentences_bad++;
        return NMEA_ERR_CHECKSUM;
    }
    int hi = hex_val(star[1]);
    int lo = hex_val(star[2]);
    if (hi < 0 || lo < 0 ||
        (uint8_t)((hi << 4) | lo) != nmea_checksum(buf)) {
        p->sentences_bad++;
        return NMEA_ERR_CHECKSUM;
    }
    *star = '\0';

    char* fields[NMEA_MAX_FIELDS];
    int nf = nmea_split(buf, fields, NMEA_MAX_FIELDS);
    if (nf < 1) {
        p->sentences_bad++;
        return NMEA_ERR_FORMAT;
    }

    /* 消息 id 恰 5 字符 talker+type */
    const char* id = fields[0] + 1;
    if (strlen(id) != 5) {
        p->sentences_bad++;
        return NMEA_ERR_FORMAT;
    }
    for (int i = 0; i < 5; i++) {
        char c = id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
    }
    bool is_gga = strncmp(id + 2, "GGA", 3) == 0;
    bool is_rmc = strncmp(id + 2, "RMC", 3) == 0;
    if (!is_gga && !is_rmc) return NMEA_ERR_UNSUPPORTED;

    /* 事务性：先全解析到局部（含 NO_FIX 帧的在场字段），
     * 任一在场字段非法整帧拒绝计 bad，累积状态原样保留。 */
    if (is_gga) {
        /* 0=id 1=utc 2=lat 3=NS 4=lon 5=EW 6=fix 7=nsat 8=hdop
         * 9=alt 10=alt_unit 11=geoid 12=geoid_unit 13=dgps_age
         * 14=station_id（标准上限 15 字段） */
        if (nf < 10 || nf > 15) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        long fix;
        if (!parse_int(fields[6], 0, 9, &fix)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (fields[1][0] != '\0' && !time_syntax_ok(fields[1])) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        double lat = 0.0, lon = 0.0;
        bool has_lat, has_lon;
        if (!coord_pair_opt(fields[2], fields[3], true, &has_lat, &lat) ||
            !coord_pair_opt(fields[4], fields[5], false, &has_lon, &lon)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        bool has_nsat, has_hdop;
        long nsat;
        double hdop = 0.0;
        if (!parse_opt_int(fields[7], 0, 999, &has_nsat, &nsat)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        /* HDOP (0,100]：0 不是合法精度（旧 [0,100] 照常 OK） */
        has_hdop = fields[8][0] != '\0';
        if (has_hdop &&
            (!parse_num(fields[8], 0.0, NMEA_HDOP_MAX, &hdop) ||
             hdop <= 0.0)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        /* 尾部字段在场即验（旧海拔/geoid 垃圾照常 OK） */
        bool has_alt, has_geoid, has_dgps;
        double alt, geoid, dgps_age;
        if (nf > 9 &&
            !parse_opt_num(fields[9], -1000.0, 20000.0, &has_alt, &alt)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (nf > 10 && fields[10][0] != '\0' &&
            strcmp(fields[10], "M") != 0) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (nf > 11 &&
            !parse_opt_num(fields[11], -200.0, 200.0, &has_geoid, &geoid)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (nf > 12 && fields[12][0] != '\0' &&
            strcmp(fields[12], "M") != 0) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (nf > 13 &&
            !parse_opt_num(fields[13], 0.0, 86400.0, &has_dgps, &dgps_age)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (nf > 14 && fields[14][0] != '\0') {
            long station;
            if (strlen(fields[14]) > 4 ||
                !parse_int(fields[14], 0, 9999, &station)) {
                p->sentences_bad++;
                return NMEA_ERR_FORMAT;
            }
        }
        (void)has_nsat; (void)nsat;
        if (fix == 0) return nmea_no_fix(p);
        if (!has_lat || !has_lon) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        uint64_t ts = 0;
        if (fields[1][0] != '\0' && p->last_date[0] != '\0' &&
            (p->ok_seq + 1) - p->date_seq <= NMEA_FIELD_MAX_AGE) {
            ts = nmea_utc_to_epoch_us(fields[1], p->last_date);
            if (ts == 0) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
            /* 纪元门：跨午夜大幅回退失效并弃旧日期；乱序小
             * 回退只失效当帧保留日期，下一帧前进即恢复 */
            bool cache_date;
            ts = nmea_ts_gate(p, ts, false, &cache_date);
        }
        /* 日期过期（RMC 停发超 3 条）：ts 保持 0 失效，
         * 不拿冻结日期续命 timestamp validity */
        p->ok_seq++;
        p->last.latitude = lat;
        p->last.longitude = lon;
        p->has_position = true;
        if (has_hdop) {
            p->last.accuracy_m = (float)(hdop * HDOP_TO_METERS);
            p->has_accuracy = true;
            p->accuracy_seq = p->ok_seq;
        } else {
            p->has_accuracy = false;  /* 本句型字段为空立即失效 */
        }
        if (ts > 0) {
            p->last.timestamp_us = ts;
            p->has_gnss_time = true;
            p->timestamp_seq = p->ok_seq;
            p->ts_high_water = ts;
        } else {
            /* 无时间/无缓存日期/日期过期/回退：时间戳失效 */
            p->has_gnss_time = false;
        }
        nmea_expire_stale(p);
    } else {
        /* 0=id 1=utc 2=status 3=lat 4=NS 5=lon 6=EW 7=spd
         * 8=course 9=date 10=magvar 11=magvar_EW 12=mode
         * 13=nav_status（标准上限 14 字段） */
        if (nf < 10 || nf > 14) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        if (fields[2][0] == '\0' || fields[2][1] != '\0' ||
            (fields[2][0] != 'A' && fields[2][0] != 'V')) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        /* 时间/日期成对：全空合法（时间戳失效），单缺拒绝 */
        bool has_time = fields[1][0] != '\0';
        bool has_date = fields[9][0] != '\0';
        if (has_time != has_date ||
            (has_time && !time_syntax_ok(fields[1])) ||
            (has_date && !date_syntax_ok(fields[9]))) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        double lat = 0.0, lon = 0.0;
        bool has_lat, has_lon;
        if (!coord_pair_opt(fields[3], fields[4], true, &has_lat, &lat) ||
            !coord_pair_opt(fields[5], fields[6], false, &has_lon, &lon)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        bool has_speed, has_course;
        double speed_kn = 0.0, course = 0.0;
        if (!parse_opt_num(fields[7], 0.0, NMEA_SPEED_KN_MAX,
                           &has_speed, &speed_kn) ||
            !parse_opt_num(fields[8], 0.0, 360.0, &has_course, &course)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        /* 磁偏角成对校验（旧整片不验） */
        if (nf > 11 || (nf > 10 && fields[10][0] != '\0')) {
            bool has_magvar;
            double magvar;
            const char* quad = nf > 11 ? fields[11] : "";
            if (!parse_opt_num(fields[10], 0.0, 180.0, &has_magvar, &magvar) ||
                (has_magvar && !(quad[0] && !quad[1] &&
                                 (quad[0] == 'E' || quad[0] == 'W'))) ||
                (!has_magvar && quad[0] != '\0')) {
                p->sentences_bad++;
                return NMEA_ERR_FORMAT;
            }
        }
        /* mode/nav status 是有效性语义字段，与 status 同级 */
        bool mode_no_fix = false;
        if (nf > 12 && fields[12][0] != '\0') {
            if (fields[12][1] != '\0' ||
                !strchr("ADEFMNPRS", fields[12][0])) {
                p->sentences_bad++;
                return NMEA_ERR_FORMAT;
            }
            mode_no_fix = fields[12][0] == 'N';
        }
        if (nf > 13 && fields[13][0] != '\0') {
            if (fields[13][1] != '\0' || !strchr("SCUV", fields[13][0])) {
                p->sentences_bad++;
                return NMEA_ERR_FORMAT;
            }
            if (fields[13][0] == 'V') mode_no_fix = true;
        }
        if (fields[2][0] == 'V' || mode_no_fix) {
            /* 合法 NO_FIX 的日期可缓存供后续 GGA 组时间戳，
             * 但大幅偏离高水位的日期不缓存：NO_FIX 不参与
             * 纪元确认，毒化日期不得经 GGA 组装绕过纪元门 */
            if (has_date) {
                uint64_t nts = nmea_utc_to_epoch_us(fields[1], fields[9]);
                uint64_t high = p->ts_high_water;
                if (high == 0 ||
                    (nts + NMEA_TS_SMALL_ROLLBACK_US >= high &&
                     nts <= high + NMEA_TS_FORWARD_JUMP_US)) {
                    memcpy(p->last_date, fields[9], 6);
                    p->last_date[6] = '\0';
                    p->date_seq = p->ok_seq + 1;  /* no_fix 将推进 */
                }
            }
            return nmea_no_fix(p);
        }
        if (!has_lat || !has_lon) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        uint64_t ts = 0;
        if (has_time) {
            ts = nmea_utc_to_epoch_us(fields[1], fields[9]);
            if (ts == 0) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
            bool cache_date;
            ts = nmea_ts_gate(p, ts, true, &cache_date);
            if (cache_date) {
                memcpy(p->last_date, fields[9], 6);
                p->last_date[6] = '\0';
                p->date_seq = p->ok_seq + 1;  /* 本帧 ok_seq 推进后对齐 */
            }
        }
        if (!has_time) nmea_ts_candidate_clear(p);
        p->ok_seq++;
        p->last.latitude = lat;
        p->last.longitude = lon;
        p->has_position = true;
        if (has_speed) {
            p->last.speed_mps = (float)(speed_kn * KNOTS_TO_MPS);
            p->has_speed = true;
            p->speed_seq = p->ok_seq;
        } else {
            p->has_speed = false;
        }
        if (has_course) {
            p->last.heading_deg = (float)course;
            p->has_heading = true;
            p->heading_seq = p->ok_seq;
        } else {
            p->has_heading = false;
        }
        if (ts > 0) {
            p->last.timestamp_us = ts;
            p->has_gnss_time = true;
            p->timestamp_seq = p->ok_seq;
            p->ts_high_water = ts;
        } else {
            p->has_gnss_time = false;
        }
        nmea_expire_stale(p);
    }

    p->sentences_ok++;
    if (out) *out = p->last;
    return NMEA_OK;
}

int nmea_parse_line(NmeaParser* p, const char* line, GpsData* out) {
    if (!p) return NMEA_ERR_ARG;
    if (!line) {
        nmea_ts_candidate_clear(p);
        return NMEA_ERR_ARG;
    }
    int rc = nmea_parse_line_inner(p, line, out);
    /* NO_FIX/坏帧隔断纪元候选连续性：候选确认必须是连续的
     * 一致 RMC，中间夹无定位或损坏帧后重新攒满 3 条。
     * 不支持句型（GSA/GSV 等交织）不清除。 */
    if (rc == NMEA_ERR_FORMAT || rc == NMEA_ERR_CHECKSUM ||
        rc == NMEA_ERR_NO_FIX)
        nmea_ts_candidate_clear(p);
    return rc;
}
