/**
 * param_registry.c — 参数系统实现
 *
 * 生效契约见 param_registry.h：hot 参数 SET 后回调（锁外）/轮询真生效，
 * 非 hot 参数只记录不保证消费；注册冲突、改类型、越界 default、NaN、
 * 超长字符串一律报错，不静默覆盖/截断冒充成功。
 */

#include "param_registry.h"
#include "error_codes.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>

static ParamEntry    g_params[PARAM_MAX_ENTRIES];
static int           g_param_count = 0;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;

static ParamEntry* find_param(const char* name) {
    for (int i = 0; i < g_param_count; i++)
        if (strcmp(g_params[i].name, name) == 0) return &g_params[i];
    return NULL;
}

static ParamEntry* create_param(const char* name) {
    if (g_param_count >= PARAM_MAX_ENTRIES) return NULL;
    ParamEntry* e = &g_params[g_param_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, PARAM_NAME_LEN, "%s", name);
    e->registered = true;
    return e;
}

static bool name_valid(const char* name) {
    return name && name[0] && strlen(name) < PARAM_NAME_LEN;
}

/* ── Register ──────────────────────────────────────────────
 * 同名同类型同 default/min/max：幂等，保留 current_value（节点 re-init
 * 或 bootstrap 预置值不被代码默认值盖掉）。
 * 同名改类型 / 改 default/min/max：ERR_TYPE_MISMATCH / ERR_INVALID_PARAM，
 * 不静默覆盖——两个模块抢同一参数名必须在注册期暴露。 */

int param_register_int(const char* name, int64_t def, int64_t min, int64_t max, const char* desc) {
    if (!name_valid(name) || min > max) return ERR_INVALID_PARAM;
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
        return rc == ERR_OK ? def_rc : rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_OVERFLOW; }
    e->type = PARAM_INT;
    e->default_value.int_val = def;
    e->current_value.int_val = def;
    e->min_value.int_val = min;
    e->max_value.int_val = max;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return def_rc;
}

int param_register_float(const char* name, double def, double min, double max, const char* desc) {
    if (!name_valid(name) || !isfinite(def) || !isfinite(min) || !isfinite(max) ||
        min > max)
        return ERR_INVALID_PARAM;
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
        pthread_mutex_unlock(&g_mutex);
        return rc == ERR_OK ? def_rc : rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_OVERFLOW; }
    e->type = PARAM_FLOAT;
    e->default_value.float_val = def;
    e->current_value.float_val = def;
    e->min_value.float_val = min;
    e->max_value.float_val = max;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return def_rc;
}

int param_register_bool(const char* name, bool def, const char* desc) {
    if (!name_valid(name)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_BOOL) rc = ERR_TYPE_MISMATCH;
        else if (e->default_value.bool_val != def) rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        pthread_mutex_unlock(&g_mutex);
        return rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_OVERFLOW; }
    e->type = PARAM_BOOL;
    e->default_value.bool_val = def;
    e->current_value.bool_val = def;
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return ERR_OK;
}

int param_register_string(const char* name, const char* def, const char* desc) {
    if (!name_valid(name) || !def || strlen(def) >= sizeof(((ParamValue*)0)->str_val))
        return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) {
        int rc = ERR_OK;
        if (e->type != PARAM_STRING) rc = ERR_TYPE_MISMATCH;
        else if (strcmp(e->default_value.str_val, def) != 0) rc = ERR_INVALID_PARAM;
        else if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
        pthread_mutex_unlock(&g_mutex);
        return rc;
    }
    e = create_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_OVERFLOW; }
    e->type = PARAM_STRING;
    snprintf(e->default_value.str_val, sizeof(e->default_value.str_val), "%s", def);
    snprintf(e->current_value.str_val, sizeof(e->current_value.str_val), "%s", def);
    if (desc) snprintf(e->description, PARAM_DESC_LEN, "%s", desc);
    pthread_mutex_unlock(&g_mutex);
    return ERR_OK;
}

/* 注册回调即声明 hot 消费：自动置 hot_reload，SET 后回调在锁外调用。 */
int param_set_callback(const char* name, ParamChangeCallback cb, void* user_data) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_NOT_FOUND; }
    e->on_change = cb;
    e->change_user_data = user_data;
    if (cb) e->hot_reload = true;
    pthread_mutex_unlock(&g_mutex);
    return ERR_OK;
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
 * 值在锁内写入；回调在解锁后调用，回调里再读/写参数不自死锁。 */

typedef struct {
    ParamChangeCallback cb;
    char       name[PARAM_NAME_LEN];
    ParamValue old_val;
    ParamValue new_val;
    void*      user_data;
} PendingCallback;

static void fire_callback(const PendingCallback* p) {
    if (p->cb) p->cb(p->name, p->old_val, p->new_val, p->user_data);
}

/* 调用方持锁。写入新值并把待发回调拷出，解锁后 fire_callback。 */
static void apply_locked(ParamEntry* e, ParamValue new_val, PendingCallback* p) {
    memset(p, 0, sizeof(*p));
    p->old_val = e->current_value;
    p->new_val = new_val;
    e->current_value = new_val;
    if (e->on_change && e->hot_reload) {
        p->cb = e->on_change;
        p->user_data = e->change_user_data;
        snprintf(p->name, sizeof(p->name), "%s", e->name);
    }
}

