/**
 * scenario_loader.c — 场景描述文件加载器
 *
 * 解析 JSON 场景文件，填充 ScenarioConfig 结构体。
 * 依赖 cJSON（已作为 flowengine_core 依赖引入）。
 */

#include "scenario_loader.h"
#include "logger.h"
#include <cjson/cJSON.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* NaN 标记：ScenarioActorOverride 的 target_offset/target_vx/vx/vy 未在 JSON 中
 * 出现时设为 NAN，flowsim_node.cpp 用 isnan() 判断是否覆盖该字段。 */
#define OVERRIDE_UNDEF  NAN


/* ⑩ R4: 场景声明数值量程门。cJSON 数字是 double，旧口径直接
 * (int)valuedouble：id=1e30 是 float-cast-overflow UB、ego.init_speed=1e308
 * 照常进物理。声明字段在场就必须有限且在物理量程内，否则拒绝加载——
 * 与 params 量程（flowsim_node）同口径，不只收一侧。存量 52 场景实扫：
 * actor id 0..204、ego speed 0..20、坐标 |x|<=4099，帽均留足余量。 */
#define SCENARIO_ACTOR_ID_MAX 1000000
static bool json_num_in_range(const cJSON* j, double lo, double hi, double* out) {
    if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
        j->valuedouble < lo || j->valuedouble > hi) return false;
    if (out) *out = j->valuedouble;
    return true;
}
static bool json_int_in_range(const cJSON* j, int lo, int hi, int* out) {
    double v;
    if (!json_num_in_range(j, (double)lo, (double)hi, &v) || floor(v) != v)
        return false;
    if (out) *out = (int)v;
    return true;
}
/* 可选数值字段：缺席放行（用默认），在场则必须合量程。 */
static bool json_opt_num(const cJSON* obj, const char* key,
                         double lo, double hi, double* out) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!j) return true;
    return json_num_in_range(j, lo, hi, out);
}
static bool json_opt_int(const cJSON* obj, const char* key,
                         int lo, int hi, int* out) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!j) return true;
    return json_int_in_range(j, lo, hi, out);
}

/* ── 内部：读取整个文件到字符串 ───────────────────────────── */

/* 长度感知读文件：调用方必须拿到真实字节数。旧实现只回 C 字符串，
 * 文件内嵌 NUL 之后的内容对解析器不可见——"{合法}\0GARBAGE" 能绕过
 * 尾随垃圾检查（R3 可靠性席亲跑实锤）。短读（文件被截断）同样失败。 */
static char* read_file(const char* path, size_t* len_out) {
    if (len_out) *len_out = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    if (len <= 0) { fclose(f); return NULL; }
    char* buf = (char*)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (n != (size_t)len) { free(buf); return NULL; }
    buf[n] = '\0';
    if (len_out) *len_out = n;
    return buf;
}

/* ── 加载诊断（⑨ 加载失败显式化）────────────────────────────
 * 声明了 map/route 引用却解析失败 = 加载失败，不再 WARN 后照常成功。
 * 严格/宽容由 scenario_load 决定（FLOW_SCENARIO_LOAD_LENIENT），
 * 这里只负责点名原因并返回 -1。 */
typedef struct {
    char reason[256];  /* 严格失败原因（lenient 时进 load_degraded_reason） */
    char warn[256];    /* 不阻断加载但必须可见的降级原因（候选非首选/未知字段等） */
    int  dropped;      /* resolve 阶段丢弃条目数（如 landmarks 未注入） */
} LoadDiag;

static void diag_append(char* dst, size_t cap, const char* msg) {
    size_t cur = strlen(dst);
    if (cur > 0 && cur + 2 < cap) {
        dst[cur++] = ';';
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    if (cur + 1 < cap)
        snprintf(dst + cur, cap - cur, "%s", msg);
}

static int diag_fail(LoadDiag* diag, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (diag) diag_append(diag->reason, sizeof(diag->reason), buf);
    LOG_ERROR("scenario", "load failed: %s", buf);
    return -1;
}

/* 降级可见但不阻断：候选路径非首选命中、未知字段、landmarks 未注入等。
 * scenario_load 把 warn 并入 load_degraded_reason，评估面不得当完整场景。 */
static void diag_warn(LoadDiag* diag, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (diag) diag_append(diag->warn, sizeof(diag->warn), buf);
    LOG_WARN("scenario", "degraded: %s", buf);
}

/* ── 严格 JSON 解析：尾随垃圾 / 重复键拒绝 ────────────────────────
 * cJSON_Parse 对 "{...} GARBAGE" 照收、重复键取第一个——截断/拼接损坏
 * 的文件会被当完整场景。scenario/map/route 三路全树查重复键（R4：map
 * 原只查顶层，roads[] 条目内重复 lanes 键取首个无人对账；成对比较只在
 * 单个对象内做，对象键数小，存量 8 图全树零重复键实测，不误伤）。 */
static bool json_dup_keys(cJSON* node, int depth, int max_depth,
                          char* dup, size_t dup_cap) {
    if (!node || depth > max_depth) return false;
    if (cJSON_IsObject(node)) {
        cJSON* a = NULL;
        cJSON_ArrayForEach(a, node) {
            if (!a->string) continue;
            cJSON* b = NULL;
            bool seen_self = false;
            cJSON_ArrayForEach(b, node) {
                if (b == a) { seen_self = true; continue; }
                if (seen_self && b->string && strcmp(a->string, b->string) == 0) {
                    snprintf(dup, dup_cap, "%s", a->string);
                    return true;
                }
            }
        }
    }
    cJSON* child = NULL;
    cJSON_ArrayForEach(child, node) {
        if (json_dup_keys(child, depth + 1, max_depth, dup, dup_cap))
            return true;
    }
    return false;
}

static cJSON* parse_json_strict(const char* content, size_t content_len,
                                const char* what, const char* path,
                                int dup_depth, LoadDiag* diag) {
    /* JSON 文本内不许出现裸 NUL（字符串内也必须转义）：出现即截断/拼接
     * 损坏，且会让 C 字符串解析看不见其后内容。 */
    if (memchr(content, '\0', content_len) != NULL) {
        diag_fail(diag, "%s '%s' contains a NUL byte (truncated/spliced file?)",
                  what, path);
        return NULL;
    }
    const char* end = NULL;
    cJSON* doc = cJSON_ParseWithOpts(content, &end, 0);
    if (!doc) {
        diag_fail(diag, "%s '%s' contains invalid JSON", what, path);
        return NULL;
    }
    if (end) {
        const char* limit = content + content_len;
        while (end < limit &&
               (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
            end++;
        if (end < limit) {
            diag_fail(diag, "%s '%s' has trailing garbage after JSON document",
                      what, path);
            cJSON_Delete(doc);
            return NULL;
        }
    }
    char dup[64] = {0};
    if (json_dup_keys(doc, 0, dup_depth, dup, sizeof(dup))) {
        diag_fail(diag, "%s '%s' has duplicate key '%s'", what, path, dup);
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
}

/* map_id 白名单：单段目录名，禁止路径穿越（../、绝对路径、分隔符）。 */
static bool map_id_valid(const char* id) {
    if (!id || !id[0]) return false;
    size_t n = strlen(id);
    if (n >= 64) return false;
    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) return false;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static void scenario_dir_of(const char* scenario_path, char* base, size_t cap) {
    const char* slash = strrchr(scenario_path, '/');
    if (slash) {
        size_t dir_len = (size_t)(slash - scenario_path);
        snprintf(base, cap, "%.*s", (int)dir_len, scenario_path);
    } else {
        snprintf(base, cap, ".");
    }
}

/* 按「scenario 目录 → 上一级 → cwd」候选加载 JSON。
 * 第一个能打开的文件即胜出并打日志点名；胜出文件 JSON 非法 = 失败，
 * 不许悄悄改用下一个候选（陈旧副本遮蔽/坏文件被掩盖）。 */
static cJSON* load_json_candidates(const char* scenario_path, const char* rel,
                                   const char* what, char* chosen, size_t chosen_cap,
                                   int* chosen_idx, int dup_depth, LoadDiag* diag) {
    char base[1024] = {0};
    scenario_dir_of(scenario_path, base, sizeof(base));
    char cand[3][1024];
    snprintf(cand[0], sizeof(cand[0]), "%s/%s", base, rel);
    snprintf(cand[1], sizeof(cand[1]), "%s/../%s", base, rel);
    snprintf(cand[2], sizeof(cand[2]), "%s", rel);
    for (int i = 0; i < 3; i++) {
        size_t content_len = 0;
        char* content = read_file(cand[i], &content_len);
        if (!content) continue;
        cJSON* doc = parse_json_strict(content, content_len, what, cand[i],
                                       dup_depth, diag);
        free(content);
        if (!doc) return NULL;
        snprintf(chosen, chosen_cap, "%s", cand[i]);
        if (chosen_idx) *chosen_idx = i;
        LOG_INFO("scenario", "%s resolved: '%s' (candidate %d/3)", what, cand[i], i + 1);
        if (i > 0)
            diag_warn(diag, "%s '%s' via candidate %d/3, not scenario-dir copy",
                      what, rel, i + 1);
        return doc;
    }
    diag_fail(diag, "%s '%s' could not be opened (tried scenario dir / parent / cwd)",
              what, rel);
    return NULL;
}

static int cmp_str_ptr(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}


/* R5: geometry/lane validation shared by embedded edges and map roads.
 * Defined below (canonical_edge_id lives with the embedded validator).
 * R6: per-field accounting -- every present polyline is judged on its
 * own, a long sibling must not mask a short one (R5 both seats: map
 * road good nodes + zero centerline loaded clean degraded=0, while
 * world prefers nodes and router lane fallback reads centerline, so
 * the short line is exactly the one some consumer eats). */
typedef struct {
    int short_road_lines;  /* map: present nodes/centerline <=0.5m each */
    int short_lane_cls;    /* map: lane centerlines <=0.5m */
    int declared_only;     /* class 0 via length_m/curvature only */
    int far_lines;         /* R7: sibling/lane geometry >50m from road line */
    int declared_mismatch; /* R7: length_m vs polyline ratio outside [0.5,2] */
} EdgeGeomDiag;
static bool canonical_edge_id(cJSON* eid, char* out, size_t cap);
static bool json_int_value(cJSON* j, long long lo, long long hi,
                           long long* out);
static int edge_geometry_class_ex(cJSON* edge, bool is_map, EdgeGeomDiag* gd);

/* roads 结构校验：非空数组、条目全为带字符串 id 的对象、id 不重复。
 * 非对象条目旧实现静默跳过且 index 递增错位 id，重复 id 时 chain
 * 查找取第一个——都属拓扑悄悄变样，严格模式直接失败。 */
static int cmp_lane_id(const void* a, const void* b) {
    return strcmp((const char*)a, (const char*)b);
}

static int cmp_ll(const void* a, const void* b) {
    long long x = *(const long long*)a, y = *(const long long*)b;
    return (x > y) - (x < y);
}

static int validate_roads(cJSON* roads, const char* map_path, LoadDiag* diag) {
    if (!cJSON_IsArray(roads) || cJSON_GetArraySize(roads) == 0)
        return diag_fail(diag, "map '%s' has no roads array", map_path);
    int n = cJSON_GetArraySize(roads);
    const char** ids = (const char**)malloc((size_t)n * sizeof(char*));
    if (!ids) return diag_fail(diag, "out of memory validating map '%s'", map_path);
    /* Lane ids are global in the router graph (strid_map), so duplicates
     * across roads are as broken as duplicates within one road. Collect
     * canonical lane ids for a sorted duplicate check (stock 8 maps:
     * 0 duplicates, prescanned 2026-12-18 R5). */
    char (*lane_ids)[80] = NULL;
    size_t lane_cap = 0, lane_n = 0;
    /* R7 connectivity first cut: every successor in the FULL map must
     * resolve to a lane in the same map. Dangling successors were
     * counted by the router as "route-filtered outside" even when the
     * target never existed (stock prescan: 0 dangling in 8 maps,
     * 266695 successors). legacy_id duplicates would inject duplicate
     * numeric edge ids downstream. */
    const char** succ_ids = NULL;
    size_t succ_cap = 0, succ_n = 0;
    long long* legacy_ids = NULL;
    size_t legacy_n = 0;
    int rc = 0;
    int short_road_lines = 0, short_lane_cls = 0, declared_roads = 0;
    int far_lines = 0, declared_mismatch = 0;
    for (int i = 0; i < n && rc == 0; i++) {
        cJSON* road = cJSON_GetArrayItem(roads, i);
        cJSON* rid = cJSON_IsObject(road)
            ? cJSON_GetObjectItemCaseSensitive(road, "id") : NULL;
        if (!cJSON_IsString(rid) || !rid->valuestring || !rid->valuestring[0]) {
            rc = diag_fail(diag, "map '%s' roads[%d] is not an object with a string id",
                           map_path, i);
            break;
        }
        ids[i] = rid->valuestring;
        /* R5 (reliability H1): map entry must not be the unguarded twin of
         * the embedded entry. Structural defects (lanes [null], duplicate
         * lane id, malformed polyline, no geometry at all) fail strictly,
         * same as embedded. Short/zero XY geometry only degrades: stock
         * OSM maps carry 709 junction-stub roads <=0.5m XY (211+8+7 of
         * them exactly zero) that are real generated topology; failing
         * them would break 3 stock map scenarios, loading them clean
         * would repeat the R3 fake-road bug. Degraded + counted it is. */
        EdgeGeomDiag gd = {0};
        int cls = edge_geometry_class_ex(road, true, &gd);
        if (cls < 0) {
            rc = diag_fail(diag, "map '%s' roads[%d] (id %s) has degenerate "
                           "geometry or invalid lanes", map_path, i,
                           rid->valuestring);
            break;
        }
        /* Per-field: a class-1 road can still carry a short sibling
         * polyline; count it degraded instead of clean (R6). */
        short_road_lines += gd.short_road_lines;
        short_lane_cls += gd.short_lane_cls;
        declared_roads += gd.declared_only;
        far_lines += gd.far_lines;
        declared_mismatch += gd.declared_mismatch;
        cJSON* legacy = cJSON_GetObjectItemCaseSensitive(road, "legacy_id");
        if (legacy) {
            long long* grown = (long long*)realloc(
                legacy_ids, (legacy_n + 1) * sizeof(long long));
            if (!grown) {
                rc = diag_fail(diag, "out of memory validating map '%s'",
                               map_path);
                break;
            }
            legacy_ids = grown;
            /* edge_geometry_class_ex already range-checked it. */
            long long legacy_v = 0;
            json_int_value(legacy, 0, INT_MAX, &legacy_v);
            legacy_ids[legacy_n++] = legacy_v;
        }
        cJSON* lanes = cJSON_GetObjectItemCaseSensitive(road, "lanes");
        if (cJSON_IsArray(lanes)) {
            cJSON* lane = NULL;
            cJSON_ArrayForEach(lane, lanes) {
                if (lane_n == lane_cap) {
                    size_t ncap = lane_cap ? lane_cap * 2 : 256;
                    char (*grown)[80] = (char (*)[80])realloc(
                        lane_ids, ncap * sizeof(*grown));
                    if (!grown) {
                        rc = diag_fail(diag, "out of memory validating map '%s'",
                                       map_path);
                        break;
                    }
                    lane_ids = grown;
                    lane_cap = ncap;
                }
                cJSON* lid = cJSON_GetObjectItemCaseSensitive(lane, "id");
                if (!canonical_edge_id(lid, lane_ids[lane_n],
                                       sizeof(lane_ids[lane_n]))) {
                    rc = diag_fail(diag, "map '%s' roads[%d] (id %s) has a "
                                   "lane with no valid id", map_path, i,
                                   rid->valuestring);
                    break;
                }
                lane_n++;
                cJSON* succ = cJSON_GetObjectItemCaseSensitive(
                    lane, "successors");
                if (cJSON_IsArray(succ)) {
                    cJSON* one = NULL;
                    cJSON_ArrayForEach(one, succ) {
                        if (succ_n == succ_cap) {
                            size_t ncap = succ_cap ? succ_cap * 2 : 1024;
                            const char** grown = (const char**)realloc(
                                succ_ids, ncap * sizeof(char*));
                            if (!grown) {
                                rc = diag_fail(
                                    diag, "out of memory validating map '%s'",
                                    map_path);
                                break;
                            }
                            succ_ids = grown;
                            succ_cap = ncap;
                        }
                        succ_ids[succ_n++] = one->valuestring;
                    }
                    if (rc != 0) break;
                }
            }
        }
    }
    if (rc == 0) {
        qsort(ids, (size_t)n, sizeof(char*), cmp_str_ptr);
        for (int i = 1; i < n; i++) {
            if (strcmp(ids[i - 1], ids[i]) == 0) {
                rc = diag_fail(diag, "map '%s' has duplicate road id '%s'",
                               map_path, ids[i]);
                break;
            }
        }
    }
    if (rc == 0 && lane_n > 1) {
        qsort(lane_ids, lane_n, sizeof(*lane_ids), cmp_lane_id);
        for (size_t i = 1; i < lane_n; i++) {
            if (strcmp(lane_ids[i - 1], lane_ids[i]) == 0) {
                rc = diag_fail(diag, "map '%s' has duplicate lane id '%s'",
                               map_path, lane_ids[i]);
                break;
            }
        }
    }
    if (rc == 0 && succ_n > 0) {
        int dangling = 0;
        const char* first = NULL;
        for (size_t i = 0; i < succ_n; i++) {
            char canon[80];
            cJSON wrap = {0};
            wrap.type = cJSON_String;
            wrap.valuestring = (char*)succ_ids[i];
            if (!canonical_edge_id(&wrap, canon, sizeof(canon)) ||
                !bsearch(canon, lane_ids, lane_n, sizeof(*lane_ids),
                         cmp_lane_id)) {
                dangling++;
                if (!first) first = succ_ids[i];
            }
        }
        if (dangling > 0)
            rc = diag_fail(diag, "map '%s' has %d dangling lane "
                           "successor(s) (first '%s' resolves to no lane "
                           "in this map)", map_path, dangling,
                           first ? first : "?");
    }
    if (rc == 0 && legacy_n > 1) {
        qsort(legacy_ids, legacy_n, sizeof(long long), cmp_ll);
        for (size_t i = 1; i < legacy_n; i++) {
            if (legacy_ids[i - 1] == legacy_ids[i]) {
                rc = diag_fail(diag, "map '%s' has duplicate legacy_id %lld",
                               map_path, legacy_ids[i]);
                break;
            }
        }
    }
    if (rc == 0 && (short_road_lines > 0 || short_lane_cls > 0 ||
                    declared_roads > 0))
        diag_warn(diag, "map '%s' degenerate/short geometry: %d short "
                  "road polyline(s), %d short lane centerline(s), %d "
                  "declared-only road(s) (length_m/curvature, no "
                  "consumer); degraded, not clean",
                  map_path, short_road_lines, short_lane_cls,
                  declared_roads);
    if (rc == 0 && (far_lines > 0 || declared_mismatch > 0))
        diag_warn(diag, "map '%s' geometry inconsistency: %d line(s) "
                  ">50m from the road line they belong to, %d declared "
                  "length_m value(s) inconsistent with polyline length; "
                  "degraded, not clean",
                  map_path, far_lines, declared_mismatch);
    free(succ_ids);
    free(legacy_ids);
    free(lane_ids);
    free(ids);
    return rc;
}

static cJSON* find_route_by_id(cJSON* routes_arr, const char* route_id) {
    cJSON* r = NULL;
    cJSON_ArrayForEach(r, routes_arr) {
        cJSON* rid = cJSON_IsObject(r)
            ? cJSON_GetObjectItemCaseSensitive(r, "id") : NULL;
        if (cJSON_IsString(rid) && rid->valuestring &&
            strcmp(rid->valuestring, route_id) == 0)
            return r;
    }
    return NULL;
}

/* 在 roads 中按字符串 id 查 road，返回全量索引（-1=缺失）。 */
static int find_road_index(cJSON* roads, const char* road_id) {
    int idx = 0;
    cJSON* road = NULL;
    cJSON_ArrayForEach(road, roads) {
        cJSON* rid = cJSON_IsObject(road)
            ? cJSON_GetObjectItemCaseSensitive(road, "id") : NULL;
        if (cJSON_IsString(rid) && rid->valuestring &&
            strcmp(rid->valuestring, road_id) == 0)
            return idx;
        idx++;
    }
    return -1;
}

/* edge id 归一化：数值 1 与字符串 "1" 是同一个 id（旧实现 n:/s: 前缀
 * 把它们当两个，语义重复不判）。数值 id 必须是安全整数——1e300 直接
 * (long long) 强转是 UB，先查范围。字符串 id 超长拒绝，不截断碰撞。 */
/* Integer-valued JSON number inside [lo, hi], no cast before the
 * range check (R7 architecture H1: (int)1e308 is float-cast-overflow
 * UB on the reject path itself). */
static bool json_int_value(cJSON* j, long long lo, long long hi,
                           long long* out) {
    if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble)) return false;
    double v = j->valuedouble;
    if (v != floor(v) || v < (double)lo || v > (double)hi) return false;
    if (out) *out = (long long)v;
    return true;
}

static bool canonical_edge_id(cJSON* eid, char* out, size_t cap) {
    /* Numeric ids are consumed as C int downstream (router road_id,
     * flowsim chain_ids, world edge id): 1e12 loaded clean in R6 and
     * hit (int) UB there (R7 both seats). Cap at int range here, at
     * the loader contract, not at each consumer. */
    long long iv = 0;
    if (json_int_value(eid, INT_MIN, INT_MAX, &iv)) {
        snprintf(out, cap, "%lld", iv);
        return true;
    }
    if (cJSON_IsNumber(eid)) return false;
    if (cJSON_IsString(eid) && eid->valuestring && eid->valuestring[0]) {
        const char* str = eid->valuestring;
        size_t sl0 = strlen(str);
        if (sl0 >= cap) return false;
        /* R9 both seats G3: strtoll eats leading whitespace and '+',
         * so " 7" / "+1" canonicalized clean while the report said
         * padded ids reject; "-0" is a second spelling of 0. Reject
         * padded/signed spellings outright (leading zeros stay: the
         * R8 alias equivalence "001"=="1" is the declared contract;
         * internal spaces stay: stock Munich lane ids carry them). */
        if (isspace((unsigned char)str[0]) ||
            isspace((unsigned char)str[sl0 - 1]) || str[0] == '+')
            return false;
        /* R10 reliability G3: internal whitespace other than a
         * plain space (stock Munich ids) is a second spelling --
         * "7\n8" loaded clean next to "7" and atoi-class
         * consumers read it back as 7. Control chars likewise. */
        for (size_t k = 0; k < sl0; k++) {
            unsigned char c = (unsigned char)str[k];
            if ((isspace(c) && c != ' ') || c < 0x20 || c == 0x7f)
                return false;
        }
        if (str[0] == '-' && str[1] == '0') {
            bool all_zero = true;
            for (size_t k = 1; k < sl0; k++)
                if (str[k] != '0') all_zero = false;
            if (all_zero) return false;
        }
        char* endp = NULL;
        errno = 0;
        long long v = strtoll(str, &endp, 10);
        if (endp && *endp == '\0' && endp != str) {
            if (errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
            snprintf(out, cap, "%lld", v);
        } else {
            /* Non-numeric id: padded spellings already rejected
             * above (R8 reliability G3 / R9 both seats). */
            snprintf(out, cap, "%s", str);
        }
        return true;
    }
    return false;
}

/* edge/road 几何分级（R4 两席 8.8/8.8，R5 两席 8.9/8.9 补双入口）：
 *   1 = 真几何：nodes/centerline 折线 XY 投影总长 > 0.5m。下游
 *       router/world 只消费 XY（json_pt_xy），z 不计长——纯 z 折线
 *       [[0,0,0],[0,0,10]] 不是道路（R5 可靠性 G1 亲跑实锤）。
 *       在场的 nodes 与 centerline 两个都验：router 回退几何优先读
 *       centerline，loader 只验先到者等于验的和用的不是同一条线
 *       （R5 可靠性 G2）。lane centerline 在场同样验。
 *   0 = 声明/退化几何：只有 length_m/curvature_profile（下游零消费
 *       者，grep 实测），或 map 入口 XY <=0.5m 的 junction stub
 *       （存量 OSM 图 709 条，见 validate_roads）——加载但 degraded
 *       点名，不冒充有图。内嵌入口短几何直接 -1（手写场景无 stub
 *       借口，存量最短 12.25m）。
 *  -1 = 无效：lanes 非整数/超界/数组条目非带 id 对象/lane id 重复
 *       （归一化判重，1 与 "1" 同 id）、折线畸形、lane_count 不一致、
 *       无任何几何。map 与内嵌同口径（R5 可靠性 H1：退化形态换
 *       map_file 入口曾干净加载 degraded=0）。
 * edges 互连通性未查（登记：连通性归 router 建图 -2 与 flowsim
 * fallback 面，loader 只保证单 edge/road 非退化）。 */
#define EDGE_MIN_GEOMETRY_M 0.5
#define EDGE_MAX_LANES 64
/* Coordinate magnitude caps (R6 reliability G3): finite is not enough,
 * [[0,0],[1e308,1e308]] loaded clean and dx*dx overflowed to inf,
 * which still counted as real geometry. Stock prescan 2026-12-18:
 * max |coord| 10331m over 52 scenarios + 8 maps, max |z| 9m; caps
 * are ~100x stock, far below any Frenet/projection poison value. */
#define EDGE_MAX_COORD_M 1e6
#define EDGE_MAX_Z_M 20000.0
#define EDGE_MAX_LANE_WIDTH_M 50.0
#define EDGE_MAX_SPEED_LIMIT_MPS 100.0
#define EDGE_MAX_LENGTH_M 1e6

/* 折线 XY 投影总长。畸形（非数组/<2 点/坐标非有限数/坐标量级超限）
 * 返回 false；z 及更高维坐标只查有限+量级、不计长。hypot 防 dx*dx
 * 溢出（量级帽已先拒 1e308，hypot 是第二道）。 */
static bool polyline_xy_length(cJSON* pts, double* len_out) {
    if (!cJSON_IsArray(pts) || cJSON_GetArraySize(pts) < 2) return false;
    double total = 0.0, px = 0.0, py = 0.0;
    bool first = true;
    cJSON* pt = NULL;
    cJSON_ArrayForEach(pt, pts) {
        if (!cJSON_IsArray(pt) || cJSON_GetArraySize(pt) < 2) return false;
        double c[2] = {0.0, 0.0};
        for (int k = 0; k < cJSON_GetArraySize(pt); k++) {
            cJSON* coord = cJSON_GetArrayItem(pt, k);
            if (!cJSON_IsNumber(coord) || !isfinite(coord->valuedouble))
                return false;
            double cap = (k == 2) ? EDGE_MAX_Z_M : EDGE_MAX_COORD_M;
            if (fabs(coord->valuedouble) > cap) return false;
            if (k < 2) c[k] = coord->valuedouble;
        }
        if (!first) {
            double dx = c[0] - px, dy = c[1] - py;
            total += hypot(dx, dy);
            if (!isfinite(total)) return false;
        }
        px = c[0]; py = c[1];
        first = false;
    }
    /* Total-length cap (R7 reliability G2): alternating +-1e6 points
     * made a ~4e8m polyline that loaded clean while length_m was
     * capped at 1e6. Stock max polyline is 6212m. */
    if (total > EDGE_MAX_LENGTH_M) return false;
    *len_out = total;
    return true;
}

/* Endpoint XY of a validated polyline (first or last point). */
static bool polyline_endpoint(cJSON* pts, bool last, double* x, double* y) {
    if (!cJSON_IsArray(pts) || cJSON_GetArraySize(pts) < 2) return false;
    cJSON* pt = cJSON_GetArrayItem(
        pts, last ? cJSON_GetArraySize(pts) - 1 : 0);
    if (!cJSON_IsArray(pt) || cJSON_GetArraySize(pt) < 2) return false;
    cJSON* jx = cJSON_GetArrayItem(pt, 0);
    cJSON* jy = cJSON_GetArrayItem(pt, 1);
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) return false;
    *x = jx->valuedouble;
    *y = jy->valuedouble;
    return true;
}

/* Distance from a point to a validated polyline (XY). */
static double point_polyline_dist(double px, double py, cJSON* pts) {
    double best = 1e30, ax = 0, ay = 0;
    bool first = true;
    cJSON* pt = NULL;
    cJSON_ArrayForEach(pt, pts) {
        double bx = 0, by = 0;
        cJSON* jx = cJSON_GetArrayItem(pt, 0);
        cJSON* jy = cJSON_GetArrayItem(pt, 1);
        if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) continue;
        bx = jx->valuedouble;
        by = jy->valuedouble;
        if (!first) {
            double vx = bx - ax, vy = by - ay;
            double vv = vx * vx + vy * vy;
            double t = vv > 0 ? ((px - ax) * vx + (py - ay) * vy) / vv : 0;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            double d = hypot(px - (ax + t * vx), py - (ay + t * vy));
            if (d < best) best = d;
        }
        ax = bx; ay = by; first = false;
    }
    return best;
}

static int edge_geometry_class_ex(cJSON* edge, bool is_map,
                                  EdgeGeomDiag* gd) {
    cJSON* lanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
    int lane_n = -1;
    bool lanes_numeric = false;
    int lanes_without_cl = 0;
    bool lane_cl_any = false, lane_cl_long = false;
    cJSON* lane_cls[EDGE_MAX_LANES];
    int lane_cl_n = 0;
    /* R9 architecture H1: lane length_m values collected here,
     * judged after the road lines are known (below) -- a lane
     * without centerline falls back to the edge centerline in the
     * router, so that is the reference its length_m must match. */
    double lane_decl_len[EDGE_MAX_LANES];
    double lane_ref_len[EDGE_MAX_LANES];
    int lane_decl_n = 0;
    if (cJSON_IsNumber(lanes) && isfinite(lanes->valuedouble)) {
        double v = lanes->valuedouble;
        if (v != floor(v) || v < 1.0 || v > EDGE_MAX_LANES) return -1;
        lane_n = (int)v;
        lanes_numeric = true;
    } else if (cJSON_IsArray(lanes)) {
        lane_n = cJSON_GetArraySize(lanes);
        if (lane_n < 1 || lane_n > EDGE_MAX_LANES) return -1;
        char seen[EDGE_MAX_LANES][80];
        long long seen_idx[EDGE_MAX_LANES];
        long long seen_dir[EDGE_MAX_LANES];
        int i = 0;
        cJSON* lane = NULL;
        cJSON_ArrayForEach(lane, lanes) {
            cJSON* lid = cJSON_IsObject(lane)
                ? cJSON_GetObjectItemCaseSensitive(lane, "id") : NULL;
            /* Router Pass1 only registers string lane ids; a numeric
             * id counts incomplete there and the graph build falls
             * back -2 (R6 reliability G2). Loader contract = consumer
             * contract: string id or strict fail. Stock: 58094 map
             * lane ids all strings, embedded has no array lanes. */
            if (!cJSON_IsString(lid) || !lid->valuestring ||
                !lid->valuestring[0] ||
                !canonical_edge_id(lid, seen[i], sizeof(seen[i])))
                return -1;
            /* Lower bound too (R7 reliability G3): width <=0.5 is
             * silently replaced by 3.5 downstream, speed <=0.5 by a
             * type table -- declared value and consumed value fork
             * with degraded=0. Stock minima: width 2.75, speed 2.58. */
            cJSON* lwidth = cJSON_GetObjectItemCaseSensitive(lane, "width");
            if (lwidth &&
                !(cJSON_IsNumber(lwidth) && isfinite(lwidth->valuedouble) &&
                  lwidth->valuedouble > 0.5 &&
                  lwidth->valuedouble <= EDGE_MAX_LANE_WIDTH_M))
                return -1;
            /* Lane field types (R7 both seats G1/G2): index/direction/
             * successors were unchecked -- index=1e308 loaded clean
             * and hit (int) UB in the router, direction:"x" and
             * successors:[123] loaded clean. Stock: index 1..5,
             * direction +-1, successors all strings. */
            cJSON* lidx = cJSON_GetObjectItemCaseSensitive(lane, "index");
            /* R9 architecture G4: index absent used to skip the
             * index+direction duplicate check entirely, while the
             * router defaults absent index to position+1 -- two
             * absent-index lanes were indistinguishable downstream
             * yet loaded clean. Absent now means position+1 here
             * too (same contract as the consumer) and participates
             * in the duplicate check. Stock: all 58094 map lanes
             * carry index; embedded array lanes are hand-written. */
            long long idx_v = (long long)i + 1;
            if (lidx && !json_int_value(lidx, 0, 10000, &idx_v)) return -1;
            cJSON* ldir = cJSON_GetObjectItemCaseSensitive(lane, "direction");
            long long dir_v = 1;
            if (ldir && (!json_int_value(ldir, -1, 1, &dir_v) || dir_v == 0))
                return -1;
            /* R8 reliability G2: two lanes with the same index AND
             * direction in one edge are indistinguishable to the
             * router neighbor/lane-change logic (stock: 0 in 8
             * maps). */
            for (int j = 0; j < i; j++)
                if (seen_idx[j] == idx_v && seen_dir[j] == dir_v)
                    return -1;
            seen_idx[i] = idx_v;
            seen_dir[i] = dir_v;
            /* Lane-level speed_limit (R8 architecture G1 /
             * reliability G5): R7 capped only the edge-level field;
             * a lane speed_limit=0.001 loaded clean. Same contract
             * as edge level (stock: no lane speed_limit at all). */
            cJSON* lspd = cJSON_GetObjectItemCaseSensitive(lane,
                                                           "speed_limit");
            if (lspd &&
                !(cJSON_IsNumber(lspd) && isfinite(lspd->valuedouble) &&
                  lspd->valuedouble > 0.5 &&
                  lspd->valuedouble <= EDGE_MAX_SPEED_LIMIT_MPS))
                return -1;
            cJSON* lsucc = cJSON_GetObjectItemCaseSensitive(lane,
                                                            "successors");
            if (lsucc) {
                if (!cJSON_IsArray(lsucc)) return -1;
                cJSON* one = NULL;
                cJSON_ArrayForEach(one, lsucc) {
                    if (!cJSON_IsString(one) || !one->valuestring ||
                        !one->valuestring[0])
                        return -1;
                    /* Successor ids go through the same canonical
                     * form as lane ids (R8 architecture H1): alias
                     * spellings ("2" -> lane "002") resolve, padded
                     * spellings ("2 ") reject. Self-loop successor
                     * is a cycle of length 1, not connectivity
                     * (stock: 0 self-loops in 8 maps). */
                    char scanon[80];
                    if (!canonical_edge_id(one, scanon, sizeof(scanon)))
                        return -1;
                    if (strcmp(scanon, seen[i]) == 0) return -1;
                }
            }
            for (int j = 0; j < i; j++)
                if (strcmp(seen[j], seen[i]) == 0) return -1;
            i++;
            /* lane centerline 是 router 实际消费的几何，在场必须验：
             * 畸形两入口都失败；短/零内嵌失败、map 计数 degraded。 */
            cJSON* lcl = cJSON_GetObjectItemCaseSensitive(lane, "centerline");
            if (!lcl) lanes_without_cl++;
            double lane_cl_len = -1.0;
            if (lcl) {
                double llen = 0.0;
                if (!polyline_xy_length(lcl, &llen)) return -1;
                if (lane_cl_n < EDGE_MAX_LANES)
                    lane_cls[lane_cl_n++] = lcl;
                lane_cl_any = true;
                if (llen > EDGE_MIN_GEOMETRY_M) lane_cl_long = true;
                if (llen <= EDGE_MIN_GEOMETRY_M) {
                    if (!is_map) return -1;
                    if (gd) gd->short_lane_cls++;
                }
                lane_cl_len = llen;
            }
            /* Lane length_m (R8 architecture G1): the router takes
             * max(centerline length, length_m) as lane cost, but
             * the loader never validated the lane-level field --
             * centerline 10m + length_m=999999 loaded clean and
             * A* cost 999999. Range + consistency with the lane
             * centerline it claims to measure (stock: no lane
             * length_m in 8 maps; router synth lanes are built
             * downstream of the loader, unaffected). */
            cJSON* llen_m = cJSON_GetObjectItemCaseSensitive(lane,
                                                             "length_m");
            if (llen_m) {
                if (!(cJSON_IsNumber(llen_m) &&
                      isfinite(llen_m->valuedouble) &&
                      llen_m->valuedouble > 0.0 &&
                      llen_m->valuedouble <= EDGE_MAX_LENGTH_M))
                    return -1;
                /* Ratio judged below once road lines are parsed:
                 * R8 only compared when the lane had its own long
                 * centerline, so no-centerline (router falls back
                 * to edge centerline) and stub-centerline lanes
                 * could still hijack router cost with 999999. */
                lane_decl_len[lane_decl_n] = llen_m->valuedouble;
                lane_ref_len[lane_decl_n] = lane_cl_len; /* -1 = absent */
                lane_decl_n++;
            }
        }
    } else {
        return -1;
    }
    /* Compare in double: (int)lane_count was UB for 1e308 on the
     * reject path itself (R7 architecture H1). */
    cJSON* lane_count = cJSON_GetObjectItemCaseSensitive(edge, "lane_count");
    if (lane_count &&
        !(cJSON_IsNumber(lane_count) && isfinite(lane_count->valuedouble) &&
          lane_count->valuedouble == (double)lane_n))
        return -1;
    /* legacy_id becomes the numeric edge id at injection; an
     * out-of-int-range value hit (int) UB there (R7 H1). */
    cJSON* legacy_id = cJSON_GetObjectItemCaseSensitive(edge, "legacy_id");
    if (legacy_id && !json_int_value(legacy_id, 0, INT_MAX, NULL))
        return -1;
    const struct { const char* name; double lo; double cap; } pos_fields[] = {
        {"lane_width", 0.5, EDGE_MAX_LANE_WIDTH_M},
        {"speed_limit", 0.5, EDGE_MAX_SPEED_LIMIT_MPS},
        {"length_m", 0.0, EDGE_MAX_LENGTH_M},
    };
    for (size_t i = 0; i < 3; i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(edge, pos_fields[i].name);
        if (v && !(cJSON_IsNumber(v) && isfinite(v->valuedouble) &&
                   v->valuedouble > pos_fields[i].lo &&
                   v->valuedouble <= pos_fields[i].cap))
            return -1;
    }
    /* curvature_profile 在场就验（次级几何字段不因 nodes 合法而免检）。 */
    cJSON* curv = cJSON_GetObjectItemCaseSensitive(edge, "curvature_profile");
    double arc_total = 0.0;
    bool curv_ok = false;
    if (curv) {
        if (!cJSON_IsArray(curv) || cJSON_GetArraySize(curv) == 0) return -1;
        cJSON* seg = NULL;
        cJSON_ArrayForEach(seg, curv) {
            cJSON* arc = cJSON_IsObject(seg)
                ? cJSON_GetObjectItemCaseSensitive(seg, "arc") : NULL;
            if (!cJSON_IsNumber(arc) || !isfinite(arc->valuedouble) ||
                arc->valuedouble <= 0.0 ||
                arc->valuedouble > EDGE_MAX_LENGTH_M)
                return -1;
            arc_total += arc->valuedouble;
            /* R8 reliability G5: per-segment cap only let two
             * 600000m arcs total 1.2e6 past the length cap. */
            if (!isfinite(arc_total) || arc_total > EDGE_MAX_LENGTH_M)
                return -1;
        }
        curv_ok = arc_total > EDGE_MIN_GEOMETRY_M;
    }
    const char* line_fields[] = {"nodes", "centerline"};
    bool any_line = false, any_long = false;
    bool has_nodes = false, has_centerline = false;
    cJSON* road_lines[2] = {NULL, NULL};
    double road_lens[2] = {0.0, 0.0};
    for (size_t i = 0; i < 2; i++) {
        cJSON* pts = cJSON_GetObjectItemCaseSensitive(edge, line_fields[i]);
        if (!pts) continue;
        double len = 0.0;
        if (!polyline_xy_length(pts, &len)) return -1;
        any_line = true;
        road_lines[i] = pts;
        road_lens[i] = len;
        if (i == 0) has_nodes = true; else has_centerline = true;
        if (len > EDGE_MIN_GEOMETRY_M) any_long = true;
        else if (!is_map) return -1;
        else if (gd) gd->short_road_lines++;
    }
    /* Cross-field geometry consistency (R7 architecture G1/G3):
     * per-field checks verified each line's length, never that the
     * lines are in the same place -- nodes at 0..100, centerline at
     * 10000, lane cl at 20000 loaded clean while world eats nodes
     * and router eats lane cl. Stock prescan: lane-cl endpoint to
     * road line max 12.88m, nodes/centerline coincide; >50m is
     * degraded, not clean. Declared length_m vs polyline ratio
     * stock range [0.571, 1.059]; outside [0.5, 2] degraded. */
    if (gd && road_lines[0] && road_lines[1]) {
        double x = 0, y = 0;
        /* is_far/near_name: mingw windef 把 far/near 定义成空宏，
         * 同名局部变量在 Windows 交叉编译直接语法错误。 */
        bool is_far = false;
        if (polyline_endpoint(road_lines[0], false, &x, &y) &&
            point_polyline_dist(x, y, road_lines[1]) > 50.0) is_far = true;
        if (polyline_endpoint(road_lines[0], true, &x, &y) &&
            point_polyline_dist(x, y, road_lines[1]) > 50.0) is_far = true;
        if (polyline_endpoint(road_lines[1], false, &x, &y) &&
            point_polyline_dist(x, y, road_lines[0]) > 50.0) is_far = true;
        if (polyline_endpoint(road_lines[1], true, &x, &y) &&
            point_polyline_dist(x, y, road_lines[0]) > 50.0) is_far = true;
        if (is_far) gd->far_lines++;
    }
    if (gd && (road_lines[0] || road_lines[1])) {
        for (int i = 0; i < lane_cl_n; i++) {
            bool is_far = false;
            for (int e = 0; e < 2; e++) {
                double ex = 0, ey = 0;
                if (!polyline_endpoint(lane_cls[i], e == 1, &ex, &ey))
                    continue;
                double d = 1e30;
                if (road_lines[0])
                    d = point_polyline_dist(ex, ey, road_lines[0]);
                if (road_lines[1]) {
                    double d2 = point_polyline_dist(ex, ey, road_lines[1]);
                    if (d2 < d) d = d2;
                }
                if (d > 50.0) is_far = true;
            }
            if (is_far) gd->far_lines++;
        }
        cJSON* decl = cJSON_GetObjectItemCaseSensitive(edge, "length_m");
        double max_len = road_lens[0] > road_lens[1] ? road_lens[0]
                                                     : road_lens[1];
        /* Edge length_m has no downstream consumer (declared-only
         * geometry is already degraded), so a mismatch degrades;
         * lane length_m feeds router cost directly, so it fails
         * strictly below. That consumer difference is the reason
         * for the two levels (R9 architecture H1). Short stub
         * lines count too: reference floored at the geometry
         * threshold so 999999 against a 0.3m stub still shows. */
        double eff_max = max_len > EDGE_MIN_GEOMETRY_M
                             ? max_len : EDGE_MIN_GEOMETRY_M;
        if (decl && cJSON_IsNumber(decl) &&
            (decl->valuedouble < 0.5 * eff_max ||
             decl->valuedouble > 2.0 * eff_max))
            gd->declared_mismatch++;
    }
    /* Lane length_m ratio (R9 architecture H1, R10 both seats
     * G1): ONE reference definition, shared verbatim with the
     * router twin -- R9 loader used lane>edge>nodes priority
     * while the router used max(lane, edge, nodes), so a stub
     * lane + 100m edge + length_m=100 failed here and built
     * there, and lane 10m + nodes 500km + length_m=999999
     * failed here and set A* cost there. Reference:
     *   lane centerline if long (> stub threshold);
     *   else edge centerline if present (router fallback; a
     *        stub lane does not mask it);
     *   else nodes polyline if present (no centerline at all);
     *   else the stub lane centerline itself.
     * Stub references floor at EDGE_MIN_GEOMETRY_M. No reference
     * geometry at all + declared length = strict fail. */
    for (int i = 0; i < lane_decl_n; i++) {
        double ref;
        if (lane_ref_len[i] > EDGE_MIN_GEOMETRY_M)
            ref = lane_ref_len[i];
        else if (road_lines[1])
            ref = road_lens[1];
        else if (road_lines[0])
            ref = road_lens[0];
        else
            ref = lane_ref_len[i];
        if (ref < 0.0) return -1;
        double eff = ref > EDGE_MIN_GEOMETRY_M ? ref
                                               : EDGE_MIN_GEOMETRY_M;
        if (lane_decl_len[i] < 0.5 * eff || lane_decl_len[i] > 2.0 * eff)
            return -1;
    }
    /* Consumption contract (R6 both seats G2): geometry "somewhere
     * present" is not geometry where consumers read it.
     * - Numeric lanes: router synthesizes lanes from nodes endpoints
     *   only; embedded centerline-only edges silently contribute zero
     *   lanes. Map roads are exempt because injection synthesizes
     *   nodes from centerline (resolve_map_reference), which the R6
     *   test pins via road_network_json.
     * - Array lane without centerline: router falls back to edge
     *   centerline; without one the lane is zero-length at origin.
     * - Array lanes with only lane centerlines (no road polyline):
     *   world_engine drops the edge entirely (nodes/centerline only).
     * All three loaded clean before R6; now strict fail both entries
     * (stock prescan: zero occurrences in 52 scenarios + 8 maps). */
    if (lanes_numeric && !is_map && !has_nodes && has_centerline)
        return -1;
    if (!lanes_numeric && lanes_without_cl > 0 && !has_centerline)
        return -1;
    if (!lanes_numeric && !any_line)
        return -1;
    if (any_line || lane_cl_any)
        return (any_long || lane_cl_long) ? 1 : 0;
    cJSON* len = cJSON_GetObjectItemCaseSensitive(edge, "length_m");
    if ((cJSON_IsNumber(len) && isfinite(len->valuedouble) &&
         len->valuedouble > EDGE_MIN_GEOMETRY_M) || curv_ok) {
        if (gd) gd->declared_only++;
        return 0;
    }
    return -1;
}

static bool id_in_set(char (*ids)[80], int n, const char* id) {
    for (int i = 0; i < n; i++)
        if (strcmp(ids[i], id) == 0) return true;
    return false;
}

/* route_chain / npc_route_chains element reference: a bare id (whole
 * edge) or a span object {"id":N,"s0":..,"s1":..} taking only the
 * middle of a through road (viaduct mainline runs out of frame at
 * both ends; ego drives merge->diverge only, 2026-12-22). s0/s1
 * optional (missing = edge start/end), must be finite, >= 0 and
 * s1 > s0 when both present. Outputs -1 for an absent bound. */
static bool chain_ref_id(cJSON* ref, char* out, size_t cap,
                         double* s0_out, double* s1_out) {
    if (s0_out) *s0_out = -1.0;
    if (s1_out) *s1_out = -1.0;
    if (!cJSON_IsObject(ref))
        return canonical_edge_id(ref, out, cap);
    cJSON* eid = cJSON_GetObjectItemCaseSensitive(ref, "id");
    if (!canonical_edge_id(eid, out, cap)) return false;
    const char* keys[2] = {"s0", "s1"};
    double vals[2] = {-1.0, -1.0};
    for (int i = 0; i < 2; i++) {
        cJSON* j = cJSON_GetObjectItemCaseSensitive(ref, keys[i]);
        if (!j) continue;
        if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
            j->valuedouble < 0.0 || j->valuedouble > EDGE_MAX_LENGTH_M)
            return false;
        vals[i] = j->valuedouble;
    }
    /* Validate even when the caller does not want the bounds back:
     * refs validation passes NULL outs and must still reject s1<=s0. */
    if (vals[0] >= 0.0 && vals[1] >= 0.0 && vals[1] <= vals[0])
        return false;
    if (s0_out) *s0_out = vals[0];
    if (s1_out) *s1_out = vals[1];
    return true;
}

