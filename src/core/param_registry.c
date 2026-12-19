/**
 * param_registry.c — 参数系统实现
 *
 * 生效契约见 param_registry.h：hot 参数 SET 后回调（锁外）/轮询真生效，
 * 非 hot 参数只记录不保证消费；注册冲突、改类型、越界 default、NaN、
 * 超长字符串一律报错，不静默覆盖/截断冒充成功。
 */

#include "param_registry.h"
/* 本文件定义 checked 入口与旧无校验符号（显式拒绝），关掉头文件宏。 */
#undef param_get_entry
#undef param_get_entry_copy
#undef param_list_all
#include "error_codes.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>

static ParamEntry    g_params[PARAM_MAX_ENTRIES];
/* 轮询账引用计数（与 g_params 同下标；不进 ParamEntry 免再动 ABI）。
 * hot_polling = refs>0 的派生投影，enable/disable 增减 refs。 */
static int           g_polling_refs[PARAM_MAX_ENTRIES];
/* owned 轮询声明账（R6 owner token）：每份声明绑 owner 名 + token，
 * 释放必须出示 token——任一调用方随手 disable 不再能把别人的
 * 声明打掉、回执打回 restart-required。register_float_hot 的
 * 声明是 owner=参数名前缀（节点名）的一份 owned 声明，每参数
 * 至多一份、重复注册幂等返回同一 token（R4 防 re-init 泄漏的
 * 语义保留）；enable_hot_reload_owned 是多消费方各自一份。
 * 匿名 enable/disable 只动匿名引用计数账（g_polling_refs），
 * 动不了 owned 声明。token 是防误释放的凭据、不是认证边界
 * （同进程 API 本就无隔离），生成只保证唯一非零。
 * hot_polling = (匿名 refs>0 || 任一 owned 声明在场) 的投影。 */
#define PARAM_HOT_OWNER_LEN   32
#define PARAM_HOT_MAX_OWNERS  4
typedef struct {
    char     owner[PARAM_HOT_OWNER_LEN];
    uint64_t token;   /* 0 = 空槽 */
} HotClaim;
static HotClaim      g_hot_claims[PARAM_MAX_ENTRIES][PARAM_HOT_MAX_OWNERS];
static uint64_t      g_hot_token_seq = 0;
static int           g_param_count = 0;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
/* 回调派发锁：并发 SET 的写值+回调串行，保证回调顺序=写值顺序。
 * 同线程嵌套 SET（回调里再 SET）用 thread-local 深度跳过重复获取。 */
static pthread_mutex_t g_dispatch_mutex = PTHREAD_MUTEX_INITIALIZER;
static __thread int  g_dispatch_depth = 0;
/* 在途回调派发栈（R4）：记录本线程当前正执行的回调参数名（栈底→
 * 栈顶）。嵌套注销只看 depth>0 分不清自注销与祖先帧注销：SET A
 * 回调内嵌套 SET B、B 回调里注销 A 时 A 帧还在栈下层，立即返回
 * 后调用方释放 user_data，A 帧继续执行即悬垂。派发栈让
 * param_set_callback 能区分：栈顶且仅一份=自注销（契约例外）；
 * 祖先帧（非栈顶或同名多份）注销/更换返回 ERR_BUSY 不生效，
 * 须等派发 unwind 后在回调外重试。栈溢出时保守拒绝嵌套注销。 */
#define PARAM_DISPATCH_STACK_MAX 128
static __thread char g_dispatch_stack[PARAM_DISPATCH_STACK_MAX][PARAM_NAME_LEN];
static __thread int  g_dispatch_stack_len = 0;
static __thread int  g_dispatch_stack_overflow = 0;
static int           g_registration_errors = 0;

/* 注册失败可见性：调用方普遍忽略返回值（节点 init），失败必须自己出声。 */
static int reg_fail(const char* name, int rc, const char* why) {
    pthread_mutex_lock(&g_mutex);
    g_registration_errors++;
    pthread_mutex_unlock(&g_mutex);
    fprintf(stderr, "[param] registration of '%s' failed rc=%d: %s\n",
            name ? name : "(null)", rc, why);
    return rc;
}

int param_registration_error_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_registration_errors;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

static ParamEntry* find_param(const char* name) {
    for (int i = 0; i < g_param_count; i++)
        if (strcmp(g_params[i].name, name) == 0) return &g_params[i];
    return NULL;
}

/* 目标参数回调是否在本线程派发栈的祖先帧（非栈顶，或同名多份
 * 在途）——是则嵌套注销/更换必须拒绝（R4）。栈溢出时保守判是。 */
