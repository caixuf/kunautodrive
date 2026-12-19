/**
 * scenario_router.c — Lane-level graph routing engine.
 *
 * Implements A* search over a directed graph of lane segments.
 * Supports successor, left-neighbor, and right-neighbor edges.
 *
 * ALGORITHM_REFACTOR_PLAN §7: 路由层 → 车道级图搜索
 */

#include "scenario_router.h"
#include "logger.h"
#include <cjson/cJSON.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ── A* internal helpers ────────────────────────────────────── */

/* Priority queue entry for A* open set */
typedef struct {
    int lane_id;
    double g;   /* cost from start */
    double f;   /* g + heuristic */
} AstarNode;

/* Simple array-based binary heap priority queue (max ROUTER_MAX_LANES) */
static int pq_push(AstarNode* heap, int* size, int lane_id, double g, double f) {
    if (*size >= ROUTER_MAX_LANES) return -1;
    int i = (*size)++;
    heap[i].lane_id = lane_id;
    heap[i].g = g;
    heap[i].f = f;
    /* bubble up */
    while (i > 0) {
        int p = (i - 1) / 2;
        if (heap[p].f <= heap[i].f) break;
        AstarNode tmp = heap[p];
        heap[p] = heap[i];
        heap[i] = tmp;
        i = p;
    }
    return 0;
}

static int pq_pop(AstarNode* heap, int* size, int* out_id, double* out_g) {
    if (*size == 0) return -1;
    *out_id = heap[0].lane_id;
    *out_g = heap[0].g;
    /* move last to root */
    (*size)--;
    if (*size > 0) {
        heap[0] = heap[*size];
        int i = 0;
        while (1) {
            int smallest = i;
            int left = 2 * i + 1;
            int right = 2 * i + 2;
            if (left < *size && heap[left].f < heap[smallest].f)
                smallest = left;
            if (right < *size && heap[right].f < heap[smallest].f)
                smallest = right;
            if (smallest == i) break;
            AstarNode tmp = heap[i];
            heap[i] = heap[smallest];
            heap[smallest] = tmp;
            i = smallest;
        }
    }
    return 0;
}

/* Closed set as bitmask: ROUTER_MAX_LANES lanes = ceil(ROUTER_MAX_LANES/64) × uint64_t */
#define CLOSED_SIZE ((ROUTER_MAX_LANES + 63) / 64)
static inline void closed_set_init(uint64_t* cs) {
    memset(cs, 0, CLOSED_SIZE * sizeof(uint64_t));
}
static inline void closed_set_add(uint64_t* cs, int id) {
    if (id >= 0 && id < ROUTER_MAX_LANES) cs[id / 64] |= (1ULL << (id % 64));
}
static inline int closed_set_has(uint64_t* cs, int id) {
    if (id < 0 || id >= ROUTER_MAX_LANES) return 0;
    return (cs[id / 64] >> (id % 64)) & 1ULL;
}

/* ── Euclidean heuristic: distance from lane center to goal lane center ── */
static double heuristic(const RouterGraph* g, int from_id, int to_id) {
    int fi = -1, ti = -1;
    if (g->lane_index && from_id >= 0 && from_id < ROUTER_MAX_LANES) {
        fi = g->lane_index[from_id];
    }
    if (g->lane_index && to_id >= 0 && to_id < ROUTER_MAX_LANES) {
        ti = g->lane_index[to_id];
    }
    /* 无索引时回退线性扫（兼容 id 超出上限的调用方） */
    if (fi < 0 || ti < 0) {
        for (int i = 0; i < g->lane_count; i++) {
            if (g->lanes[i].id == from_id) fi = i;
            if (g->lanes[i].id == to_id) ti = i;
        }
    }
    if (fi < 0 || ti < 0) return 0.0;
    const RouterLane* a = &g->lanes[fi];
    const RouterLane* b = &g->lanes[ti];
    double cx_from = (a->start_x + a->end_x) * 0.5;
    double cy_from = (a->start_y + a->end_y) * 0.5;
    double cx_to   = (b->start_x + b->end_x) * 0.5;
    double cy_to   = (b->start_y + b->end_y) * 0.5;
    return hypot(cx_to - cx_from, cy_to - cy_from);
}

/* ══════════════════════════════════════════════════════════════ */
/*  Public API                                                    */
/* ══════════════════════════════════════════════════════════════ */

void router_graph_init(RouterGraph* g) {
    memset(g, 0, sizeof(*g));
    g->lanes = (RouterLane*)calloc((size_t)ROUTER_MAX_LANES, sizeof(RouterLane));
    g->edges = (RouterEdge*)calloc((size_t)ROUTER_MAX_EDGES, sizeof(RouterEdge));
    g->lane_index = (int*)malloc((size_t)ROUTER_MAX_LANES * sizeof(int));
    if (g->lane_index) {
        for (int i = 0; i < ROUTER_MAX_LANES; i++) g->lane_index[i] = -1;
    }
}

void router_graph_free(RouterGraph* g) {
    if (!g) return;
    free(g->lanes);
    free(g->edges);
    free(g->lane_index);
    memset(g, 0, sizeof(*g));
}

int router_add_lane(RouterGraph* g, int id, double start_x, double end_x,
                    int lane_idx, int road_id, double speed_limit) {
    return router_add_lane_xy(g, id, start_x, end_x, 0.0, 0.0,
                              lane_idx, road_id, speed_limit);
}