/* XY point at arc length s along a validated polyline (clamped to
 * the ends). Span s is authored in xodr arc length; the polyline
 * chord sum differs by <0.1% on stock geometry, far inside the
 * 30m connectivity gate this feeds. */
static bool polyline_point_at_s(cJSON* pts, double s, double* x, double* y) {
    if (!cJSON_IsArray(pts) || cJSON_GetArraySize(pts) < 2) return false;
    double acc = 0.0, px = 0.0, py = 0.0;
    bool first = true;
    cJSON* pt = NULL;
    cJSON_ArrayForEach(pt, pts) {
        double bx = 0.0, by = 0.0;
        cJSON* jx = cJSON_GetArrayItem(pt, 0);
        cJSON* jy = cJSON_GetArrayItem(pt, 1);
        if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) return false;
        bx = jx->valuedouble;
        by = jy->valuedouble;
        if (first) {
            if (s <= 0.0) { *x = bx; *y = by; return true; }
        } else {
            double seg = hypot(bx - px, by - py);
            if (s <= acc + seg) {
                double t = seg > 1e-9 ? (s - acc) / seg : 0.0;
                *x = px + (bx - px) * t;
                *y = py + (by - py) * t;
                return true;
            }
            acc += seg;
        }
        px = bx; py = by; first = false;
    }
    *x = px; *y = py;   /* s past the end clamps to the last point */
    return true;
}

/* Min gap between two chain elements' effective endpoints: span
 * bounds when declared, edge ends otherwise. A through mainline's
 * real ends are ~1km from the ramps; judging connectivity on them
 * would degrade every mid-span merge/diverge chain. -1 if either
 * edge has no nodes/centerline (already degraded). */
static double edge_chain_endpoint_gap(cJSON* a, double a_s0, double a_s1,
                                      cJSON* b, double b_s0, double b_s1) {
    cJSON* la = cJSON_GetObjectItemCaseSensitive(a, "nodes");
    if (!la) la = cJSON_GetObjectItemCaseSensitive(a, "centerline");
    cJSON* lb = cJSON_GetObjectItemCaseSensitive(b, "nodes");
    if (!lb) lb = cJSON_GetObjectItemCaseSensitive(b, "centerline");
    if (!la || !lb) return -1.0;
    const double a_ss[2] = {a_s0 >= 0.0 ? a_s0 : 0.0,
                            a_s1 >= 0.0 ? a_s1 : 1e18};
    const double b_ss[2] = {b_s0 >= 0.0 ? b_s0 : 0.0,
                            b_s1 >= 0.0 ? b_s1 : 1e18};
    double best = 1e30;
    for (int i = 0; i < 2; i++) {
        double ax = 0, ay = 0;
        if (!polyline_point_at_s(la, a_ss[i], &ax, &ay)) return -1.0;
        for (int j = 0; j < 2; j++) {
            double bx = 0, by = 0;
            if (!polyline_point_at_s(lb, b_ss[j], &bx, &by)) return -1.0;
            double d = hypot(ax - bx, ay - by);
            if (d < best) best = d;
        }
    }
    return best;
}

/* Min endpoint gap between two edges' road lines; -1 if either has
 * no nodes/centerline (declared-only geometry, already degraded). */
static double edge_endpoint_gap(cJSON* a, cJSON* b) {
    cJSON* la = cJSON_GetObjectItemCaseSensitive(a, "nodes");
    if (!la) la = cJSON_GetObjectItemCaseSensitive(a, "centerline");
    cJSON* lb = cJSON_GetObjectItemCaseSensitive(b, "nodes");
    if (!lb) lb = cJSON_GetObjectItemCaseSensitive(b, "centerline");
    if (!la || !lb) return -1.0;
    double best = 1e30;
    for (int i = 0; i < 2; i++) {
        double ax = 0, ay = 0;
        if (!polyline_endpoint(la, i == 1, &ax, &ay)) return -1.0;
        for (int j = 0; j < 2; j++) {
            double bx = 0, by = 0;
            if (!polyline_endpoint(lb, j == 1, &bx, &by)) return -1.0;
            double d = hypot(ax - bx, ay - by);
            if (d < best) best = d;
        }
    }
    return best;
}

