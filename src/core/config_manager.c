#include "config_manager.h"
#include "error_codes.h"
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ── 配置严格化契约（2026-12-18 ⑤ 第一刀）──────────────────
 * 已知字段类型错误 / 枚举非法（如 scheduler.mode 拼写错误）/ 数值越界 /
 * 必填缺失 / 字符串超长：config_load 失败返回 NULL，stderr 点名字段路径，
 * 不静默取默认、不静默切模式、不截断冒充成功。
 * 未知字段：stderr WARN 点名后继续（存量配置有 _comment/_governance 等
 * 注释与治理字段，一刀切失败会误伤；_comment* 不警告）。
 * 缺省值只在字段缺席时使用，字段在场但写错必须暴露。 */

static void cfg_err(const char* path, const char* msg) {
    fprintf(stderr, "[config] %s: %s\n", path, msg);
}

static void warn_unknown_fields(const cJSON* obj, const char* const* known,
                                int n_known, const char* path) {
    const cJSON* child;
    cJSON_ArrayForEach(child, obj) {
        if (!child->string) continue;
        if (strncmp(child->string, "_comment", 8) == 0) continue;
        int found = 0;
        for (int i = 0; i < n_known; i++)
            if (strcmp(child->string, known[i]) == 0) { found = 1; break; }
        if (!found)
            fprintf(stderr, "[config] WARN unknown field '%s.%s' ignored\n",
                    path, child->string);
    }
}

/* 返回 1=在场且已写入，0=缺席，-1=写错（已点名报错）。 */
static int get_string(const cJSON* obj, const char* key, const char* path,
                      char* dest, size_t dest_size, int required) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    char p[160];
    snprintf(p, sizeof(p), "%s.%s", path, key);
    if (!j) {
        if (required) { cfg_err(p, "required field missing"); return -1; }
        return 0;
    }
    if (!cJSON_IsString(j) || !j->valuestring) {
        cfg_err(p, "expected string");
        return -1;
    }
    if (required && !j->valuestring[0]) {
        cfg_err(p, "must not be empty");
        return -1;
    }
    if (strlen(j->valuestring) >= dest_size) {
        cfg_err(p, "string too long (would be truncated)");
        return -1;
    }
    snprintf(dest, dest_size, "%s", j->valuestring);
    return 1;
}

static int get_int(const cJSON* obj, const char* key, const char* path,
                   long min, long max, int* dest) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    char p[160];
    snprintf(p, sizeof(p), "%s.%s", path, key);
    if (!j) return 0;
    if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
        j->valuedouble != (double)(long)j->valuedouble) {
        cfg_err(p, "expected integer");
        return -1;
    }
    long v = (long)j->valuedouble;
    if (v < min || v > max) {
        char msg[96];
        snprintf(msg, sizeof(msg), "value %ld out of range [%ld, %ld]", v, min, max);
        cfg_err(p, msg);
        return -1;
    }
    *dest = (int)v;
    return 1;
}

static int get_bool(const cJSON* obj, const char* key, const char* path, bool* dest) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!j) return 0;
    if (!cJSON_IsBool(j)) {
        char p[160];
        snprintf(p, sizeof(p), "%s.%s", path, key);
        cfg_err(p, "expected bool");
        return -1;
    }
    *dest = cJSON_IsTrue(j);
    return 1;
}

static char* read_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return NULL;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len < 0) { fclose(f); return NULL; }
    rewind(f);

    char* buf = (char*)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }

    size_t read = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (read != (size_t)len) { free(buf); return NULL; }
    buf[read] = '\0';
    return buf;
}

static int parse_topics(ProcessConfig* pc, const cJSON* item, const char* path);
static int parse_scheduling(ProcessConfig* pc, const cJSON* item, const char* path);