int param_set_int(const char* name, int64_t val) {
    if (!name) return ERR_INVALID_PARAM;
    PendingCallback p;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_NOT_FOUND; }
    if (e->type != PARAM_INT) { pthread_mutex_unlock(&g_mutex); return ERR_TYPE_MISMATCH; }
    if (val < e->min_value.int_val || val > e->max_value.int_val) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_INVALID_PARAM;
    }
    ParamValue v; memset(&v, 0, sizeof(v)); v.int_val = val;
    apply_locked(e, v, &p);
    pthread_mutex_unlock(&g_mutex);
    fire_callback(&p);
    return ERR_OK;
}

int param_set_float(const char* name, double val) {
    if (!name || !isfinite(val)) return ERR_INVALID_PARAM;
    PendingCallback p;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_NOT_FOUND; }
    if (e->type != PARAM_FLOAT) { pthread_mutex_unlock(&g_mutex); return ERR_TYPE_MISMATCH; }
    if (val < e->min_value.float_val || val > e->max_value.float_val) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_INVALID_PARAM;
    }
    ParamValue v; memset(&v, 0, sizeof(v)); v.float_val = val;
    apply_locked(e, v, &p);
    pthread_mutex_unlock(&g_mutex);
    fire_callback(&p);
    return ERR_OK;
}

int param_set_bool(const char* name, bool val) {
    if (!name) return ERR_INVALID_PARAM;
    PendingCallback p;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_NOT_FOUND; }
    if (e->type != PARAM_BOOL) { pthread_mutex_unlock(&g_mutex); return ERR_TYPE_MISMATCH; }
    ParamValue v; memset(&v, 0, sizeof(v)); v.bool_val = val;
    apply_locked(e, v, &p);
    pthread_mutex_unlock(&g_mutex);
    fire_callback(&p);
    return ERR_OK;
}

int param_set_string(const char* name, const char* val) {
    if (!name || !val || strlen(val) >= sizeof(((ParamValue*)0)->str_val))
        return ERR_INVALID_PARAM;   /* 超长报错，不截断冒充成功 */
    PendingCallback p;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (!e) { pthread_mutex_unlock(&g_mutex); return ERR_NOT_FOUND; }
    if (e->type != PARAM_STRING) { pthread_mutex_unlock(&g_mutex); return ERR_TYPE_MISMATCH; }
    ParamValue v; memset(&v, 0, sizeof(v));
    snprintf(v.str_val, sizeof(v.str_val), "%s", val);
    apply_locked(e, v, &p);
    pthread_mutex_unlock(&g_mutex);
    fire_callback(&p);
    return ERR_OK;
}

/* ── Query ────────────────────────────────────────────────── */

/* 返回内部指针（兼容旧调用方）；并发读方用 param_get_entry_copy。 */
const ParamEntry* param_get_entry(const char* name) {
    if (!name) return NULL;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    pthread_mutex_unlock(&g_mutex);
    return e;
}

int param_get_entry_copy(const char* name, ParamEntry* out) {
    if (!name || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) *out = *e;
    pthread_mutex_unlock(&g_mutex);
    return e ? ERR_OK : ERR_NOT_FOUND;
}

bool param_is_hot_reload(const char* name) {
    if (!name) return false;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    bool hot = e && e->hot_reload;
    pthread_mutex_unlock(&g_mutex);
    return hot;
}

int param_list_all(ParamEntry* buf, int max) {
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int n = (g_param_count < max) ? g_param_count : max;
    memcpy(buf, g_params, (size_t)n * sizeof(ParamEntry));
    pthread_mutex_unlock(&g_mutex);
    return n;
}

int param_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_param_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

/* 声明逐帧轮询消费：SET 后下一帧 param_get_* 读到新值，bridge 回 applied=hot。 */
int param_enable_hot_reload(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    ParamEntry* e = find_param(name);
    if (e) e->hot_reload = true;
    pthread_mutex_unlock(&g_mutex);
    return e ? ERR_OK : ERR_NOT_FOUND;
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

char* param_export_json(void) {
    size_t sz = 8192;
    char* buf = (char*)malloc(sz);
    if (!buf) return NULL;
    int off = snprintf(buf, sz, "[");

    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_param_count; i++) {
        ParamEntry* e = &g_params[i];
        if ((size_t)off + 256 >= sz) {
            sz *= 2;
            char* nb = (char*)realloc(buf, sz);
            if (!nb) { free(buf); pthread_mutex_unlock(&g_mutex); return NULL; }
            buf = nb;
        }

        const char* cur_str = "";
        char cur_buf[64];
        switch (e->type) {
            case PARAM_INT:    snprintf(cur_buf, 64, "%ld", (long)e->current_value.int_val); cur_str = cur_buf; break;
            case PARAM_FLOAT:  snprintf(cur_buf, 64, "%.1f", e->current_value.float_val); cur_str = cur_buf; break;
            case PARAM_BOOL:   cur_str = e->current_value.bool_val ? "true" : "false"; break;
            case PARAM_STRING: cur_str = e->current_value.str_val; break;
            default: cur_str = "?"; break;
        }

        off += snprintf(buf + off, sz - (size_t)off,
            "%s{\"name\":\"%s\",\"type\":\"%s\",\"value\":\"%s\",\"desc\":\"%s\",\"hot_reload\":%s}",
            i > 0 ? "," : "", e->name, type_str(e->type), cur_str, e->description,
            e->hot_reload ? "true" : "false");
    }
    pthread_mutex_unlock(&g_mutex);

    off += snprintf(buf + off, sz - (size_t)off, "]");
    return buf;
}