/* 内嵌 road_network 校验：对象 + 非空 edges + 每条 edge 带合法 id、
 * 几何与 lanes，id 归一化后不重复；route_chain / npc_route_chains
 * 引用必须落在 edge id 集内（与 map chain 引用缺失严格失败同口径）。
 * 旧实现见 road_network 键就整段跳过校验，{} / null / 畸形 edges
 * 都能冒充有图。 */
static int validate_embedded_network(cJSON* jrn, LoadDiag* diag) {
    if (!cJSON_IsObject(jrn))
        return diag_fail(diag, "road_network declared but not an object");
    cJSON* edges = cJSON_GetObjectItemCaseSensitive(jrn, "edges");
    if (!cJSON_IsArray(edges) || cJSON_GetArraySize(edges) == 0)
        return diag_fail(diag, "road_network has no non-empty edges array");
    const char* aux[] = {"cross_roads", "junctions", "route_chain",
                         "npc_route_chains"};
    for (size_t i = 0; i < sizeof(aux) / sizeof(aux[0]); i++) {
        cJSON* a = cJSON_GetObjectItemCaseSensitive(jrn, aux[i]);
        if (a && !cJSON_IsArray(a))
            return diag_fail(diag, "road_network.%s declared but not an array",
                             aux[i]);
    }
    int n = cJSON_GetArraySize(edges);
    char (*ids)[80] = (char (*)[80])malloc((size_t)n * sizeof(*ids));
    if (!ids) return diag_fail(diag, "out of memory validating road_network");
    /* Lane ids are global in the router graph, so embedded duplicates
     * across edges are as broken as within one edge (R6: was only
     * registered; stock embedded has no array lanes at all). */
    char (*lane_ids)[80] = NULL;
    size_t lane_cap = 0, lane_n = 0;
    const char** succ_ids = NULL;
    size_t succ_cap = 0, succ_n = 0;
    int rc = 0;
    for (int i = 0; i < n && rc == 0; i++) {
        cJSON* edge = cJSON_GetArrayItem(edges, i);
        cJSON* eid = cJSON_IsObject(edge)
            ? cJSON_GetObjectItemCaseSensitive(edge, "id") : NULL;
        if (!canonical_edge_id(eid, ids[i], sizeof(ids[i]))) {
            rc = diag_fail(diag, "road_network.edges[%d] has no valid "
                           "integer/string id", i);
            break;
        }
        EdgeGeomDiag gd = {0};
        int cls = edge_geometry_class_ex(edge, false, &gd);
        if (cls >= 0 && (gd.far_lines > 0 || gd.declared_mismatch > 0))
            diag_warn(diag, "road_network.edges[%d] (id %s) geometry "
                      "inconsistency: %d line(s) >50m from the road "
                      "line, %d declared length_m inconsistent with "
                      "polyline length", i, ids[i], gd.far_lines,
                      gd.declared_mismatch);
        if (cls < 0) {
            rc = diag_fail(diag, "road_network.edges[%d] (id %s) has no "
                           "non-degenerate geometry (nodes/centerline "
                           "polyline) or no valid lanes", i, ids[i]);
            break;
        }
        if (cls == 0)
            diag_warn(diag, "road_network.edges[%d] (id %s) geometry is "
                      "length_m/curvature_profile only, no downstream "
                      "consumer builds this edge", i, ids[i]);
        cJSON* lanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
        if (cJSON_IsArray(lanes)) {
            cJSON* lane = NULL;
            cJSON_ArrayForEach(lane, lanes) {
                if (lane_n == lane_cap) {
                    size_t ncap = lane_cap ? lane_cap * 2 : 64;
                    char (*grown)[80] = (char (*)[80])realloc(
                        lane_ids, ncap * sizeof(*grown));
                    if (!grown) {
                        rc = diag_fail(diag, "out of memory validating "
                                       "road_network");
                        break;
                    }
                    lane_ids = grown;
                    lane_cap = ncap;
                }
                cJSON* lid = cJSON_GetObjectItemCaseSensitive(lane, "id");
                if (!canonical_edge_id(lid, lane_ids[lane_n],
                                       sizeof(lane_ids[lane_n]))) {
                    rc = diag_fail(diag, "road_network.edges[%d] has a "
                                   "lane with no valid id", i);
                    break;
                }
                lane_n++;
                cJSON* succ = cJSON_GetObjectItemCaseSensitive(
                    lane, "successors");
                if (cJSON_IsArray(succ)) {
                    cJSON* one = NULL;
                    cJSON_ArrayForEach(one, succ) {
                        if (succ_n == succ_cap) {
                            size_t ncap = succ_cap ? succ_cap * 2 : 64;
                            const char** grown = (const char**)realloc(
                                succ_ids, ncap * sizeof(char*));
                            if (!grown) {
                                rc = diag_fail(diag, "out of memory "
                                               "validating road_network");
                                break;
                            }
                            succ_ids = grown;
                            succ_cap = ncap;
                        }
                        succ_ids[succ_n++] = one->valuestring;
                    }
                    if (rc != 0) break;
                }
            }
        }
    }
    if (rc == 0 && lane_n > 1) {
        qsort(lane_ids, lane_n, sizeof(*lane_ids), cmp_lane_id);
        for (size_t i = 1; i < lane_n; i++) {
            if (strcmp(lane_ids[i - 1], lane_ids[i]) == 0) {
                rc = diag_fail(diag, "road_network has duplicate lane "
                               "id '%s' across edges", lane_ids[i]);
                break;
            }
        }
    }
    /* Connectivity: embedded successors must resolve in-network too
     * (same contract as the full map; stock embedded has no array
     * lanes, so no stock impact). */
    if (rc == 0 && succ_n > 0) {
        if (lane_n == 1) { /* bsearch needs sorted; single is sorted */ }
        for (size_t i = 0; i < succ_n && rc == 0; i++) {
            char canon[80];
            cJSON wrap = {0};
            wrap.type = cJSON_String;
            wrap.valuestring = (char*)succ_ids[i];
            if (!canonical_edge_id(&wrap, canon, sizeof(canon)) ||
                !bsearch(canon, lane_ids, lane_n, sizeof(*lane_ids),
                         cmp_lane_id))
                rc = diag_fail(diag, "road_network lane successor '%s' "
                               "resolves to no lane in this network",
                               succ_ids[i]);
        }
    }
    free(succ_ids);
    free(lane_ids);
    for (int i = 0; i < n && rc == 0; i++)
        for (int j = i + 1; j < n; j++)
            if (strcmp(ids[i], ids[j]) == 0) {
                rc = diag_fail(diag, "road_network has duplicate edge id '%s'",
                               ids[i]);
                break;
            }
    cJSON* chain = cJSON_GetObjectItemCaseSensitive(jrn, "route_chain");
    if (rc == 0 && chain && cJSON_GetArraySize(chain) == 0)
        rc = diag_fail(diag, "road_network.route_chain declared but empty");
    if (rc == 0 && chain) {
        cJSON* ref = NULL;
        cJSON_ArrayForEach(ref, chain) {
            char canon[80];
            if (!chain_ref_id(ref, canon, sizeof(canon), NULL, NULL) ||
                !id_in_set(ids, n, canon)) {
                rc = diag_fail(diag, "road_network.route_chain references "
                               "unknown edge id");
                break;
            }
        }
    }
    cJSON* npc_chains = cJSON_GetObjectItemCaseSensitive(jrn,
                                                         "npc_route_chains");
    if (rc == 0 && npc_chains) {
        cJSON* one = NULL;
        cJSON_ArrayForEach(one, npc_chains) {
            if (!cJSON_IsArray(one) || cJSON_GetArraySize(one) == 0) {
                rc = diag_fail(diag, "road_network.npc_route_chains entry "
                               "is not a non-empty array");
                break;
            }
            cJSON* ref = NULL;
            cJSON_ArrayForEach(ref, one) {
                char canon[80];
                if (!chain_ref_id(ref, canon, sizeof(canon), NULL, NULL) ||
                    !id_in_set(ids, n, canon)) {
                    rc = diag_fail(diag, "road_network.npc_route_chains "
                                   "references unknown edge id");
                    break;
                }
            }
            if (rc != 0) break;
        }
    }
    /* Connectivity (embedded): consecutive route_chain edges whose
     * endpoints are far apart are not a traversable chain (router
     * synth snap is 3m; stock max gap 12.25m across 8 chains).
     * >30m degrades visibly instead of loading clean; declared-only
     * edges already degraded above and have no endpoints to judge. */
    if (rc == 0) {
        const char* chain_keys[] = {"route_chain", "npc_route_chains"};
        for (size_t ck = 0; ck < 2; ck++) {
            cJSON* outer = cJSON_GetObjectItemCaseSensitive(
                jrn, chain_keys[ck]);
            if (!cJSON_IsArray(outer)) continue;
            int nchains = (ck == 0) ? 1 : cJSON_GetArraySize(outer);
            for (int ci = 0; ci < nchains; ci++) {
                cJSON* ch = (ck == 0) ? outer
                                      : cJSON_GetArrayItem(outer, ci);
                if (!cJSON_IsArray(ch)) continue;
                int cn = cJSON_GetArraySize(ch);
                for (int i = 1; i < cn; i++) {
                    char ca[80], cb[80];
                    double a_s0 = -1.0, a_s1 = -1.0, b_s0 = -1.0, b_s1 = -1.0;
                    if (!chain_ref_id(cJSON_GetArrayItem(ch, i - 1),
                                      ca, sizeof(ca), &a_s0, &a_s1) ||
                        !chain_ref_id(cJSON_GetArrayItem(ch, i),
                                      cb, sizeof(cb), &b_s0, &b_s1))
                        continue;
                    int ia = -1, ib = -1;
                    for (int k = 0; k < n; k++) {
                        if (strcmp(ids[k], ca) == 0) ia = k;
                        if (strcmp(ids[k], cb) == 0) ib = k;
                    }
                    if (ia < 0 || ib < 0) continue;
                    double gap = edge_chain_endpoint_gap(
                        cJSON_GetArrayItem(edges, ia), a_s0, a_s1,
                        cJSON_GetArrayItem(edges, ib), b_s0, b_s1);
                    if (gap > 30.0)
                        diag_warn(diag, "road_network.%s edges %s -> %s "
                                  "endpoint gap %.1fm (>30m, chain not "
                                  "endpoint-connected)",
                                  chain_keys[ck], ca, cb, gap);
                }
            }
        }
    }
    const char* obj_aux[] = {"cross_roads", "junctions"};
    for (size_t i = 0; i < 2 && rc == 0; i++) {
        cJSON* a = cJSON_GetObjectItemCaseSensitive(jrn, obj_aux[i]);
        if (!a) continue;
        cJSON* item = NULL;
        cJSON_ArrayForEach(item, a) {
            if (!cJSON_IsObject(item)) {
                rc = diag_fail(diag, "road_network.%s entry is not an object",
                               obj_aux[i]);
                break;
            }
        }
    }
    free(ids);
    return rc;
}

/* Connectivity (map): consecutive route_chain roads must be linked
 * by at least one lane successor A -> B. Stock prescan: all 284
 * chain pairs across 8 maps are successor-linked. A declared route
 * the router cannot traverse is a broken route, not a clean load.
 * Numeric-lane roads have no successors; fall back to endpoint
 * proximity (<=30m, same threshold as embedded chains).
 * Returns the index i of the first unlinked pair (i-1 -> i), or -1. */
static int road_chain_unlinked_pair(cJSON* roads, cJSON* chain) {
    int cn = cJSON_GetArraySize(chain);
    for (int i = 1; i < cn; i++) {
        cJSON* ja = cJSON_GetArrayItem(chain, i - 1);
        cJSON* jb = cJSON_GetArrayItem(chain, i);
        if (!cJSON_IsString(ja) || !cJSON_IsString(jb)) continue;
        if (strcmp(ja->valuestring, jb->valuestring) == 0) continue;
        int ia = find_road_index(roads, ja->valuestring);
        int ib = find_road_index(roads, jb->valuestring);
        if (ia < 0 || ib < 0) continue;  /* missing road already failed */
        cJSON* ra = cJSON_GetArrayItem(roads, ia);
        cJSON* rb = cJSON_GetArrayItem(roads, ib);
        cJSON* lanes_a = cJSON_GetObjectItemCaseSensitive(ra, "lanes");
        cJSON* lanes_b = cJSON_GetObjectItemCaseSensitive(rb, "lanes");
        bool linked = false;
        if (cJSON_IsArray(lanes_a) && cJSON_IsArray(lanes_b)) {
            cJSON* lb = NULL;
            cJSON_ArrayForEach(lb, lanes_b) {
                cJSON* bid = cJSON_IsObject(lb)
                    ? cJSON_GetObjectItemCaseSensitive(lb, "id") : NULL;
                char bcanon[80];
                if (!canonical_edge_id(bid, bcanon, sizeof(bcanon)))
                    continue;
                cJSON* la = NULL;
                cJSON_ArrayForEach(la, lanes_a) {
                    if (!cJSON_IsObject(la)) continue;
                    /* R8 reliability G2: a link that exists only on
                     * a direction=-1 lane of A does not make the
                     * forward route A -> B traversable. Stock:
                     * 284/284 chain pairs have a forward link. */
                    long long dir_v = 1;
                    cJSON* ldir = cJSON_GetObjectItemCaseSensitive(
                        la, "direction");
                    if (ldir && json_int_value(ldir, -1, 1, &dir_v) &&
                        dir_v == -1)
                        continue;
                    cJSON* succ = cJSON_GetObjectItemCaseSensitive(
                        la, "successors");
                    if (!cJSON_IsArray(succ)) continue;
                    cJSON* one = NULL;
                    cJSON_ArrayForEach(one, succ) {
                        /* Canonical compare (R8 architecture H1):
                         * successor "2" links lane "002" here, in
                         * validate_roads, and in the router -- one
                         * id equivalence, everywhere. */
                        char scanon[80];
                        if (canonical_edge_id(one, scanon,
                                              sizeof(scanon)) &&
                            strcmp(scanon, bcanon) == 0)
                            linked = true;
                    }
                }
            }
        } else {
            double gap = edge_endpoint_gap(ra, rb);
            linked = (gap >= 0.0 && gap <= 30.0);
        }
        if (!linked) return i;
    }
    return -1;
}

/* 解析场景声明的 map/route 引用并注入 road_network。
 * @return 0=成功（含未声明 map 的旧格式场景）；-1=声明了却解析失败。 */
static int resolve_map_reference(cJSON* scenario, const char* scenario_path,
                                 LoadDiag* diag) {
    if (!scenario) return diag_fail(diag, "internal: NULL scenario document");

    cJSON* jmap = cJSON_GetObjectItemCaseSensitive(scenario, "map_file");
    cJSON* jid = cJSON_GetObjectItemCaseSensitive(scenario, "map_id");
    cJSON* jroute_file = cJSON_GetObjectItemCaseSensitive(scenario, "route_file");
    cJSON* jroute_id = cJSON_GetObjectItemCaseSensitive(scenario, "route_id");
    cJSON* jnpc_routes = cJSON_GetObjectItemCaseSensitive(scenario, "npc_routes");
    cJSON* jrn = cJSON_GetObjectItemCaseSensitive(scenario, "road_network");

    if (jrn) {
        /* 双源权威冲突：内嵌与声明并存时旧实现静默忽略声明（写错的
         * map 路径也不报错）。存量 52 场景内嵌/声明互斥，冲突即失败。 */
        if (jmap || jid || jroute_file || jroute_id || jnpc_routes)
            return diag_fail(diag, "road_network embedded and map/route "
                             "declared together (conflicting road sources)");
        return validate_embedded_network(jrn, diag);
    }

    if (jmap && jid)
        return diag_fail(diag, "map_file and map_id declared together "
                         "(conflicting map sources)");
    if (!jmap && !jid) {
        if (jroute_file || jroute_id || jnpc_routes)
            return diag_fail(diag, "route/npc_routes declared without map_file/map_id");
        return 0;  /* 未声明地图：旧格式直道场景，合法 */
    }

    /* ── 找 map.json 文件 ─────────────────────────────────── */
    char map_path[1024] = {0};
    cJSON* map = NULL;
    if (jmap) {
        if (!cJSON_IsString(jmap) || !jmap->valuestring || !jmap->valuestring[0])
            return diag_fail(diag, "map_file declared but not a non-empty string");
        map = load_json_candidates(scenario_path, jmap->valuestring, "map reference",
                                   map_path, sizeof(map_path), NULL, 64, diag);
        if (!map) return -1;
    } else {
        if (!cJSON_IsString(jid) || !map_id_valid(jid->valuestring))
            return diag_fail(diag, "map_id '%s' is not a valid map directory name "
                             "(allowed: [A-Za-z0-9_-], no path traversal)",
                             cJSON_IsString(jid) && jid->valuestring
                                 ? jid->valuestring : "(non-string)");
        char base[1024] = {0};
        scenario_dir_of(scenario_path, base, sizeof(base));
        snprintf(map_path, sizeof(map_path), "%s/../maps/%s/map.json",
                 base, jid->valuestring);
        size_t content_len = 0;
        char* content = read_file(map_path, &content_len);
        if (!content)
            return diag_fail(diag, "map reference '%s' could not be opened", map_path);
        map = parse_json_strict(content, content_len, "map reference",
                                map_path, 64, diag);
        free(content);
        if (!map) return -1;
    }

    cJSON* roads = cJSON_GetObjectItemCaseSensitive(map, "roads");
    if (validate_roads(roads, map_path, diag) != 0) {
        cJSON_Delete(map);
        return -1;
    }

    /* npc_routes 需要从**全量** roads 里查链；过滤会把 map.roads 整个替换掉
     * （原数组被 cJSON_DeleteItemFromObjectCaseSensitive 释放），故先深拷贝一份。 */
    cJSON* full_roads = cJSON_Duplicate(roads, 1);
    cJSON* routes_doc = NULL;
    int rc = -1;

    /* route_file/route_id：按 json_to_xodr 同款语义把 roads 过滤到 road_chain 顺序。
     * 保证注入的 road_network 与 json_to_xodr 生成的 xodr 是同一套 road 集合、
     * 同一套数字 id（legacy_id 或过滤后索引）——A* 输出才能直接映射回 esmini。
     * 过滤失败（缺 route / chain 引用缺失 road）= 加载失败，
     * 不许回退全量 roads 冒充成功（拓扑与 road id 语义全变）。 */
    bool roads_filtered = false;
    if (jroute_file || jroute_id) {
        if (!cJSON_IsString(jroute_file) || !jroute_file->valuestring ||
            !jroute_file->valuestring[0] ||
            !cJSON_IsString(jroute_id) || !jroute_id->valuestring ||
            !jroute_id->valuestring[0]) {
            diag_fail(diag, "route_file and route_id must both be non-empty strings");
            goto done;
        }
        char routes_path[1024] = {0};
        routes_doc = load_json_candidates(scenario_path, jroute_file->valuestring,
                                          "route file", routes_path,
                                          sizeof(routes_path), NULL, 64, diag);
        if (!routes_doc) goto done;
        cJSON* routes_arr = cJSON_GetObjectItemCaseSensitive(routes_doc, "routes");
        if (!cJSON_IsArray(routes_arr)) {
            diag_fail(diag, "route file '%s' has no routes array", routes_path);
            goto done;
        }
        cJSON* selected = find_route_by_id(routes_arr, jroute_id->valuestring);
        if (!selected) {
            diag_fail(diag, "route '%s' not found in '%s'",
                      jroute_id->valuestring, routes_path);
            goto done;
        }
        cJSON* chain = cJSON_GetObjectItemCaseSensitive(selected, "road_chain");
        if (!cJSON_IsArray(chain) || cJSON_GetArraySize(chain) == 0) {
            diag_fail(diag, "route '%s' has no road_chain", jroute_id->valuestring);
            goto done;
        }
        cJSON* filtered = cJSON_CreateArray();
        int cn = cJSON_GetArraySize(chain);
        bool chain_ok = true;
        for (int ci = 0; ci < cn; ci++) {
            cJSON* jr = cJSON_GetArrayItem(chain, ci);
            if (!cJSON_IsString(jr) || !jr->valuestring) {
                diag_fail(diag, "route '%s' road_chain[%d] is not a string",
                          jroute_id->valuestring, ci);
                chain_ok = false;
                break;
            }
            int found_full_idx = find_road_index(roads, jr->valuestring);
            if (found_full_idx < 0) {
                diag_fail(diag, "route '%s' chain references missing road '%s'",
                          jroute_id->valuestring, jr->valuestring);
                chain_ok = false;
                break;
            }
            /* 注入 legacy_id = map.json 全量索引（P0，2026-08）：
             * json_to_xodr 全量导出时 xodr road id = 全量索引（map.json 原序），
             * C 侧过滤后 road_network 必须沿用同一套 id —— 否则 A* 输出的
             * road_chain（过滤序 0..n-1）映射到 xodr 会错配到别的道路
             * （OSM main 链 9 段在 map.json 里散落分布，过滤序 ≠ 全量序）。 */
            cJSON* dup = cJSON_Duplicate(cJSON_GetArrayItem(roads, found_full_idx), 1);
            cJSON_DeleteItemFromObjectCaseSensitive(dup, "legacy_id");
            cJSON_AddNumberToObject(dup, "legacy_id", found_full_idx);
            cJSON_AddItemToArray(filtered, dup);
        }
        if (chain_ok) {
            int bad = road_chain_unlinked_pair(roads, chain);
            if (bad > 0) {
                diag_fail(diag, "route '%s' chain road '%s' -> '%s' has "
                          "no lane successor link (disconnected route)",
                          jroute_id->valuestring,
                          cJSON_GetArrayItem(chain, bad - 1)->valuestring,
                          cJSON_GetArrayItem(chain, bad)->valuestring);
                chain_ok = false;
            }
        }
        if (!chain_ok) {
            cJSON_Delete(filtered);
            goto done;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(map, "roads");
        cJSON_AddItemToObject(map, "roads", filtered);
        roads = cJSON_GetObjectItemCaseSensitive(map, "roads");
        roads_filtered = true;
        LOG_INFO("scenario", "map '%s' roads filtered to route '%s' (%d road(s))",
                 map_path, jroute_id->valuestring, cJSON_GetArraySize(roads));
    }

    /* ── 方向三：NPC 多 OD 路线（npc_routes）──
     * 把每条 NPC route 的 road_chain 也并入 road_network（按 legacy_id
     * 去重），并记录 legacy id 链，供 flowsim 建独立 Route。
     * 声明了却查不到 route/road = 加载失败，不许静默少一条链。 */
    if (jnpc_routes && !(cJSON_IsArray(jnpc_routes) &&
                         cJSON_GetArraySize(jnpc_routes) == 0)) {
        if (!cJSON_IsArray(jnpc_routes)) {
            diag_fail(diag, "npc_routes declared but not an array");
            goto done;
        }
        if (cJSON_GetArraySize(jnpc_routes) > SCENARIO_MAX_NPC_ROUTES) {
            diag_fail(diag, "npc_routes has %d entries > SCENARIO_MAX_NPC_ROUTES=%d",
                      cJSON_GetArraySize(jnpc_routes), SCENARIO_MAX_NPC_ROUTES);
            goto done;
        }
        cJSON* routes_arr = routes_doc
            ? cJSON_GetObjectItemCaseSensitive(routes_doc, "routes") : NULL;
        if (!cJSON_IsArray(routes_arr)) {
            diag_fail(diag, "npc_routes declared without a resolvable route_file");
            goto done;
        }
        cJSON* chains_out = cJSON_CreateArray();
        bool npc_ok = true;
        cJSON* rn = NULL;
        cJSON_ArrayForEach(rn, jnpc_routes) {
            if (!cJSON_IsString(rn) || !rn->valuestring) {
                diag_fail(diag, "npc_routes entry is not a string");
                npc_ok = false;
                break;
            }
            cJSON* sel = find_route_by_id(routes_arr, rn->valuestring);
            cJSON* nchain = sel
                ? cJSON_GetObjectItemCaseSensitive(sel, "road_chain") : NULL;
            if (!cJSON_IsArray(nchain) || cJSON_GetArraySize(nchain) == 0) {
                diag_fail(diag, "npc_route '%s' not found or has no road_chain",
                          rn->valuestring);
                npc_ok = false;
                break;
            }
            cJSON* legacy_chain = cJSON_CreateArray();
            cJSON* jr = NULL;
            cJSON_ArrayForEach(jr, nchain) {
                if (!cJSON_IsString(jr) || !jr->valuestring) {
                    diag_fail(diag, "npc_route '%s' road_chain entry is not a string",
                              rn->valuestring);
                    npc_ok = false;
                    break;
                }
                int found_idx = find_road_index(full_roads, jr->valuestring);
                if (found_idx < 0) {
                    diag_fail(diag, "npc_route '%s' chain references missing road '%s'",
                              rn->valuestring, jr->valuestring);
                    npc_ok = false;
                    break;
                }
                cJSON_AddItemToArray(legacy_chain, cJSON_CreateNumber(found_idx));
                /* 已并入（ego 链与 npc 链共道）→ 不重复加。 */
                int present = 0;
                cJSON* fr = NULL;
                cJSON_ArrayForEach(fr, roads) {
                    cJSON* lid = fr ? cJSON_GetObjectItemCaseSensitive(
                        fr, "legacy_id") : NULL;
                    if (json_int_in_range(lid, 0, INT_MAX, NULL) &&
                        lid->valuedouble == (double)found_idx) {
                        present = 1;
                        break;
                    }
                }
                if (roads_filtered && !present) {
                    cJSON* dup = cJSON_Duplicate(
                        cJSON_GetArrayItem(full_roads, found_idx), 1);
                    cJSON_DeleteItemFromObjectCaseSensitive(dup, "legacy_id");
                    cJSON_AddNumberToObject(dup, "legacy_id", found_idx);
                    cJSON_AddItemToArray(roads, dup);
                }
            }
            if (npc_ok) {
                int bad = road_chain_unlinked_pair(full_roads, nchain);
                if (bad > 0) {
                    diag_fail(diag, "npc_route '%s' chain road '%s' -> "
                              "'%s' has no lane successor link "
                              "(disconnected route)",
                              rn->valuestring,
                              cJSON_GetArrayItem(nchain, bad - 1)->valuestring,
                              cJSON_GetArrayItem(nchain, bad)->valuestring);
                    npc_ok = false;
                }
            }
            if (!npc_ok) {
                cJSON_Delete(legacy_chain);
                break;
            }
            cJSON_AddItemToArray(chains_out, legacy_chain);
        }
        if (!npc_ok) {
            cJSON_Delete(chains_out);
            goto done;
        }
        if (cJSON_GetArraySize(chains_out) > 0) {
            cJSON_AddItemToObject(map, "npc_route_chains", chains_out);
            LOG_INFO("scenario", "npc_routes: %d chain(s) merged into road network",
                     cJSON_GetArraySize(chains_out));
        } else {
            cJSON_Delete(chains_out);
        }
    }

    {
        cJSON* edges = cJSON_CreateArray();
        int index = 0;
        cJSON* road = NULL;
        cJSON_ArrayForEach(road, roads) {
            /* validate_roads 已保证条目全为对象，不再静默跳过错位 id。 */
            cJSON* edge = cJSON_Duplicate(road, 1);
            cJSON* centerline = cJSON_GetObjectItemCaseSensitive(edge, "centerline");
            if (centerline && !cJSON_GetObjectItemCaseSensitive(edge, "nodes")) {
                cJSON_AddItemToObject(edge, "nodes", cJSON_Duplicate(centerline, 1));
            }
            cJSON* lanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
            if (cJSON_IsArray(lanes)) {
                int lane_count = cJSON_GetArraySize(lanes);
                cJSON* lane0 = cJSON_GetArrayItem(lanes, 0);
                cJSON* width = cJSON_IsObject(lane0)
                    ? cJSON_GetObjectItemCaseSensitive(lane0, "width") : NULL;
                double lane_width = cJSON_IsNumber(width) ? width->valuedouble : 0.0;
                /* 保留 lanes[]（含 id/direction/successors）供运行时 A* 建图；
                 * 另加 lane_count 数字字段供 edges[0].lanes 计数消费方使用。
                 * json_to_xodr.py 会自行重读 map.json，不受此注入形状影响。 */
                cJSON_AddNumberToObject(edge, "lane_count", lane_count);
                if (lane_width > 0.0) {
                    cJSON_DeleteItemFromObjectCaseSensitive(edge, "lane_width");
                    cJSON_AddNumberToObject(edge, "lane_width", lane_width);
                }
            }
            cJSON_DeleteItemFromObjectCaseSensitive(edge, "id");
            cJSON* legacy_id = cJSON_GetObjectItemCaseSensitive(edge, "legacy_id");
            long long legacy_v = 0;
            int id = json_int_value(legacy_id, 0, INT_MAX, &legacy_v)
                         ? (int)legacy_v : index;
            cJSON_DeleteItemFromObjectCaseSensitive(edge, "legacy_id");
            cJSON_AddNumberToObject(edge, "id", id);
            cJSON_AddItemToArray(edges, edge);
            index++;
        }
        cJSON* network = cJSON_CreateObject();
        cJSON_AddItemToObject(network, "edges", edges);
        cJSON* extra = cJSON_GetObjectItemCaseSensitive(map, "cross_roads");
        if (extra) cJSON_AddItemToObject(network, "cross_roads", cJSON_Duplicate(extra, 1));
        extra = cJSON_GetObjectItemCaseSensitive(map, "junctions");
        if (extra) cJSON_AddItemToObject(network, "junctions", cJSON_Duplicate(extra, 1));
        /* 方向三：NPC 多 OD 链（legacy road id 数组），flowsim 据此建 Route。 */
        extra = cJSON_GetObjectItemCaseSensitive(map, "npc_route_chains");
        if (extra) cJSON_AddItemToObject(network, "npc_route_chains",
                                         cJSON_Duplicate(extra, 1));
        /* 建筑：单源真相（footprint+height+x+y+rotation）。随 road_network_json 一起
         * 保留，flowsim 初始化阶段直接解析为静态碰撞/遮挡体，与路由共用同一 JSON 通道。 */
        extra = cJSON_GetObjectItemCaseSensitive(map, "buildings");
        if (extra) cJSON_AddItemToObject(network, "buildings", cJSON_Duplicate(extra, 1));
        cJSON_AddItemToObject(scenario, "road_network", network);

        /* landmarks 处置（2026-12-18 R2）：map landmarks 的 traffic_lights
         * 由 osm2kmap 逐 SUMO link 拆出，x 是沿某条未记录道路的弧长、
         * 无 road 绑定——loader 无法按 route 过滤，flowsim 按停止线
         * 世界 x 放置本身就是错位。存量 3 图 185/880/34 盏远超
         * SCENARIO_MAX_TRAFFIC_LIGHTS=16，旧实现注入任意前 16 盏错位灯
         * 运行。扩容到 880 又会撞 flowsim 128 实体池静默丢弃+饿死 NPC。
         * 处置：超上限整组不注入 + degraded 点名计数，不拿错位灯冒充；
         * 上限内（小图/手写）照常注入。根治需 map 生成器给灯加 road
         * 绑定后按 route 过滤，登记下一刀。 */
        const struct { const char* field; int cap; } static_fields[] = {
            {"traffic_lights", SCENARIO_MAX_TRAFFIC_LIGHTS},
            {"stop_lines", SCENARIO_MAX_STOP_LINES},
            {"construction_zones", SCENARIO_MAX_CONSTRUCTION_ZONES},
        };
        cJSON* landmarks = cJSON_GetObjectItemCaseSensitive(map, "landmarks");
        for (size_t i = 0; i < sizeof(static_fields) / sizeof(static_fields[0]); i++) {
            if (cJSON_GetObjectItemCaseSensitive(scenario, static_fields[i].field))
                continue;
            extra = landmarks ? cJSON_GetObjectItemCaseSensitive(
                        landmarks, static_fields[i].field) : NULL;
            if (!extra) continue;
            if (!cJSON_IsArray(extra)) {
                diag_warn(diag, "map landmarks.%s is not an array, not injected",
                          static_fields[i].field);
                continue;
            }
            int cnt = cJSON_GetArraySize(extra);
            /* R10 both seats G2: R9 validated only traffic_lights
             * fields -- stop_lines [{}] / [{"x":1e308,"y":"bad"}]
             * and construction_zones garbage injected clean, and
             * traffic_light id (duplicate / 1e308 / string) was
             * unchecked. All three groups now validate whole-group:
             * object entries, known keys only, id (if present) an
             * int with no duplicates in the group, required fields
             * present, every present numeric field finite in range.
             * Invalid group = none injected + degraded counted. */
            typedef struct { const char* k; double lo, hi; bool req; }
                LmField;
            static const LmField lm_traffic[] = {
                {"x", 0.0, 1e6, true}, {"y_lane", -50.0, 50.0, false},
                {"heading", -12.566370614, 12.566370614, false},
                {"red_s", 0.0, 3600.0, false},
                {"yellow_s", 0.0, 3600.0, false},
                {"green_s", 0.0, 3600.0, true},
                {"phase_offset_s", 0.0, 3600.0, false},
                {"left_green_s", 0.0, 3600.0, false},
                {"left_yellow_s", 0.0, 3600.0, false},
                {"left_red_s", 0.0, 3600.0, false},
                {"left_phase_offset_s", 0.0, 3600.0, false},
            };
            static const LmField lm_stop[] = {
                {"x", -1e6, 1e6, true}, {"y", -1e6, 1e6, false},
                {"heading", -12.566370614, 12.566370614, false},
            };
            static const LmField lm_construction[] = {
                {"x", -1e6, 1e6, true}, {"y", -1e6, 1e6, false},
                {"length", 0.0, 1e6, false},
                {"width", 0.0, 100.0, false},
            };
            /* x bounds differ by design: traffic x is arc length
             * along the (unrecorded) road, hence >= 0; stop /
             * construction x is a world coordinate, hence signed. */
            const bool lm_is_traffic =
                strcmp(static_fields[i].field, "traffic_lights") == 0;
            const LmField* lf = lm_traffic;
            size_t lf_n = sizeof(lm_traffic) / sizeof(lm_traffic[0]);
            if (strcmp(static_fields[i].field, "stop_lines") == 0) {
                lf = lm_stop;
                lf_n = sizeof(lm_stop) / sizeof(lm_stop[0]);
            } else if (strcmp(static_fields[i].field,
                              "construction_zones") == 0) {
                lf = lm_construction;
                lf_n = sizeof(lm_construction) /
                       sizeof(lm_construction[0]);
            }
            bool entries_ok = true;
            long long seen_ids[64];
            int seen_id_n = 0;
            for (int e = 0; e < cnt && entries_ok; e++) {
                cJSON* ent = cJSON_GetArrayItem(extra, e);
                if (!cJSON_IsObject(ent)) { entries_ok = false; break; }
                /* Known keys only: x_start/x_end-style garbage is
                 * not a field any consumer reads. */
                cJSON* child = NULL;
                cJSON_ArrayForEach(child, ent) {
                    if (!child->string) { entries_ok = false; break; }
                    if (strcmp(child->string, "id") == 0)
                        continue;
                    /* R11 arch G2: has_left_arrow is a traffic-only
                     * field; stop/construction entries carrying it
                     * were waved through the known-key check and
                     * silently dropped by parse. */
                    if (lm_is_traffic &&
                        strcmp(child->string, "has_left_arrow") == 0)
                        continue;
                    bool known = false;
                    for (size_t k = 0; k < lf_n; k++)
                        if (strcmp(child->string, lf[k].k) == 0)
                            known = true;
                    if (!known) entries_ok = false;
                }
                if (!entries_ok) break;
                cJSON* jid = cJSON_GetObjectItemCaseSensitive(ent, "id");
                if (jid) {
                    long long idv = 0;
                    if (!json_int_value(jid, INT_MIN, INT_MAX, &idv)) {
                        entries_ok = false;
                        break;
                    }
                    for (int s = 0; s < seen_id_n; s++)
                        if (seen_ids[s] == idv) entries_ok = false;
                    if (seen_id_n < 64) seen_ids[seen_id_n++] = idv;
                    if (!entries_ok) break;
                }
                if (lm_is_traffic) {
                    cJSON* jla = cJSON_GetObjectItemCaseSensitive(
                        ent, "has_left_arrow");
                    if (jla && !cJSON_IsBool(jla)) entries_ok = false;
                }
                for (size_t k = 0; k < lf_n && entries_ok; k++) {
                    cJSON* v = cJSON_GetObjectItemCaseSensitive(
                        ent, lf[k].k);
                    if (!v) {
                        if (lf[k].req) entries_ok = false;
                        continue;
                    }
                    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
                        v->valuedouble < lf[k].lo ||
                        v->valuedouble > lf[k].hi ||
                        (strcmp(lf[k].k, "green_s") == 0 &&
                         v->valuedouble <= 0.0) ||
                        (strcmp(lf[k].k, "length") == 0 &&
                         v->valuedouble <= 0.0))
                        entries_ok = false;
                }
            }
            if (!entries_ok) {
                diag_warn(diag, "landmarks.%s has invalid entries, "
                          "none injected", static_fields[i].field);
                if (diag) diag->dropped += cnt;
                continue;
            }
            if (cnt > static_fields[i].cap) {
                diag_warn(diag, "landmarks.%s %d>cap %d unbound, none injected",
                          static_fields[i].field, cnt, static_fields[i].cap);
                if (diag) diag->dropped += cnt;
                continue;
            }
            if (cnt > 0) {
                /* 上限内注入的 landmarks 同样无 road 绑定（弧长坐标），
                 * 三组同口径（R10：stop/construction 此前注入干净，
                 * 与 traffic_lights 的 unbound 点名不一致）：注入
                 * 可以，但必须 degraded 点名，不冒充绑定。 */
                diag_warn(diag, "landmarks.%s %d injected "
                          "unbound (no road binding)",
                          static_fields[i].field, cnt);
                cJSON_AddItemToObject(scenario, static_fields[i].field,
                                      cJSON_Duplicate(extra, 1));
            }
        }
        LOG_INFO("scenario", "resolved map '%s' (%d road(s))", map_path, index);
        rc = 0;
    }

done:
    if (routes_doc) cJSON_Delete(routes_doc);
    if (full_roads) cJSON_Delete(full_roads);
    cJSON_Delete(map);
    return rc;
}

