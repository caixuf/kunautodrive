/**
 * flow_registry.c — 统一注册中心实现
 *
 * 把 msg_schema / serializer / task_manager / process_manager 的
 * 元信息统一管理，提供 JSON 导出供 flowctl / dashboard 使用。
 */

#include "flow_registry.h"
#include "param_registry.h"
#include "error_codes.h"
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>

/* ── 全局注册表 ──────────────────────────────────────────── */

static TaskMeta     g_tasks[FLOW_REGISTRY_MAX_TASKS];
static int          g_task_count = 0;

static TopicMeta    g_topics[FLOW_REGISTRY_MAX_TOPICS];
static int          g_topic_count = 0;

static PluginMeta   g_plugins[FLOW_REGISTRY_MAX_PLUGINS];
static int          g_plugin_count = 0;

static FlowSchemaEntry g_schemas[FLOW_REGISTRY_MAX_TOPICS];
static int          g_schema_count = 0;

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;


/* ── 重名注册契约（R6）──────────────────────────────────────
 * 与 param 注册同口径：同名同身份幂等；未指定字段（NULL/空/
 * type_id=0/qos 全零）可补齐；已指定字段冲突返回 ERR_BUSY 且
 * 保留原条目、stderr 点名——不再静默覆盖改类型/改插件/改
 * schema。description 是展示元数据，最后写入者胜（明说）。
 * serializer 类型缓存是 serializer 注册表的镜像，权威在
 * serializer 侧，本表只跟随通知、不独立判定冲突。 */
static bool str_unspecified(const char* v) { return !v || !v[0]; }

/* 身份列表比对：new 为 NULL/空 = 未指定（可保留旧值）；
 * old 为空而 new 非空 = 补齐；两者非空须逐项相同。返回
 * 0=一致或可补齐（*fill=1 表示需写入 new），-1=冲突。 */
static int io_list_check(char old_list[][FLOW_REGISTRY_NAME_LEN],
                         int old_count, const char** new_list,
                         int* fill) {
    *fill = 0;
    int new_count = 0;
    if (new_list) while (new_list[new_count]) new_count++;
    if (new_count == 0) return 0;
    if (new_count > FLOW_REGISTRY_MAX_IO) return -1;
    for (int i = 0; i < new_count; i++)
        if (strlen(new_list[i]) >= FLOW_REGISTRY_NAME_LEN) return -1;
    if (old_count == 0) { *fill = 1; return 0; }
    if (old_count != new_count) return -1;
    for (int i = 0; i < new_count; i++)
        if (strcmp(old_list[i], new_list[i]) != 0) return -1;
    return 0;
}

/* 列表形态校验（R7）：新注册与重名补齐同口径——超量/超长条目
 * 拒绝不截断。校验在锁前做，拒绝不留副作用、注册表仍可用。 */
static int io_list_validate(const char** list) {
    if (!list) return 0;
    int n = 0;
    while (list[n]) {
        if (n >= FLOW_REGISTRY_MAX_IO) return -1;
        /* 空条目是无身份条目（R8）：注册成功却查无此名，
         * 与空 name 同口径拒绝，不静默登记。 */
        if (!list[n][0] || strlen(list[n]) >= FLOW_REGISTRY_NAME_LEN)
            return -1;
        n++;
    }
    return 0;
}

/* list 入参口径（R8，snprintf 式）：max<0 或 buf=NULL 且 max>0
 * 是调用错误，返回 ERR_INVALID_PARAM；buf=NULL,max=0（或
 * buf 非空,max=0）是探总数，只返回总数不写入——旧实现一律
 * 返回 0，与「表为空」不可区分，先查总数再分配的惯用法不成立。 */
static int list_args_invalid(const void* buf, int max) {
    return max < 0 || (!buf && max > 0);
}

/* 有界拷贝（展示字段截断是既有口径，如 param description
 * 256→FlowParamMeta 128；不用 snprintf %s 免 format-truncation
 * 警告噪声，截断点与旧实现一致）。 */
