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
 * ── 参数生效契约（2026-12-18 ⑤ 第一刀，R2 补生命周期）──────────
 * 参数分两类，SET 的回执必须与实际消费方式一致，不许裸 OK 假生效：
 *   hot 参数：消费方已声明运行时消费。声明分两本账、各自有生命周期：
 *     回调账——param_set_callback() 注册回调（单槽：不同回调抢占返回
 *       ERR_BUSY 不静默覆盖；传 NULL 注销并清回调账）；
 *     轮询账——param_enable_hot_reload() 声明逐帧 param_get_*() 轮询，
 *       param_disable_hot_reload() 撤销（消费方停轮询时必须调）。
 *     hot_reload = 回调账 || 轮询账，任一账撤销后回执随之降级，
 *     不许注销后仍回 applied=hot。SET 后回调在锁外被调用 / 下一帧
 *     轮询读到新值，bridge 回 "OK <value> applied=hot"；applied 判定
 *     与写值在同一临界区完成（param_apply_set），无 TOCTOU 窗口。
 *   非 hot 参数：无人声明运行时消费（可能只在 init 读一次）。SET 的值
 *     记录进 registry（GET/LIST 可见、轮询的消费方也能读到），但不
 *     保证被消费；bridge 回 "OK <value> applied=restart-required"，
 *     要保证生效须写回 pipeline params 并重启。
 * 回调契约：并发 SET 的回调按写值顺序串行派发（派发锁）；回调在
 *   registry 锁外执行，可再读/写参数（同线程嵌套 SET 立即派发），
 *   但不得阻塞等待其他线程 SET（会死等派发锁），应尽快返回。
 * 注册契约：同名同类型同 default/min/max 重复注册幂等（保留现值）；
 *   改类型或改 default/min/max 返回错误，不静默覆盖。min>max、NaN/Inf、
 *   超长/非法字符 name（只许 [A-Za-z0-9_.-]）、超长 desc/string 一律
 *   注册/SET 报错，不截断冒充成功；default 越界钳制后注册并返回
 *   ERR_INVALID_PARAM（不注册会让 get 读 0）。注册失败除返回错误码外
 *   还记 stderr 并计入 param_registration_error_count()——调用方忽略
 *   返回值时问题仍可见，不静默。
 * 参数来源权威：pipeline params_json 是 init 期初始值来源（节点解析后
 *   以解析值作 default 注册）；注册完成后 registry 是运行时唯一权威，
 *   bridge SET 只改运行时值、不落盘，重启重新以 pipeline 为准。
 * 查询契约：param_try_get_*() 区分 ERR_NOT_FOUND / ERR_TYPE_MISMATCH；
 *   param_try_get_string 缓冲不足返回 ERR_OVERFLOW 不截断；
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
#define PARAM_DESC_LEN       256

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
    bool        hot_reload;          /**< 派生：hot_polling || hot_callback */
    ParamChangeCallback on_change;   /**< called when value changes */
    void*       change_user_data;
    bool        registered;
    bool        hot_polling;         /**< 轮询账：enable/disable_hot_reload */
    bool        hot_callback;        /**< 回调账：set_callback 非 NULL 时置位 */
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
 * 注册 hot 回调（单槽）。cb=NULL 注销并清回调账（无轮询账时回执降级
 * 为 restart-required）。槽位已被不同回调占用返回 ERR_BUSY，不静默覆盖；
 * 同一回调+user_data 重复注册幂等。
 */
int param_set_callback(const char* name, ParamChangeCallback cb, void* user_data);

/** 注册 float 参数并声明逐帧轮询消费（真实节点 init 用；失败记 stderr+计数）。 */
int param_register_float_hot(const char* name, double default_val,
                             double min_val, double max_val, const char* desc);

/** 累计注册失败次数（调用方忽略返回值时 launcher 据此告警）。 */
int param_registration_error_count(void);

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

/**
 * 原子 SET：校验+写值+applied 判定同一临界区，回调随后串行派发。
 * applied_hot 非 NULL 时写入本次 SET 是否真 hot 消费（bridge 回执用，
 * 杜绝先 SET 后查 hot 的 TOCTOU）。类型由已注册条目决定，val 按类型取字段。
 */
int param_apply_set(const char* name, ParamValue val, bool* applied_hot);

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

/** 声明逐帧轮询消费（置轮询账）。 */
int param_enable_hot_reload(const char* name);
/** 撤销轮询声明（消费方停轮询/析构时调；无回调账时回执降级）。 */
int param_disable_hot_reload(const char* name);

/* ══════════════════════════════════════════════════════════ */
/* Export                                                      */
/* ══════════════════════════════════════════════════════════ */

char* param_export_json(void);

#ifdef __cplusplus
}
#endif

#endif /* PARAM_REGISTRY_H */