/* ── 公共 API ─────────────────────────────────────────────── */

/* 数组超上限统一截断：告警点名 + 计数进 load_truncated_items，
 * 并置 load_degraded。旧实现只有 actors 出声，其余数组（红绿灯/
 * 停止线/route 步骤等）静默截断，场景语义悄悄变了没人知道。 */
/* degraded 原因追加（多重降级全记，不再只记第一条）。 */
static void degrade_note(ScenarioConfig* sc, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    sc->load_degraded = true;
    diag_append(sc->load_degraded_reason, sizeof(sc->load_degraded_reason), buf);
}

/* Integer parse field with range check (R7): out-of-range/non-integer
 * values degrade visibly and keep the default instead of hitting
 * (int) float-cast-overflow UB or silently truncating 1.5 -> 1. */
static int json_int_or(ScenarioConfig* sc, cJSON* j, int dflt,
                       long long lo, long long hi, const char* field) {
    if (!cJSON_IsNumber(j)) return dflt;
    long long v = 0;
    if (!json_int_value(j, lo, hi, &v)) {
        degrade_note(sc, "%s value out of integer range [%lld,%lld], "
                     "defaulted to %d", field, lo, hi, dflt);
        return dflt;
    }
    return (int)v;
}

/* R11 arch G1: landmarks validation checked explicit-id duplicates
 * only, but parse defaulted a missing id to the position index --
 * [{id:1},{no id}] injected as ids 1,1 (actor-id collision, R9,
 * landmarks edition). Same allocation rule as actors, shared by
 * the three landmark groups (map-injected and scenario-body arrays
 * go through the same parse): pre-scan explicit valid ids, a
 * missing/invalid/duplicate id gets the position index when free,
 * else the smallest unused non-negative id; explicit duplicates
 * degrade visibly and the later entry is reassigned. Group caps
 * are <= 16, well under the 64 slots. */
typedef struct {
    int explicit_ids[64];
    int n_explicit;
    int used_ids[64];
    int n_used;
} GroupIdAlloc;

static void group_id_alloc_init(GroupIdAlloc* ga, cJSON* arr, int n) {
    ga->n_explicit = 0;
    ga->n_used = 0;
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) {
        cJSON* ent = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(ent)) continue;
        long long v = 0;
        if (json_int_value(cJSON_GetObjectItemCaseSensitive(ent, "id"),
                           INT_MIN, INT_MAX, &v))
            ga->explicit_ids[ga->n_explicit++] = (int)v;
    }
}

static int group_id_alloc_next(ScenarioConfig* sc, GroupIdAlloc* ga,
                               cJSON* ent, int position,
                               const char* field) {
    cJSON* j = cJSON_GetObjectItemCaseSensitive(ent, "id");
    long long id_v = 0;
    bool id_explicit = json_int_value(j, INT_MIN, INT_MAX, &id_v);
    bool id_dup = false;
    if (id_explicit)
        for (int k = 0; k < ga->n_used; k++)
            if (ga->used_ids[k] == (int)id_v) id_dup = true;
    int id;
    if (id_explicit && !id_dup) {
        id = (int)id_v;
    } else {
        int cand = position;
        for (;;) {
            bool taken = false;
            for (int k = 0; k < ga->n_explicit; k++)
                if (ga->explicit_ids[k] == cand) taken = true;
            for (int k = 0; k < ga->n_used; k++)
                if (ga->used_ids[k] == cand) taken = true;
            if (!taken) break;
            cand = (cand == position && position != 0) ? 0 : cand + 1;
            if (cand == position) cand++;
        }
        if (id_dup) {
            degrade_note(sc, "%s %lld duplicated, reassigned to %d",
                         field, id_v, cand);
            id = cand;
        } else {
            id = json_int_or(sc, j, cand, INT_MIN, INT_MAX, field);
        }
    }
    if (ga->n_used < 64) ga->used_ids[ga->n_used++] = id;
    return id;
}

static int cap_array(ScenarioConfig* sc, const char* field, int n, int cap) {
    if (n <= cap) return n;
    LOG_WARN("scenario", "%s truncated: %d in JSON > cap %d (%d item(s) DROPPED)",
             field, n, cap, n - cap);
    sc->load_truncated_items += n - cap;
    degrade_note(sc, "%s truncated (%d > %d)", field, n, cap);
    return cap;
}

/* 畸形条目跳过计数：与截断同口径进 load_truncated_items + degraded，
 * 不再留零值条目冒充（actors 非对象旧实现 count 照计、零值进场景）。 */
static void note_skipped(ScenarioConfig* sc, const char* field, int skipped) {
    if (skipped <= 0) return;
    LOG_WARN("scenario", "%s: %d malformed item(s) SKIPPED", field, skipped);
    sc->load_truncated_items += skipped;
    degrade_note(sc, "%s skipped %d malformed item(s)", field, skipped);
}

/* D3-3：解析 traffic_density 的时段 / 区域窗数组。
 * 元素 {start, end, multiplier}。Wave5 union: 非法窗走 09 可见
 * degraded 通道跳过+计数（不静默、不阻塞整个场景；evaluator
 * 声明检查对同形态 INCONCLUSIVE，场景判定不假过）；窗内未知键/
 * 重复键按 10 R7 定案同属非法窗（重复键 cJSON 取首个、Python
 * json 取末个，两边会读到不同的窗）。量程帽见
 * traffic_density_window.h（[0,1e6]/multiplier [0,100]）。 */
static int parse_density_windows(ScenarioConfig* sc, const char* field,
                                 const cJSON* arr,
                                 TrafficDensityWindow* out, int cap) {
    if (!arr) return 0;
    if (!cJSON_IsArray(arr) || !out || cap <= 0) return -1;
    int n = 0;
    const cJSON* item = NULL;
    int valid_total = 0;
    int skipped = 0;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) { skipped++; continue; }
        {
            int seen_start = 0, seen_end = 0, seen_mult = 0, bad_key = 0;
            const cJSON* child = NULL;
            cJSON_ArrayForEach(child, item) {
                if (!child->string) { bad_key = 1; break; }
                if (strcmp(child->string, "start") == 0) seen_start++;
                else if (strcmp(child->string, "end") == 0) seen_end++;
                else if (strcmp(child->string, "multiplier") == 0)
                    seen_mult++;
                else { bad_key = 1; break; }
            }
            if (bad_key || seen_start != 1 || seen_end != 1 ||
                seen_mult != 1) { skipped++; continue; }
        }
        const cJSON* j_start = cJSON_GetObjectItemCaseSensitive(item, "start");
        const cJSON* j_end   = cJSON_GetObjectItemCaseSensitive(item, "end");
        const cJSON* j_mult  = cJSON_GetObjectItemCaseSensitive(item, "multiplier");
        if (!cJSON_IsNumber(j_start) || !cJSON_IsNumber(j_end) ||
            !cJSON_IsNumber(j_mult)) { skipped++; continue; }
        TrafficDensityWindow w = {
            j_start->valuedouble, j_end->valuedouble, j_mult->valuedouble };
        /* 合法性判据与运行时 scale 共用（include/traffic_density_window.h），
         * 不再各写一套"负倍率怎么办"。 */
        if (!traffic_density_window_valid(&w)) { skipped++; continue; }
        valid_total++;
        if (n < cap) out[n++] = w;
    }
    /* 超上限的合法窗同样是截断，统一告警计数；非法窗跳过同口径。 */
    if (sc && valid_total > cap) (void)cap_array(sc, field, valid_total, cap);
    if (sc) note_skipped(sc, field, skipped);
    return n;
}

/* 序列化一组密度窗（time_windows / zones 共用）。有才写，保持
 * "disabled 不写噪声字段"风格。 */
static void add_density_windows(cJSON* parent, const char* key,
                                const TrafficDensityWindow* wins, int n) {
    if (!parent || !key || !wins || n <= 0) return;
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON* w = cJSON_CreateObject();
        cJSON_AddNumberToObject(w, "start", wins[i].start);
        cJSON_AddNumberToObject(w, "end", wins[i].end);
        cJSON_AddNumberToObject(w, "multiplier", wins[i].multiplier);
        cJSON_AddItemToArray(arr, w);
    }
    cJSON_AddItemToObject(parent, key, arr);
}

static void parse_parking_box(const cJSON* obj,
                              double* x, double* y, double* z,
                              double* heading, double* width, double* length,
                              double default_w, double default_l) {
    if (!cJSON_IsObject(obj)) return;
    cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, "x");
    if (cJSON_IsNumber(j)) *x = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(obj, "y");
    if (cJSON_IsNumber(j)) *y = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(obj, "z");
    if (cJSON_IsNumber(j)) *z = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(obj, "heading");
    if (cJSON_IsNumber(j)) *heading = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(obj, "width");
    *width = (cJSON_IsNumber(j) && j->valuedouble > 0.0) ? j->valuedouble : default_w;
    j = cJSON_GetObjectItemCaseSensitive(obj, "length");
    *length = (cJSON_IsNumber(j) && j->valuedouble > 0.0) ? j->valuedouble : default_l;
}

static void add_parking_box_fields(cJSON* obj, double x, double y, double z,
                                   double heading, double width, double length) {
    cJSON_AddNumberToObject(obj, "x", x);
    cJSON_AddNumberToObject(obj, "y", y);
    if (z != 0.0) cJSON_AddNumberToObject(obj, "z", z);
    cJSON_AddNumberToObject(obj, "heading", heading);
    cJSON_AddNumberToObject(obj, "width", width);
    cJSON_AddNumberToObject(obj, "length", length);
}

/* ── 字段名 / 类型校验（顶层 + 嵌套）──────────────────────────────
 * 字段名拼写（map_fil）旧实现落进「未声明地图」合法路径静默无图，
 * 与 ⑤⑨ 同族。口径：已知字段查类型（错类型 = 严格失败）；未知字段
 * WARN + degraded 可见；与已知字段近似（大小写不敏感编辑距离 <=2，
 * MAP_FILE 类全大写同样算拼写）的未知字段按拼写错误严格失败。
 * 下划线注释键（_comment 等）放行，但先剥下划线做近似检查——
 * _map_file 不许借注释前缀绕过（R3 两席亲跑实锤）。
 * 嵌套层同口径（R4 补齐判定面子对象与条目层）：ego / pass_criteria
 * （含 parking_goal_expect / l3_expect / roundabout_yield 内层）/
 * traffic_density（含 time_windows[] / zones[]）/ choreography（含
 * beats[]）/ parking_goal / park_out / odd / odd_tags / driver /
 * world_gen（含 custom_props[] / edge_overrides[] / exclude_zones[]）/
 * baseline_tolerances / road / road_network / actors[] / route[] /
 * traffic_lights[] / etc_gates[] / stop_lines[] / construction_zones[] /
 * friction_zones[] / parking_slots[] / scenarios[]（含 trigger /
 * actor_overrides[]）/ edges[] / cross_roads[]。
 * 覆盖边界（明说，未覆盖不等于已查）：baseline_tolerances 内层
 * {min_ratio|max_abs_increase}、junctions[] / buildings[] 条目内层、
 * edges 的 elevation_profile / curvature_profile 段内层、map 文件
 * roads[]/lanes[] 字段拼写（只查重复键+id）、odd_tags 数组内容。
 * 已知表 = loader/评估器实际读取 + 存量 52 场景实测键 + suite 键；
 * 新增读键必须同步登记，否则存量全量加载会出现 unknown degraded
 * （验收 52 场景 degraded 计数钉住漂移）。 */
typedef enum { FK_ARRAY, FK_OBJECT, FK_STRING, FK_NUMBER, FK_BOOL,
               FK_BOOL_OR_NUMBER, FK_NUMBER_OR_NULL,
               FK_NUMBER_OR_STRING } FieldKind;
