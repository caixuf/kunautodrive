/**
 * model_ota_node.c — 模型 OTA + 版本管理节点 (车端学习闭环 · Stage 4)
 *
 * 复用 Transport 总线做模型灰度发布、版本管理和 A-B 对比推理：
 *
 *   - 订阅 model_ota/cmd 接受 JSON 命令
 *   - 轮询 /tmp/flow_ota_cmd.json 接受 CLI 命令（供 modelctl.py ota 子命令使用）
 *   - 维护版本注册表 models/registry.json，记录所有已知模型版本及激活状态
 *   - 支持热加载 (load)、回滚 (rollback)、A-B 对比测试 (ab_test)
 *   - 热加载时将新权重原子复制到 runtime_model_path，再向 model_ota/active 发布
 *     重载信号，inference_node 订阅后自动热加载
 *   - A-B 测试时同时加载两个模型，对同一输入分别推理，将结果对比发布至
 *     model_ota/ab_result（旁路影子，不影响控制链路）
 *   - 定期发布 model_ota/status，同时写 /tmp/flow_ota_status.json
 *
 * 命令 JSON 格式 (topic model_ota/cmd 或文件 /tmp/flow_ota_cmd.json):
 *   {"cmd":"load",    "id":"v002","path":"models/e2e_tiny_v002/model.txt"}
 *   {"cmd":"rollback"}
 *   {"cmd":"ab_test", "enable":true, "model_b_path":"models/e2e_tiny_v001/model.txt", "ratio":0.5}
 *   {"cmd":"status"}
 *
 * NodePlugin 接口，编译为 libmodel_ota_node.so。
 */

#include "node_plugin.h"
#include "state_machine.h"
/* adas_msgs_gen.h previously included for Localization_deserialize — removed in cJSON-only cleanup */
#include "logger.h"
#include "tiny_mlp.h"
#include "ota_txn.h"
#include "clock_service.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/types.h>
#include <stdarg.h>
#include <limits.h>
#include <dirent.h>

/* ── 最大版本历史数 ─────────────────────────────────────────── */
#define OTA_MAX_VERSIONS  32
#define OTA_ID_LEN        64
#define OTA_PATH_LEN     256
#define OTA_CMD_FILE     "/tmp/flow_ota_cmd.json"
#define OTA_STATUS_FILE  "/tmp/flow_ota_status.json"
#define OTA_REJECT_RING  32  /* BUSY 拒绝环形表容量（⑯ R4/R5）：同一 pending
                              * 窗口内超过 32 条拒绝时最旧被覆盖，该调用方
                              * 退化为等满超时 rc=1（假失败非假成功）；命令
                              * 被接受时同 token 旧拒绝条目被清除（R5） */

/* ── 版本条目 ──────────────────────────────────────────────── */

typedef struct {
    char    id[OTA_ID_LEN];
    char    path[OTA_PATH_LEN];
    char    sha256[65];  /* 激活时内容哈希，rollback/promote 绑内容 */
    long    loaded_at;   /* Unix timestamp */
    int     active;
} OtaVersion;

/* ── 节点本地状态 ───────────────────────────────────────────── */

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 ota_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;

    ReflectiveStateMachine sm;

    /* 配置 */
    char   runtime_model_path[OTA_PATH_LEN];  /* 覆盖写入目标：tools/train/model.txt */
    char   registry_path[OTA_PATH_LEN];       /* 版本注册表：models/registry.json */
    char   watch_dir[OTA_PATH_LEN];           /* 扫描目录 */
    char   model_root[OTA_PATH_LEN];          /* 允许加载的模型根目录（任意路径收紧） */
    char   cmd_file[OTA_PATH_LEN];            /* 命令文件（可配，多实例隔离） */
    char   status_file[OTA_PATH_LEN];         /* 状态文件（可配） */
    int    poll_interval_ms;
    double cfg_status_hz;
    double cfg_ab_ratio;                       /* A/B 采用比例（0~1，1=全用 A） */

    /* 版本注册表（内存） */
    OtaVersion versions[OTA_MAX_VERSIONS];
    int        version_count;
    int        current_idx;   /* -1 = 无 */
    int        previous_idx;  /* -1 = 无 */

    pthread_mutex_t reg_mutex;
    pthread_mutex_t cmd_mutex;  /* 命令级串行化：总线回调与命令文件轮询
                                 * 两个入口共用，事务不得交错（⑯ R2） */

    /* A-B 测试 */
    int     ab_enabled;
    float   ab_ratio;         /* 0~1，ab_ratio 概率用模型 A */
    TinyMLP model_a;          /* 当前激活模型副本（A） */
    TinyMLP model_b;          /* 候选模型（B） */
    int     model_b_loaded;
    char    model_b_path[OTA_PATH_LEN];
    long    ab_step;          /* A-B 步计数 */
    long    ab_count_a;
    long    ab_count_b;

    /* 最新 ego 特征（用于 A-B 影子推理） */
    double  ego_v, ego_y, ego_heading, ego_yaw_rate;
    volatile int has_fusion;

    /* 命令文件增量检测（mtime+size+inode，秒粒度不够） */
    time_t  cmd_file_mtime;
    off_t   cmd_file_size;
    ino_t   cmd_file_ino;

    /* 统计 */
    int  reload_count;
    int  rollback_count;
    int  reject_count;                 /* 激活/命令被拒计数（失败可见） */
    char last_error[320];              /* 最近一次失败原因，status 下发 */
    char last_result[96];              /* 最近一次命令结果，modelctl 等 ack */
    long cmd_seq;                      /* 已处理命令序号（ack 对账） */
    long last_cmd_seq;                 /* 最近命令携带的 seq（数字形态，0=无） */
    char last_cmd_token[64];           /* 最近命令 seq token（字符串形态） */
    int  registry_corrupt;             /* 启动时 registry 解析失败（不覆盖） */
    int  txn_inconsistent;             /* runtime/registry 账实不符未恢复 */
    /* inference reload 确认链：activated/rollback 只在 inference 回发
     * reload_ack 且 id+sha 对账后才置 last_result（⑯ R2） */
    char pending_id[OTA_ID_LEN];
    char pending_sha256[65];
    char pending_result[96];           /* 确认后置入 last_result 的值 */
    char pending_token[64];            /* pending 绑定的命令 token（⑯ R3） */
    char pending_nonce[64];            /* 一次性 nonce，ack 须回带（⑯ R3） */
    long pending_deadline;             /* Unix 秒，超时置 reload_unconfirmed */
    /* reload 确认状态机（⑯ R3/R5 单轴）：0 none / 1 pending / 2 confirmed /
     * pending 与否只由 reload_state==1 派生（ota_reload_pending_locked），
     * 不再双轴字段人肉同步（R4 架构 G2：注释不变式不是机制）。
     * 3 failed / 4 unconfirmed。failed/unconfirmed = 事务已提交
     * （registry/runtime 已是新模型）但 inference 未确认换模型：
     * health 降级、status committed_unconfirmed=true，rc=1 语义为
     * 「已提交未确认」而非「没变更」；恢复手段是重新 push/rollback
     * 触发新一轮确认，或重启 inference 加载 runtime 后重启本节点。 */
    int  reload_state;
    char inference_confirmed_id[OTA_ID_LEN];   /* inference 最近确认的版本 */
    char inference_confirmed_sha256[65];
    int  busy_reject_count;            /* pending 期间新命令 BUSY 拒绝计数 */
    char last_rejected_token[64];      /* 最近 BUSY 拒绝的命令 token */
    char last_rejected_result[96];     /* busy:pending_reload:<id> */
    /* BUSY 拒绝环形表（⑯ R4）：单槽 last_rejected_* 会被第二条拒绝
     * 覆盖，第一条 modelctl 错过立即拒绝、等满超时。环形保留最近
     * OTA_REJECT_RING 条，status rejected[] 下发；last_rejected_*
     * 保留为最近一条兼容旧读法。 */
    char rejected_tokens[OTA_REJECT_RING][64];
    char rejected_results[OTA_REJECT_RING][96];
    int  rejected_head;               /* 下一条拒绝的写入槽 */
    int  recovery_reload_needed;       /* init 恢复改了 runtime，须通知 inference */
    long nonce_counter;
    int  reload_confirmed_count;
    int  reload_ack_mismatch_count;
} g;

/* pending 派生判定（⑯ R5）：单轴 reload_state 是唯一真相源。
 * 调用方须持 reg_mutex（init/cleanup 单线程期除外）。 */
static int ota_reload_pending_locked(void) { return g.reload_state == 1; }

/* 同 token 旧 BUSY 拒绝条目清除（⑯ R5）：命令被接受执行时调用，
 * 环形表只记「当前裁决」不记历史——token 复用（旧数字 seq 客户端）
 * 时陈旧拒绝不得压过本轮终态。调用方持 reg_mutex。 */
static void ota_purge_rejected_locked(const char* token) {
    if (!token || !token[0]) return;
    for (int i = 0; i < OTA_REJECT_RING; i++) {
        if (strcmp(g.rejected_tokens[i], token) == 0) {
            g.rejected_tokens[i][0] = '\0';
            g.rejected_results[i][0] = '\0';
        }
    }
    if (strcmp(g.last_rejected_token, token) == 0) {
        g.last_rejected_token[0] = '\0';
        g.last_rejected_result[0] = '\0';
    }
}

/* ─────────────────────────────────────────────────────────── */
/*  版本注册表 I/O                                              */
/* ─────────────────────────────────────────────────────────── */

/* 注册表原子写：tmp+fsync+rename+fsync(目录)，失败返回 -1。
 * 旧实现 fopen("w") 截断重写且错误全忽略，半截 JSON 下次启动解析失败
 * 后造 initial 覆盖、previous 全失（⑯ H2/registry 面）。
 * 调用方须持 reg_mutex（init/cleanup 单线程期除外）。 */
static int registry_save_locked(void) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddStringToObject(root, "schema", "flowengine-ota-registry v1");
    cJSON_AddStringToObject(root, "current_id",
            g.current_idx >= 0 ? g.versions[g.current_idx].id : "");
    cJSON_AddStringToObject(root, "previous_id",
            g.previous_idx >= 0 ? g.versions[g.previous_idx].id : "");

    cJSON* ab = cJSON_CreateObject();
    cJSON_AddBoolToObject(ab, "enabled", g.ab_enabled);
    cJSON_AddNumberToObject(ab, "ratio", g.ab_ratio);
    cJSON_AddStringToObject(ab, "model_b_path", g.model_b_path);
    cJSON_AddItemToObject(root, "ab_test", ab);

    cJSON* versions = cJSON_CreateArray();
    for (int i = 0; i < g.version_count; i++) {
        cJSON* v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "id", g.versions[i].id);
        cJSON_AddStringToObject(v, "path", g.versions[i].path);
        if (g.versions[i].sha256[0])
            cJSON_AddStringToObject(v, "sha256", g.versions[i].sha256);
        cJSON_AddNumberToObject(v, "loaded_at", g.versions[i].loaded_at);
        cJSON_AddBoolToObject(v, "active", g.versions[i].active);
        cJSON_AddItemToArray(versions, v);
    }
    cJSON_AddItemToObject(root, "versions", versions);

    char* str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!str) return -1;
    size_t len = strlen(str);
    char* buf = (char*)malloc(len + 2);
    if (!buf) { free(str); return -1; }
    memcpy(buf, str, len);
    buf[len] = '\n';
    buf[len + 1] = '\0';
    free(str);
    int rc = ota_atomic_write(g.registry_path, buf, len + 1);
    if (rc < 0)
        LOG_ERROR("model_ota", "registry atomic write failed: %s (%s)",
                  g.registry_path, strerror(errno));
    else if (rc > 0)
        LOG_ERROR("model_ota", "registry committed but dir fsync failed "
                  "(durability unproven): %s", g.registry_path);
    free(buf);
    return rc < 0 ? -1 : 0;  /* rc==1 已提交，不得按未提交回滚 */
}