LauncherConfig* config_load(const char* config_file) {
    if (!config_file) return NULL;

    char* content = read_file(config_file);
    if (!content) {
        fprintf(stderr, "[config] cannot read '%s'\n", config_file);
        return NULL;
    }

    cJSON* root = cJSON_Parse(content);
    free(content);
    if (!root) {
        fprintf(stderr, "[config] '%s': invalid JSON\n", config_file);
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cfg_err(config_file, "root must be a JSON object");
        cJSON_Delete(root);
        return NULL;
    }

    LauncherConfig* cfg = (LauncherConfig*)calloc(1, sizeof(LauncherConfig));
    if (!cfg) { cJSON_Delete(root); return NULL; }

    /* scheduler.mode 缺省 = CHOREO(1)：历史默认，字段缺席时保持；
     * 字段在场但拼写错误在下面严格报错，不再静默切 classic。 */
    cfg->scheduler.mode = 1;  /* SCHEDULER_MODE_CHOREO */
    cfg->monitor_interval = 5;
    snprintf(cfg->profile, sizeof(cfg->profile), "default");

    static const char* const top_known[] = {
        "log_file", "log_level", "monitor_interval", "enable_monitor",
        "profile", "scheduler", "processes", "allow_hung_subs",
    };
    warn_unknown_fields(root, top_known,
                        (int)(sizeof(top_known) / sizeof(top_known[0])), "config");

#define CFG_FAIL() do { cJSON_Delete(root); config_free(cfg); return NULL; } while (0)

    if (get_string(root, "log_file", "config", cfg->log_file,
                   sizeof(cfg->log_file), 0) < 0) CFG_FAIL();
    if (get_int(root, "log_level", "config", 0, 10, &cfg->log_level) < 0) CFG_FAIL();
    if (get_int(root, "monitor_interval", "config", 0, 86400,
                &cfg->monitor_interval) < 0) CFG_FAIL();
    if (get_bool(root, "enable_monitor", "config", &cfg->enable_monitor) < 0) CFG_FAIL();
    {
        /* allow_hung_subs: topic 字符串数组，由 launcher 侧单独消费，
         * 此处只验形态，写错类型仍点名失败。 */
        const cJSON* jah = cJSON_GetObjectItemCaseSensitive(root, "allow_hung_subs");
        if (jah) {
            if (!cJSON_IsArray(jah)) {
                cfg_err("config.allow_hung_subs", "expected array of topic strings");
                CFG_FAIL();
            }
            const cJSON* t;
            cJSON_ArrayForEach(t, jah) {
                if (!cJSON_IsString(t) || !t->valuestring || !t->valuestring[0]) {
                    cfg_err("config.allow_hung_subs", "entries must be non-empty strings");
                    CFG_FAIL();
                }
            }
        }
    }
    if (get_string(root, "profile", "config", cfg->profile,
                   sizeof(cfg->profile), 0) < 0) CFG_FAIL();
    if (strcmp(cfg->profile, "default") != 0 &&
        strcmp(cfg->profile, "experimental") != 0 &&
        strcmp(cfg->profile, "hw") != 0) {
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "unknown profile '%s' (want default|experimental|hw)", cfg->profile);
        cfg_err("config.profile", msg);
        CFG_FAIL();
    }

    /* ── scheduler (global) ───────────────────────────── */
    const cJSON* jsch = cJSON_GetObjectItemCaseSensitive(root, "scheduler");
    if (jsch) {
        if (!cJSON_IsObject(jsch)) {
            cfg_err("config.scheduler", "expected object");
            CFG_FAIL();
        }
        static const char* const sch_known[] = {"mode", "worker_threads", "tick_us"};
        warn_unknown_fields(jsch, sch_known, 3, "config.scheduler");
        char mode[32] = {0};
        int has_mode = get_string(jsch, "mode", "config.scheduler",
                                  mode, sizeof(mode), 0);
        if (has_mode < 0) CFG_FAIL();
        if (has_mode == 1) {
            if (strcmp(mode, "choreo") == 0)       cfg->scheduler.mode = 1;
            else if (strcmp(mode, "classic") == 0) cfg->scheduler.mode = 0;
            else {
                char msg[96];
                snprintf(msg, sizeof(msg),
                         "unknown mode '%s' (want choreo|classic)", mode);
                cfg_err("config.scheduler.mode", msg);
                CFG_FAIL();
            }
        }
        if (get_int(jsch, "worker_threads", "config.scheduler", 0, 1024,
                    &cfg->scheduler.worker_threads) < 0) CFG_FAIL();
        if (get_int(jsch, "tick_us", "config.scheduler", 0, 10000000,
                    &cfg->scheduler.tick_us) < 0) CFG_FAIL();
    }

    /* ── processes ────────────────────────────────────── */
    const cJSON* jprocs = cJSON_GetObjectItemCaseSensitive(root, "processes");
    if (jprocs) {
        if (!cJSON_IsArray(jprocs)) {
            cfg_err("config.processes", "expected array");
            CFG_FAIL();
        }
        int count = cJSON_GetArraySize(jprocs);
        cfg->processes = (ProcessConfig*)calloc((size_t)(count > 0 ? count : 1),
                                                sizeof(ProcessConfig));
        if (!cfg->processes) CFG_FAIL();
        cfg->process_count = 0;

        static const char* const proc_known[] = {
            "name", "library_path", "config_data", "priority", "auto_start",
            "publish", "subscribe", "depends", "params", "scheduling",
            "resources",
        };
        const cJSON* item;
        int idx = 0;
        cJSON_ArrayForEach(item, jprocs) {
            char path[64];
            snprintf(path, sizeof(path), "config.processes[%d]", idx++);
            if (!cJSON_IsObject(item)) {
                cfg_err(path, "expected object");
                CFG_FAIL();
            }
            warn_unknown_fields(item, proc_known,
                                (int)(sizeof(proc_known) / sizeof(proc_known[0])), path);
            ProcessConfig* pc = &cfg->processes[cfg->process_count];
            pc->scheduling.cpuset_start = 0;
            pc->scheduling.cpuset_end = -1;

            if (get_string(item, "name", path, pc->name,
                           sizeof(pc->name), 1) < 0) CFG_FAIL();
            if (get_string(item, "library_path", path, pc->library_path,
                           sizeof(pc->library_path), 1) < 0) CFG_FAIL();
            if (get_string(item, "config_data", path, pc->config_data,
                           sizeof(pc->config_data), 0) < 0) CFG_FAIL();
            if (get_int(item, "priority", path, -1000, 1000, &pc->priority) < 0)
                CFG_FAIL();
            if (get_bool(item, "auto_start", path, &pc->auto_start) < 0) CFG_FAIL();

            /* 重名进程：WARN 点名不失败——存量 pipeline_windows.json 有
             * 整段重复的 monitor 条目，第一刀不擅自改存量配置；
             * 配置去重后应升为失败（见报告登记）。 */
            for (int k = 0; k < cfg->process_count; k++) {
                if (strcmp(cfg->processes[k].name, pc->name) == 0) {
                    fprintf(stderr,
                            "[config] WARN %s: duplicate process name '%s'\n",
                            path, pc->name);
                    break;
                }
            }

            if (parse_topics(pc, item, path) < 0) CFG_FAIL();

            /* depends */
            const cJSON* jdep = cJSON_GetObjectItemCaseSensitive(item, "depends");
            if (jdep) {
                if (!cJSON_IsArray(jdep)) {
                    char p[96]; snprintf(p, sizeof(p), "%s.depends", path);
                    cfg_err(p, "expected array");
                    CFG_FAIL();
                }
                int n = cJSON_GetArraySize(jdep);
                if (n > PROC_MAX_DEPS) {
                    char p[96]; snprintf(p, sizeof(p), "%s.depends", path);
                    cfg_err(p, "too many entries (would be truncated)");
                    CFG_FAIL();
                }
                for (int k = 0; k < n; k++) {
                    const cJSON* jd = cJSON_GetArrayItem(jdep, k);
                    if (!cJSON_IsString(jd) || !jd->valuestring ||
                        !jd->valuestring[0] ||
                        strlen(jd->valuestring) >= sizeof(pc->depends[k])) {
                        char p[96]; snprintf(p, sizeof(p), "%s.depends[%d]", path, k);
                        cfg_err(p, "expected non-empty string within length limit");
                        CFG_FAIL();
                    }
                    snprintf(pc->depends[k], sizeof(pc->depends[k]),
                             "%s", jd->valuestring);
                    pc->depends_count++;
                }
            }

            /* resources */
            const cJSON* jres = cJSON_GetObjectItemCaseSensitive(item, "resources");
            if (jres) {
                char rp[96];
                snprintf(rp, sizeof(rp), "%s.resources", path);
                if (!cJSON_IsObject(jres)) { cfg_err(rp, "expected object"); CFG_FAIL(); }
                static const char* const res_known[] = {
                    "max_memory_mb", "max_cpu_percent"};
                warn_unknown_fields(jres, res_known, 2, rp);
                if (get_int(jres, "max_memory_mb", rp, 0, 1048576,
                            &pc->resources.max_memory_mb) < 0) CFG_FAIL();
                if (get_int(jres, "max_cpu_percent", rp, 0, 10000,
                            &pc->resources.max_cpu_percent) < 0) CFG_FAIL();
            }

            /* params：内嵌对象或转义 JSON 字符串两种形态都支持；
             * 其他类型 / 超长严格报错，不静默丢弃或截断。 */
            const cJSON* jprm = cJSON_GetObjectItemCaseSensitive(item, "params");
            if (jprm) {
                char pp[96];
                snprintf(pp, sizeof(pp), "%s.params", path);
                if (cJSON_IsObject(jprm)) {
                    char* ps = cJSON_PrintUnformatted(jprm);
                    if (!ps) { cfg_err(pp, "cannot serialize params object"); CFG_FAIL(); }
                    if (strlen(ps) >= sizeof(pc->params)) {
                        free(ps);
                        cfg_err(pp, "params too long (would be truncated)");
                        CFG_FAIL();
                    }
                    snprintf(pc->params, sizeof(pc->params), "%s", ps);
                    free(ps);
                } else if (cJSON_IsString(jprm) && jprm->valuestring) {
                    if (strlen(jprm->valuestring) >= sizeof(pc->params)) {
                        cfg_err(pp, "params too long (would be truncated)");
                        CFG_FAIL();
                    }
                    snprintf(pc->params, sizeof(pc->params), "%s", jprm->valuestring);
                } else {
                    cfg_err(pp, "expected object or JSON string");
                    CFG_FAIL();
                }
            }

            if (parse_scheduling(pc, item, path) < 0) CFG_FAIL();

            cfg->process_count++;
        }
    }

    cJSON_Delete(root);
    return cfg;