typedef struct { const char* name; FieldKind kind; } FieldSpec;
#define FIELD_TABLE(name) static const FieldSpec name[] =
FIELD_TABLE(KNOWN_FIELDS) {
    {"actors", FK_ARRAY}, {"route", FK_ARRAY}, {"traffic_lights", FK_ARRAY},
    {"etc_gates", FK_ARRAY}, {"stop_lines", FK_ARRAY},
    {"construction_zones", FK_ARRAY}, {"friction_zones", FK_ARRAY},
    {"parking_slots", FK_ARRAY}, {"scenarios", FK_ARRAY},
    {"npc_routes", FK_ARRAY},
    {"ego", FK_OBJECT}, {"pass_criteria", FK_OBJECT}, {"road", FK_OBJECT},
    {"road_network", FK_OBJECT}, {"traffic_density", FK_OBJECT},
    {"choreography", FK_OBJECT}, {"parking_goal", FK_OBJECT},
    {"park_out", FK_OBJECT}, {"odd", FK_OBJECT}, {"odd_tags", FK_OBJECT},
    {"driver", FK_OBJECT}, {"world_gen", FK_OBJECT},
    {"baseline_tolerances", FK_OBJECT},
    {"name", FK_STRING}, {"description", FK_STRING},
    {"lighting", FK_STRING}, {"weather", FK_STRING},
    {"fault_injection", FK_STRING}, {"map_file", FK_STRING},
    {"map_id", FK_STRING}, {"route_file", FK_STRING},
    {"route_id", FK_STRING},
    {"random_seed", FK_NUMBER}, {"duration_s", FK_NUMBER},
    {"visibility_m", FK_NUMBER}, {"poisson_rate", FK_NUMBER},
    {"poisson_max_vehicles", FK_NUMBER},
    {"default_duration_s", FK_NUMBER}, {"max_lane_offset_m", FK_NUMBER},
    {"npc_lane_change", FK_BOOL}, {"enable_poisson_traffic", FK_BOOL},
    {"commute_return", FK_BOOL},
    {"enable_uturn", FK_BOOL_OR_NUMBER},
};
FIELD_TABLE(EGO_FIELDS) {
    {"x", FK_NUMBER}, {"y", FK_NUMBER}, {"z", FK_NUMBER},
    {"heading", FK_NUMBER}, {"init_speed", FK_NUMBER},
    {"target_speed", FK_NUMBER}, {"wheelbase", FK_NUMBER},
    {"length", FK_NUMBER}, {"width", FK_NUMBER}, {"max_steer", FK_NUMBER},
};
FIELD_TABLE(PASS_CRITERIA_FIELDS) {
    {"no_collision", FK_BOOL}, {"no_red_light_violation", FK_BOOL},
    {"expect_npc_lane_change", FK_BOOL}, {"left_turn_completed", FK_BOOL},
    {"max_duration_s", FK_NUMBER}, {"min_avg_speed_mps", FK_NUMBER},
    {"min_distance_m", FK_NUMBER}, {"stop_line_hold_s", FK_NUMBER},
    {"stop_line_tol_m", FK_NUMBER}, {"stop_line_speed_mps", FK_NUMBER},
    {"required_lane_changes", FK_NUMBER},
    {"lateral_grid_tolerance_m", FK_NUMBER_OR_NULL},
    {"min_active_duration_s", FK_NUMBER},
    {"jerk_max_fail_mps3", FK_NUMBER}, {"jerk_max_warn_mps3", FK_NUMBER},
    {"jerk_p95_fail_mps3", FK_NUMBER}, {"ttc_min_fail_s", FK_NUMBER},
    {"ttc_min_warn_s", FK_NUMBER}, {"max_pos_err_m", FK_NUMBER},
    {"max_heading_err_deg", FK_NUMBER},
    {"parking_goal_expect", FK_OBJECT}, {"l3_expect", FK_OBJECT},
    {"roundabout_yield", FK_OBJECT},
};
FIELD_TABLE(TRAFFIC_DENSITY_FIELDS) {
    {"cars_per_km", FK_NUMBER}, {"spawn_jitter_m", FK_NUMBER},
    {"lane_spread", FK_BOOL}, {"max_npcs", FK_NUMBER},
    {"random_seed_offset", FK_NUMBER}, {"pedestrian_ratio", FK_NUMBER},
    {"npc_speed_mps", FK_NUMBER}, {"time_windows", FK_ARRAY},
    {"zones", FK_ARRAY},
};
FIELD_TABLE(ACTOR_FIELDS) {
    {"id", FK_NUMBER}, {"type", FK_STRING}, {"x", FK_NUMBER},
    {"y", FK_NUMBER}, {"z", FK_NUMBER}, {"heading", FK_NUMBER},
    {"vx", FK_NUMBER}, {"vy", FK_NUMBER}, {"len", FK_NUMBER},
    {"wid", FK_NUMBER}, {"height", FK_NUMBER}, {"hgt", FK_NUMBER},
    {"segment_id", FK_NUMBER}, {"s", FK_NUMBER}, {"l", FK_NUMBER},
    {"parked", FK_BOOL}, {"parked_fixed", FK_BOOL},
};
FIELD_TABLE(ROUTE_FIELDS) {
    {"trigger_x", FK_NUMBER}, {"trigger_y", FK_NUMBER},
    {"target_lane", FK_NUMBER}, {"target_speed", FK_NUMBER},
    {"branch_id", FK_NUMBER}, {"type", FK_STRING}, {"label", FK_STRING},
};
FIELD_TABLE(TRAFFIC_LIGHT_FIELDS) {
    {"id", FK_NUMBER}, {"x", FK_NUMBER}, {"y_lane", FK_NUMBER},
    {"heading", FK_NUMBER}, {"red_s", FK_NUMBER}, {"yellow_s", FK_NUMBER},
    {"green_s", FK_NUMBER}, {"phase_offset_s", FK_NUMBER},
    {"has_left_arrow", FK_BOOL}, {"left_green_s", FK_NUMBER},
    {"left_yellow_s", FK_NUMBER}, {"left_red_s", FK_NUMBER},
    {"left_phase_offset_s", FK_NUMBER},
};
FIELD_TABLE(ROAD_NETWORK_FIELDS) {
    {"edges", FK_ARRAY}, {"route_chain", FK_ARRAY},
    {"cross_roads", FK_ARRAY}, {"junctions", FK_ARRAY},
    {"npc_route_chains", FK_ARRAY}, {"buildings", FK_ARRAY},
    /* world_gen 也可挂 road_network 内（flowboard WorldCompiler
     * 读 roadNetwork.world_gen，park_to_park_city 存量形态；
     * 波4合并时登记，内层与顶层 world_gen 同表校验） */
    {"world_gen", FK_OBJECT},
};
FIELD_TABLE(EDGE_FIELDS) {
    {"id", FK_BOOL_OR_NUMBER}, {"type", FK_STRING}, {"name", FK_STRING},
    {"length_m", FK_NUMBER}, {"lanes", FK_BOOL_OR_NUMBER},
    {"lane_count", FK_NUMBER}, {"lane_width", FK_NUMBER},
    {"speed_limit", FK_NUMBER}, {"nodes", FK_ARRAY},
    {"centerline", FK_ARRAY}, {"oneway", FK_BOOL},
    {"elevation_profile", FK_ARRAY}, {"accel_length_m", FK_NUMBER},
    /* decel_length_m: 出口匝道减速车道长 (CJJ129-2009), RoadView
     * buildRampTransition 读; 与 accel 同登记, 否则 unknown degraded */
    {"decel_length_m", FK_NUMBER},
    {"bridge", FK_BOOL}, {"curvature_profile", FK_ARRAY},
    /* lane_taper 高架楔形过渡段 {from,to,side}（flowboard
     * RoadAxis/WorldCompiler 消费；波4合并时登记） */
    {"lane_taper", FK_OBJECT},
};
FIELD_TABLE(LANE_TAPER_FIELDS) {
    {"from", FK_NUMBER}, {"to", FK_NUMBER}, {"side", FK_NUMBER},
};
FIELD_TABLE(PARKING_GOAL_EXPECT_FIELDS) {
    {"expected_slot_index", FK_NUMBER}, {"max_heading_err_deg", FK_NUMBER},
    {"max_pos_err_m", FK_NUMBER},
};
FIELD_TABLE(L3_EXPECT_FIELDS) {
    {"driver_takeover", FK_BOOL}, {"mrm_stop", FK_BOOL},
    {"odd_exit", FK_BOOL}, {"tor_requested", FK_BOOL},
    {"tor_timeout_mrm", FK_BOOL},
    /* ⑫ r157 降级链判据（evaluator 消费，波6登记：新增读键
     * 必须同步本表，否则存量加载 unknown degraded 漂移） */
    {"odd_violation", FK_STRING}, {"degrade_reason", FK_STRING},
    {"loc_reason", FK_STRING}, {"inject_topic", FK_STRING},
    {"degrade_level_min", FK_NUMBER}, {"inject_dropped_min", FK_NUMBER},
    {"final_speed_max_mps", FK_NUMBER},
    {"loc_untrustworthy", FK_BOOL}, {"loc_untrustworthy_final", FK_BOOL},
    {"inject_causal", FK_BOOL},
};
FIELD_TABLE(ROUNDABOUT_YIELD_FIELDS) {
    {"dx", FK_NUMBER}, {"entry_y", FK_NUMBER}, {"hold_s", FK_NUMBER},
    {"x", FK_NUMBER}, {"y_max", FK_NUMBER}, {"y_min", FK_NUMBER},
};
FIELD_TABLE(DENSITY_WINDOW_FIELDS) {
    {"start", FK_NUMBER}, {"end", FK_NUMBER}, {"multiplier", FK_NUMBER},
};
FIELD_TABLE(CHOREOGRAPHY_FIELDS) {
    {"allow_npc_lane_change", FK_BOOL}, {"beats", FK_ARRAY},
    {"loop_period_s", FK_NUMBER},
};
FIELD_TABLE(BEAT_FIELDS) {
    {"act", FK_STRING}, {"actor", FK_NUMBER_OR_STRING},
    {"phase", FK_STRING}, {"t", FK_NUMBER}, {"vx", FK_NUMBER},
};
FIELD_TABLE(ETC_GATE_FIELDS) {
    {"heading", FK_NUMBER}, {"id", FK_NUMBER}, {"pass_through", FK_BOOL},
    {"x", FK_NUMBER}, {"y", FK_NUMBER}, {"z", FK_NUMBER},
};
FIELD_TABLE(STOP_LINE_FIELDS) {
    {"heading", FK_NUMBER}, {"id", FK_NUMBER}, {"x", FK_NUMBER},
    {"y", FK_NUMBER},
};
FIELD_TABLE(CONSTRUCTION_ZONE_FIELDS) {
    {"id", FK_NUMBER}, {"length", FK_NUMBER}, {"width", FK_NUMBER},
    {"x", FK_NUMBER}, {"y", FK_NUMBER},
};
FIELD_TABLE(FRICTION_ZONE_FIELDS) {
    {"mu_scale", FK_NUMBER}, {"surface", FK_STRING},
    {"x_max", FK_NUMBER}, {"x_min", FK_NUMBER}, {"y_max", FK_NUMBER},
    {"y_min", FK_NUMBER},
};
FIELD_TABLE(PARKING_SLOT_FIELDS) {
    {"heading", FK_NUMBER}, {"id", FK_NUMBER}, {"length", FK_NUMBER},
    {"type", FK_STRING}, {"width", FK_NUMBER}, {"x", FK_NUMBER},
    {"y", FK_NUMBER}, {"z", FK_NUMBER},
};
FIELD_TABLE(PARKING_GOAL_FIELDS) {
    {"enabled", FK_BOOL}, {"heading", FK_NUMBER}, {"length", FK_NUMBER},
    {"width", FK_NUMBER}, {"x", FK_NUMBER}, {"y", FK_NUMBER},
    {"z", FK_NUMBER},
};
FIELD_TABLE(PARK_OUT_FIELDS) {
    {"corridor_width", FK_NUMBER}, {"enabled", FK_BOOL},
    {"exit_heading", FK_NUMBER}, {"exit_x", FK_NUMBER},
    {"exit_y", FK_NUMBER}, {"exit_z", FK_NUMBER},
    {"slot_heading", FK_NUMBER}, {"slot_x", FK_NUMBER},
    {"slot_y", FK_NUMBER}, {"slot_z", FK_NUMBER},
};
FIELD_TABLE(ODD_FIELDS) {
    {"degraded_visibility_m", FK_NUMBER},
    {"visibility_drop_at_s", FK_NUMBER},
};
FIELD_TABLE(ODD_TAGS_FIELDS) {
    {"interaction", FK_ARRAY}, {"oracles", FK_ARRAY},
    {"road_topology", FK_STRING}, {"weather", FK_STRING},
};
FIELD_TABLE(DRIVER_FIELDS) {
    {"attention", FK_BOOL}, {"takeover_latency_s", FK_NUMBER},
    {"will_takeover", FK_BOOL},
};
FIELD_TABLE(WORLD_GEN_FIELDS) {
    {"custom_props", FK_ARRAY}, {"edge_overrides", FK_ARRAY},
    {"exclude_zones", FK_ARRAY}, {"preset", FK_STRING},
    {"seed", FK_NUMBER},
    {"auto_poles", FK_BOOL}, {"auto_trees", FK_BOOL},
    {"auto_barriers", FK_BOOL}, {"auto_piers", FK_BOOL},
    {"auto_signs", FK_BOOL}, {"auto_furniture", FK_BOOL},
    {"auto_buildings", FK_BOOL},
    {"pole_spacing_m", FK_NUMBER}, {"tree_spacing_m", FK_NUMBER},
    {"barrier_spacing_m", FK_NUMBER}, {"pier_spacing_m", FK_NUMBER},
    {"building_spacing_m", FK_NUMBER}, {"building_setback_m", FK_NUMBER},
    {"biome", FK_OBJECT},
};
FIELD_TABLE(CUSTOM_PROP_FIELDS) {
    {"auto_z", FK_BOOL}, {"collider", FK_BOOL}, {"d", FK_NUMBER},
    {"height", FK_NUMBER}, {"id", FK_STRING}, {"kind", FK_STRING},
    {"label", FK_STRING}, {"length", FK_NUMBER},
    {"placement", FK_STRING}, {"road", FK_STRING}, {"s", FK_NUMBER},
    {"width", FK_NUMBER}, {"x", FK_NUMBER}, {"y", FK_NUMBER},
};
FIELD_TABLE(EDGE_OVERRIDE_FIELDS) {
    {"edge", FK_STRING}, {"speed_limit_kph", FK_NUMBER},
    {"trees", FK_BOOL}, {"poles", FK_BOOL}, {"signs", FK_BOOL},
    {"furniture", FK_BOOL}, {"barrier_inset", FK_OBJECT},
};
FIELD_TABLE(EXCLUDE_ZONE_FIELDS) {
    {"kinds", FK_ARRAY}, {"radius", FK_NUMBER}, {"x", FK_NUMBER},
    {"y", FK_NUMBER},
};
FIELD_TABLE(BASELINE_TOLERANCE_FIELDS) {
    {"avg_speed_mps", FK_OBJECT}, {"green_phase_max_stop_s", FK_OBJECT},
    {"lane_change_count", FK_OBJECT}, {"max_lane_error_m", FK_OBJECT},
    {"min_road_margin_m", FK_OBJECT}, {"stagnation_duration_s", FK_OBJECT},
    {"steer_flip_rate_hz", FK_OBJECT}, {"steer_rate_rms_per_s", FK_OBJECT},
    {"x_delta_m", FK_OBJECT}, {"yaw_rate_rms_radps", FK_OBJECT},
};
FIELD_TABLE(ROAD_FIELDS) {
    {"curve_start_x", FK_NUMBER}, {"curve_length_m", FK_NUMBER},
    {"curve_offset_m", FK_NUMBER},
};
FIELD_TABLE(SCENARIO_SCRIPT_FIELDS) {
    {"actor_overrides", FK_ARRAY}, {"baseline_tolerances", FK_OBJECT},
    {"duration_s", FK_NUMBER}, {"enabled", FK_BOOL}, {"file", FK_STRING},
    {"label", FK_STRING}, {"max_lane_offset_m", FK_NUMBER},
    {"name", FK_STRING}, {"trigger", FK_OBJECT},
};
FIELD_TABLE(SCRIPT_TRIGGER_FIELDS) {
    {"type", FK_STRING}, {"value", FK_NUMBER},
};
FIELD_TABLE(ACTOR_OVERRIDE_FIELDS) {
    {"ai_state", FK_STRING}, {"id", FK_NUMBER},
    {"target_offset", FK_NUMBER}, {"target_vx", FK_NUMBER},
    {"vx", FK_NUMBER}, {"vy", FK_NUMBER},
};
FIELD_TABLE(CROSS_ROAD_FIELDS) {
    {"at_s", FK_NUMBER}, {"direction", FK_NUMBER},
    {"lane_width", FK_NUMBER}, {"lanes", FK_NUMBER},
    {"length_m", FK_NUMBER}, {"name", FK_STRING},
    {"speed_limit", FK_NUMBER},
};

/* 大小写不敏感编辑距离（上限 2 提前退出）：MAP_FILE 与 map_file
 * 距离 0，按拼写错误失败，不再只 degraded。 */
static int edit_distance_le2(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 48 || lb > 48) return 99;
    int prev[49], cur[49];
    for (size_t j = 0; j <= lb; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        cur[0] = (int)i;
        int row_min = cur[0];
        for (size_t j = 1; j <= lb; j++) {
            int cost = (tolower((unsigned char)a[i - 1]) ==
                        tolower((unsigned char)b[j - 1])) ? 0 : 1;
            int v = prev[j] + 1;
            if (cur[j - 1] + 1 < v) v = cur[j - 1] + 1;
            if (prev[j - 1] + cost < v) v = prev[j - 1] + cost;
            cur[j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > 2) return 99;
        memcpy(prev, cur, (lb + 1) * sizeof(int));
    }
    return prev[lb];
}


/* 已知字段名作前缀的延长键（map_filexxxx…）：编辑距离超上限/超 2 都
 * 抓不住，长下划线键曾借此静默放行零警告（R4 可靠性席亲跑）。
 * 已知名前缀延长一律按拼写绕过；短名（<4）不做前缀判定防误伤。 */
static const char* known_prefix_of(const char* key, const FieldSpec* specs,
                                   size_t n_specs) {
    size_t klen = strlen(key);
    for (size_t i = 0; i < n_specs; i++) {
        size_t nlen = strlen(specs[i].name);
        if (nlen < 4 || klen <= nlen) continue;
        size_t j = 0;
        while (j < nlen &&
               tolower((unsigned char)key[j]) ==
                   tolower((unsigned char)specs[i].name[j]))
            j++;
        if (j == nlen) return specs[i].name;
    }
    return NULL;
}

static bool field_kind_ok(FieldKind kind, const cJSON* v) {
    switch (kind) {
        case FK_ARRAY:  return cJSON_IsArray(v);
        case FK_OBJECT: return cJSON_IsObject(v);
        case FK_STRING: return cJSON_IsString(v);
        case FK_NUMBER: return cJSON_IsNumber(v) && isfinite(v->valuedouble);
        case FK_BOOL:   return cJSON_IsBool(v);
        case FK_BOOL_OR_NUMBER:
            return cJSON_IsBool(v) ||
                   (cJSON_IsNumber(v) && isfinite(v->valuedouble));
        case FK_NUMBER_OR_NULL:
            return cJSON_IsNull(v) ||
                   (cJSON_IsNumber(v) && isfinite(v->valuedouble));
        case FK_NUMBER_OR_STRING:
            return cJSON_IsString(v) ||
                   (cJSON_IsNumber(v) && isfinite(v->valuedouble));
    }
    return false;
}
static const char* field_kind_name(FieldKind kind) {
    switch (kind) {
        case FK_ARRAY: return "array";
        case FK_OBJECT: return "object";
        case FK_STRING: return "string";
        case FK_NUMBER: return "number";
        case FK_BOOL: return "bool";
        case FK_BOOL_OR_NUMBER: return "bool/number";
        case FK_NUMBER_OR_NULL: return "number/null";
        case FK_NUMBER_OR_STRING: return "number/string";
    }
    return "?";
}

#define FIELD_COUNT(t) (sizeof(t) / sizeof((t)[0]))

/* 通用字段校验：path 为点名路径（""=顶层，"ego"、"actors[3]" 等）。
 * @return 0=通过（未知良性字段记 warn）；-1=拼写近似/类型错误。 */
static int check_fields(cJSON* obj, const char* path,
                        const FieldSpec* specs, size_t n_specs,
                        bool strict_types, LoadDiag* diag) {
    int rc = 0;
    cJSON* item = NULL;
    cJSON_ArrayForEach(item, obj) {
        const char* key = item->string;
        if (!key) continue;
        char full[160];
        snprintf(full, sizeof(full), "%s%s%s", path, path[0] ? "." : "", key);
        if (key[0] == '_') {
            /* 注释键放行前先剥下划线查近似：_map_file 是拼写绕过，
             * 不是注释。_comment / _min_avg_speed_note 等不近似，放行。 */
            const char* stripped = key;
            while (*stripped == '_') stripped++;
            const char* near_name = NULL;
            for (size_t i = 0; i < n_specs; i++) {
                if (edit_distance_le2(stripped, specs[i].name) <= 2) {
                    near_name = specs[i].name;
                    break;
                }
            }
            if (!near_name) near_name = known_prefix_of(stripped, specs, n_specs);
            if (near_name) {
                diag_fail(diag, "field '%s' looks like a misspelling of "
                          "'%s%s%s'", full, path, path[0] ? "." : "", near_name);
                rc = -1;
            }
            continue;
        }
        const FieldSpec* known = NULL;
        for (size_t i = 0; i < n_specs; i++) {
            if (strcmp(key, specs[i].name) == 0) { known = &specs[i]; break; }
        }
        if (known) {
            /* edge.id / edge.lanes 形态多变（数值/字符串/数组），
             * 精确形态由 validate_embedded_network 把关，这里不查类型。 */
            bool skip_type = (specs == EDGE_FIELDS &&
                              (strcmp(key, "id") == 0 ||
                               strcmp(key, "lanes") == 0));
            if (!skip_type && !field_kind_ok(known->kind, item)) {
                if (strict_types) {
                    diag_fail(diag, "field '%s' must be a JSON %s", full,
                              field_kind_name(known->kind));
                    rc = -1;
                } else {
                    /* traffic_density 既有契约：类型错静默 fallback 默认，
                     * 不阻塞加载（traffic_density_scenario_tests 钉住）。
                     * 改为 degraded 可见，但仍不阻塞；拼写近似仍失败。 */
                    diag_warn(diag, "field '%s' must be a JSON %s, "
                              "ignored (fallback default)", full,
                              field_kind_name(known->kind));
                }
            }
            continue;
        }
        const char* near_name = NULL;
        for (size_t i = 0; i < n_specs; i++) {
            if (edit_distance_le2(key, specs[i].name) <= 2) {
                near_name = specs[i].name;
                break;
            }
        }
        if (!near_name) near_name = known_prefix_of(key, specs, n_specs);
        if (near_name) {
            diag_fail(diag, "unknown field '%s' looks like a misspelling of "
                      "'%s%s%s'", full, path, path[0] ? "." : "", near_name);
            rc = -1;
        } else {
            diag_warn(diag, "unknown field '%s' ignored", full);
        }
    }
    return rc;
}

static int check_array_items(cJSON* root, const char* field,
                             const FieldSpec* specs, size_t n_specs,
                             bool strict_types, LoadDiag* diag) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, field);
    if (!cJSON_IsArray(arr)) return 0;
    int rc = 0;
    int idx = 0;
    cJSON* item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (cJSON_IsObject(item)) {
            char path[64];
            snprintf(path, sizeof(path), "%s[%d]", field, idx);
            if (check_fields(item, path, specs, n_specs, strict_types, diag) != 0) rc = -1;
        }
        idx++;
    }
    return rc;
}

/* 子对象字段校验：container.field 是对象才查（缺失/非对象由上层
 * 类型表管），path_prefix 只用于点名路径。 */
static int check_sub_object(cJSON* container, const char* path_prefix,
                            const char* field, const FieldSpec* specs,
                            size_t n_specs, bool strict_types,
                            LoadDiag* diag) {
    if (!cJSON_IsObject(container)) return 0;
    cJSON* obj = cJSON_GetObjectItemCaseSensitive(container, field);
    if (!cJSON_IsObject(obj)) return 0;
    char path[96];
    snprintf(path, sizeof(path), "%s.%s", path_prefix, field);
    return check_fields(obj, path, specs, n_specs, strict_types, diag);
}