static void registry_mark_corrupt(const char* why) {
    g.registry_corrupt = 1;
    LOG_ERROR("model_ota", "registry corrupt (%s), NOT overwriting: %s",
              why, g.registry_path);
}

/* 语义校验（⑯ R2）：旧实现只验 JSON 语法——空文件/{} /schema 不符/
 * versions 非数组都不算 corrupt，会造 initial 覆盖 previous 历史。
 * 现任一语义非法即 corrupt：不覆盖、health 降级、等人工修复。
 * 允许缺 sha256（仓内旧 registry）、previous 为空。 */
static void registry_load(void) {
    FILE* f = fopen(g.registry_path, "r");
    if (!f) return;  /* 不存在 = 首次启动，正常 */

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    if (fsize <= 0 || fsize > 1024 * 1024) {
        fclose(f);
        registry_mark_corrupt(fsize == 0 ? "empty file" : "bad size");
        return;
    }
    rewind(f);
    char* buf = (char*)malloc((size_t)fsize + 1);
    if (!buf) { fclose(f); return; }
    size_t nread = fread(buf, 1, (size_t)fsize, f);
    fclose(f);
    buf[nread] = '\0';

    g.version_count = 0;
    g.current_idx   = -1;
    g.previous_idx  = -1;

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        registry_mark_corrupt("JSON parse failed / not an object");
        return;
    }
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "schema");
    if (!cJSON_IsString(j) || !j->valuestring ||
        strcmp(j->valuestring, "flowengine-ota-registry v1") != 0) {
        cJSON_Delete(root);
        registry_mark_corrupt("schema mismatch");
        return;
    }
    cJSON* versions = cJSON_GetObjectItemCaseSensitive(root, "versions");
    if (!cJSON_IsArray(versions)) {
        cJSON_Delete(root);
        registry_mark_corrupt("versions not an array");
        return;
    }

    char cur_id[OTA_ID_LEN] = {0};
    char prev_id[OTA_ID_LEN] = {0};
    j = cJSON_GetObjectItemCaseSensitive(root, "current_id");
    if (cJSON_IsString(j) && j->valuestring) {
        if (strlen(j->valuestring) >= OTA_ID_LEN) goto corrupt_semantic;
        strncpy(cur_id, j->valuestring, OTA_ID_LEN - 1);
    } else if (j) goto corrupt_semantic;
    j = cJSON_GetObjectItemCaseSensitive(root, "previous_id");
    if (cJSON_IsString(j) && j->valuestring) {
        if (strlen(j->valuestring) >= OTA_ID_LEN) goto corrupt_semantic;
        strncpy(prev_id, j->valuestring, OTA_ID_LEN - 1);
    } else if (j) goto corrupt_semantic;
    if (cur_id[0] && prev_id[0] && strcmp(cur_id, prev_id) == 0)
        goto corrupt_semantic;

    {
        cJSON* ab = cJSON_GetObjectItemCaseSensitive(root, "ab_test");
        if (cJSON_IsObject(ab)) {
            j = cJSON_GetObjectItemCaseSensitive(ab, "enabled");
            if (cJSON_IsBool(j)) g.ab_enabled = cJSON_IsTrue(j) ? 1 : 0;
            j = cJSON_GetObjectItemCaseSensitive(ab, "ratio");
            if (cJSON_IsNumber(j)) {
                if (!isfinite(j->valuedouble)) goto corrupt_semantic;
                double r = j->valuedouble;
                if (r < 0.0 || r > 1.0) {
                    LOG_ERROR("model_ota", "registry ab ratio %.3f clamped", r);
                    r = r < 0.0 ? 0.0 : 1.0;
                }
                g.ab_ratio = (float)r;
            }
            j = cJSON_GetObjectItemCaseSensitive(ab, "model_b_path");
            if (cJSON_IsString(j) && j->valuestring) {
                if (strlen(j->valuestring) >= OTA_PATH_LEN)
                    goto corrupt_semantic;
                strncpy(g.model_b_path, j->valuestring, OTA_PATH_LEN - 1);
            }
        }
    }

    {
        int nv = cJSON_GetArraySize(versions);
        if (nv > OTA_MAX_VERSIONS) goto corrupt_semantic;
        for (int i = 0; i < nv; i++) {
            cJSON* v = cJSON_GetArrayItem(versions, i);
            if (!cJSON_IsObject(v)) goto corrupt_semantic;
            OtaVersion* ov = &g.versions[g.version_count];
            memset(ov, 0, sizeof(*ov));
            j = cJSON_GetObjectItemCaseSensitive(v, "id");
            if (!cJSON_IsString(j) || !j->valuestring || !j->valuestring[0] ||
                strlen(j->valuestring) >= OTA_ID_LEN)
                goto corrupt_semantic;
            strncpy(ov->id, j->valuestring, OTA_ID_LEN - 1);
            for (int k = 0; k < g.version_count; k++)
                if (strcmp(g.versions[k].id, ov->id) == 0)
                    goto corrupt_semantic;  /* 重复 id */
            j = cJSON_GetObjectItemCaseSensitive(v, "path");
            if (!cJSON_IsString(j) || !j->valuestring || !j->valuestring[0] ||
                strlen(j->valuestring) >= OTA_PATH_LEN)
                goto corrupt_semantic;
            strncpy(ov->path, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(v, "sha256");
            if (j) {
                if (!cJSON_IsString(j) || !j->valuestring ||
                    strlen(j->valuestring) != 64)
                    goto corrupt_semantic;
                strncpy(ov->sha256, j->valuestring, 64);
            }
            j = cJSON_GetObjectItemCaseSensitive(v, "loaded_at");
            if (cJSON_IsNumber(j)) ov->loaded_at = (long)j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(v, "active");
            if (cJSON_IsBool(j)) ov->active = cJSON_IsTrue(j) ? 1 : 0;
            g.version_count++;
        }
    }
    cJSON_Delete(root);

    for (int i = 0; i < g.version_count; i++) {
        if (cur_id[0]  && strcmp(g.versions[i].id, cur_id)  == 0) g.current_idx  = i;
        if (prev_id[0] && strcmp(g.versions[i].id, prev_id) == 0) g.previous_idx = i;
    }
    if ((cur_id[0] && g.current_idx < 0) ||
        (prev_id[0] && g.previous_idx < 0)) {
        registry_mark_corrupt("current/previous id not in versions");
        g.version_count = 0;
        g.current_idx = g.previous_idx = -1;
    }
    return;

corrupt_semantic:
    cJSON_Delete(root);
    registry_mark_corrupt("semantic validation failed");
    g.version_count = 0;
    g.current_idx = g.previous_idx = -1;
}

/* ─────────────────────────────────────────────────────────── */
/*  事务辅助                                                    */
/* ─────────────────────────────────────────────────────────── */

/* 记录失败：status 可见 + 计数。失败绝不只打日志装没事。 */
static void ota_set_error(const char* fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g.reg_mutex);
    /* pending 期间旁路错误只计数+日志，不动 last_error/last_result：
     * 畸形命令/不可信命令文件等若覆写 last_error，ack 成功后
     * modelctl 因 last_error 非空判失败——确认归属同族污染（⑯ R4）。
     * pending 终态只由 on_reload_ack / 超时裁决 / publish 失败路径
     * 置入 last_error/last_result。 */
    int suppressed = ota_reload_pending_locked();
    if (!suppressed) {
        strncpy(g.last_error, buf, sizeof(g.last_error) - 1);
        g.last_error[sizeof(g.last_error) - 1] = '\0';
        /* 失败必须覆盖 last_result：同 id 先成功后失败时旧
         * activated:<id> 残留会让 modelctl ack 假成功（⑯ R2 H2）。 */
        strncpy(g.last_result, "failed", sizeof(g.last_result) - 1);
        g.last_result[sizeof(g.last_result) - 1] = '\0';
    }
    g.reject_count++;
    pthread_mutex_unlock(&g.reg_mutex);
    LOG_ERROR("model_ota", "%s%s", buf,
              suppressed ? " (suppressed from status: reload pending)" : "");
}

/* 内容寻址存储：激活前把模型存进 <model_root>/.ota_store/<sha256>.txt
 * 不可变副本，版本 path 指向它。旧实现 previous 只存源 path，initial
 * 的源就是 runtime 本身，激活一覆盖回滚源就没了（审计实锤）。
 * 已存在且哈希一致直接复用；失败返回 -1（激活中止，runtime 不动）。 */
static int ota_store_model(const char* src, const char* sha256,
                           char* store_path_out, size_t cap) {
    char dir[OTA_PATH_LEN + 32];
    if (ota_store_dir_prepare(g.model_root, dir, sizeof(dir)) != 0)
        return -1;
    if (snprintf(store_path_out, cap, "%s/%s.txt", dir, sha256) >= (int)cap)
        return -1;
    char existing[65] = {0};
    if (ota_sha256_file(store_path_out, existing) == 0 &&
        strcmp(existing, sha256) == 0)
        return 0;  /* 已有同内容副本 */
    int rc = ota_atomic_copy(src, store_path_out, sha256, NULL);
    return rc < 0 ? -1 : 0;  /* rc==1 已提交、耐久性未证 */
}

/* 允许加载的路径：模型根目录内，或 runtime 文件本身（rollback initial）。
 * 任意路径（/etc、/tmp 他人文件）在此收紧（⑯ H3）。 */
static int ota_path_allowed(const char* path) {
    if (ota_path_under_root(path, g.model_root)) return 1;
    char rp[PATH_MAX], rr[PATH_MAX];
    if (realpath(path, rp) && realpath(g.runtime_model_path, rr) &&
        strcmp(rp, rr) == 0)
        return 1;
    return 0;
}

/* ── 事务 intent 记录（跨重启恢复，⑯ R2）──────────────────────
 * 激活顺序：store → intent 落盘 → runtime 原子替换 → registry 落盘
 * → 删 intent。崩溃/registry 失败后重启靠 intent 裁决：
 *   runtime==intent 且 registry current==intent → 已提交，删 intent
 *   runtime==registry current → 未走到替换/已恢复，删 intent
 *   其余 → 从 current store 副本原子恢复 runtime，删 intent；
 *   恢复失败 → txn_inconsistent，health -1，保留 intent 等人工。
 * intent 文件在 registry 同目录：<registry_path>.intent.json */
static void ota_intent_path(char* out, size_t cap) {
    snprintf(out, cap, "%s.intent.json", g.registry_path);
}

static int ota_intent_write(const char* id, const char* store_path,
                            const char* sha256) {
    char ipath[OTA_PATH_LEN + 32];
    ota_intent_path(ipath, sizeof(ipath));
    cJSON* root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddStringToObject(root, "schema", "flowengine-ota-intent v1");
    cJSON_AddStringToObject(root, "id", id);
    cJSON_AddStringToObject(root, "store_path", store_path);
    cJSON_AddStringToObject(root, "sha256", sha256);
    char* str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!str) return -1;
    int rc = ota_atomic_write(ipath, str, strlen(str));
    free(str);
    return rc < 0 ? -1 : 0;
}

static void ota_intent_clear(void) {
    char ipath[OTA_PATH_LEN + 32];
    ota_intent_path(ipath, sizeof(ipath));
    unlink(ipath);
}

