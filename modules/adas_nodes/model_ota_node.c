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

/* ── 最大版本历史数 ─────────────────────────────────────────── */
#define OTA_MAX_VERSIONS  32
#define OTA_ID_LEN        64
#define OTA_PATH_LEN     256
#define OTA_CMD_FILE     "/tmp/flow_ota_cmd.json"
#define OTA_STATUS_FILE  "/tmp/flow_ota_status.json"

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
    char last_error[192];              /* 最近一次失败原因，status 下发 */
    char last_result[96];              /* 最近一次命令结果，modelctl 等 ack */
    long cmd_seq;                      /* 已处理命令序号（ack 对账） */
    long last_cmd_seq;                 /* 最近命令携带的 seq（0=无） */
    int  registry_corrupt;             /* 启动时 registry 解析失败（不覆盖） */
} g;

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
    if (rc != 0)
        LOG_ERROR("model_ota", "registry atomic write failed: %s (%s)",
                  g.registry_path, strerror(errno));
    free(buf);
    return rc;
}

static void registry_load(void) {
    FILE* f = fopen(g.registry_path, "r");
    if (!f) return;  /* 不存在 = 首次启动，正常 */

    /* 读取整个文件到缓冲（上限 1MiB，防畸形大文件） */
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    if (fsize <= 0 || fsize > 1024 * 1024) {
        fclose(f);
        if (fsize > 1024 * 1024) {
            g.registry_corrupt = 1;
            LOG_ERROR("model_ota", "registry too large (%ld bytes), refusing: %s",
                      fsize, g.registry_path);
        }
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
    if (!root) {
        /* 半截/损坏 registry：明确报错并标记，init 不得造 initial 覆盖它
         * （previous 历史还在文件里等人工修复），health 降级可见。 */
        g.registry_corrupt = 1;
        LOG_ERROR("model_ota",
                  "registry corrupt (JSON parse failed), NOT overwriting: %s",
                  g.registry_path);
        return;
    }

    char cur_id[OTA_ID_LEN] = {0};
    char prev_id[OTA_ID_LEN] = {0};

    cJSON* j;
    j = cJSON_GetObjectItemCaseSensitive(root, "current_id");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(cur_id, j->valuestring, OTA_ID_LEN - 1);
    j = cJSON_GetObjectItemCaseSensitive(root, "previous_id");
    if (cJSON_IsString(j) && j->valuestring)
        strncpy(prev_id, j->valuestring, OTA_ID_LEN - 1);

    cJSON* ab = cJSON_GetObjectItemCaseSensitive(root, "ab_test");
    if (cJSON_IsObject(ab)) {
        j = cJSON_GetObjectItemCaseSensitive(ab, "enabled");
        if (cJSON_IsBool(j)) g.ab_enabled = cJSON_IsTrue(j) ? 1 : 0;
        j = cJSON_GetObjectItemCaseSensitive(ab, "ratio");
        if (cJSON_IsNumber(j)) g.ab_ratio = (float)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(ab, "model_b_path");
        if (cJSON_IsString(j) && j->valuestring)
            strncpy(g.model_b_path, j->valuestring, OTA_PATH_LEN - 1);
    }

    cJSON* versions = cJSON_GetObjectItemCaseSensitive(root, "versions");
    if (cJSON_IsArray(versions)) {
        int nv = cJSON_GetArraySize(versions);
        if (nv > OTA_MAX_VERSIONS) nv = OTA_MAX_VERSIONS;
        for (int i = 0; i < nv; i++) {
            cJSON* v = cJSON_GetArrayItem(versions, i);
            if (!cJSON_IsObject(v)) continue;
            OtaVersion* ov = &g.versions[g.version_count];
            memset(ov, 0, sizeof(*ov));
            j = cJSON_GetObjectItemCaseSensitive(v, "id");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(ov->id, j->valuestring, OTA_ID_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(v, "path");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(ov->path, j->valuestring, OTA_PATH_LEN - 1);
            j = cJSON_GetObjectItemCaseSensitive(v, "sha256");
            if (cJSON_IsString(j) && j->valuestring &&
                strlen(j->valuestring) == 64)
                strncpy(ov->sha256, j->valuestring, 64);
            j = cJSON_GetObjectItemCaseSensitive(v, "loaded_at");
            if (cJSON_IsNumber(j)) ov->loaded_at = (long)j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(v, "active");
            if (cJSON_IsBool(j)) ov->active = cJSON_IsTrue(j) ? 1 : 0;
            if (ov->id[0] != '\0') g.version_count++;
        }
    }

    cJSON_Delete(root);

    /* 重建 current/previous 索引 */
    for (int i = 0; i < g.version_count; i++) {
        if (cur_id[0]  && strcmp(g.versions[i].id, cur_id)  == 0) g.current_idx  = i;
        if (prev_id[0] && strcmp(g.versions[i].id, prev_id) == 0) g.previous_idx = i;
    }
}

/* ─────────────────────────────────────────────────────────── */
/*  事务辅助                                                    */
/* ─────────────────────────────────────────────────────────── */

/* 记录失败：status 可见 + 计数。失败绝不只打日志装没事。 */
static void ota_set_error(const char* fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g.reg_mutex);
    strncpy(g.last_error, buf, sizeof(g.last_error) - 1);
    g.last_error[sizeof(g.last_error) - 1] = '\0';
    g.reject_count++;
    pthread_mutex_unlock(&g.reg_mutex);
    LOG_ERROR("model_ota", "%s", buf);
}

/* 内容寻址存储：激活前把模型存进 <model_root>/.ota_store/<sha256>.txt
 * 不可变副本，版本 path 指向它。旧实现 previous 只存源 path，initial
 * 的源就是 runtime 本身，激活一覆盖回滚源就没了（审计实锤）。
 * 已存在且哈希一致直接复用；失败返回 -1（激活中止，runtime 不动）。 */
static int ota_store_model(const char* src, const char* sha256,
                           char* store_path_out, size_t cap) {
    char dir[OTA_PATH_LEN + 32];
    if (snprintf(dir, sizeof(dir), "%s/.ota_store", g.model_root) >= (int)sizeof(dir))
        return -1;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return -1;
    if (snprintf(store_path_out, cap, "%s/%s.txt", dir, sha256) >= (int)cap)
        return -1;
    char existing[65] = {0};
    if (ota_sha256_file(store_path_out, existing) == 0 &&
        strcmp(existing, sha256) == 0)
        return 0;  /* 已有同内容副本 */
    return ota_atomic_copy(src, store_path_out, sha256, NULL);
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

/* ─────────────────────────────────────────────────────────── */
/*  状态发布                                                    */
/* ─────────────────────────────────────────────────────────── */

static void publish_status(void) {
    /* 快照后解锁再发布：旧实现无锁读 current/versions 与激活竞态。 */
    char cur_id[OTA_ID_LEN], prev_id[OTA_ID_LEN], cur_sha[65];
    char last_error[192], last_result[96];
    int version_count, reload_count, rollback_count, reject_count;
    int ab_enabled, registry_corrupt;
    float ab_ratio;
    long ab_a, ab_b, cmd_seq, last_cmd_seq;
    pthread_mutex_lock(&g.reg_mutex);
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
    registry_corrupt = g.registry_corrupt;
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
                            const char* expected_sha256) {
    if (!id || !id[0] || !path || !path[0]) {
        ota_set_error("activate rejected: missing id/path");
        return -1;
    }
    if (!ota_path_allowed(path)) {
        ota_set_error("activate rejected: path outside model root '%s': %s",
                      g.model_root, path);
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
    /* ③ 内容寻址存储（回滚源不可变）→ 原子落盘 runtime，边拷边验哈希。
     * 源在校验后被换/改，复制哈希在此兜底。 */
    char store_path[OTA_PATH_LEN];
    if (ota_store_model(path, actual_sha, store_path, sizeof(store_path)) != 0) {
        ota_set_error("activate failed: store model %s: %s",
                      path, strerror(errno));
        free(probe);
        return -1;
    }
    if (ota_atomic_copy(store_path, g.runtime_model_path,
                        actual_sha, NULL) != 0) {
        ota_set_error("activate failed: atomic copy %s -> %s: %s",
                      store_path, g.runtime_model_path, strerror(errno));
        free(probe);
        return -1;
    }
    /* 校验的必须是落盘的那份内容：哈希一致才证明 probe 与 runtime 同源。
     * 无 expected 时以实测哈希为准记录；probe 校验与复制之间源被换成
     * 另一份合法模型时，actual 与 probe 内容可能不同——再验 runtime 本身。 */
    if (tiny_mlp_load(probe, g.runtime_model_path) != 0) {
        ota_set_error("activate failed: runtime model invalid after copy: %s",
                      g.runtime_model_path);
        free(probe);
        return -1;
    }

    /* ④⑤ 锁内构造新状态 → registry 落盘 → 成功才提交内存状态。
     * registry 写失败则内存状态原样保留（runtime 已是新模型但 registry/
     * current 仍旧：报错可见，重启后 registry 与 runtime 哈希对账能发现；
     * 不发 reload 信号，inference 继续用旧模型，不假成功）。 */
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
            slot = 0;
            for (int i = 1; i < g.version_count; i++)
                if (i != g.previous_idx && i != g.current_idx &&
                    g.versions[i].loaded_at < g.versions[slot].loaded_at)
                    slot = i;
            evicting = 1;
        } else {
            slot = g.version_count;
        }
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
        /* 回滚内存状态 */
        g.versions[slot] = saved_slot;
        if (old_current >= 0) g.versions[old_current].active = saved_current_active;
        g.current_idx = old_current;
        g.previous_idx = old_previous;
        g.version_count = old_count;
        pthread_mutex_unlock(&g.reg_mutex);
        ota_set_error("activate failed: registry write failed for '%s' "
                      "(runtime copied but NOT activated, no reload sent)", id);
        free(probe);
        return -1;
    }
    g.model_a = *probe;
    g.reload_count++;
    int reload_no = g.reload_count;
    snprintf(g.last_result, sizeof(g.last_result), "activated:%s", id);
    g.last_error[0] = '\0';
    pthread_mutex_unlock(&g.reg_mutex);
    free(probe);

    /* 发正确 reload 字段（布尔 true），inference/bev 都认这个。 */
    cJSON* sig_root = cJSON_CreateObject();
    if (sig_root) {
        cJSON_AddBoolToObject(sig_root, "reload", 1);
        cJSON_AddStringToObject(sig_root, "id", id);
        cJSON_AddStringToObject(sig_root, "path", g.runtime_model_path);
        cJSON_AddStringToObject(sig_root, "sha256", actual_sha);
        char* sig_s = cJSON_PrintUnformatted(sig_root);
        if (sig_s && g.transport)
            transport_publish(g.transport, "model_ota/active",
                              (const uint8_t*)sig_s, (uint32_t)strlen(sig_s) + 1);
        free(sig_s);
        cJSON_Delete(sig_root);
    }
    LOG_INFO("model_ota", "activated version '%s' from %s sha256=%.12s (reload #%d)",
             id, path, actual_sha, reload_no);
    publish_status();
    return 0;
}

static void handle_cmd(const char* json) {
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

    /* 命令序号对账：modelctl 带 seq 等 ack，status 回 last_cmd_seq。 */
    long seq = 0;
    cJSON* j_seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (cJSON_IsNumber(j_seq)) seq = (long)j_seq->valuedouble;
    pthread_mutex_lock(&g.reg_mutex);
    g.cmd_seq++;
    if (seq > 0) g.last_cmd_seq = seq;
    pthread_mutex_unlock(&g.reg_mutex);

    /* "cmd":"load" */
    if (strcmp(cmd, "load") == 0) {
        char id[OTA_ID_LEN] = "unknown";
        char path[OTA_PATH_LEN] = {0};
        char sha[65] = {0};
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(root, "id");
        if (cJSON_IsString(j) && j->valuestring)
            strncpy(id, j->valuestring, OTA_ID_LEN - 1);
        j = cJSON_GetObjectItemCaseSensitive(root, "path");
        if (cJSON_IsString(j) && j->valuestring)
            strncpy(path, j->valuestring, OTA_PATH_LEN - 1);
        j = cJSON_GetObjectItemCaseSensitive(root, "sha256");
        if (cJSON_IsString(j) && j->valuestring) {
            if (strlen(j->valuestring) != 64) {
                ota_set_error("load rejected: sha256 must be 64 hex chars");
                cJSON_Delete(root);
                publish_status();
                return;
            }
            strncpy(sha, j->valuestring, 64);
        }
        cJSON_Delete(root);
        if (path[0] == '\0') {
            ota_set_error("load rejected: missing path");
            publish_status();
            return;
        }
        activate_version(id, path, sha[0] ? sha : NULL);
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
                             prev_sha[0] ? prev_sha : NULL) != 0) {
            LOG_ERROR("model_ota", "rollback to version '%s' failed", prev_id);
            publish_status();
            return;
        }
        pthread_mutex_lock(&g.reg_mutex);
        g.rollback_count++;
        int rb_no = g.rollback_count;
        snprintf(g.last_result, sizeof(g.last_result), "rollback:%s", prev_id);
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
        if (cJSON_IsString(j) && j->valuestring)
            strncpy(mb_path, j->valuestring, OTA_PATH_LEN - 1);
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

    /* "cmd":"status" */
    if (strcmp(cmd, "status") == 0) {
        cJSON_Delete(root);
        publish_status();
        return;
    }

    ota_set_error("unknown command rejected: %.80s", json);
    cJSON_Delete(root);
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
    /* mtime 秒粒度同秒命令会丢：叠加 size+inode 变化判定。 */
    if (st.st_mtime == g.cmd_file_mtime &&
        st.st_size == g.cmd_file_size &&
        st.st_ino == g.cmd_file_ino)
        return;
    g.cmd_file_mtime = st.st_mtime;
    g.cmd_file_size = st.st_size;
    g.cmd_file_ino = st.st_ino;

    if (st.st_size > 4096) {
        ota_set_error("cmd file rejected: oversize %ld bytes", (long)st.st_size);
        return;  /* 不清空：留现场，modelctl ack 超时能感知失败 */
    }
    int fd = open(g.cmd_file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return;
    char cmd_buf[4097] = {0};
    ssize_t n = read(fd, cmd_buf, sizeof(cmd_buf) - 1);
    close(fd);
    if (n <= 0) return;
    cmd_buf[n] = '\0';
    handle_cmd(cmd_buf);
    /* 处理后清空（截断同一 inode）：防重启重放。失败命令也清——结果已
     * 进 status last_error/last_result，留着会在下次启动被当陈旧命令
     * 忽略并报错，不如当场清掉以 ack 为准。 */
    fd = open(g.cmd_file, O_WRONLY | O_TRUNC | O_NOFOLLOW);
    if (fd >= 0) close(fd);
    struct stat st2;
    if (stat(g.cmd_file, &st2) == 0) {
        g.cmd_file_mtime = st2.st_mtime;
        g.cmd_file_size = 0;
        g.cmd_file_ino = st2.st_ino;
    }
}

/* ─────────────────────────────────────────────────────────── */
/*  A-B 影子推理                                                */
/* ─────────────────────────────────────────────────────────── */

static void run_ab_inference(void) {
    if (!g.ab_enabled || !g.has_fusion) return;
    if (!g.model_a.loaded && !g.model_b_loaded) return;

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

    pthread_mutex_unlock(&g.reg_mutex);

    /* 发布对比结果 */
    const char* cur_id = (g.current_idx >= 0) ? g.versions[g.current_idx].id : "a";
    cJSON* ar_root = cJSON_CreateObject();
    cJSON_AddNumberToObject(ar_root, "step", g.ab_step);
    cJSON_AddStringToObject(ar_root, "use", use_a ? "A" : "B");
    cJSON* a_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(a_obj, "id", cur_id);
    cJSON_AddNumberToObject(a_obj, "speed", na >= 1 ? (double)ya[0] : 0.0);
    cJSON_AddItemToObject(ar_root, "a", a_obj);
    cJSON* b_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(b_obj, "path", g.model_b_path);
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

static int ota_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "model_ota");

    const useconds_t poll_us = (useconds_t)(g.poll_interval_ms * 1000);
    const double status_period = g.cfg_status_hz > 0.0 ? 1.0 / g.cfg_status_hz : 1.0;

    double accum_status = 0.0;
    double accum_ab     = 0.0;

    uint64_t t_last_us = clock_now_us();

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

    /* 加载持久化注册表（若存在） */
    registry_load();

    /* 初始化 model_a 为当前 runtime 模型（严格校验，坏模型不报 loaded） */
    if (tiny_mlp_load(&g.model_a, g.runtime_model_path) == 0) {
        LOG_INFO("model_ota", "model_a loaded from runtime %s", g.runtime_model_path);
    } else {
        LOG_ERROR("model_ota", "runtime model invalid/missing: %s",
                  g.runtime_model_path);
    }

    /* registry 与 runtime 内容对账：激活事务在 registry 写失败时 runtime
     * 已换新模型，重启在此发现哈希不一致并报错，不静默当一致。 */
    if (g.current_idx >= 0 && g.versions[g.current_idx].sha256[0]) {
        char runtime_sha[65] = {0};
        if (ota_sha256_file(g.runtime_model_path, runtime_sha) != 0 ||
            strcmp(runtime_sha, g.versions[g.current_idx].sha256) != 0) {
            LOG_ERROR("model_ota",
                      "runtime model hash != registry current '%s' "
                      "(interrupted activation or tampering)",
                      g.versions[g.current_idx].id);
            strncpy(g.last_error,
                    "runtime hash mismatch vs registry current",
                    sizeof(g.last_error) - 1);
        }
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

    /* 恢复 A-B 测试模型 B */
    if (g.model_b_path[0] != '\0')
        g.model_b_loaded = (tiny_mlp_load(&g.model_b, g.model_b_path) == 0) ? 1 : 0;

    transport_subscribe(transport, "model_ota/cmd",        on_ota_cmd, NULL);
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
    LOG_INFO("model_ota", "cleanup done");
}

/* health 与真实状态挂钩：registry 损坏或 runtime 模型无效即不健康，
 * 不再恒 0 假绿。 */
static int ota_health(void) {
    if (g.registry_corrupt) return -1;
    if (!g.model_a.loaded) return -1;
    return 0;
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