int router_add_lane_xy(RouterGraph* g, int id, double start_x, double end_x,
                       double start_y, double end_y,
                       int lane_idx, int road_id, double speed_limit) {
    if (!g || id < 0) return -1;
    if (!isfinite(start_x) || !isfinite(end_x) || !isfinite(start_y) ||
        !isfinite(end_y) || !isfinite(speed_limit))
        return -1;
    if (lane_idx < -10000 || lane_idx > 10000) return -1;
    if (g->lane_count >= ROUTER_MAX_LANES) return -1;
    RouterLane* l = &g->lanes[g->lane_count];
    l->id = id;
    l->start_x = start_x;
    l->end_x = end_x;
    l->start_y = start_y;
    l->end_y = end_y;
    l->lane_idx = lane_idx;
    l->road_id = road_id;
    l->speed_limit = speed_limit;
    l->length = hypot(end_x - start_x, end_y - start_y);
    /* id → 下标映射（id 须 < ROUTER_MAX_LANES；超出则回退线性扫，不在此建立） */
    if (g->lane_index && id >= 0 && id < ROUTER_MAX_LANES) {
        g->lane_index[id] = g->lane_count;
    }
    g->lane_count++;
    return 0;
}

int router_add_edge(RouterGraph* g, int from_id, int to_id, int type) {
    if (g->edge_count >= ROUTER_MAX_EDGES) return -1;
    RouterEdge* e = &g->edges[g->edge_count++];
    e->from_id = from_id;
    e->to_id = to_id;
    e->type = type;
    /* cost is set later by build_topology or user */
    return 0;
}