static bool dispatch_ancestor_frame(const char* name) {
    if (g_dispatch_stack_overflow > 0) return true;
    int occ = 0;
    for (int i = 0; i < g_dispatch_stack_len; i++)
        if (strcmp(g_dispatch_stack[i], name) == 0) occ++;
    if (occ > 1) return true;
    return occ == 1 &&
           strcmp(g_dispatch_stack[g_dispatch_stack_len - 1], name) != 0;
}

/* hot 两账投影重算（调用方持 g_mutex）。 */
static void refresh_hot_locked(ParamEntry* e) {
    int idx = (int)(e - g_params);
    bool owned = false;
    for (int i = 0; i < PARAM_HOT_MAX_OWNERS; i++)
        if (g_hot_claims[idx][i].token != 0) owned = true;
    e->hot_polling = g_polling_refs[idx] > 0 || owned;
    e->hot_reload = e->hot_polling || e->hot_callback;
}

/* owned 声明增删（调用方持 g_mutex）。同 owner 重复声明幂等
 * 返回原 token 不占新槽；槽满 ERR_OVERFLOW 不静默。 */
static int hot_claim_acquire_locked(ParamEntry* e, const char* owner,
                                    uint64_t* token_out) {
    int idx = (int)(e - g_params);
    HotClaim* free_slot = NULL;
    for (int i = 0; i < PARAM_HOT_MAX_OWNERS; i++) {
        HotClaim* c = &g_hot_claims[idx][i];
        if (c->token != 0 && strcmp(c->owner, owner) == 0) {
            if (token_out) *token_out = c->token;
            return ERR_OK;
        }
        if (c->token == 0 && !free_slot) free_slot = c;
    }
    if (!free_slot) return ERR_OVERFLOW;
    uint64_t token = (++g_hot_token_seq) * 0x9E3779B97F4A7C15ULL ^
                     (uint64_t)(idx + 1);
    if (token == 0) token = 1;
    snprintf(free_slot->owner, PARAM_HOT_OWNER_LEN, "%s", owner);
    free_slot->token = token;
    if (token_out) *token_out = token;
    refresh_hot_locked(e);
    return ERR_OK;
}

static bool hot_owner_valid(const char* owner) {
    return owner && owner[0] && strlen(owner) < PARAM_HOT_OWNER_LEN;
}

static ParamEntry* create_param(const char* name) {
    if (g_param_count >= PARAM_MAX_ENTRIES) return NULL;
    g_polling_refs[g_param_count] = 0;
    memset(g_hot_claims[g_param_count], 0, sizeof(g_hot_claims[0]));
    ParamEntry* e = &g_params[g_param_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, PARAM_NAME_LEN, "%s", name);
    e->registered = true;
    return e;
}

/* name 进 bridge 行协议与 JSON：只许 [A-Za-z0-9_.-]，空格/控制字符
 * 会污染协议分帧，注册期拒绝。desc 超长拒绝不截断。 */
static bool name_valid(const char* name) {
    if (!name || !name[0] || strlen(name) >= PARAM_NAME_LEN) return false;
    for (const char* c = name; *c; c++) {
        bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || *c == '_' || *c == '.' || *c == '-';
        if (!ok) return false;
    }
    return true;
}

static bool desc_valid(const char* desc) {
    return !desc || strlen(desc) < PARAM_DESC_LEN;
}

static bool string_value_valid(const char* v) {
    return v && strlen(v) < sizeof(((ParamValue*)0)->str_val) &&
           !strchr(v, '\n') && !strchr(v, '\r');
}

/* ── Register ──────────────────────────────────────────────
 * 同名同类型同 default/min/max：幂等，保留 current_value（节点 re-init
 * 或 bootstrap 预置值不被代码默认值盖掉）。
 * 同名改类型 / 改 default/min/max：ERR_TYPE_MISMATCH / ERR_INVALID_PARAM，
 * 不静默覆盖——两个模块抢同一参数名必须在注册期暴露。 */

int param_register_int(const char* name, int64_t def, int64_t min, int64_t max, const char* desc) {
    if (!name_valid(name) || !desc_valid(desc) || min > max)
        return reg_fail(name, ERR_INVALID_PARAM, "invalid name/desc or min>max");
    /* default 越界（如 pipeline params 给的值超出注册范围）：钳制后注册
     * 并返回错误——不注册会让 param_get_* 读到 0，比钳制更危险；
     * 返回错误保证问题在注册期可见，不静默。 */
    int def_rc = ERR_OK;
    if (def < min) { def = min; def_rc = ERR_INVALID_PARAM; }
    if (def > max) { def = max; def_rc = ERR_INVALID_PARAM; }
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_INT) rc = ERR_TYPE_MISMATCH;
        else if (e->default_value.int_val != def ||
                 e->min_value.int_val != min || e->max_value.int_val != max)
            rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        pthread_mutex_unlock(&g_mutex);
        return rc == ERR_OK ? (def_rc ? reg_fail(name, def_rc, "default out of range, clamped") : def_rc)
                            : reg_fail(name, rc, "conflicts with existing registration");
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return reg_fail(name, ERR_OVERFLOW, "registry full"); }
    e->type = PARAM_INT;
    e->default_value.int_val = def;
    e->current_value.int_val = def;
    e->min_value.int_val = min;
    e->max_value.int_val = max;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return def_rc ? reg_fail(name, def_rc, "default out of range, clamped") : def_rc;
}