/* 从 current 版本的 store 副本恢复 runtime。成功 0。 */
static int ota_restore_runtime_from_current(void) {
    if (g.current_idx < 0) return -1;
    const char* src = g.versions[g.current_idx].path;
    const char* sha = g.versions[g.current_idx].sha256;
    if (!src[0] || !sha[0]) return -1;
    /* 源就是 runtime 本身（旧 initial）时无可恢复副本 */
    char rp[PATH_MAX], rr[PATH_MAX];
    if (realpath(src, rp) && realpath(g.runtime_model_path, rr) &&
        strcmp(rp, rr) == 0)
        return -1;
    int rc = ota_atomic_copy(src, g.runtime_model_path, sha, NULL);
    return rc < 0 ? -1 : 0;
}

/* 一次性 nonce：pending 绑定，inference ack 须原样回带。陈旧 ack
 * 同 id+sha 重放因 nonce 不同被拒（⑯ R3）。调用方持 reg_mutex。 */
static void ota_make_nonce_locked(char* out, size_t cap) {
    uint64_t now_us = clock_now_realtime_us();
    snprintf(out, cap, "%llu-%llu-%ld-%ld",
             (unsigned long long)(now_us / 1000000ULL),
             (unsigned long long)(now_us % 1000000ULL) * 1000ULL,
             (long)getpid(), ++g.nonce_counter);
}

/* pending 超时裁决（调用方持 reg_mutex）：inference 长时间不回 ack，
 * pending 不得永久挂着；置 unconfirmed = 已提交未确认，health 降级。 */
static void ota_pending_expire_locked(void) {
    if (ota_reload_pending_locked() && g.pending_deadline > 0 &&
        (long)time(NULL) > g.pending_deadline) {
        g.pending_token[0] = '\0';
        g.reload_state = 4;  /* unconfirmed */
        snprintf(g.last_result, sizeof(g.last_result),
                 "reload_unconfirmed:%s", g.pending_id);
        snprintf(g.last_error, sizeof(g.last_error),
                 "inference did not confirm reload of '%s' in time; "
                 "activation COMMITTED (registry/runtime=new model), "
                 "inference may still run previous model",
                 g.pending_id);
        g.reject_count++;
        LOG_ERROR("model_ota", "%s", g.last_error);
    }
}

/* init 期事务恢复：registry_load 之后、model_a 加载之前调用。 */
static void ota_txn_recover(void) {
    char runtime_sha[65] = {0};
    int have_runtime = ota_sha256_file(g.runtime_model_path, runtime_sha) == 0;
    const char* cur_sha = (g.current_idx >= 0)
                          ? g.versions[g.current_idx].sha256 : "";

    char ipath[OTA_PATH_LEN + 32];
    ota_intent_path(ipath, sizeof(ipath));
    FILE* f = fopen(ipath, "r");
    if (!f) {
        /* 无 intent 但账实不符（promote 直写 runtime/手工替换）：
         * 尝试从 current store 恢复，失败则 inconsistent + health -1，
         * 不再只打日志报健康（⑯ R2）。 */
        if (cur_sha[0] && (!have_runtime || strcmp(runtime_sha, cur_sha) != 0)) {
            if (ota_restore_runtime_from_current() == 0) {
                g.recovery_reload_needed = 1;
                LOG_ERROR("model_ota",
                          "runtime hash != registry current '%s'; "
                          "restored runtime from store",
                          g.versions[g.current_idx].id);
                strncpy(g.last_error,
                        "runtime restored from store after hash mismatch",
                        sizeof(g.last_error) - 1);
            } else {
                g.txn_inconsistent = 1;
                LOG_ERROR("model_ota",
                          "runtime hash != registry current '%s' and "
                          "restore failed; health degraded",
                          g.versions[g.current_idx].id);
                strncpy(g.last_error,
                        "runtime hash mismatch vs registry current",
                        sizeof(g.last_error) - 1);
            }
        }
        return;
    }
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    cJSON* root = cJSON_Parse(buf);
    char intent_sha[65] = {0};
    char intent_id[OTA_ID_LEN] = {0};
    if (root) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "sha256");
        if (cJSON_IsString(j) && j->valuestring &&
            strlen(j->valuestring) == 64)
            strncpy(intent_sha, j->valuestring, 64);
        j = cJSON_GetObjectItemCaseSensitive(root, "id");
        if (cJSON_IsString(j) && j->valuestring)
            strncpy(intent_id, j->valuestring, OTA_ID_LEN - 1);
        cJSON_Delete(root);
    }
    /* legacy registry current 缺 sha（语义校验允许）：从 current 源文件
     * 实测回填后再裁决，避免 runtime 完好却落 inconsistent（⑯ R3）。
     * 源就是 runtime 本身时无独立副本：intent id 与 current id 相同
     * 视为已提交回填，不同则无法回滚、诚实 inconsistent。 */
    if (!cur_sha[0] && g.current_idx >= 0) {
        const char* cpath = g.versions[g.current_idx].path;
        char rp[PATH_MAX], rr[PATH_MAX];
        int src_is_runtime = cpath[0] && realpath(cpath, rp) &&
            realpath(g.runtime_model_path, rr) && strcmp(rp, rr) == 0;
        char measured[65] = {0};
        if (!src_is_runtime && cpath[0] &&
            ota_sha256_file(cpath, measured) == 0) {
            strncpy(g.versions[g.current_idx].sha256, measured, 64);
            g.versions[g.current_idx].sha256[64] = '\0';
            cur_sha = g.versions[g.current_idx].sha256;
            LOG_INFO("model_ota",
                     "legacy registry current '%s' sha256 backfilled "
                     "from source file", g.versions[g.current_idx].id);
        } else if (src_is_runtime && have_runtime &&
                   strcmp(intent_id, g.versions[g.current_idx].id) == 0 &&
                   strcmp(runtime_sha, intent_sha) == 0) {
            strncpy(g.versions[g.current_idx].sha256, intent_sha, 64);
            g.versions[g.current_idx].sha256[64] = '\0';
            LOG_INFO("model_ota",
                     "legacy intent '%s' already committed; clearing",
                     intent_id);
            ota_intent_clear();
            return;
        }
    }
    if (!intent_sha[0]) {
        g.txn_inconsistent = 1;
        LOG_ERROR("model_ota", "corrupt OTA intent record kept: %s", ipath);
        strncpy(g.last_error, "corrupt OTA intent record",
                sizeof(g.last_error) - 1);
        return;
    }
    if (have_runtime && strcmp(runtime_sha, intent_sha) == 0 &&
        cur_sha[0] && strcmp(cur_sha, intent_sha) == 0) {
        LOG_INFO("model_ota", "OTA intent '%s' already committed; clearing",
                 intent_id);
        ota_intent_clear();
        return;
    }
    if (have_runtime && cur_sha[0] && strcmp(runtime_sha, cur_sha) == 0) {
        LOG_INFO("model_ota",
                 "OTA intent '%s' never reached runtime; clearing", intent_id);
        ota_intent_clear();
        return;
    }
    /* 未提交的 runtime 替换（或 runtime 损坏）：回滚到 registry current */
    if (ota_restore_runtime_from_current() == 0) {
        g.recovery_reload_needed = 1;
        LOG_ERROR("model_ota",
                  "interrupted OTA activation '%s' rolled back to "
                  "registry current '%s'",
                  intent_id,
                  g.current_idx >= 0 ? g.versions[g.current_idx].id : "none");
        strncpy(g.last_error,
                "interrupted OTA activation rolled back at startup",
                sizeof(g.last_error) - 1);
        ota_intent_clear();
    } else {
        g.txn_inconsistent = 1;
        LOG_ERROR("model_ota",
                  "interrupted OTA activation '%s' cannot roll back; "
                  "intent kept, health degraded", intent_id);
        strncpy(g.last_error,
                "interrupted OTA activation cannot roll back",
                sizeof(g.last_error) - 1);
    }
}

/* ─────────────────────────────────────────────────────────── */
/*  状态发布                                                    */
/* ─────────────────────────────────────────────────────────── */

/* health 单源判定（⑯ R4）：status health_ok 与 ota_health() 共用，
 * 旧两面口径差一格（pending 超时未裁决只在 ota_health 降级，靠
 * publish_status 先 expire 兜底）。调用方持 reg_mutex。 */
static int ota_health_ok_locked(void) {
    if (g.registry_corrupt || g.txn_inconsistent || !g.model_a.loaded)
        return 0;
    if (g.reload_state == 3 || g.reload_state == 4) return 0;
    if (ota_reload_pending_locked() && g.pending_deadline > 0 &&
        (long)time(NULL) > g.pending_deadline) return 0;
    return 1;
}