void router_build_topology(RouterGraph* g, double lane_change_penalty) {
    /* First pass: assign costs to existing edges */
    for (int i = 0; i < g->edge_count; i++) {
        RouterEdge* e = &g->edges[i];
        /* Find the source lane */
        double len = 0;
        for (int j = 0; j < g->lane_count; j++) {
            if (g->lanes[j].id == e->from_id) {
                len = g->lanes[j].length;
                break;
            }
        }
        if (e->type == 0) {
            e->cost = len;  /* successor: length cost */
        } else {
            e->cost = lane_change_penalty;  /* lane change: penalty */
        }
    }

    /* Auto-build successor edges: same lane_idx, sorted by start_x */
    for (int a = 0; a < g->lane_count; a++) {
        for (int b = 0; b < g->lane_count; b++) {
            if (a == b) continue;
            if (g->lanes[a].lane_idx == g->lanes[b].lane_idx &&
                g->lanes[a].road_id == g->lanes[b].road_id &&
                fabs(g->lanes[a].end_x - g->lanes[b].start_x) < 0.1) {
                /* Check if edge already exists */
                int found = 0;
                for (int k = 0; k < g->edge_count; k++) {
                    if (g->edges[k].from_id == g->lanes[a].id &&
                        g->edges[k].to_id == g->lanes[b].id &&
                        g->edges[k].type == 0) {
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    if (g->edge_count >= ROUTER_MAX_EDGES) return;
                    RouterEdge* e = &g->edges[g->edge_count++];
                    e->from_id = g->lanes[a].id;
                    e->to_id = g->lanes[b].id;
                    e->type = 0;
                    e->cost = g->lanes[a].length;
                }
            }
        }
    }

    /* Auto-build neighbor edges: same road_id, adjacent lane_idx */
    for (int a = 0; a < g->lane_count; a++) {
        /* Find overlapping lanes on adjacent lanes */
        for (int b = 0; b < g->lane_count; b++) {
            if (a == b) continue;
            if (g->lanes[a].road_id != g->lanes[b].road_id) continue;
            long long dlan_ll = (long long)g->lanes[a].lane_idx -
                                (long long)g->lanes[b].lane_idx;
            int dlan = (int)(dlan_ll < 0 ? -dlan_ll : dlan_ll);
            if (dlan != 1) continue;  /* must be immediate neighbors */

            /* Check overlap in x range */
            double a_min = g->lanes[a].start_x < g->lanes[a].end_x ?
                           g->lanes[a].start_x : g->lanes[a].end_x;
            double a_max = g->lanes[a].start_x > g->lanes[a].end_x ?
                           g->lanes[a].start_x : g->lanes[a].end_x;
            double b_min = g->lanes[b].start_x < g->lanes[b].end_x ?
                           g->lanes[b].start_x : g->lanes[b].end_x;
            double b_max = g->lanes[b].start_x > g->lanes[b].end_x ?
                           g->lanes[b].start_x : g->lanes[b].end_x;
            double overlap_min = (a_min > b_min) ? a_min : b_min;
            double overlap_max = (a_max < b_max) ? a_max : b_max;
            if (overlap_max - overlap_min < 0.1) continue;  /* no overlap */

            /* Add left/right edges */
            int type = (g->lanes[b].lane_idx == g->lanes[a].lane_idx - 1) ? 1 : 2;

            /* a → b */
            int found_ab = 0;
            for (int k = 0; k < g->edge_count; k++) {
                if (g->edges[k].from_id == g->lanes[a].id &&
                    g->edges[k].to_id == g->lanes[b].id &&
                    g->edges[k].type == type) {
                    found_ab = 1;
                    break;
                }
            }
            if (!found_ab) {
                if (g->edge_count >= ROUTER_MAX_EDGES) return;
                RouterEdge* e = &g->edges[g->edge_count++];
                e->from_id = g->lanes[a].id;
                e->to_id = g->lanes[b].id;
                e->type = type;
                e->cost = lane_change_penalty;
            }

            /* b → a (bidirectional) */
            int rev_type = (g->lanes[a].lane_idx == g->lanes[b].lane_idx - 1) ? 1 : 2;
            int found_ba = 0;
            for (int k = 0; k < g->edge_count; k++) {
                if (g->edges[k].from_id == g->lanes[b].id &&
                    g->edges[k].to_id == g->lanes[a].id &&
                    g->edges[k].type == rev_type) {
                    found_ba = 1;
                    break;
                }
            }
            if (!found_ba) {
                if (g->edge_count >= ROUTER_MAX_EDGES) return;
                RouterEdge* e = &g->edges[g->edge_count++];
                e->from_id = g->lanes[b].id;
                e->to_id = g->lanes[a].id;
                e->type = rev_type;
                e->cost = lane_change_penalty;
            }
        }
    }
}

int router_astar(const RouterGraph* g, int from_id, int to_id, RouterPath* path) {
    if (!g || !path) return -1;
    /* g_score/parent/in_open are indexed by lane id: an out-of-domain
     * id was an OOB write, not a clean "no route" (R7). */
    if (from_id < 0 || from_id >= ROUTER_MAX_LANES ||
        to_id < 0 || to_id >= ROUTER_MAX_LANES)
        return -1;
    path->count = 0;
    path->total_cost = 0.0;

    if (from_id == to_id) {
        path->lane_ids[0] = from_id;
        path->count = 1;
        return 0;
    }

    /* 堆分配：完整 city_grid 8192 lane 时栈上数组会超 ~250KB */
    AstarNode* open_set = (AstarNode*)calloc((size_t)ROUTER_MAX_LANES, sizeof(AstarNode));
    double* g_score = (double*)malloc((size_t)ROUTER_MAX_LANES * sizeof(double));
    int* parent = (int*)malloc((size_t)ROUTER_MAX_LANES * sizeof(int));
    int* in_open = (int*)malloc((size_t)ROUTER_MAX_LANES * sizeof(int));
    if (!open_set || !g_score || !parent || !in_open) {
        free(open_set); free(g_score); free(parent); free(in_open);
        return -1;
    }
    for (int i = 0; i < ROUTER_MAX_LANES; i++) {
        g_score[i] = 1e15;
        parent[i] = -1;
        in_open[i] = 0;
    }

    /* Closed set（1KB，栈上即可） */
    uint64_t closed_set[CLOSED_SIZE];
    closed_set_init(closed_set);

    int open_size = 0;
    double h0 = heuristic(g, from_id, to_id);
    g_score[from_id] = 0.0;
    pq_push(open_set, &open_size, from_id, 0.0, h0);
    in_open[from_id] = 1;

    int rc = -1;
    while (open_size > 0) {
        int current;
        double cur_g;
        if (pq_pop(open_set, &open_size, &current, &cur_g) != 0) break;
        in_open[current] = 0;
        closed_set_add(closed_set, current);

        if (current == to_id) {
            /* Reconstruct path */
            int stack[ROUTER_MAX_PATH];
            int sp = 0;
            int node = current;
            while (node >= 0 && node < ROUTER_MAX_LANES &&
                   sp < ROUTER_MAX_PATH) {
                stack[sp++] = node;
                node = parent[node];
            }
            /* Reverse */
            path->count = 0;
            for (int i = sp - 1; i >= 0 && path->count < ROUTER_MAX_PATH; i--)
                path->lane_ids[path->count++] = stack[i];
            path->total_cost = cur_g;
            rc = 0;
            break;
        }

        /* Expand neighbors */
        for (int ei = 0; ei < g->edge_count; ei++) {
            const RouterEdge* e = &g->edges[ei];
            if (e->from_id != current) continue;
            int neighbor = e->to_id;
            if (neighbor < 0 || neighbor >= ROUTER_MAX_LANES) continue;
            if (closed_set_has(closed_set, neighbor)) continue;

            double tentative_g = cur_g + e->cost;
            if (tentative_g >= g_score[neighbor]) continue;

            g_score[neighbor] = tentative_g;
            parent[neighbor] = current;
            double h = heuristic(g, neighbor, to_id);
            if (!in_open[neighbor]) {
                pq_push(open_set, &open_size, neighbor, tentative_g, tentative_g + h);
                in_open[neighbor] = 1;
            }
        }
    }

    free(open_set);
    free(g_score);
    free(parent);
    free(in_open);
    return rc;  /* 0=找到路径, -1=无路可达 */
}

int router_lane_at(const RouterGraph* g, int road_id, int lane_idx, double x) {
    for (int i = 0; i < g->lane_count; i++) {
        const RouterLane* l = &g->lanes[i];
        if (l->road_id != road_id || l->lane_idx != lane_idx) continue;
        double xmin = (l->start_x < l->end_x) ? l->start_x : l->end_x;
        double xmax = (l->start_x > l->end_x) ? l->start_x : l->end_x;
        if (x >= xmin - 0.01 && x <= xmax + 0.01)
            return l->id;
    }
    return -1;
}

/* ══════════════════════════════════════════════════════════════ */
/*  Map JSON builder — lane successors 带进运行时（A* 接入主循环）  */
/* ══════════════════════════════════════════════════════════════ */

/* 字符串 lane id → 图 int id 映射（本构建器局部使用，strdup 持有）。 */
typedef struct {
    char* key;   /* lane 字符串 id，如 "ns_avenue_00_seg_00.lane.1" */
    int   id;    /* 图 int id */
} RouterStrId;

typedef struct {
    RouterStrId* items;
    int          count;
    int          cap;
} RouterStrIdMap;

static void strid_map_free(RouterStrIdMap* m) {
    for (int i = 0; i < m->count; i++) free(m->items[i].key);
    free(m->items);
    m->items = NULL;
    m->count = 0;
    m->cap = 0;
}

static int strid_map_add(RouterStrIdMap* m, const char* key, int id) {
    if (m->count >= m->cap) {
        int ncap = m->cap ? m->cap * 2 : 64;
        RouterStrId* nitems = (RouterStrId*)realloc(m->items, (size_t)ncap * sizeof(RouterStrId));
        if (!nitems) return -1;
        m->items = nitems;
        m->cap = ncap;
    }
    m->items[m->count].key = strdup(key);
    m->items[m->count].id = id;
    m->count++;
    return 0;
}

/* Canonical lane-id key, same equivalence as the loader
 * (canonical_edge_id): a pure-integer string id normalizes to its
 * decimal form, so successor "2" resolves lane "002" here exactly
 * as it does in loader validation (R8 architecture H1: loader
 * resolved the alias, router counted it route-filtered outside,
 * rc=0 with the declared chain actually disconnected).
 * Whitespace-padded / out-of-int-range integer spellings are not
 * valid ids (loader rejects them); return 0. Non-integer ids pass
 * through unchanged. */
static int router_canon_id(const char* str, char* out, size_t cap) {
    if (!str || !str[0] || strlen(str) >= cap) return 0;
    /* Same spelling gate as the loader (R9 both seats G3):
     * strtoll eats leading whitespace/'+'; "-0" is a second
     * spelling of 0; trailing whitespace of any kind (incl.
     * '\n', which the old space/tab check missed) rejects.
     * Internal spaces stay (stock Munich lane ids). */
    size_t sl0 = strlen(str);
    if (isspace((unsigned char)str[0]) ||
        isspace((unsigned char)str[sl0 - 1]) || str[0] == '+')
        return 0;
    /* R10 reliability G3: same internal-control gate as loader. */
    for (size_t k = 0; k < sl0; k++) {
        unsigned char c = (unsigned char)str[k];
        if ((isspace(c) && c != ' ') || c < 0x20 || c == 0x7f)
            return 0;
    }
    if (str[0] == '-' && str[1] == '0') {
        int all_zero = 1;
        for (size_t k = 1; k < sl0; k++)
            if (str[k] != '0') all_zero = 0;
        if (all_zero) return 0;
    }
    char* endp = NULL;
    errno = 0;
    long long v = strtoll(str, &endp, 10);
    if (endp && *endp == '\0' && endp != str) {
        if (errno == ERANGE || v < INT_MIN || v > INT_MAX) return 0;
        snprintf(out, cap, "%lld", v);
        return 1;
    }
    snprintf(out, cap, "%s", str);
    return 1;
}

static int strid_map_find(const RouterStrIdMap* m, const char* key) {
    for (int i = 0; i < m->count; i++) {
        if (strcmp(m->items[i].key, key) == 0) return m->items[i].id;
    }
    return -1;
}

/* 从 JSON 数组取 [x, y] 点；失败返回 0。坐标须有限且量级有界
 * （与 loader 1e6 帽同口径，router 也可被直接喂 JSON）。 */
static int json_pt_xy(cJSON* pt, double* ox, double* oy) {
    if (!cJSON_IsArray(pt) || cJSON_GetArraySize(pt) < 2) return 0;
    cJSON* jx = cJSON_GetArrayItem(pt, 0);
    cJSON* jy = cJSON_GetArrayItem(pt, 1);
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) return 0;
    if (!isfinite(jx->valuedouble) || !isfinite(jy->valuedouble) ||
        fabs(jx->valuedouble) > 1e6 || fabs(jy->valuedouble) > 1e6)
        return 0;
    *ox = jx->valuedouble;
    *oy = jy->valuedouble;
    return 1;
}