#undef CFG_FAIL
}

static int parse_topics(ProcessConfig* pc, const cJSON* item, const char* path) {
    /* publish */
    const cJSON* jpub = cJSON_GetObjectItemCaseSensitive(item, "publish");
    if (jpub) {
        char pp[96];
        snprintf(pp, sizeof(pp), "%s.publish", path);
        if (!cJSON_IsArray(jpub)) { cfg_err(pp, "expected array"); return -1; }
        int n = cJSON_GetArraySize(jpub);
        if (n > PROC_MAX_TOPICS) {
            cfg_err(pp, "too many entries (would be truncated)");
            return -1;
        }
        static const char* const pub_known[] = {"topic", "type", "qos"};
        static const char* const qos_known[] = {
            "depth", "policy", "reliability", "deadline_ms", "lifespan_ms"};
        for (int k = 0; k < n; k++) {
            const cJSON* jt = cJSON_GetArrayItem(jpub, k);
            char tp[128];
            snprintf(tp, sizeof(tp), "%s[%d]", pp, k);
            if (!cJSON_IsObject(jt)) { cfg_err(tp, "expected object"); return -1; }
            warn_unknown_fields(jt, pub_known, 3, tp);
            TopicDecl* td = &pc->publish[pc->publish_count];
            if (get_string(jt, "topic", tp, td->topic, sizeof(td->topic), 1) < 0)
                return -1;
            if (get_string(jt, "type", tp, td->type, sizeof(td->type), 0) < 0)
                return -1;
            const cJSON* jqos = cJSON_GetObjectItemCaseSensitive(jt, "qos");
            if (jqos) {
                char qp[160];
                snprintf(qp, sizeof(qp), "%s.qos", tp);
                if (!cJSON_IsObject(jqos)) { cfg_err(qp, "expected object"); return -1; }
                warn_unknown_fields(jqos, qos_known, 5, qp);
                if (get_int(jqos, "depth", qp, 0, 1000000, &td->qos_depth) < 0)
                    return -1;
                if (get_string(jqos, "policy", qp, td->qos_policy,
                               sizeof(td->qos_policy), 0) < 0) return -1;
                if (td->qos_policy[0] &&
                    strcmp(td->qos_policy, "drop_oldest") != 0 &&
                    strcmp(td->qos_policy, "drop_latest") != 0 &&
                    strcmp(td->qos_policy, "block") != 0) {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "unknown policy '%s'", td->qos_policy);
                    char fp[192]; snprintf(fp, sizeof(fp), "%s.policy", qp);
                    cfg_err(fp, msg);
                    return -1;
                }
                if (get_string(jqos, "reliability", qp, td->qos_reliability,
                               sizeof(td->qos_reliability), 0) < 0) return -1;
                if (td->qos_reliability[0] &&
                    strcmp(td->qos_reliability, "best_effort") != 0 &&
                    strcmp(td->qos_reliability, "reliable") != 0) {
                    char msg[96];
                    snprintf(msg, sizeof(msg),
                             "unknown reliability '%s'", td->qos_reliability);
                    char fp[192]; snprintf(fp, sizeof(fp), "%s.reliability", qp);
                    cfg_err(fp, msg);
                    return -1;
                }
                if (get_int(jqos, "deadline_ms", qp, 0, 3600000,
                            &td->qos_deadline_ms) < 0) return -1;
                if (get_int(jqos, "lifespan_ms", qp, 0, 3600000,
                            &td->qos_lifespan_ms) < 0) return -1;
            }
            pc->publish_count++;
        }
    }

    /* subscribe */
    const cJSON* jsub = cJSON_GetObjectItemCaseSensitive(item, "subscribe");
    if (jsub) {
        char sp[96];
        snprintf(sp, sizeof(sp), "%s.subscribe", path);
        if (!cJSON_IsArray(jsub)) { cfg_err(sp, "expected array"); return -1; }
        int n = cJSON_GetArraySize(jsub);
        if (n > PROC_MAX_TOPICS) {
            cfg_err(sp, "too many entries (would be truncated)");
            return -1;
        }
        static const char* const sub_known[] = {"topic", "type", "remap", "qos"};
        for (int k = 0; k < n; k++) {
            const cJSON* jt = cJSON_GetArrayItem(jsub, k);
            char tp[128];
            snprintf(tp, sizeof(tp), "%s[%d]", sp, k);
            TopicDecl* td = &pc->subscribe[pc->subscribe_count];
            if (cJSON_IsString(jt) && jt->valuestring) {
                if (!jt->valuestring[0] ||
                    strlen(jt->valuestring) >= sizeof(td->topic)) {
                    cfg_err(tp, "topic name empty or too long");
                    return -1;
                }
                snprintf(td->topic, sizeof(td->topic), "%s", jt->valuestring);
            } else if (cJSON_IsObject(jt)) {
                warn_unknown_fields(jt, sub_known, 4, tp);
                if (get_string(jt, "topic", tp, td->topic,
                               sizeof(td->topic), 1) < 0) return -1;
                if (get_string(jt, "type", tp, td->type,
                               sizeof(td->type), 0) < 0) return -1;
                if (get_string(jt, "remap", tp, td->remap,
                               sizeof(td->remap), 0) < 0) return -1;
            } else {
                cfg_err(tp, "expected topic string or object");
                return -1;
            }
            pc->subscribe_count++;
        }
    }
    return 0;
}