static void publish_status(void) {
    /* 快照后解锁再发布：旧实现无锁读 current/versions 与激活竞态。
     * reload 确认超时裁决与快照同一临界区：inference 长时间不回
     * ack，pending 不得永久挂着冒充进行中。 */
    char cur_id[OTA_ID_LEN], prev_id[OTA_ID_LEN], cur_sha[65];
    char last_error[320], last_result[96];
    int version_count, reload_count, rollback_count, reject_count;
    int ab_enabled, registry_corrupt, txn_inconsistent, reload_pending;
    int reload_confirmed_count, reload_ack_mismatch_count;
    int reload_state, busy_reject_count, health_ok, rejected_head;
    char last_cmd_token[64], pending_id[OTA_ID_LEN];
    char pending_token[64];
    char rejected_tokens[OTA_REJECT_RING][64];
    char rejected_results[OTA_REJECT_RING][96];
    char inference_confirmed_id[OTA_ID_LEN], inference_confirmed_sha[65];
    char last_rejected_token[64], last_rejected_result[96];
    float ab_ratio;
    long ab_a, ab_b, cmd_seq, last_cmd_seq;
    pthread_mutex_lock(&g.reg_mutex);
    ota_pending_expire_locked();
    health_ok = ota_health_ok_locked();
    snprintf(cur_id, sizeof(cur_id), "%s",
             g.current_idx >= 0 ? g.versions[g.current_idx].id : "");
    snprintf(prev_id, sizeof(prev_id), "%s",
             g.previous_idx >= 0 ? g.versions[g.previous_idx].id : "");
    snprintf(cur_sha, sizeof(cur_sha), "%s",
             g.current_idx >= 0 ? g.versions[g.current_idx].sha256 : "");
    snprintf(last_error, sizeof(last_error), "%s", g.last_error);
    snprintf(last_result, sizeof(last_result), "%s", g.last_result);
    version_count = g.version_count;
    reload_count = g.reload_count;
    rollback_count = g.rollback_count;
    reject_count = g.reject_count;
    ab_enabled = g.ab_enabled;
    ab_ratio = g.ab_ratio;
    ab_a = g.ab_count_a;
    ab_b = g.ab_count_b;
    cmd_seq = g.cmd_seq;
    last_cmd_seq = g.last_cmd_seq;
    snprintf(last_cmd_token, sizeof(last_cmd_token), "%s", g.last_cmd_token);
    registry_corrupt = g.registry_corrupt;
    txn_inconsistent = g.txn_inconsistent;
    reload_pending = ota_reload_pending_locked();
    snprintf(pending_id, sizeof(pending_id), "%s", g.pending_id);
    reload_confirmed_count = g.reload_confirmed_count;
    reload_ack_mismatch_count = g.reload_ack_mismatch_count;
    reload_state = g.reload_state;
    busy_reject_count = g.busy_reject_count;
    snprintf(pending_token, sizeof(pending_token), "%s",
             g.pending_token);
    memcpy(rejected_tokens, g.rejected_tokens, sizeof(rejected_tokens));
    memcpy(rejected_results, g.rejected_results,
           sizeof(rejected_results));
    rejected_head = g.rejected_head;
    snprintf(inference_confirmed_id, sizeof(inference_confirmed_id),
             "%s", g.inference_confirmed_id);
    snprintf(inference_confirmed_sha, sizeof(inference_confirmed_sha),
             "%s", g.inference_confirmed_sha256);
    snprintf(last_rejected_token, sizeof(last_rejected_token),
             "%s", g.last_rejected_token);
    snprintf(last_rejected_result, sizeof(last_rejected_result),
             "%s", g.last_rejected_result);
    pthread_mutex_unlock(&g.reg_mutex);

    cJSON* root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "current_id", cur_id);
    cJSON_AddStringToObject(root, "previous_id", prev_id);
    cJSON_AddStringToObject(root, "current_sha256", cur_sha);
    cJSON_AddNumberToObject(root, "version_count", version_count);
    cJSON_AddNumberToObject(root, "reload_count", reload_count);
    cJSON_AddNumberToObject(root, "rollback_count", rollback_count);
    cJSON_AddNumberToObject(root, "reject_count", reject_count);
    cJSON_AddBoolToObject(root, "ab_enabled", ab_enabled);
    cJSON_AddNumberToObject(root, "ab_ratio", ab_ratio);
    cJSON_AddNumberToObject(root, "ab_count_a", ab_a);
    cJSON_AddNumberToObject(root, "ab_count_b", ab_b);
    cJSON_AddNumberToObject(root, "cmd_seq", (double)cmd_seq);
    cJSON_AddNumberToObject(root, "last_cmd_seq", (double)last_cmd_seq);
    cJSON_AddStringToObject(root, "last_result", last_result);
    cJSON_AddStringToObject(root, "last_error", last_error);
    cJSON_AddBoolToObject(root, "registry_corrupt", registry_corrupt);
    cJSON_AddStringToObject(root, "last_cmd_token", last_cmd_token);
    cJSON_AddBoolToObject(root, "txn_inconsistent", txn_inconsistent);
    cJSON_AddBoolToObject(root, "reload_pending", reload_pending);
    cJSON_AddStringToObject(root, "pending_id", pending_id);
    cJSON_AddNumberToObject(root, "reload_confirmed_count",
                            reload_confirmed_count);
    cJSON_AddNumberToObject(root, "reload_ack_mismatch_count",
                            reload_ack_mismatch_count);
    static const char* const reload_state_names[] = {
        "none", "pending", "confirmed", "failed", "unconfirmed"
    };
    cJSON_AddStringToObject(root, "reload_state",
        (reload_state >= 0 && reload_state <= 4)
            ? reload_state_names[reload_state] : "unknown");
    /* 已提交未确认：registry/runtime 已是新模型、inference 未证换模型 */
    cJSON_AddBoolToObject(root, "committed_unconfirmed",
                          reload_state == 3 || reload_state == 4);
    cJSON_AddBoolToObject(root, "health_ok", health_ok);
    /* pending 绑定的命令 token 下发对账（⑯ R4）：旧实现只写不读，
     * ack 归属无从核对。 */
    cJSON_AddStringToObject(root, "pending_token", pending_token);
    cJSON_AddStringToObject(root, "inference_confirmed_id",
                            inference_confirmed_id);
    cJSON_AddStringToObject(root, "inference_confirmed_sha256",
                            inference_confirmed_sha);
    cJSON_AddNumberToObject(root, "busy_reject_count", busy_reject_count);
    cJSON_AddStringToObject(root, "last_rejected_token",
                            last_rejected_token);
    cJSON_AddStringToObject(root, "last_rejected_result",
                            last_rejected_result);
    /* BUSY 拒绝环形表下发（⑯ R4）：modelctl 按 token 查表立即
     * rc=1，多条拒绝互不覆盖。 */
    cJSON* rejected = cJSON_CreateArray();
    if (rejected) {
        for (int i = 0; i < OTA_REJECT_RING; i++) {
            int idx = (rejected_head + i) % OTA_REJECT_RING;
            if (!rejected_tokens[idx][0]) continue;
            cJSON* e = cJSON_CreateObject();
            if (!e) break;
            cJSON_AddStringToObject(e, "token", rejected_tokens[idx]);
            cJSON_AddStringToObject(e, "result", rejected_results[idx]);
            cJSON_AddItemToArray(rejected, e);
        }
        cJSON_AddItemToObject(root, "rejected", rejected);
    }

    char* str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!str) return;
    if (g.transport)
        transport_publish(g.transport, "model_ota/status",
                          (const uint8_t*)str, (uint32_t)strlen(str) + 1);
    /* 状态文件原子写：modelctl 等 ack 时不会读到半截 JSON。
     * 预置符号链接不跟随（rename 替换链接本身）。 */
    size_t len = strlen(str);
    char* buf = (char*)malloc(len + 2);
    if (buf) {
        memcpy(buf, str, len);
        buf[len] = '\n';
        buf[len + 1] = '\0';
        ota_atomic_write(g.status_file, buf, len + 1);
        free(buf);
    }
    free(str);
}

/* ─────────────────────────────────────────────────────────── */
/*  命令处理                                                    */
/* ─────────────────────────────────────────────────────────── */

/*
 * 激活新版本（事务化，⑯ H1/H2/H3）：
 *   ① 路径收紧到模型根 + 严格校验（临时模型上验：段齐全/权重有限/维度）
 *   ② 内容哈希绑定（命令带 sha256 时必须一致；不带则实测记录）
 *   ③ 原子落盘 runtime（mkstemp+fsync+rename+fsync 目录，边拷边哈希）
 *   ④ registry 原子写（先构造新状态快照落盘，失败回滚内存状态）
 *   ⑤ 最后改内存 current/previous、发 {"reload":true,...}（inference
 *      只认布尔 reload，旧 "cmd":"reload" 全链路假成功）、reload_count++
 * 任一步失败 return -1、status 带 last_error、计数不增、旧模型继续服役。
 * expected_sha256 可为 NULL（rollback 用 registry 记录的哈希传入）。
 */
static int activate_version(const char* id, const char* path,
                            const char* expected_sha256,
                            const char* result_prefix) {
    if (!id || !id[0] || strlen(id) >= OTA_ID_LEN ||
        !path || !path[0] || strlen(path) >= OTA_PATH_LEN) {
        ota_set_error("activate rejected: missing/oversize id/path");
        return -1;
    }
    if (!ota_path_allowed(path)) {
        ota_set_error("activate rejected: path outside model root '%s': %s",
                      g.model_root, path);
        return -1;
    }
    /* 淘汰预检：满表且无可淘汰槽（全是 current/previous）时在动
     * runtime 之前拒绝。旧实现 slot 初值 0 可淘汰在用版本（⑯ R2）。 */
    pthread_mutex_lock(&g.reg_mutex);
    int known_id = 0, evictable = 0;
    for (int i = 0; i < g.version_count; i++) {
        if (strcmp(g.versions[i].id, id) == 0) known_id = 1;
        if (i != g.current_idx && i != g.previous_idx) evictable = 1;
    }
    int full_no_evict = !known_id &&
                        g.version_count >= OTA_MAX_VERSIONS && !evictable;
    pthread_mutex_unlock(&g.reg_mutex);
    if (full_no_evict) {
        ota_set_error("activate rejected: version table full, "
                      "no evictable slot (all current/previous)");
        return -1;
    }
    /* ① 严格校验：临时模型上验，不碰现有状态。TinyMLP 约 1.3MB，放堆上。 */
    TinyMLP* probe = (TinyMLP*)calloc(1, sizeof(TinyMLP));
    if (!probe) {
        ota_set_error("activate rejected: OOM probing %s", path);
        return -1;
    }
    if (tiny_mlp_load(probe, path) != 0) {
        ota_set_error("activate rejected: model validation failed "
                      "(truncated/NaN/missing section): %s", path);
        free(probe);
        return -1;
    }
    /* ② 内容哈希绑定：先算源哈希与命令/registry 期望对账。 */
    char actual_sha[65] = {0};
    if (ota_sha256_file(path, actual_sha) != 0) {
        ota_set_error("activate failed: cannot hash %s: %s",
                      path, strerror(errno));
        free(probe);
        return -1;
    }
    if (expected_sha256 && expected_sha256[0] &&
        strcmp(actual_sha, expected_sha256) != 0) {
        ota_set_error("activate rejected: sha256 mismatch for %s "
                      "(expected %.12s, actual %.12s)",
                      path, expected_sha256, actual_sha);
        free(probe);
        return -1;
    }
    /* ③ 内容寻址存储 → 先验 store 副本（校验对象与将落盘对象同源）
     * → intent 落盘 → 原子落盘 runtime。旧实现复制后才验 runtime，
     * 源被换成垃圾时垃圾已落 runtime、旧模型已毁（⑯ R2）。 */
    char store_path[OTA_PATH_LEN];
    if (ota_store_model(path, actual_sha, store_path, sizeof(store_path)) != 0) {
        ota_set_error("activate failed: store model %s: %s",
                      path, strerror(errno));
        free(probe);
        return -1;
    }
    if (tiny_mlp_load(probe, store_path) != 0) {
        ota_set_error("activate failed: stored model invalid: %s", store_path);
        free(probe);
        return -1;
    }
    if (ota_intent_write(id, store_path, actual_sha) != 0) {
        ota_set_error("activate failed: cannot write OTA intent for '%s'", id);
        free(probe);
        return -1;
    }
    int copy_rc = ota_atomic_copy(store_path, g.runtime_model_path,
                                  actual_sha, NULL);
    if (copy_rc < 0) {
        ota_intent_clear();
        ota_set_error("activate failed: atomic copy %s -> %s: %s",
                      store_path, g.runtime_model_path, strerror(errno));
        free(probe);
        return -1;
    }
    if (copy_rc > 0)
        LOG_ERROR("model_ota",
                  "runtime committed but dir fsync failed (durability unproven)");

    /* ④⑤ 锁内构造新状态 → registry 落盘 → 成功才提交内存状态。
     * registry 写失败：从旧 current 的 store 副本恢复 runtime 并删
     * intent（事务回滚）；恢复也失败则保留 intent + txn_inconsistent，
     * 重启恢复/人工裁决，health -1。绝不「runtime 新、账旧、报健康」。 */
    pthread_mutex_lock(&g.reg_mutex);
    int old_current = g.current_idx;
    int old_previous = g.previous_idx;
    int old_count = g.version_count;
    OtaVersion saved_slot;
    int slot = -1;
    for (int i = 0; i < g.version_count; i++)
        if (strcmp(g.versions[i].id, id) == 0) { slot = i; break; }
    int evicting = 0;
    if (slot < 0) {
        if (g.version_count >= OTA_MAX_VERSIONS) {
            for (int i = 0; i < g.version_count; i++) {
                if (i == g.current_idx || i == g.previous_idx) continue;
                if (slot < 0 ||
                    g.versions[i].loaded_at < g.versions[slot].loaded_at)
                    slot = i;
            }
            evicting = 1;
        } else {
            slot = g.version_count;
        }
    }
    if (slot < 0) {  /* 预检后状态变化的兜底：回滚 runtime */
        pthread_mutex_unlock(&g.reg_mutex);
        if (ota_restore_runtime_from_current() == 0) ota_intent_clear();
        else {
            pthread_mutex_lock(&g.reg_mutex);
            g.txn_inconsistent = 1;
            pthread_mutex_unlock(&g.reg_mutex);
        }
        ota_set_error("activate rejected: no evictable version slot");
        free(probe);
        return -1;
    }
    saved_slot = g.versions[slot];
    int saved_current_active = old_current >= 0 ? g.versions[old_current].active : 0;

    if (old_current >= 0 && old_current != slot) {
        g.previous_idx = old_current;
        g.versions[old_current].active = 0;
    }
    OtaVersion* v = &g.versions[slot];
    memset(v, 0, sizeof(*v));
    strncpy(v->id, id, OTA_ID_LEN - 1);
    strncpy(v->path, store_path, OTA_PATH_LEN - 1);
    strncpy(v->sha256, actual_sha, 64);
    v->loaded_at = (long)time(NULL);
    v->active = 1;
    g.current_idx = slot;
    if (!evicting && slot == old_count) g.version_count = old_count + 1;

    if (registry_save_locked() != 0) {
        g.versions[slot] = saved_slot;
        if (old_current >= 0) g.versions[old_current].active = saved_current_active;
        g.current_idx = old_current;
        g.previous_idx = old_previous;
        g.version_count = old_count;
        pthread_mutex_unlock(&g.reg_mutex);
        if (ota_restore_runtime_from_current() == 0) {
            ota_intent_clear();
            ota_set_error("activate failed: registry write failed for '%s'; "
                          "runtime rolled back, no reload sent", id);
        } else {
            pthread_mutex_lock(&g.reg_mutex);
            g.txn_inconsistent = 1;
            pthread_mutex_unlock(&g.reg_mutex);
            ota_set_error("activate failed: registry write failed for '%s' "
                          "and runtime rollback failed; intent kept, "
                          "health degraded", id);
        }
        free(probe);
        return -1;
    }
    ota_intent_clear();
    g.model_a = *probe;
    g.reload_count++;
    int reload_no = g.reload_count;
    /* 确认链：last_result 先 pending_reload，inference 回 ack 对账后
     * 才置 activated:/rollback:（⑯ R2，ack 证 inference 已换模型）。 */
    g.reload_state = 1;  /* pending */
    strncpy(g.pending_token, g.last_cmd_token, sizeof(g.pending_token) - 1);
    g.pending_token[sizeof(g.pending_token) - 1] = '\0';
    ota_make_nonce_locked(g.pending_nonce, sizeof(g.pending_nonce));
    char pending_nonce[64];
    snprintf(pending_nonce, sizeof(pending_nonce), "%s", g.pending_nonce);
    strncpy(g.pending_id, id, OTA_ID_LEN - 1);
    g.pending_id[OTA_ID_LEN - 1] = '\0';
    strncpy(g.pending_sha256, actual_sha, 64);
    g.pending_sha256[64] = '\0';
    snprintf(g.pending_result, sizeof(g.pending_result),
             "%s:%s", result_prefix, id);
    g.pending_deadline = (long)time(NULL) + 30;
    snprintf(g.last_result, sizeof(g.last_result), "pending_reload:%s", id);
    g.last_error[0] = '\0';
    pthread_mutex_unlock(&g.reg_mutex);
    free(probe);

    /* 发正确 reload 字段（布尔 true）+ id/sha 供 inference 对账回 ack。
     * publish 失败不假成功：置 reload_failed，modelctl rc=1。 */
    int publish_rc = -1;
    cJSON* sig_root = cJSON_CreateObject();
    if (sig_root) {
        cJSON_AddBoolToObject(sig_root, "reload", 1);
        cJSON_AddStringToObject(sig_root, "id", id);
        cJSON_AddStringToObject(sig_root, "path", g.runtime_model_path);
        cJSON_AddStringToObject(sig_root, "sha256", actual_sha);
        cJSON_AddStringToObject(sig_root, "nonce", pending_nonce);
        char* sig_s = cJSON_PrintUnformatted(sig_root);
        if (sig_s && g.transport)
            publish_rc = transport_publish(
                g.transport, "model_ota/active",
                (const uint8_t*)sig_s, (uint32_t)strlen(sig_s) + 1);
        free(sig_s);
        cJSON_Delete(sig_root);
    }
    if (publish_rc != 0) {
        ota_set_error("activate committed '%s' but reload publish failed "
                      "(rc=%d); inference NOT confirmed", id, publish_rc);
        /* ota_set_error 在 pending 期间只计数+日志（⑯ R4 抑制），
         * 终态 last_result/last_error 在此显式置入。 */
        pthread_mutex_lock(&g.reg_mutex);
        g.pending_token[0] = '\0';
        g.reload_state = 3;  /* failed: committed, inference unconfirmed */
        snprintf(g.last_result, sizeof(g.last_result),
                 "reload_failed:%s", id);
        /* ota_set_error 在 pending 期间被抑制（⑯ R4），终态
         * last_error 在此显式置入。 */
        snprintf(g.last_error, sizeof(g.last_error),
                 "activate committed '%s' but reload publish failed; "
                 "inference NOT confirmed", id);
        pthread_mutex_unlock(&g.reg_mutex);
        publish_status();
        return -1;
    }
    LOG_INFO("model_ota",
             "activated version '%s' from %s sha256=%.12s (reload #%d, "
             "awaiting inference ack)",
             id, path, actual_sha, reload_no);
    publish_status();
    return 0;
}

