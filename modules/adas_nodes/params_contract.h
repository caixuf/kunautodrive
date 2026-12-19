#ifndef PARAMS_CONTRACT_H
#define PARAMS_CONTRACT_H

/**
 * 节点 params 契约单源（⑫ R8）：模块内全部有参数面的插件入口共用
 * 一份表驱动校验——整串消费（尾随垃圾拒绝）、根须 object、未知键/
 * 重复键/类型不符/bool 域外/量程外/枚举外一律 init 失败点名。
 * 旧实现逐节点手写 cJSON_GetObjectItem + 类型对才取值，拼错键、
 * 类型错、垃圾 JSON 全静默走默认（操作者以为改了、实际没改），
 * 且每个节点口径不一（R6/R7 两席连续三轮差项同族）。
 *
 * 用法：节点声明 ParamSpec 表（键名/类型/量程/字符串上限/枚举），
 * params_contract_parse() 返回已校验的 cJSON 根（params_json 为
 * NULL 时 *out=NULL 且成功，调用方用默认值）；失败返回 -1，
 * 调用方直接 init 失败，不得回退默认继续启动。
 */

#include <cjson/cJSON.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

enum ParamKind {
    PARAM_BOOL = 0,   /* 数值 0/1（0.0/1.0 合法，true/2/-1 拒） */
    PARAM_INT,        /* 整数值数值，量程 [min, max] */
    PARAM_DOUBLE,     /* 有限数值，量程 [min, max]（可开区间） */
    PARAM_STRING,     /* 非空字符串，strlen < max_len（目标缓冲大小） */
    PARAM_ENUM,       /* 字符串且须在 enum_values 内 */
    PARAM_BAUD        /* 整数且须是 serial_port 支持的波特率 */
};

typedef struct {
    const char* name;
    int kind;
    double min;
    double max;
    int min_exclusive;
    int max_exclusive;
    size_t max_len;                    /* STRING/ENUM：目标缓冲大小 */
    const char* const* enum_values;    /* ENUM：NULL 结尾 */
} ParamSpec;

static inline int params_value_ok(const ParamSpec* s, const cJSON* k) {
    switch (s->kind) {
    case PARAM_BOOL:
        return cJSON_IsNumber(k) &&
               (k->valuedouble == 0.0 || k->valuedouble == 1.0);
    case PARAM_INT:
        return cJSON_IsNumber(k) && isfinite(k->valuedouble) &&
               k->valuedouble == trunc(k->valuedouble) &&
               k->valuedouble >= s->min && k->valuedouble <= s->max;
    case PARAM_DOUBLE: {
        if (!cJSON_IsNumber(k) || !isfinite(k->valuedouble)) return 0;
        if (s->min_exclusive ? !(k->valuedouble > s->min)
                             : !(k->valuedouble >= s->min)) return 0;
        if (s->max_exclusive ? !(k->valuedouble < s->max)
                             : !(k->valuedouble <= s->max)) return 0;
        return 1;
    }
    case PARAM_STRING:
        return cJSON_IsString(k) && k->valuestring &&
               k->valuestring[0] != '\0' &&
               strlen(k->valuestring) < s->max_len;
    case PARAM_ENUM: {
        if (!cJSON_IsString(k) || !k->valuestring ||
            k->valuestring[0] == '\0' ||
            strlen(k->valuestring) >= s->max_len) return 0;
        for (int i = 0; s->enum_values && s->enum_values[i]; i++)
            if (strcmp(k->valuestring, s->enum_values[i]) == 0) return 1;
        return 0;
    }
    case PARAM_BAUD: {
        /* 与 src/algorithms/serial_port.c baud_to_speed 支持集同口径：
         * 集外值旧实现静默降级 9600，拼错波特率不报错。 */
        static const int kBauds[] = {9600, 19200, 38400, 57600, 115200,
                                     230400, 460800, 921600};
        if (!cJSON_IsNumber(k) || !isfinite(k->valuedouble) ||
            k->valuedouble != trunc(k->valuedouble)) return 0;
        for (size_t i = 0; i < sizeof(kBauds) / sizeof(kBauds[0]); i++)
            if (k->valuedouble == (double)kBauds[i]) return 1;
        return 0;
    }
    default:
        return 0;
    }
}

/* 校验 params_json 并返回根对象。成功 0（*out 可为 NULL），失败 -1。 */
static inline int params_contract_parse(const char* node,
                                        const char* params_json,
                                        const ParamSpec* specs, int nspec,
                                        cJSON** out) {
    *out = NULL;
    if (!params_json) return 0;
    /* 整串消费：{"rate_hz":10}XYZ 旧 cJSON_Parse 接受、后半截
     * 静默丢弃（⑫ R7 架构席观察形态）。 */
    cJSON* root = cJSON_ParseWithOpts(params_json, NULL, 1);
    if (!root || !cJSON_IsObject(root)) {
        LOG_ERROR(node, "params_json parse failed / not an object / trailing garbage");
        cJSON_Delete(root);
        return -1;
    }
    for (cJSON* k = root->child; k; k = k->next) {
        const ParamSpec* spec = NULL;
        for (int i = 0; i < nspec; i++)
            if (k->string && strcmp(k->string, specs[i].name) == 0)
                spec = &specs[i];
        if (!spec) {
            LOG_ERROR(node, "unknown param '%s'", k->string ? k->string : "?");
            cJSON_Delete(root);
            return -1;
        }
        for (cJSON* o = k->next; o; o = o->next)
            if (o->string && strcmp(o->string, k->string) == 0) {
                LOG_ERROR(node, "duplicate param '%s'", k->string);
                cJSON_Delete(root);
                return -1;
            }
        if (!params_value_ok(spec, k)) {
            LOG_ERROR(node, "param '%s' has wrong type/value/range", k->string);
            cJSON_Delete(root);
            return -1;
        }
    }
    *out = root;
    return 0;
}

#endif /* PARAMS_CONTRACT_H */
