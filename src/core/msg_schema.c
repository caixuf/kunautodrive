#include "msg_schema.h"
#include "flow_registry.h"
#include "error_codes.h"
#include <string.h>
#include <stdio.h>
#include <pthread.h>

#define SCHEMA_MAX_ENTRIES 128

typedef struct {
    char   topic[64];
    size_t struct_size;
    char   type_name[64];
} SchemaEntry;

static SchemaEntry    g_schema_table[SCHEMA_MAX_ENTRIES];
static int            g_schema_count = 0;
static pthread_mutex_t g_schema_mutex = PTHREAD_MUTEX_INITIALIZER;

int msg_schema_register(const char* topic, size_t struct_size, const char* type_name) {
    if (!topic || !type_name || struct_size == 0) return ERR_INVALID_PARAM;

    /* 校验在锁前（R7）：锁内 return 不解锁会让注册表永久挂死，
     * 拒绝后必须仍可用。 */
    if (strlen(topic) >= sizeof(g_schema_table[0].topic) ||
        strlen(type_name) >= sizeof(g_schema_table[0].type_name))
        return ERR_INVALID_PARAM;

    pthread_mutex_lock(&g_schema_mutex);
    /* 重名契约（⑤ R6，与 flow_registry 同口径）：同 topic 同
     * size/type 幂等；不同返回 ERR_BUSY 保留原条目，不静默
     * 覆盖——schema 被改大小后 check 判定基准悄悄漂移正是病根。 */
    for (int i = 0; i < g_schema_count; i++) {
        if (strcmp(g_schema_table[i].topic, topic) == 0) {
            if (g_schema_table[i].struct_size != struct_size ||
                strcmp(g_schema_table[i].type_name, type_name) != 0) {
                pthread_mutex_unlock(&g_schema_mutex);
                fprintf(stderr, "[msg_schema] topic '%s' already "
                                "registered with different size/type "
                                "— refusing to overwrite (ERR_BUSY)\n",
                        topic);
                return ERR_BUSY;
            }
            pthread_mutex_unlock(&g_schema_mutex);
            return 0;
        }
    }

    if (g_schema_count >= SCHEMA_MAX_ENTRIES) {
        pthread_mutex_unlock(&g_schema_mutex);
        return ERR_INVALID_PARAM;
    }

    SchemaEntry* e = &g_schema_table[g_schema_count++];
    strncpy(e->topic, topic, sizeof(e->topic) - 1);
    e->struct_size = struct_size;
    strncpy(e->type_name, type_name, sizeof(e->type_name) - 1);

    pthread_mutex_unlock(&g_schema_mutex);

    /* Bridge: sync to unified FlowRegistry for query/export */
    flow_registry_register_schema(topic, struct_size, type_name);

    return 0;
}

int msg_schema_check(const char* topic, size_t actual_size, const char* call_site) {
    if (!topic) return 0;

    pthread_mutex_lock(&g_schema_mutex);
    for (int i = 0; i < g_schema_count; i++) {
        if (strcmp(g_schema_table[i].topic, topic) == 0) {
            size_t expected = g_schema_table[i].struct_size;
            if (actual_size != expected) {
                fprintf(stderr,
                    "[MSG_SCHEMA] WARNING: topic=\"%s\" size mismatch at %s: "
                    "expected %zu (type %s), got %zu\n",
                    topic, call_site ? call_site : "?",
                    expected, g_schema_table[i].type_name, actual_size);
                pthread_mutex_unlock(&g_schema_mutex);
                return ERR_INVALID_PARAM;
            }
            pthread_mutex_unlock(&g_schema_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_schema_mutex);
    return 0; /* Not registered — no check */
}
