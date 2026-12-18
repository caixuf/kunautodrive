/**
 * scenario_loader.c — 场景描述文件加载器
 *
 * 解析 JSON 场景文件，填充 ScenarioConfig 结构体。
 * 依赖 cJSON（已作为 flowengine_core 依赖引入）。
 */

#include "scenario_loader.h"
#include "logger.h"
#include <cjson/cJSON.h>

#include <math.h>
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

static char* read_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    if (len <= 0) { fclose(f); return NULL; }
    char* buf = (char*)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)len, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void resolve_map_reference(cJSON* scenario, const char* scenario_path) {
    if (!scenario || cJSON_GetObjectItemCaseSensitive(scenario, "road_network"))
        return;

    /* ── 找 map.json 文件 ─────────────────────────────────── */
    char map_path[1024] = {0};
    cJSON* map = NULL;

    cJSON* jmap = cJSON_GetObjectItemCaseSensitive(scenario, "map_file");
    if (cJSON_IsString(jmap) && jmap->valuestring) {
        /* 与 json_to_xodr.load_scenario 同款候选路径：scenario 目录下 → 上一级 →
         * cwd。map_file 既可能是相对项目根的 "maps/<id>/map.json"，也可能是相对
         * scenario 目录的 "../maps/<id>/map.json"（如 scenarios/city_*_map.json）。
         * 旧实现只拼 scenarios/../<map_file>，对 "../maps/..." 会叠成 ../../ 打不开
         * （road_network 从未注入，A* 无图可建），此 bug 连带影响 lane_count/type。 */
        const char* slash = strrchr(scenario_path, '/');
        char base[1024] = {0};
        if (slash) {
            size_t dir_len = (size_t)(slash - scenario_path);
            snprintf(base, sizeof(base), "%.*s", (int)dir_len, scenario_path);
        } else {
            snprintf(base, sizeof(base), ".");
        }
        char cand[3][1024];
        snprintf(cand[0], sizeof(cand[0]), "%s/%s", base, jmap->valuestring);
        snprintf(cand[1], sizeof(cand[1]), "%s/../%s", base, jmap->valuestring);
        snprintf(cand[2], sizeof(cand[2]), "%s", jmap->valuestring);
        for (int i = 0; i < 3; i++) {
            char* c = read_file(cand[i]);
            if (c) {
                map = cJSON_Parse(c);
                free(c);
                if (map) { snprintf(map_path, sizeof(map_path), "%s", cand[i]); break; }
                cJSON_Delete(map);
                map = NULL;
            }
        }
        if (!map) {
            LOG_WARN("scenario", "map reference '%s' could not be opened "
                     "(tried scenario dir / parent / cwd)", jmap->valuestring);
            return;
        }
    } else {
        cJSON* jid = cJSON_GetObjectItemCaseSensitive(scenario, "map_id");
        if (!cJSON_IsString(jid) || !jid->valuestring) return;
        const char* slash = strrchr(scenario_path, '/');
        if (slash) {
            size_t dir_len = (size_t)(slash - scenario_path);
            snprintf(map_path, sizeof(map_path), "%.*s/../maps/%s/map.json",
                     (int)dir_len, scenario_path, jid->valuestring);
        } else {
            snprintf(map_path, sizeof(map_path), "maps/%s/map.json", jid->valuestring);
        }
        char* content = read_file(map_path);
        if (!content) {
            LOG_WARN("scenario", "map reference '%s' could not be opened", map_path);
            return;
        }
        map = cJSON_Parse(content);
        free(content);
        if (!map) {
            LOG_WARN("scenario", "map reference '%s' contains invalid JSON", map_path);
            return;
        }
    }

    cJSON* roads = cJSON_GetObjectItemCaseSensitive(map, "roads");
    if (!cJSON_IsArray(roads) || cJSON_GetArraySize(roads) == 0) {
        LOG_WARN("scenario", "map '%s' has no roads array", map_path);
        cJSON_Delete(map);
        return;
    }

    /* npc_routes 需要从**全量** roads 里查链；过滤会把 map.roads 整个替换掉
     * （原数组被 cJSON_DeleteItemFromObjectCaseSensitive 释放），故先深拷贝一份。 */
    cJSON* full_roads = cJSON_Duplicate(roads, 1);

    /* route_file/route_id：按 json_to_xodr 同款语义把 roads 过滤到 road_chain 顺序。
     * 保证注入的 road_network 与 json_to_xodr 生成的 xodr 是同一套 road 集合、
     * 同一套数字 id（legacy_id 或过滤后索引）——A* 输出才能直接映射回 esmini。
     * 过滤失败（缺 route / chain 引用缺失 road）时回退全量 roads，不阻断场景加载。 */
    cJSON* jroute_file = cJSON_GetObjectItemCaseSensitive(scenario, "route_file");
    cJSON* jroute_id  = cJSON_GetObjectItemCaseSensitive(scenario, "route_id");
    /* 主链过滤是否成功：失败时 map.roads 仍是全量、且没有 legacy_id 字段，
     * npc_routes 的"已存在"判断会恒 false → 每段路被重复追加。 */
    bool roads_filtered = false;
    if (cJSON_IsString(jroute_file) && jroute_file->valuestring &&
        cJSON_IsString(jroute_id) && jroute_id->valuestring) {
        char routes_path[1024] = {0};
        const char* slash = strrchr(scenario_path, '/');
        char rbase[1024] = {0};
        if (slash) {
            size_t dir_len = (size_t)(slash - scenario_path);
            snprintf(rbase, sizeof(rbase), "%.*s", (int)dir_len, scenario_path);
        } else {
            snprintf(rbase, sizeof(rbase), ".");
        }
        char rcand[3][1024];
        snprintf(rcand[0], sizeof(rcand[0]), "%s/%s", rbase, jroute_file->valuestring);
        snprintf(rcand[1], sizeof(rcand[1]), "%s/../%s", rbase, jroute_file->valuestring);
        snprintf(rcand[2], sizeof(rcand[2]), "%s", jroute_file->valuestring);
        char* routes_content = NULL;
        for (int i = 0; i < 3; i++) {
            routes_content = read_file(rcand[i]);
            if (routes_content) {
                snprintf(routes_path, sizeof(routes_path), "%s", rcand[i]);
                break;
            }
        }
        if (routes_content) {
            cJSON* routes_doc = cJSON_Parse(routes_content);
            free(routes_content);
            cJSON* selected = NULL;
            cJSON* routes_arr = routes_doc
                ? cJSON_GetObjectItemCaseSensitive(routes_doc, "routes") : NULL;
            if (cJSON_IsArray(routes_arr)) {
                cJSON* r = NULL;
                cJSON_ArrayForEach(r, routes_arr) {
                    cJSON* rid = r ? cJSON_GetObjectItemCaseSensitive(r, "id") : NULL;
                    if (cJSON_IsString(rid) && rid->valuestring &&
                        strcmp(rid->valuestring, jroute_id->valuestring) == 0) {
                        selected = r;
                        break;
                    }
                }
            }
            cJSON* chain = selected
                ? cJSON_GetObjectItemCaseSensitive(selected, "road_chain") : NULL;
            if (cJSON_IsArray(chain)) {
                cJSON* filtered = cJSON_CreateArray();
                int missing = 0;
                int cn = cJSON_GetArraySize(chain);
                for (int ci = 0; ci < cn && !missing; ci++) {
                    cJSON* jr = cJSON_GetArrayItem(chain, ci);
                    if (!cJSON_IsString(jr) || !jr->valuestring) { missing = 1; break; }
                    cJSON* found = NULL;
                    int found_full_idx = -1;
                    int full_idx = 0;
                    cJSON* road = NULL;
                    cJSON_ArrayForEach(road, roads) {
                        cJSON* rid2 = road ? cJSON_GetObjectItemCaseSensitive(road, "id") : NULL;
                        if (cJSON_IsString(rid2) && rid2->valuestring &&
                            strcmp(rid2->valuestring, jr->valuestring) == 0) {
                            found = road;
                            found_full_idx = full_idx;
                            break;
                        }
                        full_idx++;
                    }
                    if (!found) { missing = 1; break; }
                    /* 注入 legacy_id = map.json 全量索引（P0，2026-08）：
                     * json_to_xodr 全量导出时 xodr road id = 全量索引（map.json 原序），
                     * C 侧过滤后 road_network 必须沿用同一套 id —— 否则 A* 输出的
                     * road_chain（过滤序 0..n-1）映射到 xodr 会错配到别的道路
                     * （OSM main 链 9 段在 map.json 里散落分布，过滤序 ≠ 全量序）。 */
                    cJSON* dup = cJSON_Duplicate(found, 1);
                    cJSON_DeleteItemFromObjectCaseSensitive(dup, "legacy_id");
                    cJSON_AddNumberToObject(dup, "legacy_id", found_full_idx);
                    cJSON_AddItemToArray(filtered, dup);
                }
                if (!missing && cJSON_GetArraySize(filtered) > 0) {
                    cJSON_DeleteItemFromObjectCaseSensitive(map, "roads");
                    cJSON_AddItemToObject(map, "roads", filtered);
                    roads = cJSON_GetObjectItemCaseSensitive(map, "roads");
                    roads_filtered = true;
                    LOG_INFO("scenario", "map '%s' roads filtered to route '%s' (%d road(s))",
                             map_path, jroute_id->valuestring, cJSON_GetArraySize(roads));
                } else {
                    cJSON_Delete(filtered);
                    if (missing)
                        LOG_WARN("scenario", "route '%s' chain references missing road — "
                                 "keep full roads", jroute_id->valuestring);
                }
            }
            /* ── 方向三：NPC 多 OD 路线（npc_routes）──
                 * 把每条 NPC route 的 road_chain 也并入 road_network（按
                 * legacy_id 去重），并记录 legacy id 链，供 flowsim 建
                 * 独立 Route。ego 仍走 route_id 指定的主链。 */
                cJSON* jnpc_routes =
                    cJSON_GetObjectItemCaseSensitive(scenario, "npc_routes");
                if (cJSON_IsArray(jnpc_routes) && cJSON_IsArray(routes_arr)) {
                    cJSON* chains_out = cJSON_CreateArray();
                    cJSON* rn = NULL;
                    cJSON_ArrayForEach(rn, jnpc_routes) {
                        if (!cJSON_IsString(rn) || !rn->valuestring) continue;
                        cJSON* sel = NULL;
                        cJSON* cand = NULL;
                        cJSON_ArrayForEach(cand, routes_arr) {
                            cJSON* cid = cJSON_GetObjectItemCaseSensitive(cand, "id");
                            if (cJSON_IsString(cid) && cid->valuestring &&
                                strcmp(cid->valuestring, rn->valuestring) == 0) {
                                sel = cand; break;
                            }
                        }
                        cJSON* nchain = sel
                            ? cJSON_GetObjectItemCaseSensitive(sel, "road_chain") : NULL;
                        if (!cJSON_IsArray(nchain)) continue;
                        cJSON* legacy_chain = cJSON_CreateArray();
                        cJSON* jr = NULL;
                        cJSON_ArrayForEach(jr, nchain) {
                            if (!cJSON_IsString(jr) || !jr->valuestring) continue;
                            int full_idx = 0, found_idx = -1;
                            cJSON* road2 = NULL;
                            cJSON_ArrayForEach(road2, full_roads) {
                                cJSON* rid3 = road2
                                    ? cJSON_GetObjectItemCaseSensitive(road2, "id") : NULL;
                                if (cJSON_IsString(rid3) && rid3->valuestring &&
                                    strcmp(rid3->valuestring, jr->valuestring) == 0) {
                                    found_idx = full_idx; break;
                                }
                                full_idx++;
                            }
                            if (found_idx < 0) continue;
                            cJSON_AddItemToArray(legacy_chain,
                                                 cJSON_CreateNumber(found_idx));
                            /* 已并入（ego 链与 npc 链共道）→ 不重复加。 */
                            int present = 0;
                            cJSON* fr = NULL;
                            cJSON_ArrayForEach(fr, roads) {
                                cJSON* lid = fr ? cJSON_GetObjectItemCaseSensitive(
                                    fr, "legacy_id") : NULL;
                                if (cJSON_IsNumber(lid) &&
                                    json_int_in_range(lid, 0, INT_MAX, NULL) && (int)lid->valuedouble == found_idx) {
                                    present = 1; break;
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
                        if (cJSON_GetArraySize(legacy_chain) > 0)
                            cJSON_AddItemToArray(chains_out, legacy_chain);
                        else
                            cJSON_Delete(legacy_chain);
                    }
                    if (cJSON_GetArraySize(chains_out) > 0) {
                        cJSON_AddItemToObject(map, "npc_route_chains", chains_out);
                        LOG_INFO("scenario",
                                 "npc_routes: %d chain(s) merged into road network",
                                 cJSON_GetArraySize(chains_out));
                    } else {
                        cJSON_Delete(chains_out);
                    }
                }
            if (routes_doc) cJSON_Delete(routes_doc);
        } else {
            LOG_WARN("scenario", "route file '%s' could not be opened — keep full roads",
                     routes_path);
        }
    }

    cJSON* edges = cJSON_CreateArray();
    int index = 0;
    cJSON* road = NULL;
    cJSON_ArrayForEach(road, roads) {
        if (!cJSON_IsObject(road)) continue;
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
        int id = index;
        json_int_in_range(legacy_id, 0, INT_MAX, &id); /* 坏 legacy_id 不强转 */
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

    const char* static_fields[] = {"traffic_lights", "stop_lines", "construction_zones"};
    cJSON* landmarks = cJSON_GetObjectItemCaseSensitive(map, "landmarks");
    for (size_t i = 0; i < sizeof(static_fields) / sizeof(static_fields[0]); i++) {
        if (cJSON_GetObjectItemCaseSensitive(scenario, static_fields[i])) continue;
        extra = landmarks ? cJSON_GetObjectItemCaseSensitive(landmarks, static_fields[i]) : NULL;
        if (extra) cJSON_AddItemToObject(scenario, static_fields[i], cJSON_Duplicate(extra, 1));
    }
    LOG_INFO("scenario", "resolved map '%s' (%d road(s))", map_path, index);
    if (full_roads) cJSON_Delete(full_roads);
    cJSON_Delete(map);
}

/* ── 公共 API ─────────────────────────────────────────────── */

/* D3-3：解析 traffic_density 的时段 / 区域窗数组。
 * 元素 {start, end, multiplier}。⑩ R6: 在场即严格——非数组/非对象/
 * 缺字段/非数值/超量程（multiplier>100、start/end 出 [0,1e6]）/
 * 超容量一律返回 -1 拒绝加载，不再静默跳窗（声明的窗没生效而场景
 * 照常 PASS 与 density 其余字段 fail-closed 口径不一致，两席亲跑
 * multiplier=1e308 照常进配置）。arr 缺席（NULL）返回 0。 */
static int parse_density_windows(const cJSON* arr,
                                 TrafficDensityWindow* out, int cap) {
    if (!arr) return 0;
    if (!cJSON_IsArray(arr) || !out || cap <= 0) return -1;
    int n = 0;
    const cJSON* item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (n >= cap) return -1;
        if (!cJSON_IsObject(item)) return -1;
        /* ⑩ R7: 窗内未知键/重复键拒绝（与 evaluator 同口径定案）。
         * 未知键旧口径静默忽略——multiplier 拼成近亲键时缺字段
         * 虽已拒绝，但多写一个 typo 键与正确键并存时声明≠实际；
         * 重复键 cJSON 取首个、Python json 取末个，loader 与
         * evaluator 会读到两个不同的窗。 */
        {
            int seen_start = 0, seen_end = 0, seen_mult = 0;
            const cJSON* child = NULL;
            cJSON_ArrayForEach(child, item) {
                if (!child->string) return -1;
                if (strcmp(child->string, "start") == 0) seen_start++;
                else if (strcmp(child->string, "end") == 0) seen_end++;
                else if (strcmp(child->string, "multiplier") == 0)
                    seen_mult++;
                else return -1;
            }
            if (seen_start != 1 || seen_end != 1 || seen_mult != 1)
                return -1;
        }
        const cJSON* j_start = cJSON_GetObjectItemCaseSensitive(item, "start");
        const cJSON* j_end   = cJSON_GetObjectItemCaseSensitive(item, "end");
        const cJSON* j_mult  = cJSON_GetObjectItemCaseSensitive(item, "multiplier");
        if (!cJSON_IsNumber(j_start) || !cJSON_IsNumber(j_end) ||
            !cJSON_IsNumber(j_mult)) return -1;
        TrafficDensityWindow w = {
            j_start->valuedouble, j_end->valuedouble, j_mult->valuedouble };
        /* 合法性判据与运行时 scale 共用（include/traffic_density_window.h），
         * 不再各写一套"负倍率怎么办"。 */
        if (!traffic_density_window_valid(&w)) return -1;
        out[n++] = w;
    }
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

ScenarioConfig* scenario_load(const char* path) {
    if (!path) return NULL;

    char* content = read_file(path);
    if (!content) {
        LOG_WARN("scenario", "cannot open '%s'", path);
        return NULL;
    }

    cJSON* root = cJSON_Parse(content);
    free(content);
    if (!root) {
        LOG_ERROR("scenario", "JSON parse error in '%s': %s", path,
                  cJSON_GetErrorPtr() ? cJSON_GetErrorPtr() : "unknown");
        return NULL;
    }
    resolve_map_reference(root, path);

    ScenarioConfig* sc = (ScenarioConfig*)calloc(1, sizeof(ScenarioConfig));
    if (!sc) { cJSON_Delete(root); return NULL; }
    sc->enable_uturn = 1;  /* 默认保留既有路端掉头行为 */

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

    /* random_seed：显式声明（含 0）与未声明必须可区分（⑩ R3 确定性）——
     * 旧口径 seed=0 被 flowsim 当未声明、params seed 又被缺省 42 覆盖，
     * 声明的 seed 不是实际 seed。超域/小数/负数强转是 UB/截断，拒绝加载。 */
    cJSON* jseed = cJSON_GetObjectItemCaseSensitive(root, "random_seed");
    sc->random_seed = 42u;
    sc->random_seed_declared = false;
    if (jseed) {
        double sv = cJSON_IsNumber(jseed) ? jseed->valuedouble : -1.0;
        if (!cJSON_IsNumber(jseed) || !isfinite(sv) || sv < 0.0 ||
            sv > 4294967295.0 || floor(sv) != sv) {
            LOG_ERROR("scenario", "invalid random_seed in '%s' "
                      "(must be an integer in [0, 4294967295])", path);
            scenario_free(sc);
            cJSON_Delete(root);
            return NULL;
        }
        sc->random_seed = (uint32_t)sv;
        sc->random_seed_declared = true;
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
            n = SCENARIO_MAX_ACTORS;
        }
        sc->actor_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* ja = cJSON_GetArrayItem(jactors, i);
            ScenarioActor* a = &sc->actors[i];
            a->segment_id = -1;  /* 默认旧格式：无 segment，用 x/y */
            /* ⑩ R4: actor 身份/数值量程门。id 必填整数 [0,1000000]——
             * 负 id 与 traffic_density 补给命名空间相撞、巨 id 强转 UB；
             * 非对象条目不再计数冒充声明 actor。 */
            bool actor_ok = cJSON_IsObject(ja) &&
                json_int_in_range(cJSON_GetObjectItemCaseSensitive(ja, "id"),
                                  0, SCENARIO_ACTOR_ID_MAX, &a->id) &&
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
                LOG_ERROR("scenario", "actor[%d] invalid in '%s' (id must be "
                          "an integer in [0,%d]; coords/speeds finite in range)",
                          i, path, SCENARIO_ACTOR_ID_MAX);
                scenario_free(sc); cJSON_Delete(root); return NULL;
            }
            j = cJSON_GetObjectItemCaseSensitive(ja, "type");
            if (cJSON_IsString(j) && j->valuestring)
                strncpy(a->type, j->valuestring, sizeof(a->type) - 1);
            j = cJSON_GetObjectItemCaseSensitive(ja, "parked_fixed");
            if (cJSON_IsBool(j)) a->parked_fixed = cJSON_IsTrue(j);
        }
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
            cJSON* it = NULL;
            cJSON_ArrayForEach(it, jnr) {
                if (sc->npc_route_count >= SCENARIO_MAX_NPC_ROUTES) break;
                if (!cJSON_IsString(it) || !it->valuestring) continue;
                snprintf(sc->npc_route_ids[sc->npc_route_count++], 32, "%s",
                         it->valuestring);
            }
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
        cJSON* jv = cJSON_GetObjectItemCaseSensitive(jtd, "lane_spread");
        if (jv && !cJSON_IsBool(jv)) {
            LOG_ERROR("scenario", "traffic_density.lane_spread is not "
                      "a bool in '%s' — refusing", path);
            scenario_free(sc); cJSON_Delete(root); return NULL;
        }
        if (cJSON_IsBool(jv))
            sc->traffic_density.lane_spread = cJSON_IsTrue(jv) ? 1 : 0;
        if (!json_opt_int(jtd, "cars_per_km", 0, 1000,
                          &sc->traffic_density.cars_per_km) ||
            !json_opt_num(jtd, "spawn_jitter_m", 0.0, 100.0,
                          &sc->traffic_density.spawn_jitter_m) ||
            !json_opt_int(jtd, "max_npcs", 0, 512,
                          &sc->traffic_density.max_npcs) ||
            !json_opt_int(jtd, "random_seed_offset", 0, 1000000,
                          &sc->traffic_density.random_seed_offset) ||
            !json_opt_num(jtd, "npc_speed_mps", 0.0, 55.0,
                          &sc->traffic_density.npc_speed_mps) ||
            !json_opt_num(jtd, "pedestrian_ratio", 0.0, 1.0,
                          &sc->traffic_density.pedestrian_ratio)) {
            LOG_ERROR("scenario", "traffic_density numeric field out "
                      "of range in '%s' — refusing", path);
            scenario_free(sc); cJSON_Delete(root); return NULL;
        }
        /* D3-3：时段 / 区域密度窗（可选；在场非法拒绝，见上） */
        sc->traffic_density.time_window_count = parse_density_windows(
            cJSON_GetObjectItemCaseSensitive(jtd, "time_windows"),
            sc->traffic_density.time_windows, SCENARIO_MAX_DENSITY_WINDOWS);
        sc->traffic_density.zone_count = parse_density_windows(
            cJSON_GetObjectItemCaseSensitive(jtd, "zones"),
            sc->traffic_density.zones, SCENARIO_MAX_DENSITY_WINDOWS);
        if (sc->traffic_density.time_window_count < 0 ||
            sc->traffic_density.zone_count < 0) {
            LOG_ERROR("scenario", "traffic_density window out of "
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
        if (n > SCENARIO_MAX_ROUTE_STEPS) n = SCENARIO_MAX_ROUTE_STEPS;
        sc->route_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* jr = cJSON_GetArrayItem(jroute, i);
            if (!cJSON_IsObject(jr)) continue;
            ScenarioRouteStep* r = &sc->route[i];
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
            /* ⑩ R4: 整数强转前验量程，巨值不 UB。坏值保留默认并出声。 */
            if (!json_opt_int(jr, "target_lane", -64, 64, &r->target_lane) ||
                !json_opt_num(jr, "target_speed", -1.0, 55.0, &r->target_speed) ||
                !json_opt_int(jr, "branch_id", -1, SCENARIO_ACTOR_ID_MAX,
                              &r->branch_id))
                LOG_WARN("scenario", "route[%d] numeric field out of range — "
                         "keeping defaults", i);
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
                if (!json_opt_int(jedge0, "lane_count", 0, 64, &sc->road.lanes))
                    LOG_WARN("scenario", "road lane_count out of range — ignored");
                else if (!cJSON_IsNumber(jlane_count) && cJSON_IsArray(jlanes))
                    sc->road.lanes = cJSON_GetArraySize(jlanes);
                else if (!cJSON_IsNumber(jlane_count) &&
                         !json_opt_int(jedge0, "lanes", 0, 64, &sc->road.lanes))
                    LOG_WARN("scenario", "road lanes out of range — ignored");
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
        if (n > SCENARIO_MAX_TRAFFIC_LIGHTS) n = SCENARIO_MAX_TRAFFIC_LIGHTS;
        sc->traffic_light_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* jl = cJSON_GetArrayItem(jlights, i);
            if (!cJSON_IsObject(jl)) continue;
            ScenarioTrafficLight* tl = &sc->traffic_lights[i];
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(jl, "id");
            tl->id = i; json_opt_int(jl, "id", 0, SCENARIO_ACTOR_ID_MAX, &tl->id);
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
    }

    /* etc_gates（可选，FlowSim v2 新增）：高速 ETC 抬杆门架。
     * 缺省 = 无门架，与既有场景完全兼容。 */
    cJSON* jetc = cJSON_GetObjectItemCaseSensitive(root, "etc_gates");
    if (cJSON_IsArray(jetc)) {
        int n = cJSON_GetArraySize(jetc);
        if (n > SCENARIO_MAX_ETC_GATES) n = SCENARIO_MAX_ETC_GATES;
        sc->etc_gate_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* jg = cJSON_GetArrayItem(jetc, i);
            if (!cJSON_IsObject(jg)) continue;
            ScenarioETCGate* g = &sc->etc_gates[i];
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(jg, "id");
            g->id = i; json_opt_int(jg, "id", 0, SCENARIO_ACTOR_ID_MAX, &g->id);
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
    }

    /* stop_lines（可选，FlowSim v2 新增）：路口/ETC 停车位置标记。
     * 缺省 = 无停止线，与既有场景完全兼容。 */
    cJSON* jsl = cJSON_GetObjectItemCaseSensitive(root, "stop_lines");
    if (cJSON_IsArray(jsl)) {
        int n = cJSON_GetArraySize(jsl);
        if (n > SCENARIO_MAX_STOP_LINES) n = SCENARIO_MAX_STOP_LINES;
        sc->stop_line_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* js = cJSON_GetArrayItem(jsl, i);
            if (!cJSON_IsObject(js)) continue;
            ScenarioStopLine* sl = &sc->stop_lines[i];
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(js, "id");
            sl->id = i; json_opt_int(js, "id", 0, SCENARIO_ACTOR_ID_MAX, &sl->id);
            j = cJSON_GetObjectItemCaseSensitive(js, "x");
            if (cJSON_IsNumber(j)) sl->x = j->valuedouble;
            j = cJSON_GetObjectItemCaseSensitive(js, "y");
            if (cJSON_IsNumber(j)) sl->y = j->valuedouble;
            else sl->y = 0.0;
        }
    }

    /* construction_zones（可选，FlowSim 新增）：前方施工封路段。
     * 缺省 = 无施工区，与既有场景完全兼容。见 ScenarioConstructionZone。 */
    cJSON* jcz = cJSON_GetObjectItemCaseSensitive(root, "construction_zones");
    if (cJSON_IsArray(jcz)) {
        int n = cJSON_GetArraySize(jcz);
        if (n > SCENARIO_MAX_CONSTRUCTION_ZONES) n = SCENARIO_MAX_CONSTRUCTION_ZONES;
        sc->construction_zone_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* jz = cJSON_GetArrayItem(jcz, i);
            if (!cJSON_IsObject(jz)) continue;
            ScenarioConstructionZone* cz = &sc->construction_zones[i];
            cJSON* j;
            j = cJSON_GetObjectItemCaseSensitive(jz, "id");
            cz->id = i; json_opt_int(jz, "id", 0, SCENARIO_ACTOR_ID_MAX, &cz->id);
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
    }

    /* friction_zones（可选，Milestone M4）：局部湿滑摩擦区。
     * 缺省 = 无摩擦区，与既有场景完全兼容。见 ScenarioFrictionZone。 */
    cJSON* jfz = cJSON_GetObjectItemCaseSensitive(root, "friction_zones");
    if (cJSON_IsArray(jfz)) {
        int n = cJSON_GetArraySize(jfz);
        if (n > SCENARIO_MAX_FRICTION_ZONES) n = SCENARIO_MAX_FRICTION_ZONES;
        int valid_count = 0;
        for (int i = 0; i < n; i++) {
            cJSON* jz = cJSON_GetArrayItem(jfz, i);
            if (!cJSON_IsObject(jz)) continue;
            cJSON* j_xmin = cJSON_GetObjectItemCaseSensitive(jz, "x_min");
            cJSON* j_xmax = cJSON_GetObjectItemCaseSensitive(jz, "x_max");
            cJSON* j_ymin = cJSON_GetObjectItemCaseSensitive(jz, "y_min");
            cJSON* j_ymax = cJSON_GetObjectItemCaseSensitive(jz, "y_max");
            cJSON* j_mu   = cJSON_GetObjectItemCaseSensitive(jz, "mu_scale");
            cJSON* j_surf = cJSON_GetObjectItemCaseSensitive(jz, "surface");

            if (!cJSON_IsNumber(j_xmin) || !cJSON_IsNumber(j_xmax) ||
                !cJSON_IsNumber(j_ymin) || !cJSON_IsNumber(j_ymax)) {
                continue;
            }
            double x_min = j_xmin->valuedouble;
            double x_max = j_xmax->valuedouble;
            double y_min = j_ymin->valuedouble;
            double y_max = j_ymax->valuedouble;
            if (isnan(x_min) || isnan(x_max) || isnan(y_min) || isnan(y_max) ||
                x_min > x_max || y_min > y_max) {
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
        if (n > SCENARIO_MAX_PARKING_SLOTS) n = SCENARIO_MAX_PARKING_SLOTS;
        sc->parking_slot_count = n;
        for (int i = 0; i < n; i++) {
            cJSON* js = cJSON_GetArrayItem(jps, i);
            if (!cJSON_IsObject(js)) continue;
            ScenarioParkingSlot* slot = &sc->parking_slots[i];
            cJSON* jid = cJSON_GetObjectItemCaseSensitive(js, "id");
            slot->id = i; json_opt_int(js, "id", 0, SCENARIO_ACTOR_ID_MAX, &slot->id);
            parse_parking_box(js,
                              &slot->x, &slot->y, &slot->z,
                              &slot->heading, &slot->width, &slot->length,
                              2.8, 6.0);
        }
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
        if (ns > SCENARIO_MAX_SCRIPTS) ns = SCENARIO_MAX_SCRIPTS;
        sc->script_count = ns;
        for (int i = 0; i < ns; i++) {
            cJSON* js = cJSON_GetArrayItem(jscripts, i);
            if (!cJSON_IsObject(js)) continue;
            ScenarioScript* s = &sc->scripts[i];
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
            if (cJSON_IsArray(jov)) {
                nov = cJSON_GetArraySize(jov);
                if (nov > SCENARIO_MAX_OVERRIDES) nov = SCENARIO_MAX_OVERRIDES;
                for (int k = 0; k < nov; k++) {
                    cJSON* jovk = cJSON_GetArrayItem(jov, k);
                    if (!cJSON_IsObject(jovk)) continue;
                    ScenarioActorOverride* o = &s->overrides[k];
                    o->target_offset = OVERRIDE_UNDEF;
                    o->target_vx     = OVERRIDE_UNDEF;
                    o->vx            = OVERRIDE_UNDEF;
                    o->vy            = OVERRIDE_UNDEF;
                    o->ai_state[0]   = '\0';
                    cJSON* j2;
                    j2 = cJSON_GetObjectItemCaseSensitive(jovk, "id");
                    if (j2 && !json_int_in_range(j2, 0, SCENARIO_ACTOR_ID_MAX,
                                                 &o->actor_id)) {
                        LOG_ERROR("scenario", "actor_override id out of range "
                                  "in '%s' — refusing", path);
                        scenario_free(sc); cJSON_Delete(root); return NULL;
                    }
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
            s->override_count = nov;
        }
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
            if (nb > SCENARIO_MAX_CHOREO_BEATS) nb = SCENARIO_MAX_CHOREO_BEATS;
            sc->choreography.beat_count = nb;
            for (int i = 0; i < nb; i++) {
                cJSON* jb = cJSON_GetArrayItem(jbeats, i);
                if (!cJSON_IsObject(jb)) continue;
                ChoreoBeat* b = &sc->choreography.beats[i];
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
                        LOG_WARN("scenario", "choreography beat actor id out "
                                 "of range — beat has no actor");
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
        }
    }

    cJSON_Delete(root);
    LOG_INFO("scenario", "loaded '%s' (%d actors, %d route steps, %d traffic_lights, %d etc_gates, %d stop_lines, %d construction_zones, lighting=%d, %d scripts, seed=%u)",
             sc->name, sc->actor_count, sc->route_count, sc->traffic_light_count,
             sc->etc_gate_count, sc->stop_line_count, sc->construction_zone_count,
             (int)sc->lighting, sc->script_count,
             sc->random_seed);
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

    char* out = cJSON_Print(root);
    cJSON_Delete(root);
    return out;
}
