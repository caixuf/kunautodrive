#ifndef PARAM_REGISTRY_H
#define PARAM_REGISTRY_H

/**
 * @file param_registry.h
 * @brief 参数系统 — 注册、校验、查询、热更新
 *
 * 用法:
 *   param_registry_register_int("control.max_speed", 120, 0, 200, "Max speed km/h");
 *   param_registry_register_float("fusion.max_delta_ms", 50.0, 10.0, 500.0, "Time window");
 *   param_registry_register_bool("control.emergency_brake", true, "Enable AEB");
 *
 *   int speed = param_get_int("control.max_speed");
 *   param_set_int("control.max_speed", 100);  // validated against [0,200]
 *
 *   flowctl param list
 *   flowctl param get control.max_speed
 *   flowctl param set control.max_speed 100
 *
 * ── 参数生效契约（2026-12-18 ⑤ 第一刀）──────────────────────
 * 参数分两类，SET 的回执必须与实际消费方式一致，不许裸 OK 假生效：
 *   hot 参数：消费方已声明运行时消费——param_set_callback() 注册回调
 *     （自动置 hot_reload），或 param_enable_hot_reload() 声明逐帧
 *     param_get_*() 轮询。SET 后回调在锁外被调用 / 下一帧轮询读到
 *     新值，bridge 回 "OK <value> applied=hot"。
 *   非 hot 参数：无人声明运行时消费（可能只在 init 读一次）。SET 的值
 *     记录进 registry（GET/LIST 可见、轮询的消费方也能读到），但不
 *     保证被消费；bridge 回 "OK <value> applied=restart-required"，
 *     要保证生效须写回 pipeline params 并重启。
 * 注册契约：同名同类型同 default/min/max 重复注册幂等（保留现值）；
 *   改类型或改 default/min/max 返回错误，不静默覆盖。min>max、NaN/Inf、超长 name/string 一律注册/SET 报错，不截断冒充成功；
 *   default 越界钳制后注册并返回 ERR_INVALID_PARAM（不注册会让 get 读 0）。
 * 查询契约：param_try_get_*() 区分 ERR_NOT_FOUND / ERR_TYPE_MISMATCH；
 *   旧 param_get_*() 查无此参返回 0/false/NULL，与真值不可区分，
 *   新代码应使用 try_get。
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PARAM_MAX_ENTRIES    128
#define PARAM_NAME_LEN       64
#define PARAM_DESC_LEN       128

/* ── Param types ─────────────────────────────────────────── */

typedef enum {
    PARAM_INT    = 0,
    PARAM_FLOAT  = 1,
    PARAM_BOOL   = 2,
    PARAM_STRING = 3,
} ParamType;

typedef union {
    int64_t  int_val;
    double   float_val;
    bool     bool_val;
    char     str_val[64];
} ParamValue;

/* ── Hot-reload callback ─────────────────────────────────── */

typedef void (*ParamChangeCallback)(const char* name, ParamValue old_val,
                                    ParamValue new_val, void* user_data);

/* ── Param entry ─────────────────────────────────────────── */

typedef struct {
    char        name[PARAM_NAME_LEN];
    ParamType   type;
    ParamValue  default_value;
    ParamValue  current_value;
    ParamValue  min_value;
    ParamValue  max_value;
    char        description[PARAM_DESC_LEN];
    bool        hot_reload;          /**< true = supports runtime change */
    ParamChangeCallback on_change;   /**< called when value changes */
    void*       change_user_data;
    bool        registered;
} ParamEntry;

/* ══════════════════════════════════════════════════════════ */
/* Register                                                    */
/* ══════════════════════════════════════════════════════════ */

int param_register_int(const char* name, int64_t default_val,
                       int64_t min_val, int64_t max_val, const char* desc);
int param_register_float(const char* name, double default_val,
                         double min_val, double max_val, const char* desc);
int param_register_bool(const char* name, bool default_val, const char* desc);
int param_register_string(const char* name, const char* default_val, const char* desc);

/**
 * Set hot-reload callback. Called when param value changes at runtime.
 */
int param_set_callback(const char* name, ParamChangeCallback cb, void* user_data);

/* ══════════════════════════════════════════════════════════ */
/* Get/Set                                                     */
/* ══════════════════════════════════════════════════════════ */

int64_t param_get_int(const char* name);
/* 可区分缺失/类型不符的查询：成功 ERR_OK 并写 *out；
 * 查无此参 ERR_NOT_FOUND，类型不符 ERR_TYPE_MISMATCH。 */
int param_try_get_int(const char* name, int64_t* out);
int param_try_get_float(const char* name, double* out);
int param_try_get_bool(const char* name, bool* out);
int param_try_get_string(const char* name, char* out, size_t out_size);
double  param_get_float(const char* name);
bool    param_get_bool(const char* name);
const char* param_get_string(const char* name);

/** Set with validation. Returns 0 on success, error code on failure. */
int param_set_int(const char* name, int64_t val);
int param_set_float(const char* name, double val);
int param_set_bool(const char* name, bool val);
int param_set_string(const char* name, const char* val);

/* ══════════════════════════════════════════════════════════ */
/* Query                                                       */
/* ══════════════════════════════════════════════════════════ */

const ParamEntry* param_get_entry(const char* name);
/** 锁内拷贝一份 entry 快照（bridge 等并发读方用这个，不拿内部指针）。 */
int param_get_entry_copy(const char* name, ParamEntry* out);
/** 是否已声明 hot 消费；查无此参返回 false。 */
bool param_is_hot_reload(const char* name);
int param_list_all(ParamEntry* buf, int max);
int param_count(void);

/** Enable hot-reload for a param (allows runtime changes) */
int param_enable_hot_reload(const char* name);

/* ══════════════════════════════════════════════════════════ */
/* Export                                                      */
/* ══════════════════════════════════════════════════════════ */

char* param_export_json(void);

#ifdef __cplusplus
}
#endif

#endif /* PARAM_REGISTRY_H */