/* @return 0=通过；-1=拼写近似/类型错误（顶层或嵌套）。 */
static int check_top_level_fields(cJSON* root, LoadDiag* diag) {
    int rc = check_fields(root, "", KNOWN_FIELDS, FIELD_COUNT(KNOWN_FIELDS),
                          true, diag);
    const struct { const char* field; const FieldSpec* specs; size_t n;
                   bool strict_types; }
    nested[] = {
        {"ego", EGO_FIELDS, FIELD_COUNT(EGO_FIELDS), true},
        {"pass_criteria", PASS_CRITERIA_FIELDS,
         FIELD_COUNT(PASS_CRITERIA_FIELDS), true},
        {"traffic_density", TRAFFIC_DENSITY_FIELDS,
         FIELD_COUNT(TRAFFIC_DENSITY_FIELDS), false},
        {"road_network", ROAD_NETWORK_FIELDS,
         FIELD_COUNT(ROAD_NETWORK_FIELDS), true},
        {"choreography", CHOREOGRAPHY_FIELDS,
         FIELD_COUNT(CHOREOGRAPHY_FIELDS), true},
        {"parking_goal", PARKING_GOAL_FIELDS,
         FIELD_COUNT(PARKING_GOAL_FIELDS), true},
        {"park_out", PARK_OUT_FIELDS, FIELD_COUNT(PARK_OUT_FIELDS), true},
        {"odd", ODD_FIELDS, FIELD_COUNT(ODD_FIELDS), true},
        {"odd_tags", ODD_TAGS_FIELDS, FIELD_COUNT(ODD_TAGS_FIELDS), true},
        {"driver", DRIVER_FIELDS, FIELD_COUNT(DRIVER_FIELDS), true},
        {"world_gen", WORLD_GEN_FIELDS, FIELD_COUNT(WORLD_GEN_FIELDS), true},
        {"baseline_tolerances", BASELINE_TOLERANCE_FIELDS,
         FIELD_COUNT(BASELINE_TOLERANCE_FIELDS), true},
        {"road", ROAD_FIELDS, FIELD_COUNT(ROAD_FIELDS), true},
    };
    for (size_t i = 0; i < FIELD_COUNT(nested); i++) {
        cJSON* obj = cJSON_GetObjectItemCaseSensitive(root, nested[i].field);
        if (cJSON_IsObject(obj) &&
            check_fields(obj, nested[i].field, nested[i].specs, nested[i].n,
                         nested[i].strict_types, diag) != 0)
            rc = -1;
    }
    /* 判定面子对象内层（R4）：阈值拼写不再静默默认。 */
    cJSON* pc = cJSON_GetObjectItemCaseSensitive(root, "pass_criteria");
    if (check_sub_object(pc, "pass_criteria", "parking_goal_expect",
                         PARKING_GOAL_EXPECT_FIELDS,
                         FIELD_COUNT(PARKING_GOAL_EXPECT_FIELDS), true,
                         diag) != 0)
        rc = -1;
    if (check_sub_object(pc, "pass_criteria", "l3_expect",
                         L3_EXPECT_FIELDS, FIELD_COUNT(L3_EXPECT_FIELDS),
                         true, diag) != 0)
        rc = -1;
    if (check_sub_object(pc, "pass_criteria", "roundabout_yield",
                         ROUNDABOUT_YIELD_FIELDS,
                         FIELD_COUNT(ROUNDABOUT_YIELD_FIELDS), true,
                         diag) != 0)
        rc = -1;
    const struct { const char* field; const FieldSpec* specs; size_t n; }
    arrays[] = {
        {"actors", ACTOR_FIELDS, FIELD_COUNT(ACTOR_FIELDS)},
        {"route", ROUTE_FIELDS, FIELD_COUNT(ROUTE_FIELDS)},
        {"traffic_lights", TRAFFIC_LIGHT_FIELDS,
         FIELD_COUNT(TRAFFIC_LIGHT_FIELDS)},
        {"etc_gates", ETC_GATE_FIELDS, FIELD_COUNT(ETC_GATE_FIELDS)},
        {"stop_lines", STOP_LINE_FIELDS, FIELD_COUNT(STOP_LINE_FIELDS)},
        {"construction_zones", CONSTRUCTION_ZONE_FIELDS,
         FIELD_COUNT(CONSTRUCTION_ZONE_FIELDS)},
        {"friction_zones", FRICTION_ZONE_FIELDS,
         FIELD_COUNT(FRICTION_ZONE_FIELDS)},
        {"parking_slots", PARKING_SLOT_FIELDS,
         FIELD_COUNT(PARKING_SLOT_FIELDS)},
        {"scenarios", SCENARIO_SCRIPT_FIELDS,
         FIELD_COUNT(SCENARIO_SCRIPT_FIELDS)},
    };
    for (size_t i = 0; i < FIELD_COUNT(arrays); i++) {
        if (check_array_items(root, arrays[i].field, arrays[i].specs,
                              arrays[i].n, true, diag) != 0)
            rc = -1;
    }
    /* traffic_density 窗条目：与父对象同契约，类型错 degraded 不阻塞，
     * 拼写近似仍失败。 */
    cJSON* td = cJSON_GetObjectItemCaseSensitive(root, "traffic_density");
    if (cJSON_IsObject(td)) {
        if (check_array_items(td, "time_windows", DENSITY_WINDOW_FIELDS,
                              FIELD_COUNT(DENSITY_WINDOW_FIELDS), false,
                              diag) != 0)
            rc = -1;
        if (check_array_items(td, "zones", DENSITY_WINDOW_FIELDS,
                              FIELD_COUNT(DENSITY_WINDOW_FIELDS), false,
                              diag) != 0)
            rc = -1;
    }
    cJSON* choreo = cJSON_GetObjectItemCaseSensitive(root, "choreography");
    if (cJSON_IsObject(choreo) &&
        check_array_items(choreo, "beats", BEAT_FIELDS,
                          FIELD_COUNT(BEAT_FIELDS), true, diag) != 0)
        rc = -1;
    /* world_gen 两处挂载同口径：顶层（world_engine/monitor 读）
     * 与 road_network 内（flowboard WorldCompiler 读）。 */
    cJSON* jrn_wg = cJSON_GetObjectItemCaseSensitive(root, "road_network");
    cJSON* wg_locs[2] = {
        cJSON_GetObjectItemCaseSensitive(root, "world_gen"),
        cJSON_IsObject(jrn_wg)
            ? cJSON_GetObjectItemCaseSensitive(jrn_wg, "world_gen")
            : NULL,
    };
    if (check_sub_object(jrn_wg, "road_network", "world_gen",
                         WORLD_GEN_FIELDS, FIELD_COUNT(WORLD_GEN_FIELDS),
                         true, diag) != 0)
        rc = -1;
    for (int wi = 0; wi < 2; wi++) {
        cJSON* wg = wg_locs[wi];
        if (!cJSON_IsObject(wg)) continue;
        if (check_array_items(wg, "custom_props", CUSTOM_PROP_FIELDS,
                              FIELD_COUNT(CUSTOM_PROP_FIELDS), true,
                              diag) != 0)
            rc = -1;
        if (check_array_items(wg, "edge_overrides", EDGE_OVERRIDE_FIELDS,
                              FIELD_COUNT(EDGE_OVERRIDE_FIELDS), true,
                              diag) != 0)
            rc = -1;
        if (check_array_items(wg, "exclude_zones", EXCLUDE_ZONE_FIELDS,
                              FIELD_COUNT(EXCLUDE_ZONE_FIELDS), true,
                              diag) != 0)
            rc = -1;
    }
    /* scenarios[] 脚本内层：trigger / actor_overrides[] / 基线表。 */
    cJSON* scripts = cJSON_GetObjectItemCaseSensitive(root, "scenarios");
    if (cJSON_IsArray(scripts)) {
        int idx = 0;
        cJSON* js = NULL;
        cJSON_ArrayForEach(js, scripts) {
            if (cJSON_IsObject(js)) {
                char parent[48];
                snprintf(parent, sizeof(parent), "scenarios[%d]", idx);
                if (check_sub_object(js, parent, "trigger",
                                     SCRIPT_TRIGGER_FIELDS,
                                     FIELD_COUNT(SCRIPT_TRIGGER_FIELDS),
                                     true, diag) != 0)
                    rc = -1;
                if (check_sub_object(js, parent, "baseline_tolerances",
                                     BASELINE_TOLERANCE_FIELDS,
                                     FIELD_COUNT(BASELINE_TOLERANCE_FIELDS),
                                     true, diag) != 0)
                    rc = -1;
                if (check_array_items(js, "actor_overrides",
                                      ACTOR_OVERRIDE_FIELDS,
                                      FIELD_COUNT(ACTOR_OVERRIDE_FIELDS),
                                      true, diag) != 0)
                    rc = -1;
            }
            idx++;
        }
    }
    cJSON* jrn = cJSON_GetObjectItemCaseSensitive(root, "road_network");
    if (cJSON_IsObject(jrn)) {
        if (check_array_items(jrn, "edges", EDGE_FIELDS,
                              FIELD_COUNT(EDGE_FIELDS), true, diag) != 0)
            rc = -1;
        if (check_array_items(jrn, "cross_roads", CROSS_ROAD_FIELDS,
                              FIELD_COUNT(CROSS_ROAD_FIELDS), true,
                              diag) != 0)
            rc = -1;
        /* edges[].lane_taper 内层 {from,to,side} 拼写同门。 */
        cJSON* jedges_chk = cJSON_GetObjectItemCaseSensitive(jrn, "edges");
        if (cJSON_IsArray(jedges_chk)) {
            int ei = 0;
            cJSON* je = NULL;
            cJSON_ArrayForEach(je, jedges_chk) {
                char parent[48];
                snprintf(parent, sizeof(parent),
                         "road_network.edges[%d]", ei++);
                if (check_sub_object(je, parent, "lane_taper",
                                     LANE_TAPER_FIELDS,
                                     FIELD_COUNT(LANE_TAPER_FIELDS),
                                     true, diag) != 0)
                    rc = -1;
            }
        }
    }
    return rc;
}

static bool scenario_load_lenient(void) {
    const char* v = getenv("FLOW_SCENARIO_LOAD_LENIENT");
    return v && strcmp(v, "1") == 0;
}

