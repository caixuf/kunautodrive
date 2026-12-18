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

/* 全串严格数值：strtod 必须吃完整串、有限、落量程。
 * 空串返回 false（调用方决定空字段是否允许）。 */
static bool parse_num(const char* field, double lo, double hi, double* out) {
    if (!field || !*field) return false;
    char* end = NULL;
    double v = strtod(field, &end);
    if (!end || *end != '\0' || !isfinite(v) || v < lo || v > hi)
        return false;
    *out = v;
    return true;
}

static bool parse_int(const char* field, long lo, long hi, long* out) {
    if (!field || !*field) return false;
    char* end = NULL;
    long v = strtol(field, &end, 10);
    if (!end || *end != '\0' || v < lo || v > hi) return false;
    *out = v;
    return true;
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

void nmea_parser_init(NmeaParser* p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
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

int nmea_parse_line(NmeaParser* p, const char* line, GpsData* out) {
    if (!p || !line) return NMEA_ERR_ARG;

    /* 整行拷贝：超长显式拒绝（旧截断前缀冒充完整句）；
     * 仅允许句尾 CR/LF，其余控制字符拒绝。 */
    char buf[NMEA_MAX_LINE];
    size_t len = 0;
    for (const char* s = line; *s; ++s) {
        if (*s == '\r' || *s == '\n') {
            /* CR/LF 后只允许 CR/LF */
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

    /* 校验和必填且恰在句尾 *HH（旧：无校验和接受、*HH 后
     * 尾随垃圾忽略） */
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

    /* 消息 id 恰 5 字符 talker+type（旧任意长后缀匹配，
     * "$XXXXGGA" 也算 GGA） */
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

    /* 事务性：先全解析到局部，任一在场字段非法整帧拒绝，
     * 累积状态原样保留。 */
    if (is_gga) {
        /* 0=id 1=utc 2=lat 3=NS 4=lon 5=EW 6=fix 7=nsat 8=hdop 9=alt */
        if (nf < 10) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        long fix;
        if (!parse_int(fields[6], 0, 9, &fix)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (fix == 0) {
            p->sentences_ok++;
            return NMEA_ERR_NO_FIX;
        }
        double lat, lon;
        if (!nmea_coord_to_deg(fields[2], fields[3], true, &lat) ||
            !nmea_coord_to_deg(fields[4], fields[5], false, &lon)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        double hdop = -1.0;
        if (fields[8][0] != '\0' &&
            !parse_num(fields[8], 0.0, NMEA_HDOP_MAX, &hdop)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        long nsat;
        if (fields[7][0] != '\0' && !parse_int(fields[7], 0, 999, &nsat)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        uint64_t ts = 0;
        if (fields[1][0] != '\0' &&
            nmea_utc_to_epoch_us(fields[1], "010100") == 0) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (fields[1][0] != '\0' && p->last_date[0] != '\0') {
            ts = nmea_utc_to_epoch_us(fields[1], p->last_date);
            if (ts == 0) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        }
        p->last.latitude = lat;
        p->last.longitude = lon;
        p->has_position = true;
        if (hdop > 0.0) p->last.accuracy_m = (float)(hdop * HDOP_TO_METERS);
        if (ts > 0) {
            p->last.timestamp_us = ts;
            p->has_gnss_time = true;
        }
    } else {
        /* 0=id 1=utc 2=status 3=lat 4=NS 5=lon 6=EW 7=spd 8=course 9=date */
        if (nf < 10) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        if (fields[2][0] == '\0' || fields[2][1] != '\0' ||
            (fields[2][0] != 'A' && fields[2][0] != 'V')) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (fields[2][0] == 'V') {
            p->sentences_ok++;
            return NMEA_ERR_NO_FIX;
        }
        double lat, lon;
        if (!nmea_coord_to_deg(fields[3], fields[4], true, &lat) ||
            !nmea_coord_to_deg(fields[5], fields[6], false, &lon)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        double speed_kn = -1.0, course = -1.0;
        if (fields[7][0] != '\0' &&
            !parse_num(fields[7], 0.0, NMEA_SPEED_KN_MAX, &speed_kn)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        if (fields[8][0] != '\0' &&
            !parse_num(fields[8], 0.0, 360.0, &course)) {
            p->sentences_bad++;
            return NMEA_ERR_FORMAT;
        }
        uint64_t ts = 0;
        if (fields[9][0] != '\0' || fields[1][0] != '\0') {
            ts = nmea_utc_to_epoch_us(fields[1], fields[9]);
            if (ts == 0) { p->sentences_bad++; return NMEA_ERR_FORMAT; }
        }
        p->last.latitude = lat;
        p->last.longitude = lon;
        p->has_position = true;
        if (speed_kn >= 0.0) {
            p->last.speed_mps = (float)(speed_kn * KNOTS_TO_MPS);
            p->has_velocity = true;
        }
        if (course >= 0.0) {
            p->last.heading_deg = (float)course;
            p->has_velocity = true;
        }
        if (ts > 0) {
            p->last.timestamp_us = ts;
            p->has_gnss_time = true;
            memcpy(p->last_date, fields[9], 6);
            p->last_date[6] = '\0';
        }
    }

    p->sentences_ok++;
    if (out) *out = p->last;
    return NMEA_OK;
}