/* Integer-valued JSON number in [lo, hi]; cast only after the range
 * check ((int)1e308 is float-cast-overflow UB, R7 H1). */
static int json_int_range(cJSON* j, long long lo, long long hi, int* out) {
    if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble)) return 0;
    double v = j->valuedouble;
    if (v != floor(v) || v < (double)lo || v > (double)hi) return 0;
    if (out) *out = (int)v;
    return 1;
}

/* Polyline XY length; -1 if malformed. Lane cost must be the
 * polyline length, not endpoint distance: a closed loop
 * [[0,0],[100,0],[100,100],[0,0]] had length 0 and A* traversed
 * 341m for free (R7 reliability G2). */
static double json_polyline_length(cJSON* pts) {
    if (!cJSON_IsArray(pts) || cJSON_GetArraySize(pts) < 2) return -1.0;
    double total = 0.0, px = 0.0, py = 0.0;
    int first = 1;
    cJSON* pt = NULL;
    cJSON_ArrayForEach(pt, pts) {
        double x = 0, y = 0;
        if (!json_pt_xy(pt, &x, &y)) return -1.0;
        if (!first) total += hypot(x - px, y - py);
        px = x; py = y; first = 0;
    }
    if (!isfinite(total) || total > 1e6) return -1.0;
    return total;
}

/* 端点相接（≤3m）才连后继。20m 的路线桥不算接上，不新加节点。 */
#define ROUTER_ENDPOINT_SNAP_M 3.0
#define ROUTER_SYNTH_MAX 2048

typedef struct {
    cJSON* successors;
    char id[64];
    int dir;
    double sx, sy, ex, ey;
} RouterSynthLane;