static void copy_str_bounded(char* dst, size_t dst_size, const char* src) {
    if (dst_size == 0) return;
    size_t n = strlen(src);
    if (n >= dst_size) n = dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void io_list_fill(char list[][FLOW_REGISTRY_NAME_LEN], int* count,
                         const char** src) {
    *count = 0;
    if (!src) return;
    for (int i = 0; src[i] && *count < FLOW_REGISTRY_MAX_IO; i++)
        snprintf(list[(*count)++], FLOW_REGISTRY_NAME_LEN, "%s", src[i]);
}

static int registry_conflict(const char* kind, const char* name,
                             const char* field) {
    fprintf(stderr, "[flow_registry] %s '%s' already registered with "
                    "different %s — refusing to overwrite (ERR_BUSY)\n",
            kind, name, field);
    return ERR_BUSY;
}

/* ══════════════════════════════════════════════════════════ */
/* Task Registry                                              */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_register_task(const char* name, const char* description,
                                const char* plugin,
                                const char** inputs,
                                const char** outputs,
                                const char** params) {
    if (!name || !name[0]) return ERR_INVALID_PARAM;

    /* 校验全在锁前（R7）：旧实现锁内超长 return 不解锁，拒绝一次
     * 注册表永久挂死；新注册列表此前不校验、静默截断到 8 项/63
     * 字符，与头文件「超长拒绝不截断」差一格，现与重名路径同口径。 */
    if (strlen(name) >= FLOW_REGISTRY_NAME_LEN ||
        (description && strlen(description) >= 256) ||
        (plugin && strlen(plugin) >= FLOW_REGISTRY_PATH_LEN) ||
        io_list_validate(inputs) < 0 ||
        io_list_validate(outputs) < 0 ||
        io_list_validate(params) < 0)
        return ERR_INVALID_PARAM;

    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_task_count; i++) {
        if (strcmp(g_tasks[i].name, name) == 0) {
            TaskMeta* t = &g_tasks[i];
            int fill_in = 0, fill_out = 0, fill_param = 0;
            const char* bad = NULL;
            if (!str_unspecified(plugin) && !str_unspecified(t->plugin) &&
                strcmp(t->plugin, plugin) != 0) bad = "plugin";
            else if (io_list_check(t->inputs, t->input_count, inputs,
                                   &fill_in) < 0) bad = "inputs";
            else if (io_list_check(t->outputs, t->output_count, outputs,
                                   &fill_out) < 0) bad = "outputs";
            else if (io_list_check(t->params, t->param_count, params,
                                   &fill_param) < 0) bad = "params";
            if (bad) {
                pthread_mutex_unlock(&g_mutex);
                return registry_conflict("task", name, bad);
            }
            if (description)
                snprintf(t->description, 256, "%s", description);
            if (!str_unspecified(plugin) && str_unspecified(t->plugin))
                snprintf(t->plugin, FLOW_REGISTRY_PATH_LEN, "%s", plugin);
            if (fill_in) io_list_fill(t->inputs, &t->input_count, inputs);
            if (fill_out) io_list_fill(t->outputs, &t->output_count, outputs);
            if (fill_param) io_list_fill(t->params, &t->param_count, params);
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }

    if (g_task_count >= FLOW_REGISTRY_MAX_TASKS) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_OVERFLOW;
    }

    TaskMeta* t = &g_tasks[g_task_count++];
    memset(t, 0, sizeof(*t));
    snprintf(t->name, FLOW_REGISTRY_NAME_LEN, "%s", name);
    if (description) snprintf(t->description, 256, "%s", description);
    if (plugin) snprintf(t->plugin, FLOW_REGISTRY_PATH_LEN, "%s", plugin);

    io_list_fill(t->inputs, &t->input_count, inputs);
    io_list_fill(t->outputs, &t->output_count, outputs);
    io_list_fill(t->params, &t->param_count, params);

    t->registered = true;
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

const TaskMeta* flow_registry_get_task(const char* name) {
    if (!name) return NULL;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_task_count; i++)
        if (strcmp(g_tasks[i].name, name) == 0) {
            pthread_mutex_unlock(&g_mutex);
            return &g_tasks[i];
        }
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

int flow_registry_list_tasks(TaskMeta* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    int total = g_task_count;
    int n = (total < max) ? total : max;
    if (n > 0) memcpy(buf, g_tasks, (size_t)n * sizeof(TaskMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：>max 截断，NULL/0 探总数（R7/R8） */
}

int flow_registry_task_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_task_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

int flow_registry_topic_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_topic_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

int flow_registry_plugin_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_plugin_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

/* ══════════════════════════════════════════════════════════ */
/* Topic Registry                                             */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_register_topic(const char* name, uint32_t type_id,
                                 const TopicQos* qos) {
    if (!name || !name[0]) return ERR_INVALID_PARAM;

    if (strlen(name) >= FLOW_REGISTRY_NAME_LEN)
        return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_topic_count; i++) {
        if (strcmp(g_topics[i].name, name) == 0) {
            TopicMeta* t = &g_topics[i];
            /* type_id=0 / qos=NULL 或全零 = 未指定，可补齐；
             * 已指定且不同 = 冲突（launcher 以 0/NULL 登记
             * topic 名不覆盖真实类型/QoS）。 */
            bool qos_specified = qos && (qos->depth != 0 ||
                qos->policy != 0 || qos->reliability != 0 ||
                qos->deadline_ms != 0 || qos->lifespan_ms != 0 ||
                qos->transport != 0);
            bool old_qos_specified = t->qos.depth != 0 ||
                t->qos.policy != 0 || t->qos.reliability != 0 ||
                t->qos.deadline_ms != 0 || t->qos.lifespan_ms != 0 ||
                t->qos.transport != 0;
            const char* bad = NULL;
            if (type_id != 0 && t->type_id != 0 &&
                t->type_id != type_id) bad = "type_id";
            else if (qos_specified && old_qos_specified &&
                     memcmp(&t->qos, qos, sizeof(TopicQos)) != 0)
                bad = "qos";
            if (bad) {
                pthread_mutex_unlock(&g_mutex);
                return registry_conflict("topic", name, bad);
            }
            if (type_id != 0 && t->type_id == 0) t->type_id = type_id;
            if (qos_specified && !old_qos_specified) t->qos = *qos;
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }

    if (g_topic_count >= FLOW_REGISTRY_MAX_TOPICS) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_OVERFLOW;
    }

    TopicMeta* t = &g_topics[g_topic_count++];
    memset(t, 0, sizeof(*t));
    snprintf(t->name, FLOW_REGISTRY_NAME_LEN, "%s", name);
    t->type_id = type_id;
    if (qos) t->qos = *qos;
    t->registered = true;
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

const TopicMeta* flow_registry_get_topic(const char* name) {
    if (!name) return NULL;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_topic_count; i++)
        if (strcmp(g_topics[i].name, name) == 0) {
            pthread_mutex_unlock(&g_mutex);
            return &g_topics[i];
        }
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

int flow_registry_list_topics(TopicMeta* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    int total = g_topic_count;
    int n = (total < max) ? total : max;
    if (n > 0) memcpy(buf, g_topics, (size_t)n * sizeof(TopicMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：>max 截断，NULL/0 探总数（R7/R8） */
}

/* ══════════════════════════════════════════════════════════ */
/* Type Registry (wraps existing serializer)                  */
/* ══════════════════════════════════════════════════════════ */

/* Lightweight type metadata cache — populated by serializer notifications */
#define FLOW_REGISTRY_MAX_TYPES 128
static struct {
    char     type_name[64];
    uint32_t type_id;
    size_t   struct_size;
} g_type_cache[FLOW_REGISTRY_MAX_TYPES];
static int g_type_cache_count = 0;
/* 缓存满丢弃的不同类型（R8）：按 type_id（id=0 时按名）去重登记，
 * 同一被丢弃类型重复通知不重复计数——旧实现每次通知 +1，
 * type_count/list_types/export summary 三账对不上（R7 两席）。
 * 登记表动态增长（不同类型数本身有界于 serializer 表）；
 * realloc 失败时落入 unremembered 计数并出声，不静默。 */
static struct {
    char     type_name[64];
    uint32_t type_id;
}* g_type_dropped = NULL;
static int g_type_dropped_count = 0;
static int g_type_dropped_cap = 0;
static int g_type_dropped_unremembered = 0;

static int type_identity_match(uint32_t a_id, const char* a_name,
                               uint32_t b_id, const char* b_name) {
    if (a_id != 0 && b_id != 0) return a_id == b_id;
    return strcmp(a_name, b_name) == 0;
}

int flow_registry_register_type(const TypeRegistryEntry* entry) {
    return serializer_register_type(entry);
}

void flow_registry_on_type_registered(const TypeRegistryEntry* entry) {
    if (!entry || !entry->type_name[0]) {
        fprintf(stderr, "[flow_registry] WARN type registration "
                        "notification without a name — not cached\n");
        return;
    }
    char name[sizeof(g_type_cache[0].type_name)];
    if (strlen(entry->type_name) >= sizeof(name))
        fprintf(stderr, "[flow_registry] WARN type name '%s' exceeds "
                        "cache name buffer — cached truncated\n",
                entry->type_name);
    snprintf(name, sizeof(name), "%s", entry->type_name);
    pthread_mutex_lock(&g_mutex);
    /* Avoid duplicates (identity: type_id, name when id unspecified) */
    for (int i = 0; i < g_type_cache_count; i++) {
        if (type_identity_match(g_type_cache[i].type_id,
                                g_type_cache[i].type_name,
                                entry->type_id, name)) {
            snprintf(g_type_cache[i].type_name,
                     sizeof(g_type_cache[i].type_name), "%s", name);
            if (entry->type_id != 0)
                g_type_cache[i].type_id = entry->type_id;
            g_type_cache[i].struct_size = entry->struct_size;
            pthread_mutex_unlock(&g_mutex);
            return;
        }
    }
    if (g_type_cache_count < FLOW_REGISTRY_MAX_TYPES) {
        int i = g_type_cache_count++;
        snprintf(g_type_cache[i].type_name,
                 sizeof(g_type_cache[i].type_name), "%s", name);
        g_type_cache[i].type_id      = entry->type_id;
        g_type_cache[i].struct_size  = entry->struct_size;
        pthread_mutex_unlock(&g_mutex);
        return;
    }
    /* 缓存满：不同类型只记一次（R8），重复通知不重复计数、不刷屏。 */
    for (int i = 0; i < g_type_dropped_count; i++) {
        if (type_identity_match(g_type_dropped[i].type_id,
                                g_type_dropped[i].type_name,
                                entry->type_id, name)) {
            pthread_mutex_unlock(&g_mutex);
            return;
        }
    }
    if (g_type_dropped_count >= g_type_dropped_cap) {
        int cap = g_type_dropped_cap ? g_type_dropped_cap * 2 : 16;
        void* grown = realloc(g_type_dropped,
                              (size_t)cap * sizeof(*g_type_dropped));
        if (!grown) {
            g_type_dropped_unremembered++;
            int unremembered = g_type_dropped_unremembered;
            pthread_mutex_unlock(&g_mutex);
            fprintf(stderr, "[flow_registry] WARN type cache full (%d) "
                            "and dropped-type registry out of memory — "
                            "type '%s' not cached (unremembered=%d)\n",
                    FLOW_REGISTRY_MAX_TYPES, name, unremembered);
            return;
        }
        g_type_dropped = grown;
        g_type_dropped_cap = cap;
    }
    int i = g_type_dropped_count++;
    snprintf(g_type_dropped[i].type_name,
             sizeof(g_type_dropped[i].type_name), "%s", name);
    g_type_dropped[i].type_id = entry->type_id;
    int dropped = g_type_dropped_count + g_type_dropped_unremembered;
    pthread_mutex_unlock(&g_mutex);
    fprintf(stderr, "[flow_registry] WARN type cache full (%d), "
                    "type '%s' not cached for export "
                    "(distinct dropped=%d)\n",
            FLOW_REGISTRY_MAX_TYPES, name, dropped);
}

/* 类型三账同口径（R8）：type_count == list_types 返回值 ==
 * export summary.types == types 数组长度，均为缓存内可导出条数；
 * 缓存外不同类型数单列 flow_registry_type_dropped_count /
 * summary.types_dropped。旧口径 type_count 含 dropped、
 * list 只报缓存、summary 又含 dropped，三处三个数。 */
int flow_registry_type_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_type_cache_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

int flow_registry_type_dropped_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_type_dropped_count + g_type_dropped_unremembered;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

int flow_registry_list_types(FlowTypeMeta* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    int total = g_type_cache_count;
    int n = (total < max) ? total : max;
    for (int i = 0; i < n; i++) {
        size_t len = strlen(g_type_cache[i].type_name);
        if (len >= sizeof(buf[i].name)) len = sizeof(buf[i].name) - 1;
        memcpy(buf[i].name, g_type_cache[i].type_name, len);
        buf[i].name[len] = '\0';
        buf[i].type_id     = g_type_cache[i].type_id;
        buf[i].struct_size = g_type_cache[i].struct_size;
    }
    pthread_mutex_unlock(&g_mutex);
    return total;  /* >max 即截断，NULL/0 探总数（R7/R8） */
}

/* ══════════════════════════════════════════════════════════ */
/* Schema Registry (bridges msg_schema)                       */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_register_schema(const char* topic, size_t struct_size,
                                  const char* type_name) {
    if (!topic || !topic[0] || !type_name || !type_name[0] ||
        struct_size == 0) return ERR_INVALID_PARAM;

    if (strlen(topic) >= sizeof(g_schemas[0].topic) ||
        strlen(type_name) >= sizeof(g_schemas[0].type_name))
        return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_schema_count; i++) {
        if (strcmp(g_schemas[i].topic, topic) == 0) {
            if (g_schemas[i].struct_size != struct_size ||
                strcmp(g_schemas[i].type_name, type_name) != 0) {
                pthread_mutex_unlock(&g_mutex);
                return registry_conflict("schema", topic,
                                         "struct_size/type_name");
            }
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }
    if (g_schema_count >= FLOW_REGISTRY_MAX_TOPICS) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_OVERFLOW;
    }
    FlowSchemaEntry* s = &g_schemas[g_schema_count++];
    memset(s, 0, sizeof(*s));
    snprintf(s->topic, sizeof(s->topic), "%s", topic);
    s->struct_size = struct_size;
    snprintf(s->type_name, sizeof(s->type_name), "%s", type_name);
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

const FlowSchemaEntry* flow_registry_get_schema(const char* topic) {
    if (!topic) return NULL;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_schema_count; i++)
        if (strcmp(g_schemas[i].topic, topic) == 0) {
            pthread_mutex_unlock(&g_mutex);
            return &g_schemas[i];
        }
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

int flow_registry_list_schemas(FlowSchemaEntry* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    int total = g_schema_count;
    int n = (total < max) ? total : max;
    if (n > 0) memcpy(buf, g_schemas, (size_t)n * sizeof(FlowSchemaEntry));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：>max 截断，NULL/0 探总数（R7/R8） */
}

int flow_registry_schema_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_schema_count;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

/* ══════════════════════════════════════════════════════════ */
/* Plugin Registry                                            */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_register_plugin(const char* name, const char* path,
                                  const char** tasks, const char** types) {
    if (!name || !name[0]) return ERR_INVALID_PARAM;

    if (strlen(name) >= FLOW_REGISTRY_NAME_LEN ||
        (path && strlen(path) >= FLOW_REGISTRY_PATH_LEN) ||
        io_list_validate(tasks) < 0 ||
        io_list_validate(types) < 0)
        return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_plugin_count; i++) {
        if (strcmp(g_plugins[i].name, name) == 0) {
            PluginMeta* pl = &g_plugins[i];
            int fill_tasks = 0, fill_types = 0;
            const char* bad = NULL;
            if (!str_unspecified(path) && !str_unspecified(pl->path) &&
                strcmp(pl->path, path) != 0) bad = "path";
            else if (io_list_check(pl->tasks, pl->task_count, tasks,
                                   &fill_tasks) < 0) bad = "tasks";
            else if (io_list_check(pl->types, pl->type_count, types,
                                   &fill_types) < 0) bad = "types";
            if (bad) {
                pthread_mutex_unlock(&g_mutex);
                return registry_conflict("plugin", name, bad);
            }
            if (!str_unspecified(path) && str_unspecified(pl->path))
                snprintf(pl->path, FLOW_REGISTRY_PATH_LEN, "%s", path);
            if (fill_tasks) io_list_fill(pl->tasks, &pl->task_count, tasks);
            if (fill_types) io_list_fill(pl->types, &pl->type_count, types);
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }

    if (g_plugin_count >= FLOW_REGISTRY_MAX_PLUGINS) {
        pthread_mutex_unlock(&g_mutex);
        return ERR_OVERFLOW;
    }

    PluginMeta* p = &g_plugins[g_plugin_count++];
    memset(p, 0, sizeof(*p));
    snprintf(p->name, FLOW_REGISTRY_NAME_LEN, "%s", name);
    if (path) snprintf(p->path, FLOW_REGISTRY_PATH_LEN, "%s", path);
    io_list_fill(p->tasks, &p->task_count, tasks);
    io_list_fill(p->types, &p->type_count, types);
    p->registered = true;
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

const PluginMeta* flow_registry_get_plugin(const char* name) {
    if (!name) return NULL;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_plugin_count; i++)
        if (strcmp(g_plugins[i].name, name) == 0) {
            pthread_mutex_unlock(&g_mutex);
            return &g_plugins[i];
        }
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

int flow_registry_list_plugins(PluginMeta* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    int total = g_plugin_count;
    int n = (total < max) ? total : max;
    if (n > 0) memcpy(buf, g_plugins, (size_t)n * sizeof(PluginMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：>max 截断，NULL/0 探总数（R7/R8） */
}

/* ══════════════════════════════════════════════════════════ */
/* Unregister                                                  */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_unregister_task(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_task_count; i++) {
        if (strcmp(g_tasks[i].name, name) == 0) {
            if (i < g_task_count - 1)
                memmove(&g_tasks[i], &g_tasks[i+1],
                        (size_t)(g_task_count - i - 1) * sizeof(TaskMeta));
            g_task_count--;
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_mutex);
    return ERR_NOT_FOUND;
}

int flow_registry_unregister_topic(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_topic_count; i++) {
        if (strcmp(g_topics[i].name, name) == 0) {
            if (i < g_topic_count - 1)
                memmove(&g_topics[i], &g_topics[i+1],
                        (size_t)(g_topic_count - i - 1) * sizeof(TopicMeta));
            g_topic_count--;
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_mutex);
    return ERR_NOT_FOUND;
}

int flow_registry_unregister_plugin(const char* name) {
    if (!name) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&g_mutex);
    for (int i = 0; i < g_plugin_count; i++) {
        if (strcmp(g_plugins[i].name, name) == 0) {
            if (i < g_plugin_count - 1)
                memmove(&g_plugins[i], &g_plugins[i+1],
                        (size_t)(g_plugin_count - i - 1) * sizeof(PluginMeta));
            g_plugin_count--;
            pthread_mutex_unlock(&g_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_mutex);
    return ERR_NOT_FOUND;
}

/* ══════════════════════════════════════════════════════════ */
/* Summary                                                    */
/* ══════════════════════════════════════════════════════════ */

/* ── Param bridge (delegates to param_registry) ─────────── */

int flow_registry_list_params(FlowParamMeta* buf, int max) {
    if (list_args_invalid(buf, max)) return ERR_INVALID_PARAM;
    if (max == 0) return param_count();  /* NULL/0 探总数（R8） */
    /* 单次快照（R8）：旧实现先 param_count() 定分配、再
     * param_list_all 取 got，并发注册使 got>分配数，循环上界
     * min(got,max) 在 max>分配数时读堆外（两席 ASAN 实锤）。
     * 参数上限 PARAM_MAX_ENTRIES 是硬顶，按硬顶定额分配后
     * 一次 param_list_all 即完整快照：got<=硬顶恒成立，
     * 写入 min(got,max) 条、返回 got（>max 即截断），
     * 返回值与实际写入同属一次临界区，不拼两份账。 */
    ParamEntry* pe = malloc((size_t)PARAM_MAX_ENTRIES * sizeof(ParamEntry));
    if (!pe) {
        fprintf(stderr, "[flow_registry] ERROR list_params: "
                        "out of memory\n");
        return ERR_NOMEM;
    }
    int got = param_list_all(pe, PARAM_MAX_ENTRIES);
    if (got < 0) { free(pe); return got; }
    if (got > PARAM_MAX_ENTRIES) got = PARAM_MAX_ENTRIES;
    int n = got < max ? got : max;
    for (int i = 0; i < n; i++) {
        copy_str_bounded(buf[i].name, sizeof(buf[i].name), pe[i].name);
        buf[i].type = (int)pe[i].type;
        buf[i].hot_reload = pe[i].hot_reload;
        copy_str_bounded(buf[i].description,
                         sizeof(buf[i].description), pe[i].description);
        switch (pe[i].type) {
            case PARAM_INT:
                snprintf(buf[i].value_str, sizeof(buf[i].value_str), "%ld",
                         (long)pe[i].current_value.int_val); break;
            case PARAM_FLOAT:
                snprintf(buf[i].value_str, sizeof(buf[i].value_str), "%.3f",
                         pe[i].current_value.float_val); break;
            case PARAM_BOOL:
                snprintf(buf[i].value_str, sizeof(buf[i].value_str), "%s",
                         pe[i].current_value.bool_val ? "true" : "false"); break;
            case PARAM_STRING:
                copy_str_bounded(buf[i].value_str,
                                 sizeof(buf[i].value_str),
                                 pe[i].current_value.str_val); break;
            default: buf[i].value_str[0] = '\0'; break;
        }
    }
    free(pe);
    return got;
}

int flow_registry_param_count(void) {
    return param_count();
}

/* ══════════════════════════════════════════════════════════ */

int flow_registry_total_count(void) {
    pthread_mutex_lock(&g_mutex);
    int n = g_task_count + g_topic_count + g_plugin_count + g_schema_count;
    pthread_mutex_unlock(&g_mutex);
    return n + serializer_type_count();
}

/* ══════════════════════════════════════════════════════════ */
/* JSON Export                                                */
/* ══════════════════════════════════════════════════════════ */

char* flow_registry_export_json(void) {
    pthread_mutex_lock(&g_mutex);

    cJSON* root = cJSON_CreateObject();
    if (!root) { pthread_mutex_unlock(&g_mutex); return NULL; }

    /* Tasks */
    cJSON* tasks = cJSON_CreateArray();
    for (int i = 0; i < g_task_count; i++) {
        TaskMeta* t = &g_tasks[i];
        cJSON* task = cJSON_CreateObject();
        cJSON_AddStringToObject(task, "name", t->name);
        cJSON_AddStringToObject(task, "desc", t->description);
        cJSON_AddStringToObject(task, "plugin", t->plugin);

        cJSON* inputs = cJSON_CreateArray();
        for (int j = 0; j < t->input_count; j++)
            cJSON_AddItemToArray(inputs, cJSON_CreateString(t->inputs[j]));
        cJSON_AddItemToObject(task, "inputs", inputs);

        cJSON* outputs = cJSON_CreateArray();
        for (int j = 0; j < t->output_count; j++)
            cJSON_AddItemToArray(outputs, cJSON_CreateString(t->outputs[j]));
        cJSON_AddItemToObject(task, "outputs", outputs);

        cJSON_AddItemToArray(tasks, task);
    }
    cJSON_AddItemToObject(root, "tasks", tasks);

    /* Topics */
    cJSON* topics = cJSON_CreateArray();
    for (int i = 0; i < g_topic_count; i++) {
        cJSON* topic = cJSON_CreateObject();
        cJSON_AddStringToObject(topic, "name", g_topics[i].name);
        char type_id_str[16];
        snprintf(type_id_str, sizeof(type_id_str), "0x%08x", g_topics[i].type_id);
        cJSON_AddStringToObject(topic, "type_id", type_id_str);
        cJSON_AddItemToArray(topics, topic);
    }
    cJSON_AddItemToObject(root, "topics", topics);

    /* Plugins */
    cJSON* plugins = cJSON_CreateArray();
    for (int i = 0; i < g_plugin_count; i++) {
        cJSON* plugin = cJSON_CreateObject();
        cJSON_AddStringToObject(plugin, "name", g_plugins[i].name);
        cJSON_AddStringToObject(plugin, "path", g_plugins[i].path);
        cJSON_AddNumberToObject(plugin, "tasks", g_plugins[i].task_count);
        cJSON_AddNumberToObject(plugin, "types", g_plugins[i].type_count);
        cJSON_AddItemToArray(plugins, plugin);
    }
    cJSON_AddItemToObject(root, "plugins", plugins);

    /* Schemas */
    cJSON* schemas = cJSON_CreateArray();
    for (int i = 0; i < g_schema_count; i++) {
        cJSON* schema = cJSON_CreateObject();
        cJSON_AddStringToObject(schema, "topic", g_schemas[i].topic);
        cJSON_AddStringToObject(schema, "type", g_schemas[i].type_name);
        cJSON_AddNumberToObject(schema, "size", (double)g_schemas[i].struct_size);
        cJSON_AddItemToArray(schemas, schema);
    }
    cJSON_AddItemToObject(root, "schemas", schemas);

    /* Params：summary.params 与 params 数组同属这一次快照
     * （R8；旧实现 summary 另调 param_count()，并发注册时
     * 两账可差）。按参数硬顶分配，list 单次快照写满。 */
    cJSON* params = cJSON_CreateArray();
    int params_exported = 0;
    {
        FlowParamMeta* pm =
            malloc((size_t)PARAM_MAX_ENTRIES * sizeof(FlowParamMeta));
        int pn = pm ? flow_registry_list_params(pm, PARAM_MAX_ENTRIES) : 0;
        if (pn < 0) pn = 0;
        if (pn > PARAM_MAX_ENTRIES) pn = PARAM_MAX_ENTRIES;
        params_exported = pn;
        for (int i = 0; i < pn; i++) {
            cJSON* param = cJSON_CreateObject();
            cJSON_AddStringToObject(param, "name", pm[i].name);
            const char* type_str = pm[i].type == 0 ? "int" :
                                   pm[i].type == 1 ? "float" :
                                   pm[i].type == 2 ? "bool" : "string";
            cJSON_AddStringToObject(param, "type", type_str);
            cJSON_AddStringToObject(param, "value", pm[i].value_str);
            cJSON_AddBoolToObject(param, "hot_reload", pm[i].hot_reload);
            cJSON_AddItemToArray(params, param);
        }
        free(pm);
    }
    cJSON_AddItemToObject(root, "params", params);

    /* Types */
    cJSON* types = cJSON_CreateArray();
    for (int i = 0; i < g_type_cache_count; i++) {
        cJSON* type = cJSON_CreateObject();
        cJSON_AddStringToObject(type, "name", g_type_cache[i].type_name);
        char type_id_str[16];
        snprintf(type_id_str, sizeof(type_id_str), "0x%08x", g_type_cache[i].type_id);
        cJSON_AddStringToObject(type, "type_id", type_id_str);
        cJSON_AddNumberToObject(type, "size", (double)g_type_cache[i].struct_size);
        cJSON_AddItemToArray(types, type);
    }
    cJSON_AddItemToObject(root, "types", types);

    /* Summary */
    cJSON* summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "tasks", g_task_count);
    cJSON_AddNumberToObject(summary, "topics", g_topic_count);
    cJSON_AddNumberToObject(summary, "plugins", g_plugin_count);
    cJSON_AddNumberToObject(summary, "schemas", g_schema_count);
    cJSON_AddNumberToObject(summary, "params", params_exported);
    /* types 与 types 数组同账（缓存条数），缓存外不同类型单列（R8） */
    cJSON_AddNumberToObject(summary, "types", g_type_cache_count);
    cJSON_AddNumberToObject(summary, "types_dropped",
                            g_type_dropped_count +
                            g_type_dropped_unremembered);
    cJSON_AddItemToObject(root, "summary", summary);

    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    pthread_mutex_unlock(&g_mutex);
    return out;
}
