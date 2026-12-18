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
        if (strlen(list[n]) >= FLOW_REGISTRY_NAME_LEN) return -1;
        n++;
    }
    return 0;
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
    if (!name) return ERR_INVALID_PARAM;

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
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int total = g_task_count;
    int n = (total < max) ? total : max;
    memcpy(buf, g_tasks, (size_t)n * sizeof(TaskMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：返回值>max 即截断（R7，不静默） */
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
    if (!name) return ERR_INVALID_PARAM;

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
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int total = g_topic_count;
    int n = (total < max) ? total : max;
    memcpy(buf, g_topics, (size_t)n * sizeof(TopicMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：返回值>max 即截断（R7，不静默） */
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
static int g_type_cache_dropped = 0;  /* 缓存满丢弃计数，不静默（R7） */

int flow_registry_register_type(const TypeRegistryEntry* entry) {
    return serializer_register_type(entry);
}

void flow_registry_on_type_registered(const TypeRegistryEntry* entry) {
    if (!entry) return;
    if (strlen(entry->type_name) >= sizeof(g_type_cache[0].type_name))
        fprintf(stderr, "[flow_registry] WARN type name '%s' exceeds "
                        "cache name buffer — cached truncated\n",
                entry->type_name);
    pthread_mutex_lock(&g_mutex);
    /* Avoid duplicates */
    for (int i = 0; i < g_type_cache_count; i++) {
        if (g_type_cache[i].type_id == entry->type_id) {
            snprintf(g_type_cache[i].type_name, sizeof(g_type_cache[i].type_name),
                     "%s", entry->type_name);
            g_type_cache[i].struct_size = entry->struct_size;
            pthread_mutex_unlock(&g_mutex);
            return;
        }
    }
    if (g_type_cache_count < FLOW_REGISTRY_MAX_TYPES) {
        int i = g_type_cache_count++;
        snprintf(g_type_cache[i].type_name, sizeof(g_type_cache[i].type_name),
                 "%s", entry->type_name);
        g_type_cache[i].type_id      = entry->type_id;
        g_type_cache[i].struct_size  = entry->struct_size;
        pthread_mutex_unlock(&g_mutex);
        return;
    }
    g_type_cache_dropped++;
    pthread_mutex_unlock(&g_mutex);
    fprintf(stderr, "[flow_registry] WARN type cache full (%d), "
                    "type '%s' not cached for export\n",
            FLOW_REGISTRY_MAX_TYPES, entry->type_name);
}

int flow_registry_type_count(void) {
    pthread_mutex_lock(&g_mutex);
    int cached = g_type_cache_count + g_type_cache_dropped;
    pthread_mutex_unlock(&g_mutex);
    /* Prefer cached count if available, fall back to serializer */
    return cached > 0 ? cached : serializer_type_count();
}

int flow_registry_list_types(FlowTypeMeta* buf, int max) {
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int total = g_type_cache_count;
    int n = (total < max) ? total : max;
    for (int i = 0; i < n; i++) {
        size_t n = strlen(g_type_cache[i].type_name);
        if (n >= sizeof(buf[i].name)) n = sizeof(buf[i].name) - 1;
        memcpy(buf[i].name, g_type_cache[i].type_name, n);
        buf[i].name[n] = '\0';
        buf[i].type_id     = g_type_cache[i].type_id;
        buf[i].struct_size = g_type_cache[i].struct_size;
    }
    pthread_mutex_unlock(&g_mutex);
    return total;  /* >max 即截断（R7） */
}

/* ══════════════════════════════════════════════════════════ */
/* Schema Registry (bridges msg_schema)                       */
/* ══════════════════════════════════════════════════════════ */

int flow_registry_register_schema(const char* topic, size_t struct_size,
                                  const char* type_name) {
    if (!topic || !type_name || struct_size == 0) return ERR_INVALID_PARAM;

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
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int total = g_schema_count;
    int n = (total < max) ? total : max;
    memcpy(buf, g_schemas, (size_t)n * sizeof(FlowSchemaEntry));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：返回值>max 即截断（R7，不静默） */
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
    if (!name) return ERR_INVALID_PARAM;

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
    if (!buf || max <= 0) return 0;
    pthread_mutex_lock(&g_mutex);
    int total = g_plugin_count;
    int n = (total < max) ? total : max;
    memcpy(buf, g_plugins, (size_t)n * sizeof(PluginMeta));
    pthread_mutex_unlock(&g_mutex);
    return total;  /* snprintf 口径：返回值>max 即截断（R7，不静默） */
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
    if (!buf || max <= 0) return 0;
    /* R7：旧实现内部 64 上限静默截断（param 上限 128，52 个 hot
     * 参数再加节点参数很容易越过 64，export 的 summary 与 params
     * 数组对不上账）。按实际总数堆分配，返回值=总数（>max 即截断，
     * 调用方据此可知）。 */
    int total = param_count();
    if (total <= 0) return 0;
    ParamEntry* pe = malloc((size_t)total * sizeof(ParamEntry));
    if (!pe) return 0;
    int got = param_list_all(pe, total);
    int n = got < max ? got : max;
    for (int i = 0; i < n; i++) {
        snprintf(buf[i].name, sizeof(buf[i].name), "%s", pe[i].name);
        buf[i].type = (int)pe[i].type;
        buf[i].hot_reload = pe[i].hot_reload;
        snprintf(buf[i].description, sizeof(buf[i].description), "%s", pe[i].description);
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
                snprintf(buf[i].value_str, sizeof(buf[i].value_str), "%s",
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

    /* Params */
    cJSON* params = cJSON_CreateArray();
    {
        int ptotal = flow_registry_param_count();
        FlowParamMeta* pm = ptotal > 0
            ? malloc((size_t)ptotal * sizeof(FlowParamMeta)) : NULL;
        int pn = pm ? flow_registry_list_params(pm, ptotal) : 0;
        if (pn > ptotal) pn = ptotal;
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
    cJSON_AddNumberToObject(summary, "params", flow_registry_param_count());
    cJSON_AddNumberToObject(summary, "types",
                                g_type_cache_count + g_type_cache_dropped);
    cJSON_AddItemToObject(root, "summary", summary);

    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    pthread_mutex_unlock(&g_mutex);
    return out;
}