/* claimable 出参：条目已建且元信息与本次一致（新建/幂等/钳制）时为 1，
 * 冲突/类型不符/未建时为 0——register_float_hot 只在 claimable 时
 * 置轮询账，冲突方未必真消费，不许假报 applied=hot（R3）。 */
static int register_float_impl(const char* name, double def, double min,
                               double max, const char* desc, int* claimable) {
    if (claimable) *claimable = 0;
    if (!name_valid(name) || !desc_valid(desc) || !isfinite(def) ||
        !isfinite(min) || !isfinite(max) || min > max)
        return reg_fail(name, ERR_INVALID_PARAM, "invalid name/desc or non-finite/range");
    int def_rc = ERR_OK;
    if (def < min) { def = min; def_rc = ERR_INVALID_PARAM; }
    if (def > max) { def = max; def_rc = ERR_INVALID_PARAM; }
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_FLOAT) rc = ERR_TYPE_MISMATCH;
        else if (e->default_value.float_val != def ||
                 e->min_value.float_val != min || e->max_value.float_val != max)
            rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        if (rc == ERR_OK && claimable) *claimable = 1;
        pthread_mutex_unlock(&g_mutex);
        return rc == ERR_OK ? (def_rc ? reg_fail(name, def_rc, "default out of range, clamped") : def_rc)
                            : reg_fail(name, rc, "conflicts with existing registration");
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return reg_fail(name, ERR_OVERFLOW, "registry full"); }
    if (claimable) *claimable = 1;
    e->type = PARAM_FLOAT;
    e->default_value.float_val = def;
    e->current_value.float_val = def;
    e->min_value.float_val = min;
    e->max_value.float_val = max;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return def_rc ? reg_fail(name, def_rc, "default out of range, clamped") : def_rc;
}

int param_register_float(const char* name, double def, double min, double max, const char* desc) {
    return register_float_impl(name, def, min, max, desc, NULL);
}

int param_register_bool(const char* name, bool def, const char* desc) {
    if (!name_valid(name) || !desc_valid(desc))
        return reg_fail(name, ERR_INVALID_PARAM, "invalid name/desc");
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_BOOL) rc = ERR_TYPE_MISMATCH;
        else if (e->default_value.bool_val != def) rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        pthread_mutex_unlock(&g_mutex);
        return rc ? reg_fail(name, rc, "conflicts with existing registration") : rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return reg_fail(name, ERR_OVERFLOW, "registry full"); }
    e->type = PARAM_BOOL;
    e->default_value.bool_val = def;
    e->current_value.bool_val = def;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return ERR_OK;
}

int param_register_string(const char* name, const char* def, const char* desc) {
    if (!name_valid(name) || !desc_valid(desc) || !string_value_valid(def))
        return reg_fail(name, ERR_INVALID_PARAM, "invalid name/desc/default");
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_STRING) rc = ERR_TYPE_MISMATCH;
        else if (strcmp(e->default_value.str_val, def) != 0) rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        pthread_mutex_unlock(&g_mutex);
        return rc ? reg_fail(name, rc, "conflicts with existing registration") : rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return reg_fail(name, ERR_OVERFLOW, "registry full"); }
    e->type = PARAM_STRING;
    snprintf(e->default_value.str_val, sizeof(e->default_value.str_val), "%s", def);
    snprintf(e->current_value.str_val, sizeof(e->current_value.str_val), "%s", def);
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return ERR_OK;
}

/* 回调账：注册回调即声明 hot 消费；注销（cb=NULL）清账，无轮询账时
 * hot_reload 随之落下，bridge 回执降级 restart-required（R2 修
 * 「注销后仍 applied=hot」假报）。单槽：不同回调抢占 ERR_BUSY。 */