static void handle_cmd_locked(const char* json) {
    if (!json || json[0] == '\0') return;

    cJSON* root = cJSON_Parse(json);
    if (!root) {
        ota_set_error("invalid JSON command rejected: %.80s", json);
        return;
    }

    cJSON* j_cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(j_cmd) || !j_cmd->valuestring) {
        ota_set_error("command missing cmd field rejected");
        cJSON_Delete(root);
        return;
    }
    char cmd[32];
    strncpy(cmd, j_cmd->valuestring, sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';

    /* status 真只读（⑯ R4 H1）：在 BUSY 门与 seq/token 写入之前
     * 返回，只 publish_status。旧实现豁免 BUSY 后仍落入通用 token
     * 写入，pending 期间一条 status 就抹掉第一条命令的 ack 归属
     * （已确认成功报超时失败）。publish_status 内的 pending 超时
     * 裁决是状态机终态，不是归属覆写。 */
    if (strcmp(cmd, "status") == 0) {
        cJSON_Delete(root);
        publish_status();
        return;
    }

    /* BUSY 门（⑯ R3 H1）：reload pending 未决时新命令明确拒绝
     * （status 已在上方只读返回），绝不覆盖 last_cmd_token/
     * last_result/pending 单槽——旧实现第二条命令覆盖第一条 ack
     * 归属，第一条假失败、第二条可借第一条 ack 假成功。拒绝记
     * 环形表 rejected[]（⑯ R4），modelctl 按 token 立即 rc=1，
     * 不等超时。pending 已超时先裁决再放行。 */
    char rej_token[64] = {0};
    char busy_pending_id[OTA_ID_LEN] = {0};
    cJSON* j_seq0 = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (cJSON_IsNumber(j_seq0))
        snprintf(rej_token, sizeof(rej_token), "%ld",
                 (long)j_seq0->valuedouble);
    else if (cJSON_IsString(j_seq0) && j_seq0->valuestring &&
             strlen(j_seq0->valuestring) < sizeof(rej_token))
        strncpy(rej_token, j_seq0->valuestring, sizeof(rej_token) - 1);
    pthread_mutex_lock(&g.reg_mutex);
    ota_pending_expire_locked();
    int busy = ota_reload_pending_locked();
    if (busy) {
        g.busy_reject_count++;
        strncpy(g.last_rejected_token, rej_token,
                sizeof(g.last_rejected_token) - 1);
        g.last_rejected_token[sizeof(g.last_rejected_token) - 1] = '\0';
        snprintf(g.last_rejected_result,
                 sizeof(g.last_rejected_result),
                 "busy:pending_reload:%s", g.pending_id);
        /* 环形表同记一条（⑯ R4）：多条拒绝互不覆盖。 */
        strncpy(g.rejected_tokens[g.rejected_head], rej_token,
                sizeof(g.rejected_tokens[g.rejected_head]) - 1);
        g.rejected_tokens[g.rejected_head]
            [sizeof(g.rejected_tokens[g.rejected_head]) - 1] = '\0';
        snprintf(g.rejected_results[g.rejected_head],
                 sizeof(g.rejected_results[g.rejected_head]),
                 "busy:pending_reload:%s", g.pending_id);
        g.rejected_head = (g.rejected_head + 1) % OTA_REJECT_RING;
        snprintf(busy_pending_id, sizeof(busy_pending_id),
                 "%s", g.pending_id);
    }
    pthread_mutex_unlock(&g.reg_mutex);
    if (busy) {
        /* 日志用锁内快照，不解锁后读 g.pending_id（⑯ R4）。 */
        LOG_ERROR("model_ota",
                  "command '%s' rejected BUSY: reload of '%s' "
                  "awaiting inference ack", cmd, busy_pending_id);
        cJSON_Delete(root);
        publish_status();
        return;
    }

    /* 命令序号对账：seq 可为唯一 token 字符串（modelctl 现行）或数字
     * （旧调用方）。超长 token 拒绝，不截断对账（⑯ R2）。命令一开始
     * 置 last_result=pending:<cmd>，旧终态不得被本命令 ack 冒用。 */
    long seq = 0;
    char seq_token[64] = {0};
    cJSON* j_seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (cJSON_IsNumber(j_seq)) {
        seq = (long)j_seq->valuedouble;
        snprintf(seq_token, sizeof(seq_token), "%ld", seq);
    } else if (cJSON_IsString(j_seq) && j_seq->valuestring) {
        if (strlen(j_seq->valuestring) >= sizeof(seq_token)) {
            ota_set_error("command rejected: seq token oversize");
            cJSON_Delete(root);
            publish_status();
            return;
        }
        strncpy(seq_token, j_seq->valuestring, sizeof(seq_token) - 1);
    }
    pthread_mutex_lock(&g.reg_mutex);
    g.cmd_seq++;
    if (seq > 0) g.last_cmd_seq = seq;
    strncpy(g.last_cmd_token, seq_token, sizeof(g.last_cmd_token) - 1);
    g.last_cmd_token[sizeof(g.last_cmd_token) - 1] = '\0';
    snprintf(g.last_result, sizeof(g.last_result), "pending:%s", cmd);
    /* 本命令已被接受：同 token 的历史 BUSY 拒绝不再是当前裁决（R5）。 */
    ota_purge_rejected_locked(seq_token);
    pthread_mutex_unlock(&g.reg_mutex);

    /* "cmd":"load" */
    if (strcmp(cmd, "load") == 0) {
        char id[OTA_ID_LEN] = "unknown";
        char path[OTA_PATH_LEN] = {0};
        char sha[65] = {0};
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "id");
        if (cJSON_IsString(j) && j->valuestring) {
            if (strlen(j->valuestring) >= OTA_ID_LEN) {
                ota_set_error("load rejected: id oversize");
                cJSON_Delete(root);
                publish_status();
                return;
            }
            strncpy(id, j->valuestring, OTA_ID_LEN - 1);
        }
        j = cJSON_GetObjectItemCaseSensitive(root, "path");
        if (cJSON_IsString(j) && j->valuestring) {
            if (strlen(j->valuestring) >= OTA_PATH_LEN) {
                ota_set_error("load rejected: path oversize");
                cJSON_Delete(root);
                publish_status();
                return;
            }
            strncpy(path, j->valuestring, OTA_PATH_LEN - 1);
        }
        /* sha256 必填：缺省即绕过内容绑定 gate（⑯ R2）。现网唯一
         * 生产者 modelctl 已带 sha，不误伤。 */
        j = cJSON_GetObjectItemCaseSensitive(root, "sha256");
        if (!cJSON_IsString(j) || !j->valuestring ||
            strlen(j->valuestring) != 64) {
            ota_set_error("load rejected: sha256 required (64 hex chars)");
            cJSON_Delete(root);
            publish_status();
            return;
        }
        strncpy(sha, j->valuestring, 64);
        cJSON_Delete(root);
        if (path[0] == '\0') {
            ota_set_error("load rejected: missing path");
            publish_status();
            return;
        }
        activate_version(id, path, sha, "activated");
        publish_status();
        return;
    }

    /* "cmd":"rollback"：绑 registry 记录的内容哈希，源文件被换则拒绝；
     * 乒乓语义保留但明确：rollback 后 previous 变为回滚前 current，
     * 再 rollback 即切回。失败不增 rollback_count。 */
    if (strcmp(cmd, "rollback") == 0) {
        cJSON_Delete(root);
        char prev_id[OTA_ID_LEN] = {0};
        char prev_path[OTA_PATH_LEN] = {0};
        char prev_sha[65] = {0};
        pthread_mutex_lock(&g.reg_mutex);
        int prev = g.previous_idx;
        if (prev >= 0) {
            strncpy(prev_id, g.versions[prev].id, OTA_ID_LEN - 1);
            strncpy(prev_path, g.versions[prev].path, OTA_PATH_LEN - 1);
            strncpy(prev_sha, g.versions[prev].sha256, 64);
        }
        pthread_mutex_unlock(&g.reg_mutex);

        if (prev < 0) {
            ota_set_error("rollback rejected: no previous version");
            publish_status();
            return;
        }
        if (activate_version(prev_id, prev_path,
                             prev_sha[0] ? prev_sha : NULL,
                             "rollback") != 0) {
            LOG_ERROR("model_ota", "rollback to version '%s' failed", prev_id);
            publish_status();
            return;
        }
        pthread_mutex_lock(&g.reg_mutex);
        g.rollback_count++;
        int rb_no = g.rollback_count;
        /* last_result 由 inference ack 确认链置 rollback:<id>，
         * 此处不提前报成功（⑯ R2）。 */
        pthread_mutex_unlock(&g.reg_mutex);
        LOG_INFO("model_ota", "rollback to version '%s' (rollback #%d)",
                 prev_id, rb_no);
        publish_status();
        return;
    }

    /* "cmd":"ab_test"：model_b 严格校验+路径收紧+ratio 钳制，
     * 加载失败不启用（旧实现 ab_enabled 照开、未加载也计数冒充对比）。 */
    if (strcmp(cmd, "ab_test") == 0) {
        float ratio = g.ab_ratio;
        char mb_path[OTA_PATH_LEN] = {0};
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "enable");
        int enable = cJSON_IsTrue(j) ? 1 : 0;
        j = cJSON_GetObjectItemCaseSensitive(root, "ratio");
        if (cJSON_IsNumber(j)) ratio = (float)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "model_b_path");
        if (cJSON_IsString(j) && j->valuestring) {
            if (strlen(j->valuestring) >= OTA_PATH_LEN) {
                ota_set_error("ab_test rejected: model_b_path oversize");
                cJSON_Delete(root);
                publish_status();
                return;
            }
            strncpy(mb_path, j->valuestring, OTA_PATH_LEN - 1);
        }
        cJSON_Delete(root);

        if (!isfinite(ratio) || ratio < 0.0f || ratio > 1.0f) {
            ota_set_error("ab_test rejected: ratio %.3f outside [0,1]",
                          (double)ratio);
            publish_status();
            return;
        }
        TinyMLP* probe = NULL;
        if (enable && mb_path[0] != '\0') {
            if (!ota_path_allowed(mb_path)) {
                ota_set_error("ab_test rejected: model_b outside model root: %s",
                              mb_path);
                publish_status();
                return;
            }
            probe = (TinyMLP*)calloc(1, sizeof(TinyMLP));
            if (!probe || tiny_mlp_load(probe, mb_path) != 0) {
                ota_set_error("ab_test rejected: model_b validation failed: %s",
                              mb_path);
                free(probe);
                publish_status();
                return;
            }
        }
        pthread_mutex_lock(&g.reg_mutex);
        if (enable && mb_path[0] == '\0' && !g.model_b_loaded) {
            pthread_mutex_unlock(&g.reg_mutex);
            ota_set_error("ab_test rejected: enable without loaded model_b");
            publish_status();
            return;
        }
        g.ab_enabled = enable;
        g.ab_ratio = ratio;
        if (probe) {
            g.model_b = *probe;
            g.model_b_loaded = 1;
            strncpy(g.model_b_path, mb_path, OTA_PATH_LEN - 1);
            g.model_b_path[OTA_PATH_LEN - 1] = '\0';
        }
        int save_rc = registry_save_locked();
        snprintf(g.last_result, sizeof(g.last_result),
                 "ab_test:%s", enable ? "on" : "off");
        if (save_rc == 0) g.last_error[0] = '\0';
        pthread_mutex_unlock(&g.reg_mutex);
        free(probe);
        if (save_rc != 0)
            ota_set_error("ab_test applied in memory but registry write failed");
        LOG_INFO("model_ota", "ab_test %s ratio=%.2f model_b=%s",
                 enable ? "on" : "off", (double)ratio,
                 mb_path[0] ? mb_path : "(unchanged)");
        publish_status();
        return;
    }

    /* "cmd":"status" 已在入口只读返回（⑯ R4 H1），到此皆未知命令。 */
    ota_set_error("unknown command rejected: %.80s", json);
    cJSON_Delete(root);
    publish_status();
}