static int parse_scheduling(ProcessConfig* pc, const cJSON* item, const char* path) {
    const cJSON* jsched = cJSON_GetObjectItemCaseSensitive(item, "scheduling");
    if (!jsched) return 0;
    char sp[96];
    snprintf(sp, sizeof(sp), "%s.scheduling", path);
    if (!cJSON_IsObject(jsched)) { cfg_err(sp, "expected object"); return -1; }
    static const char* const sched_known[] = {
        "priority", "max_frequency_hz", "cpu_affinity", "cpuset"};
    warn_unknown_fields(jsched, sched_known, 4, sp);

    const cJSON* jp = cJSON_GetObjectItemCaseSensitive(jsched, "priority");
    if (jp) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.priority", sp);
        if (cJSON_IsString(jp) && jp->valuestring) {
            if      (strcmp(jp->valuestring, "critical") == 0) pc->scheduling.priority = 3;
            else if (strcmp(jp->valuestring, "high") == 0)     pc->scheduling.priority = 2;
            else if (strcmp(jp->valuestring, "normal") == 0)   pc->scheduling.priority = 1;
            else if (strcmp(jp->valuestring, "low") == 0)      pc->scheduling.priority = 0;
            else {
                char msg[96];
                snprintf(msg, sizeof(msg), "unknown priority '%s' "
                         "(want low|normal|high|critical)", jp->valuestring);
                cfg_err(pp, msg);
                return -1;
            }
        } else if (cJSON_IsNumber(jp)) {
            if (get_int(jsched, "priority", sp, 0, 3,
                        &pc->scheduling.priority) < 0) return -1;
        } else {
            cfg_err(pp, "expected string or integer 0..3");
            return -1;
        }
    }

    const cJSON* jfreq = cJSON_GetObjectItemCaseSensitive(jsched, "max_frequency_hz");
    if (jfreq) {
        if (!cJSON_IsNumber(jfreq) || !isfinite(jfreq->valuedouble) ||
            jfreq->valuedouble < 0) {
            char pp[128];
            snprintf(pp, sizeof(pp), "%s.max_frequency_hz", sp);
            cfg_err(pp, "expected finite number >= 0");
            return -1;
        }
        pc->scheduling.max_frequency_hz = jfreq->valuedouble;
    }

    const cJSON* jaff = cJSON_GetObjectItemCaseSensitive(jsched, "cpu_affinity");
    if (jaff) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.cpu_affinity", sp);
        if (cJSON_IsArray(jaff)) {
            int n = cJSON_GetArraySize(jaff);
            for (int k = 0; k < n; k++) {
                const cJSON* ji = cJSON_GetArrayItem(jaff, k);
                if (!cJSON_IsNumber(ji) || ji->valuedouble != (double)(long)ji->valuedouble ||
                    ji->valuedouble < 0 || ji->valuedouble > 63) {
                    cfg_err(pp, "core index must be integer 0..63");
                    return -1;
                }
                pc->scheduling.cpu_affinity_mask |= (1ULL << (int)ji->valuedouble);
            }
        } else if (cJSON_IsNumber(jaff) && isfinite(jaff->valuedouble) &&
                   jaff->valuedouble >= 0) {
            pc->scheduling.cpu_affinity_mask = (uint64_t)jaff->valuedouble;
        } else {
            cfg_err(pp, "expected array of core indices or bitmask number");
            return -1;
        }
    }

    const cJSON* jset = cJSON_GetObjectItemCaseSensitive(jsched, "cpuset");
    if (jset) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.cpuset", sp);
        if (!cJSON_IsString(jset) || !jset->valuestring || !jset->valuestring[0]) {
            cfg_err(pp, "expected string like \"0-3\" or \"0,2,4\"");
            return -1;
        }
        /* 严格解析 "0-3" 或 "0,2,4"，解析不干净就报错，不静默忽略 */
        const char* s = jset->valuestring;
        char* end = NULL;
        long first = strtol(s, &end, 10);
        if (end == s || first < 0 || first > 63) {
            cfg_err(pp, "invalid cpuset");
            return -1;
        }
        if (*end == '-') {
            char* end2 = NULL;
            long last = strtol(end + 1, &end2, 10);
            if (end2 == end + 1 || *end2 != '\0' || last < first || last > 63) {
                cfg_err(pp, "invalid cpuset range");
                return -1;
            }
            pc->scheduling.cpuset_start = (int)first;
            pc->scheduling.cpuset_end = (int)last;
            for (long c = first; c <= last; c++)
                pc->scheduling.cpu_affinity_mask |= (1ULL << c);
        } else {
            pc->scheduling.cpuset_start = (int)first;
            pc->scheduling.cpuset_end = (int)first;
            pc->scheduling.cpu_affinity_mask |= (1ULL << first);
            while (*end == ',') {
                char* end2 = NULL;
                long core = strtol(end + 1, &end2, 10);
                if (end2 == end + 1 || core < 0 || core > 63) {
                    cfg_err(pp, "invalid cpuset list");
                    return -1;
                }
                if (core > pc->scheduling.cpuset_end)
                    pc->scheduling.cpuset_end = (int)core;
                pc->scheduling.cpu_affinity_mask |= (1ULL << core);
                end = end2;
            }
            if (*end != '\0') {
                cfg_err(pp, "invalid cpuset");
                return -1;
            }
        }
    }
    return 0;
}

