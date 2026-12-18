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
 *     不许注销后仍回 applied=hot。轮询账分两份：匿名 enable/disable
 *     是引用计数（每次 enable 一份声明、必须配一次 disable，多消费
 *     方共用一参时一份撤销不误降级）；owned 声明绑 owner+token
 *     （R6）：param_register_float_hot 的声明 owner=参数名前缀、
 *     每参数至多一份、重复注册（节点 re-init）幂等不累加，
 *     param_enable_hot_reload_owned 是多消费方各自一份。owned
 *     声明释放必须出示 token（param_disable_hot_reload_owned），
 *     匿名 disable 动不了别人的 owned 声明——随手 disable 把回执
 *     打回 restart-required 不再可能。token 防误释放、非认证
 *     边界（同进程无隔离）。无匿名声明时匿名 disable 报错不静默。
 *     回调注销同样须出示注册时的 user_data，不符 ERR_PERM。
 *     SET 后回调在锁外被调用 /
 *     下一帧轮询读到新值，bridge 回 "OK <value> applied=hot"；applied
 *     判定与写值在同一临界区完成（param_apply_set），无 TOCTOU。
 *     applied=hot 是声明级语义：证明有消费方声明运行时消费，不证明
 *     消费线程此刻存活/已读到（无已读水位，见报告登记）。
 *   非 hot 参数：无人声明运行时消费（可能只在 init 读一次）。SET 的值
 *     记录进 registry（GET/LIST 可见、轮询的消费方也能读到），但不
 *     保证被消费；bridge 回 "OK <value> applied=restart-required"，
 *     要保证生效须写回 pipeline params 并重启。
 * 回调契约：并发 SET 的回调按写值顺序串行派发（派发锁）；回调在
 *   registry 锁外执行，可再读/写参数（同线程嵌套 SET 立即派发），
 *   但不得阻塞等待其他线程 SET（会死等派发锁），应尽快返回。
 *   注销/更换回调（param_set_callback）与派发同走派发锁：注销返回
 *   后保证无在途回调引用旧 user_data，调用方此时才可释放它；唯一
 *   例外是回调内自注销（不等待自己，返回后当前这次回调仍在执行，
 *   user_data 须活到本次回调返回）。嵌套派发中注销/更换祖先帧的
 *   回调（A 回调里 SET B、B 回调里注销 A）返回 ERR_BUSY 且不生效
 *   ——祖先帧还在执行，须等派发 unwind 后在回调外重试；嵌套注销
 *   无关参数不受影响。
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
 * ABI 契约（R3）：ParamEntry 布局带版本号 PARAM_REGISTRY_ABI_VERSION。
 *   凡按值拷贝/返回 ParamEntry 的入口（get_entry/get_entry_copy/
 *   list_all）在头文件里是宏，展开为带 sizeof+版本校验的 checked
 *   符号；旧布局插件引用的无校验符号保留但显式拒绝（返回
 *   ERR_SIZE_MISMATCH/NULL/0 并 stderr 点名），不再按新 sizeof 往
 *   旧缓冲溢写。仓外插件重编即自动走 checked 路径。
 * get_entry 契约（R5）：param_get_entry 不再返回 registry 内部指针，
 *   返回锁内拷贝的线程本地快照（改快照不影响注册表，指针有效到
 *   本线程下一次 param_get_entry 调用）；已弃用，新代码用
 *   param_get_entry_copy 自管快照寿命。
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

/* ParamEntry 布局版本：改字段/改 PARAM_DESC_LEN 必须递增。
 * v1 = R2 之前（desc 128、无 hot 两账字段）；v2 = R2 起。 */
#define PARAM_REGISTRY_ABI_VERSION 2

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
 * 同一回调+user_data 重复注册幂等。注销（cb=NULL）须出示注册时
 * 的 user_data，不符 ERR_PERM 不生效。注销/更换与在途派发串行：返回后
 * 无回调再引用旧 user_data（回调内自注销除外，见头契约）；嵌套
 * 派发中注销/更换祖先帧回调返回 ERR_BUSY 不生效。
 */