int param_set_callback(const char* name, ParamChangeCallback cb, void* user_data) {
    if (!name) return ERR_INVALID_PARAM;
    /* 与派发串行（R3）：注销/更换先拿派发锁，等在途回调跑完才清账，
     * 返回后无回调再引用旧 user_data。回调内自注销时本线程已持派发
     * 锁（depth>0），跳过获取不自死锁——当前这次回调仍在执行，
     * user_data 须活到本次回调返回（头契约明说）。锁序与 apply_set
     * 一致：dispatch -> g_mutex。
     * 嵌套祖先帧（R4）：目标参数的回调正在本线程派发栈的非栈顶
     * 位置（或同名多份在途）时，注销/更换立即返回会让祖先帧在
     * 调用方释放 user_data 后继续执行——返回 ERR_BUSY 且不生效，
     * 须等派发 unwind 后在回调外重试。与当前状态完全相同的重复
     * 注册是无操作，放行。无关参数的嵌套注销不受影响（本线程持
     * 派发锁，其他线程不可能正在派发它）。 */
    int nested = g_dispatch_depth > 0;
    if (!nested) pthread_mutex_lock(&g_dispatch_mutex);
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = ERR_OK;
    if (!e) {
        rc = ERR_NOT_FOUND;
    } else if (nested &&
               (e->on_change != cb ||
                (cb && e->change_user_data != user_data)) &&
               dispatch_ancestor_frame(name)) {
        fprintf(stderr, "[param] set_callback('%s') from nested callback "
                        "while its callback is an ancestor dispatch frame "
                        "— refusing (ERR_BUSY), retry after dispatch "
                        "unwinds\n", name);
        rc = ERR_BUSY;
    } else if (!cb && e->on_change &&
               e->change_user_data != user_data) {
        /* 注销须出示注册时的 user_data（R6 owner 校验）：随手传
         * NULL 注销别人的回调会把 hot 账打掉、回执降级。注册时
         * user_data=NULL 的回调仍以 NULL 注销（存量口径不变）。 */
        fprintf(stderr, "[param] set_callback('%s', NULL) user_data "
                        "does not match registered owner — refusing "
                        "(ERR_PERM)\n", name);
        rc = ERR_PERM;
    } else if (cb && e->on_change &&
               (e->on_change != cb || e->change_user_data != user_data)) {
        fprintf(stderr, "[param] callback slot for '%s' already occupied, refusing to overwrite\n", name);
        rc = ERR_BUSY;
    } else {
        e->on_change = cb;
        e->change_user_data = cb ? user_data : NULL;
        e->hot_callback = cb != NULL;
        refresh_hot_locked(e);
    }
    pthread_mutex_unlock(&g_mutex);
    if (!nested) pthread_mutex_unlock(&g_dispatch_mutex);
    return rc;
}

/* 真实节点 init：注册 + 声明逐帧轮询一步完成。注册失败已由
 * reg_fail 出声计数；轮询声明只在注册成功（或幂等）时置位，
 * 钳制注册（ERR_INVALID_PARAM 但条目已建）也置位——值在被消费。 */
int param_register_float_hot_owned(const char* name, double def, double min,
                                   double max, const char* desc,
                                   const char* owner, uint64_t* token_out) {
    if (token_out) *token_out = 0;
    if (!hot_owner_valid(owner))
        return reg_fail(name, ERR_INVALID_PARAM, "invalid hot owner");
    int claimable = 0;
    int rc = register_float_impl(name, def, min, max, desc, &claimable);
    /* 只在新建/幂等/钳制时置轮询账；注册冲突（改范围/类型）时不
     * 置——冲突方未必真消费，置了就是假 hot。声明绑 owner 且
     * 幂等（R4/R6）：同 owner 重复 register_hot 返回同一 token
     * 不泄漏；释放须 param_disable_hot_reload_owned 出示 token，
     * 匿名 disable 动不了这份声明。 */
    if (claimable && name) {
        pthread_mutex_lock(&g_mutex);
        ParamEntry* e = find_param(name);
        int crc = e ? hot_claim_acquire_locked(e, owner, token_out)
                    : ERR_NOT_FOUND;
        pthread_mutex_unlock(&g_mutex);
        if (crc != ERR_OK && rc == ERR_OK) rc = crc;
    }
    return rc;
}

int param_register_float_hot(const char* name, double def, double min, double max,
                             const char* desc) {
    /* owner 取参数名前缀（节点名，如 control.pid_kp -> control）；
     * 无前缀时用 "register"。token 不返回——要释放这份声明的
     * 消费方用 owned 版拿 token，或以同 owner 调 owned 版取回。 */
    char owner[PARAM_HOT_OWNER_LEN] = "register";
    if (name) {
        const char* dot = strchr(name, '.');
        if (dot && dot > name &&
            (size_t)(dot - name) < sizeof(owner)) {
            memcpy(owner, name, (size_t)(dot - name));
            owner[dot - name] = '\0';
        }
    }
    return param_register_float_hot_owned(name, def, min, max, desc,
                                          owner, NULL);
}