static int router_node_xy(cJSON* nodes, int index, double* x, double* y) {
    if (!cJSON_IsArray(nodes)) return 0;
    int n = cJSON_GetArraySize(nodes);
    if (index < 0) index = n - 1;
    if (n < 2 || index >= n) return 0;
    return json_pt_xy(cJSON_GetArrayItem(nodes, index), x, y);
}

static cJSON* router_make_lane(int edge_id, int index, int direction,
                               cJSON* nodes) {
    cJSON* lane = cJSON_CreateObject();
    char id[64];
    snprintf(id, sizeof id, "%d.lane.%d", edge_id, direction > 0 ? index : index + 100);
    cJSON_AddStringToObject(lane, "id", id);
    cJSON_AddNumberToObject(lane, "index", index);
    cJSON_AddNumberToObject(lane, "direction", direction);
    /* R10 both seats G1: synth centerline is the full nodes
     * polyline (reversed for reverse lanes), not endpoints +
     * declared length_m. The endpoints+length_m form needed a
     * nodes-length reference exception in the length_m guard --
     * exactly the max() reference that let user JSON hijack cost
     * via giant nodes. Full polyline: lane cost is the polyline
     * length itself (closed loop no longer costs 0, R7 G2) and
     * the guard needs no synth exception. */
    cJSON* cl = cJSON_CreateArray();
    int nn = cJSON_GetArraySize(nodes);
    for (int i = 0; i < nn; i++) {
        int src = direction > 0 ? i : nn - 1 - i;
        cJSON_AddItemToArray(cl, cJSON_Duplicate(
            cJSON_GetArrayItem(nodes, src), 1));
    }
    cJSON_AddItemToObject(lane, "centerline", cl);
    cJSON_AddItemToObject(lane, "successors", cJSON_CreateArray());
    return lane;
}

/** 没有 lanes[] 的边，用端点把相接的边连成车道后继。已有 lanes[] 的地图不动。
 * @return 0=完整；-1=合成 lane 超上限/内存失败，图不完整。 */
static int router_fill_endpoint_lanes(cJSON* rn) {
    cJSON* jedges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
    if (!cJSON_IsArray(jedges)) return 0;

    RouterSynthLane* synth = (RouterSynthLane*)calloc(ROUTER_SYNTH_MAX, sizeof *synth);
    if (!synth) return -1;
    int incomplete = 0;
    int synth_truncated = 0;
    int ns = 0;
    int n_edges = cJSON_GetArraySize(jedges);
    for (int ei = 0; ei < n_edges && ns < ROUTER_SYNTH_MAX; ei++) {
        cJSON* edge = cJSON_GetArrayItem(jedges, ei);
        if (!cJSON_IsObject(edge)) continue;
        cJSON* jlanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
        if (cJSON_IsArray(jlanes)) continue;
        int n = 1;
        if (jlanes && !json_int_range(jlanes, 1, 64, &n)) {
            incomplete++;
            continue;
        }
        cJSON* jnodes = cJSON_GetObjectItemCaseSensitive(edge, "nodes");
        double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (!router_node_xy(jnodes, 0, &x0, &y0) || !router_node_xy(jnodes, -1, &x1, &y1))
            continue;
        double nodes_len = json_polyline_length(jnodes);
        if (nodes_len < 0.0) { incomplete++; continue; }
        int edge_id = ei;
        cJSON* jid = cJSON_GetObjectItemCaseSensitive(edge, "id");
        if (jid && !json_int_range(jid, INT_MIN, INT_MAX, &edge_id)) {
            incomplete++;
            edge_id = ei;
        }
        int oneway = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(edge, "oneway"));
        int n_fwd = n;
        int n_rev = 0;
        if (!oneway && n >= 2) {
            n_fwd = n / 2;
            n_rev = n / 2;
        }
        cJSON* arr = cJSON_CreateArray();
        if (n_fwd > 0 && ns >= ROUTER_SYNTH_MAX) synth_truncated = 1;
        for (int i = 1; i <= n_fwd && ns < ROUTER_SYNTH_MAX; i++) {
            cJSON* lane = router_make_lane(edge_id, i, 1, jnodes);
            if (!lane) break;
            cJSON_AddItemToArray(arr, lane);
            synth[ns].successors = cJSON_GetObjectItemCaseSensitive(lane, "successors");
            snprintf(synth[ns].id, sizeof synth[ns].id, "%d.lane.%d", edge_id, i);
            synth[ns].dir = 1;
            synth[ns].sx = x0; synth[ns].sy = y0;
            synth[ns].ex = x1; synth[ns].ey = y1;
            ns++;
        }
        if (n_rev > 0 && ns >= ROUTER_SYNTH_MAX) synth_truncated = 1;
        for (int i = 1; i <= n_rev && ns < ROUTER_SYNTH_MAX; i++) {
            cJSON* lane = router_make_lane(edge_id, i, -1, jnodes);
            if (!lane) break;
            cJSON_AddItemToArray(arr, lane);
            synth[ns].successors = cJSON_GetObjectItemCaseSensitive(lane, "successors");
            snprintf(synth[ns].id, sizeof synth[ns].id, "%d.lane.%d", edge_id, i + 100);
            synth[ns].dir = -1;
            synth[ns].sx = x1; synth[ns].sy = y1;
            synth[ns].ex = x0; synth[ns].ey = y0;
            ns++;
        }
        cJSON_DeleteItemFromObject(edge, "lanes");
        cJSON_AddItemToObject(edge, "lanes", arr);
    }
    if (synth_truncated) incomplete = 1;  /* 合成 lane 超上限 = 图不完整 */
    for (int a = 0; a < ns; a++) {
        for (int b = 0; b < ns; b++) {
            if (a == b || synth[a].dir != synth[b].dir) continue;
            double dx = synth[a].ex - synth[b].sx;
            double dy = synth[a].ey - synth[b].sy;
            if (dx * dx + dy * dy > ROUTER_ENDPOINT_SNAP_M * ROUTER_ENDPOINT_SNAP_M) continue;
            /* 同索引才接：.lane.1 只接 .lane.1，不把一条车道接到邻边的每一条上。 */
            const char* ia = strrchr(synth[a].id, '.');
            const char* ib = strrchr(synth[b].id, '.');
            if (!ia || !ib || strcmp(ia, ib) != 0) continue;
            cJSON_AddItemToArray(synth[a].successors, cJSON_CreateString(synth[b].id));
        }
    }
    free(synth);
    return incomplete ? -1 : 0;
}