/* 双入口串行化（⑯ R2）：总线回调 on_ota_cmd 与命令文件轮询
 * poll_cmd_file 共用 cmd_mutex，整个命令处理（含激活事务）不交错。
 * activate/publish_status/ota_set_error 只锁 reg_mutex，无递归。 */
static void handle_cmd(const char* json) {
    pthread_mutex_lock(&g.cmd_mutex);
    handle_cmd_locked(json);
    pthread_mutex_unlock(&g.cmd_mutex);
}

/* inference reload 确认（⑯ R2）：id+sha 与 pending 对账才置终态；
 * 不匹配只计数+日志，不动 last_result（防伪造/陈旧 ack 冒充成功）。 */
static void on_reload_ack(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    uint32_t n = msg->data_size;
    if (n == 0 || n > 4096) return;
    char buf[4097];
    memcpy(buf, message_bus_message_data(msg), n);
    buf[n] = '\0';
    cJSON* root = cJSON_Parse(buf);
    if (!root) return;
    char id[OTA_ID_LEN] = {0};
    char sha[65] = {0};
    char nonce[64] = {0};
    char reason[96] = {0};
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(id, j->valuestring, OTA_ID_LEN - 1);
    j = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(sha, j->valuestring, 64);
    j = cJSON_GetObjectItemCaseSensitive(root, "nonce");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(nonce, j->valuestring, sizeof(nonce) - 1);
    j = cJSON_GetObjectItemCaseSensitive(root, "reason");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(reason, j->valuestring, sizeof(reason) - 1);
    int ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok")) ? 1 : 0;
    cJSON_Delete(root);

    pthread_mutex_lock(&g.reg_mutex);
    /* nonce 必须回带一致：陈旧 ack 同 id+sha 重放、伪造 ack 无 nonce
     * 均不匹配（⑯ R3）。pending_nonce 为空仅旧路径，不放行。 */
    int match = ota_reload_pending_locked() && id[0] &&
                strcmp(id, g.pending_id) == 0 &&
                strcmp(sha, g.pending_sha256) == 0 &&
                g.pending_nonce[0] &&
                strcmp(nonce, g.pending_nonce) == 0;
    if (!match) {
        g.reload_ack_mismatch_count++;
        pthread_mutex_unlock(&g.reg_mutex);
        LOG_ERROR("model_ota",
                  "reload_ack mismatch ignored (id='%s' ok=%d)", id, ok);
        return;
    }
    /* ack 归属恢复（⑯ R4 防御）：终态 token 以 pending 绑定值为准，
     * pending_token 接线发布/对账后清槽。recovery pending 无 token，
     * 不动 last_cmd_token。 */
    if (g.pending_token[0]) {
        strncpy(g.last_cmd_token, g.pending_token,
                sizeof(g.last_cmd_token) - 1);
        g.last_cmd_token[sizeof(g.last_cmd_token) - 1] = '\0';
        g.pending_token[0] = '\0';
    }
    if (ok) {
        g.reload_state = 2;  /* confirmed */
        strncpy(g.inference_confirmed_id, id, OTA_ID_LEN - 1);
        g.inference_confirmed_id[OTA_ID_LEN - 1] = '\0';
        strncpy(g.inference_confirmed_sha256, sha, 64);
        g.inference_confirmed_sha256[64] = '\0';
        strncpy(g.last_result, g.pending_result, sizeof(g.last_result) - 1);
        g.last_result[sizeof(g.last_result) - 1] = '\0';
        g.last_error[0] = '\0';
        g.reload_confirmed_count++;
        LOG_INFO("model_ota", "inference confirmed reload: %s",
                 g.last_result);
    } else {
        g.reload_state = 3;  /* failed: committed, inference unconfirmed */
        snprintf(g.last_result, sizeof(g.last_result),
                 "reload_failed:%s", id);
        snprintf(g.last_error, sizeof(g.last_error),
                 "inference reload failed for '%s': %s; activation "
                 "COMMITTED (registry/runtime=new model), inference "
                 "still runs previous model; health degraded until a "
                 "later activation is confirmed or inference restarts "
                 "on runtime", id, reason[0] ? reason : "unknown");
        g.reject_count++;
        LOG_ERROR("model_ota", "%s", g.last_error);
    }
    pthread_mutex_unlock(&g.reg_mutex);
    publish_status();
}

/* ─────────────────────────────────────────────────────────── */
/*  订阅回调                                                    */
/* ─────────────────────────────────────────────────────────── */

static void on_ota_cmd(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* 按 data_size 拷到有界缓冲再解析：旧实现把消息当 NUL 结尾字符串
     * 越界读。超长命令直接拒绝，不截断执行。 */
    uint32_t n = msg->data_size;
    if (n == 0 || n > 4096) {
        ota_set_error("ota cmd rejected: size %u outside (0,4096]", n);
        return;
    }
    char buf[4097];
    memcpy(buf, message_bus_message_data(msg), n);
    buf[n] = '\0';
    handle_cmd(buf);
}

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* fusion/localization now publishes cJSON */
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "v");
        if (cJSON_IsNumber(j)) g.ego_v = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "y");
        if (cJSON_IsNumber(j)) g.ego_y = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(root, "heading");
        if (cJSON_IsNumber(j)) g.ego_heading = j->valuedouble;
        cJSON_Delete(root);
    }
    g.has_fusion = 1;
}

/* ─────────────────────────────────────────────────────────── */
/*  命令文件轮询                                                */
/* ─────────────────────────────────────────────────────────── */