void config_free(LauncherConfig* config) {
    if (!config) return;
    if (config->processes) free(config->processes);
    free(config);
}

int config_save(const LauncherConfig* config, const char* config_file) {
    if (!config || !config_file) return ERR_INVALID_PARAM;

    cJSON* root = cJSON_CreateObject();
    if (!root) return ERR_INVALID_PARAM;

    cJSON_AddStringToObject(root, "log_file", config->log_file);
    cJSON_AddNumberToObject(root, "log_level", config->log_level);
    cJSON_AddNumberToObject(root, "monitor_interval", config->monitor_interval);
    cJSON_AddBoolToObject(root, "enable_monitor", config->enable_monitor);
    cJSON_AddStringToObject(root, "profile",
                            config->profile[0] ? config->profile : "default");

    /* scheduler global */
    cJSON* jsch = cJSON_CreateObject();
    cJSON_AddStringToObject(jsch, "mode", config->scheduler.mode == 1 ? "choreo" : "classic");
    cJSON_AddNumberToObject(jsch, "worker_threads", config->scheduler.worker_threads);
    cJSON_AddNumberToObject(jsch, "tick_us", config->scheduler.tick_us);
    cJSON_AddItemToObject(root, "scheduler", jsch);

    cJSON* jprocs = cJSON_CreateArray();
    for (int i = 0; i < config->process_count; i++) {
        const ProcessConfig* pc = &config->processes[i];
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", pc->name);
        cJSON_AddStringToObject(item, "library_path", pc->library_path);
        cJSON_AddStringToObject(item, "config_data", pc->config_data);
        cJSON_AddNumberToObject(item, "priority", pc->priority);
        cJSON_AddBoolToObject(item, "auto_start", pc->auto_start);

        /* scheduling */
        cJSON* js = cJSON_CreateObject();
        const char* pname = (pc->scheduling.priority == 3) ? "critical" :
                            (pc->scheduling.priority == 2) ? "high" :
                            (pc->scheduling.priority == 1) ? "normal" : "low";
        cJSON_AddStringToObject(js, "priority", pname);
        if (pc->scheduling.max_frequency_hz > 0)
            cJSON_AddNumberToObject(js, "max_frequency_hz", pc->scheduling.max_frequency_hz);
        if (pc->scheduling.cpu_affinity_mask != 0)
            cJSON_AddNumberToObject(js, "cpu_affinity", (double)pc->scheduling.cpu_affinity_mask);
        cJSON_AddItemToObject(item, "scheduling", js);

        /* resources */
        if (pc->resources.max_memory_mb > 0 || pc->resources.max_cpu_percent > 0) {
            cJSON* jr = cJSON_CreateObject();
            if (pc->resources.max_memory_mb > 0)
                cJSON_AddNumberToObject(jr, "max_memory_mb", pc->resources.max_memory_mb);
            if (pc->resources.max_cpu_percent > 0)
                cJSON_AddNumberToObject(jr, "max_cpu_percent", pc->resources.max_cpu_percent);
            cJSON_AddItemToObject(item, "resources", jr);
        }

        /* publish topics */
        if (pc->publish_count > 0) {
            cJSON* jp = cJSON_CreateArray();
            for (int k = 0; k < pc->publish_count; k++) {
                cJSON* jt = cJSON_CreateObject();
                cJSON_AddStringToObject(jt, "topic", pc->publish[k].topic);
                if (pc->publish[k].type[0])
                    cJSON_AddStringToObject(jt, "type", pc->publish[k].type);
                if (pc->publish[k].qos_depth > 0 || pc->publish[k].qos_policy[0]
                    || pc->publish[k].qos_deadline_ms > 0 || pc->publish[k].qos_reliability[0]) {
                    cJSON* jq = cJSON_CreateObject();
                    if (pc->publish[k].qos_depth > 0)
                        cJSON_AddNumberToObject(jq, "depth", pc->publish[k].qos_depth);
                    if (pc->publish[k].qos_policy[0])
                        cJSON_AddStringToObject(jq, "policy", pc->publish[k].qos_policy);
                    if (pc->publish[k].qos_reliability[0])
                        cJSON_AddStringToObject(jq, "reliability", pc->publish[k].qos_reliability);
                    if (pc->publish[k].qos_deadline_ms > 0)
                        cJSON_AddNumberToObject(jq, "deadline_ms", pc->publish[k].qos_deadline_ms);
                    if (pc->publish[k].qos_lifespan_ms > 0)
                        cJSON_AddNumberToObject(jq, "lifespan_ms", pc->publish[k].qos_lifespan_ms);
                    cJSON_AddItemToObject(jt, "qos", jq);
                }
                cJSON_AddItemToArray(jp, jt);
            }
            cJSON_AddItemToObject(item, "publish", jp);
        }

        /* subscribe topics */
        if (pc->subscribe_count > 0) {
            cJSON* jsb = cJSON_CreateArray();
            for (int k = 0; k < pc->subscribe_count; k++) {
                if (pc->subscribe[k].remap[0]) {
                    cJSON* jt = cJSON_CreateObject();
                    cJSON_AddStringToObject(jt, "topic", pc->subscribe[k].topic);
                    cJSON_AddStringToObject(jt, "remap", pc->subscribe[k].remap);
                    cJSON_AddItemToArray(jsb, jt);
                } else {
                    cJSON_AddItemToArray(jsb,
                        cJSON_CreateString(pc->subscribe[k].topic));
                }
            }
            cJSON_AddItemToObject(item, "subscribe", jsb);
        }

        /* depends */
        if (pc->depends_count > 0) {
            cJSON* jd = cJSON_CreateArray();
            for (int k = 0; k < pc->depends_count; k++)
                cJSON_AddItemToArray(jd, cJSON_CreateString(pc->depends[k]));
            cJSON_AddItemToObject(item, "depends", jd);
        }

        /* params */
        if (pc->params[0]) {
            cJSON* jpm = cJSON_Parse(pc->params);
            if (jpm) {
                cJSON_AddItemToObject(item, "params", jpm);
            } else {
                cJSON_AddStringToObject(item, "params", pc->params);
            }
        }

        cJSON_AddItemToArray(jprocs, item);
    }
    cJSON_AddItemToObject(root, "processes", jprocs);

    char* str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!str) return ERR_INVALID_PARAM;

    /* 原子覆写：先写同目录临时文件并查全部写返回值，再 rename，
     * 写一半崩溃不毁原配置；失败明确返回 ERR_IO，不恒报成功。 */
    char tmp_path[512];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", config_file) >=
        (int)sizeof(tmp_path)) {
        free(str);
        return ERR_INVALID_PARAM;
    }
    FILE* f = fopen(tmp_path, "w");
    if (!f) { free(str); return ERR_IO; }
    int ok = fputs(str, f) >= 0 && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    free(str);
    if (!ok || rename(tmp_path, config_file) != 0) {
        remove(tmp_path);
        return ERR_IO;
    }
    return 0;
}