ScenarioConfig* scenario_load(const char* path) {
    if (!path) return NULL;

    size_t content_len = 0;
    char* content = read_file(path, &content_len);
    if (!content) {
        LOG_ERROR("scenario", "cannot open '%s'", path);
        return NULL;
    }

    LoadDiag parse_diag = {{0}, {0}, 0};
    cJSON* root = parse_json_strict(content, content_len, "scenario", path,
                                    64, &parse_diag);
    free(content);
    if (!root) return NULL;
    if (!cJSON_IsObject(root)) {
        LOG_ERROR("scenario", "load failed: '%s' root is not a JSON object", path);
        cJSON_Delete(root);
        return NULL;
    }
    /* duration_s 声明了就必须是有限非负数，畸形值不许静默变默认。 */
    cJSON* jdur_chk = cJSON_GetObjectItemCaseSensitive(root, "duration_s");
    if (jdur_chk && (!cJSON_IsNumber(jdur_chk) ||
                     !isfinite(jdur_chk->valuedouble) ||
                     jdur_chk->valuedouble < 0.0)) {
        LOG_ERROR("scenario", "load failed: '%s' duration_s is not a finite "
                  "non-negative number", path);
        cJSON_Delete(root);
        return NULL;
    }

    LoadDiag diag = {{0}, {0}, 0};
    int fields_rc = check_top_level_fields(root, &diag);
    int resolve_rc = resolve_map_reference(root, path, &diag);
    if ((fields_rc != 0 || resolve_rc != 0) && !scenario_load_lenient()) {
        /* 严格默认：声明的 map/route 解析失败 = 加载失败。
         * 存量扫描（2026-12-18）：suite 启用 35 场景 + 全部 51 场景
         * 文件在严格口径下 100% 通过，故默认严格不误伤存量。 */
        cJSON_Delete(root);
        return NULL;
    }

    ScenarioConfig* sc = (ScenarioConfig*)calloc(1, sizeof(ScenarioConfig));
    if (!sc) { cJSON_Delete(root); return NULL; }
    sc->enable_uturn = 1;  /* 默认保留既有路端掉头行为 */
    if (fields_rc != 0 || resolve_rc != 0) {
        degrade_note(sc, "%s", diag.reason[0] ? diag.reason
                                               : "map/route resolution failed");
        LOG_WARN("scenario", "DEGRADED load of '%s' (FLOW_SCENARIO_LOAD_LENIENT=1): %s",
                 path, sc->load_degraded_reason);
    }
    if (diag.warn[0]) degrade_note(sc, "%s", diag.warn);
    sc->load_truncated_items += diag.dropped;

    /* 保留解析后的 road_network JSON（含 lanes[].successors），供 flowsim
     * 初始化阶段 router_build_from_map_json 建全局车道图。scenario_free 释放。 */
    cJSON* jrn_keep = cJSON_GetObjectItemCaseSensitive(root, "road_network");
    if (cJSON_IsObject(jrn_keep)) sc->road_network_json = cJSON_PrintUnformatted(jrn_keep);

    /* name：marker 以空白分隔绑定 scenario=<name>，含空白/控制字符或超长
     * 会让绑定不可解析或截断后与声明不一致（⑩ R3）。声明了就必须可绑定，
     * 不静默截断/忽略。 */
    cJSON* jname = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (jname) {
        bool name_ok = cJSON_IsString(jname) && jname->valuestring &&
                       jname->valuestring[0] &&
                       strlen(jname->valuestring) < sizeof(sc->name);
        if (name_ok) {
            for (const unsigned char* q =
                     (const unsigned char*)jname->valuestring; *q; ++q) {
                if (*q <= ' ' || *q == 0x7f) { name_ok = false; break; }
            }
        }
        if (!name_ok) {
            LOG_ERROR("scenario", "invalid scenario name in '%s' "
                      "(must be a non-empty string without whitespace, < %zu chars)",
                      path, sizeof(sc->name));
            scenario_free(sc);
            cJSON_Delete(root);
            return NULL;
        }
        strncpy(sc->name, jname->valuestring, sizeof(sc->name) - 1);
    }

    /* description */
    cJSON* jdesc = cJSON_GetObjectItemCaseSensitive(root, "description");
    if (cJSON_IsString(jdesc) && jdesc->valuestring)
        strncpy(sc->description, jdesc->valuestring, sizeof(sc->description) - 1);

    /* random_seed: Wave5 union. Valid explicit seed (incl. 0) sets
     * random_seed_declared (10 R3 determinism: declared != absent);
     * out-of-range/fractional degrades visibly + default 42 and is
     * NOT declared (09 R8: never cast UB, never clean; actual seed
     * is then params/42, named in load_degraded_reason). */
    cJSON* jseed = cJSON_GetObjectItemCaseSensitive(root, "random_seed");
    sc->random_seed = 42u;
    sc->random_seed_declared = false;
    if (jseed) {
        long long seed_v = 0;
        if (json_int_value(jseed, 0, 4294967295LL, &seed_v)) {
            sc->random_seed = (uint32_t)seed_v;
            sc->random_seed_declared = true;
        } else {
            degrade_note(sc, "random_seed out of integer range "
                         "[0,4294967295], defaulted to 42");
        }
    }

    /* duration_s + ego：声明数值量程门（⑩ R4）。在场字段必须有限合量程，
     * ego.init_speed=1e308 不再照常进物理、marker 正常。 */
    if (!json_opt_num(root, "duration_s", 0.0, 86400.0, &sc->duration_s)) {
        LOG_ERROR("scenario", "invalid duration_s in '%s' "
                  "(must be a finite number in [0, 86400])", path);
        scenario_free(sc); cJSON_Delete(root); return NULL;
    }
    cJSON* jego = cJSON_GetObjectItemCaseSensitive(root, "ego");
    if (jego && !cJSON_IsObject(jego)) {
        LOG_ERROR("scenario", "ego in '%s' is not an object", path);
        scenario_free(sc); cJSON_Delete(root); return NULL;
    }
    if (cJSON_IsObject(jego)) {
        bool ego_ok =
            json_opt_num(jego, "x", -1e6, 1e6, &sc->ego.x) &&
            json_opt_num(jego, "y", -1e6, 1e6, &sc->ego.y) &&
            json_opt_num(jego, "heading", -100.0, 100.0, &sc->ego.heading) &&
            json_opt_num(jego, "init_speed", 0.0, 55.0, &sc->ego.init_speed) &&
            json_opt_num(jego, "target_speed", 0.0, 55.0, &sc->ego.target_speed) &&
            /* 车辆参数：0=未配置由下游用默认值 */
            json_opt_num(jego, "wheelbase", 0.0, 10.0, &sc->ego.wheelbase) &&
            json_opt_num(jego, "length", 0.0, 50.0, &sc->ego.length) &&
            json_opt_num(jego, "width", 0.0, 50.0, &sc->ego.width) &&
            json_opt_num(jego, "max_steer", 0.0, 2.0, &sc->ego.max_steer);
        cJSON* jz = cJSON_GetObjectItemCaseSensitive(jego, "z");
        if (ego_ok && jz) {
            ego_ok = json_num_in_range(jz, -20000.0, 20000.0, &sc->ego.z);
            if (ego_ok) sc->ego.has_z = true;
        }
        if (!ego_ok) {
            LOG_ERROR("scenario", "ego numeric field out of range in '%s' "
                      "(speed [0,55], heading [-100,100], coords finite)", path);
            scenario_free(sc); cJSON_Delete(root); return NULL;
        }
    }

    /* actors */
    cJSON* jactors = cJSON_GetObjectItemCaseSensitive(root, "actors");
    if (cJSON_IsArray(jactors)) {
        int n = cJSON_GetArraySize(jactors);
        if (n > SCENARIO_MAX_ACTORS) {
            /* 静默截断曾让 straight_road.json 的第 42 个 actor（唯一的行人）
             * 直接消失：actors=32 被打进日志但没人会注意到 42→32 丢了什么，
             * 于是行人在整条链路上不存在 —— VRU 真值恒 0、识别率分母为 0、
             * 报告打印"感知 100%"，safety_control 的行人让行逻辑一次都没跑过。
             * 截断必须出声，且要说明丢了几个。 */
            LOG_WARN("scenario", "actors truncated: %d in JSON > SCENARIO_MAX_ACTORS=%d "
                     "(%d actor(s) DROPPED — raise SCENARIO_MAX_ACTORS if they matter)",
                     n, SCENARIO_MAX_ACTORS, n - SCENARIO_MAX_ACTORS);
            sc->load_truncated_items += n - SCENARIO_MAX_ACTORS;
            degrade_note(sc, "actors truncated (%d > %d)", n,
                         SCENARIO_MAX_ACTORS);
            n = SCENARIO_MAX_ACTORS;
        }
        /* R9 both seats G1/G2: position-index defaults still
         * collided with explicit ids ([{id:1},{no id}] -> 1,1
         * clean). Pre-scan explicit valid ids; a missing/invalid/
         * duplicate id gets the position index when free, else the
         * smallest unused non-negative id. Explicit duplicates
         * degrade visibly and the later actor is reassigned --
         * actor id is identity (overrides/choreography target it),
         * two actors sharing one is a fork, not a default. */
        int explicit_ids[SCENARIO_MAX_ACTORS];
        int n_explicit = 0;
        for (int i = 0; i < n; i++) {
            cJSON* ja = cJSON_GetArrayItem(jactors, i);
            if (!cJSON_IsObject(ja)) continue;
            long long v = 0;
            if (json_int_value(cJSON_GetObjectItemCaseSensitive(ja, "id"),
                               0, SCENARIO_ACTOR_ID_MAX, &v))
                explicit_ids[n_explicit++] = (int)v;
        }
        int used_ids[SCENARIO_MAX_ACTORS];
        int n_used = 0;
        int aw = 0, askipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* ja = cJSON_GetArrayItem(jactors, i);
            if (!cJSON_IsObject(ja)) { askipped++; continue; }
            ScenarioActor* a = &sc->actors[aw++];
            a->segment_id = -1;  /* 默认旧格式：无 segment，用 x/y */
            /* ⑩ R4: actor 身份/数值量程门。id 必填整数 [0,1000000]——
             * 负 id 与 traffic_density 补给命名空间相撞、巨 id 强转 UB；
             * 非对象条目不再计数冒充声明 actor。 */
            /* Wave5: id identity via alloc/degraded above; numeric
             * physics fields refuse (10). Non-object already skipped. */
            bool actor_ok =
                json_opt_int(ja, "segment_id", -1, SCENARIO_ACTOR_ID_MAX,
                             &a->segment_id) &&
                json_opt_num(ja, "x", -1e6, 1e6, &a->x) &&
                json_opt_num(ja, "y", -1e6, 1e6, &a->y) &&
                json_opt_num(ja, "heading", -100.0, 100.0, &a->heading) &&
                json_opt_num(ja, "vx", -55.0, 55.0, &a->vx) &&
                json_opt_num(ja, "vy", -55.0, 55.0, &a->vy) &&
                json_opt_num(ja, "len", 0.0, 50.0, &a->len) &&
                json_opt_num(ja, "wid", 0.0, 50.0, &a->wid) &&
                json_opt_num(ja, "s", -1e6, 1e6, &a->s) &&
                json_opt_num(ja, "l", -100.0, 100.0, &a->l);
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(ja, "id");
            long long id_v = 0;
            bool id_explicit = json_int_value(j, 0, SCENARIO_ACTOR_ID_MAX, &id_v);
            bool id_dup = false;
            if (id_explicit)
                for (int k = 0; k < n_used; k++)
                    if (used_ids[k] == (int)id_v) id_dup = true;
            if (id_explicit && !id_dup) {
                a->id = (int)id_v;
            } else {
                int cand = aw - 1;
                for (;;) {
                    bool taken = false;
                    for (int k = 0; k < n_explicit; k++)
                        if (explicit_ids[k] == cand) taken = true;
                    for (int k = 0; k < n_used; k++)
                        if (used_ids[k] == cand) taken = true;
                    if (!taken) break;
                    /* position first, then scan 0,1,2,... (position
                     * 0 taken must advance to 1, not retry 0). */
                    cand = (cand == aw - 1 && aw - 1 != 0) ? 0 : cand + 1;
                    if (cand == aw - 1) cand++;
                }
                if (id_dup) {
                    degrade_note(sc, "actors[].id %lld duplicated, "
                                 "reassigned to %d", id_v, cand);
                    a->id = cand;
                } else {
                    /* Missing -> cand silently (position when free);
                     * invalid -> json_int_or degrades naming cand. */
                    a->id = json_int_or(sc, j, cand, 0, SCENARIO_ACTOR_ID_MAX,
                                        "actors[].id");
                }
            }
            used_ids[n_used++] = a->id;
            j = cJSON_GetObjectItemCaseSensitive(ja, "z");
            if (actor_ok && j) {
                actor_ok = json_num_in_range(j, -20000.0, 20000.0, &a->z);
                if (actor_ok) a->has_z = true;
            }
            if (actor_ok && cJSON_GetObjectItemCaseSensitive(ja, "heading"))
                a->has_heading = true;
            j = cJSON_GetObjectItemCaseSensitive(ja, "height");
            if (!j) j = cJSON_GetObjectItemCaseSensitive(ja, "hgt");
            if (actor_ok && j)
                actor_ok = json_num_in_range(j, 0.0, 50.0, &a->height);
            if (!actor_ok) {
                LOG_ERROR("scenario", "actor[%d] invalid in '%s' (coords/speeds "
                          "must be finite in range; id cap %d)",
                          i, path, SCENARIO_ACTOR_ID_MAX);
                scenario_free(sc); cJSON_Delete(root); return NULL;
            }
            j = cJSON_GetObjectItemCaseSensitive(ja, "type");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(a->type, j->valuestring, sizeof(a->type) - 1);
            j = cJSON_GetObjectItemCaseSensitive(ja, "parked_fixed");
            if (cJSON_IsBool(j)) a->parked_fixed = cJSON_IsTrue(j);
        }
        sc->actor_count = aw;
        note_skipped(sc, "actors", askipped);
    }

    /* pass_criteria。⑩ R5: 数值残面量程门——max_duration_s=1e308
     * 旧口径照收且直接 defeats fault 窗口门（run_s 巨值使远期 fault
     * 放行）；在场字段必须有限合量程，类型错不再静默默认。存量
     * 52 场景实扫 max_duration 15..700、min_avg_speed 0.1..6、
     * min_distance 30..2800，帽留足余量。 */
    cJSON* jcrit = cJSON_GetObjectItemCaseSensitive(root, "pass_criteria");
    if (jcrit && !cJSON_IsObject(jcrit)) {
        LOG_ERROR("scenario", "pass_criteria is not an object in '%s' "
                  "— refusing", path);
        scenario_free(sc); cJSON_Delete(root); return NULL;
    }
    if (cJSON_IsObject(jcrit)) {
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(jcrit, "no_collision");
        /* default: no_collision=true; only override when explicitly set to false.
         * j may be NULL (field absent) or a non-bool type — both treated as default. */
        if (!j || !cJSON_IsBool(j)) sc->criteria.no_collision = true;
        else sc->criteria.no_collision = cJSON_IsTrue(j);

        if (!json_opt_num(jcrit, "max_duration_s", 0.0, 86400.0,
                          &sc->criteria.max_duration_s) ||
            (cJSON_GetObjectItemCaseSensitive(jcrit, "max_duration_s") &&
             sc->criteria.max_duration_s <= 0.0) ||
            !json_opt_num(jcrit, "min_avg_speed_mps", 0.0, 55.0,
                          &sc->criteria.min_avg_speed_mps) ||
            !json_opt_num(jcrit, "min_distance_m", 0.0, 1e6,
                          &sc->criteria.min_distance_m)) {
            LOG_ERROR("scenario", "pass_criteria numeric field out of "
                      "range in '%s' — refusing", path);
            scenario_free(sc); cJSON_Delete(root); return NULL;
        }
    } else {
        sc->criteria.no_collision = true;
    }

    /* L3-P2：传感器/链路失效注入规格（可选，缺省空 = 不注入） */
    sc->fault_injection[0] = '\0';
    {
        cJSON* jfi = cJSON_GetObjectItemCaseSensitive(root, "fault_injection");
        if (jfi) {
            /* ⑩ R3：声明了失效注入却非字符串/超长，旧口径静默忽略/截断 →
             * 传感器永不失效而场景照常 PASS。声明≠实际，拒绝加载。 */
            if (!cJSON_IsString(jfi) || !jfi->valuestring ||
                strlen(jfi->valuestring) >= sizeof(sc->fault_injection)) {
                LOG_ERROR("scenario", "invalid fault_injection in '%s' "
                          "(must be a string < %zu chars)", path,
                          sizeof(sc->fault_injection));
                scenario_free(sc);
                cJSON_Delete(root);
                return NULL;
            }
            strncpy(sc->fault_injection, jfi->valuestring,
                    sizeof(sc->fault_injection) - 1);
        }
    }

    /* npc_lane_change: NPC 启用 MOBIL 自主变道（默认 false，各守其道） */
    cJSON* jnpc_lc = cJSON_GetObjectItemCaseSensitive(root, "npc_lane_change");
    sc->npc_lane_change = cJSON_IsTrue(jnpc_lc);

    /* traffic_density (D3-1, L3 方向三)：可选自动 NPC 密度块
     * 缺省 / 缺字段 → 全零值，flowsim_auto_populate_traffic 视为 disabled
     * （与既有 hand-list 场景完全向后兼容）。
     * ⑩ R5: 在场字段量程门（旧口径 valueint 饱和：cars_per_km/
     * max_npcs/random_seed_offset=1e308 钳 INT_MAX 进 spawn、
     * jitter/npc_speed=1e308 原样进配置、pedestrian_ratio 静默钳制）。
     * 存量实扫 cars 0..50、max_npcs 0..26、jitter 0..8，帽留余量；
     * 与 evaluator 声明检查同口径（⑨ density 同族，合并对齐）。 */
    sc->traffic_density.cars_per_km          = 0;
    sc->traffic_density.spawn_jitter_m       = 2.0;
    sc->traffic_density.lane_spread          = 1;
    sc->traffic_density.max_npcs             = 50;
    sc->traffic_density.random_seed_offset   = 0;
    sc->traffic_density.npc_speed_mps        = 0.0;
    sc->traffic_density.pedestrian_ratio     = 0.0;
    sc->traffic_density.time_window_count    = 0;
    sc->npc_route_count                      = 0;
    {
        cJSON* jnr = cJSON_GetObjectItemCaseSensitive(root, "npc_routes");
        if (cJSON_IsArray(jnr)) {
            (void)cap_array(sc, "npc_routes", cJSON_GetArraySize(jnr),
                            SCENARIO_MAX_NPC_ROUTES);
            cJSON* it = NULL;
            int nrskipped = 0;
            cJSON_ArrayForEach(it, jnr) {
                if (sc->npc_route_count >= SCENARIO_MAX_NPC_ROUTES) break;
                if (!cJSON_IsString(it) || !it->valuestring) {
                    nrskipped++;
                    continue;
                }
                snprintf(sc->npc_route_ids[sc->npc_route_count++], 32, "%s",
                         it->valuestring);
            }
            note_skipped(sc, "npc_routes", nrskipped);
        }
    }
    sc->traffic_density.zone_count           = 0;
    cJSON* jtd = cJSON_GetObjectItemCaseSensitive(root, "traffic_density");
    if (jtd && !cJSON_IsObject(jtd)) {
        LOG_ERROR("scenario", "traffic_density is not an object in '%s' "
                  "— refusing", path);
        scenario_free(sc); cJSON_Delete(root); return NULL;
    }
    if (cJSON_IsObject(jtd)) {
        /* Wave5: lane_spread structural type refuse (10); numeric
         * values degrade visibly with intersection caps (09+10). */
        {
            cJSON* jls = cJSON_GetObjectItemCaseSensitive(jtd, "lane_spread");
            if (jls && !cJSON_IsBool(jls)) {
                LOG_ERROR("scenario", "traffic_density.lane_spread is not "
                          "a bool in '%s' — refusing", path);
                scenario_free(sc); cJSON_Delete(root); return NULL;
            }
        }
        /* R8 both seats G1/G2: density numerics read cJSON valueint
         * (saturating) or unbounded valuedouble -- 1e308 loaded
         * clean degraded=0 with cars=max_npcs=INT_MAX and
         * jitter/speed=1e308 in the config, fractions truncated
         * silently. Same contract as the other parse ints:
         * integer fields range-checked, out-of-range degrades
         * visibly and keeps the default; double fields capped.
         * Caps vs stock (19 density scenarios): cars_per_km <=50
         * -> 1000 (1m spacing), max_npcs <=26 -> 1000,
         * seed_offset 0..3 -> +-1000000, jitter <=8 -> 1000m,
         * npc_speed 3.0 -> 100m/s (speed_limit cap). max_npcs=0
         * is a stock value (disabled blocks) and is kept as 0. */
        cJSON* jv;
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "cars_per_km");
        if (jv) sc->traffic_density.cars_per_km = json_int_or(
            sc, jv, sc->traffic_density.cars_per_km, 0, 1000,
            "traffic_density.cars_per_km");
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "spawn_jitter_m");
        if (jv) {
            if (cJSON_IsNumber(jv) && isfinite(jv->valuedouble) &&
                jv->valuedouble >= 0.0 && jv->valuedouble <= 100.0)
                sc->traffic_density.spawn_jitter_m = jv->valuedouble;
            else
                degrade_note(sc, "traffic_density.spawn_jitter_m out "
                             "of range [0,100], defaulted");
        }
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "lane_spread");
        if (cJSON_IsBool(jv)) sc->traffic_density.lane_spread = cJSON_IsTrue(jv) ? 1 : 0;
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "max_npcs");
        if (jv) sc->traffic_density.max_npcs = json_int_or(
            sc, jv, sc->traffic_density.max_npcs, 0, 512,
            "traffic_density.max_npcs");
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "random_seed_offset");
        if (jv) sc->traffic_density.random_seed_offset = json_int_or(
            sc, jv, sc->traffic_density.random_seed_offset,
            0, 1000000, "traffic_density.random_seed_offset");
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "npc_speed_mps");
        if (jv) {
            if (cJSON_IsNumber(jv) && isfinite(jv->valuedouble) &&
                jv->valuedouble >= 0.0 && jv->valuedouble <= 55.0)
                sc->traffic_density.npc_speed_mps = jv->valuedouble;
            else
                degrade_note(sc, "traffic_density.npc_speed_mps out "
                             "of range [0,55], defaulted");
        }
        jv = cJSON_GetObjectItemCaseSensitive(jtd, "pedestrian_ratio");
        if (jv) {
            if (cJSON_IsNumber(jv) && isfinite(jv->valuedouble) &&
                jv->valuedouble >= 0.0 && jv->valuedouble <= 1.0)
                sc->traffic_density.pedestrian_ratio = jv->valuedouble;
            else
                degrade_note(sc, "traffic_density.pedestrian_ratio "
                             "out of range [0,1], defaulted");
        }
        /* D3-3：时段 / 区域密度窗（可选；非法窗 degraded 跳过，见上） */
        sc->traffic_density.time_window_count = parse_density_windows(
            sc, "traffic_density.time_windows",
            cJSON_GetObjectItemCaseSensitive(jtd, "time_windows"),
            sc->traffic_density.time_windows, SCENARIO_MAX_DENSITY_WINDOWS);
        sc->traffic_density.zone_count = parse_density_windows(
            sc, "traffic_density.zones",
            cJSON_GetObjectItemCaseSensitive(jtd, "zones"),
            sc->traffic_density.zones, SCENARIO_MAX_DENSITY_WINDOWS);
        if (sc->traffic_density.time_window_count < 0 ||
            sc->traffic_density.zone_count < 0) {
            LOG_ERROR("scenario", "traffic_density window parse failed "
                      "range in '%s' — refusing", path);
            scenario_free(sc); cJSON_Delete(root); return NULL;
        }
    }

    /* route（可选）：导航路线主动变道指令，按 trigger_x 触发，与障碍物无关。
     * NOA Phase 3.1: 新增 type 字段（lane_change/branch_select/merge）+
     * branch_id（branch_select 选路）。无 type 字段 = ROUTE_LANE_CHANGE，
     * 与既有场景文件完全向后兼容。 */
    cJSON* jroute = cJSON_GetObjectItemCaseSensitive(root, "route");
    if (cJSON_IsArray(jroute)) {
        int n = cJSON_GetArraySize(jroute);
        n = cap_array(sc, "route", n, SCENARIO_MAX_ROUTE_STEPS);
        int rw = 0, rskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jr = cJSON_GetArrayItem(jroute, i);
            if (!cJSON_IsObject(jr)) { rskipped++; continue; }
            ScenarioRouteStep* r = &sc->route[rw++];
            /* 默认 lane_change（向后兼容：无 type 字段的旧场景仍走原变道逻辑） */
            r->type = ROUTE_LANE_CHANGE;
            /* 未写 target_speed = 不改速度；显式 0 才是停车（auto_parking 等
             * 用 0 表示到位停车）。旧默认 0 会把「只变道不改速」的步骤误当停车。 */
            r->target_speed = -1.0;
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(jr, "trigger_x");
            if (cJSON_IsNumber(j)) r->trigger_x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jr, "trigger_y");
            if (cJSON_IsNumber(j)) {
                r->trigger_y = j->valuedouble;
                r->has_trigger_y = true;
            }
            j = cJSON_GetObjectItemCaseSensitive(jr, "target_lane");
            r->target_lane = json_int_or(sc, j, r->target_lane, -64, 64,
                                         "route[].target_lane");
            j = cJSON_GetObjectItemCaseSensitive(jr, "target_speed");
            if (j) {
                if (cJSON_IsNumber(j) && isfinite(j->valuedouble) &&
                    j->valuedouble >= -1.0 && j->valuedouble <= 55.0)
                    r->target_speed = j->valuedouble;
                else
                    degrade_note(sc, "route[].target_speed out of "
                                 "range [-1,55], defaulted");
            }
            j = cJSON_GetObjectItemCaseSensitive(jr, "branch_id");
            r->branch_id = json_int_or(sc, j, r->branch_id, -1,
                                       SCENARIO_ACTOR_ID_MAX,
                                       "route[].branch_id");
            /* type 字符串 → 枚举 */
            j = cJSON_GetObjectItemCaseSensitive(jr, "type");
            if (cJSON_IsString(j) && j->valuestring) {
                if (strcmp(j->valuestring, "branch_select") == 0)
                    r->type = ROUTE_BRANCH_SELECT;
                else if (strcmp(j->valuestring, "merge") == 0)
                    r->type = ROUTE_MERGE;
                else if (strcmp(j->valuestring, "u_turn") == 0)
                    r->type = ROUTE_U_TURN;
                else
                    r->type = ROUTE_LANE_CHANGE;
            }
            j = cJSON_GetObjectItemCaseSensitive(jr, "label");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(r->label, j->valuestring, sizeof(r->label) - 1);
        }
        sc->route_count = rw;
        note_skipped(sc, "route", rskipped);
    }

    /* road（可选）：道路弯道几何。缺省字段/整个 "road" 对象缺失 = 全零 =
     * 禁用弯道（直道），与既有不含该字段的场景文件完全兼容。 */
    cJSON* jroad = cJSON_GetObjectItemCaseSensitive(root, "road");
    if (cJSON_IsObject(jroad)) {
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(jroad, "curve_start_x");
        if (cJSON_IsNumber(j)) sc->road.curve_start_x = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(jroad, "curve_length_m");
        if (cJSON_IsNumber(j)) sc->road.curve_length_m = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(jroad, "curve_offset_m");
        if (cJSON_IsNumber(j)) sc->road.curve_offset_m = j->valuedouble;
    }

    /* road_network（可选，FlowSim v2 新格式）：道路网络定义。
     * 当存在 road_network 时，提取第一条 edge 的 type 字段供前端识别场景类型
     * （如 viaduct_highway 触发高架场景）。与旧格式 road 字段完全兼容：
     *   - 有 road_network 无 road → 用 road_network 的 type，road 字段全零（直道）
     *   - 有 road 无 road_network → 走旧逻辑，type 为空（向后兼容）
     *   - 两者都有 → type 取 road_network，curve_* 取 road（保留弯道配置）
     *
     * 前端渲染副作用：edge.type 是触发 ViaductView（高架）分支的唯一键，
     * 非法值可能导致渲染异常。此处做枚举校验，非法值 LOG_WARN 并回退
     * 到 "highway"（平路，最安全默认值）。 */
    static const char* VALID_EDGE_TYPES[] = {
        "highway",        /* 高速公路/城市快速路（平路） */
        "urban",          /* 城市道路 */
        "viaduct_highway",/* 高架快速路（触发前端高架渲染分支） */
        "ramp_curve",     /* 匝道/弯道 */
        "cross_road",     /* 十字路口 */
        "garage_hall",    /* 地下车库通道 */
        "open_ramp",      /* 开放出入坡道 */
        "",               /* 空 = 向后兼容，不触发任何特殊分支 */
        NULL
    };
    cJSON* jrn = cJSON_GetObjectItemCaseSensitive(root, "road_network");
    if (cJSON_IsObject(jrn)) {
        cJSON* jedges = cJSON_GetObjectItemCaseSensitive(jrn, "edges");
        if (cJSON_IsArray(jedges) && cJSON_GetArraySize(jedges) > 0) {
            cJSON* jedge0 = cJSON_GetArrayItem(jedges, 0);
            if (cJSON_IsObject(jedge0)) {
                cJSON* jtype = cJSON_GetObjectItemCaseSensitive(jedge0, "type");
                if (cJSON_IsString(jtype) && jtype->valuestring) {
                    const char* etype = jtype->valuestring;
                    int valid = 0;
                    for (int i = 0; VALID_EDGE_TYPES[i]; i++) {
                        if (strcmp(etype, VALID_EDGE_TYPES[i]) == 0) { valid = 1; break; }
                    }
                    if (!valid) {
                        LOG_WARN("scenario", "edge[0].type='%s' 非法，有效值: highway/urban/viaduct_highway/ramp_curve/cross_road，回退 highway", etype);
                        etype = "highway";
                    }
                    strncpy(sc->road.type, etype, sizeof(sc->road.type) - 1);
                }
                /* 提取 lanes / lane_width 供 flowsim 非 esmini 路径算 road_half_width，
                 * 避免 road_half_width 硬编码 3.5 导致 4 车道场景灯杆落在路面内
                 * （与车辆位置重叠）。未配置时保持 0，消费方 fallback 到 2 车道 / 3.5m。
                 * resolve_map_reference 保留 lanes[] 数组并另加 lane_count 数字，
                 * 这里优先读 lane_count，其次数组长度，最后兼容旧数字格式。 */
                cJSON* jlane_count = cJSON_GetObjectItemCaseSensitive(jedge0, "lane_count");
                cJSON* jlanes = cJSON_GetObjectItemCaseSensitive(jedge0, "lanes");
                if (cJSON_IsNumber(jlane_count))
                    sc->road.lanes = json_int_or(sc, jlane_count, 0, 0,
                                                 EDGE_MAX_LANES, "lane_count");
                else if (cJSON_IsArray(jlanes))
                    sc->road.lanes = cJSON_GetArraySize(jlanes);
                else if (cJSON_IsNumber(jlanes))
                    sc->road.lanes = json_int_or(sc, jlanes, 0, 0,
                                                 EDGE_MAX_LANES, "lanes");
                cJSON* jlwid = cJSON_GetObjectItemCaseSensitive(jedge0, "lane_width");
                if (cJSON_IsNumber(jlwid)) sc->road.lane_width = jlwid->valuedouble;
                cJSON* joneway = cJSON_GetObjectItemCaseSensitive(jedge0, "oneway");
                if (cJSON_IsTrue(joneway)) sc->road.oneway = 1;
            }
        }
    }

    /* traffic_lights（可选）：红绿灯定义数组。缺省 = 无红绿灯，与既有场景完全兼容。
     * 见 traffic_light.h 的相位状态机。 */
    cJSON* jlights = cJSON_GetObjectItemCaseSensitive(root, "traffic_lights");
    if (cJSON_IsArray(jlights)) {
        int n = cJSON_GetArraySize(jlights);
        n = cap_array(sc, "traffic_lights", n, SCENARIO_MAX_TRAFFIC_LIGHTS);
        GroupIdAlloc tl_ids;
        group_id_alloc_init(&tl_ids, jlights, n);
        int tlw = 0, tlwskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jl = cJSON_GetArrayItem(jlights, i);
            if (!cJSON_IsObject(jl)) { tlwskipped++; continue; }
            ScenarioTrafficLight* tl = &sc->traffic_lights[tlw++];
            cJSON* j;
            tl->id = group_id_alloc_next(sc, &tl_ids, jl, tlw - 1,
                                         "traffic_lights[].id");
            j = cJSON_GetObjectItemCaseSensitive(jl, "x");
            if (cJSON_IsNumber(j)) tl->x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "y_lane");
            if (cJSON_IsNumber(j)) tl->y_lane = j->valuedouble;
            else tl->y_lane = -1.75;  /* 默认单车道横向位置 */
            j = cJSON_GetObjectItemCaseSensitive(jl, "heading");
            if (cJSON_IsNumber(j)) tl->heading = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "red_s");
            if (cJSON_IsNumber(j)) tl->red_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "yellow_s");
            if (cJSON_IsNumber(j)) tl->yellow_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "green_s");
            if (cJSON_IsNumber(j)) tl->green_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "phase_offset_s");
            if (cJSON_IsNumber(j)) tl->phase_offset_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "has_left_arrow");
            if (cJSON_IsBool(j)) tl->has_left_arrow = cJSON_IsTrue(j);
            j = cJSON_GetObjectItemCaseSensitive(jl, "left_green_s");
            if (cJSON_IsNumber(j)) {
                tl->left_green_s = j->valuedouble;
                if (tl->left_green_s > 0.0 &&
                    !cJSON_GetObjectItemCaseSensitive(jl, "has_left_arrow")) {
                    tl->has_left_arrow = true;
                }
            }
            j = cJSON_GetObjectItemCaseSensitive(jl, "left_yellow_s");
            if (cJSON_IsNumber(j)) tl->left_yellow_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "left_red_s");
            if (cJSON_IsNumber(j)) tl->left_red_s = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jl, "left_phase_offset_s");
            if (cJSON_IsNumber(j)) tl->left_phase_offset_s = j->valuedouble;
            if (tl->has_left_arrow && tl->left_green_s > 0.0) {
                if (tl->left_yellow_s <= 0.0) tl->left_yellow_s = 3.0;
                if (tl->left_red_s <= 0.0) {
                    double cycle = tl->green_s + tl->yellow_s + tl->red_s;
                    double derived = cycle - tl->left_green_s - tl->left_yellow_s;
                    tl->left_red_s = (derived >= 4.0) ? derived : 18.0;
                }
            }
        }
        sc->traffic_light_count = tlw;
        note_skipped(sc, "traffic_lights", tlwskipped);
    }

    /* etc_gates（可选，FlowSim v2 新增）：高速 ETC 抬杆门架。
     * 缺省 = 无门架，与既有场景完全兼容。 */
    cJSON* jetc = cJSON_GetObjectItemCaseSensitive(root, "etc_gates");
    if (cJSON_IsArray(jetc)) {
        int n = cJSON_GetArraySize(jetc);
        n = cap_array(sc, "etc_gates", n, SCENARIO_MAX_ETC_GATES);
        int gw = 0, gwskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jg = cJSON_GetArrayItem(jetc, i);
            if (!cJSON_IsObject(jg)) { gwskipped++; continue; }
            ScenarioETCGate* g = &sc->etc_gates[gw++];
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(jg, "id");
            g->id = json_int_or(sc, j, i, 0, SCENARIO_ACTOR_ID_MAX,
                                "etc_gates[].id");
            j = cJSON_GetObjectItemCaseSensitive(jg, "x");
            if (cJSON_IsNumber(j)) g->x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jg, "y");
            if (cJSON_IsNumber(j)) g->y = j->valuedouble;
            else g->y = 0.0;  /* 默认跨路面中心 */
            j = cJSON_GetObjectItemCaseSensitive(jg, "z");
            if (cJSON_IsNumber(j)) {
                g->z = j->valuedouble;
                g->has_z = true;
            }
            j = cJSON_GetObjectItemCaseSensitive(jg, "heading");
            if (cJSON_IsNumber(j)) g->heading = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jg, "approach_speed");
            if (cJSON_IsNumber(j)) g->approach_speed = j->valuedouble;
            else g->approach_speed = 5.0;  /* ETC 默认减速到 5 m/s */
            j = cJSON_GetObjectItemCaseSensitive(jg, "open_range_m");
            if (cJSON_IsNumber(j)) g->open_range_m = j->valuedouble;
            else g->open_range_m = 50.0;  /* ego 进入 50m 时抬杆 */
        }
        sc->etc_gate_count = gw;
        note_skipped(sc, "etc_gates", gwskipped);
    }

    /* stop_lines（可选，FlowSim v2 新增）：路口/ETC 停车位置标记。
     * 缺省 = 无停止线，与既有场景完全兼容。 */
    cJSON* jsl = cJSON_GetObjectItemCaseSensitive(root, "stop_lines");
    if (cJSON_IsArray(jsl)) {
        int n = cJSON_GetArraySize(jsl);
        n = cap_array(sc, "stop_lines", n, SCENARIO_MAX_STOP_LINES);
        GroupIdAlloc sl_ids;
        group_id_alloc_init(&sl_ids, jsl, n);
        int slw = 0, slwskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* js = cJSON_GetArrayItem(jsl, i);
            if (!cJSON_IsObject(js)) { slwskipped++; continue; }
            ScenarioStopLine* sl = &sc->stop_lines[slw++];
            cJSON* j;
            sl->id = group_id_alloc_next(sc, &sl_ids, js, slw - 1,
                                         "stop_lines[].id");
            j = cJSON_GetObjectItemCaseSensitive(js, "x");
            if (cJSON_IsNumber(j)) sl->x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(js, "y");
            if (cJSON_IsNumber(j)) sl->y = j->valuedouble;
            else sl->y = 0.0;
            /* R11 arch G2: landmarks validation range-checked
             * heading but parse never read it -- declared value
             * silently lost while validation vouched for it. */
            j = cJSON_GetObjectItemCaseSensitive(js, "heading");
            if (cJSON_IsNumber(j)) sl->heading = j->valuedouble;
        }
        sc->stop_line_count = slw;
        note_skipped(sc, "stop_lines", slwskipped);
    }

    /* construction_zones（可选，FlowSim 新增）：前方施工封路段。
     * 缺省 = 无施工区，与既有场景完全兼容。见 ScenarioConstructionZone。 */
    cJSON* jcz = cJSON_GetObjectItemCaseSensitive(root, "construction_zones");
    if (cJSON_IsArray(jcz)) {
        int n = cJSON_GetArraySize(jcz);
        n = cap_array(sc, "construction_zones", n, SCENARIO_MAX_CONSTRUCTION_ZONES);
        GroupIdAlloc cz_ids;
        group_id_alloc_init(&cz_ids, jcz, n);
        int czw = 0, czwskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jz = cJSON_GetArrayItem(jcz, i);
            if (!cJSON_IsObject(jz)) { czwskipped++; continue; }
            ScenarioConstructionZone* cz = &sc->construction_zones[czw++];
            cJSON* j;
            cz->id = group_id_alloc_next(sc, &cz_ids, jz, czw - 1,
                                         "construction_zones[].id");
            j = cJSON_GetObjectItemCaseSensitive(jz, "x");
            if (cJSON_IsNumber(j)) cz->x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(jz, "y");
            if (cJSON_IsNumber(j)) cz->y = j->valuedouble;
            else cz->y = 0.0;  /* 默认跨路面中心 */
            j = cJSON_GetObjectItemCaseSensitive(jz, "length");
            if (cJSON_IsNumber(j)) cz->length = j->valuedouble;
            else cz->length = 30.0;  /* 默认封 30m */
            j = cJSON_GetObjectItemCaseSensitive(jz, "width");
            if (cJSON_IsNumber(j)) cz->width = j->valuedouble;
            else cz->width = 0.0;  /* 0 = flowsim 按当前路面宽度跨全路 */
        }
        sc->construction_zone_count = czw;
        note_skipped(sc, "construction_zones", czwskipped);
    }

    /* friction_zones（可选，Milestone M4）：局部湿滑摩擦区。
     * 缺省 = 无摩擦区，与既有场景完全兼容。见 ScenarioFrictionZone。 */
    cJSON* jfz = cJSON_GetObjectItemCaseSensitive(root, "friction_zones");
    if (cJSON_IsArray(jfz)) {
        int n = cJSON_GetArraySize(jfz);
        n = cap_array(sc, "friction_zones", n, SCENARIO_MAX_FRICTION_ZONES);
        int valid_count = 0;
        int fzskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jz = cJSON_GetArrayItem(jfz, i);
            if (!cJSON_IsObject(jz)) { fzskipped++; continue; }
            cJSON* j_xmin = cJSON_GetObjectItemCaseSensitive(jz, "x_min");
            cJSON* j_xmax = cJSON_GetObjectItemCaseSensitive(jz, "x_max");
            cJSON* j_ymin = cJSON_GetObjectItemCaseSensitive(jz, "y_min");
            cJSON* j_ymax = cJSON_GetObjectItemCaseSensitive(jz, "y_max");
            cJSON* j_mu   = cJSON_GetObjectItemCaseSensitive(jz, "mu_scale");
            cJSON* j_surf = cJSON_GetObjectItemCaseSensitive(jz, "surface");

            if (!cJSON_IsNumber(j_xmin) || !cJSON_IsNumber(j_xmax) ||
                !cJSON_IsNumber(j_ymin) || !cJSON_IsNumber(j_ymax)) {
                fzskipped++;
                continue;
            }
            double x_min = j_xmin->valuedouble;
            double x_max = j_xmax->valuedouble;
            double y_min = j_ymin->valuedouble;
            double y_max = j_ymax->valuedouble;
            if (isnan(x_min) || isnan(x_max) || isnan(y_min) || isnan(y_max) ||
                x_min > x_max || y_min > y_max) {
                fzskipped++;
                continue;
            }
            double mu = (cJSON_IsNumber(j_mu) && j_mu->valuedouble > 0.0 && !isnan(j_mu->valuedouble))
                        ? j_mu->valuedouble : 1.0;
            ScenarioFrictionZone* fz = &sc->friction_zones[valid_count++];
            fz->x_min = x_min;
            fz->x_max = x_max;
            fz->y_min = y_min;
            fz->y_max = y_max;
            fz->mu_scale = mu;
            if (cJSON_IsString(j_surf) && j_surf->valuestring) {
                strncpy(fz->surface, j_surf->valuestring, sizeof(fz->surface) - 1);
                fz->surface[sizeof(fz->surface) - 1] = '\0';
            } else {
                strncpy(fz->surface, "wet", sizeof(fz->surface) - 1);
                fz->surface[sizeof(fz->surface) - 1] = '\0';
            }
        }
        sc->friction_zone_count = valid_count;
        note_skipped(sc, "friction_zones", fzskipped);
    }

    /* parking_goal（可选，Milestone M3 开放空间泊车） */
    cJSON* jpg = cJSON_GetObjectItemCaseSensitive(root, "parking_goal");
    if (cJSON_IsObject(jpg)) {
        sc->parking_goal.enabled = true;
        cJSON* j = cJSON_GetObjectItemCaseSensitive(jpg, "enabled");
        if (cJSON_IsBool(j)) sc->parking_goal.enabled = cJSON_IsTrue(j);
        parse_parking_box(jpg,
                          &sc->parking_goal.x, &sc->parking_goal.y, &sc->parking_goal.z,
                          &sc->parking_goal.heading,
                          &sc->parking_goal.width, &sc->parking_goal.length,
                          2.8, 6.0);
    }

    /* park_out（可选，Park-to-Park 车位泊出起点与通道汇出目标） */
    cJSON* jpo = cJSON_GetObjectItemCaseSensitive(root, "park_out");
    if (cJSON_IsObject(jpo)) {
        sc->park_out.enabled = true;
        cJSON* j = cJSON_GetObjectItemCaseSensitive(jpo, "enabled");
        if (cJSON_IsBool(j)) sc->park_out.enabled = cJSON_IsTrue(j);
        j = cJSON_GetObjectItemCaseSensitive(jpo, "slot_x");
        sc->park_out.slot_x = cJSON_IsNumber(j) ? j->valuedouble : sc->ego.x;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "slot_y");
        sc->park_out.slot_y = cJSON_IsNumber(j) ? j->valuedouble : sc->ego.y;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "slot_z");
        sc->park_out.slot_z = cJSON_IsNumber(j) ? j->valuedouble : sc->ego.z;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "slot_heading");
        sc->park_out.slot_heading = cJSON_IsNumber(j) ? j->valuedouble : sc->ego.heading;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "exit_x");
        if (cJSON_IsNumber(j)) sc->park_out.exit_x = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "exit_y");
        if (cJSON_IsNumber(j)) sc->park_out.exit_y = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "exit_z");
        sc->park_out.exit_z = cJSON_IsNumber(j) ? j->valuedouble : sc->park_out.slot_z;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "exit_heading");
        if (cJSON_IsNumber(j)) sc->park_out.exit_heading = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(jpo, "corridor_width");
        sc->park_out.corridor_width = (cJSON_IsNumber(j) && j->valuedouble > 0.0) ? j->valuedouble : 6.0;
    }

    /* commute_return（可选）：公司泊入后返程回家。缺省 false。 */
    cJSON* jcr = cJSON_GetObjectItemCaseSensitive(root, "commute_return");
    if (cJSON_IsBool(jcr)) sc->commute_return = cJSON_IsTrue(jcr);

    /* parking_slots[]（可选，地面停车场多候选车位数组） */
    cJSON* jps = cJSON_GetObjectItemCaseSensitive(root, "parking_slots");
    if (cJSON_IsArray(jps)) {
        int n = cJSON_GetArraySize(jps);
        n = cap_array(sc, "parking_slots", n, SCENARIO_MAX_PARKING_SLOTS);
        int psw = 0, pswskipped = 0;
        for (int i = 0; i < n; i++) {
            cJSON* js = cJSON_GetArrayItem(jps, i);
            if (!cJSON_IsObject(js)) { pswskipped++; continue; }
            ScenarioParkingSlot* slot = &sc->parking_slots[psw++];
            cJSON* jid = cJSON_GetObjectItemCaseSensitive(js, "id");
            slot->id = json_int_or(sc, jid, i, 0, SCENARIO_ACTOR_ID_MAX,
                                   "parking_slots[].id");
            parse_parking_box(js,
                              &slot->x, &slot->y, &slot->z,
                              &slot->heading, &slot->width, &slot->length,
                              2.8, 6.0);
        }
        sc->parking_slot_count = psw;
        note_skipped(sc, "parking_slots", pswskipped);
    }

    /* lighting（可选，Task 4）：场景全局光照模式。
     * 缺省 = SCENARIO_LIGHT_DAY（与既有场景完全向后兼容）。
     * 字符串映射："day"→DAY, "night"→NIGHT, "dusk"→DUSK。 */
    sc->lighting = SCENARIO_LIGHT_DAY;
    cJSON* jlight = cJSON_GetObjectItemCaseSensitive(root, "lighting");
    if (cJSON_IsString(jlight) && jlight->valuestring) {
        if (strcmp(jlight->valuestring, "night") == 0)
            sc->lighting = SCENARIO_LIGHT_NIGHT;
        else if (strcmp(jlight->valuestring, "dusk") == 0)
            sc->lighting = SCENARIO_LIGHT_DUSK;
        else
            sc->lighting = SCENARIO_LIGHT_DAY;
    }
    strncpy(sc->weather, "clear", sizeof(sc->weather) - 1);
    sc->visibility_m = 1000.0;
    cJSON* jweather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (cJSON_IsString(jweather) && jweather->valuestring) {
        const char* value = jweather->valuestring;
        if (strcmp(value, "rain") == 0 || strcmp(value, "snow") == 0 ||
            strcmp(value, "overcast") == 0 || strcmp(value, "fog") == 0 ||
            strcmp(value, "clear") == 0) {
            strncpy(sc->weather, value, sizeof(sc->weather) - 1);
        }
    }
    cJSON* jvisibility = cJSON_GetObjectItemCaseSensitive(root, "visibility_m");
    if (cJSON_IsNumber(jvisibility) && jvisibility->valuedouble >= 10.0 &&
        jvisibility->valuedouble <= 5000.0) {
        sc->visibility_m = jvisibility->valuedouble;
    }
    cJSON* juturn = cJSON_GetObjectItemCaseSensitive(root, "enable_uturn");
    if (cJSON_IsBool(juturn)) sc->enable_uturn = cJSON_IsTrue(juturn) ? 1 : 0;
    else if (cJSON_IsNumber(juturn)) sc->enable_uturn = juturn->valuedouble != 0.0 ? 1 : 0;

    /* scenarios[]（可选，Task 3）：顶层工况脚本数组。
     * 每项含 name / label / trigger{type,value} / actor_overrides[{...}]。
     * 缺省 = 无脚本（script_count=0），与既有场景完全兼容。
     * trigger.type 字符串映射：
     *   "ego_x_gte"   → EGO_X_GTE
     *   "ego_x_lte"   → EGO_X_LTE
     *   "time_gte"    → TIME_GTE
     *   "route_s_gte" → ROUTE_S_GTE
     * 未识别的 type 字符串按 EGO_X_GTE 处理（最常用场景）。 */
    cJSON* jscripts = cJSON_GetObjectItemCaseSensitive(root, "scenarios");
    if (cJSON_IsArray(jscripts)) {
        int ns = cJSON_GetArraySize(jscripts);
        ns = cap_array(sc, "scenarios", ns, SCENARIO_MAX_SCRIPTS);
        int sw = 0, sskipped = 0;
        for (int i = 0; i < ns; i++) {
            cJSON* js = cJSON_GetArrayItem(jscripts, i);
            if (!cJSON_IsObject(js)) { sskipped++; continue; }
            ScenarioScript* s = &sc->scripts[sw++];
            s->fired = false;
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(js, "name");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(s->name, j->valuestring, sizeof(s->name) - 1);
            j = cJSON_GetObjectItemCaseSensitive(js, "label");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(s->label, j->valuestring, sizeof(s->label) - 1);

            /* trigger */
            cJSON* jtrig = cJSON_GetObjectItemCaseSensitive(js, "trigger");
            if (cJSON_IsObject(jtrig)) {
                cJSON* jt = cJSON_GetObjectItemCaseSensitive(jtrig, "type");
                s->trigger.type = SCRIPT_TRIGGER_EGO_X_GTE;  /* default */
                if (cJSON_IsString(jt) && jt->valuestring) {
                    if (strcmp(jt->valuestring, "ego_x_lte") == 0)
                        s->trigger.type = SCRIPT_TRIGGER_EGO_X_LTE;
                    else if (strcmp(jt->valuestring, "time_gte") == 0)
                        s->trigger.type = SCRIPT_TRIGGER_TIME_GTE;
                    else if (strcmp(jt->valuestring, "route_s_gte") == 0)
                        s->trigger.type = SCRIPT_TRIGGER_ROUTE_S_GTE;
                    else
                        s->trigger.type = SCRIPT_TRIGGER_EGO_X_GTE;
                }
                cJSON* jv = cJSON_GetObjectItemCaseSensitive(jtrig, "value");
                if (cJSON_IsNumber(jv)) s->trigger.value = jv->valuedouble;
            }

            /* actor_overrides */
            cJSON* jov = cJSON_GetObjectItemCaseSensitive(js, "actor_overrides");
            int nov = 0;
            int ovw = 0, ovskipped = 0;
            if (cJSON_IsArray(jov)) {
                nov = cJSON_GetArraySize(jov);
                nov = cap_array(sc, "actor_overrides", nov, SCENARIO_MAX_OVERRIDES);
                for (int k = 0; k < nov; k++) {
                    cJSON* jovk = cJSON_GetArrayItem(jov, k);
                    if (!cJSON_IsObject(jovk)) { ovskipped++; continue; }
                    ScenarioActorOverride* o = &s->overrides[ovw++];
                    o->target_offset = OVERRIDE_UNDEF;
                    o->target_vx     = OVERRIDE_UNDEF;
                    o->vx            = OVERRIDE_UNDEF;
                    o->vy            = OVERRIDE_UNDEF;
                    o->ai_state[0]   = '\0';
                    cJSON* j2;
                    j2 = cJSON_GetObjectItemCaseSensitive(jovk, "id");
                    o->actor_id = json_int_or(sc, j2, o->actor_id, 0,
                                              SCENARIO_ACTOR_ID_MAX,
                                              "actor_overrides[].id");
                    j2 = cJSON_GetObjectItemCaseSensitive(jovk, "ai_state");
                    if (cJSON_IsString(j2) && j2->valuestring)
                        strncpy(o->ai_state, j2->valuestring, sizeof(o->ai_state) - 1);
                    /* ⑩ R5: override 数值量程（旧 vx/vy=1e308 照收
                     * 进物理）；在场必须合量程。 */
                    if (!json_opt_num(jovk, "target_offset", -100.0, 100.0,
                                      &o->target_offset) ||
                        !json_opt_num(jovk, "target_vx", -55.0, 55.0,
                                      &o->target_vx) ||
                        !json_opt_num(jovk, "vx", -55.0, 55.0, &o->vx) ||
                        !json_opt_num(jovk, "vy", -55.0, 55.0, &o->vy)) {
                        LOG_ERROR("scenario", "actor_override numeric "
                                  "field out of range in '%s' — refusing",
                                  path);
                        scenario_free(sc); cJSON_Delete(root); return NULL;
                    }
                }
            }
            s->override_count = ovw;
            note_skipped(sc, "actor_overrides", ovskipped);
        }
        sc->script_count = sw;
        note_skipped(sc, "scenarios", sskipped);
    }

    /* choreography（可选，FlowSim v2 新增）：编舞循环配置。
     * 缺省 enabled=false，与既有场景完全兼容（no-op）。 */
    cJSON* jchoreo = cJSON_GetObjectItemCaseSensitive(root, "choreography");
    if (cJSON_IsObject(jchoreo)) {
        sc->choreography.enabled = true;
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(jchoreo, "loop_period_s");
        if (cJSON_IsNumber(j)) sc->choreography.loop_period_s = j->valuedouble;
        if (sc->choreography.loop_period_s <= 0.0) sc->choreography.loop_period_s = 45.0;

        cJSON* jlchg = cJSON_GetObjectItemCaseSensitive(jchoreo, "allow_npc_lane_change");
        sc->choreography.allow_npc_lane_change = cJSON_IsTrue(jlchg);

        cJSON* jbeats = cJSON_GetObjectItemCaseSensitive(jchoreo, "beats");
        if (cJSON_IsArray(jbeats)) {
            int nb = cJSON_GetArraySize(jbeats);
            nb = cap_array(sc, "choreography.beats", nb, SCENARIO_MAX_CHOREO_BEATS);
            int bw = 0, bskipped = 0;
            for (int i = 0; i < nb; i++) {
                cJSON* jb = cJSON_GetArrayItem(jbeats, i);
                if (!cJSON_IsObject(jb)) { bskipped++; continue; }
                ChoreoBeat* b = &sc->choreography.beats[bw++];
                cJSON* j2;
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "t");
                if (cJSON_IsNumber(j2)) b->t = j2->valuedouble;
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "actor");
                if (cJSON_IsNumber(j2)) {
                    int choreo_actor = -1;
                    if (json_int_in_range(j2, 0, SCENARIO_ACTOR_ID_MAX,
                                          &choreo_actor))
                        snprintf(b->actor, sizeof(b->actor), "%d", choreo_actor);
                    else
                        degrade_note(sc, "choreography.beats[].actor "
                                     "out of range, beat has no actor");
                } else if (cJSON_IsString(j2) && j2->valuestring) {
                    strncpy(b->actor, j2->valuestring, sizeof(b->actor) - 1);
                }
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "rel_to");
                if (cJSON_IsString(j2) && j2->valuestring)
                    strncpy(b->rel_to, j2->valuestring, sizeof(b->rel_to) - 1);
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "ds");
                if (cJSON_IsNumber(j2)) b->ds = j2->valuedouble;
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "dl");
                if (cJSON_IsNumber(j2)) b->dl = j2->valuedouble;
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "vx");
                if (cJSON_IsNumber(j2)) b->vx = j2->valuedouble;
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "act");
                if (cJSON_IsString(j2) && j2->valuestring)
                    strncpy(b->act, j2->valuestring, sizeof(b->act) - 1);
                j2 = cJSON_GetObjectItemCaseSensitive(jb, "phase");
                if (cJSON_IsString(j2) && j2->valuestring)
                    strncpy(b->phase, j2->valuestring, sizeof(b->phase) - 1);
            }
            sc->choreography.beat_count = bw;
            note_skipped(sc, "choreography.beats", bskipped);
        }
    }

    cJSON_Delete(root);
    if (sc->load_degraded)
        LOG_WARN("scenario", "loaded DEGRADED '%s': %s (truncated_items=%d)",
                 sc->name, sc->load_degraded_reason, sc->load_truncated_items);
    LOG_INFO("scenario", "loaded '%s' (%d actors, %d route steps, %d traffic_lights, %d etc_gates, %d stop_lines, %d construction_zones, lighting=%d, %d scripts, seed=%u, degraded=%d, truncated=%d)",
             sc->name, sc->actor_count, sc->route_count, sc->traffic_light_count,
             sc->etc_gate_count, sc->stop_line_count, sc->construction_zone_count,
             (int)sc->lighting, sc->script_count,
             sc->random_seed, sc->load_degraded ? 1 : 0,
             sc->load_truncated_items);
    return sc;
}