static void poll_cmd_file(void) {
    struct stat st;
    if (!ota_cmd_file_trusted(g.cmd_file, &st)) {
        /* 不存在是常态；存在但不可信（他人属主/符号链接/组可写）要报错
         * 且绝不执行、绝不清空（那是别人的文件）。用 mtime 去重防刷屏。 */
        struct stat lst;
        if (lstat(g.cmd_file, &lst) == 0 &&
            lst.st_mtime != g.cmd_file_mtime) {
            g.cmd_file_mtime = lst.st_mtime;
            ota_set_error("cmd file rejected: untrusted owner/permissions: %s",
                          g.cmd_file);
        }
        return;
    }
    if (st.st_size == 0) return;  /* 已清空 */
    if (st.st_size > 4096) {
        if (st.st_mtime != g.cmd_file_mtime || st.st_ino != g.cmd_file_ino) {
            g.cmd_file_mtime = st.st_mtime;
            g.cmd_file_ino = st.st_ino;
            ota_set_error("cmd file rejected: oversize %ld bytes",
                          (long)st.st_size);
        }
        return;  /* 不清空：留现场，modelctl ack 超时能感知失败 */
    }
    /* claim-by-rename（⑯ R2）：先把命令文件改名认领再处理。旧实现
     * 处理后截断同一 inode，处理期间 modelctl 写入的新命令会被截断
     * 误清（ack 超时才发现）。认领后新命令落在原路径，下轮处理。 */
    char claimed[OTA_PATH_LEN + 32];
    snprintf(claimed, sizeof(claimed), "%s.processing.%ld",
             g.cmd_file, (long)getpid());
    if (rename(g.cmd_file, claimed) != 0) return;  /* 竞态下轮再看 */
    struct stat cst;
    if (!ota_cmd_file_trusted(claimed, &cst)) {
        ota_set_error("cmd file rejected after claim: untrusted: %s",
                      claimed);
        unlink(claimed);
        return;
    }
    int fd = open(claimed, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) { unlink(claimed); return; }
    char cmd_buf[4097] = {0};
    ssize_t n = read(fd, cmd_buf, sizeof(cmd_buf) - 1);
    close(fd);
    if (n > 0) {
        cmd_buf[n] = '\0';
        handle_cmd(cmd_buf);
    }
    unlink(claimed);  /* 结果已进 status，以 ack 为准；防重启重放 */
}

/* ─────────────────────────────────────────────────────────── */
/*  A-B 影子推理                                                */
/* ─────────────────────────────────────────────────────────── */

static void run_ab_inference(void) {
    /* 状态快照进 reg_mutex：旧实现 ab_enabled/current/model_b_path/
     * ab_step 锁外读与命令入口竞态（⑯ R2 双入口面）。 */
    pthread_mutex_lock(&g.reg_mutex);
    int ab_enabled = g.ab_enabled;
    int a_loaded = g.model_a.loaded;
    int b_loaded = g.model_b_loaded;
    pthread_mutex_unlock(&g.reg_mutex);
    if (!ab_enabled || !g.has_fusion) return;
    if (!a_loaded && !b_loaded) return;

    float x4[4] = {
        (float)g.ego_v,
        (float)g.ego_y,
        (float)g.ego_heading,
        (float)g.ego_yaw_rate
    };

    float ya[TINY_MLP_MAX_OUT] = {0};
    float yb[TINY_MLP_MAX_OUT] = {0};
    int na = 0, nb = 0;

    pthread_mutex_lock(&g.reg_mutex);
    if (g.model_a.loaded) {
        float xa[TINY_MLP_MAX_IN] = {0};
        int in_a = g.model_a.in_dim <= 4 ? g.model_a.in_dim : 4;
        for (int i = 0; i < in_a; i++) xa[i] = x4[i];
        na = tiny_mlp_forward(&g.model_a, xa, ya);
    }
    if (g.model_b_loaded) {
        float xb[TINY_MLP_MAX_IN] = {0};
        int in_b = g.model_b.in_dim <= 4 ? g.model_b.in_dim : 4;
        for (int i = 0; i < in_b; i++) xb[i] = x4[i];
        nb = tiny_mlp_forward(&g.model_b, xb, yb);
    }

    /* A/B 选择（基于 ratio）: ab_step % 100 < ratio*100 则用 A。
     * 两模型都没真跑（未加载）不计数，delta=0 不冒充对比。 */
    if (na < 1 || nb < 1) {
        pthread_mutex_unlock(&g.reg_mutex);
        return;
    }
    g.ab_step++;
    int use_a = ((g.ab_step % 100) < (long)(g.ab_ratio * 100.0f));
    if (use_a) g.ab_count_a++; else g.ab_count_b++;

    char cur_id_buf[OTA_ID_LEN];
    char model_b_path_buf[OTA_PATH_LEN];
    long ab_step_snap = g.ab_step;
    snprintf(cur_id_buf, sizeof(cur_id_buf), "%s",
             g.current_idx >= 0 ? g.versions[g.current_idx].id : "a");
    snprintf(model_b_path_buf, sizeof(model_b_path_buf), "%s",
             g.model_b_path);
    pthread_mutex_unlock(&g.reg_mutex);

    /* 发布对比结果 */
    const char* cur_id = cur_id_buf;
    cJSON* ar_root = cJSON_CreateObject();
    cJSON_AddNumberToObject(ar_root, "step", ab_step_snap);
    cJSON_AddStringToObject(ar_root, "use", use_a ? "A" : "B");
    cJSON* a_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(a_obj, "id", cur_id);
    cJSON_AddNumberToObject(a_obj, "speed", na >= 1 ? (double)ya[0] : 0.0);
    cJSON_AddItemToObject(ar_root, "a", a_obj);
    cJSON* b_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(b_obj, "path", model_b_path_buf);
    cJSON_AddNumberToObject(b_obj, "speed", nb >= 1 ? (double)yb[0] : 0.0);
    cJSON_AddItemToObject(ar_root, "b", b_obj);
    cJSON_AddNumberToObject(ar_root, "delta",
            (na >= 1 && nb >= 1) ? (double)(ya[0] - yb[0]) : 0.0);
    char* ar_s = cJSON_PrintUnformatted(ar_root);
    transport_publish(g.transport, "model_ota/ab_result",
                      (const uint8_t*)ar_s, (uint32_t)strlen(ar_s) + 1);
    free(ar_s);
    cJSON_Delete(ar_root);
}

/* ─────────────────────────────────────────────────────────── */
/*  主循环（托管模式 execute）                                   */
/* ─────────────────────────────────────────────────────────── */

/* init 恢复改了 runtime（回滚/账实恢复）后通知 inference 重载并等
 * ack 确认（⑯ R3 H3）：inference 若已先加载未提交模型，文件恢复
 * 不等于内存恢复。execute 首轮发送（各节点 init 已订阅）。确认前
 * pending 占用单槽、新命令 BUSY；不确认则 unconfirmed+health 降级，
 * 不假装恢复完成。启动顺序依赖：inference 须在 pipeline 内。 */
static void ota_send_recovery_reload(void) {
    pthread_mutex_lock(&g.reg_mutex);
    if (!g.recovery_reload_needed) {
        pthread_mutex_unlock(&g.reg_mutex);
        return;
    }
    g.recovery_reload_needed = 0;
    if (g.current_idx < 0 || !g.versions[g.current_idx].sha256[0]) {
        /* recovery 静默放弃面（⑯ R4）：runtime 已被恢复改动但无
         * current/sha 可发确认信号，inference 可能仍跑未提交模型。
         * 置 unconfirmed + health 降级，不清标志装健康。 */
        const char* cid = g.current_idx >= 0
                          ? g.versions[g.current_idx].id : "unknown";
        g.reload_state = 4;  /* unconfirmed */
        snprintf(g.last_result, sizeof(g.last_result),
                 "reload_unconfirmed:%s", cid);
        snprintf(g.last_error, sizeof(g.last_error),
                 "recovery reload cannot confirm '%s' (no current "
                 "sha256); runtime was restored but inference may run "
                 "uncommitted model, health degraded", cid);
        g.reject_count++;
        pthread_mutex_unlock(&g.reg_mutex);
        LOG_ERROR("model_ota",
                  "recovery reload unconfirmable; health degraded");
        publish_status();
        return;
    }
    char id[OTA_ID_LEN], sha[65], nonce[64];
    snprintf(id, sizeof(id), "%s", g.versions[g.current_idx].id);
    snprintf(sha, sizeof(sha), "%s", g.versions[g.current_idx].sha256);
    g.reload_state = 1;
    g.pending_token[0] = '\0';
    ota_make_nonce_locked(g.pending_nonce, sizeof(g.pending_nonce));
    snprintf(nonce, sizeof(nonce), "%s", g.pending_nonce);
    strncpy(g.pending_id, id, OTA_ID_LEN - 1);
    g.pending_id[OTA_ID_LEN - 1] = '\0';
    strncpy(g.pending_sha256, sha, 64);
    g.pending_sha256[64] = '\0';
    snprintf(g.pending_result, sizeof(g.pending_result),
             "recovery_confirmed:%s", id);
    g.pending_deadline = (long)time(NULL) + 30;
    snprintf(g.last_result, sizeof(g.last_result),
             "pending_reload:%s", id);
    pthread_mutex_unlock(&g.reg_mutex);

    int publish_rc = -1;
    cJSON* sig_root = cJSON_CreateObject();
    if (sig_root) {
        cJSON_AddBoolToObject(sig_root, "reload", 1);
        cJSON_AddStringToObject(sig_root, "id", id);
        cJSON_AddStringToObject(sig_root, "path", g.runtime_model_path);
        cJSON_AddStringToObject(sig_root, "sha256", sha);
        cJSON_AddStringToObject(sig_root, "nonce", nonce);
        char* sig_s = cJSON_PrintUnformatted(sig_root);
        if (sig_s && g.transport)
            publish_rc = transport_publish(
                g.transport, "model_ota/active",
                (const uint8_t*)sig_s, (uint32_t)strlen(sig_s) + 1);
        free(sig_s);
        cJSON_Delete(sig_root);
    }
    if (publish_rc != 0) {
        pthread_mutex_lock(&g.reg_mutex);
        g.reload_state = 3;
        snprintf(g.last_result, sizeof(g.last_result),
                 "reload_failed:%s", id);
        snprintf(g.last_error, sizeof(g.last_error),
                 "recovery reload publish failed for '%s'; inference "
                 "may run uncommitted model, health degraded", id);
        g.reject_count++;
        pthread_mutex_unlock(&g.reg_mutex);
    } else {
        LOG_INFO("model_ota",
                 "recovery reload sent for '%s', awaiting inference ack",
                 id);
    }
    publish_status();
}

static int ota_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "model_ota");

    const useconds_t poll_us = (useconds_t)(g.poll_interval_ms * 1000);
    const double status_period = g.cfg_status_hz > 0.0 ? 1.0 / g.cfg_status_hz : 1.0;

    double accum_status = 0.0;
    double accum_ab     = 0.0;

    uint64_t t_last_us = clock_now_us();

    ota_send_recovery_reload();

    while (!task->should_stop) {
        usleep(poll_us);
        if (task->should_stop) break;

        uint64_t t_now_us = clock_now_us();
        double dt = (double)(t_now_us - t_last_us) * 1e-6;
        t_last_us = t_now_us;
        accum_status += dt;
        accum_ab     += dt;

        /* 1. 轮询命令文件 */
        poll_cmd_file();

        /* 2. A-B 影子推理（与 status 同频） */
        if (g.ab_enabled && accum_ab >= status_period) {
            accum_ab = 0.0;
            run_ab_inference();
        }

        /* 3. 发布 status */
        if (accum_status >= status_period) {
            accum_status = 0.0;
            publish_status();
        }
    }

    LOG_INFO("model_ota", "stopped (reload=%d rollback=%d)",
             g.reload_count, g.rollback_count);
    statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
    statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface ota_vtable = {
    .execute = ota_execute,
};

/* ─────────────────────────────────────────────────────────── */
/*  NodePlugin 实现                                             */
/* ─────────────────────────────────────────────────────────── */

static const char* s_inputs[]  = {
    "model_ota/cmd",
    "model_ota/reload_ack",
    "fusion/localization",
    NULL
};
static const char* s_outputs[] = {
    "model_ota/active",
    "model_ota/status",
    "model_ota/ab_result",
    NULL
};

static NodePlugin s_plugin;