/* ── Get ─────────────────────────────────────────────────── */

int param_try_get_int(const char* name, int64_t* out) {
    if (!name || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = !e ? ERR_NOT_FOUND
             : e->type != PARAM_INT ? ERR_TYPE_MISMATCH : ERR_OK;
    if (rc == ERR_OK) *out = e->current_value.int_val;
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

int param_try_get_float(const char* name, double* out) {
    if (!name || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = !e ? ERR_NOT_FOUND
             : e->type != PARAM_FLOAT ? ERR_TYPE_MISMATCH : ERR_OK;
    if (rc == ERR_OK) *out = e->current_value.float_val;
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

int param_try_get_bool(const char* name, bool* out) {
    if (!name || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = !e ? ERR_NOT_FOUND
             : e->type != PARAM_BOOL ? ERR_TYPE_MISMATCH : ERR_OK;
    if (rc == ERR_OK) *out = e->current_value.bool_val;
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

int param_try_get_string(const char* name, char* out, size_t out_size) {
    if (!name || !out || out_size == 0) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = !e ? ERR_NOT_FOUND
             : e->type != PARAM_STRING ? ERR_TYPE_MISMATCH : ERR_OK;
    if (rc == ERR_OK && strlen(e->current_value.str_val) >= out_size)
        rc = ERR_OVERFLOW;   /* 缓冲不足报错，不截断冒充完整值 */
    if (rc == ERR_OK) snprintf(out, out_size, "%s", e->current_value.str_val);
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

/* 旧接口：查无此参/类型不符返回 0/false/NULL，与真值不可区分（见头契约）。 */
int64_t param_get_int(const char* name) {
    int64_t v = 0;
    return param_try_get_int(name, &v) == ERR_OK ? v : 0;
}

double param_get_float(const char* name) {
    double v = 0.0;
    return param_try_get_float(name, &v) == ERR_OK ? v : 0.0;
}

bool param_get_bool(const char* name) {
    bool v = false;
    return param_try_get_bool(name, &v) == ERR_OK ? v : false;
}

/* 返回内部指针：并发 SET 时内容可能被改写，新代码用 param_try_get_string。 */
const char* param_get_string(const char* name) {
    if (!name) return NULL;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    const char* p = (e && e->type == PARAM_STRING)
                        ? e->current_value.str_val : NULL;
    pthread_mutex_unlock(&g_mutex);
    return p;
}

/* ── Set (with validation) ──────────────────────────────────
 * param_apply_set 是唯一写路径：派发锁串行化「写值+回调」，回调顺序
 * = 写值顺序；applied 判定与写值同一临界区（g_mutex 内），bridge
 * 回执无 TOCTOU。回调在 g_mutex 外、派发锁内执行：可再读/写参数
 * （嵌套 SET 同线程立即派发），不得阻塞等其他线程 SET。 */

typedef struct {
    ParamChangeCallback cb;
    char       name[PARAM_NAME_LEN];
    ParamValue old_val;
    ParamValue new_val;
    void*      user_data;
} PendingCallback;

int param_apply_set(const char* name, ParamValue val, bool* applied_hot) {
    if (!name) return ERR_INVALID_PARAM;
    if (applied_hot) *applied_hot = false;
    int nested = g_dispatch_depth > 0;
    if (!nested) pthread_mutex_lock(&g_dispatch_mutex);
    g_dispatch_depth++;

    PendingCallback p;
    memset(&p, 0, sizeof(p));
    int rc = ERR_OK;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) {
        rc = ERR_NOT_FOUND;
    } else {
        switch (e->type) {
            case PARAM_INT:
                if (val.int_val < e->min_value.int_val ||
                    val.int_val > e->max_value.int_val) rc = ERR_INVALID_PARAM;
                break;
            case PARAM_FLOAT:
                if (!isfinite(val.float_val) ||
                    val.float_val < e->min_value.float_val ||
                    val.float_val > e->max_value.float_val) rc = ERR_INVALID_PARAM;
                break;
            case PARAM_BOOL:
                break;
            case PARAM_STRING:
                if (!memchr(val.str_val, '\0', sizeof(val.str_val)) ||
                    !string_value_valid(val.str_val)) rc = ERR_INVALID_PARAM;
                break;
            default:
                rc = ERR_TYPE_MISMATCH;
                break;
        }
        if (rc == ERR_OK) {
            p.old_val = e->current_value;
            p.new_val = val;
            e->current_value = val;
            if (applied_hot) *applied_hot = e->hot_reload;
            if (e->on_change && e->hot_callback) {
                p.cb = e->on_change;
                p.user_data = e->change_user_data;
                snprintf(p.name, sizeof(p.name), "%s", e->name);
            }
        }
    }
    pthread_mutex_unlock(&g_mutex);

    if (rc == ERR_OK && p.cb) {
        /* 入派发栈供嵌套注销区分自注销/祖先帧（R4，见栈定义处）。 */
        int pushed = 0;
        if (g_dispatch_stack_len < PARAM_DISPATCH_STACK_MAX) {
            snprintf(g_dispatch_stack[g_dispatch_stack_len],
                     PARAM_NAME_LEN, "%s", p.name);
            g_dispatch_stack_len++;
            pushed = 1;
        } else {
            g_dispatch_stack_overflow++;
        }
        p.cb(p.name, p.old_val, p.new_val, p.user_data);
        if (pushed) g_dispatch_stack_len--;
        else g_dispatch_stack_overflow--;
    }
    g_dispatch_depth--;
    if (!nested) pthread_mutex_unlock(&g_dispatch_mutex);
    return rc;
}

static ParamValue value_int(int64_t v)   { ParamValue x; memset(&x,0,sizeof(x)); x.int_val=v; return x; }
static ParamValue value_float(double v)  { ParamValue x; memset(&x,0,sizeof(x)); x.float_val=v; return x; }
static ParamValue value_bool(bool v)     { ParamValue x; memset(&x,0,sizeof(x)); x.bool_val=v; return x; }

/* 类型化 SET 保留类型检查：条目类型不符 ERR_TYPE_MISMATCH，
 * 不把 int 值按 float 字段硬写。 */
static int set_typed(const char* name, ParamType want, ParamValue val) {
    if (!name) return ERR_INVALID_PARAM;
    ParamEntry copy;
    int rc = param_get_entry_copy_checked(name, &copy, sizeof(ParamEntry),
                                          PARAM_REGISTRY_ABI_VERSION);
    if (rc != ERR_OK) return rc;
    if (copy.type != want) return ERR_TYPE_MISMATCH;
    return param_apply_set(name, val, NULL);
}

int param_set_int(const char* name, int64_t val) {
    return set_typed(name, PARAM_INT, value_int(val));
}

int param_set_float(const char* name, double val) {
    if (!isfinite(val)) return ERR_INVALID_PARAM;
    return set_typed(name, PARAM_FLOAT, value_float(val));
}

int param_set_bool(const char* name, bool val) {
    return set_typed(name, PARAM_BOOL, value_bool(val));
}

int param_set_string(const char* name, const char* val) {
    if (!string_value_valid(val)) return ERR_INVALID_PARAM;
    ParamValue v; memset(&v, 0, sizeof(v));
    snprintf(v.str_val, sizeof(v.str_val), "%s", val);
    return set_typed(name, PARAM_STRING, v);
}

/* ── Query ────────────────────────────────────────────────── */

/* ── ABI 握手（R3）────────────────────────────────────────
 * ParamEntry 按值拷贝/返回的入口全部带 sizeof+版本校验。旧布局
 * 二进制引用的无校验符号（param_get_entry 等）保留导出但显式
 * 拒绝：无法得知调用方缓冲的 entry 尺寸，按新 sizeof 拷贝就是
 * 往旧缓冲溢写——宁可明确失败并点名要求重编。 */
int param_registry_abi_check(int abi_version, size_t entry_size) {
    if (abi_version != PARAM_REGISTRY_ABI_VERSION ||
        entry_size != sizeof(ParamEntry)) {
        fprintf(stderr,
                "[param] ABI mismatch: caller version=%d entry_size=%zu, "
                "registry version=%d entry_size=%zu — rebuild against "
                "current param_registry.h\n",
                abi_version, entry_size, PARAM_REGISTRY_ABI_VERSION,
                sizeof(ParamEntry));
        return ERR_SIZE_MISMATCH;
    }
    return ERR_OK;
}

/* R5 收口：不再返回 registry 内部可变指针（旧实现解锁后返回，
 * 调用方可无锁读撕裂、cast 后改 on_change/user_data 绕过派发锁
 * 与祖先帧门）。改为锁内拷贝到线程本地快照再返回其地址：快照
 * 与 registry 脱钩，改它不影响注册表；指针只保证到本线程下一次
 * param_get_entry 调用为止。新代码仍应优先 param_get_entry_copy
 * （快照寿命由调用方自己管）。仓内无生产调用方用本入口。 */
static __thread ParamEntry g_get_entry_snapshot;

const ParamEntry* param_get_entry_checked(const char* name, size_t entry_size,
                                          int abi_version) {
    if (!name) return NULL;
    if (param_registry_abi_check(abi_version, entry_size) != ERR_OK)
        return NULL;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) g_get_entry_snapshot = *e;
    pthread_mutex_unlock(&g_mutex);
    return e ? &g_get_entry_snapshot : NULL;
}

const ParamEntry* param_get_entry(const char* name) {
    (void)name;
    fprintf(stderr, "[param] param_get_entry called via legacy unchecked "
                    "symbol (stale ParamEntry layout?) — refusing, rebuild "
                    "against current param_registry.h\n");
    return NULL;
}

int param_get_entry_copy_checked(const char* name, ParamEntry* out,
                                 size_t entry_size, int abi_version) {
    if (!name || !out) return ERR_INVALID_PARAM;
    if (param_registry_abi_check(abi_version, entry_size) != ERR_OK)
        return ERR_SIZE_MISMATCH;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) *out = *e;
    pthread_mutex_unlock(&g_mutex);
    return e ? ERR_OK : ERR_NOT_FOUND;
}

int param_get_entry_copy(const char* name, ParamEntry* out) {
    (void)name; (void)out;
    fprintf(stderr, "[param] param_get_entry_copy called via legacy "
                    "unchecked symbol (stale ParamEntry layout?) — "
                    "refusing, rebuild against current param_registry.h\n");
    return ERR_SIZE_MISMATCH;
}

bool param_is_hot_reload(const char* name) {
    if (!name) return false;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    bool hot = e && e->hot_reload;
    pthread_mutex_unlock(&g_mutex);
    return hot;
}

int param_list_all_checked(ParamEntry* buf, int max, size_t entry_size,
                           int abi_version) {
    if (max < 0 || (!buf && max > 0)) return ERR_INVALID_PARAM;
    if (param_registry_abi_check(abi_version, entry_size) != ERR_OK)
        return 0;  /* 旧布局拒绝口径不变（stderr 由 abi_check 点名） */
    pthread_mutex_lock(&g_mutex);
    int total = g_param_count;
    int n = (total < max) ? total : max;
    if (n > 0) memcpy(buf, g_params, (size_t)n * sizeof(ParamEntry));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：>max 截断，NULL/0 探总数（R7/R8） */
}

int param_list_all(ParamEntry* buf, int max) {
    (void)buf; (void)max;
    fprintf(stderr, "[param] param_list_all called via legacy unchecked "
                    "symbol (stale ParamEntry layout?) — refusing, "
                    "rebuild against current param_registry.h\n");
    return 0;
}

int param_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_param_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

/* 轮询账：匿名 enable/disable 引用计数 + owned 声明（R6）。
 * 匿名账每次 enable 一份、配一次 disable，多消费方一份撤销不
 * 误降级；但匿名 disable 只动匿名账——owned 声明（register_hot
 * 与 enable_owned）必须出示 token 释放，任一调用方随手 disable
 * 把别人的声明打掉正是 R5 两席点名的残面。无匿名声明时匿名
 * disable 报错（即使 owned 声明在场），账目对不上必须暴露。 */
int param_enable_hot_reload(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        g_polling_refs[e - g_params]++;
        refresh_hot_locked(e);
    }
    pthread_mutex_unlock(&g_mutex);
    return e ? ERR_OK : ERR_NOT_FOUND;
}

int param_disable_hot_reload(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = ERR_OK;
    if (!e) {
        rc = ERR_NOT_FOUND;
    } else if (g_polling_refs[e - g_params] > 0) {
        g_polling_refs[e - g_params]--;
        refresh_hot_locked(e);
    } else {
        fprintf(stderr, "[param] disable_hot_reload('%s') with no "
                        "anonymous polling claim held — owned claims "
                        "need param_disable_hot_reload_owned(token)\n",
                name);
        rc = ERR_INVALID_PARAM;
    }
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

/* owned 声明：同 owner 幂等返回同一 token；释放出示 token，
 * token 不符 ERR_PERM 且声明保留。owner 名只作账目标识。 */
int param_enable_hot_reload_owned(const char* name, const char* owner,
                                  uint64_t* token_out) {
    if (!name || !hot_owner_valid(owner) || !token_out)
        return ERR_INVALID_PARAM;
    *token_out = 0;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = e ? hot_claim_acquire_locked(e, owner, token_out)
               : ERR_NOT_FOUND;
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

int param_disable_hot_reload_owned(const char* name, uint64_t token) {
    if (!name || token == 0) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    int rc = ERR_PERM;
    if (!e) {
        rc = ERR_NOT_FOUND;
    } else {
        int idx = (int)(e - g_params);
        for (int i = 0; i < PARAM_HOT_MAX_OWNERS; i++) {
            if (g_hot_claims[idx][i].token == token) {
                memset(&g_hot_claims[idx][i], 0, sizeof(HotClaim));
                refresh_hot_locked(e);
                rc = ERR_OK;
                break;
            }
        }
        if (rc != ERR_OK)
            fprintf(stderr, "[param] disable_hot_reload_owned('%s') "
                            "token does not match any claim — "
                            "refusing (ERR_PERM)\n", name);
    }
    pthread_mutex_unlock(&g_mutex);
    return rc;
}

/* ── JSON Export ──────────────────────────────────────────── */

static const char* type_str(ParamType t) {
    switch (t) {
        case PARAM_INT:    return "int";
        case PARAM_FLOAT:  return "float";
        case PARAM_BOOL:   return "bool";
        case PARAM_STRING: return "string";
        default: return "unknown";
    }
}

/* JSON 字符串转义追加：引号/反斜杠/控制字符必须转义，
 * 否则 desc/value 含引号就产出非法 JSON（R2 修）。 */
typedef struct { char* buf; size_t len; size_t cap; int oom; } StrBuf;

static void sb_putn(StrBuf* sb, const char* data, size_t n) {
    if (sb->oom) return;
    if (sb->len + n + 1 > sb->cap) {
        size_t cap = sb->cap ? sb->cap : 1024;
        while (sb->len + n + 1 > cap) cap *= 2;
        char* nb = (char*)realloc(sb->buf, cap);
        if (!nb) { sb->oom = 1; return; }
        sb->buf = nb; sb->cap = cap;
    }
    memcpy(sb->buf + sb->len, data, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

static void sb_puts(StrBuf* sb, const char* data) { sb_putn(sb, data, strlen(data)); }

static void sb_json_string(StrBuf* sb, const char* v) {
    sb_puts(sb, "\"");
    for (const unsigned char* c = (const unsigned char*)v; *c; c++) {
        char esc[8];
        switch (*c) {
            case '"':  sb_puts(sb, "\\\""); break;
            case '\\': sb_puts(sb, "\\\\"); break;
            case '\n': sb_puts(sb, "\\n"); break;
            case '\r': sb_puts(sb, "\\r"); break;
            case '\t': sb_puts(sb, "\\t"); break;
            default:
                if (*c < 0x20) {
                    snprintf(esc, sizeof(esc), "\\u%04x", *c);
                    sb_puts(sb, esc);
                } else {
                    sb_putn(sb, (const char*)c, 1);
                }
        }
    }
    sb_puts(sb, "\"");
}

char* param_export_json(void) {
    /* 先锁内快照再格式化，避免持锁做 realloc/拼接。 */
    ParamEntry* snap = (ParamEntry*)malloc(sizeof(ParamEntry) * PARAM_MAX_ENTRIES);
    if (!snap) return NULL;
    int n = param_list_all_checked(snap, PARAM_MAX_ENTRIES,
                                   sizeof(ParamEntry),
                                   PARAM_REGISTRY_ABI_VERSION);

    StrBuf sb = {0};
    sb_puts(&sb, "[");
    for (int i = 0; i < n; i++) {
        ParamEntry* e = &snap[i];
        char num[64];
        if (i > 0) sb_puts(&sb, ",");
        sb_puts(&sb, "{\"name\":");
        sb_json_string(&sb, e->name);
        sb_puts(&sb, ",\"type\":");
        sb_json_string(&sb, type_str(e->type));
        sb_puts(&sb, ",\"value\":");
        switch (e->type) {
            case PARAM_INT:
                snprintf(num, sizeof(num), "%lld", (long long)e->current_value.int_val);
                sb_json_string(&sb, num);
                break;
            case PARAM_FLOAT:
                snprintf(num, sizeof(num), "%.17g", e->current_value.float_val);
                sb_json_string(&sb, num);
                break;
            case PARAM_BOOL:
                sb_json_string(&sb, e->current_value.bool_val ? "true" : "false");
                break;
            case PARAM_STRING:
                sb_json_string(&sb, e->current_value.str_val);
                break;
            default:
                sb_json_string(&sb, "?");
                break;
        }
        sb_puts(&sb, ",\"desc\":");
        sb_json_string(&sb, e->description);
        sb_puts(&sb, ",\"hot_reload\":");
        sb_puts(&sb, e->hot_reload ? "true" : "false");
        sb_puts(&sb, "}");
    }
    sb_puts(&sb, "]");
    free(snap);
    if (sb.oom) { free(sb.buf); return NULL; }
    return sb.buf;
}