void scenario_free(ScenarioConfig* scenario) {
    if (!scenario) return;
    free(scenario->road_network_json);
    free(scenario);
}

char* scenario_to_json(const ScenarioConfig* scenario) {
    if (!scenario) return NULL;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", scenario->name);
    cJSON_AddStringToObject(root, "description", scenario->description);
    cJSON_AddNumberToObject(root, "random_seed", (double)scenario->random_seed);
    cJSON_AddNumberToObject(root, "duration_s", scenario->duration_s);

    /* ego */
    cJSON* jego = cJSON_CreateObject();
    cJSON_AddNumberToObject(jego, "x",            scenario->ego.x);
    cJSON_AddNumberToObject(jego, "y",            scenario->ego.y);
    if (scenario->ego.has_z)
        cJSON_AddNumberToObject(jego, "z",        scenario->ego.z);
    cJSON_AddNumberToObject(jego, "heading",      scenario->ego.heading);
    cJSON_AddNumberToObject(jego, "init_speed",   scenario->ego.init_speed);
    cJSON_AddNumberToObject(jego, "target_speed", scenario->ego.target_speed);
    cJSON_AddItemToObject(root, "ego", jego);

    /* actors */
    cJSON* jarr = cJSON_CreateArray();
    for (int i = 0; i < scenario->actor_count; i++) {
        const ScenarioActor* a = &scenario->actors[i];
        cJSON* ja = cJSON_CreateObject();
        cJSON_AddNumberToObject(ja, "id",  a->id);
        cJSON_AddStringToObject(ja, "type", a->type);
        cJSON_AddNumberToObject(ja, "x",   a->x);
        cJSON_AddNumberToObject(ja, "y",   a->y);
        if (a->has_z)       cJSON_AddNumberToObject(ja, "z",       a->z);
        if (a->has_heading) cJSON_AddNumberToObject(ja, "heading", a->heading);
        if (a->parked_fixed) cJSON_AddBoolToObject(ja, "parked_fixed", true);
        cJSON_AddNumberToObject(ja, "vx",  a->vx);
        cJSON_AddNumberToObject(ja, "vy",  a->vy);
        cJSON_AddNumberToObject(ja, "len", a->len);
        cJSON_AddNumberToObject(ja, "wid", a->wid);
        if (a->height > 0.0) cJSON_AddNumberToObject(ja, "height", a->height);
        cJSON_AddItemToArray(jarr, ja);
    }
    cJSON_AddItemToObject(root, "actors", jarr);

    /* criteria */
    cJSON* jcrit = cJSON_CreateObject();
    cJSON_AddBoolToObject(jcrit, "no_collision",       scenario->criteria.no_collision);
    cJSON_AddNumberToObject(jcrit, "max_duration_s",   scenario->criteria.max_duration_s);
    cJSON_AddNumberToObject(jcrit, "min_avg_speed_mps",scenario->criteria.min_avg_speed_mps);
    cJSON_AddNumberToObject(jcrit, "min_distance_m",   scenario->criteria.min_distance_m);
    cJSON_AddItemToObject(root, "pass_criteria", jcrit);

    /* route */
    cJSON* jroute = cJSON_CreateArray();
    for (int i = 0; i < scenario->route_count; i++) {
        const ScenarioRouteStep* r = &scenario->route[i];
        cJSON* jr = cJSON_CreateObject();
        cJSON_AddNumberToObject(jr, "trigger_x",   r->trigger_x);
        if (r->has_trigger_y)
            cJSON_AddNumberToObject(jr, "trigger_y", r->trigger_y);
        /* NOA Phase 3.1: 序列化 type + branch_id（branch_select 选路用） */
        const char* type_str = "lane_change";
        switch (r->type) {
            case ROUTE_BRANCH_SELECT: type_str = "branch_select"; break;
            case ROUTE_MERGE:         type_str = "merge";         break;
            case ROUTE_U_TURN:        type_str = "u_turn";        break;
            default:                  type_str = "lane_change";   break;
        }
        cJSON_AddStringToObject(jr, "type", type_str);
        if (r->type == ROUTE_BRANCH_SELECT)
            cJSON_AddNumberToObject(jr, "branch_id", r->branch_id);
        cJSON_AddNumberToObject(jr, "target_lane", r->target_lane);
        if (r->target_speed > 0.0)
            cJSON_AddNumberToObject(jr, "target_speed", r->target_speed);
        cJSON_AddStringToObject(jr, "label",       r->label);
        cJSON_AddItemToArray(jroute, jr);
    }
    cJSON_AddItemToObject(root, "route", jroute);
    cJSON_AddBoolToObject(root, "enable_uturn", scenario->enable_uturn != 0);

    /* road */
    cJSON* jroad = cJSON_CreateObject();
    cJSON_AddNumberToObject(jroad, "curve_start_x",  scenario->road.curve_start_x);
    cJSON_AddNumberToObject(jroad, "curve_length_m", scenario->road.curve_length_m);
    cJSON_AddNumberToObject(jroad, "curve_offset_m", scenario->road.curve_offset_m);
    if (scenario->road.lanes > 0)
        cJSON_AddNumberToObject(jroad, "lanes", scenario->road.lanes);
    if (scenario->road.lane_width > 0.0)
        cJSON_AddNumberToObject(jroad, "lane_width", scenario->road.lane_width);
    cJSON_AddItemToObject(root, "road", jroad);

    /* friction_zones */
    if (scenario->friction_zone_count > 0) {
        cJSON* jfz = cJSON_CreateArray();
        for (int i = 0; i < scenario->friction_zone_count; i++) {
            const ScenarioFrictionZone* fz = &scenario->friction_zones[i];
            cJSON* jz = cJSON_CreateObject();
            cJSON_AddNumberToObject(jz, "x_min", fz->x_min);
            cJSON_AddNumberToObject(jz, "x_max", fz->x_max);
            cJSON_AddNumberToObject(jz, "y_min", fz->y_min);
            cJSON_AddNumberToObject(jz, "y_max", fz->y_max);
            cJSON_AddNumberToObject(jz, "mu_scale", fz->mu_scale);
            cJSON_AddStringToObject(jz, "surface", fz->surface);
            cJSON_AddItemToArray(jfz, jz);
        }
        cJSON_AddItemToObject(root, "friction_zones", jfz);
    }

    /* traffic_lights */
    cJSON* jlights = cJSON_CreateArray();
    for (int i = 0; i < scenario->traffic_light_count; i++) {
        const ScenarioTrafficLight* tl = &scenario->traffic_lights[i];
        cJSON* jl = cJSON_CreateObject();
        cJSON_AddNumberToObject(jl, "id",              tl->id);
        cJSON_AddNumberToObject(jl, "x",               tl->x);
        cJSON_AddNumberToObject(jl, "y_lane",          tl->y_lane);
        cJSON_AddNumberToObject(jl, "heading",         tl->heading);
        cJSON_AddNumberToObject(jl, "red_s",           tl->red_s);
        cJSON_AddNumberToObject(jl, "yellow_s",        tl->yellow_s);
        cJSON_AddNumberToObject(jl, "green_s",         tl->green_s);
        cJSON_AddNumberToObject(jl, "phase_offset_s",  tl->phase_offset_s);
        cJSON_AddItemToArray(jlights, jl);
    }
    cJSON_AddItemToObject(root, "traffic_lights", jlights);

    /* lighting（Task 4）*/
    const char* light_str = "day";
    switch (scenario->lighting) {
        case SCENARIO_LIGHT_NIGHT: light_str = "night"; break;
        case SCENARIO_LIGHT_DUSK:  light_str = "dusk";  break;
        default:                   light_str = "day";   break;
    }
    cJSON_AddStringToObject(root, "lighting", light_str);
    cJSON_AddStringToObject(root, "weather", scenario->weather);
    cJSON_AddNumberToObject(root, "visibility_m", scenario->visibility_m);

    /* scenarios[]（Task 3）*/
    cJSON* jscripts = cJSON_CreateArray();
    for (int i = 0; i < scenario->script_count; i++) {
        const ScenarioScript* s = &scenario->scripts[i];
        cJSON* js = cJSON_CreateObject();
        cJSON_AddStringToObject(js, "name",  s->name);
        if (s->label[0]) cJSON_AddStringToObject(js, "label", s->label);
        cJSON* jtrig = cJSON_CreateObject();
        const char* tt_str = "ego_x_gte";
        switch (s->trigger.type) {
            case SCRIPT_TRIGGER_EGO_X_LTE:   tt_str = "ego_x_lte";   break;
            case SCRIPT_TRIGGER_TIME_GTE:    tt_str = "time_gte";    break;
            case SCRIPT_TRIGGER_ROUTE_S_GTE: tt_str = "route_s_gte"; break;
            default:                         tt_str = "ego_x_gte";   break;
        }
        cJSON_AddStringToObject(jtrig, "type", tt_str);
        cJSON_AddNumberToObject(jtrig, "value", s->trigger.value);
        cJSON_AddItemToObject(js, "trigger", jtrig);
        cJSON* jovs = cJSON_CreateArray();
        for (int k = 0; k < s->override_count; k++) {
            const ScenarioActorOverride* o = &s->overrides[k];
            cJSON* jov = cJSON_CreateObject();
            cJSON_AddNumberToObject(jov, "id", o->actor_id);
            if (o->ai_state[0]) cJSON_AddStringToObject(jov, "ai_state", o->ai_state);
            if (!isnan(o->target_offset)) cJSON_AddNumberToObject(jov, "target_offset", o->target_offset);
            if (!isnan(o->target_vx))     cJSON_AddNumberToObject(jov, "target_vx",     o->target_vx);
            if (!isnan(o->vx))            cJSON_AddNumberToObject(jov, "vx",            o->vx);
            if (!isnan(o->vy))            cJSON_AddNumberToObject(jov, "vy",            o->vy);
            cJSON_AddItemToArray(jovs, jov);
        }
        cJSON_AddItemToObject(js, "actor_overrides", jovs);
        cJSON_AddItemToArray(jscripts, js);
    }
    cJSON_AddItemToObject(root, "scenarios", jscripts);

    /* 方向三：NPC 多 OD 路线 id（有才写，保持 disabled 不写噪声字段）。 */
    if (scenario->npc_route_count > 0) {
        cJSON* arr = cJSON_CreateArray();
        for (int i = 0; i < scenario->npc_route_count; i++)
            cJSON_AddItemToArray(arr, cJSON_CreateString(scenario->npc_route_ids[i]));
        cJSON_AddItemToObject(root, "npc_routes", arr);
    }

    /* traffic_density (D3-2): 仅在 cars_per_km > 0 时输出块（与场景文件
     * 写盘风格一致：disabled 状态不写噪声字段）。 */
    if (scenario->traffic_density.cars_per_km > 0) {
        cJSON* jtd = cJSON_CreateObject();
        cJSON_AddNumberToObject(jtd, "cars_per_km",        scenario->traffic_density.cars_per_km);
        cJSON_AddNumberToObject(jtd, "spawn_jitter_m",     scenario->traffic_density.spawn_jitter_m);
        cJSON_AddBoolToObject(jtd,   "lane_spread",        scenario->traffic_density.lane_spread != 0);
        cJSON_AddNumberToObject(jtd, "max_npcs",           scenario->traffic_density.max_npcs);
        cJSON_AddNumberToObject(jtd, "random_seed_offset", scenario->traffic_density.random_seed_offset);
        if (scenario->traffic_density.npc_speed_mps > 0.0)
            cJSON_AddNumberToObject(jtd, "npc_speed_mps", scenario->traffic_density.npc_speed_mps);
        if (scenario->traffic_density.pedestrian_ratio > 0.0)
            cJSON_AddNumberToObject(jtd, "pedestrian_ratio",
                                    scenario->traffic_density.pedestrian_ratio);
        /* D3-3：时段 / 区域窗（有才写，保持"disabled 不写噪声字段"风格）。 */
        add_density_windows(jtd, "time_windows",
                            scenario->traffic_density.time_windows,
                            scenario->traffic_density.time_window_count);
        add_density_windows(jtd, "zones",
                            scenario->traffic_density.zones,
                            scenario->traffic_density.zone_count);
        cJSON_AddItemToObject(root, "traffic_density", jtd);
    }

    /* parking_goal（可选，Milestone M3 开放空间泊车） */
    if (scenario->parking_goal.enabled) {
        cJSON* jpg = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpg, "enabled", true);
        add_parking_box_fields(jpg,
                               scenario->parking_goal.x, scenario->parking_goal.y,
                               scenario->parking_goal.z, scenario->parking_goal.heading,
                               scenario->parking_goal.width, scenario->parking_goal.length);
        cJSON_AddItemToObject(root, "parking_goal", jpg);
    }

    if (scenario->park_out.enabled) {
        cJSON* jpo = cJSON_CreateObject();
        cJSON_AddBoolToObject(jpo, "enabled", true);
        cJSON_AddNumberToObject(jpo, "slot_x", scenario->park_out.slot_x);
        cJSON_AddNumberToObject(jpo, "slot_y", scenario->park_out.slot_y);
        if (scenario->park_out.slot_z != 0.0)
            cJSON_AddNumberToObject(jpo, "slot_z", scenario->park_out.slot_z);
        cJSON_AddNumberToObject(jpo, "slot_heading", scenario->park_out.slot_heading);
        cJSON_AddNumberToObject(jpo, "exit_x", scenario->park_out.exit_x);
        cJSON_AddNumberToObject(jpo, "exit_y", scenario->park_out.exit_y);
        if (scenario->park_out.exit_z != 0.0)
            cJSON_AddNumberToObject(jpo, "exit_z", scenario->park_out.exit_z);
        cJSON_AddNumberToObject(jpo, "exit_heading", scenario->park_out.exit_heading);
        cJSON_AddNumberToObject(jpo, "corridor_width", scenario->park_out.corridor_width);
        cJSON_AddItemToObject(root, "park_out", jpo);
    }

    if (scenario->parking_slot_count > 0) {
        cJSON* jps = cJSON_CreateArray();
        for (int i = 0; i < scenario->parking_slot_count; i++) {
            const ScenarioParkingSlot* slot = &scenario->parking_slots[i];
            cJSON* js = cJSON_CreateObject();
            cJSON_AddNumberToObject(js, "id", slot->id);
            add_parking_box_fields(js, slot->x, slot->y, slot->z,
                                   slot->heading, slot->width, slot->length);
            cJSON_AddItemToArray(jps, js);
        }
        cJSON_AddItemToObject(root, "parking_slots", jps);
    }

    /* 加载完整性随序列化可见，下游/评估器不靠猜。 */
    cJSON_AddBoolToObject(root, "load_degraded", scenario->load_degraded);
    cJSON_AddNumberToObject(root, "load_truncated_items",
                            scenario->load_truncated_items);
    if (scenario->load_degraded_reason[0])
        cJSON_AddStringToObject(root, "load_degraded_reason",
                                scenario->load_degraded_reason);

    char* out = cJSON_Print(root);
    cJSON_Delete(root);
    return out;
}