int router_build_from_map_json(RouterGraph* g, const char* road_net_json,
                               double lane_change_penalty, int* out_lane_count) {
    if (out_lane_count) *out_lane_count = 0;
    if (!g || !road_net_json) return -1;

    cJSON* rn = cJSON_Parse(road_net_json);
    if (!rn) return -1;
    int incomplete = 0;   /* 建图不完整计数（无 id/重复 id/超限/加边失败） */
    if (router_fill_endpoint_lanes(rn) != 0) incomplete++;
    cJSON* jedges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
    if (!cJSON_IsArray(jedges)) { cJSON_Delete(rn); return -1; }

    RouterStrIdMap strmap = {0};
    int n_edges = cJSON_GetArraySize(jedges);
    int lane_count = 0;

    /* Pass 1：注册所有 lane（分配图 id，记录几何/road_id/direction/index） */
    for (int ei = 0; ei < n_edges; ei++) {
        cJSON* edge = cJSON_GetArrayItem(jedges, ei);
        if (!cJSON_IsObject(edge)) { incomplete++; continue; }
        /* road_id = edge 数字 id（resolve_map_reference 已写入 legacy_id 或索引，
         * 与 json_to_xodr 的 xodr road id 一致） */
        int road_id = ei;
        cJSON* jrid = cJSON_GetObjectItemCaseSensitive(edge, "id");
        if (jrid && cJSON_IsNumber(jrid) &&
            !json_int_range(jrid, INT_MIN, INT_MAX, &road_id)) {
            incomplete++;
            road_id = ei;
        }

        double speed = 15.0;
        cJSON* jspd = cJSON_GetObjectItemCaseSensitive(edge, "speed_limit");
        if (jspd) {
            if (cJSON_IsNumber(jspd) && isfinite(jspd->valuedouble) &&
                jspd->valuedouble > 0.5 && jspd->valuedouble <= 100.0)
                speed = jspd->valuedouble;
            else
                incomplete++;
        }

        /* edge 中心线回退几何 */
        double esx = 0, esy = 0, eex = 0, eey = 0;
        int edge_geom = 0;
        cJSON* jedge_cl = cJSON_GetObjectItemCaseSensitive(edge, "centerline");
        double edge_cl_len = -1.0;
        if (jedge_cl) {
            edge_cl_len = json_polyline_length(jedge_cl);
            if (edge_cl_len < 0.0) incomplete++;
            else {
                cJSON* p0 = cJSON_GetArrayItem(jedge_cl, 0);
                cJSON* p1 = cJSON_GetArrayItem(
                    jedge_cl, cJSON_GetArraySize(jedge_cl) - 1);
                if (json_pt_xy(p0, &esx, &esy) &&
                    json_pt_xy(p1, &eex, &eey))
                    edge_geom = 1;
            }
        }

        /* Nodes length: length_m reference only when no
         * centerline exists at all (R10 unified definition). */
        double edge_nodes_len = -1.0;
        cJSON* jedge_nodes = cJSON_GetObjectItemCaseSensitive(edge, "nodes");
        if (jedge_nodes) edge_nodes_len = json_polyline_length(jedge_nodes);

        cJSON* jlanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
        if (!cJSON_IsArray(jlanes)) continue;
        int n_lanes = cJSON_GetArraySize(jlanes);
        for (int li = 0; li < n_lanes; li++) {
            cJSON* lane = cJSON_GetArrayItem(jlanes, li);
            if (!cJSON_IsObject(lane)) { incomplete++; continue; }
            cJSON* jname = cJSON_GetObjectItemCaseSensitive(lane, "id");
            if (!cJSON_IsString(jname) || !jname->valuestring ||
                !jname->valuestring[0]) {
                /* 无 id lane 无法被 successors 引用，跳过即图不完整。 */
                incomplete++;
                continue;
            }
            char canon_id[80];
            if (!router_canon_id(jname->valuestring, canon_id,
                                 sizeof(canon_id))) {
                incomplete++;
                continue;
            }
            if (strid_map_find(&strmap, canon_id) >= 0) {
                /* 重复 lane id：旧实现存两份、查找取第一个，后继边可能
                 * 连到错的 lane。拒绝第二份并报不完整。 */
                LOG_WARN("router", "duplicate lane id '%s' skipped",
                         jname->valuestring);
                incomplete++;
                continue;
            }

            int direction = 1;
            cJSON* jdir = cJSON_GetObjectItemCaseSensitive(lane, "direction");
            if (jdir) {
                int dir_v = 0;
                if (json_int_range(jdir, -1, 1, &dir_v) && dir_v != 0)
                    direction = dir_v;
                else
                    incomplete++;
            }
            int idx = li + 1;
            cJSON* jidx = cJSON_GetObjectItemCaseSensitive(lane, "index");
            if (jidx && !json_int_range(jidx, 0, 10000, &idx)) {
                incomplete++;
                idx = li + 1;
            }
            /* 对向 lane index 与 id 约定对齐（lane.101 = idx 101，见
             * map_compiler/extract_city_map 命名），便于同 road 内左右邻检测
             * 只连同向相邻 lane、禁止跨方向变道。map.json 的 index 字段对
             * 对向 lane 只给 1（与 id 前缀 101 不一致），须按 direction 补偏移。 */
            if (direction == -1 && idx < 100) idx += 100;

            /* lane 中心线首末点；缺失回退 edge 中心线（0 长度 → 单点）。
             * 长度用折线长不用端点距（闭环端点距 0 = 免费穿越）。 */
            double sx = 0, sy = 0, ex = 0, ey = 0;
            int has_geom = 0;
            double lane_len = -1.0;
            double lane_cl_len = -1.0;  /* own centerline, pre-fallback */
            cJSON* jcl = cJSON_GetObjectItemCaseSensitive(lane, "centerline");
            if (jcl) {
                lane_len = json_polyline_length(jcl);
                lane_cl_len = lane_len;
                if (lane_len < 0.0) incomplete++;
                else {
                    cJSON* p0 = cJSON_GetArrayItem(jcl, 0);
                    cJSON* p1 = cJSON_GetArrayItem(
                        jcl, cJSON_GetArraySize(jcl) - 1);
                    if (json_pt_xy(p0, &sx, &sy) &&
                        json_pt_xy(p1, &ex, &ey))
                        has_geom = 1;
                }
            }
            if (!has_geom && edge_geom) {
                sx = esx; sy = esy; ex = eex; ey = eey;
                if (lane_len < 0.0) lane_len = edge_cl_len;
            }
            /* Declared length_m: adopted only if consistent with
             * the unified reference (below); never shrinks below
             * the centerline polyline length actually present. */
            cJSON* jlen = cJSON_GetObjectItemCaseSensitive(lane, "length_m");
            if (jlen) {
                if (cJSON_IsNumber(jlen) && isfinite(jlen->valuedouble) &&
                    jlen->valuedouble > 0.0 && jlen->valuedouble <= 1e6) {
                    /* R10 both seats G1: ONE reference definition,
                     * verbatim the loader's -- R9 router used
                     * max(lane, edge, nodes) while the loader used
                     * priority, so lane 10m + nodes 500km +
                     * length_m=999999 built here at cost 999999
                     * and stub lane + 100m edge + length_m=100
                     * built here but failed the loader. Reference:
                     * lane cl if long (>0.5m); else edge cl if
                     * present; else nodes if present; else the
                     * stub lane cl. Malformed present geometry
                     * (len < 0) rejects: no reference laundering
                     * through a sibling line. Ratio [0.5,2], stub
                     * floors at 0.5m. Inconsistent = incomplete,
                     * length not adopted. */
                    double ref;
                    if (jcl && lane_cl_len < 0.0)
                        ref = -1.0;
                    else if (lane_cl_len > 0.5)
                        ref = lane_cl_len;
                    else if (jedge_cl)
                        ref = edge_cl_len;
                    else if (jedge_nodes)
                        ref = edge_nodes_len;
                    else
                        ref = lane_cl_len;
                    double eff = ref > 0.5 ? ref : 0.5;
                    if (ref < 0.0 || jlen->valuedouble < 0.5 * eff ||
                        jlen->valuedouble > 2.0 * eff) {
                        incomplete++;
                    } else if (jlen->valuedouble > lane_len) {
                        lane_len = jlen->valuedouble;
                    }
                } else
                    incomplete++;
            }

            int lane_id = g->lane_count;
            if (router_add_lane_xy(g, lane_id, sx, ex, sy, ey,
                                   idx, road_id, speed) == 0 &&
                lane_len > g->lanes[lane_id].length)
                g->lanes[lane_id].length = lane_len;
            if (g->lane_count != lane_id + 1) {
                /* 图已满（ROUTER_MAX_LANES）：不完整，报错不 return 0。 */
                LOG_WARN("router", "lane graph full at %d lanes, remaining "
                         "lanes dropped", g->lane_count);
                incomplete++;
                goto done;
            }
            if (strid_map_add(&strmap, canon_id, lane_id) != 0) {
                incomplete++;
                goto done;
            }
            lane_count++;
        }
    }

    /* Pass 2：显式 successors（type=0）。
     * 按 lane 字符串 id 对齐 graph_id（strid_map），不按 seq 顺序：
     * Pass1 跳过无 id/重复 lane 后 seq 与图 id 错位，旧实现会把后续
     * successors 全部连到别的 lane 上。 */
    int succ_outside = 0;
    /* Zero-length lanes (junction stubs in stock OSM maps: 1501
     * short lane centerlines in zhengdong alone) stay traversable
     * at ~0 cost -- that is their real geometry, and failing the
     * build would -2 every stock map route. Counted and logged
     * so the free traversal is visible, not silent (R8 rel G4). */
    int zero_len_lanes = 0;
    for (int i = 0; i < g->lane_count; i++)
        if (g->lanes[i].length <= 0.0) zero_len_lanes++;
    if (zero_len_lanes > 0)
        LOG_WARN("router", "%d zero-length lane(s) in graph "
                 "(junction stubs traverse at zero cost)",
                 zero_len_lanes);
    for (int ei = 0; ei < n_edges; ei++) {
        cJSON* edge = cJSON_GetArrayItem(jedges, ei);
        if (!cJSON_IsObject(edge)) continue;
        cJSON* jlanes = cJSON_GetObjectItemCaseSensitive(edge, "lanes");
        if (!cJSON_IsArray(jlanes)) continue;

        int n_lanes = cJSON_GetArraySize(jlanes);
        for (int li = 0; li < n_lanes; li++) {
            cJSON* lane = cJSON_GetArrayItem(jlanes, li);
            if (!cJSON_IsObject(lane)) continue;
            cJSON* jname = cJSON_GetObjectItemCaseSensitive(lane, "id");
            if (!cJSON_IsString(jname) || !jname->valuestring) continue;
            char canon_id[80];
            if (!router_canon_id(jname->valuestring, canon_id,
                                 sizeof(canon_id)))
                continue;  /* Pass1 counted it incomplete */
            int graph_id = strid_map_find(&strmap, canon_id);
            if (graph_id < 0) continue;  /* Pass1 已计数（重复/超限） */

            /* successors：字符串 id → 图 id */
            cJSON* jsucc = cJSON_GetObjectItemCaseSensitive(lane, "successors");
            if (jsucc && !cJSON_IsArray(jsucc)) incomplete++;
            if (cJSON_IsArray(jsucc)) {
                int ns = cJSON_GetArraySize(jsucc);
                for (int si = 0; si < ns; si++) {
                    cJSON* js = cJSON_GetArrayItem(jsucc, si);
                    if (!cJSON_IsString(js) || !js->valuestring) {
                        incomplete++;
                        continue;
                    }
                    char scanon[80];
                    int tid = router_canon_id(js->valuestring, scanon,
                                              sizeof(scanon))
                        ? strid_map_find(&strmap, scanon) : -1;
                    if (tid < 0) {
                        /* 指向图外 road（route 过滤掉的段）属合法，
                         * 只计数汇总，不判不完整。Router alone
                         * cannot tell route-filtered from truly
                         * dangling; the loader is the authority and
                         * strict-fails dangling successors in the
                         * full map / embedded network (R7/R8), so a
                         * dangling id here means the caller fed the
                         * router unvalidated JSON directly. */
                        succ_outside++;
                        continue;
                    }
                    if (tid == graph_id) {
                        /* Self-loop successor: cycle of length 1,
                         * not connectivity (loader rejects too). */
                        incomplete++;
                        continue;
                    }
                    if (router_add_edge(g, graph_id, tid, 0) != 0)
                        incomplete++;
                }
            }
        }
    }
    if (succ_outside > 0)
        LOG_INFO("router", "%d successor(s) point outside the graph "
                 "(route-filtered roads)", succ_outside);

    /* 同 road 同方向相邻 lane 左右邻边（双向，代价 = lane_change_penalty） */
    for (int a = 0; a < g->lane_count; a++) {
        for (int b = a + 1; b < g->lane_count; b++) {
            const RouterLane* la = &g->lanes[a];
            const RouterLane* lb = &g->lanes[b];
            if (la->road_id != lb->road_id) continue;
            int da = (la->lane_idx >= 100) ? -1 : 1;
            int db = (lb->lane_idx >= 100) ? -1 : 1;
            if (da != db) continue;   /* 对向 lane 不互邻（禁止越线变道） */
            long long didx = (long long)la->lane_idx - (long long)lb->lane_idx;
            if (didx != 1 && didx != -1) continue;
            /* 同方向相邻：a→b 与 b→a 双向 */
            if (router_add_edge(g, a, b, 1) != 0) incomplete++;
            if (router_add_edge(g, b, a, 2) != 0) incomplete++;
        }
    }

    /* 赋边代价：后继 = 源 lane 长度；邻边 = lane_change_penalty */
    for (int i = 0; i < g->edge_count; i++) {
        RouterEdge* e = &g->edges[i];
        if (e->type == 0) {
            double len = 0;
            for (int j = 0; j < g->lane_count; j++) {
                if (g->lanes[j].id == e->from_id) { len = g->lanes[j].length; break; }
            }
            e->cost = len;
        } else {
            e->cost = lane_change_penalty;
        }
    }

done:
    strid_map_free(&strmap);
    cJSON_Delete(rn);
    if (out_lane_count) *out_lane_count = lane_count;
    if (incomplete > 0) {
        LOG_WARN("router", "graph build INCOMPLETE: %d issue(s), %d lane(s), "
                 "%d edge(s)", incomplete, lane_count, g->edge_count);
        return -2;
    }
    return 0;
}

int router_lane_id_in_road(const RouterGraph* g, int road_id, int direction,
                           int lane_idx) {
    int best = -1;
    for (int i = 0; i < g->lane_count; i++) {
        const RouterLane* l = &g->lanes[i];
        if (l->road_id != road_id) continue;
        int d = (l->lane_idx >= 100) ? -1 : 1;
        if (d != direction) continue;
        if (lane_idx > 0 && l->lane_idx == lane_idx) return l->id;
        if (lane_idx <= 0) {
            /* 取该方向 index 最小（= 最内侧第一车道） */
            if (best < 0 || l->lane_idx < g->lanes[best].lane_idx) best = i;
        }
    }
    return best >= 0 ? g->lanes[best].id : -1;
}