static int ota_init(MessageBus* bus, Transport* transport,
                    DiscoveryManager* discovery, Scheduler* scheduler,
                    const char* params_json) {
    (void)bus;
    memset(&g, 0, sizeof(g));
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;

    /* 默认配置 */
    g.poll_interval_ms = 500;
    g.cfg_status_hz    = 1.0;
    g.cfg_ab_ratio     = 0.5;
    g.ab_ratio         = 0.5f;
    g.current_idx      = -1;
    g.previous_idx     = -1;
    strncpy(g.runtime_model_path, "tools/train/model.txt", OTA_PATH_LEN - 1);
    strncpy(g.registry_path,      "models/registry.json",  OTA_PATH_LEN - 1);
    strncpy(g.watch_dir,          "models",                 OTA_PATH_LEN - 1);
    strncpy(g.model_root,        "models",                 OTA_PATH_LEN - 1);
    strncpy(g.cmd_file,          OTA_CMD_FILE,             OTA_PATH_LEN - 1);
    strncpy(g.status_file,       OTA_STATUS_FILE,          OTA_PATH_LEN - 1);

    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (p) {
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(p, "poll_interval_ms");
            if (cJSON_IsNumber(j)) g.poll_interval_ms = j->valueint;
            j = cJSON_GetObjectItemCaseSensitive(p, "status_hz");
            if (cJSON_IsNumber(j)) g.cfg_status_hz = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "ab_ratio");
            if (cJSON_IsNumber(j)) g.ab_ratio = (float)j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(p, "runtime_model_path");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.runtime_model_path, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(p, "registry_path");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.registry_path, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(p, "watch_dir");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.watch_dir, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(p, "model_root");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.model_root, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(p, "cmd_file");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.cmd_file, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(p, "status_file");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(g.status_file, j->valuestring, OTA_PATH_LEN - 1);
            cJSON_Delete(p);
        }
    }

    pthread_mutex_init(&g.reg_mutex, NULL);
    pthread_mutex_init(&g.cmd_mutex, NULL);

    /* 陈旧命令文件：启动前预置的命令不执行（崩溃重放/预置攻击面）。
     * 记录其指纹，poll 只处理启动后新写入的命令；不清空他人文件，
     * 本 uid 的陈旧命令截断并报错留痕。 */
    {
        struct stat st;
        if (ota_cmd_file_trusted(g.cmd_file, &st) && st.st_size > 0) {
            LOG_ERROR("model_ota",
                      "ignoring stale cmd file present at startup: %s", g.cmd_file);
            int fd = open(g.cmd_file, O_WRONLY | O_TRUNC | O_NOFOLLOW);
            if (fd >= 0) close(fd);
            if (stat(g.cmd_file, &st) == 0) {
                g.cmd_file_mtime = st.st_mtime;
                g.cmd_file_size = 0;
                g.cmd_file_ino = st.st_ino;
            }
            strncpy(g.last_error, "stale cmd file at startup ignored",
                    sizeof(g.last_error) - 1);
        } else if (lstat(g.cmd_file, &st) == 0) {
            g.cmd_file_mtime = st.st_mtime;
            g.cmd_file_size = st.st_size;
            g.cmd_file_ino = st.st_ino;
        }
    }

    /* 残留 claim 文件（上次处理中崩溃）：不执行、报错删除。ack 超时
     * 已告知调用方未确认，重放会把陈旧命令当新命令（⑯ R2）。 */
    {
        /* 扫全部残留 claim（崩溃进程 pid 与重启 pid 不同，按当前 pid
         * 拼名永远清不掉，⑯ R3）：同目录下 <cmd basename>.processing.*
         * 的本 uid 普通文件（非符号链接）不执行、报错删除。 */
        char dir[OTA_PATH_LEN], base[OTA_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", g.cmd_file);
        char* slash = strrchr(dir, '/');
        if (slash) {
            snprintf(base, sizeof(base), "%s", slash + 1);
            *slash = '\0';
            if (dir[0] == '\0') snprintf(dir, sizeof(dir), "/");
        } else {
            snprintf(base, sizeof(base), "%s", g.cmd_file);
            snprintf(dir, sizeof(dir), ".");
        }
        char prefix[OTA_PATH_LEN + 16];
        snprintf(prefix, sizeof(prefix), "%s.processing.", base);
        size_t prefix_len = strlen(prefix);
        DIR* d = opendir(dir);
        if (d) {
            struct dirent* ent;
            while ((ent = readdir(d)) != NULL) {
                if (strncmp(ent->d_name, prefix, prefix_len) != 0) continue;
                char claimed[OTA_PATH_LEN + 64];
                if (snprintf(claimed, sizeof(claimed), "%s/%s",
                             dir, ent->d_name) >= (int)sizeof(claimed))
                    continue;
                struct stat cst;
                if (lstat(claimed, &cst) != 0) continue;
                if (!S_ISREG(cst.st_mode) || cst.st_uid != getuid()) {
                    LOG_ERROR("model_ota",
                              "stale claimed cmd file left (untrusted): %s",
                              claimed);
                    continue;
                }
                LOG_ERROR("model_ota",
                          "removing stale claimed cmd file at startup: %s",
                          claimed);
                unlink(claimed);
                strncpy(g.last_error,
                        "stale claimed cmd file at startup removed",
                        sizeof(g.last_error) - 1);
            }
            closedir(d);
        }
    }

    /* 加载持久化注册表（若存在） */
    registry_load();

    /* 事务恢复（⑯ R2）：intent 裁决/账实对账在 model_a 加载之前，
     * 恢复失败置 txn_inconsistent，health -1，不报假健康。 */
    if (!g.registry_corrupt) ota_txn_recover();

    /* 初始化 model_a 为当前 runtime 模型（严格校验，坏模型不报 loaded） */
    if (tiny_mlp_load(&g.model_a, g.runtime_model_path) == 0) {
        LOG_INFO("model_ota", "model_a loaded from runtime %s", g.runtime_model_path);
    } else {
        LOG_ERROR("model_ota", "runtime model invalid/missing: %s",
                  g.runtime_model_path);
    }

    /* 注册表为空且未损坏才造 initial；损坏时绝不覆盖（保 previous 历史）。
     * runtime 不存在/无效也不造假 initial active。 */
    if (g.version_count == 0 && !g.registry_corrupt) {
        char runtime_sha[65] = {0};
        if (g.model_a.loaded &&
            ota_sha256_file(g.runtime_model_path, runtime_sha) == 0) {
            OtaVersion* v = &g.versions[0];
            strncpy(v->id, "initial", OTA_ID_LEN - 1);
            /* initial 也存内容副本，否则首次激活覆盖 runtime 后无源回滚 */
            char store_path[OTA_PATH_LEN];
            if (ota_store_model(g.runtime_model_path, runtime_sha,
                                store_path, sizeof(store_path)) == 0)
                strncpy(v->path, store_path, OTA_PATH_LEN - 1);
            else {
                LOG_ERROR("model_ota",
                          "cannot store initial model copy; rollback to "
                          "initial will fail loudly after first activation");
                strncpy(v->path, g.runtime_model_path, OTA_PATH_LEN - 1);
            }
            v->path[OTA_PATH_LEN - 1] = '\0';
            strncpy(v->sha256, runtime_sha, 64);
            v->loaded_at = (long)time(NULL);
            v->active    = 1;
            g.version_count = 1;
            g.current_idx   = 0;
            if (registry_save_locked() != 0)
                LOG_ERROR("model_ota", "initial registry write failed");
        } else {
            LOG_ERROR("model_ota",
                      "no valid runtime model; not fabricating initial version");
            strncpy(g.last_error, "no valid runtime model at startup",
                    sizeof(g.last_error) - 1);
        }
    }

    /* 恢复 A-B 测试模型 B：registry 里的 model_b_path 也须过路径
     * 收紧，旧实现恢复时不校验、任意路径可被加载（⑯ R2）。 */
    if (g.model_b_path[0] != '\0') {
        if (!ota_path_allowed(g.model_b_path)) {
            LOG_ERROR("model_ota",
                      "registry model_b_path outside model root, "
                      "not loading: %s", g.model_b_path);
            g.ab_enabled = 0;
            strncpy(g.last_error,
                    "registry model_b_path outside model root",
                    sizeof(g.last_error) - 1);
        } else {
            g.model_b_loaded =
                (tiny_mlp_load(&g.model_b, g.model_b_path) == 0) ? 1 : 0;
            if (!g.model_b_loaded) g.ab_enabled = 0;
        }
    }

    transport_subscribe(transport, "model_ota/cmd",        on_ota_cmd, NULL);
    transport_subscribe(transport, "model_ota/reload_ack", on_reload_ack, NULL);
    transport_subscribe(transport, "fusion/localization",  on_fusion,  NULL);
    transport_advertise(transport, "model_ota/active",     0x4F544101u);
    transport_advertise(transport, "model_ota/status",     0x4F544102u);
    transport_advertise(transport, "model_ota/ab_result",  0x4F544103u);

    discovery_advertise(discovery, "model_ota/active",    0x4F544101u,
                        CAP_PUBLISHER, 1.0);
    discovery_advertise(discovery, "model_ota/status",    0x4F544102u,
                        CAP_PUBLISHER, g.cfg_status_hz);
    discovery_advertise(discovery, "model_ota/cmd",       0x4F544100u,
                        CAP_SUBSCRIBER, 0);

    statem_init(&g.sm, NULL, SM_STATE_INITIALIZED, "model_ota");
    statem_send_event(&g.sm, SM_EVENT_START, NULL);

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 取主循环轮询频率（usleep = poll_interval_ms * 1000us），与 execute()
     * 内 usleep 周期一致；cfg_status_hz 是 status 发布子频率，不作为循环速率。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "model_ota");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = g.poll_interval_ms > 0
                           ? 1000.0 / (double)g.poll_interval_ms : 0.0;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &ota_vtable, &cfg) != 0) {
        LOG_WARN("model_ota", "task_base_init failed");
        return -1;
    }

    LOG_INFO("model_ota",
             "initialized (versions=%d current='%s' poll=%dms ab=%s)",
             g.version_count,
             g.current_idx >= 0 ? g.versions[g.current_idx].id : "none",
             g.poll_interval_ms,
             g.ab_enabled ? "on" : "off");
    return 0;
}

static int ota_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * ota_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("model_ota", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("model_ota", "started (managed) [state=%s]",
             statem_state_name(&g.sm, g.sm.current));
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void ota_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（ota_execute 随即退出）。 */
    task_stop(&g.taskbase);
}

static void ota_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源。reg_mutex 与版本注册表持久化与此
     * 无关，保持原有清理流程不变。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    if (!g.registry_corrupt) {
        pthread_mutex_lock(&g.reg_mutex);
        int rc = registry_save_locked();
        pthread_mutex_unlock(&g.reg_mutex);
        if (rc != 0)
            LOG_ERROR("model_ota", "registry write failed at cleanup");
    }
    pthread_mutex_destroy(&g.reg_mutex);
    pthread_mutex_destroy(&g.cmd_mutex);
    LOG_INFO("model_ota", "cleanup done");
}

/* health 与真实状态挂钩：registry 损坏或 runtime 模型无效即不健康，
 * 不再恒 0 假绿。 */
static int ota_health(void) {
    /* 与 status health_ok 同源（⑯ R4）：reload failed/unconfirmed
     * 账实已是新模型、inference 未证换模型，不得报健康假绿；
     * pending 超时未裁决同样降级。 */
    pthread_mutex_lock(&g.reg_mutex);
    int ok = ota_health_ok_locked();
    pthread_mutex_unlock(&g.reg_mutex);
    return ok ? 0 : -1;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "model_ota",
    .version       = "1.0.0",
    .description   = "Model OTA + version management with A-B testing (Stage 4)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = ota_init,
    .start         = ota_start,
    .stop          = ota_stop,
    .cleanup       = ota_cleanup,
    .health        = ota_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