int param_set_callback(const char* name, ParamChangeCallback cb, void* user_data);

/** 注册 float 参数并声明逐帧轮询消费（真实节点 init 用；失败记
 * stderr+计数）。声明是 owned 声明（owner=参数名前缀），每参数
 * 至多一份、重复调用幂等不累加引用（节点 re-init 安全）。
 * 本入口不返回 token；要释放声明用 owned 版。 */
int param_register_float_hot(const char* name, double default_val,
                             double min_val, double max_val, const char* desc);
/** 同上并返回释放凭据 token（同 owner 重复调用返回同一 token）。
 * 停轮询时 param_disable_hot_reload_owned(name, token) 释放。 */
int param_register_float_hot_owned(const char* name, double default_val,
                                   double min_val, double max_val,
                                   const char* desc, const char* owner,
                                   uint64_t* token_out);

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

/* ABI 握手：插件 init 时可显式核对；entry_size 传 sizeof(ParamEntry)。 */
int param_registry_abi_check(int abi_version, size_t entry_size);
/* 已弃用（R5）：返回线程本地快照而非内部指针，有效到本线程下一次
 * param_get_entry 调用；新代码用 param_get_entry_copy。 */
const ParamEntry* param_get_entry_checked(const char* name, size_t entry_size,
                                          int abi_version);
/** 锁内拷贝一份 entry 快照（bridge 等并发读方用这个，不拿内部指针）。 */
int param_get_entry_copy_checked(const char* name, ParamEntry* out,
                                 size_t entry_size, int abi_version);
/** 是否已声明 hot 消费；查无此参返回 false。 */
bool param_is_hot_reload(const char* name);
/* 返回参数总数（snprintf 口径，只写入 min(max,总数) 条，
 * 返回值>max 即截断，调用方不得按返回值越界遍历；
 * buf=NULL,max=0 探总数；max<0 或 buf=NULL 且 max>0 返回
 * ERR_INVALID_PARAM；ABI 不符仍返回 0 并 stderr 点名）。 */
int param_list_all_checked(ParamEntry* buf, int max, size_t entry_size,
                           int abi_version);
int param_count(void);

/* 旧名宏：调用方按本头文件布局传 sizeof+版本，checked 入口校验后
 * 才拷贝；旧布局二进制引用的无校验符号由实现显式拒绝（见头契约）。 */
#define param_get_entry(name) \
    param_get_entry_checked((name), sizeof(ParamEntry), PARAM_REGISTRY_ABI_VERSION)
#define param_get_entry_copy(name, out) \
    param_get_entry_copy_checked((name), (out), sizeof(ParamEntry), \
                                 PARAM_REGISTRY_ABI_VERSION)
#define param_list_all(buf, max) \
    param_list_all_checked((buf), (max), sizeof(ParamEntry), \
                           PARAM_REGISTRY_ABI_VERSION)

/** 声明逐帧轮询消费（匿名轮询账引用计数 +1，每次 enable 须配
 * 一次匿名 disable；匿名账动不了 owned 声明）。 */
int param_enable_hot_reload(const char* name);
/** 撤销一份匿名轮询声明（引用计数 -1，归零且无其他账时回执
 * 降级；无匿名声明返回 ERR_INVALID_PARAM，不静默、也不释放
 * 别人的 owned 声明）。 */
int param_disable_hot_reload(const char* name);
/** owned 轮询声明：绑 owner 名并返回 token，同 owner 幂等。
 * 每参数至多 4 份 owned 声明，满了 ERR_OVERFLOW。 */
int param_enable_hot_reload_owned(const char* name, const char* owner,
                                  uint64_t* token_out);
/** 释放 owned 声明：token 不符 ERR_PERM 且声明保留。 */
int param_disable_hot_reload_owned(const char* name, uint64_t token);

/* ══════════════════════════════════════════════════════════ */
/* Export                                                      */
/* ══════════════════════════════════════════════════════════ */

char* param_export_json(void);

#ifdef __cplusplus
}
#endif

#endif /* PARAM_REGISTRY_H */
