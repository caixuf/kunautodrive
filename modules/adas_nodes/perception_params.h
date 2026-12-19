#ifndef PERCEPTION_PARAMS_H
#define PERCEPTION_PARAMS_H

/*
 * ⑪ params JSON 入口 cJSON 映射单源（契约 §11，R14）。
 *
 * 判定单源在 perception_contract.h（已知键/量程/频率域），
 * 本头只做 cJSON 形态映射：非空 params 必须是合法 JSON
 * 对象（尾随垃圾拒绝）、键不重复、键名在节点已知键表内，
 * 数值/频率键在场须 number 且量程内。旧口径各节点各抄
 * 一份解析、拼错键/写错形态静默回默认——frequency 写错
 * 回默认或接受 1e-12 近乎永睡都是同族。八出口
 * （perception/bev/lane/inference/traffic_light/
 * traversability/stereo_camera/lidar_driver）共用本头，
 * 不许再手抄分叉。
 */

#include "perception_contract.h"
#include "logger.h"

#include <cjson/cJSON.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 1 且 *out 为对象（缺席/空串 *out=NULL 保留默认），
 * 返回 0 由调用方 init 失败（已点名日志）。 */
static inline int perception_params_parse_object(
        const char* tag, const char* params_json,
        const char* const* known, size_t n_known, cJSON** out) {
    *out = NULL;
    if (!params_json || params_json[0] == '\0') return 1;
    const char* end = NULL;
    cJSON* p = cJSON_ParseWithOpts(params_json, &end, 1);
    if (!p || !cJSON_IsObject(p)) {
        LOG_ERROR(tag, "params_json must be a JSON object: %.64s",
                  params_json);
        cJSON_Delete(p);
        return 0;
    }
    for (cJSON* c = p->child; c; c = c->next) {
        if (!c->string ||
            !perception_param_key_known(c->string, known, n_known)) {
            LOG_ERROR(tag, "unknown params key: %s",
                      c->string ? c->string : "(null)");
            cJSON_Delete(p);
            return 0;
        }
        for (cJSON* d = c->next; d; d = d->next) {
            if (d->string && strcmp(c->string, d->string) == 0) {
                LOG_ERROR(tag, "duplicate params key: %s", c->string);
                cJSON_Delete(p);
                return 0;
            }
        }
    }
    *out = p;
    return 1;
}

/* 数值键：缺席保留默认，在场须 number 且量程内。 */
static inline int perception_params_number(
        const char* tag, cJSON* p, const char* key,
        double lo, double hi, int lo_exclusive, int integer,
        double* out) {
    cJSON* j = cJSON_GetObjectItemCaseSensitive(p, key);
    if (!j) return 1;
    if (!cJSON_IsNumber(j) ||
        !perception_param_number_ok(j->valuedouble, lo, hi,
                                    lo_exclusive, integer)) {
        LOG_ERROR(tag, "params %s out of range/type", key);
        return 0;
    }
    *out = j->valuedouble;
    return 1;
}

/* double 频率键：[1,200]Hz 单源（契约 §11）。 */
static inline int perception_params_frequency(
        const char* tag, cJSON* p, const char* key, double* out) {
    if (!perception_params_number(tag, p, key,
                                  PERCEPTION_FREQ_MIN_HZ,
                                  PERCEPTION_FREQ_MAX_HZ,
                                  0, 0, out))
        return 0;
    return perception_frequency_ok(*out);
}

/* int 频率键（publish_hz/fps/scan_hz）：须整数且同域，
 * 0.5 写进 int 键不得截断成 0 再回默认忙等/永睡。 */
static inline int perception_params_frequency_int(
        const char* tag, cJSON* p, const char* key, int* out) {
    double v = (double)*out;
    if (!perception_params_number(tag, p, key,
                                  PERCEPTION_FREQ_MIN_HZ,
                                  PERCEPTION_FREQ_MAX_HZ,
                                  0, 1, &v))
        return 0;
    if (!perception_frequency_int_ok((int)v)) {
        LOG_ERROR(tag, "params %s out of range/type", key);
        return 0;
    }
    *out = (int)v;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* PERCEPTION_PARAMS_H */
